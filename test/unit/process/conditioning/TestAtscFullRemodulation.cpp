#include <catch2/catch_test_macros.hpp>

#include "data/IqData.h"
#include "process/ambiguity/Ambiguity.h"
#include "process/clutter/WienerHopf.h"
#include "process/conditioning/ArrayReferenceSynthesizer.h"
#include "process/conditioning/Atsc8VsbCodec.h"
#include "process/conditioning/AtscFullRemodulator.h"
#include "process/conditioning/AtscPilotProjector.h"
#include "process/conditioning/AtscPilotQuality.h"

#include <fftw3.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <vector>

using namespace blah2::conditioning;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct EchoPath {
  double delaySymbols; // negative = pre-echo, positive = post-echo
  std::complex<double> gain;
};

// Apply exact physical fractional/integer-delay RF multipath channel + AWGN to complex baseband IQ.
// Uses exact frequency-domain delay exp(-j 2*pi*f*tau) so echoes have 0.00 dB artificial filter droop!
std::vector<std::complex<double>> applyMultipathChannel(
    const std::vector<std::complex<double>>& cleanDirect,
    double sampleRateHz,
    const std::vector<EchoPath>& echoes,
    double snrDb,
    uint64_t noiseSeed) {
  const std::size_t N = cleanDirect.size();
  // Exact zero-padded FFT delay application (avoids circular wraparound at CPI edges).
  std::size_t fftSize = 1;
  while (fftSize < N + 2048u) fftSize <<= 1;

  std::vector<std::complex<double>> spec(fftSize, {0.0, 0.0});
  std::copy(cleanDirect.begin(), cleanDirect.end(), spec.begin());
  fftw_plan fwd = fftw_plan_dft_1d(static_cast<int>(fftSize),
                                   reinterpret_cast<fftw_complex*>(spec.data()),
                                   reinterpret_cast<fftw_complex*>(spec.data()),
                                   FFTW_FORWARD, FFTW_ESTIMATE);
  fftw_plan inv = fftw_plan_dft_1d(static_cast<int>(fftSize),
                                   reinterpret_cast<fftw_complex*>(spec.data()),
                                   reinterpret_cast<fftw_complex*>(spec.data()),
                                   FFTW_BACKWARD, FFTW_ESTIMATE);
  fftw_execute(fwd);

  const double df = sampleRateHz / static_cast<double>(fftSize);
  for (std::size_t k = 0; k < fftSize; ++k) {
    const double signedBin = (k <= fftSize / 2)
        ? static_cast<double>(k)
        : static_cast<double>(k) - static_cast<double>(fftSize);
    const double f = signedBin * df;
    std::complex<double> H{1.0, 0.0};
    for (const auto& echo : echoes) {
      const double tauSec = echo.delaySymbols / kAtscSymbolRateHz;
      H += echo.gain * std::polar(1.0, -2.0 * kPi * f * tauSec);
    }
    spec[k] *= H;
  }
  fftw_execute(inv);
  fftw_destroy_plan(fwd);
  fftw_destroy_plan(inv);

  std::vector<std::complex<double>> out(N);
  const double invN = 1.0 / static_cast<double>(fftSize);
  for (std::size_t k = 0; k < N; ++k) out[k] = spec[k] * invN;

  // Add complex AWGN at requested total SNR (relative to direct-path power).
  double directPow = 0.0;
  for (const auto& v : cleanDirect) directPow += std::norm(v);
  directPow /= static_cast<double>(std::max<std::size_t>(1, N));
  const double noiseStd = std::sqrt(directPow / std::pow(10.0, snrDb / 10.0) / 2.0);
  std::mt19937_64 rng(noiseSeed);
  std::normal_distribution<double> normal(0.0, noiseStd);
  for (std::size_t k = 0; k < N; ++k) {
    out[k] += std::complex<double>{normal(rng), normal(rng)};
  }
  return out;
}

double normalizedCorrelation(const std::vector<std::complex<double>>& a,
                             const std::vector<std::complex<double>>& b,
                             std::size_t margin) {
  std::complex<double> dot{0.0, 0.0};
  double pa = 0.0, pb = 0.0;
  const std::size_t n = std::min(a.size(), b.size());
  for (std::size_t i = margin; i + margin < n; ++i) {
    dot += a[i] * std::conj(b[i]);
    pa += std::norm(a[i]);
    pb += std::norm(b[i]);
  }
  return (pa > 0.0 && pb > 0.0) ? (std::abs(dot) / std::sqrt(pa * pb)) : 0.0;
}

double residualSuppressionDb(const std::vector<std::complex<double>>& truth,
                             const std::vector<std::complex<double>>& estimate,
                             std::size_t margin) {
  std::complex<double> dot{0.0, 0.0};
  double pt = 0.0, pe = 0.0;
  const std::size_t n = std::min(truth.size(), estimate.size());
  for (std::size_t i = margin; i + margin < n; ++i) {
    dot += estimate[i] * std::conj(truth[i]);
    pt += std::norm(truth[i]);
    pe += std::norm(estimate[i]);
  }
  if (!(pt > 0.0) || !(pe > 0.0)) return 0.0;
  const std::complex<double> scale = dot / pt;
  double errPow = 0.0;
  for (std::size_t i = margin; i + margin < n; ++i) {
    errPow += std::norm(estimate[i] - scale * truth[i]);
  }
  return 10.0 * std::log10(pe / std::max(errPow, 1e-30));
}

} // namespace

TEST_CASE("ATSC A/53 sync, RS(207,187), interleaver, and 12-way trellis FEC primitives",
          "[atsc][remod][fec]") {
  // 1. Verify exact A/53 PN511 first 16 bits: 0000 0001 0111 1111
  const auto& pn511 = atscPn511Symbols();
  const std::array<int, 16> expPn511 = {0,0,0,0, 0,0,0,1, 0,1,1,1, 1,1,1,1};
  for (std::size_t i = 0; i < 16; ++i) {
    REQUIRE(pn511[i] == (expPn511[i] ? +5.0 : -5.0));
  }

  // 2. Verify exact A/53 PN63 sequence: 1110010010110111...
  const auto& pn63 = atscPn63Symbols();
  const char* expPn63 = "111001001011011101100110101011111100000100001100010100111101000";
  for (std::size_t i = 0; i < 63; ++i) {
    REQUIRE(pn63[i] == ((expPn63[i] == '1') ? +5.0 : -5.0));
  }

  // 3. Verify RS(207,187, t=10) encode + decode up to 10 errors + fail-safe on 11 errors.
  AtscReedSolomon rs;
  std::mt19937_64 rng(2026);
  std::array<uint8_t, kAtscRsPayloadBytes> payload{};
  for (auto& b : payload) b = static_cast<uint8_t>(rng() & 0xFFu);
  std::array<uint8_t, kAtscRsCodewordBytes> codeword{};
  rs.encode(payload.data(), codeword.data());
  REQUIRE(rs.verify(codeword.data()));

  for (int numErrs : {0, 1, 5, 10}) {
    auto corrupted = codeword;
    for (int e = 0; e < numErrs; ++e) {
      corrupted[static_cast<std::size_t>(e * 19 + 3)] ^= static_cast<uint8_t>(0x35u + e * 17u);
    }
    const int fixed = rs.decode(corrupted.data());
    REQUIRE(fixed == numErrs);
    REQUIRE(corrupted == codeword);
  }

  // 11 errors exceeds t=10 -> must return -1 and leave codeword unmodified.
  auto overCorrupted = codeword;
  for (int e = 0; e < 11; ++e) {
    overCorrupted[static_cast<std::size_t>(e * 17 + 1)] ^= static_cast<uint8_t>(0x5Au + e);
  }
  const auto snapshot = overCorrupted;
  REQUIRE(rs.decode(overCorrupted.data()) == -1);
  REQUIRE(overCorrupted == snapshot);

  // 4. Verify full 2-field ATSC generation -> noisy 15.2 dB MER -> 12-way Viterbi + RS(207,187)
  // achieves ZERO symbol errors across interior RS-covered fields!
  const auto cleanSyms = generateAtsc8VsbFields(2, 998877u, false);
  REQUIRE(cleanSyms.size() == 2u * kAtscFieldSymbols);

  const double merDb = 15.2;
  const double sigma = std::sqrt(21.0 / std::pow(10.0, merDb / 10.0));
  std::normal_distribution<double> awgn(0.0, sigma);
  std::vector<double> noisySyms(cleanSyms.size());
  std::size_t hardErrs = 0;
  for (std::size_t i = 0; i < cleanSyms.size(); ++i) {
    noisySyms[i] = cleanSyms[i] + awgn(rng);
    const double hard = std::clamp(2.0 * std::round((noisySyms[i] + 1.0) * 0.5) - 1.0, -7.0, 7.0);
    if (hard != cleanSyms[i]) ++hardErrs;
  }

  std::vector<double> vitOnly, vitPlusRs;
  const std::vector<std::size_t> fsStarts = {0u, kAtscFieldSymbols};
  const std::vector<bool> fsOdd = {false, true};
  const auto statsVit = AtscTrellisCodec::decodeAndReencodeSymbols(
      noisySyms, fsStarts, fsOdd, false, vitOnly);
  const auto statsRs = AtscTrellisCodec::decodeAndReencodeSymbols(
      noisySyms, fsStarts, fsOdd, true, vitPlusRs);

  // Measure errors inside the RS-covered interior region (after 52-segment interleaver warm-up).
  const std::size_t startEval = 60u * kAtscSegmentSymbols;
  const std::size_t endEval = cleanSyms.size() - 60u * kAtscSegmentSymbols;
  std::size_t vitErrs = 0, rsErrs = 0, rsDataErrs = 0;
  int printed = 0;
  for (std::size_t i = startEval; i < endEval; ++i) {
    const std::size_t inField = i % kAtscFieldSymbols;
    const bool isFieldSyncUncoded = (inField >= kAtscFieldSyncKnownSymbols && inField < kAtscSegmentSymbols);
    if (vitOnly[i] != cleanSyms[i]) ++vitErrs;
    if (vitPlusRs[i] != cleanSyms[i]) {
      ++rsErrs;
      if (!isFieldSyncUncoded) {
        ++rsDataErrs;
        if (printed < 5) {
          std::cout << "  RS data err at i=" << i << " field=" << (i / kAtscFieldSymbols)
                    << " seg=" << ((i % kAtscFieldSymbols) / kAtscSegmentSymbols)
                    << " symInSeg=" << (i % kAtscSegmentSymbols)
                    << " got=" << vitPlusRs[i] << " exp=" << cleanSyms[i] << "\n";
          ++printed;
        }
      }
    }
  }
  const double hardSer = static_cast<double>(hardErrs) / static_cast<double>(cleanSyms.size());
  const double vitSer = static_cast<double>(vitErrs) / static_cast<double>(endEval - startEval);
  const double rsSer = static_cast<double>(rsErrs) / static_cast<double>(endEval - startEval);
  std::cout << "[ATSC FEC @ 15.2 dB MER] Hard SER=" << hardSer
            << " -> 12-way Viterbi SER=" << vitSer
            << " -> RS(207,187) SER=" << rsSer
            << " (rsDataErrs=" << rsDataErrs
            << ", RS segs=" << statsRs.totalRsSegments
            << ", corrected=" << statsRs.correctedRsSegments
            << ", uncorr=" << statsRs.uncorrectedRsSegments
            << ", fixedBytes=" << statsRs.correctedRsBytes
            << ", vitChanged=" << statsVit.viterbiChangedSymbols << ")\n";
  REQUIRE(hardSer > 0.10);
  REQUIRE(vitSer < 0.01);
  REQUIRE(statsRs.totalRsSegments > 400u);
  REQUIRE(statsRs.correctedRsSegments > 0u);
  REQUIRE(statsRs.uncorrectedRsSegments == 0u);
  REQUIRE(rsDataErrs == 0u);
}

TEST_CASE("ATSC full 8-VSB demod/remod crushes severe multipath ghosts vs pilot-only and cleans CAF",
          "[atsc][remod][multipath][caf]") {
  // Representative 6.144 MS/s wideband ATSC-1.0 lane sample rate.
  constexpr uint32_t kFs = 6144000u;
  constexpr double kCpiSeconds = 0.08; // 80 ms CPI (~3.3 Data Fields, fast & realistic for CAF!)
  constexpr std::size_t kSamples = static_cast<std::size_t>(kCpiSeconds * kFs); // 491,520 samples

  // Generate 5 complete standards-compliant ATSC 1.0 Data Fields (~121 ms > 80 ms CPI).
  const auto txSymbols = generateAtsc8VsbFields(5, 424242u, false);

  // Modulate true clean direct-path reference WITH realistic CFO, fractional timing, SCO, and arbitrary phase!
  AtscModulationParams txParams{};
  txParams.sampleRateHz = static_cast<double>(kFs);
  txParams.startSymbolOffset = 12345.37;                  // Arbitrary fractional timing offset!
  txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 + 1.8e-6); // +1.8 ppm SDR TCXO clock offset!
  txParams.cfoHz = 137.5;                                 // +137.5 Hz carrier frequency offset!
  txParams.complexGain = std::polar(1.0, 0.72);           // Arbitrary carrier phase!
  txParams.includePilot = true;

  std::vector<std::complex<double>> cleanDirectWithPilot;
  modulateAtscSymbolsToBaseband(txSymbols, kSamples, txParams, cleanDirectWithPilot);
  std::vector<std::complex<double>> cleanDirectNoPilot;
  subtractAtscAnalyticalPilot(cleanDirectWithPilot, txParams, cleanDirectNoPilot);

  // Inject SEVERE multipath / ghost channel into the Reference antenna:
  //   - Strong PRE-ECHO:   -7.5 dB at -18.3 symbols (-1.70 us)
  //   - Strong POST-ECHO1: -6.0 dB at +27.4 symbols (+2.55 us, ~16 delay bins @ 6.144 MS/s!)
  //   - Strong POST-ECHO2: -8.0 dB at +95.2 symbols (+8.85 us, ~54 delay bins!)
  //   - Strong POST-ECHO3: -9.1 dB at +165.0 symbols (+15.33 us, ~94 delay bins!)
  //   + 21 dB SNR AWGN!
  const std::vector<EchoPath> refEchoes = {
      {-18.3, std::polar(0.42, -1.25)},
      {+27.4, std::polar(0.50, +2.10)},
      {+95.2, std::polar(0.40, -0.45)},
      {+165.0, std::polar(0.35, +1.55)},
  };
  const auto multipathRef = applyMultipathChannel(
      cleanDirectWithPilot, static_cast<double>(kFs), refEchoes, 21.0, 7777u);

  // 1. Run EXISTING pilot-only conditioning (AtscPilotProjector) as baseline!
  AtscPilotQuality pilotQuality(kFs);
  pilotQuality.observe(multipathRef.size(),
                       [&](std::size_t i) { return multipathRef[i]; },
                       0, 1, 0.0);
  AtscPilotProjector::Config pilotCfg{};
  pilotCfg.sampleRateHz = kFs;
  pilotCfg.qualificationCpis = 1; // qualify immediately for single-CPI comparison
  AtscPilotProjector pilotProjector(pilotCfg);
  std::vector<std::complex<double>> pilotOnlyRef;
  const auto pilotMetrics = pilotProjector.process(
      IqSampleView(multipathRef.data(), multipathRef.size()),
      pilotOnlyRef,
      pilotQuality.metrics().cfoHz,
      pilotQuality.metrics().available && pilotQuality.metrics().pilotCandidate);
  REQUIRE(pilotMetrics.applied);

  // 2. Run NEW TRUE FULL ATSC 8-VSB DEMODULATION / REMODULATION!
  AtscFullRemodulator::Config remodCfg{};
  remodCfg.sampleRateHz = kFs;
  remodCfg.ibdfeIterations = 2;
  remodCfg.enableRsFec = true;
  remodCfg.suppressPilotInAmbiguityOutput = true;
  AtscFullRemodulator remodulator(remodCfg);

  std::vector<std::complex<double>> remodClutterRef, remodAmbiguityRef;
  const auto remodMetrics = remodulator.process(
      multipathRef, remodClutterRef, remodAmbiguityRef);

  INFO("remodMetrics.reason=" << remodMetrics.reason
       << " locked=" << remodMetrics.locked
       << " fsCount=" << remodMetrics.fieldSyncCount
       << " fsCorr=" << remodMetrics.fieldSyncCorr
       << " preMer=" << remodMetrics.preEqualizerMerDb
       << " postMer=" << remodMetrics.postEqualizerMerDb
       << " remodCorr=" << remodMetrics.remodCorrelation
       << " cfoHz=" << remodMetrics.cfoHz);
  REQUIRE(remodMetrics.bandwidthSufficient);
  REQUIRE(remodMetrics.locked);
  REQUIRE(remodMetrics.applied);
  REQUIRE(remodMetrics.reason == "qualified_atsc_full_remodulation");
  REQUIRE(remodMetrics.fieldSyncCount >= 2u);
  REQUIRE(remodMetrics.rsUncorrectedSegments == 0u);

  const double pilotCorrToTruth = normalizedCorrelation(pilotOnlyRef, cleanDirectNoPilot, 512);
  const double remodCorrToTruth = normalizedCorrelation(remodAmbiguityRef, cleanDirectNoPilot, 512);
  const double pilotPurityDb = residualSuppressionDb(cleanDirectNoPilot, pilotOnlyRef, 512);
  const double remodPurityDb = residualSuppressionDb(cleanDirectNoPilot, remodAmbiguityRef, 512);

  std::cout << std::fixed << std::setprecision(2)
            << "\n=== ATSC Severe Multipath Benchmark (6.144 MS/s, 80 ms CPI) ===\n"
            << "  CFO est: " << remodMetrics.cfoHz << " Hz (true 137.50 Hz), SCO est: "
            << remodMetrics.symbolClockOffsetPpm << " ppm (true +1.80 ppm)\n"
            << "  Field Syncs: " << remodMetrics.fieldSyncCount
            << ", FieldSync Corr: " << remodMetrics.fieldSyncCorr
            << ", SegSync Score: " << remodMetrics.segmentSyncScore << "\n"
            << "  Multipath Energy Ratio: " << remodMetrics.multipathEnergyRatioDb
            << " dB, Pre-echo: " << remodMetrics.preEchoDelayUs
            << " us, Post-echo: " << remodMetrics.postEchoDelayUs << " us\n"
            << "  Pre-EQ MER: " << remodMetrics.preEqualizerMerDb
            << " dB -> Post-EQ MER: " << remodMetrics.postEqualizerMerDb << " dB\n"
            << "  RS(207,187): total=" << remodMetrics.rsTotalSegments
            << " corrected=" << remodMetrics.rsCorrectedSegments
            << " uncorr=" << remodMetrics.rsUncorrectedSegments
            << " fixedBytes=" << remodMetrics.rsCorrectedBytes << "\n"
            << "  Pilot-Only corr to TRUE clean TX: " << std::setprecision(5) << pilotCorrToTruth
            << " (purity " << std::setprecision(2) << pilotPurityDb << " dB)\n"
            << "  Full Remod corr to TRUE clean TX: " << std::setprecision(5) << remodCorrToTruth
            << " (purity " << std::setprecision(2) << remodPurityDb << " dB)\n"
            << "  Measured Ghost Autocorr Suppression: " << remodMetrics.multipathGhostSuppressionDb << " dB\n";

  // Assert dramatic improvement over pilot-only!
  REQUIRE(remodMetrics.postEqualizerMerDb > 18.0);
  REQUIRE(remodMetrics.postEqualizerMerDb - remodMetrics.preEqualizerMerDb > 10.0);
  REQUIRE(remodCorrToTruth > 0.995);
  REQUIRE(remodPurityDb > 23.0);
  REQUIRE(remodPurityDb - pilotPurityDb > 18.0);
  REQUIRE(remodMetrics.multipathGhostSuppressionDb > 25.0);
  REQUIRE(std::abs(remodMetrics.cfoHz - 137.5) < 0.5);
  REQUIRE(std::abs(remodMetrics.symbolClockOffsetPpm - 1.8) < 0.5);

  // 3. REAL Passive Radar Clutter Cancellation (WienerHopf) + Ambiguity (CAF) Comparison!
  // Synthesize Surveillance channel:
  //   - Strong direct-path leakage (0 dB at delay 0)
  //   - Stationary terrain clutter (-10 dB at delay bin 20, -14 dB at delay bin 60)
  //   - Weak moving aircraft target (-30 dB at delay bin 75, Doppler +200 Hz)
  //   + Surveillance AWGN (-25 dB relative to direct path)
  const int32_t kTargetDelayBin = 75;
  const double kTargetDopplerHz = 200.0;
  std::vector<std::complex<double>> surv(kSamples, {0.0, 0.0});
  std::mt19937_64 survRng(5555u);
  double directPow = 0.0;
  for (const auto& v : cleanDirectWithPilot) directPow += std::norm(v);
  directPow /= static_cast<double>(kSamples);
  std::normal_distribution<double> survNoise(0.0, std::sqrt(directPow * std::pow(10.0, -25.0 / 10.0) / 2.0));

  const std::complex<double> targetStep = std::polar(1.0, 2.0 * kPi * kTargetDopplerHz / static_cast<double>(kFs));
  std::complex<double> targetOsc{1.0, 0.0};
  const double targetAmp = std::pow(10.0, -30.0 / 20.0);
  for (std::size_t k = 0; k < kSamples; ++k) {
    std::complex<double> s = cleanDirectWithPilot[k];
    if (k >= 20u) s += std::polar(0.32, 0.9) * cleanDirectWithPilot[k - 20u];
    if (k >= 60u) s += std::polar(0.20, -1.4) * cleanDirectWithPilot[k - 60u];
    if (k >= static_cast<std::size_t>(kTargetDelayBin)) {
      s += targetAmp * targetOsc * cleanDirectWithPilot[k - static_cast<std::size_t>(kTargetDelayBin)];
    }
    s += std::complex<double>{survNoise(survRng), survNoise(survRng)};
    surv[k] = s;
    targetOsc *= targetStep;
    if ((k & 4095u) == 4095u) targetOsc /= std::abs(targetOsc);
  }

  // Helper to run REAL WienerHopf + REAL Ambiguity and extract target SNR & strongest ghost peak!
  struct CafResult {
    double clutterCcrDb = 0.0;
    double targetPeakDb = 0.0;
    double ghostPeakDb = 0.0;
    double noiseFloorDb = 0.0;
    double targetSnrDb = 0.0;
    double targetToGhostDb = 0.0;
  };
  auto runRadarCaf = [&](const std::vector<std::complex<double>>& clutterRefVec,
                         const std::vector<std::complex<double>>& ambigRefVec) -> CafResult {
    IqData refIq(static_cast<uint32_t>(kSamples));
    IqData survIq(static_cast<uint32_t>(kSamples));
    auto& refBuf = refIq.resize_contiguous_for_write(static_cast<uint32_t>(kSamples));
    auto& survBuf = survIq.resize_contiguous_for_write(static_cast<uint32_t>(kSamples));
    std::copy(clutterRefVec.begin(), clutterRefVec.end(), refBuf.begin());
    std::copy(surv.begin(), surv.end(), survBuf.begin());

    WienerHopf wh(-5, 80, static_cast<uint32_t>(kSamples));
    REQUIRE(wh.process(&refIq, &survIq));

    Ambiguity amb(-10, 120, -300, 300, kFs, static_cast<uint32_t>(kSamples), true);
    Map<std::complex<double>>* map = amb.process(
        IqSampleView(ambigRefVec.data(), ambigRefVec.size()), &survIq, false);
    REQUIRE(map != nullptr);

    const auto& delayAxis = map->delay;
    const auto& dopplerAxis = map->doppler;
    const auto& rows = map->data;
    REQUIRE(rows.size() == dopplerAxis.size());
    REQUIRE(!rows.empty());
    REQUIRE(rows[0].size() == delayAxis.size());

    // Find Doppler bin closest to +200 Hz.
    std::size_t targetDopIdx = 0;
    double bestDopDiff = 1e9;
    for (std::size_t d = 0; d < dopplerAxis.size(); ++d) {
      const double diff = std::abs(dopplerAxis[d] - kTargetDopplerHz);
      if (diff < bestDopDiff) {
        bestDopDiff = diff;
        targetDopIdx = d;
      }
    }

    // Target delay bin is kTargetDelayBin (75).
    // Strongest multipath echo in reference is at +27.4 sym -> +15.6 samples,
    // +95.2 sym -> +54.4 samples, and pre-echo -18.3 sym -> -10.5 samples!
    // In CAF (surv * conj(ref(t - tau))), a ref echo at +tau_e creates a GHOST target at
    // (tau_target - tau_e, f_target) = (75 - 16 = 59, +200 Hz) and (75 - 54 = 21, +200 Hz),
    // and pre-echo at -10.5 samples creates a GHOST target at (75 + 10.5 = 85.5, +200 Hz)!
    double targetPower = 0.0;
    double maxGhostPower = 0.0;
    std::vector<double> bgPowers;

    for (std::size_t r = 0; r < delayAxis.size(); ++r) {
      const double delayBins = delayAxis[r];
      // Look within +-1 Doppler bin of target Doppler.
      double cellPow = 0.0;
      for (int dd = -1; dd <= 1; ++dd) {
        const int di = static_cast<int>(targetDopIdx) + dd;
        if (di >= 0 && di < static_cast<int>(dopplerAxis.size())) {
          cellPow = std::max(cellPow, std::norm(rows[static_cast<std::size_t>(di)][r]));
        }
      }
      if (std::abs(delayBins - static_cast<double>(kTargetDelayBin)) <= 2.5) {
        targetPower = std::max(targetPower, cellPow);
      } else if (std::abs(delayBins - 59.4) <= 2.5 ||
                 std::abs(delayBins - 20.6) <= 2.5 ||
                 std::abs(delayBins - 85.5) <= 2.5) {
        maxGhostPower = std::max(maxGhostPower, cellPow);
      } else if (delayBins > 5.0 && delayBins < 115.0) {
        bgPowers.push_back(std::norm(rows[targetDopIdx][r]));
      }
    }
    std::sort(bgPowers.begin(), bgPowers.end());
    const double medianBg = bgPowers.empty() ? 1e-30 : bgPowers[bgPowers.size() / 2];

    CafResult res{};
    res.clutterCcrDb = wh.last_metrics().ccrDb;
    res.targetPeakDb = 10.0 * std::log10(std::max(targetPower, 1e-30));
    res.ghostPeakDb = 10.0 * std::log10(std::max(maxGhostPower, 1e-30));
    res.noiseFloorDb = 10.0 * std::log10(std::max(medianBg, 1e-30));
    res.targetSnrDb = res.targetPeakDb - res.noiseFloorDb;
    res.targetToGhostDb = res.targetPeakDb - res.ghostPeakDb;
    return res;
  };

  // Pilot-only: raw multipathRef goes into WienerHopf, pilotOnlyRef goes into Ambiguity (exact CanonicalRadar behavior).
  const auto cafPilot = runRadarCaf(multipathRef, pilotOnlyRef);
  // Full Remod: clean remodClutterRef (with pilot) goes into WienerHopf, clean remodAmbiguityRef (no pilot) goes into Ambiguity!
  const auto cafRemod = runRadarCaf(remodClutterRef, remodAmbiguityRef);

  std::cout << std::fixed << std::setprecision(2)
            << "=== End-to-End WienerHopf + CAF Comparison (Target @ bin 75, +200 Hz) ===\n"
            << "  Pilot-Only: CCR=" << cafPilot.clutterCcrDb
            << " dB, Target SNR=" << cafPilot.targetSnrDb
            << " dB, Target-to-Ghost=" << cafPilot.targetToGhostDb << " dB\n"
            << "  Full Remod: CCR=" << cafRemod.clutterCcrDb
            << " dB, Target SNR=" << cafRemod.targetSnrDb
            << " dB, Target-to-Ghost=" << cafRemod.targetToGhostDb << " dB\n"
            << "  Ghost Mirror Suppression Gain: +"
            << (cafRemod.targetToGhostDb - cafPilot.targetToGhostDb) << " dB!\n";

  // Pilot-only suffers huge ghost mirror targets (only ~6 dB below true target!).
  REQUIRE(cafPilot.targetToGhostDb < 10.0);
  // Full remodulation CRUSHES ghost mirror targets down to the CAF noise floor (+15-25+ dB gain!)
  // AND preserves/improves true target SNR!
  REQUIRE(cafRemod.targetToGhostDb > 22.0);
  REQUIRE(cafRemod.targetToGhostDb - cafPilot.targetToGhostDb > 15.0);
  REQUIRE(cafRemod.targetSnrDb >= cafPilot.targetSnrDb + 1.0);
}

TEST_CASE("ATSC full remodulation preserves direct-path phase continuity across consecutive CPIs",
          "[atsc][remod][phase-coherent]") {
  constexpr uint32_t kFs = 6144000u;
  constexpr std::size_t kCpiSamples = static_cast<std::size_t>(0.05 * kFs); // 50 ms per CPI
  constexpr std::size_t kTotalSamples = 3u * kCpiSamples;

  const auto txSymbols = generateAtsc8VsbFields(8, 314159u, false);
  AtscModulationParams txParams{};
  txParams.sampleRateHz = static_cast<double>(kFs);
  txParams.startSymbolOffset = 5000.25;
  txParams.symbolRateHz = kAtscSymbolRateHz;
  txParams.cfoHz = -82.3;
  txParams.complexGain = std::polar(1.0, -1.1);
  txParams.includePilot = true;

  std::vector<std::complex<double>> fullCleanWithPilot, fullCleanNoPilot;
  modulateAtscSymbolsToBaseband(txSymbols, kTotalSamples, txParams, fullCleanWithPilot);
  subtractAtscAnalyticalPilot(fullCleanWithPilot, txParams, fullCleanNoPilot);

  const std::vector<EchoPath> echoes = {
      {-12.0, std::polar(0.35, 0.8)},
      {+42.0, std::polar(0.45, -1.7)},
  };
  const auto fullRx = applyMultipathChannel(
      fullCleanWithPilot, static_cast<double>(kFs), echoes, 22.0, 9001u);

  AtscFullRemodulator::Config cfg{};
  cfg.sampleRateHz = kFs;
  AtscFullRemodulator remod(cfg);

  std::vector<double> phaseErrors;
  for (std::size_t cpi = 0; cpi < 3u; ++cpi) {
    const std::size_t off = cpi * kCpiSamples;
    std::vector<std::complex<double>> rxCpi(
        fullRx.begin() + static_cast<std::ptrdiff_t>(off),
        fullRx.begin() + static_cast<std::ptrdiff_t>(off + kCpiSamples));
    std::vector<std::complex<double>> cleanCpi(
        fullCleanNoPilot.begin() + static_cast<std::ptrdiff_t>(off),
        fullCleanNoPilot.begin() + static_cast<std::ptrdiff_t>(off + kCpiSamples));

    std::vector<std::complex<double>> clutterOut, ambigOut;
    const auto m = remod.process(rxCpi, clutterOut, ambigOut);
    INFO("cpi=" << cpi << " reason=" << m.reason << " locked=" << m.locked
         << " fsCount=" << m.fieldSyncCount << " fsCorr=" << m.fieldSyncCorr
         << " preMer=" << m.preEqualizerMerDb << " postMer=" << m.postEqualizerMerDb
         << " remodCorr=" << m.remodCorrelation << " cfo=" << m.cfoHz);
    REQUIRE(m.applied);

    // Measure complex phase between remodulated ambiguity reference and TRUE clean direct path!
    std::complex<double> dot{0.0, 0.0};
    for (std::size_t i = 512; i + 512 < kCpiSamples; ++i) {
      dot += ambigOut[i] * std::conj(cleanCpi[i]);
    }
    const double phaseErr = std::arg(dot);
    phaseErrors.push_back(phaseErr);

    // Also verify ArrayReferenceSynthesizer::direct_path_anchor_pilot coherence is high!
    const auto anchorPilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
        IqSampleView(ambigOut.data(), ambigOut.size()),
        IqSampleView(rxCpi.data(), rxCpi.size()));
    REQUIRE(anchorPilot.has_value());
    REQUIRE(std::abs(*anchorPilot) > 0.70);
  }

  // Phase error relative to true direct path must remain tightly locked (< 0.05 rad) across all 3 CPIs!
  for (double err : phaseErrors) {
    REQUIRE(std::abs(err) < 0.05);
  }
  const double maxStep = std::max(std::abs(phaseErrors[1] - phaseErrors[0]),
                                  std::abs(phaseErrors[2] - phaseErrors[1]));
  std::cout << "[Phase Continuity across 3 CPIs] errs(rad)=" << phaseErrors[0]
            << ", " << phaseErrors[1] << ", " << phaseErrors[2]
            << " maxStep=" << maxStep << " rad\n";
  REQUIRE(maxStep < 0.05);
}

TEST_CASE("ATSC full remodulation fails closed on <6 MHz bandwidth and pure noise",
          "[atsc][remod][safety]") {
  // 1. Narrowband 2.4 MS/s and 4.0 MS/s lanes must explicitly refuse with clear reason.
  for (uint32_t narrowFs : {2400000u, 4000000u, 5500000u}) {
    AtscFullRemodulator::Config cfg{};
    cfg.sampleRateHz = narrowFs;
    AtscFullRemodulator remod(cfg);
    std::vector<std::complex<double>> dummy(static_cast<std::size_t>(narrowFs * 0.05), {1.0, 0.0});
    std::vector<std::complex<double>> clutterOut, ambigOut;
    const auto m = remod.process(dummy, clutterOut, ambigOut);
    REQUIRE_FALSE(m.bandwidthSufficient);
    REQUIRE_FALSE(m.locked);
    REQUIRE_FALSE(m.applied);
    REQUIRE(m.reason == "insufficient_bandwidth_for_8vsb_remod");
    REQUIRE(m.requiredMinSampleRateHz == 6000000u);
    REQUIRE(clutterOut.empty());
    REQUIRE(ambigOut.empty());
  }

  // 2. Pure white noise at 6.144 MS/s must never falsely lock or inject garbage.
  {
    constexpr uint32_t kFs = 6144000u;
    std::mt19937_64 rng(1111u);
    std::normal_distribution<double> g(0.0, 1.0);
    std::vector<std::complex<double>> noise(static_cast<std::size_t>(kFs * 0.05));
    for (auto& v : noise) v = {g(rng), g(rng)};
    AtscFullRemodulator::Config cfg{};
    cfg.sampleRateHz = kFs;
    AtscFullRemodulator remod(cfg);
    std::vector<std::complex<double>> clutterOut, ambigOut;
    const auto m = remod.process(noise, clutterOut, ambigOut);
    REQUIRE(m.bandwidthSufficient);
    REQUIRE_FALSE(m.applied);
    REQUIRE(clutterOut.empty());
    REQUIRE(ambigOut.empty());
  }

  // 3. Mode validation & resolution contract in AtscPilotQuality.h
  REQUIRE(resolveAtscReferenceMode("ATSC-1.0", "atsc_remodulation", false, false) == "atsc_remodulation");
  REQUIRE(resolveAtscReferenceMode("ATSC", "atsc_remod", false, false) == "atsc_remodulation");
  REQUIRE_THROWS_AS(resolveAtscReferenceMode("ATSC-3.0", "atsc_remodulation", false, false), std::invalid_argument);
  REQUIRE_THROWS_AS(resolveAtscReferenceMode("ATSC-1.0", "atsc_remodulation", false, true), std::invalid_argument);
}

TEST_CASE("ATSC full remodulation 500 ms CPI throughput benchmark (6.144 MS/s)",
          "[atsc][remod][benchmark]") {
  constexpr uint32_t kFs = 6144000u;
  constexpr std::size_t kSamples = static_cast<std::size_t>(0.5 * kFs); // 3,072,000 samples (500 ms CPI)

  const auto txSymbols = generateAtsc8VsbFields(22, 808080u, false);
  AtscModulationParams txParams{};
  txParams.sampleRateHz = static_cast<double>(kFs);
  txParams.startSymbolOffset = 2000.4;
  txParams.cfoHz = 55.0;
  txParams.complexGain = std::polar(1.0, 0.4);
  txParams.includePilot = true;

  std::vector<std::complex<double>> cleanWithPilot, cleanNoPilot;
  modulateAtscSymbolsToBaseband(txSymbols, kSamples, txParams, cleanWithPilot);
  subtractAtscAnalyticalPilot(cleanWithPilot, txParams, cleanNoPilot);

  const std::vector<EchoPath> echoes = {
      {-16.0, std::polar(0.40, -0.9)},
      {+35.0, std::polar(0.50, 1.8)},
      {+120.0, std::polar(0.35, -2.1)},
  };
  const auto rx = applyMultipathChannel(
      cleanWithPilot, static_cast<double>(kFs), echoes, 20.0, 2027u);

  AtscFullRemodulator::Config cfg{};
  cfg.sampleRateHz = kFs;
  cfg.ibdfeIterations = 2;
  cfg.enableRsFec = true;
  AtscFullRemodulator remod(cfg);

  std::vector<std::complex<double>> clutterOut, ambigOut;
  const auto m = remod.process(rx, clutterOut, ambigOut);
  INFO("500ms reason=" << m.reason << " locked=" << m.locked
       << " fsCount=" << m.fieldSyncCount << " fsCorr=" << m.fieldSyncCorr
       << " preMer=" << m.preEqualizerMerDb << " postMer=" << m.postEqualizerMerDb
       << " remodCorr=" << m.remodCorrelation << " cfo=" << m.cfoHz
       << " scoPpm=" << m.symbolClockOffsetPpm << " ms=" << m.processingMs);
  REQUIRE(m.applied);
  REQUIRE(m.fieldSyncCount >= 20u);
  REQUIRE(m.rsUncorrectedSegments == 0u);
  const double corr = normalizedCorrelation(ambigOut, cleanNoPilot, 1024);
  const double purityDb = residualSuppressionDb(cleanNoPilot, ambigOut, 1024);

  std::cout << std::fixed << std::setprecision(2)
            << "\n=== FULL 500 ms CPI Benchmark (3,072,000 samples @ 6.144 MS/s) ===\n"
            << "  Wall-clock runtime: " << m.processingMs << " ms (single-threaded CPU)\n"
            << "  Field Syncs: " << m.fieldSyncCount
            << ", RS segments: " << m.rsTotalSegments
            << " (corrected=" << m.rsCorrectedSegments
            << ", uncorr=" << m.rsUncorrectedSegments << ")\n"
            << "  Pre-EQ MER: " << m.preEqualizerMerDb
            << " dB -> Post-EQ MER: " << m.postEqualizerMerDb << " dB\n"
            << "  Truth Correlation: " << std::setprecision(5) << corr
            << " (Purity: " << std::setprecision(2) << purityDb
            << " dB, Ghost Autocorr Suppression: " << m.multipathGhostSuppressionDb << " dB)\n";

  REQUIRE(corr > 0.995);
  REQUIRE(purityDb > 23.0);
}

TEST_CASE("ATSC full remodulation handles real-world OTA low-RMS scaling and LO thermal chirp",
          "[atsc][remod][ota-regression]") {
  // Reproduces real-world USRP B200 over-the-air ATSC-1.0 broadcast conditions:
  // - Low ADC RMS amplitude (~0.07, |H|^2 ~ 1e-4) where fixed gamma floors fail
  // - Quadratic crystal LO thermal chirp (-0.66 Hz/s across CPI)
  // - Dense urban multipath pre-echo + post-echoes
  constexpr uint32_t kFs = 6144000u;
  constexpr std::size_t kSamples = static_cast<std::size_t>(0.12 * kFs); // 120 ms CPI

  const auto txSymbols = generateAtsc8VsbFields(7, 0xB2002026ull, false);
  AtscModulationParams txParams{};
  txParams.sampleRateHz = static_cast<double>(kFs);
  txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 - 6.8e-6); // -6.8 ppm SCO
  txParams.startSymbolOffset = 11234.72;
  txParams.cfoHz = 112.4;
  txParams.complexGain = std::polar(1.0, 0.91);
  txParams.includePilot = true;

  std::vector<std::complex<double>> cleanWithPilot, cleanNoPilot;
  modulateAtscSymbolsToBaseband(txSymbols, kSamples, txParams, cleanWithPilot);
  subtractAtscAnalyticalPilot(cleanWithPilot, txParams, cleanNoPilot);

  const std::vector<EchoPath> echoes = {
      {-14.0, std::polar(0.32, 1.05)},
      {+28.0, std::polar(0.52, -1.85)},
      {+94.0, std::polar(0.34, 0.65)},
  };
  auto rx = applyMultipathChannel(
      cleanWithPilot, static_cast<double>(kFs), echoes, 24.0, 0x55AA1234u);

  // Scale down to USRP B200 RMS ~0.07 AND apply -0.66 Hz/s quadratic LO thermal chirp
  // (common-mode to both reference and surveillance channels).
  double curPow = 0.0;
  for (const auto& v : rx) curPow += std::norm(v);
  const double scale = 0.07 / std::sqrt(curPow / static_cast<double>(rx.size()));
  constexpr double kChirpHzPerSec = -0.66;
  std::vector<std::complex<double>> cleanNoPilotChirped(kSamples);
  for (std::size_t k = 0; k < kSamples; ++k) {
    const double t = static_cast<double>(k) / static_cast<double>(kFs);
    const auto chirpRot = std::polar(1.0, kPi * kChirpHzPerSec * t * t);
    rx[k] = rx[k] * scale * chirpRot;
    cleanNoPilotChirped[k] = cleanNoPilot[k] * scale * chirpRot;
  }

  AtscFullRemodulator::Config cfg{};
  cfg.sampleRateHz = kFs;
  AtscFullRemodulator remod(cfg);

  std::vector<std::complex<double>> clutterOut, ambigOut;
  const auto m = remod.process(rx, clutterOut, ambigOut);
  INFO("OTA regression: reason=" << m.reason << " locked=" << m.locked
       << " preMer=" << m.preEqualizerMerDb << " postMer=" << m.postEqualizerMerDb
       << " remodCorr=" << m.remodCorrelation << " rsTotal=" << m.rsTotalSegments
       << " rsUncorr=" << m.rsUncorrectedSegments);
  REQUIRE(m.applied);
  REQUIRE(m.locked);
  REQUIRE(m.postEqualizerMerDb > 22.0);
  REQUIRE(m.rsTotalSegments > 0u);
  REQUIRE(m.rsUncorrectedSegments == 0u);

  // Verify the remodulated output tracks the smooth common-mode LO chirp faithfully!
  const double corr = normalizedCorrelation(ambigOut, cleanNoPilotChirped, 1024);
  const double purityDb = residualSuppressionDb(cleanNoPilotChirped, ambigOut, 1024);
  INFO("OTA low-RMS+chirp corr=" << corr << " purityDb=" << purityDb);
  REQUIRE(corr > 0.998);
  REQUIRE(purityDb > 26.0);
}
