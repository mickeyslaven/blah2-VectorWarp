#pragma once

#include "data/CanonicalSignal.h"
#include "data/IqData.h"
#include "data/IqSampleView.h"
#include "data/meta/EventTime.h"
#include "process/spectrum/SpectrumAnalyser.h"
#include <algorithm>
#include <atomic>
#include <complex>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace blah2::spectrum {

// Offloads optional UI reference-spectrum folding, JSON formatting, and socket
// publication onto persistent background thread(s) so the radar CPI consumer
// never blocks on display work or borrows mutable staging buffers across threads.
//
// Linearizable epoch-invalidation commit boundary:
//   `commitMutex_` serializes ONLY:
//     (1) `invalidateEpoch()` (generation increment + non-blocking queue eviction),
//     (2) atomic generation verification + commit-only receiving queue mutation
//         (either `commitEnqueue` / `publish_` when `nonBlockingSink == true`, or
//         bounded 1-slot `outbox_` insertion when `nonBlockingSink == false`).
//   Neither spectrum folding/JSON serialization, slow/blocking socket I/O, nor
//   drop logging (`afterCommit`) ever executes while `commitMutex_` is held, so
//   `invalidateEpoch()` and `stop()` never wait on slow display I/O or stderr.
//
// Allocation safety:
//   Fallible job metadata copies are staged into a heap-allocated `Job` BEFORE
//   reserving `busy_` or swapping the caller's staging buffer, and handed to the
//   worker thread by noexcept `std::unique_ptr<Job>` move. Allocation failures
//   never escape onto the radar CPI thread or terminate a worker thread.
class AsyncSpectrumPublisher {
public:
  struct FrameMetadata {
    uint64_t timestampMs = 0;
    blah2::EventTimeProvenance eventTime{};
    uint64_t sourceEpoch = 0;
  };

  struct Stats {
    uint64_t submitted = 0;
    uint64_t published = 0;
    uint64_t skippedBusy = 0;
    uint64_t suppressedStale = 0;
    uint64_t processErrors = 0;
    uint64_t publishErrors = 0;
    bool busy = false;
    bool outboxQueued = false;
  };

  struct Options {
    bool reserveFloatBuffer = false;
    bool reserveDoubleBuffer = false;
    bool nonBlockingSink = false;
    uint32_t maxWorkers = 1u;
    std::function<void()> onInvalidate{};
    std::function<void()> beforeCommitHook{};
    std::function<std::thread(std::function<void()>)> threadFactory{};
    // Optional commit-only enqueue (executed under commitMutex_) and deferred
    // post-commit action such as drop logging (executed outside commitMutex_).
    std::function<int(const std::string&)> commitEnqueue{};
    std::function<void(int)> afterCommit{};
    // Optional fault-injection hook invoked during fallible job staging before
    // buffer swap or job reservation.
    std::function<void()> beforeStageJobHook{};
  };

  using PublishFn = std::function<void(const std::string&)>;

  AsyncSpectrumPublisher(SpectrumAnalyser& analyser, uint32_t sampleCount,
    PublishFn publish, Options options)
    : analyser_(analyser),
      sampleCount_(sampleCount),
      publish_(std::move(publish)),
      nonBlockingSink_(options.nonBlockingSink),
      maxWorkers_(options.maxWorkers),
      onInvalidate_(std::move(options.onInvalidate)),
      beforeCommitHook_(std::move(options.beforeCommitHook)),
      commitEnqueue_(std::move(options.commitEnqueue)),
      afterCommit_(std::move(options.afterCommit)),
      beforeStageJobHook_(std::move(options.beforeStageJobHook)),
      scratchIq_(sampleCount)
  {
    if (sampleCount_ == 0 || (!publish_ && !(nonBlockingSink_ && commitEnqueue_)))
      throw std::invalid_argument("Invalid async spectrum publisher configuration");
    const auto spawnThread = [&](std::function<void()> entry) -> std::thread {
      if (options.threadFactory) return options.threadFactory(std::move(entry));
      return std::thread(std::move(entry));
    };
    try {
      if (options.reserveFloatBuffer)
        activeFloat_.resize(sampleCount_);
      if (options.reserveDoubleBuffer)
        activeDouble_.resize(sampleCount_);
      if (!nonBlockingSink_)
        sender_ = spawnThread([this] { senderLoop(); });
      worker_ = spawnThread([this] { workerLoop(); });
    } catch (...) {
      stop();
      throw;
    }
  }

  AsyncSpectrumPublisher(SpectrumAnalyser& analyser, uint32_t sampleCount,
    PublishFn publish, bool reserveFloatBuffer = false, uint32_t maxWorkers = 1u)
    : AsyncSpectrumPublisher(analyser, sampleCount, std::move(publish),
        Options{reserveFloatBuffer, false, false, maxWorkers, {}, {}, {}, {}, {}, {}})
  {}

  AsyncSpectrumPublisher(const AsyncSpectrumPublisher&) = delete;
  AsyncSpectrumPublisher& operator=(const AsyncSpectrumPublisher&) = delete;

  ~AsyncSpectrumPublisher() { stop(); }

  // O(1) ownership handoff for native float staging: stages fallible metadata
  // first, then swaps callerBuffer with the publisher's bounded owned spare
  // buffer when idle. Allocation failures leave callerBuffer untouched and
  // return false without throwing onto the radar CPI thread.
  bool trySubmitSwap(std::vector<std::complex<float>>& callerBuffer,
    const FrameMetadata& metadata)
  {
    if (callerBuffer.size() < sampleCount_)
      throw std::invalid_argument("Not enough float samples for async reference spectrum");
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || busy_) {
        ++skippedBusy_;
        return false;
      }
    }

    auto staged = stageJob(Job::Kind::Float, metadata);
    if (!staged) return false;

    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_.load(std::memory_order_acquire) || busy_) {
      ++skippedBusy_;
      return false;
    }
    const std::size_t required = callerBuffer.size();
    if (activeFloat_.size() != required) {
      try {
        activeFloat_.resize(required);
      } catch (...) {
        ++processErrors_;
        return false;
      }
    }
    // Noexcept installation from here onward.
    callerBuffer.swap(activeFloat_);
    staged->generation = generation_.load(std::memory_order_acquire);
    pendingJob_ = std::move(staged);
    busy_ = true;
    ++submitted_;
    lock.unlock();
    cv_.notify_one();
    return true;
  }

  // Bounded copy handoff for float views when the caller retains its buffer.
  bool trySubmitCopy(const std::vector<std::complex<float>>& samples,
    const FrameMetadata& metadata)
  {
    if (samples.size() < sampleCount_)
      throw std::invalid_argument("Not enough float samples for async reference spectrum");
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || busy_) {
        ++skippedBusy_;
        return false;
      }
    }

    auto staged = stageJob(Job::Kind::Float, metadata);
    if (!staged) return false;

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || busy_) {
        ++skippedBusy_;
        return false;
      }
      busy_ = true;
      staged->generation = generation_.load(std::memory_order_acquire);
    }
    PrepareGuard guard(*this);
    try {
      if (activeFloat_.size() != sampleCount_)
        activeFloat_.resize(sampleCount_);
      std::copy_n(samples.data(), sampleCount_, activeFloat_.data());
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++processErrors_;
      return false;
    }
    return commitPreparedJob(std::move(staged), guard);
  }

  // Bounded copy handoff for FP64 capture storage using segmented copy_to().
  bool trySubmitCopy(const IqSampleView& samples, const FrameMetadata& metadata)
  {
    if (samples.size() < sampleCount_)
      throw std::invalid_argument("Not enough FP64 samples for async reference spectrum");
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || busy_) {
        ++skippedBusy_;
        return false;
      }
    }

    auto staged = stageJob(Job::Kind::Double, metadata);
    if (!staged) return false;

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || busy_) {
        ++skippedBusy_;
        return false;
      }
      busy_ = true;
      staged->generation = generation_.load(std::memory_order_acquire);
    }
    PrepareGuard guard(*this);
    try {
      if (activeDouble_.size() != sampleCount_)
        activeDouble_.resize(sampleCount_);
      samples.copy_to(activeDouble_.data(), sampleCount_);
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++processErrors_;
      return false;
    }
    return commitPreparedJob(std::move(staged), guard);
  }

  // Linearizable, non-blocking epoch invalidation: never waits on analysis,
  // slow socket I/O, or drop logging. Evicts any un-dispatched payload queued
  // in the commit boundary so no old-epoch frame can be committed after return.
  void invalidateEpoch() noexcept
  {
    bool evictedOutbox = false;
    {
      std::lock_guard<std::mutex> commitLock(commitMutex_);
      generation_.fetch_add(1, std::memory_order_release);
      if (outbox_.has_value()) {
        outbox_.reset();
        evictedOutbox = true;
      }
      if (onInvalidate_) {
        try {
          onInvalidate_();
        } catch (...) {
        }
      }
    }
    if (evictedOutbox) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        ++suppressedStale_;
      }
      cvDone_.notify_all();
    }
  }

  // Wait for at most the single in-flight spectrum frame (and its queued
  // transport delivery) to finish publishing. Intended for clean finite-replay
  // EOF drain after all CPIs have completed.
  void drain()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    cvDone_.wait(lock, [this] {
      if (stopping_.load(std::memory_order_acquire)) return true;
      if (busy_ || pendingJob_ != nullptr) return false;
      std::lock_guard<std::mutex> commitLock(commitMutex_);
      return !outbox_.has_value() && !sending_;
    });
  }

  // Suppress pending publication and join background threads deterministically.
  void stop() noexcept
  {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire)) return;
      {
        std::lock_guard<std::mutex> commitLock(commitMutex_);
        stopping_.store(true, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_release);
        outbox_.reset();
        if (onInvalidate_) {
          try {
            onInvalidate_();
          } catch (...) {
          }
        }
      }
    }
    cv_.notify_all();
    senderCv_.notify_all();
    cvDone_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (sender_.joinable()) sender_.join();
  }

  Stats stats() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::lock_guard<std::mutex> commitLock(commitMutex_);
    return {submitted_, published_, skippedBusy_, suppressedStale_,
      processErrors_, publishErrors_, busy_ || outbox_.has_value() || sending_,
      outbox_.has_value()};
  }

private:
  struct Job {
    enum class Kind { Float, Double };
    Kind kind = Kind::Float;
    FrameMetadata metadata{};
    uint64_t generation = 0;
  };

  struct CommittedPayload {
    std::string payload;
    uint64_t generation = 0;
  };

  class PrepareGuard {
  public:
    explicit PrepareGuard(AsyncSpectrumPublisher& owner) noexcept : owner_(owner) {}
    void disarm() noexcept { armed_ = false; }
    ~PrepareGuard() {
      if (!armed_) return;
      {
        std::lock_guard<std::mutex> lock(owner_.mutex_);
        owner_.busy_ = false;
      }
      owner_.cvDone_.notify_all();
    }
  private:
    AsyncSpectrumPublisher& owner_;
    bool armed_ = true;
  };

  std::unique_ptr<Job> stageJob(Job::Kind kind, const FrameMetadata& metadata) noexcept
  {
    try {
      if (beforeStageJobHook_) beforeStageJobHook_();
      return std::make_unique<Job>(Job{kind, metadata, 0});
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      ++processErrors_;
      return nullptr;
    }
  }

  bool commitPreparedJob(std::unique_ptr<Job> staged, PrepareGuard& guard) noexcept
  {
    std::unique_lock<std::mutex> lock(mutex_);
    const bool stopping = stopping_.load(std::memory_order_acquire);
    if (stopping || staged->generation != generation_.load(std::memory_order_acquire)) {
      if (!stopping) ++suppressedStale_;
      // Leave guard armed so destructor clears busy_ and notifies cvDone_.
      return false;
    }
    // Noexcept installation; disarm rollback guard only after ownership transfer.
    pendingJob_ = std::move(staged);
    ++submitted_;
    guard.disarm();
    lock.unlock();
    cv_.notify_one();
    return true;
  }

  void workerLoop() noexcept
  {
    while (true) {
      std::unique_ptr<Job> job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] {
          return stopping_.load(std::memory_order_acquire) || pendingJob_ != nullptr;
        });
        if (stopping_.load(std::memory_order_acquire)) break;
        // Noexcept unique_ptr move: zero allocation/copy on worker handoff.
        job = std::move(pendingJob_);
      }

      const uint64_t jobGeneration = job->generation;
      const auto isStaleUnlocked = [&]() noexcept {
        return stopping_.load(std::memory_order_acquire) ||
          jobGeneration != generation_.load(std::memory_order_acquire);
      };

      bool processed = false;
      bool stale = isStaleUnlocked();
      bool processError = false;
      bool publishError = false;
      bool committedToOutbox = false;
      bool replacedOutbox = false;
      bool runAfterCommit = false;
      int commitCode = 0;
      std::string payload;

      if (!stale) {
        try {
          if (job->kind == Job::Kind::Float) {
            analyser_.process(activeFloat_, &scratchIq_, maxWorkers_);
          } else {
            analyser_.process(activeDouble_, &scratchIq_, maxWorkers_);
          }
          processed = true;
        } catch (const std::exception& error) {
          processError = true;
          try {
            std::cerr << "[Spectrum] Background spectrum analysis failed: "
                      << error.what() << '\n';
          } catch (...) {}
        } catch (...) {
          processError = true;
        }
      }

      if (processed) {
        stale = isStaleUnlocked();
        if (!stale) {
          try {
            payload = blah2::annotate_event_time(
              scratchIq_.to_json(job->metadata.timestampMs),
              job->metadata.eventTime);
          } catch (const std::exception& error) {
            processError = true;
            try {
              std::cerr << "[Spectrum] Background spectrum formatting failed: "
                        << error.what() << '\n';
            } catch (...) {}
          } catch (...) {
            processError = true;
          }
        }
      }

      if (processed && !processError && !stale && beforeCommitHook_) {
        try {
          beforeCommitHook_();
        } catch (...) {
          processError = true;
        }
      }

      if (processed && !processError && !stale) {
        std::lock_guard<std::mutex> commitLock(commitMutex_);
        if (stopping_.load(std::memory_order_acquire) ||
            jobGeneration != generation_.load(std::memory_order_acquire)) {
          stale = true;
        } else if (nonBlockingSink_) {
          // Linearization point for non-blocking receiving queues:
          // commit-only queue mutation executes atomically with the generation
          // check under commitMutex_; drop logging runs outside commitMutex_.
          try {
            if (commitEnqueue_) {
              commitCode = commitEnqueue_(payload);
              runAfterCommit = static_cast<bool>(afterCommit_);
            } else {
              publish_(payload);
            }
          } catch (const std::exception& error) {
            publishError = true;
            try {
              std::cerr << "[Spectrum] Background spectrum publish failed: "
                        << error.what() << '\n';
            } catch (...) {}
          } catch (...) {
            publishError = true;
          }
        } else {
          // Linearization point for blocking transports: atomic enqueue into
          // the bounded 1-slot outbox under commitMutex_. Slow I/O runs on
          // sender_ outside commitMutex_.
          replacedOutbox = outbox_.has_value();
          outbox_.emplace(CommittedPayload{std::move(payload), jobGeneration});
          committedToOutbox = true;
        }
      }

      // Deferred post-commit work (e.g. stderr drop logging) runs strictly
      // outside commitMutex_ so invalidateEpoch() and stop() never wait on it.
      if (runAfterCommit) {
        try {
          afterCommit_(commitCode);
        } catch (...) {
        }
      }

      if (committedToOutbox)
        senderCv_.notify_one();

      job.reset();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (replacedOutbox) ++skippedBusy_;
        if (stale && !processError && !publishError) ++suppressedStale_;
        else if (processError) ++processErrors_;
        else if (publishError) ++publishErrors_;
        else if (nonBlockingSink_) ++published_;
        busy_ = false;
      }
      cvDone_.notify_all();
    }
  }

  void senderLoop() noexcept
  {
    while (true) {
      std::string payload;
      bool stale = false;
      {
        std::unique_lock<std::mutex> commitLock(commitMutex_);
        senderCv_.wait(commitLock, [this] {
          return stopping_.load(std::memory_order_acquire) || outbox_.has_value();
        });
        if (stopping_.load(std::memory_order_acquire)) break;
        CommittedPayload item = std::move(*outbox_);
        outbox_.reset();
        if (item.generation != generation_.load(std::memory_order_acquire)) {
          stale = true;
        } else {
          payload = std::move(item.payload);
          sending_ = true;
        }
      }

      if (stale) {
        {
          std::lock_guard<std::mutex> lock(mutex_);
          ++suppressedStale_;
        }
        cvDone_.notify_all();
        continue;
      }

      bool publishError = false;
      try {
        publish_(payload);
      } catch (const std::exception& error) {
        publishError = true;
        try {
          std::cerr << "[Spectrum] Background spectrum publish failed: "
                    << error.what() << '\n';
        } catch (...) {}
      } catch (...) {
        publishError = true;
      }

      {
        std::lock_guard<std::mutex> lock(mutex_);
        {
          std::lock_guard<std::mutex> commitLock(commitMutex_);
          sending_ = false;
        }
        if (publishError) ++publishErrors_;
        else ++published_;
      }
      cvDone_.notify_all();
    }
  }

  SpectrumAnalyser& analyser_;
  uint32_t sampleCount_ = 0;
  PublishFn publish_;
  bool nonBlockingSink_ = false;
  uint32_t maxWorkers_ = 1u;
  std::function<void()> onInvalidate_;
  std::function<void()> beforeCommitHook_;
  std::function<int(const std::string&)> commitEnqueue_;
  std::function<void(int)> afterCommit_;
  std::function<void()> beforeStageJobHook_;
  IqData scratchIq_;
  std::vector<std::complex<float>> activeFloat_;
  std::vector<std::complex<double>> activeDouble_;

  // Lock ordering: whenever both are acquired, lock mutex_ before commitMutex_.
  mutable std::mutex mutex_;
  mutable std::mutex commitMutex_;
  std::condition_variable cv_;
  std::condition_variable senderCv_;
  std::condition_variable cvDone_;
  std::atomic<uint64_t> generation_{0};
  std::atomic<bool> stopping_{false};
  bool busy_ = false;
  bool sending_ = false;
  std::unique_ptr<Job> pendingJob_;
  std::optional<CommittedPayload> outbox_;

  uint64_t submitted_ = 0;
  uint64_t published_ = 0;
  uint64_t skippedBusy_ = 0;
  uint64_t suppressedStale_ = 0;
  uint64_t processErrors_ = 0;
  uint64_t publishErrors_ = 0;

  std::thread worker_;
  std::thread sender_;
};

} // namespace blah2::spectrum
