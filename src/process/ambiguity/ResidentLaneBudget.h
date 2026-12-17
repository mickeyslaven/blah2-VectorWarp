#pragma once
#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stdexcept>

namespace blah2::resident {
// Reservations precede worker creation. Mapped IPC plus every worker's actual
// Vulkan allocations fit the aggregate ceiling even during startup/failure.
// Each lane owns its worker/state. Exclusive leases serialize worker
// construction/destruction, startup qualification, and resets; steady-state
// pre-allocated non-canonical live lanes may overlap under a bounded LiveLease.
// Portable transactions use worker-local locks and may overlap up to the
// bounded lane executor size.
struct LaneBudget {
  std::mutex execution;
  const uint32_t sessions, maximumWorkers;
  const uint64_t totalBytes, bytesPerSession;
  LaneBudget(uint32_t lanes, uint32_t maximumSessions = 8,
      uint64_t maximumBytes = 64ULL << 30)
    : sessions(std::min(lanes, maximumSessions)), maximumWorkers(maximumSessions), totalBytes(maximumBytes),
      bytesPerSession(sessions ? maximumBytes / sessions : 0) {
    if (!lanes || !maximumSessions || maximumSessions > 8 ||
        maximumBytes < (64ULL << 20) || maximumBytes > (96ULL << 30))
      throw std::invalid_argument("Resident lane aggregate budget is invalid");
  }
  class ExclusiveLease {
   public:
    explicit ExclusiveLease(LaneBudget& budget)
      : budget_(budget), execLock_(budget.execution) {
      std::unique_lock<std::mutex> lock(budget_.liveGateMutex_);
      ++budget_.exclusiveWaiting_;
      budget_.liveGateCv_.wait(lock, [&] {
        return !budget_.exclusiveHeld_ && budget_.liveActive_ == 0;
      });
      --budget_.exclusiveWaiting_;
      budget_.exclusiveHeld_ = true;
    }
    ~ExclusiveLease() {
      {
        std::lock_guard<std::mutex> lock(budget_.liveGateMutex_);
        budget_.exclusiveHeld_ = false;
      }
      budget_.liveGateCv_.notify_all();
    }
    ExclusiveLease(const ExclusiveLease&) = delete;
    ExclusiveLease& operator=(const ExclusiveLease&) = delete;
   private:
    LaneBudget& budget_;
    std::unique_lock<std::mutex> execLock_;
  };
  class LiveLease {
   public:
    LiveLease(LaneBudget& budget, uint32_t maxConcurrent) : budget_(budget) {
      const uint32_t limit = std::max<uint32_t>(1u, maxConcurrent);
      std::unique_lock<std::mutex> lock(budget_.liveGateMutex_);
      budget_.liveGateCv_.wait(lock, [&] {
        return !budget_.exclusiveHeld_ && budget_.exclusiveWaiting_ == 0 &&
               budget_.liveActive_ < limit;
      });
      ++budget_.liveActive_;
    }
    ~LiveLease() {
      {
        std::lock_guard<std::mutex> lock(budget_.liveGateMutex_);
        --budget_.liveActive_;
      }
      budget_.liveGateCv_.notify_all();
    }
    LiveLease(const LiveLease&) = delete;
    LiveLease& operator=(const LiveLease&) = delete;
   private:
    LaneBudget& budget_;
  };
  bool additionalWorkerAvailable(uint32_t lane) const {
    return lane < sessions && uint64_t(sessions) + lane < maximumWorkers;
  }
  uint64_t allocationLimit(uint32_t lane, uint64_t mappingBytes, uint64_t reservedBytes = 0) const {
    if (lane >= sessions)
      throw std::runtime_error("aggregate-gpu-capacity-exhausted: resident session cap");
    if (reservedBytes >= bytesPerSession || mappingBytes >= bytesPerSession - reservedBytes ||
        bytesPerSession - reservedBytes - mappingBytes < (16ULL << 20))
      throw std::runtime_error("aggregate-gpu-capacity-exhausted: resident mapping reservation");
    return bytesPerSession - reservedBytes - mappingBytes;
  }
  void reserveSharedMapping(uint64_t mappingBytes) {
    std::lock_guard<std::mutex> lock(liveGateMutex_);
    if (mappingBytes >= totalBytes || sharedMappingsBytes_ >= totalBytes - mappingBytes ||
        totalBytes - sharedMappingsBytes_ - mappingBytes < (16ULL << 20))
      throw std::runtime_error("aggregate-gpu-capacity-exhausted: resident mapping reservation");
    sharedMappingsBytes_ += mappingBytes;
  }
  uint64_t sharedMappingsBytes() const {
    std::lock_guard<std::mutex> lock(liveGateMutex_);
    return sharedMappingsBytes_;
  }
 private:
  mutable std::mutex liveGateMutex_;
  std::condition_variable liveGateCv_;
  uint32_t liveActive_ = 0;
  uint32_t exclusiveWaiting_ = 0;
  bool exclusiveHeld_ = false;
  uint64_t sharedMappingsBytes_ = 0;
};
}
