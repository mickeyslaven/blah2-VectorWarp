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
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace blah2::spectrum {

// Offloads optional UI reference-spectrum folding, JSON formatting, and socket
// publication onto persistent background thread(s) so the radar CPI consumer
// never blocks on display work or borrows mutable staging buffers across threads.
//
// Linearizable epoch-invalidation commit boundary:
//   `commitMutex_` serializes ONLY:
//     (1) `invalidateEpoch()` (generation increment + non-blocking queue eviction),
//     (2) atomic generation verification + non-blocking commit into the receiving
//         queue (directly into a non-blocking sink when `nonBlockingSink == true`,
//         or into the bounded 1-slot `outbox_` drained asynchronously by `sender_`
//         when `nonBlockingSink == false`).
//   Neither spectrum folding/JSON serialization nor slow/blocking socket I/O ever
//   executes while `commitMutex_` is held, so `invalidateEpoch()` is always O(1)
//   and never blocks the CPI thread on slow socket I/O. Once `invalidateEpoch()`
//   returns, no older-epoch payload can be newly committed/enqueued.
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
      scratchIq_(sampleCount)
  {
    if (sampleCount_ == 0 || !publish_)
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
        Options{reserveFloatBuffer, false, false, maxWorkers, {}, {}, {}})
  {}

  AsyncSpectrumPublisher(const AsyncSpectrumPublisher&) = delete;
  AsyncSpectrumPublisher& operator=(const AsyncSpectrumPublisher&) = delete;

  ~AsyncSpectrumPublisher() { stop(); }

  // O(1) ownership handoff for native float staging: swaps callerBuffer with
  // the publisher's bounded owned spare buffer when idle. Never mutates or
  // borrows callerBuffer once returned; skips immediately when busy.
  bool trySubmitSwap(std::vector<std::complex<float>>& callerBuffer,
    const FrameMetadata& metadata)
  {
    if (callerBuffer.size() < sampleCount_)
      throw std::invalid_argument("Not enough float samples for async reference spectrum");
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_.load(std::memory_order_acquire) || busy_) {
      ++skippedBusy_;
      return false;
    }
    const std::size_t required = callerBuffer.size();
    if (activeFloat_.size() != required)
      activeFloat_.resize(required);
    callerBuffer.swap(activeFloat_);
    job_ = Job{Job::Kind::Float, metadata, generation_.load(std::memory_order_acquire)};
    busy_ = true;
    hasJob_ = true;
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
    uint64_t jobGeneration = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || busy_) {
        ++skippedBusy_;
        return false;
      }
      busy_ = true;
      jobGeneration = generation_.load(std::memory_order_acquire);
    }
    PrepareGuard guard(*this);
    if (activeFloat_.size() != sampleCount_)
      activeFloat_.resize(sampleCount_);
    std::copy_n(samples.data(), sampleCount_, activeFloat_.data());
    guard.disarm();
    return commitPreparedJob(Job::Kind::Float, metadata, jobGeneration);
  }

  // Bounded copy handoff for FP64 capture storage using segmented copy_to().
  bool trySubmitCopy(const IqSampleView& samples, const FrameMetadata& metadata)
  {
    if (samples.size() < sampleCount_)
      throw std::invalid_argument("Not enough FP64 samples for async reference spectrum");
    uint64_t jobGeneration = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire) || busy_) {
        ++skippedBusy_;
        return false;
      }
      busy_ = true;
      jobGeneration = generation_.load(std::memory_order_acquire);
    }
    PrepareGuard guard(*this);
    if (activeDouble_.size() != sampleCount_)
      activeDouble_.resize(sampleCount_);
    samples.copy_to(activeDouble_.data(), sampleCount_);
    guard.disarm();
    return commitPreparedJob(Job::Kind::Double, metadata, jobGeneration);
  }

  // Linearizable, non-blocking epoch invalidation: never waits on analysis or
  // slow socket I/O. Evicts any un-dispatched payload queued in the commit
  // boundary so no old-epoch frame can be committed after this call returns.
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
      if (busy_ || hasJob_) return false;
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

  bool commitPreparedJob(Job::Kind kind, const FrameMetadata& metadata,
    uint64_t jobGeneration)
  {
    std::unique_lock<std::mutex> lock(mutex_);
    const bool stopping = stopping_.load(std::memory_order_acquire);
    if (stopping || jobGeneration != generation_.load(std::memory_order_acquire)) {
      if (!stopping) ++suppressedStale_;
      busy_ = false;
      lock.unlock();
      cvDone_.notify_all();
      return false;
    }
    job_ = Job{kind, metadata, jobGeneration};
    hasJob_ = true;
    ++submitted_;
    lock.unlock();
    cv_.notify_one();
    return true;
  }

  void workerLoop()
  {
    while (true) {
      Job job{};
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] {
          return stopping_.load(std::memory_order_acquire) || hasJob_;
        });
        if (stopping_.load(std::memory_order_acquire)) break;
        job = job_;
        hasJob_ = false;
      }

      const auto isStaleUnlocked = [&]() noexcept {
        return stopping_.load(std::memory_order_acquire) ||
          job.generation != generation_.load(std::memory_order_acquire);
      };

      bool processed = false;
      bool stale = isStaleUnlocked();
      bool processError = false;
      bool publishError = false;
      bool committedToOutbox = false;
      bool replacedOutbox = false;
      std::string payload;

      if (!stale) {
        try {
          if (job.kind == Job::Kind::Float) {
            analyser_.process(activeFloat_, &scratchIq_, maxWorkers_);
          } else {
            analyser_.process(activeDouble_, &scratchIq_, maxWorkers_);
          }
          processed = true;
        } catch (const std::exception& error) {
          processError = true;
          std::cerr << "[Spectrum] Background spectrum analysis failed: "
                    << error.what() << '\n';
        } catch (...) {
          processError = true;
        }
      }

      if (processed) {
        stale = isStaleUnlocked();
        if (!stale) {
          try {
            payload = blah2::annotate_event_time(
              scratchIq_.to_json(job.metadata.timestampMs),
              job.metadata.eventTime);
          } catch (const std::exception& error) {
            processError = true;
            std::cerr << "[Spectrum] Background spectrum formatting failed: "
                      << error.what() << '\n';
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
            job.generation != generation_.load(std::memory_order_acquire)) {
          stale = true;
        } else if (nonBlockingSink_) {
          // Linearization point for non-blocking receiving queues (e.g. asyncLive Socket):
          // enqueue executes atomically with the generation check under commitMutex_.
          try {
            publish_(payload);
          } catch (const std::exception& error) {
            publishError = true;
            std::cerr << "[Spectrum] Background spectrum publish failed: "
                      << error.what() << '\n';
          } catch (...) {
            publishError = true;
          }
        } else {
          // Linearization point for blocking transports: atomic enqueue into the
          // bounded 1-slot outbox under commitMutex_. Slow I/O runs on sender_
          // outside commitMutex_.
          replacedOutbox = outbox_.has_value();
          outbox_.emplace(CommittedPayload{std::move(payload), job.generation});
          committedToOutbox = true;
        }
      }

      if (committedToOutbox)
        senderCv_.notify_one();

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

  void senderLoop()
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
        auto item = std::move(*outbox_);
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
        std::cerr << "[Spectrum] Background spectrum publish failed: "
                  << error.what() << '\n';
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
  bool hasJob_ = false;
  bool sending_ = false;
  Job job_{};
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
