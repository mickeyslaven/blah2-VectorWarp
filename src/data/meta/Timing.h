/// @file Timing.h
/// @class Timing
/// @brief A class to store timing statistics.
/// @author 30hours

#ifndef TIMING_H
#define TIMING_H

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <stdint.h>
#include <vector>
#include <string>
#include "process/ambiguity/AccelerationStatus.h"
#include "process/analysis/MultiIlluminatorHealth.h"

class Timing
{
private:
  /// @brief Start time (POSIX ms).
  uint64_t tStart;

  /// @brief Current time (POSIX ms).
  uint64_t tNow = 0;

  /// @brief Number of CPI's.
  uint64_t n;

  /// @brief Time since first CPI (ms).
  uint64_t uptime = 0;

  /// @brief Time differences (ms).
  std::vector<double> time;

  /// @brief Names of time differences.
  std::vector<std::string> name;
  blah2::AccelerationStatus acceleration;
  bool ambiguityExecutionSet = false;
  bool ambiguityGpuExecuted = false, ambiguityCpuExecuted = false;
  blah2::AccelerationStatus widebandAcceleration;
  bool widebandAccelerationSet = false;
  bool widebandExecutionSet = false;
  bool widebandGpuExecuted = false;
  bool widebandCpuExecuted = false;
  blah2::AccelerationStatus clutterAcceleration;
  bool clutterExecutionSet = false;
  bool clutterGpuExecuted = false;
  bool clutterCpuExecuted = false;
  struct ClutterMetrics {
    bool available = false;
    bool referenceAvailable = false;
    double ccrDb = 0;
    double prePowerDb = 0;
    double postPowerDb = 0;
    double referencePowerDb = 0;
    double directPathIsolationDb = 0;
    uint32_t channelCount = 0;
  };
  ClutterMetrics clutterMetrics{};
  std::vector<uint64_t> captureBacklogSamples;
  std::vector<uint64_t> captureDroppedSamples;
  std::vector<uint64_t> capturePeakBacklogSamples;
  std::vector<uint64_t> captureBoundaryDiscardedSamples;
  std::vector<uint64_t> captureStopDiscardedSamples;
  uint32_t captureStorageBytesPerSample = 0;
  uint64_t captureConfiguredSamplesPerChannel = 0;
  bool captureSamplePositionAvailable = false;
  uint64_t captureEpoch = 0;
  uint64_t captureFirstEpochSample = 0;
  uint64_t captureEndEpochSample = 0;
  bool inputDiscontinuity = false;
  bool captureTerminal = false;
  std::vector<blah2::multi_illuminator::LaneHealthStatus> multiLaneHealth;
public:
  struct LiveOutputDropMetric {
    std::string channel;
    uint64_t dropped = 0;
    uint64_t overwritten = 0;
    uint64_t writeFailed = 0;
    uint64_t oversized = 0;
    uint64_t reconnects = 0;
  };
private:
  std::vector<LiveOutputDropMetric> liveOutputDrops;

  // Inclusive consumer-cycle diagnostics, not DSP stage receipts. A cycle is
  // closed on the next loop entry, after publication and local destruction.
  // Constant-size totals let sparse monitors recover interval means instead
  // of mistaking the current CPI for a representative processing average.
  using CycleClock = std::chrono::steady_clock;
  struct CycleMetric {
    uint64_t samples = 0;
    double latest = 0, total = 0, maximum = 0;
    void observe(double milliseconds) noexcept {
      ++samples; latest = milliseconds; total += milliseconds;
      maximum = std::max(maximum, milliseconds);
    }
  };
  std::array<CycleMetric, 6> processingCycleMetrics{};
  uint64_t processingOver500Ms = 0;
  std::array<CycleClock::time_point, 4> pendingCycle{};
  CycleClock::time_point previousCycleEnd{};
  bool processingCyclePending = false, havePreviousCycleEnd = false;
  uint64_t pendingCycleNCpi = 0, pendingCycleTimestamp = 0;
  uint64_t completedCycleNCpi = 0, completedCycleTimestamp = 0;

public:
  // Observation-only release evidence. Decimal strings on the wire preserve
  // uint64 through JavaScript; receiver/module layouts are unchanged.
  struct CaptureEvidence {
    bool available = false;
    uint64_t epoch = 0, discontinuities = 0, requalifications = 0;
    uint64_t retiredCpis = 0, retiredSamples = 0;
    std::size_t lanes = 0;
    std::array<uint64_t, 16> accepted{}, dropped{}, discarded{};
  };
private:
  struct CycleEvidence {
    uint64_t sequence = 0, startNs = 0, endNs = 0, drainBatches = 0;
    const char* outcome = "rejected";
    CaptureEvidence before, after;
  };
  std::array<CycleEvidence, 8> cycleEvidence{};
  CycleEvidence pendingEvidence;
  uint64_t evidenceSequence = 0, anchorMonoNs = 0, anchorUtcNs = 0;
  const char* evidenceFault = "";
  bool evidencePending = false;

public:
  /// @brief Constructor.
  /// @param tStart Start time (POSIX ms).
  /// @return The object.
  Timing(uint64_t tStart);

  /// @brief Update the time differences and names.
  /// @param tNow Current time (POSIX ms).
  /// @param time Vector of time differences (ms).
  /// @param name Vector of time difference names.
  /// @return Void.
  void update(uint64_t tNow, std::vector<double> time, std::vector<std::string> name);

  /// @brief Generate JSON of the map and metadata.
  /// @return JSON string.
  std::string to_json();
  std::string to_json(bool evidenceOnly);

  // Only a successfully published ordinary multi-lane CPI is recorded. Its
  // diagnostics appear in a later publication with explicit completed-CPI
  // identity; these calls never change the existing instantaneous cpi metric.
  void record_processing_cycle(CycleClock::time_point start,
    CycleClock::time_point pipelineStart, CycleClock::time_point pipelineEnd,
    CycleClock::time_point publicationEnd) noexcept;
  void complete_processing_cycle(CycleClock::time_point end) noexcept;
  void record_drained_processing_cycle(CycleClock::time_point start,
    CycleClock::time_point pipelineStart, CycleClock::time_point pipelineEnd,
    CycleClock::time_point publicationEnd) noexcept;
  void complete_drained_processing_cycle(CycleClock::time_point end) noexcept;
  uint64_t completed_processing_cycles() const noexcept { return processingCycleMetrics[4].samples; }
  bool processing_evidence_pending() const noexcept { return evidencePending; }
  void begin_processing_evidence(CycleClock::time_point start,
    const CaptureEvidence& capture) noexcept;
  void processing_evidence_outcome(const char* outcome) noexcept;
  void processing_evidence_drain() noexcept { ++pendingEvidence.drainBatches; }
  void complete_processing_evidence(CycleClock::time_point end,
    const CaptureEvidence& capture) noexcept;
  uint64_t capture_sample_sum(std::initializer_list<uint64_t> values);
  void fail_processing_evidence(const char* reason) noexcept {
    if (!*evidenceFault) evidenceFault = reason;
  }
  void set_acceleration(const blah2::AccelerationStatus& value) {
    acceleration = value; ambiguityExecutionSet = false;
  }
  void set_acceleration(const blah2::AccelerationStatus& value,
      bool gpuExecuted, bool cpuExecuted) {
    acceleration = value; ambiguityExecutionSet = true;
    ambiguityGpuExecuted = gpuExecuted; ambiguityCpuExecuted = cpuExecuted;
  }
  void set_wideband_acceleration(const blah2::AccelerationStatus& value) {
    widebandAcceleration = value;
    widebandAccelerationSet = true;
    widebandExecutionSet = false;
  }
  void set_wideband_acceleration(const blah2::AccelerationStatus& value,
      bool gpuExecuted, bool cpuExecuted) {
    widebandAcceleration = value;
    widebandAccelerationSet = true;
    widebandExecutionSet = true;
    widebandGpuExecuted = gpuExecuted;
    widebandCpuExecuted = cpuExecuted;
  }
  void set_clutter_acceleration(const blah2::AccelerationStatus& value,
    bool gpuExecuted, bool cpuExecuted) {
    clutterAcceleration = value;
    clutterExecutionSet = true;
    clutterGpuExecuted = gpuExecuted;
    clutterCpuExecuted = cpuExecuted;
  }
  void set_clutter_metrics(bool available, double ccrDb, double prePowerDb,
    double postPowerDb, double referencePowerDb, double directPathIsolationDb,
    uint32_t channelCount, bool referenceAvailable = false) {
    clutterMetrics = {available, referenceAvailable, ccrDb, prePowerDb, postPowerDb,
      referencePowerDb, directPathIsolationDb, channelCount};
  }
  void set_capture_queues(std::vector<uint64_t> backlog,
    std::vector<uint64_t> dropped) {
    captureBacklogSamples = std::move(backlog);
    captureDroppedSamples = std::move(dropped);
  }
  void set_multi_lane_health(
      std::vector<blah2::multi_illuminator::LaneHealthStatus> health) {
    multiLaneHealth = std::move(health);
  }
  void set_live_output_drops(std::vector<LiveOutputDropMetric> drops) {
    liveOutputDrops = std::move(drops);
  }
  void observe_capture_peak(const std::vector<uint64_t>& backlog) {
    if (capturePeakBacklogSamples.size() < backlog.size())
      capturePeakBacklogSamples.resize(backlog.size());
    for (std::size_t channel = 0; channel < backlog.size(); ++channel)
      capturePeakBacklogSamples[channel] = std::max(
        capturePeakBacklogSamples[channel], backlog[channel]);
  }
  void set_capture_discard_accounting(std::vector<uint64_t> boundary,
    std::vector<uint64_t> stopped) {
    captureBoundaryDiscardedSamples = std::move(boundary);
    captureStopDiscardedSamples = std::move(stopped);
  }
  void set_capture_storage_contract(uint32_t bytesPerSample,
    uint64_t configuredSamplesPerChannel) {
    captureStorageBytesPerSample = bytesPerSample;
    captureConfiguredSamplesPerChannel = configuredSamplesPerChannel;
  }
  void set_capture_sample_position(bool available, uint64_t epoch,
    uint64_t first, uint64_t end) {
    captureSamplePositionAvailable = available;
    captureEpoch = epoch;
    captureFirstEpochSample = first;
    captureEndEpochSample = end;
  }
  void set_input_discontinuity(bool value) { inputDiscontinuity = value; }
  void clear_execution() {
    ambiguityExecutionSet = widebandExecutionSet = clutterExecutionSet = false;
    ambiguityGpuExecuted = ambiguityCpuExecuted = false;
    widebandGpuExecuted = widebandCpuExecuted = false;
    clutterGpuExecuted = clutterCpuExecuted = false;
    clutterMetrics = {};
  }
  void set_capture_terminal(bool value) {
    captureTerminal = value;
    if (value) clear_execution();
  }

};

#endif
