#pragma once

#include "data/IqSampleView.h"
#include "process/conditioning/Atsc8VsbCodec.h"

#include <complex>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace blah2::conditioning {

// True full ATSC 1.0 8-VSB demodulator, multipath/ghost-cancelling equalizer,
// 12-way trellis Viterbi + RS(207,187) FEC decoder, and clean 8-VSB reference
// remodulator for passive radar.
//
// Physical requirement: full 6.0 MHz ATSC 1.0 channel capture (sampleRateHz >= 6,000,000 Hz).
// For lanes narrower than 6.0 MHz, process() fails closed cleanly with
// reason = "insufficient_bandwidth_for_8vsb_remod" and leaves outputs untouched.
class AtscFullRemodulator {
public:
  struct Config {
    uint32_t sampleRateHz = 0;
    uint32_t minimumSampleRateHz = kAtscMinimumSampleRateHz; // 6,000,000 Hz
    double minimumDurationSeconds = 0.04;                    // >= 1.5 Data Fields (guarantees >= 1 Field Sync)
    double maximumAbsoluteCfoHz = 15000.0;
    int32_t precursorTaps = 48;                              // -4.46 us pre-echo span
    int32_t postcursorTaps = 192;                            // +17.84 us core post-echo span
    uint32_t ibdfeIterations = 2;                            // Turbo IB-DFE passes (0 = linear MMSE-FDE only)
    bool enableRsFec = true;                                 // Stage B: RS(207,187) decode & trellis re-encode
    bool suppressPilotInAmbiguityOutput = true;              // Remove analytical DC pilot from ambiguity output
    double minimumFieldSyncCorr = 0.25;                      // Normalized PN511 correlation gate
    double minimumMerDb = 13.5;                              // Post-equalization MER admission floor
    double minimumRemodCorrelation = 0.80;                   // Channel-model fit correlation floor
  };

  struct Metrics {
    bool available = false;
    bool bandwidthSufficient = false;
    bool locked = false;
    bool applied = false;
    uint32_t sampleRateHz = 0;
    uint32_t requiredMinSampleRateHz = kAtscMinimumSampleRateHz;
    std::size_t samples = 0;
    std::size_t fieldSyncCount = 0;
    std::size_t decodedSymbols = 0;
    double cfoHz = 0.0;
    double residualCfoHz = 0.0;
    double symbolClockOffsetPpm = 0.0;
    double fieldSyncCorr = 0.0;
    double segmentSyncScore = 0.0;
    double preEqualizerMerDb = 0.0;
    double postEqualizerMerDb = 0.0;
    double equalizerMse = 0.0;
    double estimatedSer = 0.0;
    uint32_t rsTotalSegments = 0;
    uint32_t rsCorrectedSegments = 0;
    uint32_t rsUncorrectedSegments = 0;
    uint32_t rsCorrectedBytes = 0;
    double multipathEnergyRatioDb = -100.0;
    double preEchoDelayUs = 0.0;
    double postEchoDelayUs = 0.0;
    double delaySpreadUs = 0.0;
    double multipathGhostSuppressionDb = 0.0;
    double remodCorrelation = 0.0;
    double directPathCorrelation = 0.0;
    std::complex<double> directPathGain{0.0, 0.0};
    double processingMs = 0.0;
    std::string reason = "not_observed";
  };

  explicit AtscFullRemodulator(Config config);
  void reset();

  // Process one CPI of complex baseband reference IQ.
  // When metrics.applied == true:
  //   - `clutterOutput` contains the clean, ghost-free remodulated 8-VSB direct-path
  //     reference INCLUDING the clean DC pilot (for Wiener-Hopf clutter cancellation).
  //   - `ambiguityOutput` contains the clean, ghost-free remodulated 8-VSB direct-path
  //     reference WITHOUT the DC pilot if `suppressPilotInAmbiguityOutput` is true
  //     (for zero-pedestal, zero-ghost CAF processing), else identical to `clutterOutput`.
  // When metrics.applied == false (fail-closed):
  //   - outputs are not populated and caller should retain pilot_aided or raw reference.
  Metrics process(IqSampleView input,
                  std::vector<std::complex<double>>& clutterOutput,
                  std::vector<std::complex<double>>& ambiguityOutput);

  Metrics process(const std::vector<std::complex<double>>& input,
                  std::vector<std::complex<double>>& clutterOutput,
                  std::vector<std::complex<double>>& ambiguityOutput);

  Metrics process(const std::deque<std::complex<double>>& input,
                  std::vector<std::complex<double>>& clutterOutput,
                  std::vector<std::complex<double>>& ambiguityOutput);

  const Config& config() const { return config_; }

private:
  Config config_;
  bool hasTrackedState_ = false;
  double trackedCfoHz_ = 0.0;
  double trackedScoPpm_ = 0.0;
};

} // namespace blah2::conditioning
