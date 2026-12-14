/// @file Cr8.h
/// @brief Experimental Dragon Labs CR-8 (8-channel coherent SDR via libdlcr) capture source.
/// @details Dragon Labs CR-8 (8 channels) — experimental support. Please contact
/// the VectorWarp developers if you encounter any issues.
///
/// Separate from KrakenSDR (5-channel Heimdall receiver). This adapter binds
/// to the Dragon Labs libdlcr C API and fails closed on incompatible driver
/// sample-rate contracts (e.g. v0.3.0 DLCR_SAMPLE_RATE=25e6 vs cr8-host-preview
/// 12.5e6 complex), unimplemented channel enable/disable calls, or non-coherent
/// tuning. It never claims hardware qualification, lossless continuity from
/// drops==0 alone, or driver-verified phase calibration.

#ifndef BLAH2_CAPTURE_CR8_H
#define BLAH2_CAPTURE_CR8_H

#include "capture/Source.h"
#include "capture/cr8/Cr8Api.h"
#include "data/IqData.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace blah2 { struct Cr8TestAccess; }

class Cr8 : public Source
{
  friend struct blah2::Cr8TestAccess;
public:
  static constexpr std::size_t MIN_CHANNELS = 2;
  static constexpr std::size_t MAX_CHANNELS = DLCR_CHANNEL_COUNT;
  /// Verified cr8-host-preview/dlcr.h complex IQ sample rate (12.5 MS/s).
  /// libdlcr v0.3.0/dlcr.h declared 25e6 (real ADC clock macro) and is rejected
  /// by the fail-closed rate contract gate.
  static constexpr uint32_t COMPLEX_SAMPLE_RATE_HZ = 12500000;
  static constexpr uint32_t MIN_FREQ_HZ = 25000000;
  static constexpr uint32_t MAX_FREQ_HZ = 1750000000;
  /// Actual libdlcr v0.3.0 unpack_worker block size: (1024 * 2040) / 24 = 87040 samples/channel.
  static constexpr std::size_t DEFAULT_CALLBACK_SAMPLES = 87040;
  static constexpr std::size_t DEFAULT_RING_BLOCKS = 16;

  struct Settings {
    std::string serial;
    std::string clockSource = "internal";
    bool useStageGains = false;
    int gain = 20;
    int gainLna = 8;
    int gainMixer = 6;
    int gainVga = 6;
    bool requireCoherent = true;
    std::size_t callbackBufferSamples = DEFAULT_CALLBACK_SAMPLES;
    std::size_t ringBlocks = DEFAULT_RING_BLOCKS;
  };

  struct Telemetry {
    uint64_t callbacksReceived = 0;
    uint64_t samplesReceivedPerChannel = 0;
    uint64_t samplesPublishedPerChannel = 0;
    uint64_t driverReportedDrops = 0;
    uint64_t ringOverflows = 0;
    uint64_t fifoOverflows = 0;
    uint64_t malformedCallbacks = 0;
    uint64_t callbackExceptions = 0;
    uint64_t retuneStaleDropped = 0;
    uint64_t discontinuities = 0;
    uint64_t retunes = 0;
    uint64_t resets = 0;
    uint64_t currentEpoch = 0;
  };

  Cr8(std::string type, uint32_t fc, uint32_t fs, std::string path,
    bool* saveIq, std::size_t channelCount, Settings settings);

  Cr8(std::string type, uint32_t fc, uint32_t fs, std::string path,
    bool* saveIq, std::size_t channelCount, Settings settings,
    const blah2::cr8::DriverApi& driverApi);

  ~Cr8() override;

  void start() override;
  void stop() override;
  void process(IqData* buffer1, IqData* buffer2) override;
  void process(const std::vector<IqData*>& buffers) override;

  /// Coherently retune active channels and force an explicit capture epoch bump
  /// so pre-retune and post-retune IQ are never spliced.
  void retune(uint32_t newFc);

  /// Explicitly reset the capture epoch (e.g. external sync/recalibration boundary).
  void request_reset(const std::string& reason);

  Source::SampleTimePosition sample_time_position() const override;
  std::string recording_provenance_json() const override;
  std::vector<double> recording_applied_gain_db() const override { return {}; }
  std::string recording_gain_provenance() const override { return "unavailable-no-libdlcr-readback"; }

  std::string startup_receipt_json() const;
  std::string health_json() const;
  Telemetry telemetry() const;

private:
  struct SessionProvenanceSnapshot {
    std::string serial;
    bool devInfoAvailable = false;
  };

  struct QueuedBlock {
    bool isDiscontinuity = false;
    bool epochAlreadyAdvanced = false;
    uint64_t sessionGeneration = 0;
    uint64_t discontinuityEpoch = 0;
    std::string discontinuityReason;
    std::size_t count = 0;
    blah2::IqBlock channels;
  };

  static void callback_trampoline(dlcr_complex_t* samples[DLCR_CHANNEL_COUNT],
    size_t count, size_t drops, void* ctx);
  void handle_samples(dlcr_complex_t* samples[DLCR_CHANNEL_COUNT],
    size_t count, size_t drops) noexcept;
  void enqueue_discontinuity_locked(const char* fallbackReason, std::string reason,
    bool discardStaleData);
  void recycle_data_blocks_locked();
  void clear_buffers(const std::vector<IqData*>& buffers, bool advanceProcessingEpoch);
  void close_device_unlocked() noexcept;
  std::shared_ptr<const SessionProvenanceSnapshot> load_provenance_snapshot() const;

  std::size_t channelCount_ = 8;
  Settings settings_;
  blah2::cr8::DriverApi api_;
  dlcr_channel_t channelMask_ = DLCR_CHAN_ALL;
  dlcr_clock_t clockEnum_ = DLCR_CLOCK_INTERNAL;

  // Strict lock hierarchy (acyclic DAG across Cr8, IqData, and Source::recordingMutex):
  //   controlMutex_ -> publishMutex_ -> callbackStateMutex_ -> queueMutex_
  //   controlMutex_ -> provenanceMutex_ (leaf)
  //   buffers[0..N-1] -> publishMutex_ -> Source::recordingMutex -> provenanceMutex_ (leaf)
  // Note: controlMutex_ never locks buffers or Source::recordingMutex;
  //       recording_provenance_json() and sample_time_position() acquire ONLY leaf provenanceMutex_.
  mutable std::mutex controlMutex_;
  mutable std::mutex publishMutex_;
  mutable std::mutex provenanceMutex_;
  std::shared_ptr<const SessionProvenanceSnapshot> provenanceSnapshot_;
  dlcr_t* dev_ = nullptr;
  bool streaming_ = false;
  bool hasStartedOnce_ = false;
  std::string resolvedSerial_;
  dlcr_dev_info_t devInfo_{};
  bool devInfoAvailable_ = false;
  std::string startupReceiptJson_;

  // Callback in-flight barrier & retune generation state.
  mutable std::mutex callbackStateMutex_;
  std::condition_variable inFlightCv_;
  uint64_t retuneGeneration_ = 0;
  std::size_t inFlightCallbacks_ = 0;
  bool retuneInProgress_ = false;
  // Test-only hooks (always nullptr/false in production).
  void (*testCopyHook_)(void*) = nullptr;
  void* testCopyHookCtx_ = nullptr;
  std::atomic<bool> testForceCallbackException_{false};

  std::atomic<bool> running_{false};
  std::atomic<bool> samplePositionAvailable_{false};
  std::atomic<uint64_t> sampleEpoch_{0};
  std::atomic<uint64_t> nextEpochSample_{0};
  std::atomic<bool> callbackFaultPending_{false};
  std::atomic<uint64_t> activeSessionGeneration_{0};
  std::atomic<uint64_t> stopGeneration_{0};

  mutable std::mutex queueMutex_;
  std::condition_variable queueCv_;
  bool queueStopped_ = false;
  std::string queueSerialSnapshot_;
  std::deque<QueuedBlock> queue_;
  std::vector<blah2::IqBlock> freePool_;
  bool pendingOverflowDiscontinuity_ = false;

  std::atomic<uint64_t> callbacksReceived_{0};
  std::atomic<uint64_t> samplesReceived_{0};
  std::atomic<uint64_t> samplesPublished_{0};
  std::atomic<uint64_t> driverReportedDrops_{0};
  std::atomic<uint64_t> ringOverflows_{0};
  std::atomic<uint64_t> fifoOverflows_{0};
  std::atomic<uint64_t> malformedCallbacks_{0};
  std::atomic<uint64_t> callbackExceptions_{0};
  std::atomic<uint64_t> retuneStaleDropped_{0};
  std::atomic<uint64_t> discontinuities_{0};
  std::atomic<uint64_t> retunes_{0};
  std::atomic<uint64_t> resets_{0};
};

#endif
