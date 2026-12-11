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
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace blah2::spectrum {

// Offloads optional UI reference-spectrum folding, JSON formatting, and socket
// publication onto one persistent background worker so the radar CPI consumer
// never blocks on display work or borrows mutable staging buffers across threads.
// At most one bounded owned CPI buffer is in flight; requests arriving while
// busy are skipped/coalesced immediately.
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
  };

  using PublishFn = std::function<void(const std::string&)>;
  using HookFn = std::function<void()>;

  AsyncSpectrumPublisher(SpectrumAnalyser& analyser, uint32_t sampleCount,
    PublishFn publish, bool reserveFloatBuffer = false, uint32_t maxWorkers = 1u,
    HookFn afterAnalyzeHook = {})
    : analyser_(analyser),
      sampleCount_(sampleCount),
      publish_(std::move(publish)),
      afterAnalyzeHook_(std::move(afterAnalyzeHook)),
      maxWorkers_(maxWorkers),
      scratchIq_(sampleCount)
  {
    if (sampleCount_ == 0 || !publish_)
      throw std::invalid_argument("Invalid async spectrum publisher configuration");
    if (reserveFloatBuffer)
      activeFloat_.resize(sampleCount_);
    worker_ = std::thread([this] { workerLoop(); });
  }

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
    job_ = Job{Job::Kind::Float, metadata, generation_.load(std::memory_order_relaxed)};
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
      jobGeneration = generation_.load(std::memory_order_relaxed);
    }
    PrepareGuard guard(*this);
    if (activeFloat_.size() != sampleCount_)
      activeFloat_.resize(sampleCount_);
    std::copy_n(samples.data(), sampleCount_, activeFloat_.data());
    guard.disarm();
    return commitPreparedJob(Job::Kind::Float, metadata, jobGeneration);
  }

  // Bounded copy handoff for FP64 capture storage.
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
      jobGeneration = generation_.load(std::memory_order_relaxed);
    }
    PrepareGuard guard(*this);
    if (activeDouble_.size() != sampleCount_)
      activeDouble_.resize(sampleCount_);
    for (uint32_t i = 0; i < sampleCount_; ++i)
      activeDouble_[i] = samples[i];
    guard.disarm();
    return commitPreparedJob(Job::Kind::Double, metadata, jobGeneration);
  }

  // Non-blocking epoch invalidation: any in-flight job from an earlier epoch
  // will discard its output before publishing.
  void invalidateEpoch() noexcept
  {
    std::lock_guard<std::mutex> lock(mutex_);
    generation_.fetch_add(1, std::memory_order_release);
  }

  // Wait for at most the single in-flight spectrum frame to finish publishing.
  // Intended for clean finite-replay EOF drain after all CPIs have completed.
  void drain()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    cvDone_.wait(lock, [this] {
      return stopping_.load(std::memory_order_acquire) || (!busy_ && !hasJob_);
    });
  }

  // Suppress pending publication and join the background worker deterministically.
  void stop() noexcept
  {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_.load(std::memory_order_acquire)) return;
      stopping_.store(true, std::memory_order_release);
      generation_.fetch_add(1, std::memory_order_release);
    }
    cv_.notify_all();
    cvDone_.notify_all();
    if (worker_.joinable()) worker_.join();
  }

  Stats stats() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return {submitted_, published_, skippedBusy_, suppressedStale_,
      processErrors_, publishErrors_, busy_};
  }

private:
  struct Job {
    enum class Kind { Float, Double };
    Kind kind = Kind::Float;
    FrameMetadata metadata{};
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

      const auto isStale = [&]() noexcept {
        return stopping_.load(std::memory_order_acquire) ||
          job.generation != generation_.load(std::memory_order_acquire);
      };

      bool processed = false;
      bool stale = isStale();
      bool processError = false;
      bool publishError = false;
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

      if (processed && afterAnalyzeHook_) {
        try {
          afterAnalyzeHook_();
        } catch (...) {
          processError = true;
        }
      }

      if (processed) {
        stale = isStale();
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

      if (processed && !processError && !stale) {
        stale = isStale();
        if (!stale) {
          try {
            publish_(payload);
          } catch (const std::exception& error) {
            publishError = true;
            std::cerr << "[Spectrum] Background spectrum publish failed: "
                      << error.what() << '\n';
          } catch (...) {
            publishError = true;
          }
        }
      }

      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stale && !processError && !publishError) ++suppressedStale_;
        else if (processError) ++processErrors_;
        else if (publishError) ++publishErrors_;
        else ++published_;
        busy_ = false;
      }
      cvDone_.notify_all();
    }
  }

  SpectrumAnalyser& analyser_;
  uint32_t sampleCount_ = 0;
  PublishFn publish_;
  HookFn afterAnalyzeHook_;
  uint32_t maxWorkers_ = 1u;
  IqData scratchIq_;
  std::vector<std::complex<float>> activeFloat_;
  std::vector<std::complex<double>> activeDouble_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable cvDone_;
  std::atomic<uint64_t> generation_{0};
  std::atomic<bool> stopping_{false};
  bool busy_ = false;
  bool hasJob_ = false;
  Job job_{};

  uint64_t submitted_ = 0;
  uint64_t published_ = 0;
  uint64_t skippedBusy_ = 0;
  uint64_t suppressedStale_ = 0;
  uint64_t processErrors_ = 0;
  uint64_t publishErrors_ = 0;

  std::thread worker_;
};

} // namespace blah2::spectrum
