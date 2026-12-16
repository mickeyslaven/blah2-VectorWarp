#include <catch2/catch_test_macros.hpp>

#include "data/IqData.h"
#include "process/ambiguity/Ambiguity.h"
#include "process/clutter/WienerHopf.h"
#include "process/conditioning/ArrayReferenceSynthesizer.h"
#include "process/conditioning/Atsc8VsbCodec.h"
#include "process/conditioning/AtscFullRemodulator.h"
#include "process/conditioning/AtscPilotProjector.h"
#include "process/conditioning/AtscPilotQuality.h"
#include "process/conditioning/AtscPilotReceipt.h"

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

TEST_CASE("RS corrects every shortened position and nonzero error magnitude", "[atsc][fec]") {
  AtscReedSolomon rs;
  std::array<uint8_t, kAtscRsPayloadBytes> payload{};
  for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>(i * 73);
  std::array<uint8_t, kAtscRsCodewordBytes> encoded{};
  rs.encode(payload.data(), encoded.data());
  for (unsigned magnitude = 1; magnitude <= 255; ++magnitude) {
    auto word = encoded;
    word[(magnitude - 1) % word.size()] ^= static_cast<uint8_t>(magnitude);
    REQUIRE_FALSE(rs.verify(word.data()));
    REQUIRE(rs.decode(word.data()) == 1);
    REQUIRE(word == encoded);
  }
  // Paired errors cancel at alpha^0. Other roots must still reject them.
  for (unsigned count = 2; count <= 10; ++count) {
    auto word = encoded;
    for (unsigned i = 0; i < count; ++i) word[i * (word.size() - 1) / (count - 1)] ^= 0xff;
    REQUIRE_FALSE(rs.verify(word.data()));
    REQUIRE(rs.decode(word.data()) == static_cast<int>(count));
    REQUIRE(word == encoded);
  }
}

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

TEST_CASE("ATSC full remodulation acquire/hold hysteresis and warm-start state coasting",
          "[atsc][remod][hysteresis]") {
  // 1. Config validation for hysteresis bounds.
  {
    AtscFullRemodulator::Config badMer{};
    badMer.sampleRateHz = 6144000u;
    badMer.minimumMerDb = 13.5;
    badMer.holdMinimumMerDb = 14.0;
    REQUIRE_THROWS_AS(AtscFullRemodulator(badMer), std::invalid_argument);

    AtscFullRemodulator::Config badCorr{};
    badCorr.sampleRateHz = 6144000u;
    badCorr.minimumRemodCorrelation = 0.80;
    badCorr.holdMinimumRemodCorrelation = 0.85;
    REQUIRE_THROWS_AS(AtscFullRemodulator(badCorr), std::invalid_argument);

    AtscFullRemodulator::Config nanHold{};
    nanHold.sampleRateHz = 6144000u;
    nanHold.holdMinimumMerDb = std::numeric_limits<double>::quiet_NaN();
    REQUIRE_THROWS_AS(AtscFullRemodulator(nanHold), std::invalid_argument);
  }

  constexpr uint32_t kFs = 6144000u;
  constexpr std::size_t kSamples = static_cast<std::size_t>(0.05 * kFs); // 50 ms CPI (~2.1 fields)
  const auto txSymbols = generateAtsc8VsbFields(4, 0xA15C2026ull, false);

  AtscModulationParams txParams{};
  txParams.sampleRateHz = static_cast<double>(kFs);
  txParams.startSymbolOffset = 4096.25;
  txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 + 1.5e-6);
  txParams.cfoHz = 72.5;
  txParams.complexGain = std::polar(1.0, 0.35);
  txParams.includePilot = true;

  std::vector<std::complex<double>> cleanWithPilot;
  modulateAtscSymbolsToBaseband(txSymbols, kSamples, txParams, cleanWithPilot);

  // Build 3 SNR regimes on clean direct-path waveform:
  //   - highSnr: post-EQ MER well above acquire floor (13.5 dB)
  //   - borderlineSnr: post-EQ MER inside hysteresis band [11.5, 13.5) dB (~12.5 dB)
  //   - belowHoldSnr: post-EQ MER below hold floor (< 11.5 dB)
  const auto highSnrRx = applyMultipathChannel(
      cleanWithPilot, static_cast<double>(kFs), {}, 21.0, 1001u);
  const auto borderlineRx = applyMultipathChannel(
      cleanWithPilot, static_cast<double>(kFs), {}, 12.2, 1002u);
  const auto belowHoldRx = applyMultipathChannel(
      cleanWithPilot, static_cast<double>(kFs), {}, 9.5, 1003u);

  // Pure white noise CPI for forced hard-fail coasting verification.
  std::vector<std::complex<double>> noiseRx(kSamples);
  {
    std::mt19937_64 rng(77777u);
    std::normal_distribution<double> g(0.0, 1.0);
    for (auto& v : noiseRx) v = {g(rng), g(rng)};
  }

  AtscFullRemodulator::Config cfg{};
  cfg.sampleRateHz = kFs;
  cfg.ibdfeIterations = 1;
  cfg.enableRsFec = false; // faster; keeps MER cleanly proportional to SNR
  cfg.minimumMerDb = 13.5;
  cfg.holdMinimumMerDb = 11.5;
  cfg.minimumRemodCorrelation = 0.80;
  cfg.holdMinimumRemodCorrelation = 0.72;
  cfg.maxHoldGraceCpis = 3u;
  cfg.maxTrackedStateCoastCpis = 2u;

  AtscFullRemodulator remod(cfg);
  std::vector<std::complex<double>> clutterOut, ambigOut;

  // 2. When UNLOCKED, borderline (~12.5 dB MER) MUST fail closed!
  {
    const auto m = remod.process(borderlineRx, clutterOut, ambigOut);
    INFO("unlocked borderline MER=" << m.postEqualizerMerDb << " corr=" << m.remodCorrelation
         << " reason=" << m.reason);
    REQUIRE(m.postEqualizerMerDb >= cfg.holdMinimumMerDb);
    REQUIRE(m.postEqualizerMerDb < cfg.minimumMerDb);
    REQUIRE(m.remodCorrelation >= cfg.holdMinimumRemodCorrelation);
    REQUIRE_FALSE(m.applied);
    REQUIRE(m.reason == "mer_below_threshold");
    REQUIRE_FALSE(remod.lockHeld());
    REQUIRE_FALSE(remod.hasTrackedState());
  }

  // 3. Initial acquisition on high-SNR CPI succeeds and locks!
  {
    const auto m = remod.process(highSnrRx, clutterOut, ambigOut);
    INFO("acquire MER=" << m.postEqualizerMerDb << " corr=" << m.remodCorrelation
         << " reason=" << m.reason);
    REQUIRE(m.applied);
    REQUIRE(m.locked);
    REQUIRE(m.reason == "qualified_atsc_full_remodulation");
    REQUIRE(remod.lockHeld());
    REQUIRE(remod.hasTrackedState());
    REQUIRE(remod.consecutiveGraceCpis() == 0u);
    REQUIRE(remod.consecutiveFailCpis() == 0u);
  }

  // 4. Once locked, hold lock across up to maxHoldGraceCpis (3) consecutive borderline CPIs!
  for (uint32_t grace = 1u; grace <= 3u; ++grace) {
    clutterOut.clear();
    ambigOut.clear();
    const auto m = remod.process(borderlineRx, clutterOut, ambigOut);
    INFO("grace=" << grace << " MER=" << m.postEqualizerMerDb << " corr=" << m.remodCorrelation
         << " reason=" << m.reason);
    REQUIRE(m.applied);
    REQUIRE(m.locked);
    REQUIRE(m.reason == "qualified_atsc_full_remodulation_hold");
    REQUIRE(remod.lockHeld());
    REQUIRE(remod.hasTrackedState());
    REQUIRE(remod.consecutiveGraceCpis() == grace);
    REQUIRE(remod.consecutiveFailCpis() == 0u);
    REQUIRE(clutterOut.size() == kSamples);
    REQUIRE(ambigOut.size() == kSamples);
  }

  // 5. 4th consecutive borderline CPI MUST fail closed and drop lockHeld, while preserving warm-start!
  {
    clutterOut.clear();
    ambigOut.clear();
    const auto m = remod.process(borderlineRx, clutterOut, ambigOut);
    INFO("4th grace MER=" << m.postEqualizerMerDb << " reason=" << m.reason);
    REQUIRE_FALSE(m.applied);
    REQUIRE(m.reason == "mer_below_threshold");
    REQUIRE_FALSE(remod.lockHeld());
    REQUIRE(remod.consecutiveGraceCpis() == 0u);
    REQUIRE(remod.consecutiveFailCpis() == 1u);
    REQUIRE(remod.hasTrackedState()); // warm-start coasting preserved on 1st fail!
    REQUIRE(clutterOut.empty());
    REQUIRE(ambigOut.empty());
  }

  // 6. Re-acquire resets grace/fail counters; a recovery mid-grace resets grace counter to 0.
  {
    const auto mAcq = remod.process(highSnrRx, clutterOut, ambigOut);
    REQUIRE(mAcq.applied);
    REQUIRE(mAcq.reason == "qualified_atsc_full_remodulation");
    REQUIRE(remod.consecutiveGraceCpis() == 0u);
    REQUIRE(remod.consecutiveFailCpis() == 0u);

    const auto mGrace = remod.process(borderlineRx, clutterOut, ambigOut);
    REQUIRE(mGrace.applied);
    REQUIRE(mGrace.reason == "qualified_atsc_full_remodulation_hold");
    REQUIRE(remod.consecutiveGraceCpis() == 1u);

    const auto mRecov = remod.process(highSnrRx, clutterOut, ambigOut);
    REQUIRE(mRecov.applied);
    REQUIRE(mRecov.reason == "qualified_atsc_full_remodulation");
    REQUIRE(remod.consecutiveGraceCpis() == 0u);
  }

  // 7. Immediate fail-closed below holdMinimumMerDb (< 11.5 dB), warm-start coasts across 2 failed CPIs,
  //    and cold-resets on the 3rd consecutive failed CPI (> maxTrackedStateCoastCpis).
  {
    clutterOut.clear();
    ambigOut.clear();
    const auto mBelow = remod.process(belowHoldRx, clutterOut, ambigOut);
    INFO("belowHold MER=" << mBelow.postEqualizerMerDb << " reason=" << mBelow.reason);
    REQUIRE_FALSE(mBelow.applied);
    REQUIRE(mBelow.postEqualizerMerDb < cfg.holdMinimumMerDb);
    REQUIRE(mBelow.reason == "mer_below_threshold");
    REQUIRE_FALSE(remod.lockHeld());
    REQUIRE(remod.consecutiveFailCpis() == 1u);
    REQUIRE(remod.hasTrackedState()); // 1 <= 2: warm-start preserved

    const auto mFail2 = remod.process(noiseRx, clutterOut, ambigOut);
    REQUIRE_FALSE(mFail2.applied);
    REQUIRE_FALSE(remod.lockHeld());
    REQUIRE(remod.consecutiveFailCpis() == 2u);
    REQUIRE(remod.hasTrackedState()); // 2 <= 2: warm-start still preserved

    const auto mFail3 = remod.process(noiseRx, clutterOut, ambigOut);
    REQUIRE_FALSE(mFail3.applied);
    REQUIRE_FALSE(remod.lockHeld());
    REQUIRE(remod.consecutiveFailCpis() == 3u);
    REQUIRE_FALSE(remod.hasTrackedState()); // 3 > 2: cold-reset tracked state!
    REQUIRE(remod.trackedCfoHz() == 0.0);
    REQUIRE(remod.trackedScoPpm() == 0.0);
  }
}

TEST_CASE("ATSC pilot projector decouples CFO lock from suppression dips with hold hysteresis",
          "[atsc][pilot][hysteresis]") {
  constexpr uint32_t kFs = 6144000u;
  constexpr std::size_t kSamples = 61440u; // 10 ms CPI
  constexpr double kCfoHz = 215.25;

  // 1. Config validation for new hysteresis & unlock fields.
  {
    AtscPilotProjector::Config badMargin{};
    badMargin.sampleRateHz = kFs;
    badMargin.holdHeldoutSuppressionMarginDb = -0.5;
    REQUIRE_THROWS_AS(AtscPilotProjector(badMargin), std::invalid_argument);

    AtscPilotProjector::Config badUnlock{};
    badUnlock.sampleRateHz = kFs;
    badUnlock.maxFailedCpisBeforeUnlock = 0u;
    REQUIRE_THROWS_AS(AtscPilotProjector(badUnlock), std::invalid_argument);
  }

  // Helper: synthesize CPI with exact first-half/second-half pilot amplitudes so
  // heldoutSuppressionDb = 20*log10(ampSecond / |ampSecond - ampFirst|) is tightly controlled
  // while the pilot carrier phase remains continuous for accurate CFO refinement!
  auto makePilotCpi = [&](double ampFirst, double ampSecond, double bgAmp, double cfoHz) {
    std::vector<std::complex<double>> iq(kSamples);
    const double pilotFreq = -kAtscSymbolRateHz / 4.0 + cfoHz;
    const std::complex<double> pilotStep = std::polar(1.0, 2.0 * kPi * pilotFreq / kFs);
    const std::complex<double> bgStep = std::polar(1.0, 2.0 * kPi * 303000.0 / kFs);
    std::complex<double> pilotOsc{1.0, 0.0}, bgOsc{0.0, 1.0};
    const std::size_t split = kSamples / 2u;
    for (std::size_t i = 0; i < kSamples; ++i) {
      const double pAmp = (i < split) ? ampFirst : ampSecond;
      iq[i] = pAmp * pilotOsc + bgAmp * bgOsc;
      pilotOsc *= pilotStep;
      bgOsc *= bgStep;
      if ((i & 4095u) == 4095u) {
        pilotOsc /= std::abs(pilotOsc);
        bgOsc /= std::abs(bgOsc);
      }
    }
    return iq;
  };

  // Clean steady pilot (~30+ dB heldout suppression, ~4.2% removed power)
  const auto cleanCpi = makePilotCpi(0.20, 0.20, 0.95, kCfoHz);
  // Borderline fade: |A2 - A1| / A2 = 0.562 -> ~5.0 dB suppression (inside [4.0, 6.0) hold band)
  const auto borderlineCpi = makePilotCpi(0.0875, 0.20, 0.95, kCfoHz);
  // Deep suppression fade: |A2 - A1| / A2 = 0.795 -> ~2.0 dB suppression (below 4.0 dB hold floor)
  const auto deepFadeCpi = makePilotCpi(0.041, 0.20, 0.95, kCfoHz);
  // Gross removedPowerFraction violation (pure pilot -> 100% removed > 25%)
  const auto excessivePowerCpi = makePilotCpi(0.20, 0.20, 0.0, kCfoHz);
  // Invalid CFO step jump (+60 Hz > maximumCfoStepHz = 5 Hz)
  const auto cfoJumpCpi = makePilotCpi(0.20, 0.20, 0.95, kCfoHz + 60.0);

  AtscPilotProjector::Config cfg{};
  cfg.sampleRateHz = kFs;
  cfg.minimumHeldoutSuppressionDb = 6.0;
  cfg.holdHeldoutSuppressionMarginDb = 2.0; // hold floor = 4.0 dB
  cfg.maxHoldGraceCpis = 3u;
  cfg.qualificationCpis = 3u;
  cfg.unlockFailures = 3u;
  cfg.maxFailedCpisBeforeUnlock = 3u;

  std::vector<std::complex<double>> out;

  // 2. Initial acquisition MUST reject borderline [4.0, 6.0) dB CPI when not yet held!
  {
    AtscPilotProjector fresh(cfg);
    REQUIRE(fresh.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true).reason == "cfo_lock_acquiring");
    REQUIRE(fresh.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true).reason == "cfo_lock_acquiring");
    const auto m = fresh.process(IqSampleView(borderlineCpi.data(), borderlineCpi.size()), out, kCfoHz, true);
    INFO("initial borderline supp=" << m.heldoutSuppressionDb << " reason=" << m.reason);
    REQUIRE(m.heldoutSuppressionDb >= 4.0);
    REQUIRE(m.heldoutSuppressionDb < 6.0);
    REQUIRE_FALSE(m.applied);
    REQUIRE(m.reason == "heldout_suppression_unqualified");
    REQUIRE(m.cfoLocked); // CFO lock acquired and retained across 1 failure
    REQUIRE(m.failedCpis == 1u);
  }

  // 3. Full lock -> hold across 3 grace CPIs -> fail on 4th -> immediate recovery without CFO re-acquire!
  AtscPilotProjector projector(cfg);
  REQUIRE_FALSE(projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true).applied);
  REQUIRE_FALSE(projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true).applied);
  {
    const auto mLock = projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true);
    REQUIRE(mLock.applied);
    REQUIRE(mLock.cfoLocked);
    REQUIRE(mLock.reason == "qualified_pilot_projection");
    REQUIRE(mLock.failedCpis == 0u);
  }

  // 3 consecutive grace CPIs in [4.0, 6.0) dB HOLD lock and apply projection!
  for (uint32_t g = 1u; g <= 3u; ++g) {
    const auto m = projector.process(IqSampleView(borderlineCpi.data(), borderlineCpi.size()), out, kCfoHz, true);
    INFO("pilot grace=" << g << " supp=" << m.heldoutSuppressionDb << " reason=" << m.reason);
    REQUIRE(m.applied);
    REQUIRE(m.qualified);
    REQUIRE(m.cfoLocked);
    REQUIRE(m.failedCpis == 0u);
    REQUIRE(m.reason == "qualified_pilot_projection_hold");
    REQUIRE(out.size() == kSamples);
  }

  // 4th consecutive grace CPI fails closed, but CFO lock stays warm (failedCpis == 1 < 3)!
  {
    const auto m = projector.process(IqSampleView(borderlineCpi.data(), borderlineCpi.size()), out, kCfoHz, true);
    REQUIRE_FALSE(m.applied);
    REQUIRE(m.reason == "heldout_suppression_unqualified");
    REQUIRE(m.cfoLocked);
    REQUIRE(m.failedCpis == 1u);
  }

  // Very next good CPI applies IMMEDIATELY (no cfo_lock_acquiring cascade)!
  {
    const auto m = projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true);
    REQUIRE(m.applied);
    REQUIRE(m.cfoLocked);
    REQUIRE(m.reason == "qualified_pilot_projection");
    REQUIRE(m.failedCpis == 0u);
  }

  // 4. Transient 1-CPI and 2-CPI deep suppression fade (< 4.0 dB) fails closed WITHOUT wiping CFO lock!
  {
    const auto mFade1 = projector.process(IqSampleView(deepFadeCpi.data(), deepFadeCpi.size()), out, kCfoHz, true);
    INFO("deepFade1 supp=" << mFade1.heldoutSuppressionDb << " reason=" << mFade1.reason);
    REQUIRE(mFade1.heldoutSuppressionDb < 4.0);
    REQUIRE_FALSE(mFade1.applied);
    REQUIRE(mFade1.reason == "heldout_suppression_unqualified");
    REQUIRE(mFade1.cfoLocked);
    REQUIRE(mFade1.failedCpis == 1u);

    // Immediate recovery on next good CPI!
    const auto mRec1 = projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true);
    REQUIRE(mRec1.applied);
    REQUIRE(mRec1.cfoLocked);
    REQUIRE(mRec1.reason == "qualified_pilot_projection");
    REQUIRE(mRec1.failedCpis == 0u);

    // 2 consecutive deep fades still keep CFO lock warm!
    const auto mF1 = projector.process(IqSampleView(deepFadeCpi.data(), deepFadeCpi.size()), out, kCfoHz, true);
    const auto mF2 = projector.process(IqSampleView(deepFadeCpi.data(), deepFadeCpi.size()), out, kCfoHz, true);
    REQUIRE_FALSE(mF1.applied);
    REQUIRE_FALSE(mF2.applied);
    REQUIRE(mF2.cfoLocked);
    REQUIRE(mF2.failedCpis == 2u);

    const auto mRec2 = projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true);
    REQUIRE(mRec2.applied);
    REQUIRE(mRec2.cfoLocked);
    REQUIRE(mRec2.failedCpis == 0u);
  }

  // 5. Safety guarantees preserved while held: gross removedPowerFraction & CFO step jump fail closed!
  {
    const auto mPow = projector.process(IqSampleView(excessivePowerCpi.data(), excessivePowerCpi.size()), out, kCfoHz, true);
    REQUIRE_FALSE(mPow.applied);
    REQUIRE(mPow.reason == "removed_power_unqualified");
    REQUIRE(mPow.cfoLocked);
    REQUIRE(mPow.failedCpis == 1u);

    // Recover before testing CFO step jump.
    REQUIRE(projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true).applied);

    const auto mStep = projector.process(IqSampleView(cfoJumpCpi.data(), cfoJumpCpi.size()), out, kCfoHz + 60.0, true);
    REQUIRE_FALSE(mStep.applied);
    REQUIRE(mStep.reason == "cfo_step_unqualified");
    REQUIRE(mStep.cfoLocked);
    REQUIRE(mStep.failedCpis == 1u);

    // Recover before testing sustained failure unlock.
    REQUIRE(projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true).applied);
  }

  // 6. Sustained failure (3 consecutive deep fades >= maxFailedCpisBeforeUnlock) cleanly drops CFO lock!
  {
    const auto m1 = projector.process(IqSampleView(deepFadeCpi.data(), deepFadeCpi.size()), out, kCfoHz, true);
    const auto m2 = projector.process(IqSampleView(deepFadeCpi.data(), deepFadeCpi.size()), out, kCfoHz, true);
    const auto m3 = projector.process(IqSampleView(deepFadeCpi.data(), deepFadeCpi.size()), out, kCfoHz, true);
    REQUIRE(m1.cfoLocked);
    REQUIRE(m1.failedCpis == 1u);
    REQUIRE(m2.cfoLocked);
    REQUIRE(m2.failedCpis == 2u);
    REQUIRE_FALSE(m3.applied);
    REQUIRE(m3.reason == "heldout_suppression_unqualified");
    REQUIRE_FALSE(m3.cfoLocked);
    REQUIRE(m3.failedCpis == 0u);
    REQUIRE(m3.qualifiedCpis == 0u);
    REQUIRE(m3.cfoHz == 0.0);

    // Next clean CPI now must re-acquire CFO lock.
    const auto mReacq = projector.process(IqSampleView(cleanCpi.data(), cleanCpi.size()), out, kCfoHz, true);
    REQUIRE_FALSE(mReacq.applied);
    REQUIRE(mReacq.reason == "cfo_lock_acquiring");
    REQUIRE_FALSE(mReacq.cfoLocked);
  }
}

TEST_CASE("AtscPilotReceipt decodes pilot and remodulation hold reasons with exact suppression floors",
          "[atsc][pilot][receipt][hysteresis]") {
  constexpr uint32_t kFs = 6144000u;
  constexpr uint32_t kSamples = 61513u;

  auto makeAppliedWords = [](uint32_t reasonCode, double heldoutDb, double removedPowerFraction) {
    AtscPilotReceipt::Words w{};
    w[0] = 1u; // tracking active
    w[1] = 1u; // cfoLocked
    w[2] = 3u; // qualifiedCpis
    w[3] = 0u; // failedCpis
    w[4] = 1u; // pilotCandidate
    w[5] = reasonCode;
    w[6] = 1u; // applied
    w[7] = 1u; // quality available
    const double cfo = 423.375;
    const double coh = 0.92;
    const double p2r = 14.0;
    std::memcpy(&w[8], &cfo, sizeof(double));
    std::memcpy(&w[12], &cfo, sizeof(double));
    std::memcpy(&w[14], &coh, sizeof(double));
    std::memcpy(&w[16], &heldoutDb, sizeof(double));
    std::memcpy(&w[18], &removedPowerFraction, sizeof(double));
    std::memcpy(&w[20], &p2r, sizeof(double));
    return w;
  };

  REQUIRE(AtscPilotReceipt::encodeReason("qualified_pilot_projection_hold") ==
          AtscPilotReceipt::kQualifiedPilotHoldReason);
  REQUIRE(AtscPilotReceipt::encodeReason("qualified_atsc_full_remodulation_hold") ==
          AtscPilotReceipt::kQualifiedRemodHoldReason);

  // Pilot hold accepts >= 4.0 dB (e.g. 4.5 dB) and rejects < 4.0 dB (e.g. 3.5 dB).
  {
    const auto wPass = makeAppliedWords(AtscPilotReceipt::kQualifiedPilotHoldReason, 4.5, 0.069);
    const auto dec = AtscPilotReceipt::decode(wPass, kSamples, kFs);
    REQUIRE(dec.projection.available);
    REQUIRE(dec.projection.qualified);
    REQUIRE(dec.projection.applied);
    REQUIRE(dec.projection.cfoLocked);
    REQUIRE(dec.projection.reason == "qualified_pilot_projection_hold");
    REQUIRE(dec.projection.heldoutSuppressionDb == 4.5);

    const auto wFail = makeAppliedWords(AtscPilotReceipt::kQualifiedPilotHoldReason, 3.5, 0.069);
    REQUIRE_THROWS_AS(AtscPilotReceipt::decode(wFail, kSamples, kFs), std::invalid_argument);
  }

  // Standard pilot acquire still requires >= 6.0 dB (4.5 dB must throw).
  {
    const auto wFail = makeAppliedWords(AtscPilotReceipt::kQualifiedPilotReason, 4.5, 0.069);
    REQUIRE_THROWS_AS(AtscPilotReceipt::decode(wFail, kSamples, kFs), std::invalid_argument);
  }

  // Remodulation hold decodes cleanly and enforces the >= 6.0 dB floor populated by GpuAtscRemod.
  {
    const auto wRemodHold = makeAppliedWords(AtscPilotReceipt::kQualifiedRemodHoldReason, 12.1, 0.069);
    const auto dec = AtscPilotReceipt::decode(wRemodHold, kSamples, kFs);
    REQUIRE(dec.projection.available);
    REQUIRE(dec.projection.qualified);
    REQUIRE(dec.projection.applied);
    REQUIRE(dec.projection.cfoLocked);
    REQUIRE(dec.projection.reason == "qualified_atsc_full_remodulation_hold");
    REQUIRE(dec.projection.heldoutSuppressionDb == 12.1);

    const auto wRemodHoldBad = makeAppliedWords(AtscPilotReceipt::kQualifiedRemodHoldReason, 5.5, 0.069);
    REQUIRE_THROWS_AS(AtscPilotReceipt::decode(wRemodHoldBad, kSamples, kFs), std::invalid_argument);
  }
}

TEST_CASE("ATSC 1.0 mismatched CAF reference blanks syncs and whitens spectrum without ECA degradation",
          "[atsc][remod][atsc-mismatched-caf-ref]") {
  // 1. Config validation for whitening regularization.
  {
    AtscFullRemodulator::Config badZero{};
    badZero.sampleRateHz = 6144000u;
    badZero.ambiguityWhiteningReg = 0.0;
    REQUIRE_THROWS_AS(AtscFullRemodulator(badZero), std::invalid_argument);

    AtscFullRemodulator::Config badNeg{};
    badNeg.sampleRateHz = 6144000u;
    badNeg.ambiguityWhiteningReg = -0.05;
    REQUIRE_THROWS_AS(AtscFullRemodulator(badNeg), std::invalid_argument);

    AtscFullRemodulator::Config badNan{};
    badNan.sampleRateHz = 6144000u;
    badNan.ambiguityWhiteningReg = std::numeric_limits<double>::quiet_NaN();
    REQUIRE_THROWS_AS(AtscFullRemodulator(badNan), std::invalid_argument);
  }

  // 2. Synthesize a realistic 0.5 s ATSC 1.0 8-VSB signal at 6.144 MS/s (~20.66 Data Fields)
  //    with exact segment syncs (every 832 syms), field syncs (every 313 segments), pilot,
  //    8-VSB trellis/RS data, CFO, SCO, multipath, and AWGN.
  constexpr uint32_t kFs = 6144000u;
  constexpr double kFsD = static_cast<double>(kFs);
  constexpr std::size_t kSamples = static_cast<std::size_t>(0.5 * kFs); // 3,072,000 samples (0.5 s)

  const auto txSymbols = generateAtsc8VsbFields(22, 0xCAFBEEF1ull, false);
  AtscModulationParams txParams{};
  txParams.sampleRateHz = kFsD;
  txParams.startSymbolOffset = 3456.42;
  txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 + 1.5e-6);
  txParams.cfoHz = 125.0;
  txParams.complexGain = std::polar(1.0, 0.58);
  txParams.includePilot = true;

  std::vector<std::complex<double>> cleanWithPilot, cleanNoPilot;
  modulateAtscSymbolsToBaseband(txSymbols, kSamples, txParams, cleanWithPilot);
  subtractAtscAnalyticalPilot(cleanWithPilot, txParams, cleanNoPilot);

  // Also isolate the exact Field-Sync-only transmitted waveform (zero on data & data-segment syncs)
  // to directly quantify the deterministic +-20.7 Hz / +-41.3 Hz / +-62.0 Hz Field-Sync CAF peaks
  // independently of the 0.5 s random-data variance floor (-64.3 dB).
  std::vector<double> fieldSyncOnlySyms(txSymbols.size(), 0.0);
  for (std::size_t f = 0; f * kAtscFieldSymbols < txSymbols.size(); ++f) {
    const std::size_t base = f * kAtscFieldSymbols;
    const std::size_t len = std::min(kAtscSegmentSymbols, txSymbols.size() - base);
    std::copy_n(txSymbols.data() + base, len, fieldSyncOnlySyms.data() + base);
  }
  AtscModulationParams fsOnlyParams = txParams;
  fsOnlyParams.includePilot = false;
  std::vector<std::complex<double>> cleanFieldSyncOnly;
  modulateAtscSymbolsToBaseband(fieldSyncOnlySyms, kSamples, fsOnlyParams, cleanFieldSyncOnly);

  const std::vector<EchoPath> echoes = {
      {-14.0, std::polar(0.35, -0.8)},
      {+32.0, std::polar(0.45, 1.6)},
      {+110.0, std::polar(0.30, -1.9)},
  };
  const auto rx = applyMultipathChannel(cleanWithPilot, kFsD, echoes, 22.0, 0xCAFE2026u);

  // 3. Run standard remodulator vs mismatched CAF remodulator on identical input.
  AtscFullRemodulator::Config stdCfg{};
  stdCfg.sampleRateHz = kFs;
  stdCfg.ibdfeIterations = 2;
  stdCfg.enableRsFec = true;
  stdCfg.suppressPilotInAmbiguityOutput = true;
  stdCfg.blankSyncsInAmbiguityOutput = false;
  stdCfg.whitenAmbiguityOutput = false;

  AtscFullRemodulator::Config misCfg = stdCfg;
  misCfg.blankSyncsInAmbiguityOutput = true;
  misCfg.whitenAmbiguityOutput = true;
  misCfg.ambiguityWhiteningReg = 0.05;

  std::vector<std::complex<double>> stdClutter, stdAmbig;
  std::vector<std::complex<double>> misClutter, misAmbig;
  const auto stdM = AtscFullRemodulator(stdCfg).process(rx, stdClutter, stdAmbig);
  const auto misM = AtscFullRemodulator(misCfg).process(rx, misClutter, misAmbig);

  REQUIRE(stdM.applied);
  REQUIRE(misM.applied);
  REQUIRE_FALSE(stdM.syncsBlankedInAmbiguity);
  REQUIRE_FALSE(stdM.whitenedInAmbiguity);
  REQUIRE(stdM.blankedSymbolFraction == 0.0);
  REQUIRE(misM.syncsBlankedInAmbiguity);
  REQUIRE(misM.whitenedInAmbiguity);
  REQUIRE(misM.blankedSymbolFraction > 0.0075);
  REQUIRE(misM.blankedSymbolFraction < 0.0085);

  // 4. ECA reference (clutterOutput) MUST be 100% bit-for-bit identical!
  REQUIRE(misClutter.size() == stdClutter.size());
  REQUIRE(misClutter == stdClutter);
  REQUIRE(misAmbig.size() == stdAmbig.size());

  // Verify exact RMS preservation on ambiguityOutput.
  auto calcPower = [](const std::vector<std::complex<double>>& v, std::size_t margin) {
    double p = 0.0;
    for (std::size_t k = margin; k + margin < v.size(); ++k) p += std::norm(v[k]);
    return p;
  };
  const double stdAmbigPowFull = calcPower(stdAmbig, 0u);
  const double misAmbigPowFull = calcPower(misAmbig, 0u);
  REQUIRE(std::abs(std::sqrt(misAmbigPowFull / stdAmbigPowFull) - 1.0) < 1e-9);

  // 5. Evaluate Mainlobe SNR loss (<= 0.5 dB).
  constexpr std::size_t kMargin = 1024u;
  auto mainlobeRho2 = [&](const std::vector<std::complex<double>>& ref) {
    std::complex<double> dot{0.0, 0.0};
    double pS = 0.0, pR = 0.0;
    for (std::size_t k = kMargin; k + kMargin < kSamples; ++k) {
      dot += cleanNoPilot[k] * std::conj(ref[k]);
      pS += std::norm(cleanNoPilot[k]);
      pR += std::norm(ref[k]);
    }
    return std::norm(dot) / (pS * pR);
  };
  const double rhoStd2 = mainlobeRho2(stdAmbig);
  const double rhoMis2 = mainlobeRho2(misAmbig);
  const double snrLossVsStdDb = 10.0 * std::log10(rhoStd2 / rhoMis2);
  const double snrLossVsIdealDb = -10.0 * std::log10(rhoMis2);

  // Helper: Cross-ambiguity |CAF(sig, ref; delaySamples, dopplerHz)|.
  // Use Hann window at delay == 0 to suppress mainlobe Doppler sinc skirts, and
  // full rectangular integration at non-zero delays for true coherent processing gain.
  auto evalCafMag = [&](const std::vector<std::complex<double>>& sig,
                        const std::vector<std::complex<double>>& ref,
                        int64_t delaySamples,
                        double dopplerHz,
                        bool applyHann) -> double {
    const std::size_t kBegin = std::max<std::size_t>(
        kMargin, (delaySamples > 0) ? static_cast<std::size_t>(delaySamples) + kMargin : kMargin);
    const std::size_t kEnd = std::min<std::size_t>(
        kSamples - kMargin,
        (delaySamples < 0) ? (kSamples - kMargin - static_cast<std::size_t>(-delaySamples))
                           : (kSamples - kMargin));
    if (kEnd <= kBegin) return 0.0;
    const std::size_t len = kEnd - kBegin;
    const double invSpan = 2.0 * kPi / static_cast<double>(len - 1u);
    const bool hasDoppler = std::abs(dopplerHz) > 1e-9;
    const std::complex<double> step = hasDoppler
        ? std::polar(1.0, -2.0 * kPi * dopplerHz / kFsD)
        : std::complex<double>{1.0, 0.0};
    std::complex<double> osc{1.0, 0.0};
    std::complex<double> acc{0.0, 0.0};
    for (std::size_t i = 0; i < len; ++i) {
      const std::size_t k = kBegin + i;
      const double w = applyHann ? (0.5 * (1.0 - std::cos(invSpan * static_cast<double>(i)))) : 1.0;
      const std::complex<double> prod = sig[k] * std::conj(ref[static_cast<std::size_t>(
          static_cast<int64_t>(k) - delaySamples)]);
      if (hasDoppler) {
        acc += (w * prod) * osc;
        osc *= step;
        if ((i & 4095u) == 4095u) osc /= std::abs(osc);
      } else {
        acc += w * prod;
      }
    }
    return std::abs(acc);
  };

  // Evaluate standard & mismatched CAF at the EXACT same ghost cell (the lag near
  // `delaySamplesExact` where the standard CAF ghost peaks) to avoid multi-lag max-selection
  // noise bias on the suppressed mismatched floor.
  auto evalGhostCellPairDb = [&](const std::vector<std::complex<double>>& sig,
                                 double mainStd,
                                 double mainMis,
                                 double delaySamplesExact,
                                 int radius,
                                 double dopplerHz,
                                 bool applyHann,
                                 double& outStdDb,
                                 double& outMisDb) {
    const int64_t center = static_cast<int64_t>(std::llround(delaySamplesExact));
    int64_t bestLag = center;
    double bestStd = -1.0;
    for (int d = -radius; d <= radius; ++d) {
      const double v = evalCafMag(sig, stdAmbig, center + d, dopplerHz, applyHann);
      if (v > bestStd) {
        bestStd = v;
        bestLag = center + d;
      }
    }
    const double misVal = evalCafMag(sig, misAmbig, bestLag, dopplerHz, applyHann);
    outStdDb = 20.0 * std::log10(std::max(bestStd, 1e-30) / std::max(mainStd, 1e-30));
    outMisDb = 20.0 * std::log10(std::max(misVal, 1e-30) / std::max(mainMis, 1e-30));
  };

  const double mainStdRect = evalCafMag(cleanNoPilot, stdAmbig, 0, 0.0, false);
  const double mainMisRect = evalCafMag(cleanNoPilot, misAmbig, 0, 0.0, false);
  const double mainStdHann = evalCafMag(cleanNoPilot, stdAmbig, 0, 0.0, true);
  const double mainMisHann = evalCafMag(cleanNoPilot, misAmbig, 0, 0.0, true);

  // 6. 23.18 km Segment-Sync range ghost (delay = 832 symbols = 77.307 us, fd = 0 Hz).
  const double segDelaySamples = static_cast<double>(kAtscSegmentSymbols) * kFsD / txParams.symbolRateHz;
  double segGhostStdDb = 0.0, segGhostMisDb = 0.0;
  evalGhostCellPairDb(cleanNoPilot, mainStdRect, mainMisRect, segDelaySamples, 2, 0.0, false,
                      segGhostStdDb, segGhostMisDb);
  const double segGhostSuppDb = segGhostStdDb - segGhostMisDb;

  // 7. Field-Sync Doppler ghosts (+-20.66 Hz, +-41.33 Hz, +-61.99 Hz):
  //    (a) Full-signal +-41.33 Hz Field-Sync Doppler ghosts at 2-field (48.4 ms) delay
  //        (exact in-phase PN511 + all 3xPN63 alignment) and 1-field (24.2 ms) delay:
  const double fieldDelaySamples = static_cast<double>(kAtscFieldSymbols) * kFsD / txParams.symbolRateHz;
  const double frameDelaySamples = 2.0 * fieldDelaySamples;
  const double fFieldHz = txParams.symbolRateHz / static_cast<double>(kAtscFieldSymbols); // 41.328 Hz
  const double fFrameHz = 0.5 * fFieldHz;                                                 // 20.664 Hz
  double fs41PosStdDb = 0.0, fs41PosMisDb = 0.0;
  double fs41NegStdDb = 0.0, fs41NegMisDb = 0.0;
  evalGhostCellPairDb(cleanNoPilot, mainStdRect, mainMisRect, frameDelaySamples, 1, +fFieldHz, false,
                      fs41PosStdDb, fs41PosMisDb);
  evalGhostCellPairDb(cleanNoPilot, mainStdRect, mainMisRect, frameDelaySamples, 1, -fFieldHz, false,
                      fs41NegStdDb, fs41NegMisDb);
  const double fs41MeanStdPow = 0.5 * (std::pow(10.0, fs41PosStdDb / 10.0) + std::pow(10.0, fs41NegStdDb / 10.0));
  const double fs41MeanMisPow = 0.5 * (std::pow(10.0, fs41PosMisDb / 10.0) + std::pow(10.0, fs41NegMisDb / 10.0));
  const double fs41FullSuppDb = 10.0 * std::log10(fs41MeanStdPow / std::max(fs41MeanMisPow, 1e-30));

  //    (b) Zero-delay +-41.33 Hz / +-82.66 Hz Doppler axis (Hann-windowed): verify adjacent-segment
  //        energy balance prevents the -49.9 dB periodic blanking notch!
  const double zeroDelay41MisDb =
      20.0 * std::log10(std::max(evalCafMag(cleanNoPilot, misAmbig, 0, +fFieldHz, true), 1e-30) /
                        std::max(mainMisHann, 1e-30));
  const double zeroDelay82MisDb =
      20.0 * std::log10(std::max(evalCafMag(cleanNoPilot, misAmbig, 0, +2.0 * fFieldHz, true), 1e-30) /
                        std::max(mainMisHann, 1e-30));

  //    (c) Deterministic Field-Sync CAF peaks at +-20.66 Hz (PN63 lag 63 syms = 5.85 us)
  //        and +-41.33 Hz (lag 0 & 1 field) and +-61.99 Hz (lag 63 syms):
  const double pn63DelaySamples = 63.0 * kFsD / txParams.symbolRateHz;
  double fs20PosStdDb = 0.0, fs20PosMisDb = 0.0;
  double fs20NegStdDb = 0.0, fs20NegMisDb = 0.0;
  evalGhostCellPairDb(cleanFieldSyncOnly, mainStdRect, mainMisRect, pn63DelaySamples, 1, +fFrameHz, false,
                      fs20PosStdDb, fs20PosMisDb);
  evalGhostCellPairDb(cleanFieldSyncOnly, mainStdRect, mainMisRect, pn63DelaySamples, 1, -fFrameHz, false,
                      fs20NegStdDb, fs20NegMisDb);
  const double fs20SuppDb = std::min(fs20PosStdDb - fs20PosMisDb, fs20NegStdDb - fs20NegMisDb);

  double fs41DetStdDb = 0.0, fs41DetMisDb = 0.0;
  evalGhostCellPairDb(cleanFieldSyncOnly, mainStdHann, mainMisHann, 0.0, 0, +fFieldHz, true,
                      fs41DetStdDb, fs41DetMisDb);
  const double fs41DetSuppDb = fs41DetStdDb - fs41DetMisDb;

  double fs62DetStdDb = 0.0, fs62DetMisDb = 0.0;
  evalGhostCellPairDb(cleanFieldSyncOnly, mainStdRect, mainMisRect, pn63DelaySamples, 1, +3.0 * fFrameHz, false,
                      fs62DetStdDb, fs62DetMisDb);
  const double fs62DetSuppDb = fs62DetStdDb - fs62DetMisDb;

  std::cout << std::fixed << std::setprecision(2)
            << "\n=== ATSC 1.0 Mismatched CAF Reference Benchmark (0.5 s CPI @ 6.144 MS/s) ===\n"
            << "  Blanked symbol fraction: " << std::setprecision(5) << misM.blankedSymbolFraction
            << " (syncsBlanked=" << misM.syncsBlankedInAmbiguity
            << ", whitened=" << misM.whitenedInAmbiguity << ")\n"
            << std::setprecision(3)
            << "  Mainlobe SNR loss: " << snrLossVsStdDb << " dB vs std ("
            << snrLossVsIdealDb << " dB vs ideal)\n"
            << std::setprecision(2)
            << "  23.18 km Segment-Sync range ghost (77.3 us): std=" << segGhostStdDb
            << " dB -> mis=" << segGhostMisDb << " dB (suppression: +" << segGhostSuppDb << " dB)\n"
            << "  Full-signal +-41.3 Hz Field-Sync ghost (48.4 ms): std=" << fs41PosStdDb
            << "/" << fs41NegStdDb << " dB -> mis=" << fs41PosMisDb << "/" << fs41NegMisDb
            << " dB (mean suppression: +" << fs41FullSuppDb << " dB)\n"
            << "  Zero-delay +-41.3 / +-82.7 Hz check (energy-balanced): "
            << zeroDelay41MisDb << " dB / " << zeroDelay82MisDb << " dB\n"
            << "  Det. Field-Sync +-20.7 Hz ghost (PN63 5.85 us): std=" << fs20PosStdDb
            << "/" << fs20NegStdDb << " dB -> mis=" << fs20PosMisDb << "/" << fs20NegMisDb
            << " dB (min suppression: +" << fs20SuppDb << " dB)\n"
            << "  Det. Field-Sync +41.3 Hz / +62.0 Hz suppression: +" << fs41DetSuppDb
            << " dB / +" << fs62DetSuppDb << " dB\n";

  REQUIRE(snrLossVsStdDb <= 0.5);
  REQUIRE(snrLossVsIdealDb <= 0.5);
  REQUIRE(segGhostSuppDb >= 12.0);
  REQUIRE(fs41FullSuppDb >= 10.0);
  REQUIRE(fs20SuppDb >= 10.0);
  REQUIRE(fs41DetSuppDb >= 10.0);
  REQUIRE(fs62DetSuppDb >= 10.0);
  REQUIRE(zeroDelay41MisDb < -57.0);
  REQUIRE(zeroDelay82MisDb < -57.0);
}

TEST_CASE("ATSC CPU DA-CIR handles postcursorTaps > 256 without lag index underflow",
          "[atsc][remod][dacir]") {
  constexpr uint32_t kFs = 6144000u;
  constexpr std::size_t kSamples = 491520u; // 80 ms CPI (~860K symbols)
  const auto syms = generateAtsc8VsbFields(4, 0xDAC1257ull);
  AtscModulationParams txParams{};
  txParams.sampleRateHz = double(kFs);
  txParams.symbolRateHz = kAtscSymbolRateHz;
  txParams.startSymbolOffset = 14000.5;
  txParams.cfoHz = 45.0;
  txParams.includePilot = true;

  std::vector<std::complex<double>> tx;
  modulateAtscSymbolsToBaseband(syms, kSamples, txParams, tx);

  AtscFullRemodulator::Config cfg{};
  cfg.sampleRateHz = kFs;
  cfg.precursorTaps = 48;
  cfg.postcursorTaps = 257; // L = 306 > lPre + 256 = 304 (previously underflowed n - lagXx!)
  cfg.ibdfeIterations = 2;

  AtscFullRemodulator remod(cfg);
  std::vector<std::complex<double>> clutterOut, ambigOut;
  const auto m = remod.process(IqSampleView(tx.data(), tx.size()), clutterOut, ambigOut);
  REQUIRE(m.applied);
  REQUIRE(m.locked);
  REQUIRE(m.postEqualizerMerDb > 22.0);
  REQUIRE(clutterOut.size() == kSamples);
  REQUIRE(ambigOut.size() == kSamples);
}
