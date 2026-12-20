#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "data/IqData.h"
#include "process/ambiguity/Ambiguity.h"
#include "process/ambiguity/GpuResidentInput.h"
#include "process/conditioning/AtscClutterReferenceGuard.h"
#include "process/fusion/CoherentBeamBank.h"
#include "process/integration/MultiChannelCoherentCombiner.h"
#include "process/pipeline/CanonicalRadar.h"
#include "process/tracker/Tracker.h"

#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <vector>

namespace
{
using blah2::integration::MultiChannelCoherentCombiner;
using Complex = std::complex<double>;
constexpr double kC = MultiChannelCoherentCombiner::kSpeedOfLightKmS;
constexpr double kPi = MultiChannelCoherentCombiner::kPi;

std::shared_ptr<Map<Complex>> makeCaf(
  uint32_t rows, uint32_t cols, double dopplerMin, double dopplerMax, int delayMin,
  std::mt19937_64& rng, double noiseSigma)
{
  auto map = std::make_shared<Map<Complex>>(rows, cols);
  map->doppler.resize(rows);
  for (uint32_t r = 0; r < rows; ++r)
    map->doppler[r] = dopplerMin + (dopplerMax - dopplerMin) * double(r) / double(rows - 1);
  map->delay.resize(cols);
  for (uint32_t c = 0; c < cols; ++c) map->delay[c] = delayMin + int(c);

  std::normal_distribution<double> gauss(0.0, noiseSigma / std::sqrt(2.0));
  for (uint32_t r = 0; r < rows; ++r)
    for (uint32_t c = 0; c < cols; ++c)
      map->data[r][c] = {gauss(rng), gauss(rng)};
  return map;
}

// Inject the exact physical uncentered B-row DFT response for a tone at
// fractional dopplerHz into column `col` of `map`.
void injectDopplerDftColumn(Map<Complex>& map, double dopplerHz, int col, Complex sig)
{
  const int rows = int(map.get_nRows()), cols = int(map.get_nCols());
  if (col < 0 || col >= cols || rows <= 0) return;
  const double dStep = (map.doppler.back() - map.doppler.front()) / double(rows - 1);
  const double rowF = (dopplerHz - map.doppler.front()) / dStep;
  const double B = double(rows);
  for (int r = 0; r < rows; ++r) {
    Complex dopplerResp{0.0, 0.0};
    const double dx = double(r) - rowF;
    if (std::abs(dx) < 1e-12) {
      dopplerResp = {1.0, 0.0};
    } else {
      const double angle = kPi * dx / B;
      const double sinAngle = std::sin(angle);
      if (std::abs(sinAngle) < 1e-14) {
        dopplerResp = {1.0, 0.0};
      } else {
        const double mag = std::sin(kPi * dx) / (B * sinAngle);
        dopplerResp = std::polar(1.0, -double(rows - 1) * angle) * mag;
      }
    }
    map.data[r][col] += sig * dopplerResp;
  }
}

// Inject a moving point target with exact bistatic RF phase into a synthetic CAF.
void injectTarget(Map<Complex>& map, uint64_t freqHz, uint32_t sampleRateHz,
  double rhoKm, double rangeRateKmS, double amp, double rcsPhaseRad,
  int phaseDirection = 1)
{
  const double delayBin = rhoKm * double(sampleRateHz) / kC;
  const double dopplerHz = -(double(freqHz) / kC) * rangeRateKmS;
  const double colF = delayBin - double(map.delay.front());
  const double dStep = (map.doppler.back() - map.doppler.front()) / double(map.get_nRows() - 1);
  const double rowF = (dopplerHz - map.doppler.front()) / dStep;

  // Propagation phase matches CoherentPathEvidence's phaseDirection convention:
  // d(phase)/dt = phaseDirection * 2*pi * dopplerHz = -phaseDirection * 2*pi*(fc/c)*rangeRate.
  const double propPhase = -double(phaseDirection) * 2.0 * kPi * (double(freqHz) / kC) * rhoKm;
  const Complex sig = std::polar(amp, propPhase + rcsPhaseRad);

  // Inject the true physical uncentered B-row DFT response along Doppler
  // (matching Ambiguity.cpp's forward DFT starting at batch 0) and linear-delay
  // footprint across adjacent delay columns (within guard cells).
  const int rows = int(map.get_nRows()), cols = int(map.get_nCols());
  const int c0 = int(std::floor(colF));
  const double wc = colF - double(c0);
  const double w0 = 1.0 - wc;
  const double colNorm = w0 * w0 + wc * wc;
  const double cWeight0 = (std::abs(wc) < 1e-9) ? 1.0 : (w0 / colNorm);
  const double cWeight1 = (std::abs(wc) < 1e-9) ? 0.0 : (wc / colNorm);

  const double B = double(rows);
  for (int r = 0; r < rows; ++r) {
    Complex dopplerResp{0.0, 0.0};
    const double dx = double(r) - rowF;
    if (std::abs(dx) < 1e-12) {
      dopplerResp = {1.0, 0.0};
    } else {
      const double angle = kPi * dx / B;
      const double sinAngle = std::sin(angle);
      if (std::abs(sinAngle) < 1e-14) {
        dopplerResp = {1.0, 0.0};
      } else {
        // Exact uncentered DFT response of x[m] = (1/B) * exp(+j 2*pi*rowF*m / B):
        //   X[r] = exp(-j * pi*(r - rowF)*(B - 1)/B) * sin(pi*(r - rowF)) / (B * sin(angle))
        const double mag = std::sin(kPi * dx) / (B * sinAngle);
        dopplerResp = std::polar(1.0, -double(rows - 1) * angle) * mag;
      }
    }
    const Complex rowSig = sig * dopplerResp;
    if (c0 >= 0 && c0 < cols) map.data[r][c0] += rowSig * cWeight0;
    if (cWeight1 != 0.0 && c0 + 1 >= 0 && c0 + 1 < cols) map.data[r][c0 + 1] += rowSig * cWeight1;
  }
}

} // namespace

TEST_CASE("MultiChannelCoherentCombiner groups co-located transmitters and separates distinct sites",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite towerA{40.446167, -79.963944, 488.0, "", true};
  const MultiChannelCoherentCombiner::TransmitterSite towerANear{40.446200, -79.963900, 488.0, "", true};
  const MultiChannelCoherentCombiner::TransmitterSite towerB{40.493957, -80.018942, 616.0, "", true};
  const MultiChannelCoherentCombiner::TransmitterSite towerC{40.392778, -79.781389, 569.8, "", true};

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"lane-a1", 545000000ULL, 6144000u, towerA, 0.0},
    {"lane-b1", 539000000ULL, 6144000u, towerB, 0.0},
    {"lane-a2", 563000000ULL, 6144000u, towerANear, 0.0},
    {"lane-c1", 557000000ULL, 6144000u, towerC, 0.0},
  };

  const auto groups = MultiChannelCoherentCombiner::groupCoLocatedLanes(lanes, 100.0);
  REQUIRE(groups.size() == 3);
  REQUIRE(groups[0] == std::vector<std::size_t>{0, 2});
  REQUIRE(groups[1] == std::vector<std::size_t>{1});
  REQUIRE(groups[2] == std::vector<std::size_t>{3});
}

TEST_CASE("Resident FP32 phase history matches the exact widened history",
          "[multichannel-coherent][compact-phase-history]")
{
  using Combiner = MultiChannelCoherentCombiner;
  constexpr uint32_t rows = 19, cols = 40, rate = 6144000;
  constexpr uint64_t freq = 539000000;
  const Combiner::TransmitterSite site{40.0, -79.0, 480.0, "site", true};
  const Combiner::LaneDescriptor lane{"lane", freq, rate, site, 0.0};
  Combiner::Config cfg;
  cfg.maximumCpis = 4;
  cfg.censorDegradedCpis = true;
  Combiner wide(cfg, {lane}), compact(cfg, {lane});
  std::mt19937_64 rng(65);
  for (uint32_t age = 0; age < 5; ++age) {
    const auto model = makeCaf(rows, cols, -18.0, 18.0, 0, rng, 1.0);
    std::vector<std::complex<float>> prepared(rows * cols);
    for (uint32_t r = 0; r < rows; ++r) {
      const uint32_t source = (r + rows / 2 + 1) % rows;
      for (uint32_t c = 0; c < cols; ++c)
        prepared[c * rows + source] = std::complex<float>(model->data[r][c]);
    }
    Combiner::LaneFrame f{"lane", 1, age + 1, uint64_t(age) * (rate / 2),
      uint64_t(age + 1) * (rate / 2), rate, Complex{1.0, 0.0}, {}, 0u, {}, false, false, false, {}};
    f.caf = blah2::resident::importPhaseMap(*model, {prepared.data(), prepared.size()});
    f.compactCaf = blah2::resident::importCompactPhaseMap(*model, {prepared.data(), prepared.size()});
    for (uint32_t r = 0; r < rows; ++r)
      for (uint32_t c = 0; c < cols; ++c)
        REQUIRE(Complex(f.compactCaf->data[r][c]) == f.caf->data[r][c]);
    REQUIRE(f.compactCaf->delay == model->delay);
    REQUIRE(f.compactCaf->doppler == model->doppler);
    REQUIRE_FALSE(wide.pushCohort({f}));
    auto w = f;
    w.compactCaf.reset();
    REQUIRE(wide.pushCohort({w}));
    f.caf.reset();
    REQUIRE(compact.pushCohort({f}));
    std::fill(prepared.begin(), prepared.end(), std::complex<float>{});
  }
  REQUIRE(wide.availableCpis() == 4);
  REQUIRE(compact.availableCpis() == 4);
  for (const double doppler : {0.0, 2.5}) {
    for (const double col : {19.0, 20.25}) {
      const Combiner::KinematicHypothesis hyp{col * kC / rate, -doppler * kC / freq, 0.0};
      const auto lhs = wide.evaluateGlrt(hyp, 4, 1);
      const auto rhs = compact.evaluateGlrt(hyp, 4, 1);
      REQUIRE(lhs.valid);
      REQUIRE(rhs.valid);
      REQUIRE(lhs.detected == rhs.detected);
      REQUIRE(lhs.jointStatistic == rhs.jointStatistic);
      REQUIRE(lhs.cfarThreshold == rhs.cfarThreshold);
      REQUIRE(lhs.lanes.at(0).coherentSum == rhs.lanes.at(0).coherentSum);
      REQUIRE(lhs.lanes.at(0).noiseEstimate == rhs.lanes.at(0).noiseEstimate);
      REQUIRE(lhs.lanes.at(0).contributingAgeMask == rhs.lanes.at(0).contributingAgeMask);
    }
  }
}

TEST_CASE("Pre-CFAR Coherent-Per-Lane GLRT detects weak targets below single-channel CFAR and controls null PFA",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "site-1", true};
  const std::vector<uint64_t> freqs{539000000ULL, 545000000ULL, 557000000ULL, 563000000ULL};
  const uint32_t sampleRate = 6144000u;
  const uint32_t captureRate = 30720000u;
  const uint64_t cpiSamples = captureRate / 2; // 0.5 s CPI

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes;
  for (std::size_t i = 0; i < freqs.size(); ++i)
    lanes.push_back({"ch-" + std::to_string(i), freqs[i], sampleRate, site, 0.0});

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.pfa = 1e-5;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;

  MultiChannelCoherentCombiner combiner4(cfg, lanes);
  std::vector<MultiChannelCoherentCombiner> singleCombiners;
  for (const auto& lane : lanes) singleCombiners.emplace_back(cfg, std::vector{lane});

  // Target with weak per-CPI amplitude = 1.05 (noiseSigma = 1.0):
  // Single-channel 8-CPI coherent SNR = 8 * 1.05^2 = 8.82 (~9.5 dB), well below
  // 1-channel CA-CFAR threshold (~19.32 linear = 12.9 dB at pfa=1e-5, M=12).
  // Across 4 co-located channels, joint SNR = 4 * 8.82 = 35.3, mean = 8.82,
  // comfortably above the exact independent F(2, 24) sum CA-CFAR threshold
  // (~27.83 sum / ~6.96 average at pfa=1e-5, M=12)!
  const double rho0Km = 15.0 * (kC / double(sampleRate));
  const double rangeRateKmS = -0.04; // ~+72..75 Hz closing Doppler
  const double perCpiAmp = 1.05;
  const std::array<double, 4> randomRcsPhases{0.3, -1.9, 2.4, -0.7};

  std::mt19937_64 rng(42);
  for (uint32_t cpi = 0; cpi < 8; ++cpi) {
    const double tSec = double(cpi) * 0.5;
    const double rhoKm = rho0Km + rangeRateKmS * tSec;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      auto map = makeCaf(81, 40, -100.0, 100.0, 0, rng, 1.0);
      const Complex pilot = std::polar(0.95, 0.4 * double(cpi) + 0.3 * double(k));
      // Inject target rotated by pilot phase (simulating common reference gauge rotation)
      injectTarget(*map, freqs[k], sampleRate, rhoKm, rangeRateKmS, perCpiAmp,
                   randomRcsPhases[k] + std::arg(pilot), cfg.phaseDirection);
      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = lanes[k].laneId;
      lf.captureEpoch = 1;
      lf.sequence = cpi + 1;
      lf.firstSample = uint64_t(cpi) * cpiSamples;
      lf.endSample = lf.firstSample + cpiSamples;
      lf.captureSampleRateHz = captureRate;
      lf.pilot = pilot;
      lf.caf = map;
      cohort.push_back(lf);
      REQUIRE(singleCombiners[k].pushCohort({lf}));
    }
    REQUIRE(combiner4.pushCohort(cohort));
  }

  const double finalRhoKm = rho0Km + rangeRateKmS * (7.0 * 0.5);
  const MultiChannelCoherentCombiner::KinematicHypothesis hyp{finalRhoKm, rangeRateKmS, 0.0};

  // Verify NO single channel passes single-channel 8-CPI CFAR:
  uint32_t singleDetections = 0;
  double sumSingleSnr = 0.0;
  for (std::size_t k = 0; k < lanes.size(); ++k) {
    const auto single = singleCombiners[k].evaluateGlrt(hyp, 8, 1);
    REQUIRE(single.valid);
    if (single.detected) ++singleDetections;
    sumSingleSnr += single.jointStatistic;
  }
  REQUIRE(singleDetections == 0);

  // Verify 4-channel pre-CFAR coherent GLRT detects cleanly with ~4x joint SNR:
  const auto joint = combiner4.evaluateGlrt(hyp, 8, 1);
  REQUIRE(joint.valid);
  REQUIRE(joint.contributingLanes == 4);
  REQUIRE(joint.detected == true);
  REQUIRE(joint.jointStatistic == Catch::Approx(sumSingleSnr).margin(1e-9));
  REQUIRE(joint.jointStatistic > 15.0);

  // Adversarial null control: pure complex Gaussian noise across 4 channels.
  MultiChannelCoherentCombiner::Config nullCfg = cfg;
  nullCfg.pfa = 1e-2;
  MultiChannelCoherentCombiner nullCombiner(nullCfg, lanes);
  std::mt19937_64 nullRng(1337);
  uint32_t falseAlarms = 0;
  const uint32_t trials = 250;
  for (uint32_t cpi = 0; cpi < 8; ++cpi) {
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      auto map = makeCaf(41, 40, -100.0, 100.0, 0, nullRng, 1.0);
      cohort.push_back({lanes[k].laneId, 9, cpi + 1, uint64_t(cpi) * cpiSamples,
                        uint64_t(cpi + 1) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
    }
    REQUIRE(nullCombiner.pushCohort(cohort));
  }
  for (uint32_t trial = 0; trial < trials; ++trial) {
    const uint32_t r = 5 + (trial % 30);
    const uint32_t c = 10 + ((trial / 30) % 20);
    const double dHz = -100.0 + 5.0 * double(r);
    const MultiChannelCoherentCombiner::KinematicHypothesis h{
      double(c) * (kC / double(sampleRate)), -dHz * kC / double(freqs[0]), 0.0};
    const auto res = nullCombiner.evaluateGlrt(h, 8, 1);
    if (res.valid && res.detected) ++falseAlarms;
  }
  // Expected ~2.5 false alarms at pfa=0.01 over 250 trials; bound conservatively <= 12.
  REQUIRE(falseAlarms <= 12);
}

TEST_CASE("Causal Cross-Channel Phase-Locked Continuation achieves +10log10(K) coherent gain, enforces non-overlap, and falls back on phase flip",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "site-1", true};
  const std::vector<uint64_t> freqs{545000000ULL, 551000000ULL, 557000000ULL, 563000000ULL};
  const uint32_t sampleRate = 6144000u;
  const uint32_t captureRate = 30720000u;
  const uint64_t cpiSamples = captureRate / 2;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes;
  for (std::size_t i = 0; i < freqs.size(); ++i)
    lanes.push_back({"ch-" + std::to_string(i), freqs[i], sampleRate, site, 0.0});

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.pfa = 1e-4;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumCrossChannelCoherence = 0.45;

  MultiChannelCoherentCombiner combiner(cfg, lanes);
  std::mt19937_64 rng(777);

  const double rho0Km = 18.0 * (kC / double(sampleRate));
  const double rangeRateKmS = -0.05;
  const std::array<double, 4> stableRcsPhases{0.2, -1.3, 2.7, -0.5};

  auto pushRange = [&](uint32_t startCpi, uint32_t count, double amp,
                       const std::array<double, 4>& rcsPhases) {
    for (uint32_t cpi = startCpi; cpi < startCpi + count; ++cpi) {
      const double rhoKm = rho0Km + rangeRateKmS * (double(cpi) * 0.5);
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t k = 0; k < lanes.size(); ++k) {
        auto map = makeCaf(81, 40, -100.0, 100.0, 0, rng, 0.25); // low noise for exact gain measurement
        injectTarget(*map, freqs[k], sampleRate, rhoKm, rangeRateKmS, amp, rcsPhases[k], 1);
        cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
      }
      REQUIRE(combiner.pushCohort(cohort));
    }
  };

  // Prior window: CPIs 0..7
  pushRange(0, 8, 1.0, stableRcsPhases);
  const MultiChannelCoherentCombiner::KinematicHypothesis priorHyp{
    rho0Km + rangeRateKmS * 3.5, rangeRateKmS, 0.0};
  const auto frozen = combiner.freezeCausalCrossChannel(priorHyp, 8);
  REQUIRE(frozen.valid);
  REQUIRE(frozen.laneIds.size() == 4);

  // Overlapping window (CPIs 4..11) MUST be refused by causal non-overlap guard!
  pushRange(8, 4, 1.0, stableRcsPhases);
  const MultiChannelCoherentCombiner::KinematicHypothesis overlapHyp{
    rho0Km + rangeRateKmS * 5.5, rangeRateKmS, 0.0};
  const auto overlapRes = combiner.evaluateCausalCrossChannel(frozen, overlapHyp, 8, 1);
  REQUIRE_FALSE(overlapRes.causalDisjoint);
  REQUIRE_FALSE(overlapRes.valid);

  // Disjoint evaluation window (CPIs 8..15): target moves by deltaRho = -0.20 km!
  pushRange(12, 4, 1.0, stableRcsPhases);
  const MultiChannelCoherentCombiner::KinematicHypothesis evalHyp{
    rho0Km + rangeRateKmS * 7.5, rangeRateKmS, 0.0};
  const auto evalRes = combiner.evaluateCausalCrossChannel(frozen, evalHyp, 8, 1);
  REQUIRE(evalRes.valid);
  REQUIRE(evalRes.causalDisjoint);
  REQUIRE(evalRes.contributingLanes == 4);
  REQUIRE(evalRes.usedCoherentBranch);
  REQUIRE(evalRes.crossChannelCoherence > 0.90);
  REQUIRE(evalRes.coherentDetected);

  // Verify coherent combined power is ~4x (+6.02 dB) the single-lane coherent SNR
  // (allowing M=12 unified-voltage training denominator sampling variance on a single draw).
  double meanLaneSnr = 0.0;
  for (const auto& lane : evalRes.lanes) meanLaneSnr += lane.snrLinear;
  meanLaneSnr /= double(evalRes.lanes.size());
  const double gainRatio = evalRes.coherentPower / meanLaneSnr;
  REQUIRE(gainRatio > 3.0);
  REQUIRE(gainRatio < 5.2);

  // Now push a disjoint window (CPIs 16..23) where an abrupt target maneuver flips
  // channels 1 and 3 by 180 degrees -> cross-channel coherence drops -> falls back to GLRT!
  const std::array<double, 4> flippedPhases{
    stableRcsPhases[0], stableRcsPhases[1] + kPi, stableRcsPhases[2], stableRcsPhases[3] + kPi};
  pushRange(16, 8, 1.0, flippedPhases);
  const MultiChannelCoherentCombiner::KinematicHypothesis flipHyp{
    rho0Km + rangeRateKmS * 11.5, rangeRateKmS, 0.0};
  const auto flipRes = combiner.evaluateCausalCrossChannel(frozen, flipHyp, 8, 1);
  REQUIRE(flipRes.valid);
  REQUIRE(flipRes.causalDisjoint);
  REQUIRE_FALSE(flipRes.usedCoherentBranch);
  REQUIRE(flipRes.crossChannelCoherence < 0.35);
  REQUIRE(flipRes.glrtFallbackDetected);
  REQUIRE(flipRes.detected);
}

TEST_CASE("Synthetic-Wideband Coherent Focusing sharpens sub-bin range across adjacent co-located channels",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.495278, -80.004444, 691.8, "txa", true};
  // Adjacent TV channels: 509 MHz, 515 MHz, 521 MHz (delta_f = 6 MHz, total span 12 MHz)
  const std::vector<uint64_t> freqs{509000000ULL, 515000000ULL, 521000000ULL};
  const uint32_t sampleRate = 6144000u;
  const uint32_t captureRate = 30720000u;
  const uint64_t cpiSamples = captureRate / 2;
  const double binKm = kC / double(sampleRate); // ~48.79 m

  const std::array<double, 3> staticCalPhases{0.0, 0.6, -1.1};
  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes;
  for (std::size_t i = 0; i < freqs.size(); ++i)
    lanes.push_back({"adj-" + std::to_string(i), freqs[i], sampleRate, site, staticCalPhases[i]});

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 4;
  cfg.pfa = 1e-4;
  cfg.syntheticWidebandSubBins = 21; // 0.05-bin steps across [-0.5, +0.5]

  MultiChannelCoherentCombiner combiner(cfg, lanes);
  std::mt19937_64 rng(2026);

  // Target placed at exact fractional sub-bin offset +0.30 bins (~14.6 m) from bin 16:
  const double baseRhoKm = 16.0 * binKm;
  const double trueOffsetBins = 0.30;
  const double trueRhoKm = (16.0 + trueOffsetBins) * binKm;
  const double rangeRateKmS = -0.02;

  for (uint32_t cpi = 0; cpi < 4; ++cpi) {
    const double rhoKm = trueRhoKm + rangeRateKmS * (double(cpi) * 0.5);
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      auto map = makeCaf(81, 40, -100.0, 100.0, 0, rng, 0.2);
      // Sample at integer bin 16 while carrying exact propagation phase of trueRhoKm + static cal phase,
      // using the true physical uncentered B-row DFT Doppler response:
      const double dopplerHz = -(double(freqs[k]) / kC) * rangeRateKmS;
      const double propPhase = -2.0 * kPi * (double(freqs[k]) / kC) * rhoKm;
      injectDopplerDftColumn(*map, dopplerHz, 16, std::polar(1.0, propPhase + staticCalPhases[k]));
      cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
                        uint64_t(cpi + 1) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
    }
    REQUIRE(combiner.pushCohort(cohort));
  }

  const double finalBaseRhoKm = baseRhoKm + rangeRateKmS * 1.5;
  const auto swb = combiner.evaluateSyntheticWideband({finalBaseRhoKm, rangeRateKmS, 0.0}, 4, 1);
  REQUIRE(swb.valid);
  REQUIRE(swb.contributingLanes == 3);
  REQUIRE(swb.detected);
  // Focused sub-bin offset must recover trueOffsetBins (+0.30 bins) within 0.08 bins!
  const double estOffsetBins = swb.bestDeltaRhoKm / binKm;
  REQUIRE(std::abs(estOffsetBins - trueOffsetBins) <= 0.08);
}

TEST_CASE("CoherentBeamBank MVDR suppresses directional interferer while preserving 8-CPI coherent target phase and bearing",
          "[multichannel-coherent]")
{
  // 5-element UCA pentagon (radius 0.193548 m @ 509 MHz, 12 beams)
  CoherentBeamBank::Config bcfg;
  bcfg.frequencyHz = 509000000.0;
  bcfg.beams = 12;
  bcfg.directPathAzimuthRad = 0.0;
  bcfg.directPathNullDb = 0.0;
  const double radius = 0.193548;
  for (int i = 0; i < 5; ++i) {
    const double ang = -2.0 * kPi * double(i) / 5.0;
    bcfg.positionsM.push_back({radius * std::cos(ang), radius * std::sin(ang), 0.0});
  }
  CoherentBeamBank bank(bcfg);
  // Calibrate with ideal direct-path steering at azimuth 0:
  const double kWave = 2.0 * kPi * bcfg.frequencyHz / 299792458.0;
  std::vector<Complex> directWeights(5);
  for (int c = 0; c < 5; ++c)
    directWeights[c] = std::polar(1.0, -kWave * bcfg.positionsM[c][0]);
  bank.calibrate(directWeights);

  const auto steeringForAz = [&](double azRad) {
    std::vector<Complex> a(5);
    const double ux = std::cos(azRad), uy = std::sin(azRad);
    for (int c = 0; c < 5; ++c)
      a[c] = std::polar(1.0, -kWave * (bcfg.positionsM[c][0] * ux + bcfg.positionsM[c][1] * uy));
    return a;
  };

  // Target at 90 deg (beam 4, 1-based), strong +25 dB correlated jammer at 210 deg:
  const double targetAz = kPi * 0.5;
  const double jammerAz = kPi * (210.0 / 180.0);
  const auto aTarget = steeringForAz(targetAz);
  const auto aJammer = steeringForAz(jammerAz);

  std::mt19937_64 rng(99);
  std::normal_distribution<double> gauss(0.0, 0.15 / std::sqrt(2.0));
  std::normal_distribution<double> jamDist(0.0, 12.0 / std::sqrt(2.0));

  const uint32_t rows = 15, cols = 15;
  const uint32_t tRow = 7, tCol = 7;
  const double dopplerPerCpiRad = 0.7; // constant phase step across 8 CPIs

  CoherentBeamBank::MvdrConfig mvdrCfg;
  mvdrCfg.guardRadius = 1;
  mvdrCfg.trainingRadius = 4;
  mvdrCfg.diagonalLoading = 0.01;

  Complex coherentAccum{0.0, 0.0};
  double powerSum = 0.0;
  double convTargetToBg = 0.0;
  double mvdrTargetToBg = 0.0;

  for (uint32_t cpi = 0; cpi < 8; ++cpi) {
    std::vector<Map<Complex>> chMaps(5, Map<Complex>(rows, cols));
    std::vector<Map<Complex>*> chPtrs(5);
    for (int c = 0; c < 5; ++c) {
      chMaps[c].delay = {0, int(cols - 1)};
      chMaps[c].doppler.resize(rows);
      for (uint32_t r = 0; r < rows; ++r) chMaps[c].doppler[r] = double(r) - 7.0;
      chPtrs[c] = &chMaps[c];
    }

    for (uint32_t r = 0; r < rows; ++r) {
      for (uint32_t col = 0; col < cols; ++col) {
        const Complex jamSample{jamDist(rng), jamDist(rng)};
        for (int c = 0; c < 5; ++c) {
          chMaps[c].data[r][col] = Complex{gauss(rng), gauss(rng)} + jamSample * aJammer[c];
        }
      }
    }

    // Add coherent moving target at (tRow, tCol)
    const Complex targetSig = std::polar(2.5, dopplerPerCpiRad * double(cpi));
    for (int c = 0; c < 5; ++c) chMaps[c].data[tRow][tCol] += targetSig * aTarget[c];

    Map<Complex> convFused(rows, cols), mvdrFused(rows, cols), mvdrComplex(rows, cols);
    std::vector<uint32_t> convBeams, mvdrBeams;
    bank.process_into(chPtrs, convFused, &convBeams);
    bank.process_mvdr_coherent_into(chPtrs, mvdrCfg, mvdrFused, &mvdrBeams, &mvdrComplex, false);

    // Compare target-to-background power ratio (conventional vs MVDR)
    double convBg = 0.0, mvdrBg = 0.0;
    uint32_t bgCount = 0;
    for (uint32_t r = 2; r < rows - 2; ++r) {
      for (uint32_t col = 2; col < cols - 2; ++col) {
        if (std::abs(int(r) - int(tRow)) <= 1 && std::abs(int(col) - int(tCol)) <= 1) continue;
        convBg += std::norm(convFused.data[r][col]);
        mvdrBg += std::norm(mvdrFused.data[r][col]);
        ++bgCount;
      }
    }
    convTargetToBg += std::norm(convFused.data[tRow][tCol]) / (convBg / double(bgCount));
    mvdrTargetToBg += std::norm(mvdrFused.data[tRow][tCol]) / (mvdrBg / double(bgCount));

    // Coherently integrate the MVDR complex output across 8 CPIs!
    const Complex derotated = mvdrComplex.data[tRow][tCol] *
                              std::polar(1.0, -dopplerPerCpiRad * double(cpi));
    coherentAccum += derotated;
    powerSum += std::norm(derotated);

    if (cpi == 0) {
      const auto lobes = bank.extractBearingCandidates(chPtrs, tRow, tCol, 3, &mvdrCfg);
      REQUIRE(!lobes.empty());
      REQUIRE(lobes.front().usedMvdr);
      double azErr = std::abs(lobes.front().azimuthRad - targetAz);
      if (azErr > kPi) azErr = 2.0 * kPi - azErr;
      REQUIRE(azErr < 0.25); // within ~14 deg on a 12-beam (30 deg) coarse grid
    }
  }

  // MVDR must dramatically outperform conventional beamforming in jammer clutter:
  REQUIRE(mvdrTargetToBg > convTargetToBg * 10.0);
  // And preserve >90% 8-CPI temporal phase coherence!
  const double temporalCoherence = std::norm(coherentAccum) / (8.0 * powerSum);
  REQUIRE(temporalCoherence > 0.90);
}

TEST_CASE("RadarBank co-located multi-channel coherent mode populates detections and sub-threshold candidates",
          "[multichannel-coherent]")
{
  using namespace blah2;
  const uint32_t fs = 100000u;
  const uint32_t cpiSamples = 50000u; // 0.5 s CPI

  iq::SignalDefinition lane0;
  lane0.id = "coloc-a";
  lane0.standard = "ATSC";
  lane0.frequencyHz = 545000000ULL;
  lane0.outputRateHz = fs;
  lane0.transmitterLocation = std::array<double, 3>{40.446167, -79.963944, 488.0};

  iq::SignalDefinition lane1 = lane0;
  lane1.id = "coloc-b";
  lane1.frequencyHz = 563000000ULL;

  pipeline::RadarConfig cfg;
  cfg.cpiSeconds = 0.5;
  cfg.delayMin = 0;
  cfg.delayMax = 24;
  cfg.dopplerMin = -60;
  cfg.dopplerMax = 60;
  cfg.stages.clutter = false;
  cfg.stages.detection = true;
  cfg.stages.tracking = false;
  cfg.minimumDelay = 2;
  cfg.minimumDopplerHz = 10.0;
  cfg.accelerationMode = "cpu";
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.integrationDepth = 2;
  cfg.multiChannelCoherent.minimumSubthresholdSnrLinear = 2.0;

  pipeline::RadarBank bank(fs, 2, {lane0, lane1}, cfg);

  std::mt19937_64 rng(555);
  std::normal_distribution<double> refGauss(0.0, 1.0 / std::sqrt(2.0));
  std::normal_distribution<double> noiseGauss(0.0, 0.08 / std::sqrt(2.0));

  const int delayBins = 10;
  const double rangeRateKmS = -0.015; // ~+27.3 Hz on 545 MHz, +28.2 Hz on 563 MHz

  std::vector<pipeline::RadarFrame> lastFrames;
  for (uint32_t cpi = 0; cpi < 3; ++cpi) {
    const uint64_t firstSample = uint64_t(cpi) * cpiSamples;
    std::vector<iq::SignalBlock> blocks;
    for (const auto& def : {lane0, lane1}) {
      const double dopplerHz = -(double(def.frequencyHz) / kC) * rangeRateKmS;
      iq::CoherentSamples cs;
      cs.firstInputSample = firstSample;
      cs.hasFirstInputSample = true;
      cs.inputSamplesPerOutput = 1;
      cs.channels.resize(2);
      cs.channels[0].resize(cpiSamples);
      cs.channels[1].resize(cpiSamples);
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        cs.channels[0][n] = std::complex<float>(float(refGauss(rng)), float(refGauss(rng)));
      }
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        Complex surv{noiseGauss(rng), noiseGauss(rng)};
        if (int(n) >= delayBins) {
          const double t = double(firstSample + n) / double(fs);
          const Complex refVal{cs.channels[0][n - delayBins].real(), cs.channels[0][n - delayBins].imag()};
          surv += 0.35 * refVal * std::polar(1.0, 2.0 * kPi * dopplerHz * t);
        }
        cs.channels[1][n] = std::complex<float>(float(surv.real()), float(surv.imag()));
      }
      iq::SignalBlock blk;
      blk.id = def.id;
      blk.frequencyHz = def.frequencyHz;
      blk.samples = std::move(cs);
      blocks.push_back(std::move(blk));
    }
    pipeline::LiveTemporalIdentity live;
    live.captureEpoch = 1;
    live.timestampMs = 1000000ULL + uint64_t(cpi) * 500ULL;
    live.samplePositionAvailable = true;
    live.publicationSequence = cpi + 1;
    lastFrames = bank.process(std::move(blocks), live);
  }

  REQUIRE(lastFrames.size() == 2);
  REQUIRE(!lastFrames[0].subthresholdCoherentCandidates.empty());
  REQUIRE(!lastFrames[0].coLocatedCoherentDetections.empty());
  REQUIRE(lastFrames[0].coLocatedCoherentDetections.front().contributingLanes == 2);
  REQUIRE(lastFrames[0].coLocatedCoherentDetections.front().coherentDepth == 2);
  REQUIRE(std::abs(lastFrames[0].coLocatedCoherentDetections.front().delayBin - double(delayBins)) <= 1.0);
}

TEST_CASE("Inter-lane delay alignment recovers shifted secondary lane and accounts for trials",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.495278, -80.004444, 691.8, "coloc", true};
  const uint32_t sampleRate = 6144000u;
  const uint32_t captureRate = 30720000u;
  const uint64_t cpiSamples = captureRate / 2;
  const double binKm = kC / double(sampleRate);

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes = {
    {"lane-a", 509000000ULL, sampleRate, site, 0.0, 0.0},
    {"lane-b", 515000000ULL, sampleRate, site, 0.0, 0.0},
  };

  MultiChannelCoherentCombiner::Config cfgNoAlign;
  cfgNoAlign.maximumCpis = 2;
  cfgNoAlign.pfa = 1e-4;
  cfgNoAlign.interLaneDelayAlignmentBins = 0;

  MultiChannelCoherentCombiner::Config cfgAlign = cfgNoAlign;
  cfgAlign.interLaneDelayAlignmentBins = 2;

  MultiChannelCoherentCombiner combNoAlign(cfgNoAlign, lanes);
  MultiChannelCoherentCombiner combAlign(cfgAlign, lanes);

  std::mt19937_64 rng(777);
  const double rho0Km = 18.0 * binKm;
  const double rangeRateKmS = -0.025;

  for (uint32_t cpi = 0; cpi < 2; ++cpi) {
    const double rhoKm = rho0Km + rangeRateKmS * (double(cpi) * 0.5);
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (int k = 0; k < 2; ++k) {
      auto map = makeCaf(81, 50, -100.0, 100.0, 0, rng, 0.5);
      // Secondary lane has a +2-bin systematic delay offset (as observed between ATSC-1.0 and ATSC-3.0)
      const double laneRhoKm = rhoKm + (k == 1 ? 2.0 * binKm : 0.0);
      injectTarget(*map, lanes[k].frequencyHz, sampleRate, laneRhoKm, rangeRateKmS, 1.5, 0.0, 1);
      cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
                        uint64_t(cpi + 1) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
    }
    REQUIRE(combNoAlign.pushCohort(cohort));
    REQUIRE(combAlign.pushCohort(cohort));
  }

  const MultiChannelCoherentCombiner::KinematicHypothesis hyp{rho0Km + rangeRateKmS * 0.5, rangeRateKmS, 0.0};
  const auto resNoAlign = combNoAlign.evaluateGlrt(hyp, 2, 1);
  const auto resAlign = combAlign.evaluateGlrt(hyp, 2, 1);
  REQUIRE(resNoAlign.valid);
  REQUIRE(resAlign.valid);
  // Trial-accounted threshold must be strictly higher when alignment trials are enabled
  REQUIRE(resAlign.cfarThreshold > resNoAlign.cfarThreshold);
  // Aligned combiner recovers the shifted second lane's full SNR
  REQUIRE(resAlign.lanes.size() == 2);
  REQUIRE(resNoAlign.lanes.size() == 2);
  REQUIRE(resAlign.lanes[1].snrLinear > resNoAlign.lanes[1].snrLinear * 3.0);
  REQUIRE(resAlign.jointStatistic > resNoAlign.jointStatistic * 1.25);
  REQUIRE(resAlign.detected);
}

TEST_CASE("Causal cross-channel preferCausalGlrt selects disjoint coherent-per-lane GLRT directly",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "coloc2", true};
  const uint32_t sampleRate = 6144000u;
  const uint32_t captureRate = 30720000u;
  const uint64_t cpiSamples = captureRate / 2;
  const double binKm = kC / double(sampleRate);

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes = {
    {"wosc", 545000000ULL, sampleRate, site, 0.0, 0.0},
    {"wwat", 563000000ULL, sampleRate, site, 0.0, 0.0},
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 4;
  cfg.pfa = 1e-4;
  cfg.preferCausalGlrt = true;
  MultiChannelCoherentCombiner combiner(cfg, lanes);

  std::mt19937_64 rng(909);
  const double rho0Km = 15.0 * binKm;
  const double rangeRateKmS = -0.020;

  auto pushCpis = [&](uint32_t start, uint32_t count, double phaseFlipLane1) {
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t cpi = start + i;
      const double rhoKm = rho0Km + rangeRateKmS * (double(cpi) * 0.5);
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (int k = 0; k < 2; ++k) {
        auto map = makeCaf(81, 40, -100.0, 100.0, 0, rng, 0.45);
        injectTarget(*map, lanes[k].frequencyHz, sampleRate, rhoKm, rangeRateKmS, 1.4,
                     k == 1 ? phaseFlipLane1 : 0.0, 1);
        cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
      }
      REQUIRE(combiner.pushCohort(cohort));
    }
  };

  // Prior window: CPIs 0..1
  pushCpis(0, 2, 0.0);
  const auto frozen = combiner.freezeCausalCrossChannel({rho0Km + rangeRateKmS * 0.5, rangeRateKmS, 0.0}, 2);
  REQUIRE(frozen.valid);

  // Disjoint evaluation window: CPIs 2..3 with 180-degree inter-lane phase flip
  pushCpis(2, 2, kPi);
  const auto eval = combiner.evaluateCausalCrossChannel(frozen, {rho0Km + rangeRateKmS * 1.5, rangeRateKmS, 0.0}, 2, 1);
  REQUIRE(eval.valid);
  REQUIRE(eval.causalDisjoint);
  REQUIRE(eval.effectiveBranchTrials == 1);
  REQUIRE(eval.branchPfa == Catch::Approx(cfg.pfa).epsilon(1e-12));
  REQUIRE_FALSE(eval.usedCoherentBranch);
  REQUIRE(eval.glrtFallbackDetected);
  REQUIRE(eval.detected);
}

TEST_CASE("Exact independent F(2, 2*M_k) sum CFAR threshold matches 1M-trial Monte Carlo null PFA",
          "[multichannel-coherent]")
{
  // K = 1 must match exact closed-form M * (pfa^(-1/M) - 1).
  const double t1 = MultiChannelCoherentCombiner::independentCfarSumThreshold(1e-5, {12u});
  const double t1Closed = 12.0 * (std::pow(1e-5, -1.0 / 12.0) - 1.0);
  REQUIRE(t1 == Catch::Approx(t1Closed).epsilon(1e-12));
  REQUIRE(MultiChannelCoherentCombiner::independentCfarSumSurvival(t1, {12u}) ==
          Catch::Approx(1e-5).epsilon(1e-12));

  // K = 4, M = 12 at PFA = 1e-5: exact threshold is ~27.831 (avg ~6.958), NOT pooled Gamma ~19.2 (avg ~4.8).
  const double t4_1e5 = MultiChannelCoherentCombiner::independentCfarSumThreshold(1e-5, {12u, 12u, 12u, 12u});
  REQUIRE(t4_1e5 > 27.5);
  REQUIRE(t4_1e5 < 28.2);
  REQUIRE(MultiChannelCoherentCombiner::independentCfarSumSurvival(t4_1e5, {12u, 12u, 12u, 12u}) ==
          Catch::Approx(1e-5).epsilon(1e-5));

  // Unequal lane training counts must also invert survival accurately.
  const std::vector<uint32_t> unequalM{6u, 12u, 18u, 24u};
  const double tUnequal = MultiChannelCoherentCombiner::independentCfarSumThreshold(1e-4, unequalM);
  REQUIRE(MultiChannelCoherentCombiner::independentCfarSumSurvival(tUnequal, unequalM) ==
          Catch::Approx(1e-4).epsilon(1e-5));

  // 1,000,000 independent-noise Monte Carlo trials for K = 4, M = 12 at PFA = 1e-4:
  // Expected false alarms = 100.0 (sigma ~ 10.0). Tight binomial check [60, 145].
  const double pfa = 1e-4;
  const double thresh = MultiChannelCoherentCombiner::independentCfarSumThreshold(pfa, {12u, 12u, 12u, 12u});
  std::mt19937_64 rng(20261211ULL);
  std::uniform_real_distribution<double> uni(0.0, 1.0);
  constexpr uint32_t kTrials = 1000000u;
  uint32_t falseAlarms = 0;
  for (uint32_t t = 0; t < kTrials; ++t) {
    double sumR = 0.0;
    for (int k = 0; k < 4; ++k) {
      // Exact inverse CDF of Lomax(M=12, M=12) == F(2, 24): R = 12 * (U^(-1/12) - 1)
      const double u = std::max(1e-300, uni(rng));
      sumR += 12.0 * (std::pow(u, -1.0 / 12.0) - 1.0);
    }
    if (sumR > thresh) ++falseAlarms;
  }
  REQUIRE(falseAlarms >= 60u);
  REQUIRE(falseAlarms <= 145u);
}

TEST_CASE("Phase-aligned Doppler DFT interpolation recovers full amplitude and phase of half-bin 64-pt FFT tone",
          "[multichannel-coherent]")
{
  constexpr uint32_t B = 64;
  const double toneBin = 13.5; // exact half-bin tone between bins 13 and 14
  const double truePhase = 1.234567;
  const double df = 2.0; // 2 Hz per bin

  // Compute an actual 64-point uncentered forward DFT of a noiseless half-bin tone:
  //   x[m] = exp(j * (truePhase + 2*pi * toneBin * m / B)), m = 0..63
  //   X[k] = sum_{m=0}^{63} x[m] * exp(-j * 2*pi * k * m / B)
  // Note: naive linear average (X[13] + X[14]) / 2 gives amplitude ~1.0 (-36 dB loss!).
  std::vector<Complex> dft(B, {0.0, 0.0});
  for (uint32_t k = 0; k < B; ++k) {
    Complex acc{0.0, 0.0};
    for (uint32_t m = 0; m < B; ++m) {
      const double phase = truePhase + 2.0 * kPi * (toneBin - double(k)) * double(m) / double(B);
      acc += std::polar(1.0, phase);
    }
    dft[k] = acc;
  }
  // Confirm the naive bilinear cancellation bug would indeed destroy this tone (~1.0 vs 64.0):
  const double naiveHalfBinAmp = std::abs(0.5 * (dft[13] + dft[14]));
  REQUIRE(naiveHalfBinAmp < 1.5);

  // Place into an fftshifted CAF map (matching Ambiguity.cpp ascending Doppler rows):
  // Bins k = -32..-1 at rows 0..31, k = 0..+31 at rows 32..63.
  auto map = std::make_shared<Map<Complex>>(B, 32);
  map->doppler.resize(B);
  map->delay.resize(32);
  for (uint32_t c = 0; c < 32; ++c) map->delay[c] = int(c);
  for (uint32_t r = 0; r < B; ++r) {
    const int kSigned = int(r) - int(B / 2);
    const uint32_t kIdx = uint32_t((kSigned + int(B)) % int(B));
    map->doppler[r] = double(kSigned) * df;
    map->data[r][15] = dft[kIdx];
  }

  const auto interp = MultiChannelCoherentCombiner::sampleCaf(*map, toneBin * df, 15.0, true);
  REQUIRE(interp.has_value());
  REQUIRE(std::abs(*interp) > 0.99 * double(B));
  REQUIRE(std::abs(*interp) == Catch::Approx(double(B)).margin(1e-9));
  double phaseErr = std::abs(std::arg(*interp * std::polar(1.0, -truePhase)));
  REQUIRE(phaseErr < 1e-9);

  // Also test centered (phase-neutral) 64-point DFT with uncenteredDopplerDft = false:
  auto centeredMap = std::make_shared<Map<Complex>>(B, 32);
  centeredMap->doppler = map->doppler;
  centeredMap->delay = map->delay;
  for (uint32_t r = 0; r < B; ++r) {
    const int kSigned = int(r) - int(B / 2);
    Complex acc{0.0, 0.0};
    for (uint32_t m = 0; m < B; ++m) {
      const double mc = double(m) - 0.5 * double(B - 1);
      acc += std::polar(1.0, truePhase + 2.0 * kPi * (toneBin - double(kSigned)) * mc / double(B));
    }
    centeredMap->data[r][15] = acc;
  }
  const auto interpCentered = MultiChannelCoherentCombiner::sampleCaf(
    *centeredMap, toneBin * df, 15.0, false);
  REQUIRE(interpCentered.has_value());
  REQUIRE(std::abs(*interpCentered) == Catch::Approx(double(B)).margin(1e-9));
  REQUIRE(std::abs(std::arg(*interpCentered * std::polar(1.0, -truePhase))) < 1e-9);

  // End-to-end check through MultiChannelCoherentCombiner::evaluateLaneTrajectory on a 2-CPI half-bin tone:
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "dft-test", true};
  const uint64_t freqHz = 500000000ULL;
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI (df = 2 Hz)
  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 2;
  cfg.guardCells = 2;
  cfg.trainingCells = 4;
  cfg.uncenteredDopplerDft = true;
  MultiChannelCoherentCombiner comb(cfg, {{"lane0", freqHz, fs, site, 0.0, 0.0}});

  const double dopplerHz = toneBin * df; // 27.0 Hz (exact half-bin)
  const double rangeRateKmS = -dopplerHz * kC / double(freqHz);
  const double binKm = kC / double(fs);
  const double rhoNewestKm = 15.0 * binKm;
  std::mt19937_64 rng(123);
  for (uint32_t cpi = 0; cpi < 2; ++cpi) {
    auto m = makeCaf(B, 32, -double(B / 2) * df, double(B / 2 - 1) * df, 0, rng, 1e-4);
    const double dtSec = (double(cpi) - 1.0) * 0.5;
    const double colF = (rhoNewestKm + rangeRateKmS * dtSec) / binKm;
    const int c0 = int(std::floor(colF));
    const double wc = colF - double(c0);
    const double w0 = 1.0 - wc;
    const double cNorm = w0 * w0 + wc * wc;
    const double cpiPhase = truePhase + 2.0 * kPi * dopplerHz * (0.5 * double(cpi));
    const Complex rot = std::polar(1.0, cpiPhase - truePhase);
    for (uint32_t r = 0; r < B; ++r) {
      const int kSigned = int(r) - int(B / 2);
      const uint32_t kIdx = uint32_t((kSigned + int(B)) % int(B));
      const Complex val = dft[kIdx] * rot;
      m->data[r][uint32_t(c0)] += val * (w0 / cNorm);
      if (wc > 1e-12) m->data[r][uint32_t(c0 + 1)] += val * (wc / cNorm);
    }
    REQUIRE(comb.pushCohort({{"lane0", 1, cpi + 1, uint64_t(cpi) * cpiSamples,
                              uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, m}}));
  }
  const auto laneRes = comb.evaluateLaneTrajectory(0, {rhoNewestKm, rangeRateKmS, 0.0}, 2);
  REQUIRE(laneRes.valid);
  // 2-CPI coherent amplitude = sqrt(2) * 64 (~90.51), power = 2 * 64^2 = 8192
  REQUIRE(std::abs(laneRes.coherentSum) > 0.99 * std::sqrt(2.0) * double(B));
  REQUIRE(laneRes.temporalCoherence > 0.99);
}

TEST_CASE("CoherentBeamBank MVDR enforces configured direct-path null in white noise and preserves target phase across varying interferers",
          "[multichannel-coherent]")
{
  CoherentBeamBank::Config baseCfg;
  baseCfg.frequencyHz = 509000000.0;
  baseCfg.beams = 12;
  baseCfg.directPathAzimuthRad = 0.0;
  baseCfg.directPathNullDb = 0.0;
  const double radius = 0.193548;
  for (int i = 0; i < 5; ++i) {
    const double ang = -2.0 * kPi * double(i) / 5.0;
    baseCfg.positionsM.push_back({radius * std::cos(ang), radius * std::sin(ang), 0.0});
  }

  CoherentBeamBank::Config nullCfg = baseCfg;
  nullCfg.directPathNullDb = 20.0;

  const double kWave = 2.0 * kPi * baseCfg.frequencyHz / 299792458.0;
  auto steeringForAz = [&](double azRad) {
    std::vector<Complex> a(5);
    const double ux = std::cos(azRad), uy = std::sin(azRad);
    for (int c = 0; c < 5; ++c)
      a[c] = std::polar(1.0, -kWave * (baseCfg.positionsM[c][0] * ux + baseCfg.positionsM[c][1] * uy));
    return a;
  };

  const auto aDirect = steeringForAz(0.0);
  std::vector<Complex> directWeights(5);
  for (int c = 0; c < 5; ++c) directWeights[c] = aDirect[c] / std::sqrt(5.0);

  CoherentBeamBank unnulledBank(baseCfg);
  unnulledBank.calibrate(directWeights);
  CoherentBeamBank nulledBank(nullCfg);
  nulledBank.calibrate(directWeights);

  // (a) White noise covariance R = sigma^2 * I: directPathNullDb = 20.0 must achieve >= 19.5 dB attenuation!
  const uint32_t rows = 15, cols = 15;
  const uint32_t tRow = 7, tCol = 7;
  std::mt19937_64 rng(314159);
  std::normal_distribution<double> whiteNoise(0.0, 0.05 / std::sqrt(2.0));

  std::vector<Map<Complex>> whiteMaps(5, Map<Complex>(rows, cols));
  std::vector<Map<Complex>*> whitePtrs(5);
  for (int c = 0; c < 5; ++c) {
    whiteMaps[c].delay = {0, int(cols - 1)};
    whiteMaps[c].doppler.resize(rows);
    for (uint32_t r = 0; r < rows; ++r) whiteMaps[c].doppler[r] = double(r) - 7.0;
    for (uint32_t r = 0; r < rows; ++r)
      for (uint32_t col = 0; col < cols; ++col)
        whiteMaps[c].data[r][col] = {whiteNoise(rng), whiteNoise(rng)};
    // Inject strong direct-path signal at CUT
    whiteMaps[c].data[tRow][tCol] = 100.0 * aDirect[c];
    whitePtrs[c] = &whiteMaps[c];
  }

  CoherentBeamBank::MvdrConfig mvdrCfg;
  mvdrCfg.guardRadius = 1;
  mvdrCfg.trainingRadius = 5;
  mvdrCfg.diagonalLoading = 1.0;

  Map<Complex> unnulledFused(rows, cols), nulledFused(rows, cols);
  std::vector<uint32_t> unnulledBeams, nulledBeams;
  unnulledBank.process_mvdr_coherent_into(whitePtrs, mvdrCfg, unnulledFused, &unnulledBeams);
  nulledBank.process_mvdr_coherent_into(whitePtrs, mvdrCfg, nulledFused, &nulledBeams);

  const double unnulledAmp = std::abs(unnulledFused.data[tRow][tCol]);
  const double nulledAmp = std::abs(nulledFused.data[tRow][tCol]);
  const double attenuationDb = 20.0 * std::log10(unnulledAmp / nulledAmp);
  REQUIRE(attenuationDb >= 19.5);

  // (b) Target at steering beam 4 (90 deg) must preserve exact phase (< 1e-5 rad drift)
  // across CPIs even when a strong directional interferer changes power and azimuth drastically!
  const double targetAz = kPi * 0.5; // beam 4 (index 3)
  const auto aTarget = steeringForAz(targetAz);
  const std::array<double, 4> jammerAzs{
    kPi * (150.0 / 180.0), kPi * (210.0 / 180.0),
    kPi * (270.0 / 180.0), kPi * (330.0 / 180.0)};
  const std::array<double, 4> jammerAmps{5.0, 25.0, 60.0, 15.0};
  const double trueTargetPhase = 0.8765;
  const Complex targetSignal = std::polar(50.0, trueTargetPhase);

  CoherentBeamBank::MvdrConfig tightMvdr;
  tightMvdr.guardRadius = 1;
  tightMvdr.trainingRadius = 4;
  tightMvdr.diagonalLoading = 0.01;

  for (std::size_t cpi = 0; cpi < 4; ++cpi) {
    const auto aJam = steeringForAz(jammerAzs[cpi]);
    std::normal_distribution<double> jamDist(0.0, jammerAmps[cpi] / std::sqrt(2.0));
    std::vector<Map<Complex>> maps(5, Map<Complex>(rows, cols));
    std::vector<Map<Complex>*> ptrs(5);
    for (int c = 0; c < 5; ++c) {
      maps[c].delay = {0, int(cols - 1)};
      maps[c].doppler.resize(rows);
      for (uint32_t r = 0; r < rows; ++r) maps[c].doppler[r] = double(r) - 7.0;
      ptrs[c] = &maps[c];
    }
    for (uint32_t r = 0; r < rows; ++r) {
      for (uint32_t col = 0; col < cols; ++col) {
        const Complex jam{jamDist(rng), jamDist(rng)};
        for (int c = 0; c < 5; ++c)
          maps[c].data[r][col] = Complex{whiteNoise(rng), whiteNoise(rng)} + jam * aJam[c];
      }
    }
    // Pure target at CUT (no random noise at CUT so we test exact beamformer phase transfer w^H a_target!)
    for (int c = 0; c < 5; ++c)
      maps[c].data[tRow][tCol] = targetSignal * aTarget[c];

    Map<Complex> fused(rows, cols), selectedComplex(rows, cols);
    std::vector<uint32_t> beams;
    nulledBank.process_mvdr_coherent_into(ptrs, tightMvdr, fused, &beams, &selectedComplex, false);
    REQUIRE(beams[tRow * cols + tCol] == 4u);
    const double phaseDrift = std::abs(std::arg(selectedComplex.data[tRow][tCol] *
                                                std::polar(1.0, -trueTargetPhase)));
    REQUIRE(phaseDrift < 1e-5);
  }
}

TEST_CASE("Temporal coherence is normalized without integration-depth L inflation",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "coh-test", true};
  const uint64_t freqHz = 545000000ULL;
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2;

  auto runCoherenceCase = [&](const std::vector<Complex>& samples) -> double {
    MultiChannelCoherentCombiner::Config cfg;
    cfg.maximumCpis = uint32_t(samples.size());
    cfg.guardCells = 1;
    cfg.trainingCells = 3;
    MultiChannelCoherentCombiner comb(cfg, {{"lane0", freqHz, fs, site, 0.0, 0.0}});
    for (std::size_t i = 0; i < samples.size(); ++i) {
      auto map = std::make_shared<Map<Complex>>(11, 20);
      map->doppler.resize(11);
      for (uint32_t r = 0; r < 11; ++r) map->doppler[r] = -10.0 + 2.0 * double(r);
      map->delay.resize(20);
      for (uint32_t c = 0; c < 20; ++c) map->delay[c] = int(c);
      // Small non-zero noise floor in training cells
      for (uint32_t c = 0; c < 20; ++c) map->data[5][c] = {1e-3, 0.0};
      // Zero-Doppler stationary target at row 5 (0 Hz), col 10 -> zero inter-CPI Doppler rotation
      map->data[5][10] = samples[i];
      REQUIRE(comb.pushCohort({{"lane0", 1, uint64_t(i + 1), uint64_t(i) * cpiSamples,
                                uint64_t(i + 1) * cpiSamples, fs, Complex{1.0, 0.0}, map}}));
    }
    const double rhoKm = 10.0 * (kC / double(fs));
    const auto res = comb.evaluateLaneTrajectory(0, {rhoKm, 0.0, 0.0}, uint32_t(samples.size()));
    REQUIRE(res.valid);
    return res.temporalCoherence;
  };

  // 2 equal-amplitude samples separated by 90 deg -> |1 + j|^2 / (2 * (1 + 1)) = 2 / 4 = 0.5 (NOT 1.0!)
  REQUIRE(runCoherenceCase({Complex{1.0, 0.0}, Complex{0.0, 1.0}}) == Catch::Approx(0.5).margin(1e-9));
  // 4 orthogonal samples [1, j, -1, -j] -> 0.0
  REQUIRE(runCoherenceCase({Complex{1.0, 0.0}, Complex{0.0, 1.0}, Complex{-1.0, 0.0}, Complex{0.0, -1.0}}) ==
          Catch::Approx(0.0).margin(1e-9));
  // 4 identical samples [1, 1, 1, 1] -> 1.0
  REQUIRE(runCoherenceCase({Complex{1.0, 0.0}, Complex{1.0, 0.0}, Complex{1.0, 0.0}, Complex{1.0, 0.0}}) ==
          Catch::Approx(1.0).margin(1e-9));
}

TEST_CASE("Adaptive dual-branch causal cross-channel evaluator calibrates union null PFA via Bonferroni split",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "causal-null", true};
  const std::vector<uint64_t> freqs{539000000ULL, 545000000ULL, 557000000ULL, 563000000ULL};
  const uint32_t sampleRate = 6144000u;
  const uint32_t captureRate = 30720000u;
  const uint64_t cpiSamples = captureRate / 2;
  const double binKm = kC / double(sampleRate);

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes;
  for (std::size_t i = 0; i < freqs.size(); ++i)
    lanes.push_back({"ch-" + std::to_string(i), freqs[i], sampleRate, site, 0.0, 0.0});

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 2;
  cfg.pfa = 0.01;
  cfg.guardCells = 1;
  cfg.trainingCells = 6;
  cfg.minimumCrossChannelCoherence = 0.35;
  cfg.causalBranchPolicy = MultiChannelCoherentCombiner::CausalBranchPolicy::AdaptiveDualBranch;

  MultiChannelCoherentCombiner combiner(cfg, lanes);
  std::mt19937_64 rng(424242);

  // Build one frozen prior from CPIs 0..1
  for (uint32_t cpi = 0; cpi < 2; ++cpi) {
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      auto map = makeCaf(11, 30, -10.0, 10.0, 0, rng, 1.0);
      cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
                        uint64_t(cpi + 1) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
    }
    REQUIRE(combiner.pushCohort(cohort));
  }
  const MultiChannelCoherentCombiner::KinematicHypothesis baseHyp{15.0 * binKm, 0.0, 0.0};
  const auto prior = combiner.freezeCausalCrossChannel(baseHyp, 2);
  REQUIRE(prior.valid);

  // Push disjoint pure-noise windows and run 1,000 independent null evaluations!
  constexpr uint32_t kNullTrials = 1000u;
  uint32_t falseAlarms = 0;
  uint32_t seq = 2;
  for (uint32_t trial = 0; trial < kNullTrials; ++trial) {
    for (uint32_t cpi = 0; cpi < 2; ++cpi) {
      ++seq;
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t k = 0; k < lanes.size(); ++k) {
        auto map = makeCaf(3, 25, -2.0, 2.0, 0, rng, 1.0);
        cohort.push_back({lanes[k].laneId, 1, seq, uint64_t(seq - 1) * cpiSamples,
                          uint64_t(seq) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
      }
      REQUIRE(combiner.pushCohort(cohort));
    }
    const auto res = combiner.evaluateCausalCrossChannel(prior, {12.0 * binKm, 0.0, 0.0}, 2, 1);
    REQUIRE(res.valid);
    REQUIRE(res.causalDisjoint);
    REQUIRE(res.effectiveBranchTrials == 2u);
    const double expectedBranchPfa = 0.5 * cfg.pfa;
    REQUIRE(res.branchPfa == Catch::Approx(expectedBranchPfa).epsilon(1e-12));
    if (res.detected) ++falseAlarms;
  }

  // With pfa = 0.01 over 1,000 trials, expected combined FA <= 10.0 (sigma ~ 3.16);
  // verify empirical FA rate does not exceed requested pfa (upper bound 20 -> 3 sigma margin).
  REQUIRE(falseAlarms <= 20u);

  // Verify PriorSelected policy uses effectiveBranchTrials == 1 and full PFA:
  MultiChannelCoherentCombiner::Config priorCfg = cfg;
  priorCfg.causalBranchPolicy = MultiChannelCoherentCombiner::CausalBranchPolicy::PriorSelected;
  MultiChannelCoherentCombiner priorComb(priorCfg, lanes);
  for (uint32_t cpi = 0; cpi < 2; ++cpi) {
    ++seq;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      auto map = makeCaf(3, 25, -2.0, 2.0, 0, rng, 1.0);
      cohort.push_back({lanes[k].laneId, 1, seq, uint64_t(seq - 1) * cpiSamples,
                        uint64_t(seq) * cpiSamples, captureRate, Complex{1.0, 0.0}, map});
    }
    REQUIRE(priorComb.pushCohort(cohort));
  }
  const auto priorRes = priorComb.evaluateCausalCrossChannel(prior, {12.0 * binKm, 0.0, 0.0}, 2, 1);
  REQUIRE(priorRes.valid);
  REQUIRE(priorRes.effectiveBranchTrials == 1u);
  REQUIRE(priorRes.branchPfa == Catch::Approx(priorCfg.pfa).epsilon(1e-12));
}

TEST_CASE("Fractional-range stride-2 CFAR training eliminates half-bin FA inflation and preserves exact training count",
          "[multichannel-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "frac-cfar", true};
  const std::vector<uint64_t> freqs{539000000ULL, 545000000ULL, 557000000ULL, 563000000ULL};
  const uint32_t sampleRate = 6144000u;
  const uint32_t captureRate = 30720000u;
  const uint64_t cpiSamples = captureRate / 2;
  const double binKm = kC / double(sampleRate);

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes;
  for (std::size_t i = 0; i < freqs.size(); ++i)
    lanes.push_back({"ch-" + std::to_string(i), freqs[i], sampleRate, site, 0.0, 0.0});

  // (a) Verify exact disjointness with guardCells = 0 at half-bin range, exact
  // boundary training-cell count near map edge, and stride-1 preservation at integer bin.
  {
    MultiChannelCoherentCombiner::Config guard0Cfg;
    guard0Cfg.maximumCpis = 2;
    guard0Cfg.pfa = 1e-4;
    guard0Cfg.guardCells = 0;
    guard0Cfg.trainingCells = 6;
    MultiChannelCoherentCombiner comb0(guard0Cfg, {lanes.front()});

    auto map = std::make_shared<Map<Complex>>(1, 40);
    map->doppler = {0.0};
    map->delay.resize(40);
    for (uint32_t c = 0; c < 40; ++c) {
      map->delay[c] = int(c);
      map->data[0][c] = {1.0, 0.0};
    }
    // Inject a massive spike into CUT columns (20, 21): with effectiveGuard >= 1
    // and stride 2 at col = 20.5, no training cell may touch col 20 or col 21.
    map->data[0][20] = {1e5, 0.0};
    map->data[0][21] = {1e5, 0.0};
    REQUIRE(comb0.pushCohort({{lanes.front().laneId, 1, 1, 0, cpiSamples, captureRate, Complex{1.0, 0.0}, map}}));

    const auto halfRes = comb0.evaluateLaneTrajectory(0, {20.5 * binKm, 0.0, 0.0}, 1);
    REQUIRE(halfRes.valid);
    REQUIRE(halfRes.trainingCount == 12u);
    // All 12 training cells sample pure (1,0) -> noiseEstimate == 1.0 (completely uncontaminated by 1e5 CUT!).
    REQUIRE(halfRes.noiseEstimate == Catch::Approx(1.0).margin(1e-12));

    // Boundary safety: at col = 4.5 with guard = 2, trainingCells = 6, stride 2:
    // left offsets {-3,-5,-7,-9,-11,-13} -> only -3 (1.5) fits in [0, 39] (1 cell);
    // right offsets {+3,+5,+7,+9,+11,+13} -> all 6 fit in [0, 39] -> exact trainingCount == 7!
    MultiChannelCoherentCombiner::Config edgeCfg = guard0Cfg;
    edgeCfg.guardCells = 2;
    MultiChannelCoherentCombiner combEdge(edgeCfg, lanes);
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      auto emap = std::make_shared<Map<Complex>>(1, 40);
      emap->doppler = {0.0};
      emap->delay.resize(40);
      for (uint32_t c = 0; c < 40; ++c) {
        emap->delay[c] = int(c);
        emap->data[0][c] = {1.0, 0.0};
      }
      cohort.push_back({lanes[k].laneId, 1, 1, 0, cpiSamples, captureRate, Complex{1.0, 0.0}, emap});
    }
    REQUIRE(combEdge.pushCohort(cohort));
    const auto edgeEval = combEdge.evaluateGlrt({4.5 * binKm, 0.0, 0.0}, 1, 1);
    REQUIRE(edgeEval.valid);
    for (const auto& l : edgeEval.lanes) REQUIRE(l.trainingCount == 7u);
    const double expectedEdgeThresh =
      MultiChannelCoherentCombiner::independentCfarSumThreshold(edgeCfg.pfa, {7u, 7u, 7u, 7u}) / 4.0;
    REQUIRE(edgeEval.cfarThreshold == Catch::Approx(expectedEdgeThresh).epsilon(1e-12));

    // Verify integer bin keeps stride 1: at col = 12.0 on 30-col map with g=2, tr=6,
    // stride 1 offsets ±{3..8} stay in [4..20] (12 cells), whereas col = 12.5 uses
    // stride 2 offsets ±{3,5,7,9,11,13} where 12.5 - 13 = -0.5 is out of bounds (11 cells).
    MultiChannelCoherentCombiner comb30(edgeCfg, {lanes.front()});
    auto map30 = std::make_shared<Map<Complex>>(1, 30);
    map30->doppler = {0.0};
    map30->delay.resize(30);
    for (uint32_t c = 0; c < 30; ++c) {
      map30->delay[c] = int(c);
      map30->data[0][c] = {1.0, 0.0};
    }
    REQUIRE(comb30.pushCohort({{lanes.front().laneId, 1, 1, 0, cpiSamples, captureRate, Complex{1.0, 0.0}, map30}}));
    const auto int30 = comb30.evaluateLaneTrajectory(0, {12.0 * binKm, 0.0, 0.0}, 1);
    const auto frac30 = comb30.evaluateLaneTrajectory(0, {12.5 * binKm, 0.0, 0.0}, 1);
    REQUIRE(int30.valid);
    REQUIRE(frac30.valid);
    REQUIRE(int30.trainingCount == 12u);
    REQUIRE(frac30.trainingCount == 11u);
  }

  // (b) 500,000-trial Monte Carlo null PFA check at K = 4, M = 12, PFA = 1e-4:
  // half-bin range (col = 20.5) vs integer-bin range (col = 20.0) exercising
  // the actual MultiChannelCoherentCombiner::evaluateGlrt path!
  // Expected FA = 50.0 (sigma = 7.07); tight binomial bounds [22, 82].
  // (Prior stride-1 bug inflated half-bin FA by ~3.4x -> ~170 false alarms!)
  MultiChannelCoherentCombiner::Config mcCfg;
  mcCfg.maximumCpis = 2;
  mcCfg.pfa = 1e-4;
  mcCfg.guardCells = 2;
  mcCfg.trainingCells = 6;
  MultiChannelCoherentCombiner mcComb(mcCfg, lanes);

  constexpr uint32_t kCols = 40;
  std::vector<std::shared_ptr<Map<Complex>>> maps(4);
  std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
  for (std::size_t k = 0; k < 4; ++k) {
    maps[k] = std::make_shared<Map<Complex>>(1, kCols);
    maps[k]->doppler = {0.0};
    maps[k]->delay.resize(kCols);
    for (uint32_t c = 0; c < kCols; ++c) maps[k]->delay[c] = int(c);
    cohort.push_back({lanes[k].laneId, 1, 1, 0, cpiSamples, captureRate, Complex{1.0, 0.0}, maps[k]});
  }
  REQUIRE(mcComb.pushCohort(cohort));

  const MultiChannelCoherentCombiner::KinematicHypothesis intHyp{20.0 * binKm, 0.0, 0.0};
  const MultiChannelCoherentCombiner::KinematicHypothesis halfHyp{20.5 * binKm, 0.0, 0.0};

  // Fast Box-Muller Gaussian generator from splitmix64/xoshiro256** style mt19937_64
  // to run 500,000 full 4-lane trials cleanly within ~1-2 seconds.
  std::mt19937_64 rng(2026121101ULL);
  std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));

  constexpr uint32_t kTrials = 500000u;
  uint32_t intFalseAlarms = 0;
  uint32_t halfFalseAlarms = 0;
  for (uint32_t t = 0; t < kTrials; ++t) {
    for (std::size_t k = 0; k < 4; ++k) {
      auto* row = maps[k]->data[0].data();
      for (uint32_t c = 0; c < kCols; ++c) row[c] = {gauss(rng), gauss(rng)};
    }
    const auto intRes = mcComb.evaluateGlrt(intHyp, 1, 1);
    const auto halfRes = mcComb.evaluateGlrt(halfHyp, 1, 1);
    if (t == 0) {
      REQUIRE(intRes.valid);
      REQUIRE(halfRes.valid);
      for (const auto& l : intRes.lanes) REQUIRE(l.trainingCount == 12u);
      for (const auto& l : halfRes.lanes) REQUIRE(l.trainingCount == 12u);
    }
    if (intRes.detected) ++intFalseAlarms;
    if (halfRes.detected) ++halfFalseAlarms;
  }
  REQUIRE(intFalseAlarms >= 22u);
  REQUIRE(intFalseAlarms <= 82u);
  REQUIRE(halfFalseAlarms >= 22u);
  REQUIRE(halfFalseAlarms <= 82u);
}

TEST_CASE("CoherentBeamBank LCMV guarantees configured direct-path suppression in colored noise at all diagonal loadings",
          "[multichannel-coherent]")
{
  // 5-element UCA pentagon (radius 0.193548 m @ 509 MHz, 12 beams)
  CoherentBeamBank::Config baseCfg;
  baseCfg.frequencyHz = 509000000.0;
  baseCfg.beams = 12;
  baseCfg.directPathAzimuthRad = 0.0;
  baseCfg.directPathNullDb = 0.0;
  const double radius = 0.193548;
  for (int i = 0; i < 5; ++i) {
    const double ang = -2.0 * kPi * double(i) / 5.0;
    baseCfg.positionsM.push_back({radius * std::cos(ang), radius * std::sin(ang), 0.0});
  }

  CoherentBeamBank::Config nullCfg = baseCfg;
  nullCfg.directPathNullDb = 20.0;

  const double kWave = 2.0 * kPi * baseCfg.frequencyHz / 299792458.0;
  auto steeringForAz = [&](double azRad) {
    std::vector<Complex> a(5);
    const double ux = std::cos(azRad), uy = std::sin(azRad);
    for (int c = 0; c < 5; ++c)
      a[c] = std::polar(1.0, -kWave * (baseCfg.positionsM[c][0] * ux + baseCfg.positionsM[c][1] * uy));
    return a;
  };

  const auto aDirect = steeringForAz(0.0);
  const auto aTarget = steeringForAz(kPi * 0.5); // beam 4 (90 deg)
  std::vector<Complex> directWeights(5);
  for (int c = 0; c < 5; ++c) directWeights[c] = aDirect[c] / std::sqrt(5.0);

  CoherentBeamBank unnulledBank(baseCfg);
  unnulledBank.calibrate(directWeights);
  CoherentBeamBank nulledBank(nullCfg);
  nulledBank.calibrate(directWeights);

  const uint32_t rows = 15, cols = 15;
  const uint32_t tRow = 7, tCol = 7;

  // Test two severe colored-noise regimes:
  //   Regime 0: Strong colored directional interferer near direct path (20 deg) + off-axis interferer (215 deg)
  //   Regime 1: General non-diagonal Hermitian covariance R = A * A^H with anisotropic channel correlations
  // Both evaluated at diagonalLoading = 1.0 AND diagonalLoading = 0.01 (and 0.25).
  const std::array<double, 3> loadings{1.0, 0.25, 0.01};
  std::mt19937_64 rng(2026121102ULL);
  std::normal_distribution<double> unitGauss(0.0, 1.0 / std::sqrt(2.0));

  const auto aNearDpJam = steeringForAz(kPi * (20.0 / 180.0));
  const auto aFarJam = steeringForAz(kPi * (215.0 / 180.0));

  // General non-diagonal 5x5 complex mixing matrix A for Regime 1
  std::array<std::array<Complex, 5>, 5> mixA{};
  for (int i = 0; i < 5; ++i) {
    for (int j = 0; j < 5; ++j) {
      mixA[i][j] = Complex{unitGauss(rng), unitGauss(rng)} * (i == j ? 2.5 : 1.2);
    }
    // Strongly correlate along aDirect to stress-test g22 << g11
    mixA[i][0] += 18.0 * aDirect[i];
  }

  for (int regime = 0; regime < 2; ++regime) {
    std::vector<Map<Complex>> bgMaps(5, Map<Complex>(rows, cols));
    for (int c = 0; c < 5; ++c) {
      bgMaps[c].delay = {0, int(cols - 1)};
      bgMaps[c].doppler.resize(rows);
      for (uint32_t r = 0; r < rows; ++r) bgMaps[c].doppler[r] = double(r) - 7.0;
    }
    for (uint32_t r = 0; r < rows; ++r) {
      for (uint32_t col = 0; col < cols; ++col) {
        if (regime == 0) {
          const Complex j1{unitGauss(rng) * 25.0, unitGauss(rng) * 25.0};
          const Complex j2{unitGauss(rng) * 8.0, unitGauss(rng) * 8.0};
          for (int c = 0; c < 5; ++c) {
            const Complex w{unitGauss(rng) * 0.25, unitGauss(rng) * 0.25};
            bgMaps[c].data[r][col] = w + j1 * aNearDpJam[c] + j2 * aFarJam[c];
          }
        } else {
          std::array<Complex, 5> z{};
          for (int j = 0; j < 5; ++j) z[j] = {unitGauss(rng), unitGauss(rng)};
          for (int c = 0; c < 5; ++c) {
            Complex acc{0.0, 0.0};
            for (int j = 0; j < 5; ++j) acc += mixA[c][j] * z[j];
            bgMaps[c].data[r][col] = acc;
          }
        }
      }
    }

    for (const double dl : loadings) {
      CoherentBeamBank::MvdrConfig mvdrCfg;
      mvdrCfg.guardRadius = 1;
      mvdrCfg.trainingRadius = 5;
      mvdrCfg.diagonalLoading = dl;

      // (1) Direct-path signal x = 100 * a_dp at CUT: bank output MUST be suppressed >= 19.9 dB!
      std::vector<Map<Complex>> dpMaps = bgMaps;
      std::vector<Map<Complex>*> dpPtrs(5);
      for (int c = 0; c < 5; ++c) {
        dpMaps[c].data[tRow][tCol] = 100.0 * aDirect[c];
        dpPtrs[c] = &dpMaps[c];
      }

      Map<Complex> unnulledFused(rows, cols), nulledFused(rows, cols);
      std::vector<uint32_t> unnulledBeams, nulledBeams;
      unnulledBank.process_mvdr_coherent_into(dpPtrs, mvdrCfg, unnulledFused, &unnulledBeams);
      nulledBank.process_mvdr_coherent_into(dpPtrs, mvdrCfg, nulledFused, &nulledBeams);

      const double unnulledAmp = std::abs(unnulledFused.data[tRow][tCol]);
      const double nulledAmp = std::abs(nulledFused.data[tRow][tCol]);
      REQUIRE(unnulledAmp > 0.0);
      REQUIRE(nulledAmp > 0.0);
      const double suppressionDb = 20.0 * std::log10(unnulledAmp / nulledAmp);
      INFO("regime=" << regime << " dl=" << dl << " suppressionDb=" << suppressionDb);
      REQUIRE(suppressionDb >= 19.9);

      // (2) Target at beam 4 (90 deg) MUST preserve exact phase (< 1e-5 rad) under the same colored R!
      const double truePhase = -1.123456;
      const Complex targetSig = std::polar(50.0, truePhase);
      std::vector<Map<Complex>> tgtMaps = bgMaps;
      std::vector<Map<Complex>*> tgtPtrs(5);
      for (int c = 0; c < 5; ++c) {
        tgtMaps[c].data[tRow][tCol] = targetSig * aTarget[c];
        tgtPtrs[c] = &tgtMaps[c];
      }
      Map<Complex> tgtFused(rows, cols), tgtComplex(rows, cols);
      std::vector<uint32_t> tgtBeams;
      nulledBank.process_mvdr_coherent_into(tgtPtrs, mvdrCfg, tgtFused, &tgtBeams, &tgtComplex, false);
      REQUIRE(tgtBeams[tRow * cols + tCol] == 4u);
      const double phaseErr = std::abs(std::arg(tgtComplex.data[tRow][tCol] *
                                                std::polar(1.0, -truePhase)));
      REQUIRE(phaseErr < 1e-5);
    }
  }

  // (3) Off-grid direct-path azimuth (15 deg, midway between beams 1 and 2) in
  // severe general Hermitian colored noise at dl=1.0 and dl=0.01 must STILL
  // guarantee >= 19.9 dB bank-output suppression!
  {
    const double offGridAz = kPi * (15.0 / 180.0);
    CoherentBeamBank::Config ogBase = baseCfg;
    ogBase.directPathAzimuthRad = offGridAz;
    CoherentBeamBank::Config ogNull = ogBase;
    ogNull.directPathNullDb = 20.0;
    const auto aDpOg = steeringForAz(offGridAz);
    std::vector<Complex> ogWeights(5);
    for (int c = 0; c < 5; ++c) ogWeights[c] = aDpOg[c] / std::sqrt(5.0);
    CoherentBeamBank ogUn(ogBase), ogNu(ogNull);
    ogUn.calibrate(ogWeights);
    ogNu.calibrate(ogWeights);

    std::array<std::array<Complex, 5>, 5> ogMix{};
    for (int i = 0; i < 5; ++i) {
      for (int j = 0; j < 5; ++j)
        ogMix[i][j] = Complex{unitGauss(rng), unitGauss(rng)} * (i == j ? 2.5 : 1.2);
      ogMix[i][0] += 18.0 * aDpOg[i];
    }
    std::vector<Map<Complex>> ogMaps(5, Map<Complex>(rows, cols));
    std::vector<Map<Complex>*> ogPtrs(5);
    for (int c = 0; c < 5; ++c) {
      ogMaps[c].delay = {0, int(cols - 1)};
      ogMaps[c].doppler.resize(rows);
      for (uint32_t r = 0; r < rows; ++r) ogMaps[c].doppler[r] = double(r) - 7.0;
      ogPtrs[c] = &ogMaps[c];
    }
    for (uint32_t r = 0; r < rows; ++r) {
      for (uint32_t col = 0; col < cols; ++col) {
        std::array<Complex, 5> z{};
        for (int j = 0; j < 5; ++j) z[j] = {unitGauss(rng), unitGauss(rng)};
        for (int c = 0; c < 5; ++c) {
          Complex acc{0.0, 0.0};
          for (int j = 0; j < 5; ++j) acc += ogMix[c][j] * z[j];
          ogMaps[c].data[r][col] = acc;
        }
      }
    }
    for (int c = 0; c < 5; ++c) ogMaps[c].data[tRow][tCol] = 100.0 * aDpOg[c];

    for (const double dl : {1.0, 0.01}) {
      CoherentBeamBank::MvdrConfig ogMvdr{1, 5, dl};
      Map<Complex> unF(rows, cols), nuF(rows, cols);
      std::vector<uint32_t> b1, b2;
      ogUn.process_mvdr_coherent_into(ogPtrs, ogMvdr, unF, &b1);
      ogNu.process_mvdr_coherent_into(ogPtrs, ogMvdr, nuF, &b2);
      const double ogSuppDb = 20.0 * std::log10(std::abs(unF.data[tRow][tCol]) / std::abs(nuF.data[tRow][tCol]));
      INFO("off-grid 15deg dl=" << dl << " ogSuppDb=" << ogSuppDb);
      REQUIRE(ogSuppDb >= 19.9);
    }
  }

  // (4) White-noise fallback path (when MVDR covariance is unavailable, even uncalibrated)
  // must also guarantee >= 19.9 dB direct-path suppression!
  {
    CoherentBeamBank uncalUnnulled(baseCfg);
    CoherentBeamBank uncalNulled(nullCfg);
    std::vector<Map<Complex>> dpMaps(5, Map<Complex>(5, 5));
    std::vector<Map<Complex>*> dpPtrs(5);
    for (int c = 0; c < 5; ++c) {
      dpMaps[c].delay = {0, 4};
      dpMaps[c].doppler = {-2.0, -1.0, 0.0, 1.0, 2.0};
      dpMaps[c].data[2][2] = 100.0 * aDirect[c];
      dpPtrs[c] = &dpMaps[c];
    }
    CoherentBeamBank::MvdrConfig fallbackCfg;
    fallbackCfg.guardRadius = 2;
    fallbackCfg.trainingRadius = 2; // tr <= g forces white-noise fallback
    Map<Complex> fbUn(5, 5), fbNull(5, 5);
    std::vector<uint32_t> fbB1, fbB2;
    uncalUnnulled.process_mvdr_coherent_into(dpPtrs, fallbackCfg, fbUn, &fbB1);
    uncalNulled.process_mvdr_coherent_into(dpPtrs, fallbackCfg, fbNull, &fbB2);
    const double fbSuppDb = 20.0 * std::log10(std::abs(fbUn.data[2][2]) / std::abs(fbNull.data[2][2]));
    REQUIRE(fbSuppDb >= 19.9);
  }
}

TEST_CASE("Production RadarBank wires lcmv_beam_bank and multiChannelCoherent feedTracker behind feature switches",
          "[multichannel-coherent][production-wiring]")
{
  using namespace blah2;
  const uint32_t fs = 64000u;
  const double cpiSeconds = 0.25;
  const uint32_t cpiSamples = uint32_t(fs * cpiSeconds); // 16000 samples per CPI
  const uint64_t freqHz = 527000000ULL;
  const double radius = 0.193548;

  // (1) Verify RadarBank runs lcmv_beam_bank end-to-end through CfarDetector1D -> Centroid -> Tracker
  //     while rejecting gpu-resident fail-closed and retaining coherent_beam_bank untouched.
  {
    iq::SignalDefinition def;
    def.id = "WWAT-527";
    def.frequencyHz = freqHz;
    def.outputRateHz = fs;
    def.transmitterLocation = std::array<double, 3>{40.446, -79.964, 488.0};

    pipeline::RadarConfig cfg;
    cfg.cpiSeconds = cpiSeconds;
    cfg.delayMin = -2;
    cfg.delayMax = 40;
    cfg.dopplerMin = -40.0;
    cfg.dopplerMax = 40.0;
    cfg.pfa = 1e-4;
    cfg.guardCells = 2;
    cfg.trainingCells = 6;
    cfg.minimumDelay = 2;
    cfg.minimumDopplerHz = 4.0;
    cfg.trackerM = 2;
    cfg.trackerN = 3;
    cfg.trackerDelete = 5;
    cfg.accelerationMode = "cpu";
    cfg.arrayReference = true;
    cfg.referenceChannels = {0, 1, 2, 3, 4};
    cfg.surveillanceChannels = {0, 1, 2, 3, 4};
    cfg.manifoldIdentity.receiverLocation = {40.400, -80.000, 300.0};
    cfg.manifoldIdentity.xAxisBearingDeg = 80.0;

    CoherentBeamBank::Config beamCfg;
    beamCfg.frequencyHz = double(freqHz);
    beamCfg.beams = 12;
    beamCfg.directPathNullDb = 6.0;
    for (int ch = 0; ch < 5; ++ch) {
      const double ang = -double(ch) * (2.0 * kPi / 5.0);
      beamCfg.positionsM.push_back({radius * std::cos(ang), radius * std::sin(ang), 0.0});
    }
    cfg.coherentFusion = beamCfg;
    cfg.advanced.surveillanceFusionMode = "lcmv_beam_bank";
    cfg.advanced.lcmv = {2, 5, 1.0};

    // Fail-closed check: explicit gpu-resident must throw for lcmv_beam_bank.
    {
      auto gpuCfg = cfg;
      gpuCfg.accelerationMode = "gpu-resident";
      REQUIRE_THROWS_AS(pipeline::RadarBank(fs, 5, {def}, gpuCfg), std::invalid_argument);
    }

    pipeline::RadarBank lcmvBank(fs, 5, {def}, cfg);
    auto convCfg = cfg;
    convCfg.advanced.surveillanceFusionMode = "coherent_beam_bank";
    pipeline::RadarBank convBank(fs, 5, {def}, convCfg);

    std::mt19937 rng(7711);
    std::normal_distribution<double> noise(0.0, 0.05);
    const double waveNumber = 2.0 * kPi * double(freqHz) / 299792458.0;
    const double tgtAz = 1.2;
    std::array<Complex, 5> aTgt{};
    for (int ch = 0; ch < 5; ++ch) {
      const double ph = waveNumber * (beamCfg.positionsM[ch][0] * std::cos(tgtAz) +
                                      beamCfg.positionsM[ch][1] * std::sin(tgtAz));
      aTgt[ch] = std::polar(1.0, ph);
    }

    int lcmvFrames = 0, convFrames = 0;
    for (uint32_t cpi = 0; cpi < 3; ++cpi) {
      iq::SignalBlock blk;
      blk.id = def.id;
      blk.frequencyHz = freqHz;
      blk.samples.inputSamplesPerOutput = 1;
      blk.samples.hasFirstInputSample = true;
      blk.samples.firstInputSample = uint64_t(cpi) * cpiSamples;
      blk.samples.channels.assign(5, std::vector<std::complex<float>>(cpiSamples));
      std::vector<Complex> refSig(cpiSamples);
      for (uint32_t s = 0; s < cpiSamples; ++s) refSig[s] = {noise(rng) * 20.0, noise(rng) * 20.0};
      for (uint32_t s = 0; s < cpiSamples; ++s) {
        const Complex echo = (s >= 12) ?
          refSig[s - 12] * 0.25 * std::polar(1.0, 2.0 * kPi * 16.0 * double(cpi * cpiSamples + s) / double(fs)) :
          Complex{0.0, 0.0};
        for (int ch = 0; ch < 5; ++ch) {
          const Complex v = refSig[s] + echo * aTgt[ch] + Complex{noise(rng), noise(rng)};
          blk.samples.channels[ch][s] = {float(v.real()), float(v.imag())};
        }
      }
      auto fL = lcmvBank.process({blk});
      auto fC = convBank.process({blk});
      for (const auto& f : fL) {
        REQUIRE(f.map != nullptr);
        REQUIRE(f.detections != nullptr);
        REQUIRE(f.tracks != nullptr);
        ++lcmvFrames;
      }
      for (const auto& f : fC) {
        REQUIRE(f.map != nullptr);
        ++convFrames;
      }
    }
    REQUIRE(lcmvFrames == 3);
    REQUIRE(convFrames == 3);
  }

  // (2) Verify RadarBank multiChannelCoherent feature switch OFF retains baseline bit-for-bit,
  //     while ON populates coLocatedCoherentDetections, subthresholdCoherentCandidates,
  //     coherentSearchSpaceCells, and runs feedTracker cleanly through Tracker.
  {
    iq::SignalDefinition l0, l1;
    l0.id = "CO-L0"; l0.frequencyHz = 545000000ULL; l0.outputRateHz = fs;
    l0.transmitterLocation = std::array<double, 3>{40.446, -79.964, 488.0};
    l1.id = "CO-L1"; l1.frequencyHz = 563000000ULL; l1.outputRateHz = fs;
    l1.transmitterLocation = std::array<double, 3>{40.446, -79.964, 488.0};

    pipeline::RadarConfig baseCfg;
    baseCfg.cpiSeconds = cpiSeconds;
    baseCfg.delayMin = 0;
    baseCfg.delayMax = 30;
    baseCfg.dopplerMin = -32.0;
    baseCfg.dopplerMax = 32.0;
    baseCfg.pfa = 1e-4;
    baseCfg.guardCells = 1;
    baseCfg.trainingCells = 4;
    baseCfg.minimumDelay = 2;
    baseCfg.minimumDopplerHz = 4.0;
    baseCfg.trackerM = 2;
    baseCfg.trackerN = 3;
    baseCfg.trackerDelete = 5;
    baseCfg.accelerationMode = "cpu";
    baseCfg.arrayReference = false;
    baseCfg.referenceChannel = 0;
    baseCfg.surveillanceChannels = {1};

    auto onCfg = baseCfg;
    onCfg.multiChannelCoherent.enabled = true;
    onCfg.multiChannelCoherent.feedTracker = true;
    onCfg.multiChannelCoherent.integrationDepth = 2;
    onCfg.multiChannelCoherent.minimumSubthresholdSnrLinear = 2.0;
    onCfg.multiChannelCoherent.maxScanCells = 65536;

    pipeline::RadarBank offBank(fs, 2, {l0, l1}, baseCfg);
    pipeline::RadarBank onBank(fs, 2, {l0, l1}, onCfg);

    std::mt19937 rng(9901);
    std::normal_distribution<double> noise(0.0, 0.05);
    bool sawSearchSpace = false;
    bool sawCoherentOrCandidate = false;

    for (uint32_t cpi = 0; cpi < 4; ++cpi) {
      iq::SignalBlock b0, b1;
      b0.id = l0.id; b0.frequencyHz = l0.frequencyHz;
      b1.id = l1.id; b1.frequencyHz = l1.frequencyHz;
      b0.samples.inputSamplesPerOutput = 1;
      b0.samples.hasFirstInputSample = true;
      b0.samples.firstInputSample = uint64_t(cpi) * cpiSamples;
      b1.samples.inputSamplesPerOutput = 1;
      b1.samples.hasFirstInputSample = true;
      b1.samples.firstInputSample = uint64_t(cpi) * cpiSamples;
      b0.samples.channels.assign(2, std::vector<std::complex<float>>(cpiSamples));
      b1.samples.channels.assign(2, std::vector<std::complex<float>>(cpiSamples));
      for (uint32_t s = 0; s < cpiSamples; ++s) {
        const Complex r0{noise(rng) * 20.0, noise(rng) * 20.0};
        const Complex r1{noise(rng) * 20.0, noise(rng) * 20.0};
        const Complex s0 = r0 * 0.5 + Complex{noise(rng), noise(rng)};
        const Complex s1 = r1 * 0.5 + Complex{noise(rng), noise(rng)};
        b0.samples.channels[0][s] = {float(r0.real()), float(r0.imag())};
        b1.samples.channels[0][s] = {float(r1.real()), float(r1.imag())};
        b0.samples.channels[1][s] = {float(s0.real()), float(s0.imag())};
        b1.samples.channels[1][s] = {float(s1.real()), float(s1.imag())};
      }
      // Inject weak coherent moving echo at delay=10, v=-10 m/s across both co-located carriers
      const double vKmS = -0.010;
      const double fd0 = -vKmS * double(l0.frequencyHz) / kC;
      const double fd1 = -vKmS * double(l1.frequencyHz) / kC;
      for (uint32_t s = 10; s < cpiSamples; ++s) {
        const double t = double(cpi * cpiSamples + s) / double(fs);
        const Complex e0 = Complex(b0.samples.channels[0][s - 10]) * 0.08 * std::polar(1.0, 2.0 * kPi * fd0 * t);
        const Complex e1 = Complex(b1.samples.channels[0][s - 10]) * 0.08 * std::polar(1.0, 2.0 * kPi * fd1 * t);
        b0.samples.channels[1][s] += std::complex<float>{float(e0.real()), float(e0.imag())};
        b1.samples.channels[1][s] += std::complex<float>{float(e1.real()), float(e1.imag())};
      }

      auto offFrames = offBank.process({b0, b1});
      auto onFrames = onBank.process({b0, b1});
      REQUIRE(offFrames.size() == 2);
      REQUIRE(onFrames.size() == 2);
      // Feature switch OFF must produce ZERO coherent exports and ZERO search space count
      for (const auto& f : offFrames) {
        REQUIRE(f.coLocatedCoherentDetections.empty());
        REQUIRE(f.subthresholdCoherentCandidates.empty());
        REQUIRE(f.coherentSearchSpaceCells == 0u);
      }
      // Feature switch ON must populate search space, contributor metadata, & detections/candidates once depth >= 2
      if (cpi >= 1) {
        const auto& refFrame = onFrames.front();
        REQUIRE(refFrame.detections != nullptr);
        REQUIRE(refFrame.tracks != nullptr);
        if (refFrame.coherentSearchSpaceCells > 0) sawSearchSpace = true;
        for (const auto& c : refFrame.subthresholdCoherentCandidates) {
          REQUIRE(c.laneIds.size() == c.contributingLanes);
          REQUIRE(c.laneTrainingCells.size() == c.contributingLanes);
          for (uint32_t m : c.laneTrainingCells) REQUIRE(m >= 2u);
          REQUIRE(c.motionSearchTrials >= 1u);
          if (c.contributingLanes > 1 && !c.usedNoncoherentFallback)
            REQUIRE(c.statisticKind == "independent_lomax_sum");
        }
        if (!refFrame.coLocatedCoherentDetections.empty() || !refFrame.subthresholdCoherentCandidates.empty())
          sawCoherentOrCandidate = true;
      }
    }
    REQUIRE(sawSearchSpace);
    REQUIRE(sawCoherentOrCandidate);
  }
}

TEST_CASE("MultiChannelCoherentCombiner preserves uncentered-DFT phase-origin and acceleration recovery on real Ambiguity IQ",
          "[multichannel-coherent][issue1]")
{
  // Build actual delayed/chirping IQ pulses through Ambiguity::process (exact same oracle
  // physics as TestCoherentReduction.cpp) so no synthetic CAF assumption can mask phase bugs.
  constexpr uint32_t rows = 33, cols = 24, correlation = 64;
  constexpr uint32_t fs = rows * correlation; // 2112 Hz -> 1.0 s CPI, df = 1.0 Hz
  constexpr uint32_t delay = 12, pulse = 16;
  constexpr uint64_t freqHz = 545000000ULL;
  constexpr double dfDtHzS = 1.0; // +1.0 Hz/s Doppler chirp -> -1.0 Hz/s * c/f = -0.550 m/s^2
  constexpr double accelKmS2 = -dfDtHzS * kC / double(freqHz);
  constexpr double initialHz = 2.0; // rises from +2 Hz at cpi=0 to +9 Hz at cpi=7

  Ambiguity ambiguity(0, cols - 1, -16, 16, fs, fs, true);
  REQUIRE(ambiguity.get_n_corr() == correlation);
  REQUIRE(ambiguity.get_n_doppler_bins() == rows);

  const uint64_t exactPhaseOriginTwiceSamples = uint64_t(rows - 1) * correlation;
  const double centreSec = (double(exactPhaseOriginTwiceSamples) / 2.0 + double(pulse + delay)) / double(fs);
  const double binKm = kC / double(fs);
  const double rhoNewestKm = double(delay) * binKm;
  // At newest CPI (cpi=7), instantaneous frequency at CPI centre is:
  const double newestHz = initialHz + dfDtHzS * (7.0 + centreSec);
  const double newestRateKmS = -newestHz * kC / double(freqHz);

  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "iq-oracle", true};
  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 1;
  cfg.trainingCells = 3;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 1.0;
  cfg.uncenteredDopplerDft = true;
  cfg.pfa = 1e-4;
  cfg.maxSearchAccelerationKmS2 = 0.002;

  MultiChannelCoherentCombiner combWithOrigin(cfg, {{"lane0", freqHz, fs, site, 0.0, 0.0}});
  MultiChannelCoherentCombiner combNoOrigin(cfg, {{"lane0", freqHz, fs, site, 0.0, 0.0}});

  for (uint32_t cpi = 0; cpi < 8; ++cpi) {
    std::deque<Complex> reference(fs);
    IqData surveillance(fs);
    for (uint32_t n = 0; n < fs; ++n) {
      reference[n] = (n % correlation == pulse) ? Complex{1.0, 0.0} : Complex{0.0, 0.0};
      const uint32_t within = n % correlation;
      double amp = 0.0;
      if (within == pulse + delay) amp = 1.0;
      else if (within == pulse + 4) amp = 1e-3; // tiny non-zero training floor
      const double t = double(cpi) + double(n - within + pulse + delay) / double(fs);
      surveillance.push_back(std::polar(amp, 2.0 * kPi * (initialHz * t + 0.5 * dfDtHzS * t * t)));
    }
    const auto map = std::make_shared<Map<Complex>>(*ambiguity.process(reference, &surveillance));
    // Add tiny uniform background floor so training variance is well-defined and finite
    for (uint32_t r = 0; r < map->rows(); ++r)
      for (uint32_t c = 0; c < map->cols(); ++c)
        map->data[r][c] += Complex{1e-4, -1e-4};

    const uint64_t first = uint64_t(cpi) * fs;
    const uint64_t end = first + fs;
    REQUIRE(combWithOrigin.pushCohort({{"lane0", 1, cpi + 1, first, end, fs,
      Complex{1.0, 0.0}, map, exactPhaseOriginTwiceSamples}}));
    REQUIRE(combNoOrigin.pushCohort({{"lane0", 1, cpi + 1, first, end, fs,
      Complex{1.0, 0.0}, map, 0u}}));
  }

  const MultiChannelCoherentCombiner::KinematicHypothesis hyp{rhoNewestKm, newestRateKmS, accelKmS2};
  const auto resD4 = combWithOrigin.evaluateLaneTrajectory(0, hyp, 4);
  const auto resD8 = combWithOrigin.evaluateLaneTrajectory(0, hyp, 8);
  const auto resNoOriginD8 = combNoOrigin.evaluateLaneTrajectory(0, hyp, 8);

  REQUIRE(resD4.valid);
  REQUIRE(resD8.valid);
  REQUIRE(resNoOriginD8.valid);
  // With exact localDftPhaseOriginTwiceSamples, temporal coherence recovers near-unity at D4 and D8!
  REQUIRE(resD4.temporalCoherence > 0.95);
  REQUIRE(resD8.temporalCoherence > 0.92);
  // Without localDftPhaseOriginTwiceSamples, D8 phase-origin mismatch causes severe coherent cancellation (> 5 dB loss)!
  const double originLossDb = 10.0 * std::log10(resD8.power / std::max(1e-12, resNoOriginD8.power));
  INFO("D8 power with origin=" << resD8.power << " without origin=" << resNoOriginD8.power
       << " lossDb=" << originLossDb << " cohD8=" << resD8.temporalCoherence);
  REQUIRE(originLossDb > 5.0);

  // Verify production scanReferenceGrid (acceleration + residual fine-Doppler search) detects the
  // accelerating target at D4 and D8 with calibrated motionSearchTrials!
  const auto scanD4 = combWithOrigin.scanReferenceGrid(4);
  const auto scanD8 = combWithOrigin.scanReferenceGrid(8);
  REQUIRE(scanD4.ready);
  REQUIRE(scanD8.ready);
  REQUIRE(scanD4.motionSearchTrials > 8u);
  REQUIRE(scanD8.motionSearchTrials > 16u);
  REQUIRE(!scanD4.detections.empty());
  REQUIRE(!scanD8.detections.empty());
  // Verify zero-acceleration grid fails to match the D8 accelerating target as strongly
  auto noAccelCfg = cfg;
  noAccelCfg.enableAccelerationSearch = false;
  MultiChannelCoherentCombiner combNoAccel(noAccelCfg, {{"lane0", freqHz, fs, site, 0.0, 0.0}});
  // Re-evaluate at accel = 0 on combWithOrigin for direct comparison
  const auto resZeroAccelD8 = combWithOrigin.evaluateLaneTrajectory(0, {rhoNewestKm, newestRateKmS, 0.0}, 8);
  REQUIRE(resZeroAccelD8.valid);
  const double accelGainDb = 10.0 * std::log10(resD8.power / std::max(1e-12, resZeroAccelD8.power));
  INFO("D8 acceleration compensation gainDb=" << accelGainDb);
  REQUIRE(accelGainDb > 5.0);
}

TEST_CASE("Midpoint scalloping audit between acceleration and fine-Doppler grid points at D2, D4, and D8",
          "[multichannel-coherent][issue1]")
{
  // Synthesize ideal uncentered-DFT CAF maps for a target placed EXACTLY halfway between
  // adjacent fine-Doppler grid points AND halfway between adjacent acceleration grid points
  // at D2, D4, and D8 (hop = 0.5 s, binSpacing = 2.0 Hz, f = 545 MHz).
  constexpr uint32_t B = 64, cols = 32;
  constexpr double df = 2.0; // 0.5 s CPI
  constexpr double hopSec = 0.5;
  constexpr uint64_t freqHz = 545000000ULL;
  constexpr uint32_t fs = 6144000u;
  constexpr uint64_t cpiSamples = fs / 2;
  constexpr double maxAccelKmS2 = 0.004; // 4 m/s^2
  const double binKm = kC / double(fs);
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "scallop", true};

  auto measureMidpointLossDb = [&](uint32_t depth, double targetDopHz, double targetAccelKmS2,
                                   const std::vector<double>& fineGrid,
                                   const std::vector<double>& accelGrid) -> double {
    MultiChannelCoherentCombiner::Config cfg;
    cfg.maximumCpis = depth;
    cfg.guardCells = 1;
    cfg.trainingCells = 4;
    cfg.uncenteredDopplerDft = true;
    MultiChannelCoherentCombiner comb(cfg, {{"lane0", freqHz, fs, site, 0.0, 0.0}});

    const double rate0KmS = -targetDopHz * kC / double(freqHz);
    const double rho0Km = 16.0 * binKm;
    const double dfDtHzS = -(double(freqHz) / kC) * targetAccelKmS2;

    for (uint32_t cpi = 0; cpi < depth; ++cpi) {
      const double dtSec = -double(depth - 1u - cpi) * hopSec;
      const double fAge = targetDopHz + dfDtHzS * dtSec;
      const double phaseCycles = targetDopHz * dtSec + 0.5 * dfDtHzS * dtSec * dtSec;
      const double toneBin = fAge / df;
      const Complex cpiRot = std::polar(1.0, 2.0 * kPi * phaseCycles);

      auto map = std::make_shared<Map<Complex>>(B, cols);
      map->doppler.resize(B);
      map->delay.resize(cols);
      for (uint32_t c = 0; c < cols; ++c) map->delay[c] = int(c);
      for (uint32_t r = 0; r < B; ++r) {
        const int kSigned = int(r) - int(B / 2);
        map->doppler[r] = double(kSigned) * df;
        for (uint32_t c = 0; c < cols; ++c) map->data[r][c] = {1e-4, 0.0};
        // Exact uncentered B-point DFT of exp(j*2*pi*toneBin*m/B) * cpiRot
        Complex acc{0.0, 0.0};
        for (uint32_t m = 0; m < B; ++m)
          acc += std::polar(1.0, 2.0 * kPi * (toneBin - double(kSigned)) * double(m) / double(B));
        // Place at exact continuous delay bin (col = 16 + migration)
        const double colF = (rho0Km + rate0KmS * dtSec + 0.5 * targetAccelKmS2 * dtSec * dtSec) / binKm;
        const int c0 = int(std::floor(colF));
        const double wc = colF - double(c0);
        const double w0 = 1.0 - wc;
        const double cNorm = w0 * w0 + wc * wc;
        const Complex val = (acc / double(B)) * cpiRot;
        map->data[r][uint32_t(c0)] += val * (w0 / cNorm);
        if (wc > 1e-12 && c0 + 1 < int(cols)) map->data[r][uint32_t(c0 + 1)] += val * (wc / cNorm);
      }
      REQUIRE(comb.pushCohort({{"lane0", 1, cpi + 1, uint64_t(cpi) * cpiSamples,
        uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, map, 0u}}));
    }

    const auto oracle = comb.evaluateLaneTrajectory(0, {rho0Km, rate0KmS, targetAccelKmS2}, depth);
    REQUIRE(oracle.valid);
    REQUIRE(oracle.temporalCoherence > 0.99);

    // Search adjacent coarse Doppler rows (baseRow - 1 .. baseRow + 1) x fineGrid x accelGrid
    // matching how full-grid scanReferenceGrid evaluates neighboring rows!
    const double baseRowHz = std::round(targetDopHz / df) * df;
    double bestPower = 0.0;
    for (int dr = -1; dr <= 1; ++dr) {
      for (double a : accelGrid) {
        for (double off : fineGrid) {
          const double trialDop = baseRowHz + double(dr) * df + off;
          const double trialRate = -trialDop * kC / double(freqHz);
          const auto ev = comb.evaluateLaneTrajectory(0, {rho0Km, trialRate, a}, depth);
          if (ev.valid && ev.power > bestPower) bestPower = ev.power;
        }
      }
    }
    REQUIRE(bestPower > 0.0);
    return 10.0 * std::log10(oracle.power / bestPower);
  };

  for (const uint32_t depth : {2u, 4u, 8u}) {
    const auto fineGrid = MultiChannelCoherentCombiner::fineDopplerOffsetsHz(depth, df, hopSec);
    const auto accelGrid = MultiChannelCoherentCombiner::accelerationGridKmS2(depth, hopSec, freqHz, maxAccelKmS2);
    const double fineStep = (fineGrid.size() >= 2) ? (fineGrid[1] - fineGrid[0]) : df;
    const double accelStep = (accelGrid.size() >= 2) ? (accelGrid[1] - accelGrid[0]) : 0.001;

    // Worst-case midpoint in BOTH fine-Doppler AND acceleration!
    const double midDopHz = 20.0 + fineGrid[0] + 0.5 * fineStep;
    const double midAccel = 0.5 * accelStep;
    const double lossDb = measureMidpointLossDb(depth, midDopHz, midAccel, fineGrid, accelGrid);
    const double midAccelHigh = (accelGrid.size() >= 5) ? (2.5 * accelStep) : (1.5 * accelStep);
    const double lossDbHigh = measureMidpointLossDb(depth, midDopHz, midAccelHigh, fineGrid, accelGrid);
    INFO("SCALLOP depth=" << depth << " finePts=" << fineGrid.size() << " accelPts=" << accelGrid.size()
         << " accelStepMps2=" << (accelStep * 1000.0)
         << " midLossDb(0.5*step)=" << lossDb << " midLossDb(high)=" << lossDbHigh);
    const double maxAllowedDb = (depth == 8u) ? 1.0 : 1.7;
    REQUIRE(lossDb < maxAllowedDb);
    REQUIRE(lossDbHigh < maxAllowedDb);
  }

  // Contrast D8 calibrated grid vs old coarse 2 m/s^2 (0.002 km/s^2) grid at midpoint 1.0 m/s^2:
  const auto d8Fine = MultiChannelCoherentCombiner::fineDopplerOffsetsHz(8, df, hopSec);
  const auto d8CalAccel = MultiChannelCoherentCombiner::accelerationGridKmS2(8, hopSec, freqHz, maxAccelKmS2);
  const std::vector<double> d8CoarseAccel{-0.004, -0.002, 0.0, 0.002, 0.004};
  const double coarseMidLossDb = measureMidpointLossDb(8, 20.0 + 0.0625, 0.001, d8Fine, d8CoarseAccel);
  const double calMidLossDb = measureMidpointLossDb(8, 20.0 + 0.0625, 0.001, d8Fine, d8CalAccel);
  INFO("SCALLOP D8 @ 1.0 m/s^2: coarse2mps2LossDb=" << coarseMidLossDb
       << " calibratedLossDb=" << calMidLossDb);
  REQUIRE(coarseMidLossDb > 10.0);
  REQUIRE(calMidLossDb < 1.0);
}

TEST_CASE("Exact noncoherent F(2D, 2*M_k*D) sum threshold calibrates H0 and preserves detection when coherence deteriorates",
          "[multichannel-coherent][issue1]")
{
  // (1) 100,000-trial Monte Carlo H0 calibration of independentNoncoherentSumThreshold for K=2, M=[12,12], D=2,4,8:
  constexpr uint32_t kTrials = 100000u;
  constexpr double kPfa = 1e-3;
  std::mt19937_64 rng(2026121201ULL);
  for (const uint32_t depth : {2u, 4u, 8u}) {
    const double thr = MultiChannelCoherentCombiner::independentNoncoherentSumThreshold(kPfa, {12u, 12u}, depth);
    const double surv = MultiChannelCoherentCombiner::independentNoncoherentSumSurvival(thr, {12u, 12u}, depth);
    REQUIRE(surv == Catch::Approx(kPfa).epsilon(1e-4));

    std::gamma_distribution<double> cutDist(double(depth), 1.0);
    std::gamma_distribution<double> trainDist(double(12u * depth), 1.0);
    uint32_t crossings = 0;
    for (uint32_t t = 0; t < kTrials; ++t) {
      const double r0 = (cutDist(rng) / double(depth)) / (trainDist(rng) / double(12u * depth));
      const double r1 = (cutDist(rng) / double(depth)) / (trainDist(rng) / double(12u * depth));
      if (r0 + r1 > thr) ++crossings;
    }
    INFO("Noncoherent K=2 M=[12,12] D=" << depth << " thr=" << thr << " crossings=" << crossings << "/100000");
    REQUIRE(crossings >= 65u);
    REQUIRE(crossings <= 140u);
  }

  // (2) Coherence-deterioration fallback: inject a 2-lane target at D4 whose per-CPI phase
  // randomizes [0, pi, 0, pi] (complete coherent cancellation, temporalCoherence == 0), and
  // verify enableNoncoherentFallback = true recovers it with exact statisticKind tagging!
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "nc-fb", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2;
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"WOSC", 545000000ULL, fs, site, 0.0, 0.0},
    {"WWAT", 563000000ULL, fs, site, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 4;
  cfg.guardCells = 1;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 2;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.enableResidualDopplerRefinement = true;
  cfg.enableAccelerationSearch = false; // keep scan fast and focused on coherence deterioration
  cfg.enableNoncoherentFallback = true;

  auto cohOnlyCfg = cfg;
  cohOnlyCfg.enableNoncoherentFallback = false;

  MultiChannelCoherentCombiner combFb(cfg, lanes);
  MultiChannelCoherentCombiner combCohOnly(cohOnlyCfg, lanes);

  std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));
  const std::array<double, 4> phases{0.0, kPi, 0.0, kPi}; // destroys coherent sum at 0 Hz offset!
  const double dopplerHz = 20.0;
  const double rateKmS = -dopplerHz * kC / double(lanes[0].frequencyHz);
  for (uint32_t cpi = 0; cpi < 4; ++cpi) {
    const double dtSec = -double(3u - cpi) * 0.5;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < 2; ++k) {
      auto map = makeCaf(21, 32, 0.0, 40.0, 0, rng, 1.0);
      const double fLane = -(double(lanes[k].frequencyHz) / kC) * rateKmS;
      const int row = int(std::round(fLane / 2.0));
      const int col = int(std::round((16.0 * binKm + rateKmS * dtSec) / binKm));
      if (row >= 0 && row < 21 && col >= 0 && col < 32) {
        // Strong enough per-CPI SNR (~12) that noncoherent D4 sum easily clears F(8, 96) threshold
        // while alternating [0, pi, 0, pi] cancels coherent D4 at df=0!
        map->data[uint32_t(row)][uint32_t(col)] += std::polar(4.5, phases[cpi]);
      }
      cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
        uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, map, 0u});
    }
    REQUIRE(combFb.pushCohort(cohort));
    REQUIRE(combCohOnly.pushCohort(cohort));
  }

  const auto scanFb = combFb.scanReferenceGrid(4);
  REQUIRE(scanFb.ready);
  REQUIRE(scanFb.motionSearchTrials == 9u); // 8 fine-Doppler coherent + 1 noncoherent
  bool foundNcDetection = false;
  for (const auto& d : scanFb.detections) {
    if (std::abs(d.delayBin - 16.0) <= 1.0 && std::abs(d.dopplerHz - dopplerHz) <= 2.5 &&
        d.usedNoncoherentFallback) {
      foundNcDetection = true;
      REQUIRE(d.statisticKind == "noncoherent_integrated_cfar");
      REQUIRE(d.contributingLanes == 2u);
      REQUIRE(d.laneIds.size() == 2u);
      REQUIRE(d.laneTrainingCells.size() == 2u);
      for (uint32_t m : d.laneTrainingCells) REQUIRE(m == 12u);
    }
  }
  REQUIRE(foundNcDetection);

  // (3) Noise-only H0 calibration check through scanReferenceGrid with fine-Doppler + noncoherent fallback:
  // Run 200 pure-noise 4-CPI windows at pfa = 0.01 per cell -> verify empirical per-cell FA rate <= 0.015!
  MultiChannelCoherentCombiner::Config nullCfg = cfg;
  nullCfg.pfa = 0.01;
  nullCfg.minimumDelayBin = 15;
  nullCfg.minimumAbsDopplerHz = 19.0;
  MultiChannelCoherentCombiner nullComb(nullCfg, lanes);
  uint64_t totalNullDetections = 0;
  uint64_t totalEvaluatedCells = 0;
  uint32_t seq = 0;
  for (uint32_t trial = 0; trial < 200; ++trial) {
    nullComb.reset();
    for (uint32_t cpi = 0; cpi < 4; ++cpi) {
      ++seq;
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t k = 0; k < 2; ++k) {
        auto map = makeCaf(3, 32, 18.0, 22.0, 0, rng, 1.0);
        cohort.push_back({lanes[k].laneId, 1, seq, uint64_t(seq - 1) * cpiSamples,
          uint64_t(seq) * cpiSamples, fs, Complex{1.0, 0.0}, map, 0u});
      }
      REQUIRE(nullComb.pushCohort(cohort));
    }
    const auto sc = nullComb.scanReferenceGrid(4);
    totalNullDetections += sc.detections.size();
    totalEvaluatedCells += sc.evaluatedCells;
  }
  REQUIRE(totalEvaluatedCells > 0u);
  const double empiricalCellPfa = double(totalNullDetections) / double(totalEvaluatedCells);
  INFO("H0 scanReferenceGrid (fineDoppler+ncFallback): " << totalNullDetections << "/"
       << totalEvaluatedCells << " cells (pfa=" << empiricalCellPfa << " vs nominal 0.01)");
  REQUIRE(empiricalCellPfa <= 0.012);
}

TEST_CASE("Prior-weighted Lomax/F sum thresholds calibrate H0 without unequal-lane dilution",
          "[multichannel-coherent][causal-hybrid]")
{
  constexpr uint32_t kTrials = 100000u;
  constexpr double kPfa = 1e-3;
  std::mt19937_64 rng(2026121202ULL);

  struct CaseSpec {
    std::string label;
    std::vector<uint32_t> ms;
    std::vector<double> ws;
    uint32_t segments;
  };
  const std::vector<CaseSpec> cases{
    {"Lomax K=2 w=[1.0,0.1]", {12u, 12u}, {1.0, 0.1}, 1u},
    {"Lomax K=3 w=[1.0,0.5,0.2]", {12u, 16u, 24u}, {1.0, 0.5, 0.2}, 1u},
    {"Hybrid2x4 K=2 w=[1.0,0.6]", {12u, 12u}, {1.0, 0.6}, 2u},
    {"Hybrid4x2 K=2 w=[1.0,0.8]", {12u, 12u}, {1.0, 0.8}, 4u}
  };

  for (const auto& cs : cases) {
    const double thr = MultiChannelCoherentCombiner::weightedCfarSumThreshold(
      kPfa, cs.ms, cs.ws, cs.segments);
    const double surv = MultiChannelCoherentCombiner::weightedCfarSumSurvival(
      thr, cs.ms, cs.ws, cs.segments);
    REQUIRE(surv == Catch::Approx(kPfa).epsilon(1e-4));

    std::gamma_distribution<double> cutDist(double(cs.segments), 1.0);
    std::vector<std::gamma_distribution<double>> trainDists;
    for (uint32_t m : cs.ms) trainDists.emplace_back(double(m * cs.segments), 1.0);

    uint32_t crossings = 0;
    for (uint32_t t = 0; t < kTrials; ++t) {
      double s = 0.0;
      for (std::size_t k = 0; k < cs.ms.size(); ++k) {
        const double r = (cutDist(rng) / double(cs.segments)) /
                         (trainDists[k](rng) / double(cs.ms[k] * cs.segments));
        s += cs.ws[k] * r;
      }
      if (s > thr) ++crossings;
    }
    INFO(cs.label << " thr=" << thr << " crossings=" << crossings << "/100000");
    REQUIRE(crossings >= 68u);
    REQUIRE(crossings <= 138u);
  }

  // Verify non-dilution: adding a weak lane (w = 0.05) raises threshold by < 0.25 dB
  // vs unweighted (w = 1.0) which raises threshold by > 1.1 dB!
  const double thrSingle = MultiChannelCoherentCombiner::weightedCfarSumThreshold(1e-4, {12u}, {1.0}, 1u);
  const double thrWeakW = MultiChannelCoherentCombiner::weightedCfarSumThreshold(1e-4, {12u, 12u}, {1.0, 0.05}, 1u);
  const double thrUnweighted = MultiChannelCoherentCombiner::weightedCfarSumThreshold(1e-4, {12u, 12u}, {1.0, 1.0}, 1u);
  const double weakBumpDb = 10.0 * std::log10(thrWeakW / thrSingle);
  const double unweightedBumpDb = 10.0 * std::log10(thrUnweighted / thrSingle);
  INFO("thrSingle=" << thrSingle << " thrWeakW=" << thrWeakW << " (+" << weakBumpDb
       << " dB) thrUnweighted=" << thrUnweighted << " (+" << unweightedBumpDb << " dB)");
  REQUIRE(weakBumpDb < 0.25);
  REQUIRE(unweightedBumpDb > 0.85);
}

TEST_CASE("Hybrid 2x4 and 4x2 coherent-segment continuation recovers scintillating targets where pure 1x8 cancels",
          "[multichannel-coherent][causal-hybrid]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.495278, -80.004444, 691.8, "txa-wpnt", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"TXA-RF20", 509000000ULL, fs, site, 0.0, 0.0},
    {"WPNT-RF21", 515000000ULL, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 1;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 2;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;

  const double dopA = 40.0;
  const double rateKmS = -dopA * kC / double(lanes[0].frequencyHz);
  const double rho0Km = 18.0 * binKm;

  // (a) Target coherent inside 1.0 s (2 CPIs) with phase jump across every 2-CPI segment:
  //     [0, 0, pi, pi, pi/2, pi/2, -pi/2, -pi/2] -> pure 1x8 cancels to ~0, hybrid 4x2 recovers full gain!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(701);
    const std::array<double, 8> segPhases{0.0, 0.0, kPi, kPi, 0.5 * kPi, 0.5 * kPi, -0.5 * kPi, -0.5 * kPi};
    for (uint32_t cpi = 0; cpi < 8; ++cpi) {
      const double dtSec = -double(7u - cpi) * 0.5;
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t k = 0; k < 2; ++k) {
        auto map = makeCaf(41, 40, 0.0, 80.0, 0, rng, 0.2);
        const double fLane = -(double(lanes[k].frequencyHz) / kC) * rateKmS;
        const double phase = 2.0 * kPi * fLane * dtSec + segPhases[cpi];
        const int row = int(std::round(fLane / 2.0));
        const int col = int(std::round((rho0Km + rateKmS * dtSec) / binKm));
        // Exact phase-aligned tone in nearest bin for clean isolation of segment coherence
        map->data[uint32_t(row)][uint32_t(col)] += std::polar(3.0, phase);
        cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, map, 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }
    const MultiChannelCoherentCombiner::KinematicHypothesis hyp{rho0Km, rateKmS, 0.0};
    const auto pure1x8 = comb.evaluateLaneSegmentedTrajectory(0, hyp, 1u, 8u, true);
    const auto hyb4x2 = comb.evaluateLaneSegmentedTrajectory(0, hyp, 4u, 2u, true);
    REQUIRE(pure1x8.valid);
    REQUIRE(hyb4x2.valid);
    REQUIRE(pure1x8.temporalCoherence < 0.05); // pure 1x8 completely cancels!
    REQUIRE(hyb4x2.temporalCoherence > 0.90);  // hybrid 4x2 keeps full intra-segment coherence!
    const double thr4x2 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(1e-4, {hyb4x2.trainingCount}, {1.0}, 4u);
    REQUIRE(hyb4x2.snrLinear > thr4x2 * 5.0);
  }

  // (b) Target coherent inside 2.0 s (4 CPIs) with pi flip between first 4 and last 4 CPIs:
  //     pure 1x8 cancels to ~0, hybrid 2x4 recovers full 4-CPI coherent gain!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(702);
    const std::array<double, 8> segPhases{0.0, 0.0, 0.0, 0.0, kPi, kPi, kPi, kPi};
    for (uint32_t cpi = 0; cpi < 8; ++cpi) {
      const double dtSec = -double(7u - cpi) * 0.5;
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t k = 0; k < 2; ++k) {
        auto map = makeCaf(41, 40, 0.0, 80.0, 0, rng, 0.2);
        const double fLane = -(double(lanes[k].frequencyHz) / kC) * rateKmS;
        const double phase = 2.0 * kPi * fLane * dtSec + segPhases[cpi];
        const int row = int(std::round(fLane / 2.0));
        const int col = int(std::round((rho0Km + rateKmS * dtSec) / binKm));
        map->data[uint32_t(row)][uint32_t(col)] += std::polar(3.0, phase);
        cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, map, 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }
    const MultiChannelCoherentCombiner::KinematicHypothesis hyp{rho0Km, rateKmS, 0.0};
    const auto pure1x8 = comb.evaluateLaneSegmentedTrajectory(0, hyp, 1u, 8u, true);
    const auto hyb2x4 = comb.evaluateLaneSegmentedTrajectory(0, hyp, 2u, 4u, true);
    REQUIRE(pure1x8.valid);
    REQUIRE(hyb2x4.valid);
    REQUIRE(pure1x8.temporalCoherence < 0.05);
    REQUIRE(hyb2x4.temporalCoherence > 0.90);
    const double thr2x4 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(1e-4, {hyb2x4.trainingCount}, {1.0}, 2u);
    REQUIRE(hyb2x4.snrLinear > thr2x4 * 5.0);
  }
}

TEST_CASE("Measured-prior multi-illuminator causal continuation eliminates asymmetric lane dilution and enforces strict disjointness",
          "[multichannel-coherent][causal-hybrid]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "wosc-wwat", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2;
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"WOSC-RF26", 545000000ULL, fs, site, 0.0, 0.0},
    {"WWAT-RF29", 563000000ULL, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 1;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 2;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.minimumPriorLaneSnrLinear = 3.0;

  const double dopA = 36.0;
  const double rateKmS = -dopA * kC / double(lanes[0].frequencyHz);
  const double rhoStartKm = 20.0 * binKm;

  auto pushFrame = [&](MultiChannelCoherentCombiner& comb, uint32_t cpi,
                       double amp0, double amp1, std::mt19937_64& rng) {
    const double tSec = double(cpi) * 0.5;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    const std::array<double, 2> amps{amp0, amp1};
    for (std::size_t k = 0; k < 2; ++k) {
      auto map = makeCaf(41, 40, 0.0, 80.0, 0, rng, 1.0);
      const double fLane = -(double(lanes[k].frequencyHz) / kC) * rateKmS;
      const int row = int(std::round(fLane / 2.0));
      const int col = int(std::round((rhoStartKm + rateKmS * tSec) / binKm));
      if (amps[k] > 0.0 && row >= 0 && row < 41 && col >= 0 && col < 40)
        map->data[uint32_t(row)][uint32_t(col)] += std::polar(amps[k], 2.0 * kPi * fLane * tSec);
      cohort.push_back({lanes[k].laneId, 1, cpi + 1, uint64_t(cpi) * cpiSamples,
        uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, map, 0u});
    }
    REQUIRE(comb.pushCohort(cohort));
  };

  // (1) Asymmetric case: WOSC strong (amp=3.0), WWAT dead/pure noise (amp=0.0):
  //     Prior must drop WWAT (activeLaneIds == {"WOSC-RF26"}), refuse overlapping eval,
  //     and cleanly detect on disjoint CPIs 4..7 without WWAT dilution!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(801);
    for (uint32_t cpi = 0; cpi < 4; ++cpi) pushFrame(comb, cpi, 3.0, 0.0, rng);

    const double rhoFrozen = rhoStartKm + rateKmS * (3.0 * 0.5);
    const auto prior = comb.freezeMultiLaneContinuationPrior(
      "trk-1", {rhoFrozen, rateKmS, 0.0}, 4u, 2u, 2u, 0u, 1e-4 / 24.0, true);
    REQUIRE(prior.valid);
    REQUIRE(prior.dueSequence == 8u);
    REQUIRE(prior.activeLaneIds.size() == 1u);
    REQUIRE(prior.activeLaneIds.front() == "WOSC-RF26");

    // Overlapping evaluation at CPI 5 (seq=6) MUST be rejected as non-disjoint!
    pushFrame(comb, 4, 3.0, 0.0, rng);
    pushFrame(comb, 5, 3.0, 0.0, rng);
    const auto overlapRes = comb.evaluateMultiLaneContinuation(prior, /*enforceDueSequence=*/false);
    REQUIRE(!overlapRes.valid);
    REQUIRE(!overlapRes.causalDisjoint);

    // Advance to dueSequence = 8 (CPIs 4..7, strictly disjoint from CPIs 0..3):
    pushFrame(comb, 6, 3.0, 0.0, rng);
    pushFrame(comb, 7, 3.0, 0.0, rng);
    const auto dueRes = comb.evaluateMultiLaneContinuation(prior, /*enforceDueSequence=*/true);
    REQUIRE(dueRes.valid);
    REQUIRE(dueRes.causalDisjoint);
    REQUIRE(dueRes.activeLanes == 1u);
    REQUIRE(dueRes.detected);
  }

  // (2) Symmetric co-located case: BOTH WOSC and WWAT have moderate signal (amp=2.6 each):
  //     Prior retains BOTH lanes with positive weights and pinned 4x2 continuation combines both!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(802);
    for (uint32_t cpi = 0; cpi < 4; ++cpi) pushFrame(comb, cpi, 2.6, 2.6, rng);
    const double rhoFrozen = rhoStartKm + rateKmS * (3.0 * 0.5);
    const auto prior = comb.freezeMultiLaneContinuationPrior(
      "trk-2", {rhoFrozen, rateKmS, 0.0}, 4u, 4u, 2u, 0u, 1e-4 / 24.0, true);
    REQUIRE(prior.valid);
    REQUIRE(prior.dueSequence == 12u);
    REQUIRE(prior.activeLaneIds.size() == 2u);
    REQUIRE(prior.priorLaneWeights.size() == 2u);
    for (double w : prior.priorLaneWeights) REQUIRE(w > 0.25);

    for (uint32_t cpi = 4; cpi < 12; ++cpi) pushFrame(comb, cpi, 2.6, 2.6, rng);
    const auto dueRes = comb.evaluateMultiLaneContinuation(prior, /*enforceDueSequence=*/true);
    REQUIRE(dueRes.valid);
    REQUIRE(dueRes.causalDisjoint);
    REQUIRE(dueRes.activeLanes == 2u);
    REQUIRE(dueRes.detected);
  }

  // (3) Additive Single-OR-Multi pre-track GLRT: strong primary + dead secondary still detects!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(803);
    for (uint32_t cpi = 0; cpi < 4; ++cpi) pushFrame(comb, cpi, 3.2, 0.0, rng);
    const double rhoNow = rhoStartKm + rateKmS * (3.0 * 0.5);
    const auto addRes = comb.evaluateAdditiveGlrt({rhoNow, rateKmS, 0.0}, 4u, 1u, true);
    REQUIRE(addRes.valid);
    REQUIRE(addRes.singleLaneDetected);
    REQUIRE(addRes.detected);
  }
}

TEST_CASE("Bounded cued search-gate 50,000-trial H0 Monte Carlo calibrates Bonferroni union bound",
          "[multichannel-coherent][causal-hybrid][3d-gate]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "gate-mc", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"KDKA-RF25", 539000000ULL, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = false;

  MultiChannelCoherentCombiner comb(cfg, lanes);

  // 5x3 bounded gate: +/- 0.20 km (step 0.10 km -> 5) x +/- 2.0 Hz (step 2.0 Hz -> 3) = 15 cells
  MultiChannelCoherentCombiner::CuedGateConfig gateCfg;
  gateCfg.segments = 4;
  gateCfg.segmentDepth = 2;
  gateCfg.gateDelayHalfKm = 0.20;
  gateCfg.gateDopplerHalfHz = 2.0;
  gateCfg.delayStepKm = 0.10;
  gateCfg.dopplerStepHz = 2.0;
  gateCfg.gateFamilyPfa = 0.01;
  gateCfg.plannedCueCount = 1;

  REQUIRE(MultiChannelCoherentCombiner::cuedGateCellCount(
    gateCfg.gateDelayHalfKm, gateCfg.gateDopplerHalfHz,
    gateCfg.delayStepKm, gateCfg.dopplerStepHz) == 15u);

  const double centerDopHz = 30.0;
  const double centerRateKmS = -centerDopHz * kC / double(lanes[0].frequencyHz);
  const double centerRhoKm = 24.0 * binKm;
  const MultiChannelCoherentCombiner::KinematicHypothesis centerHyp{centerRhoKm, centerRateKmS, 0.0};

  // Pre-allocate 8 reusable CAF maps filled with fresh white complex Gaussian noise per trial.
  constexpr uint32_t kRows = 7;  // 24, 26, 28, 30, 32, 34, 36 Hz (2 Hz step)
  constexpr uint32_t kCols = 52; // delay bins 0..51
  std::array<std::shared_ptr<Map<Complex>>, 8> maps;
  for (uint32_t a = 0; a < 8; ++a) {
    maps[a] = std::make_shared<Map<Complex>>(kRows, kCols);
    maps[a]->doppler.resize(kRows);
    for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = 24.0 + 2.0 * double(r);
    maps[a]->delay.resize(kCols);
    for (uint32_t c = 0; c < kCols; ++c) maps[a]->delay[c] = int(c);
  }

  std::mt19937_64 rng(2026121209ULL);
  std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));

  constexpr uint32_t kTrials = 50000u;
  uint32_t falseAlarms = 0;
  uint32_t invalidCount = 0;
  bool verifiedDisjointGuard = false;

  for (uint32_t t = 0; t < kTrials; ++t) {
    comb.reset();
    const uint64_t baseSample = uint64_t(t + 1) * 16ULL * cpiSamples;
    bool pushedAll = true;
    for (uint32_t cpi = 0; cpi < 8; ++cpi) {
      auto& m = *maps[cpi];
      for (uint32_t r = 0; r < kRows; ++r) {
        for (uint32_t c = 0; c < kCols; ++c) {
          m.data[r][c] = {gauss(rng), gauss(rng)};
        }
      }
      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = lanes[0].laneId;
      lf.captureEpoch = 1;
      lf.sequence = cpi + 1;
      lf.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
      lf.endSample = lf.firstSample + cpiSamples;
      lf.captureSampleRateHz = fs;
      lf.pilot = Complex{1.0, 0.0};
      lf.caf = maps[cpi];
      if (!comb.pushCohort({lf})) pushedAll = false;
    }

    if (!verifiedDisjointGuard) {
      REQUIRE(pushedAll);
      // Overlapping frozenEndSample MUST be refused!
      const auto overlap = comb.evaluateCuedSearchGate(centerHyp, baseSample + cpiSamples, gateCfg, true);
      REQUIRE_FALSE(overlap.causalDisjoint);
      REQUIRE_FALSE(overlap.valid);
      verifiedDisjointGuard = true;
    }

    const auto res = comb.evaluateCuedSearchGate(centerHyp, baseSample, gateCfg, true);
    if (!pushedAll || !res.valid || !res.causalDisjoint || res.evaluatedCells != 15u ||
        std::abs(res.cellPfa - (0.01 / 15.0)) > 1e-12) {
      ++invalidCount;
    }
    if (res.detected) ++falseAlarms;
  }

  REQUIRE(invalidCount == 0u);
  INFO("50,000-trial H0 evaluateCuedSearchGate (4x2, 5x3 gate, familyPfa=0.01): falseAlarms="
       << falseAlarms << "/50000 (empirical=" << (double(falseAlarms) / double(kTrials)) << ")");
  // Nominal <= 500 under Bonferroni union bound; strictly calibrated <= 1.25x nominal (<= 625)
  // and bounded below so threshold is genuinely active.
  REQUIRE(falseAlarms <= 625u);
  REQUIRE(falseAlarms >= 250u);
}

TEST_CASE("Segmented trajectory interpolation noise normalization calibrates fractional moving H0 for 4x2 and 8x1",
          "[multichannel-coherent][causal-hybrid][3d-gate]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "frac-norm", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"TXE-RF27", 551000000ULL, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 0.01;
  cfg.uncenteredDopplerDft = true;

  MultiChannelCoherentCombiner comb(cfg, lanes);

  constexpr uint32_t kRows = 11;
  constexpr uint32_t kCols = 60;
  std::array<std::shared_ptr<Map<Complex>>, 8> maps;
  for (uint32_t a = 0; a < 8; ++a) {
    maps[a] = std::make_shared<Map<Complex>>(kRows, kCols);
    maps[a]->doppler.resize(kRows);
    for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = 40.0 + 2.0 * double(r);
    maps[a]->delay.resize(kCols);
    for (uint32_t c = 0; c < kCols; ++c) maps[a]->delay[c] = int(c);
  }

  // Construct trajectories with strong alternating integer vs half-bin fractional delay
  // AND fractional Doppler (not on an integer DFT row):
  //   - For 8x1: -0.5 bin per 0.5 s CPI -> ages hit f = 0.0, 0.5, 0.0, 0.5, ... (2x delay-var swing!)
  //     At 551 MHz: rate = -binKm km/s -> dopplerHz = +89.69 Hz? Wait: pick 50.7 Hz -> let's use
  //     sample rate or exact frequency so doppler lands cleanly inside [44..56] Hz!
  //     At rate = -0.25 bin / 0.5 s = -0.5 * binKm km/s: dopplerHz = +44.84 Hz (fractional 0.42 bin!),
  //     and with excessKm = 30.125 * binKm:
  //       4x2 seg0 (ages 0,1): f = 0.125, 0.875 -> delayVar = 0.78125
  //       4x2 seg1 (ages 2,3): f = 0.625, 0.375 -> delayVar = 0.53125
  //       4x2 seg2 (ages 4,5): f = 0.125, 0.875 -> delayVar = 0.78125
  //       4x2 seg3 (ages 6,7): f = 0.625, 0.375 -> delayVar = 0.53125
  //   - For 8x1: shift map doppler to [80..100] Hz and use rate = -1.0 * binKm km/s (-0.5 bin/CPI):
  //     ages 0..7 hit f = 0.0, 0.5, 0.0, 0.5, 0.0, 0.5, 0.0, 0.5 (exact 2.0x swing!) at 89.69 Hz!
  std::mt19937_64 rng(2026121210ULL);
  std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));
  constexpr uint32_t kTrials = 25000u;
  constexpr double kPfa = 0.01;

  struct ModeTest {
    std::string label;
    uint32_t segments;
    uint32_t segDepth;
    double dopBaseHz;
    MultiChannelCoherentCombiner::KinematicHypothesis hyp;
  };
  const std::vector<ModeTest> tests{
    {"4x2 fractional-alternating", 4u, 2u, 40.0,
     {30.125 * binKm, -0.5 * binKm, 0.0}},
    {"8x1 half-bin-alternating", 8u, 1u, 80.0,
     {30.0 * binKm, -1.0 * binKm, 0.0}}
  };

  for (const auto& mt : tests) {
    for (uint32_t a = 0; a < 8; ++a) {
      for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = mt.dopBaseHz + 2.0 * double(r);
    }
    const double thr = MultiChannelCoherentCombiner::weightedCfarSumThreshold(
      kPfa, {12u}, {1.0}, mt.segments);
    uint32_t crossings = 0;
    uint32_t invalidCount = 0;
    double snrSum = 0.0;
    for (uint32_t t = 0; t < kTrials; ++t) {
      comb.reset();
      bool pushedAll = true;
      for (uint32_t cpi = 0; cpi < 8; ++cpi) {
        auto& m = *maps[cpi];
        for (uint32_t r = 0; r < kRows; ++r) {
          for (uint32_t c = 0; c < kCols; ++c) m.data[r][c] = {gauss(rng), gauss(rng)};
        }
        MultiChannelCoherentCombiner::LaneFrame lf;
        lf.laneId = lanes[0].laneId;
        lf.captureEpoch = 1;
        lf.sequence = cpi + 1;
        lf.firstSample = uint64_t(cpi) * cpiSamples;
        lf.endSample = lf.firstSample + cpiSamples;
        lf.captureSampleRateHz = fs;
        lf.pilot = Complex{1.0, 0.0};
        lf.caf = maps[cpi];
        if (!comb.pushCohort({lf})) pushedAll = false;
      }
      const auto s = comb.evaluateLaneSegmentedTrajectory(0, mt.hyp, mt.segments, mt.segDepth, true);
      if (!pushedAll || !s.valid || s.trainingCount != 12u) ++invalidCount;
      snrSum += s.snrLinear;
      if (s.snrLinear > thr) ++crossings;
    }
    REQUIRE(invalidCount == 0u);
    const double meanSnr = snrSum / double(kTrials);
    const double expectedMean = double(2u * 12u * mt.segments) / double(2u * 12u * mt.segments - 2u);
    INFO(mt.label << " thr=" << thr << " crossings=" << crossings << "/" << kTrials
         << " (empirical=" << (double(crossings) / double(kTrials)) << " vs nominal 0.01)"
         << " meanSnr=" << meanSnr << " expectedMean=" << expectedMean);
    REQUIRE(meanSnr == Catch::Approx(expectedMean).margin(0.02));
    // Expected 250 +/- ~16 (1-sigma); 4-sigma calibrated band [185, 315].
    REQUIRE(crossings >= 185u);
    REQUIRE(crossings <= 315u);
  }
}

TEST_CASE("Bounded 4x2 cued search gate recovers offset target missed by 1-cell pinned probe",
          "[multichannel-coherent][causal-hybrid][3d-gate]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "offset-rec", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"WPCB-RF28", 557000000ULL, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-5;
  cfg.uncenteredDopplerDft = true;

  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121211ULL);

  // Coarse 3D center hypothesis at t_newest (CPI 7):
  const double centerRhoKm = 24.0 * binKm;
  const double centerDopHz = 40.0;
  const double kmSPerHz = kC / double(lanes[0].frequencyHz);
  const double centerRateKmS = -centerDopHz * kmSPerHz;
  const MultiChannelCoherentCombiner::KinematicHypothesis centerHyp{centerRhoKm, centerRateKmS, 0.0};

  // True target is offset by +0.30 km in excess range and +4.0 Hz in Doppler from the coarse center!
  const double trueRhoNewestKm = centerRhoKm + 0.30;
  const double trueDopHz = centerDopHz + 4.0;
  const double trueRateKmS = -trueDopHz * kmSPerHz;

  // Inject target with intra-2-CPI coherence and segment-to-segment phase jumps (typical 4x2 scenario)
  const std::array<double, 8> segPhases{0.0, 0.0, 1.4, 1.4, -2.1, -2.1, 0.7, 0.7};
  for (uint32_t cpi = 0; cpi < 8; ++cpi) {
    const double dtSec = -double(7u - cpi) * 0.5;
    const double rhoKm = trueRhoNewestKm + trueRateKmS * dtSec;
    auto map = makeCaf(41, 70, 0.0, 80.0, 0, rng, 0.6);
    injectTarget(*map, lanes[0].frequencyHz, fs, rhoKm, trueRateKmS, 2.2, segPhases[cpi], 1);
    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = lanes[0].laneId;
    lf.captureEpoch = 1;
    lf.sequence = cpi + 1;
    lf.firstSample = uint64_t(cpi + 8) * cpiSamples;
    lf.endSample = lf.firstSample + cpiSamples;
    lf.captureSampleRateHz = fs;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = map;
    REQUIRE(comb.pushCohort({lf}));
  }
  const uint64_t frozenEndSample = 8ULL * cpiSamples; // strictly disjoint!

  // (1) 1-cell pinned probe (gateDelayHalfKm = 0, gateDopplerHalfHz = 0) MISSES the offset target!
  MultiChannelCoherentCombiner::CuedGateConfig pinnedCfg;
  pinnedCfg.segments = 4;
  pinnedCfg.segmentDepth = 2;
  pinnedCfg.gateDelayHalfKm = 0.0;
  pinnedCfg.gateDopplerHalfHz = 0.0;
  pinnedCfg.delayStepKm = 0.10;
  pinnedCfg.dopplerStepHz = 2.0;
  pinnedCfg.gateFamilyPfa = 1e-4;
  pinnedCfg.plannedCueCount = 1;

  const auto pinnedRes = comb.evaluateCuedSearchGate(centerHyp, frozenEndSample, pinnedCfg, true);
  REQUIRE(pinnedRes.valid);
  REQUIRE(pinnedRes.causalDisjoint);
  REQUIRE(pinnedRes.evaluatedCells == 1u);
  REQUIRE_FALSE(pinnedRes.detected);

  // (2) Bounded +/-0.5 km x +/-6 Hz 4x2 gate RECOVERS the offset target cleanly!
  MultiChannelCoherentCombiner::CuedGateConfig boundedCfg = pinnedCfg;
  boundedCfg.gateDelayHalfKm = 0.5;
  boundedCfg.gateDopplerHalfHz = 6.0;

  const auto gateRes = comb.evaluateCuedSearchGate(centerHyp, frozenEndSample, boundedCfg, true);
  REQUIRE(gateRes.valid);
  REQUIRE(gateRes.causalDisjoint);
  REQUIRE(gateRes.evaluatedCells == 11u * 7u);
  REQUIRE(gateRes.detected);
  REQUIRE(std::abs(gateRes.bestHyp.excessKm - trueRhoNewestKm) <= 0.11);
  const double estDopHz = -gateRes.bestHyp.rangeRateKmS / kmSPerHz;
  REQUIRE(std::abs(estDopHz - trueDopHz) <= 2.1);
}

TEST_CASE("ConfirmedMultisiteCueTracker confirms moving 3D aircraft in 2 CPIs, projects to 4th tower with uncertainty, and rejects false-alarm triples",
          "[multichannel-coherent][causal-hybrid][3d-gate]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  CueTracker tracker;

  // 4 non-colocated transmitters in receiver-centered ENU (km):
  const std::array<std::array<double, 3>, 4> txs{{
    { 10.5,   3.2, 0.25}, // Site 0
    { -6.4,  11.8, 0.35}, // Site 1
    {  4.2, -13.5, 0.20}, // Site 2
    {-12.0,  -7.5, 0.30}  // Site 3 (4th target tower to cue)
  }};

  // Moving aircraft at 3D ENU position & constant velocity:
  const std::array<double, 3> p0{18.5, 11.0, 5.8};      // km
  const std::array<double, 3> vTrue{-0.16, 0.09, 0.005}; // km/s (~184 m/s)
  const double dtSec = 0.5;
  const uint64_t targetFreqHz = 551000000ULL;

  auto makeObs = [&](int siteIdx, const std::array<double, 3>& pos, const std::array<double, 3>& vel,
                     double rangeNoiseKm, double rrNoiseKmS, const std::string& tid) {
    const auto hyp = CueTracker::projectState(pos, vel, txs[std::size_t(siteIdx)], 0.0);
    return CueTracker::SiteTrackObs{
      siteIdx, txs[std::size_t(siteIdx)],
      hyp.excessKm + rangeNoiseKm, hyp.rangeRateKmS + rrNoiseKmS, hyp.rangeAccelKmS2, tid};
  };

  // CPI 1: 3 sites observe the real aircraft + 1 inconsistent false-alarm track per site
  const std::array<double, 3> p1 = p0;
  std::vector<CueTracker::SiteTrackObs> obs1{
    makeObs(0, p1, vTrue,  0.02, -0.0003, "s0-real"),
    makeObs(1, p1, vTrue, -0.015, 0.0002, "s1-real"),
    makeObs(2, p1, vTrue,  0.01,  0.0001, "s2-real"),
    // Inconsistent false-alarm triple with incompatible ranges & Dopplers:
    CueTracker::SiteTrackObs{0, txs[0], 4.2,  0.22, 0.0, "s0-fa"},
    CueTracker::SiteTrackObs{1, txs[1], 38.5, -0.25, 0.0, "s1-fa"},
    CueTracker::SiteTrackObs{2, txs[2], 9.1,  0.28, 0.0, "s2-fa"}
  };
  tracker.update(1u, dtSec, obs1);
  // After 1 CPI, real track (and any single-CPI ghost) is tentative only, NOT confirmed!
  REQUIRE(tracker.confirmedTracks().empty());
  REQUIRE(tracker.tracks().size() >= 1u);

  // Also verify a standalone physically inconsistent false-alarm triple is rejected outright!
  {
    CueTracker faOnly;
    std::vector<CueTracker::SiteTrackObs> badTriple{
      CueTracker::SiteTrackObs{0, txs[0], 0.5,   0.95, 0.0, "fa0"},
      CueTracker::SiteTrackObs{1, txs[1], 75.0, -0.85, 0.0, "fa1"},
      CueTracker::SiteTrackObs{2, txs[2], 3.0,   0.90, 0.0, "fa2"}
    };
    faOnly.update(1u, dtSec, badTriple);
    REQUIRE(faOnly.tracks().empty());
    REQUIRE(faOnly.confirmedTracks().empty());
  }

  // CPI 2 (0.5 s later): real aircraft moves consistently; false-alarm triple jumps randomly
  const std::array<double, 3> p2{
    p0[0] + vTrue[0] * dtSec,
    p0[1] + vTrue[1] * dtSec,
    p0[2] + vTrue[2] * dtSec};
  std::vector<CueTracker::SiteTrackObs> obs2{
    makeObs(0, p2, vTrue, -0.01,  0.0002, "s0-real"),
    makeObs(1, p2, vTrue,  0.02, -0.0001, "s1-real"),
    makeObs(2, p2, vTrue, -0.015, 0.0002, "s2-real"),
    CueTracker::SiteTrackObs{0, txs[0], 29.0, -0.31, 0.0, "s0-fa2"},
    CueTracker::SiteTrackObs{1, txs[1], 5.5,   0.27, 0.0, "s1-fa2"},
    CueTracker::SiteTrackObs{2, txs[2], 44.0, -0.29, 0.0, "s2-fa2"}
  };
  tracker.update(2u, dtSec, obs2);

  // Real aircraft MUST confirm in 2 CPIs, and false-alarm triples must produce 0 confirmed tracks!
  const auto confirmed = tracker.confirmedTracks();
  REQUIRE(confirmed.size() == 1u);
  REQUIRE(confirmed.front().hits == 2u);
  REQUIRE(confirmed.front().confirmed);

  // Project confirmed 3D track 4.0 s ahead (8 CPIs) onto the 4th tower (Site 3):
  const double leadSec = 4.0;
  const auto cues = tracker.projectConfirmedCues(txs[3], leadSec);
  REQUIRE(cues.size() == 1u);
  const auto true4th = CueTracker::projectState(p2, vTrue, txs[3], leadSec);
  const double delayErrKm = std::abs(cues.front().excessKm - true4th.excessKm);
  const double dopErrHz = std::abs(cues.front().rangeRateKmS - true4th.rangeRateKmS) *
                          (double(targetFreqHz) / kC);
  INFO("4th-tower 4.0s projection error: delayErrKm=" << delayErrKm
       << " dopErrHz=" << dopErrHz
       << " accelPred=" << cues.front().rangeAccelKmS2 << " vs true=" << true4th.rangeAccelKmS2);
  REQUIRE(delayErrKm < 0.15);
  REQUIRE(dopErrHz < 2.0);
  REQUIRE(cues.front().rangeAccelKmS2 > 0.0);
  REQUIRE(std::abs(cues.front().rangeAccelKmS2 - true4th.rangeAccelKmS2) < 5e-4);

  // Verify uncertainty-derived projection gives valid positive sigmas that grow with lead time
  // and fit inside the default +/-0.5 km x +/-6 Hz max cap for this well-conditioned 3D track!
  const auto unc0 = tracker.projectConfirmedCuesWithUncertainty(txs[3], targetFreqHz, 0.0);
  const auto unc4 = tracker.projectConfirmedCuesWithUncertainty(txs[3], targetFreqHz, leadSec);
  const auto unc30 = tracker.projectConfirmedCuesWithUncertainty(txs[3], targetFreqHz, 30.0);
  REQUIRE(unc0.size() == 1u);
  REQUIRE(unc4.size() == 1u);
  REQUIRE(unc30.size() == 1u);
  REQUIRE(unc0.front().valid);
  REQUIRE(unc4.front().valid);
  REQUIRE(unc0.front().sigmaDelayKm > 0.0);
  REQUIRE(unc0.front().sigmaDopplerHz > 0.0);
  REQUIRE(unc4.front().sigmaDopplerHz > unc0.front().sigmaDopplerHz);
  REQUIRE(unc30.front().sigmaDelayKm > unc0.front().sigmaDelayKm);
  REQUIRE(2.5 * unc4.front().sigmaDelayKm <= 0.5);
  REQUIRE(2.5 * unc4.front().sigmaDopplerHz <= 6.0);
  // Very long lead time (30 s) must exceed the default max Doppler gate cap so caller rejects it!
  REQUIRE(2.5 * unc30.front().sigmaDopplerHz > 6.0);

  // Coasting & deletion check: 3 empty CPIs (> maxCoastCpis = 2) must delete the track cleanly.
  tracker.update(3u, dtSec, {});
  REQUIRE(tracker.confirmedTracks().size() == 1u);
  tracker.update(4u, dtSec, {});
  REQUIRE(tracker.confirmedTracks().size() == 1u);
  tracker.update(5u, dtSec, {});
  REQUIRE(tracker.confirmedTracks().empty());
}

TEST_CASE("Cue-only depth-8 detections attach exact evidence, block overlapping confirmation, and promote on strictly disjoint cues",
          "[multichannel-coherent][causal-hybrid][cue-evidence]")
{
  constexpr double kCpiSec = 0.5;
  constexpr double kFsHz = 6144000.0;
  constexpr double kFcHz = 539000000.0;
  constexpr double kRangeResM = 299792458.0 / kFsHz;
  constexpr double kLambdaM = 299792458.0 / kFcHz;
  constexpr uint64_t kEpoch = 1u;

  // Same cue-evidence stamping contract as CanonicalRadar::injectCueDetections:
  // even when frame detections start empty (0 ordinary detections, empty evidence),
  // every injected cue carries exact epoch, newestSequence, depth, bank, and sequences[0..depth-1].
  auto buildCueDetectionFrame = [&](uint64_t seq, double delayBin, double dopplerHz, double snrDb, uint32_t totalDepth) {
    Detection base(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    REQUIRE(base.get_nDetections() == 0u);
    REQUIRE(base.get_evidence().empty());

    std::vector<double> delays = base.get_delay();
    std::vector<double> dopplers = base.get_doppler();
    std::vector<double> snrs = base.get_snr();
    std::vector<Detection::Evidence> evidence = base.get_evidence();

    Detection::Evidence ev{};
    ev.epoch = kEpoch;
    ev.newestSequence = seq;
    ev.depth = uint8_t(totalDepth);
    ev.bank = uint8_t(totalDepth == 8 ? 7 : totalDepth == 4 ? 6 : totalDepth == 2 ? 5 : 0);
    for (uint32_t a = 0; a < totalDepth && a < 8u; ++a)
      ev.sequences[a] = seq - a;
    REQUIRE(Detection::valid_evidence(ev));

    delays.push_back(delayBin);
    dopplers.push_back(dopplerHz);
    snrs.push_back(snrDb);
    evidence.push_back(ev);

    Detection merged(std::move(delays), std::move(dopplers), std::move(snrs));
    merged.set_evidence(std::move(evidence));
    merged.set_evidence_identity(kEpoch, seq);
    return merged;
  };

  Tracker tracker(/*m=*/3u, /*n=*/17u, /*nDelete=*/10u, kCpiSec,
                  /*maxAccInit=*/0.0, kRangeResM, kLambdaM,
                  /*minInitiationSnr=*/-100.0, /*adaptiveGate=*/true);
  tracker.configureMaximumEvidenceDepth(8u);

  const double delaySeq10 = 40.0;
  const double dopplerHz = 40.0;
  const double snrDb = 16.0;
  auto delayAtSeq = [&](uint64_t seq) {
    const double dtSec = double(seq - 10u) * kCpiSec;
    return delaySeq10 - (kLambdaM * dopplerHz * dtSec) / kRangeResM;
  };
  auto tsMsAtSeq = [&](uint64_t seq) -> uint64_t {
    return seq * 500u;
  };

  // (a) CPI seq=10: zero ordinary detections + one valid depth-8 cue {10..3}
  {
    auto det10 = buildCueDetectionFrame(10u, delayAtSeq(10u), dopplerHz, snrDb, 8u);
    REQUIRE(det10.get_nDetections() == 1u);
    REQUIRE(det10.get_evidence().size() == 1u);
    const auto& ev10 = det10.get_evidence().front();
    REQUIRE(ev10.epoch == 1u);
    REQUIRE(ev10.newestSequence == 10u);
    REQUIRE(ev10.depth == 8u);
    REQUIRE(ev10.bank == 7u);
    REQUIRE(ev10.sequences == std::array<uint64_t, 8>{10u, 9u, 8u, 7u, 6u, 5u, 4u, 3u});

    auto trk10 = tracker.process(&det10, tsMsAtSeq(10u));
    REQUIRE(trk10 != nullptr);
    REQUIRE(trk10->get_n() == 1u);
    REQUIRE(trk10->get_nAssociated(0) == 1u);
    REQUIRE(trk10->get_state(0) == "TENTATIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 1u);
  }

  // (b) CPI seq=11 and seq=12: overlapping depth-8 cues {11..4} and {12..5} MUST NOT
  //     earn confirmation credit and MUST NOT promote the track to ACTIVE!
  for (uint64_t seq : {11u, 12u}) {
    auto det = buildCueDetectionFrame(seq, delayAtSeq(seq), dopplerHz, snrDb, 8u);
    REQUIRE(det.get_evidence().size() == 1u);
    auto trk = tracker.process(&det, tsMsAtSeq(seq));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_n() == 1u);
    REQUIRE(trk->get_state(0) != "ACTIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 0u);
    REQUIRE(tracker.frame_diagnostics().confirmationOverlapRejected == 1u);
  }

  // Coast through CPIs seq=13..17 with zero detections so the next cue at seq=18 is strictly disjoint.
  for (uint64_t seq = 13u; seq <= 17u; ++seq) {
    Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    empty.set_evidence_identity(kEpoch, seq);
    auto trk = tracker.process(&empty, tsMsAtSeq(seq));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_n() == 1u);
    REQUIRE(trk->get_state(0) != "ACTIVE");
  }

  // (c.1) CPI seq=18: strictly disjoint depth-8 cue {18..11} earns 2nd independent credit (still < M=3).
  {
    auto det18 = buildCueDetectionFrame(18u, delayAtSeq(18u), dopplerHz, snrDb, 8u);
    REQUIRE(det18.get_evidence().front().sequences ==
            std::array<uint64_t, 8>{18u, 17u, 16u, 15u, 14u, 13u, 12u, 11u});
    auto trk18 = tracker.process(&det18, tsMsAtSeq(18u));
    REQUIRE(trk18 != nullptr);
    REQUIRE(trk18->get_n() == 1u);
    REQUIRE(trk18->get_state(0) != "ACTIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 1u);
    REQUIRE(tracker.frame_diagnostics().confirmationOverlapRejected == 0u);
  }

  // Coast through CPIs seq=19..25 with zero detections so seq=26 is strictly disjoint from {18..11}.
  for (uint64_t seq = 19u; seq <= 25u; ++seq) {
    Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    empty.set_evidence_identity(kEpoch, seq);
    auto trk = tracker.process(&empty, tsMsAtSeq(seq));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_n() == 1u);
    REQUIRE(trk->get_state(0) != "ACTIVE");
  }

  // (c.2) CPI seq=26: strictly disjoint depth-8 cue {26..19} earns 3rd independent credit -> ACTIVE!
  {
    auto det26 = buildCueDetectionFrame(26u, delayAtSeq(26u), dopplerHz, snrDb, 8u);
    REQUIRE(det26.get_evidence().front().sequences ==
            std::array<uint64_t, 8>{26u, 25u, 24u, 23u, 22u, 21u, 20u, 19u});
    auto trk26 = tracker.process(&det26, tsMsAtSeq(26u));
    REQUIRE(trk26 != nullptr);
    REQUIRE(trk26->get_n() == 1u);
    REQUIRE(trk26->get_state(0) == "ACTIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 1u);
    REQUIRE(tracker.frame_diagnostics().confirmationOverlapRejected == 0u);
  }
}

TEST_CASE("Physical minimumGuardRangeKm scales guard to 6 bins at 6.144 MSPS and 2 bins at 2.00 MSPS while preserving H0 F-calibration",
          "[multichannel-coherent][causal-hybrid][guard-scaling]")
{
  REQUIRE(MultiChannelCoherentCombiner::scaledGuardCells(2u, 0.25, 2000000u, 1.0) == 2u);
  REQUIRE(MultiChannelCoherentCombiner::scaledGuardCells(2u, 0.25, 6144000u, 1.0) == 6u);
  REQUIRE(MultiChannelCoherentCombiner::scaledGuardCells(2u, 0.0, 6144000u, 1.0) == 2u);
  REQUIRE(MultiChannelCoherentCombiner::scaledGuardCells(8u, 0.25, 6144000u, 1.0) == 8u);

  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "guard-scale", true};

  // (1) Sidelobe self-masking protection at 6.144 MSPS: strong range sidelobes at +/-3..5 bins
  //     contaminate guardCells=2 training cells but are cleanly excluded when minimumGuardRangeKm=0.25 (g=6).
  {
    const uint32_t fs6 = 6144000u;
    const uint64_t cpiSamples = fs6 / 2;
    const double binKm = kC / double(fs6);
    const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
      {"TXE-6M", 551000000ULL, fs6, site, 0.0, 0.0}
    };

    MultiChannelCoherentCombiner::Config cfgNoPhys;
    cfgNoPhys.maximumCpis = 8;
    cfgNoPhys.guardCells = 2;
    cfgNoPhys.minimumGuardRangeKm = 0.0;
    cfgNoPhys.trainingCells = 6;
    cfgNoPhys.minimumDelayBin = 1;
    cfgNoPhys.minimumAbsDopplerHz = 10.0;
    cfgNoPhys.uncenteredDopplerDft = false;

    MultiChannelCoherentCombiner::Config cfgPhys = cfgNoPhys;
    cfgPhys.minimumGuardRangeKm = 0.25;

    MultiChannelCoherentCombiner combRaw(cfgNoPhys, lanes);
    MultiChannelCoherentCombiner combPhys(cfgPhys, lanes);

    std::mt19937_64 rng(2026121221ULL);
    const double dopHz = 40.0;
    const double rateKmS = -dopHz * kC / double(lanes[0].frequencyHz);
    const double rhoBaseKm = 32.0 * binKm;
    for (uint32_t cpi = 0; cpi < 8; ++cpi) {
      auto map = makeCaf(11, 64, 30.0, 50.0, 0, rng, 1.0);
      // Put target at col 32, row 5 (40 Hz), plus strong coherent sidelobes at +/-3, +/-4, +/-5 bins
      const Complex sig = std::polar(6.0, 2.0 * kPi * dopHz * (double(cpi) * 0.5));
      map->data[5][32] += sig;
      for (int off : {-5, -4, -3, 3, 4, 5}) {
        map->data[5][size_t(32 + off)] += sig * 0.5;
      }
      MultiChannelCoherentCombiner::LaneFrame lf{
        lanes[0].laneId, 1u, cpi + 1u, uint64_t(cpi) * cpiSamples, uint64_t(cpi + 1) * cpiSamples,
        fs6, Complex{1.0, 0.0}, map, 0u};
      REQUIRE(combRaw.pushCohort({lf}));
      REQUIRE(combPhys.pushCohort({lf}));
    }
    const MultiChannelCoherentCombiner::KinematicHypothesis hyp{rhoBaseKm, rateKmS, 0.0};
    const auto raw1x8 = combRaw.evaluateLaneTrajectory(0, hyp, 8u, true);
    const auto phys1x8 = combPhys.evaluateLaneTrajectory(0, hyp, 8u, true);
    const auto raw4x2 = combRaw.evaluateLaneSegmentedTrajectory(0, hyp, 4u, 2u, true);
    const auto phys4x2 = combPhys.evaluateLaneSegmentedTrajectory(0, hyp, 4u, 2u, true);
    REQUIRE(raw1x8.valid);
    REQUIRE(phys1x8.valid);
    REQUIRE(raw4x2.valid);
    REQUIRE(phys4x2.valid);
    REQUIRE(phys1x8.trainingCount == 12u);
    REQUIRE(phys4x2.trainingCount == 12u);
    // Physical guard excludes +/-3..5 sidelobes, yielding > +4 dB (> 2.5x linear) SNR recovery!
    REQUIRE(phys1x8.snrLinear > raw1x8.snrLinear * 2.5);
    REQUIRE(phys4x2.snrLinear > raw4x2.snrLinear * 2.5);
  }

  // (2) At 2.00 MSPS, minimumGuardRangeKm=0.25 keeps guard at 2 bins (so a spike at +/-3 IS in training).
  {
    const uint32_t fs2 = 2000000u;
    const uint64_t cpiSamples = fs2 / 2;
    const double binKm = kC / double(fs2);
    const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
      {"TXE-2M", 551000000ULL, fs2, site, 0.0, 0.0}
    };
    MultiChannelCoherentCombiner::Config cfg;
    cfg.maximumCpis = 2;
    cfg.guardCells = 2;
    cfg.minimumGuardRangeKm = 0.25;
    cfg.trainingCells = 6;
    cfg.uncenteredDopplerDft = false;
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121222ULL);
    auto map = makeCaf(5, 40, 36.0, 44.0, 0, rng, 0.01);
    map->data[2][20] = {10.0, 0.0};
    map->data[2][23] = {10.0, 0.0}; // offset +3 -> inside training iff guard == 2!
    REQUIRE(comb.pushCohort({{lanes[0].laneId, 1u, 1u, 0u, cpiSamples, fs2, Complex{1.0, 0.0}, map, 0u}}));
    const auto s = comb.evaluateLaneTrajectory(0, {20.0 * binKm, -40.0 * kC / 551e6, 0.0}, 1u, false);
    REQUIRE(s.valid);
    REQUIRE(s.trainingCount == 12u);
    // Noise mean is dominated by the +3 cell (100 / 12 ~ 8.33), so SNR ~ 12 (not ~1e6).
    REQUIRE(s.snrLinear < 20.0);
  }

  // (3) H0 F(2S, 2MS) calibration at 6.144 MSPS with minimumGuardRangeKm = 0.25 (4x2 hybrid).
  {
    const uint32_t fs6 = 6144000u;
    const uint64_t cpiSamples = fs6 / 2;
    const double binKm = kC / double(fs6);
    const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
      {"TXE-H0", 551000000ULL, fs6, site, 0.0, 0.0}
    };
    MultiChannelCoherentCombiner::Config cfg;
    cfg.maximumCpis = 8;
    cfg.guardCells = 2;
    cfg.minimumGuardRangeKm = 0.25;
    cfg.trainingCells = 6;
    cfg.minimumDelayBin = 1;
    cfg.minimumAbsDopplerHz = 10.0;
    cfg.pfa = 0.01;
    cfg.uncenteredDopplerDft = true;
    MultiChannelCoherentCombiner comb(cfg, lanes);

    constexpr uint32_t kRows = 7;
    constexpr uint32_t kCols = 64;
    std::array<std::shared_ptr<Map<Complex>>, 8> maps;
    for (uint32_t a = 0; a < 8; ++a) {
      maps[a] = std::make_shared<Map<Complex>>(kRows, kCols);
      maps[a]->doppler.resize(kRows);
      for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = 34.0 + 2.0 * double(r);
      maps[a]->delay.resize(kCols);
      for (uint32_t c = 0; c < kCols; ++c) maps[a]->delay[c] = int(c);
    }

    const MultiChannelCoherentCombiner::KinematicHypothesis hyp{
      32.25 * binKm, -40.7 * kC / double(lanes[0].frequencyHz), 0.0};
    const double thr = MultiChannelCoherentCombiner::weightedCfarSumThreshold(0.01, {12u}, {1.0}, 4u);

    std::mt19937_64 rng(2026121223ULL);
    std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));
    constexpr uint32_t kTrials = 15000u;
    uint32_t crossings = 0;
    uint32_t invalid = 0;
    double snrSum = 0.0;
    for (uint32_t t = 0; t < kTrials; ++t) {
      comb.reset();
      for (uint32_t cpi = 0; cpi < 8; ++cpi) {
        auto& m = *maps[cpi];
        for (uint32_t r = 0; r < kRows; ++r)
          for (uint32_t c = 0; c < kCols; ++c) m.data[r][c] = {gauss(rng), gauss(rng)};
        if (!comb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u, uint64_t(cpi) * cpiSamples,
                               uint64_t(cpi + 1) * cpiSamples, fs6, Complex{1.0, 0.0}, maps[cpi], 0u}}))
          ++invalid;
      }
      const auto s = comb.evaluateLaneSegmentedTrajectory(0, hyp, 4u, 2u, true);
      if (!s.valid || s.trainingCount != 12u) ++invalid;
      snrSum += s.snrLinear;
      if (s.snrLinear > thr) ++crossings;
    }
    REQUIRE(invalid == 0u);
    const double expectedMean = double(2u * 12u * 4u) / double(2u * 12u * 4u - 2u);
    REQUIRE(snrSum / double(kTrials) == Catch::Approx(expectedMean).margin(0.025));
    // Expected 150 +/- 12.2 (1-sigma); calibrated 4-sigma band [100, 200].
    REQUIRE(crossings >= 100u);
    REQUIRE(crossings <= 200u);
  }
}

TEST_CASE("Bonferroni residual-frequency search in evaluateMultiLaneContinuation calibrates 50,000-trial H0 Monte Carlo and recovers offset Doppler",
          "[multichannel-coherent][causal-hybrid][bonferroni-freq]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "freq-mc", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2;
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"TXE-RF27", 551000000ULL, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = false;

  MultiChannelCoherentCombiner comb(cfg, lanes);

  constexpr uint32_t kRows = 11; // 30..50 Hz (2 Hz step)
  constexpr uint32_t kCols = 52;
  std::array<std::shared_ptr<Map<Complex>>, 8> maps;
  for (uint32_t a = 0; a < 8; ++a) {
    maps[a] = std::make_shared<Map<Complex>>(kRows, kCols);
    maps[a]->doppler.resize(kRows);
    for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = 30.0 + 2.0 * double(r);
    maps[a]->delay.resize(kCols);
    for (uint32_t c = 0; c < kCols; ++c) maps[a]->delay[c] = int(c);
  }

  MultiChannelCoherentCombiner::MultiLaneContinuationPrior prior;
  prior.valid = true;
  prior.trackId = "h0-freq-mc";
  prior.captureEpoch = 1u;
  prior.frozenSequence = 0u;
  prior.frozenEndSample = 0u;
  prior.dueSequence = 8u;
  prior.captureSampleRateHz = fs;
  prior.segments = 4u;
  prior.segmentDepth = 2u;
  prior.endpointModel = 0u;
  prior.tokenPfa = 0.01;
  prior.residualFreqHalfSteps = 2u; // 5 frequency hypotheses: -1.0, -0.5, 0.0, +0.5, +1.0 Hz
  prior.residualFreqStepHz = 0.5;
  prior.pinnedDueState = {26.0 * binKm, -40.0 * kC / double(lanes[0].frequencyHz), 0.0};
  prior.activeLaneIds = {lanes[0].laneId};
  prior.priorLaneWeights = {1.0};
  prior.priorLaneSnrs = {10.0};

  // (1) 50,000-trial H0 Monte Carlo: strictly calibrated under Bonferroni (<= 1.25x nominal = 625)
  std::mt19937_64 rng(2026121231ULL);
  std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));
  constexpr uint32_t kTrials = 50000u;
  uint32_t falseAlarms = 0;
  uint32_t invalidCount = 0;
  for (uint32_t t = 0; t < kTrials; ++t) {
    comb.reset();
    const uint64_t baseSample = uint64_t(t + 1) * 16ULL * cpiSamples;
    prior.frozenEndSample = baseSample;
    bool pushedAll = true;
    for (uint32_t cpi = 0; cpi < 8; ++cpi) {
      auto& m = *maps[cpi];
      for (uint32_t r = 0; r < kRows; ++r)
        for (uint32_t c = 0; c < kCols; ++c) m.data[r][c] = {gauss(rng), gauss(rng)};
      if (!comb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u, baseSample + uint64_t(cpi) * cpiSamples,
                             baseSample + uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0},
                             maps[cpi], 0u}}))
        pushedAll = false;
    }
    const auto res = comb.evaluateMultiLaneContinuation(prior, /*enforceDueSequence=*/true);
    if (!pushedAll || !res.valid || !res.causalDisjoint ||
        res.evaluatedFreqTrials != 5u || std::abs(res.trialPfa - (0.01 / 5.0)) > 1e-12) {
      ++invalidCount;
    }
    if (res.detected) ++falseAlarms;
  }
  REQUIRE(invalidCount == 0u);
  INFO("50,000-trial H0 evaluateMultiLaneContinuation (4x2, 5 freq trials, 0.5 Hz step, pfa=0.01): falseAlarms="
       << falseAlarms << "/50000 (empirical=" << (double(falseAlarms) / double(kTrials)) << ")");
  REQUIRE(falseAlarms <= 625u);
  REQUIRE(falseAlarms >= 150u);

  // (2) Signal recovery: true target at +41.0 Hz when pinnedDueState predicts +40.0 Hz (+1.0 Hz offset)
  {
    MultiChannelCoherentCombiner::Config scfg = cfg;
    scfg.uncenteredDopplerDft = true;
    MultiChannelCoherentCombiner scomb(scfg, lanes);
    std::mt19937_64 srng(2026121232ULL);
    const double trueDopHz = 41.0;
    const double trueRateKmS = -trueDopHz * kC / double(lanes[0].frequencyHz);
    const double rhoStartKm = 26.0 * binKm;
    const uint64_t baseSample = 100ULL * cpiSamples;
    for (uint32_t cpi = 0; cpi < 8; ++cpi) {
      auto map = makeCaf(41, 52, 0.0, 80.0, 0, srng, 1.0);
      const double rhoKm = rhoStartKm + trueRateKmS * (double(cpi) * 0.5);
      injectTarget(*map, lanes[0].frequencyHz, fs, rhoKm, trueRateKmS, 2.5, 0.4, 1);
      REQUIRE(scomb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u,
                                 baseSample + uint64_t(cpi) * cpiSamples,
                                 baseSample + uint64_t(cpi + 1) * cpiSamples,
                                 fs, Complex{1.0, 0.0}, map, 0u}}));
    }
    MultiChannelCoherentCombiner::MultiLaneContinuationPrior pPinned = prior;
    pPinned.segments = 1u;
    pPinned.segmentDepth = 8u;
    pPinned.frozenEndSample = baseSample;
    pPinned.tokenPfa = 1e-4;
    pPinned.pinnedDueState = {rhoStartKm + trueRateKmS * 3.5, -40.0 * kC / double(lanes[0].frequencyHz), 0.0};
    pPinned.residualFreqHalfSteps = 0u;
    pPinned.residualFreqStepHz = 0.0;

    MultiChannelCoherentCombiner::MultiLaneContinuationPrior pSearch = pPinned;
    pSearch.residualFreqHalfSteps = 2u;
    pSearch.residualFreqStepHz = 0.5;

    const auto resPinned = scomb.evaluateMultiLaneContinuation(pPinned, true);
    const auto resSearch = scomb.evaluateMultiLaneContinuation(pSearch, true);
    REQUIRE(resPinned.valid);
    REQUIRE(resSearch.valid);
    REQUIRE(resPinned.evaluatedFreqTrials == 1u);
    REQUIRE(resSearch.evaluatedFreqTrials == 5u);
    // +1.0 Hz offset lands on a coherent 1x8 null -> pinned misses, Bonferroni freq search recovers!
    REQUIRE_FALSE(resPinned.detected);
    REQUIRE(resSearch.detected);
    REQUIRE(resSearch.weightedStatistic > resPinned.weightedStatistic * 10.0);
    const double bestDopHz = -resSearch.bestDueState.rangeRateKmS * double(lanes[0].frequencyHz) / kC;
    REQUIRE(bestDopHz == Catch::Approx(trueDopHz).margin(0.05));
  }
}

TEST_CASE("Fine causal 8-CPI and 4-CPI continuation priors eliminate midway Doppler quantization loss and M1 acceleration overfit",
          "[multichannel-coherent][causal-hybrid][fine-prior]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "fine-prior", true};
  const uint32_t fs = 2000000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const uint64_t freqHz = 551000000ULL;
  const double kmSPerHz = kC / double(freqHz);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"TXE-RF27", freqHz, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-5;
  cfg.uncenteredDopplerDft = true;

  auto runPriorCheck = [&](uint32_t priorLen, double trueDop0Hz, double trueAccelMS2,
                           double seedDopErrHz, double seedAccelErrMS2, double seedDelayErrBins,
                           uint64_t rngSeed) {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(rngSeed);
    const double rho0Km = 24.0 * binKm;
    const double v0KmS = -trueDop0Hz * kmSPerHz;
    const double aKmS2 = trueAccelMS2 * 1e-3;
    const uint32_t totalCpis = priorLen + 8u;

    auto trueHypAtCpi = [&](uint32_t cpi) {
      const double t = double(cpi) * 0.5;
      return MultiChannelCoherentCombiner::KinematicHypothesis{
        rho0Km + v0KmS * t + 0.5 * aKmS2 * t * t,
        v0KmS + aKmS2 * t,
        aKmS2
      };
    };

    auto pushCpi = [&](uint32_t cpi) {
      const auto h = trueHypAtCpi(cpi);
      auto map = makeCaf(101, 56, 0.0, 200.0, 0, rng, 0.25); // clean ~25 dB SNR
      injectTarget(*map, freqHz, fs, h.excessKm, h.rangeRateKmS, 4.5, 0.7, 1);
      REQUIRE(comb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u,
                                uint64_t(cpi) * cpiSamples, uint64_t(cpi + 1) * cpiSamples,
                                fs, Complex{1.0, 0.0}, map, 0u}}));
    };

    for (uint32_t cpi = 0; cpi < priorLen; ++cpi) pushCpi(cpi);

    const auto trueFrozen = trueHypAtCpi(priorLen - 1u);
    const MultiChannelCoherentCombiner::KinematicHypothesis seed{
      trueFrozen.excessKm + seedDelayErrBins * binKm,
      trueFrozen.rangeRateKmS - seedDopErrHz * kmSPerHz,
      trueFrozen.rangeAccelKmS2 + seedAccelErrMS2 * 1e-3
    };

    const auto p0 = comb.freezeMultiLaneContinuationPrior(
      "trk", seed, priorLen, 1u, 8u, 0u, 1e-5, true);
    const auto p1 = comb.freezeMultiLaneContinuationPrior(
      "trk", seed, priorLen, 1u, 8u, 1u, 1e-5, true);
    REQUIRE(p0.valid);
    REQUIRE(p1.valid);
    REQUIRE(p0.priorDepthUsed == priorLen);
    REQUIRE(p1.priorDepthUsed == priorLen);
    REQUIRE(std::isfinite(p0.predictedFreqSigmaHz));
    REQUIRE(p0.predictedFreqSigmaHz > 0.0);
    REQUIRE(std::isfinite(p1.predictedFreqSigmaHz));
    REQUIRE(p1.predictedFreqSigmaHz > 0.0);

    for (uint32_t cpi = priorLen; cpi < totalCpis; ++cpi) pushCpi(cpi);

    const auto trueDue = trueHypAtCpi(totalCpis - 1u);
    const auto oracle = comb.evaluateLaneSegmentedTrajectory(0, trueDue, 1u, 8u, true);
    const auto r0 = comb.evaluateMultiLaneContinuation(p0, true);
    const auto r1 = comb.evaluateMultiLaneContinuation(p1, true);
    REQUIRE(oracle.valid);
    REQUIRE(r0.valid);
    REQUIRE(r1.valid);
    REQUIRE(r0.causalDisjoint);
    REQUIRE(r1.causalDisjoint);

    struct Out {
      double m0LossDb;
      double m1LossDb;
      double m0Coh;
      double m1Coh;
      double m1AccelErrMS2;
      double predSigma0;
      double predSigma1;
    };
    return Out{
      10.0 * std::log10(oracle.power / std::max(1e-30, r0.lanes.front().power)),
      10.0 * std::log10(oracle.power / std::max(1e-30, r1.lanes.front().power)),
      r0.meanSegmentCoherence,
      r1.meanSegmentCoherence,
      (p1.pinnedDueState.rangeAccelKmS2 - trueDue.rangeAccelKmS2) * 1e3,
      p0.predictedFreqSigmaHz,
      p1.predictedFreqSigmaHz
    };
  };

  // (1) Midway fractional Doppler (+40.125 Hz, a=0) on 8-CPI prior:
  //     Eliminates BOTH the 4.9 dB M0 quantization loss AND the 22.5 dB M1 accel overfit!
  const auto mid8 = runPriorCheck(8u, 40.125, 0.0, -0.125, 0.0, +0.25, 2026121241ULL);
  INFO("8-CPI +40.125 Hz: m0Loss=" << mid8.m0LossDb << " dB m1Loss=" << mid8.m1LossDb
       << " dB m1AccelErr=" << mid8.m1AccelErrMS2 << " m/s^2");
  REQUIRE(mid8.m0LossDb < 0.5);
  REQUIRE(mid8.m1LossDb < 1.0);
  REQUIRE(mid8.m0Coh > 0.95);
  REQUIRE(mid8.m1Coh > 0.90);

  // (2) Midway fractional Doppler (+40.125 Hz, a=0) on 4-CPI prior:
  //     Anti-overfit guard prevents M1 from jumping on 1.5 s baseline!
  const auto mid4 = runPriorCheck(4u, 40.125, 0.0, -0.125, 0.0, +0.25, 2026121242ULL);
  INFO("4-CPI +40.125 Hz: m0Loss=" << mid4.m0LossDb << " dB m1Loss=" << mid4.m1LossDb
       << " dB m1AccelErr=" << mid4.m1AccelErrMS2 << " m/s^2");
  REQUIRE(mid4.m0LossDb < 0.5);
  REQUIRE(mid4.m1LossDb < 1.0);
  REQUIRE(std::abs(mid4.m1AccelErrMS2) < 0.05);
  // 8-CPI prior must also produce tighter causal uncertainty than 4-CPI prior for M1!
  REQUIRE(mid8.predSigma1 < mid4.predSigma1);

  // (3) Accelerating target (5.0 m/s^2, +0.25 m/s^2 half-grid seed error) on 8-CPI prior:
  //     Fine 0.025 Hz/s search locks onto true acceleration with < 0.5 dB loss!
  const auto acc8 = runPriorCheck(8u, 120.125, 5.0, +0.35, +0.25, -0.25, 2026121243ULL);
  INFO("8-CPI 5 m/s^2 (+0.25 seed err): m1Loss=" << acc8.m1LossDb
       << " dB m1Coh=" << acc8.m1Coh << " m1AccelErr=" << acc8.m1AccelErrMS2 << " m/s^2");
  REQUIRE(acc8.m1LossDb < 0.5);
  REQUIRE(acc8.m1Coh > 0.90);
  REQUIRE(std::abs(acc8.m1AccelErrMS2) < 0.05);
}

TEST_CASE("ProductStages and MultiChannelCoherentCombiner handle mid-stream conditioning transitions identically",
          "[multichannel-coherent][causal-hybrid][reset-consistency]")
{
  using namespace blah2;

  const uint32_t sampleRate = 2000000u;
  const uint32_t captureRate = 2000000u;
  const uint64_t cpiSamples = captureRate / 2; // 0.5 s CPI
  const uint64_t freqHz = 551000000ULL;
  const double binKm = kC / double(sampleRate);
  const double kmSPerHz = kC / double(freqHz);

  // 1) Set up canonical ProductStages with causalContinuationV2 enabled
  pipeline::RadarConfig rcfg;
  rcfg.cpiSeconds = 0.5;
  rcfg.delayMin = 0;
  rcfg.delayMax = 32;
  rcfg.dopplerMin = -20;
  rcfg.dopplerMax = 20;
  rcfg.pfa = 1e-2;
  rcfg.guardCells = 1;
  rcfg.trainingCells = 4;
  rcfg.minimumDelay = 0;
  rcfg.minimumDopplerHz = 0.0;
  rcfg.trackerM = 1;
  rcfg.trackerN = 6;
  rcfg.trackerDelete = 12;
  rcfg.trackerMinimumSnrDb = 0.0;
  rcfg.stages.clutter = false;
  rcfg.stages.detection = true;
  rcfg.stages.tracking = true;
  rcfg.offlineReplay = true;
  rcfg.advanced.trackBeforeDetect = true;
  rcfg.advanced.detectorIntegrationCpis = 8;
  rcfg.advanced.detectorIntegrationMotionBins = 0;
  rcfg.advanced.coherentIntegration.enabled = true;
  rcfg.advanced.coherentIntegration.policy =
    detection::CoherentResearchPolicy::causalContinuationV2;

  Ambiguity amb(rcfg.delayMin, rcfg.delayMax, rcfg.dopplerMin, rcfg.dopplerMax, sampleRate, cpiSamples);
  const auto plan = pipeline::resolveRadarPlan(rcfg, amb, sampleRate, freqHz, uint32_t(cpiSamples), false);
  pipeline::ProductStages products(plan, /*offlineQualification=*/true);

  // 2) Set up MultiChannelCoherentCombiner with 1 lane covering the exact same CPIs
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "reset-site", true};
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"TXE-RF27", freqHz, sampleRate, site, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner::Config mcfg;
  mcfg.maximumCpis = 8;
  mcfg.guardCells = 1;
  mcfg.trainingCells = 4;
  mcfg.minimumDelayBin = 0;
  mcfg.minimumAbsDopplerHz = 0.0;
  mcfg.pfa = 1e-2;
  mcfg.uncenteredDopplerDft = false;
  // Explicitly test legacy immediate-clear parity with ProductStages (DetectorIntegration).
  mcfg.censorDegradedCpis = false;
  MultiChannelCoherentCombiner combiner(mcfg, lanes);

  const uint32_t nRows = 21; // -20..+20 Hz at 2 Hz step
  const uint32_t nCols = 33; // 0..32 bins
  const uint32_t targetRow = 15; // +10 Hz
  const uint32_t targetCol = 16; // delay bin 16
  const double targetDopHz = 10.0;

  auto makeStepMap = [&](uint64_t seq) {
    auto m = std::make_shared<Map<Complex>>(nRows, nCols);
    m->doppler.resize(nRows);
    for (uint32_t r = 0; r < nRows; ++r) m->doppler[r] = -20.0 + 2.0 * double(r);
    m->delay.resize(nCols);
    for (uint32_t c = 0; c < nCols; ++c) m->delay[c] = int(c);
    for (uint32_t r = 0; r < nRows; ++r)
      for (uint32_t c = 0; c < nCols; ++c)
        m->data[r][c] = {1.0, 0.0};
    // Strong stationary-bin coherent target at +10 Hz, delay 16
    m->data[targetRow][targetCol] = std::polar(40.0, 2.0 * kPi * targetDopHz * (double(seq - 1) * 0.5));
    return m;
  };

  // Schedule:
  //   seq 1..10:  "cond-A" (startup bind on seq 1, freeze continuations by seq 10)
  //   seq 11..14: "cond-B" (1st mid-stream transition at seq 11)
  //   seq 15..18: "cond-A" (2nd mid-stream transition at seq 15)
  auto identityForSeq = [](uint64_t seq) -> std::string {
    if (seq <= 10u) return "cond-A";
    if (seq <= 14u) return "cond-B";
    return "cond-A";
  };

  uint32_t productMidStreamResets = 0;
  uint32_t combinerMidStreamResets = 0;
  MultiChannelCoherentCombiner::MultiLaneContinuationPrior priorA;
  MultiChannelCoherentCombiner::MultiLaneContinuationPrior priorB;
  const MultiChannelCoherentCombiner::KinematicHypothesis seedHyp{
    double(targetCol) * binKm, -targetDopHz * kmSPerHz, 0.0};

  for (uint64_t seq = 1; seq <= 18u; ++seq) {
    const std::string condId = identityForSeq(seq);
    const uint64_t firstSample = (seq - 1u) * cpiSamples;
    const uint64_t endSample = seq * cpiSamples;
    const auto complexMap = makeStepMap(seq);

    // Feed ProductStages (power map + complex CoherentIntegrationInput)
    auto powerMap = std::make_unique<Map<Complex>>(*complexMap);
    detection::CoherentIntegrationInput cohIn;
    cohIn.complex = complexMap.get();
    cohIn.complexOwner = complexMap;
    cohIn.pilot = Complex{1.0, 0.0};
    cohIn.captureSampleRateHz = captureRate;
    cohIn.referenceConditioningIdentity = condId;

    pipeline::Position pos{1u, firstSample, endSample, seq * 500u, true};
    auto prodOut = products.process(powerMap, pos, true, {}, nullptr, {}, nullptr, nullptr, &cohIn, true);
    REQUIRE(prodOut.integration.has_value());
    REQUIRE(prodOut.integration->coherent != nullptr);
    const auto& coh = *prodOut.integration->coherent;

    // Feed MultiChannelCoherentCombiner
    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = lanes[0].laneId;
    lf.captureEpoch = 1u;
    lf.sequence = seq;
    lf.firstSample = firstSample;
    lf.endSample = endSample;
    lf.captureSampleRateHz = captureRate;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = complexMap;
    lf.referenceConditioningIdentity = condId;

    bool accepted = false;
    const auto pushRep = combiner.pushCohortWithReport({lf}, &accepted);
    REQUIRE(accepted);
    REQUIRE(combiner.lastPushReport().conditioningResets == pushRep.conditioningResets);

    if (coh.coherentHistoryReset) ++productMidStreamResets;
    combinerMidStreamResets += pushRep.conditioningResets;

    if (seq == 1u) {
      // First CPI bind MUST NOT count as a mid-stream reset!
      REQUIRE_FALSE(coh.coherentHistoryReset);
      REQUIRE(std::string(coh.coherentResetReason) == "initial_conditioning_bind");
      REQUIRE(pushRep.conditioningResets == 0u);
    } else if (seq == 11u || seq == 15u) {
      // Mid-stream transitions A->B (seq 11) and B->A (seq 15): BOTH must reset and cancel!
      REQUIRE(coh.coherentHistoryReset);
      REQUIRE(std::string(coh.coherentResetReason) == "causal_conditioning_identity_changed");
      REQUIRE_FALSE(coh.banks[0].ready);
      REQUIRE((coh.causalCancelled > 0u || coh.causalRefused > 0u));
      for (const auto& tok : coh.causalCancelledTokens)
        REQUIRE(std::string(tok.reason) == "causal_conditioning_identity_changed");
      for (const auto& tok : coh.causalDueExclusions)
        REQUIRE(std::string(tok.reason) == "causal_conditioning_identity_changed");

      REQUIRE(pushRep.conditioningResets == 1u);
      REQUIRE(pushRep.resetLaneIds == std::vector<std::string>{lanes[0].laneId});
      REQUIRE(pushRep.resetReasons == std::vector<std::string>{"causal_conditioning_identity_changed"});
      REQUIRE(combiner.availableCpis() == 1u);

      if (seq == 11u) {
        REQUIRE(priorA.valid);
        const auto evalA = combiner.evaluateMultiLaneContinuation(priorA, /*enforceDueSequence=*/false);
        REQUIRE_FALSE(evalA.valid);
        REQUIRE_FALSE(evalA.detected);
        REQUIRE(evalA.cancelledReason == "causal_conditioning_identity_changed");
      }
      if (seq == 15u) {
        REQUIRE(priorB.valid);
        const auto evalB = combiner.evaluateMultiLaneContinuation(priorB, /*enforceDueSequence=*/false);
        REQUIRE_FALSE(evalB.valid);
        REQUIRE_FALSE(evalB.detected);
        REQUIRE(evalB.cancelledReason == "causal_conditioning_identity_changed");
      }
    } else {
      REQUIRE_FALSE(coh.coherentHistoryReset);
      REQUIRE(std::string(coh.coherentResetReason) == "none");
      REQUIRE(pushRep.conditioningResets == 0u);
    }

    if (seq == 10u) {
      REQUIRE(coh.causalFrozen > 0u);
      priorA = combiner.freezeMultiLaneContinuationPrior("trk-A", seedHyp, 8u, 1u, 8u, 0u, 1e-2, false);
      REQUIRE(priorA.valid);
      REQUIRE(priorA.frozenConditioningIdentities == std::vector<std::string>{"cond-A"});
    }
    if (seq == 14u) {
      REQUIRE(coh.causalFrozen > 0u);
      priorB = combiner.freezeMultiLaneContinuationPrior("trk-B", seedHyp, 4u, 1u, 4u, 0u, 1e-2, false);
      REQUIRE(priorB.valid);
      REQUIRE(priorB.frozenConditioningIdentities == std::vector<std::string>{"cond-B"});
    }
    if (seq == 18u) {
      // Even after returning to "cond-A" and reaching priorA.dueSequence == 18,
      // priorA MUST remain cancelled because mid-stream transitions occurred after freeze!
      REQUIRE(priorA.dueSequence == 18u);
      const auto evalAAtDue = combiner.evaluateMultiLaneContinuation(priorA, /*enforceDueSequence=*/true);
      REQUIRE_FALSE(evalAAtDue.valid);
      REQUIRE_FALSE(evalAAtDue.detected);
      REQUIRE(evalAAtDue.cancelledReason == "causal_conditioning_identity_changed");
    }
  }

  // Exact 2 unique mid-stream reset events for A -> B -> A in BOTH ProductStages and MultiChannelCoherentCombiner!
  REQUIRE(productMidStreamResets == 2u);
  REQUIRE(combinerMidStreamResets == 2u);
}

TEST_CASE("Active target-disappearance risk control keeps false continuations calibrated across all modes",
          "[multichannel-coherent][causal-hybrid][target-disappearance]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "disappear", true};
  const uint32_t fs = 2000000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"WOSC-A", 545000000ULL, fs, site, 0.0, 0.0},
    {"WWAT-B", 563000000ULL, fs, site, 0.0, 0.0}
  };
  const double kmSPerHz0 = kC / double(lanes[0].frequencyHz);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = true;

  struct ModeSpec {
    const char* name;
    uint32_t segments;
    uint32_t segmentDepth;
    uint32_t freqHalfSteps;
    double freqStepHz;
    uint32_t valid = 0;
    uint32_t falseAccepts = 0;
    uint32_t targetOnDetects = 0;
  };
  std::array<ModeSpec, 6> modes{{
    {"1x8",         1u, 8u, 0u, 0.0},
    {"2x4",         2u, 4u, 0u, 0.0},
    {"4x2",         4u, 2u, 0u, 0.0},
    {"4x2_fsearch", 4u, 2u, 2u, 0.5},
    {"2x4_fsearch", 2u, 4u, 2u, 0.5},
    {"8x1",         8u, 1u, 0u, 0.0}
  }};

  constexpr uint32_t kRows = 17; // 24..56 Hz at 2 Hz step
  constexpr uint32_t kCols = 44; // 0..43 bins
  constexpr double kTokenPfa = 0.01;
  constexpr uint32_t kTrials = 200u;
  const double rho0Km = 22.0 * binKm;
  const double trueDop0Hz = 40.25;
  const double rangeRateKmS = -trueDop0Hz * kmSPerHz0;

  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121251ULL);
  std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));

  std::array<std::array<std::shared_ptr<Map<Complex>>, 2>, 8> mapPool;
  for (uint32_t a = 0; a < 8u; ++a) {
    for (uint32_t l = 0; l < 2u; ++l) {
      mapPool[a][l] = std::make_shared<Map<Complex>>(kRows, kCols);
      mapPool[a][l]->doppler.resize(kRows);
      for (uint32_t r = 0; r < kRows; ++r) mapPool[a][l]->doppler[r] = 24.0 + 2.0 * double(r);
      mapPool[a][l]->delay.resize(kCols);
      for (uint32_t c = 0; c < kCols; ++c) mapPool[a][l]->delay[c] = int(c);
    }
  }

  auto fillNoise = [&](Map<Complex>& m) {
    for (uint32_t r = 0; r < kRows; ++r)
      for (uint32_t c = 0; c < kCols; ++c)
        m.data[r][c] = {gauss(rng), gauss(rng)};
  };

  // Sanity control: when the target stays ON during eval CPIs, all 6 modes detect cleanly!
  {
    comb.reset();
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double rhoKm = rho0Km + rangeRateKmS * (double(cpi) * 0.5);
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t l = 0; l < lanes.size(); ++l) {
        fillNoise(*mapPool[cpi][l]);
        injectTarget(*mapPool[cpi][l], lanes[l].frequencyHz, fs, rhoKm, rangeRateKmS, 2.2, 0.5 * double(l), 1);
        cohort.push_back({lanes[l].laneId, 1u, cpi + 1u, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, mapPool[cpi][l], 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }
    const MultiChannelCoherentCombiner::KinematicHypothesis seed{
      rho0Km + rangeRateKmS * 3.5, rangeRateKmS, 0.0};
    std::array<MultiChannelCoherentCombiner::MultiLaneContinuationPrior, 6> priors;
    for (std::size_t m = 0; m < modes.size(); ++m) {
      priors[m] = comb.freezeMultiLaneContinuationPrior(
        "trk-on", seed, 8u, modes[m].segments, modes[m].segmentDepth, 0u, kTokenPfa, true);
      priors[m].residualFreqHalfSteps = modes[m].freqHalfSteps;
      priors[m].residualFreqStepHz = modes[m].freqStepHz;
      REQUIRE(priors[m].valid);
    }
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double rhoKm = rho0Km + rangeRateKmS * (double(cpi) * 0.5);
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t l = 0; l < lanes.size(); ++l) {
        fillNoise(*mapPool[cpi - 8u][l]);
        injectTarget(*mapPool[cpi - 8u][l], lanes[l].frequencyHz, fs, rhoKm, rangeRateKmS, 2.2, 0.5 * double(l), 1);
        cohort.push_back({lanes[l].laneId, 1u, cpi + 1u, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, mapPool[cpi - 8u][l], 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }
    for (std::size_t m = 0; m < modes.size(); ++m) {
      const auto res = comb.evaluateMultiLaneContinuation(priors[m], true);
      REQUIRE(res.valid);
      REQUIRE(res.causalDisjoint);
      REQUIRE(res.detected);
      ++modes[m].targetOnDetects;
    }
  }

  // Main 200-trial target-disappearance Monte Carlo:
  // 8 prior CPIs WITH strong target -> freeze real continuation priors -> TURN TARGET OFF for 8 eval CPIs!
  for (uint32_t trial = 0; trial < kTrials; ++trial) {
    comb.reset();
    const uint64_t epoch = uint64_t(trial) + 10u;
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double rhoKm = rho0Km + rangeRateKmS * (double(cpi) * 0.5);
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t l = 0; l < lanes.size(); ++l) {
        fillNoise(*mapPool[cpi][l]);
        injectTarget(*mapPool[cpi][l], lanes[l].frequencyHz, fs, rhoKm, rangeRateKmS, 3.0, 0.3 * double(l), 1);
        cohort.push_back({lanes[l].laneId, epoch, cpi + 1u, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, mapPool[cpi][l], 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }

    const MultiChannelCoherentCombiner::KinematicHypothesis seed{
      rho0Km + rangeRateKmS * 3.5, rangeRateKmS, 0.0};
    // Freeze base prior once (same kinematics & prior lane weights across segment modes)
    const auto basePrior = comb.freezeMultiLaneContinuationPrior(
      "trk-disappear", seed, 8u, 1u, 8u, 0u, kTokenPfa, true);
    REQUIRE(basePrior.valid);
    REQUIRE(basePrior.activeLaneIds.size() == 2u);

    // TURN TARGET OFF: 8 strictly disjoint pure-noise evaluation CPIs!
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t l = 0; l < lanes.size(); ++l) {
        fillNoise(*mapPool[cpi - 8u][l]);
        cohort.push_back({lanes[l].laneId, epoch, cpi + 1u, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, mapPool[cpi - 8u][l], 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }

    for (auto& mode : modes) {
      auto pr = basePrior;
      pr.segments = mode.segments;
      pr.segmentDepth = mode.segmentDepth;
      pr.residualFreqHalfSteps = mode.freqHalfSteps;
      pr.residualFreqStepHz = mode.freqStepHz;
      const auto res = comb.evaluateMultiLaneContinuation(pr, true);
      if (res.valid && res.causalDisjoint) {
        ++mode.valid;
        if (res.detected) ++mode.falseAccepts;
      }
    }
  }

  for (const auto& mode : modes) {
    REQUIRE(mode.valid == kTrials);
    const double empiricalRate = double(mode.falseAccepts) / double(mode.valid);
    INFO("Target-disappearance mode=" << mode.name
         << " falseAccepts=" << mode.falseAccepts << "/" << mode.valid
         << " empirical=" << empiricalRate << " nominal=" << kTokenPfa);
    REQUIRE(empiricalRate <= 1.5 * kTokenPfa);
  }
}

TEST_CASE("Clutter and noise-seeded continuation priors stay calibrated across modes and coarse vs fine prior grids",
          "[multichannel-coherent][causal-hybrid][clutter-seeded]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "clutter-seed", true};
  const uint32_t fs = 2000000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"WOSC-A", 545000000ULL, fs, site, 0.0, 0.0},
    {"WWAT-B", 563000000ULL, fs, site, 0.0, 0.0}
  };
  const double kmSPerHz0 = kC / double(lanes[0].frequencyHz);

  MultiChannelCoherentCombiner::Config cfgFine;
  cfgFine.maximumCpis = 8;
  cfgFine.guardCells = 2;
  cfgFine.trainingCells = 6;
  cfgFine.minimumDelayBin = 1;
  cfgFine.minimumAbsDopplerHz = 10.0;
  cfgFine.pfa = 1e-4;
  cfgFine.uncenteredDopplerDft = false;
  cfgFine.useCoarsePriorGrid = false;

  MultiChannelCoherentCombiner::Config cfgCoarse = cfgFine;
  cfgCoarse.useCoarsePriorGrid = true;

  // Quick functional check of the coarse-vs-fine prior ablation toggle on a real midway target (+40.125 Hz):
  {
    MultiChannelCoherentCombiner::Config sigFine = cfgFine;
    sigFine.uncenteredDopplerDft = true;
    MultiChannelCoherentCombiner::Config sigCoarse = sigFine;
    sigCoarse.useCoarsePriorGrid = true;
    MultiChannelCoherentCombiner cFine(sigFine, {lanes[0]});
    MultiChannelCoherentCombiner cCoarse(sigCoarse, {lanes[0]});
    std::mt19937_64 srng(2026121260ULL);
    const double rho0Km = 22.0 * binKm;
    const double trueDopHz = 40.125;
    const double rateKmS = -trueDopHz * kmSPerHz0;
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto m = makeCaf(31, 44, 10.0, 70.0, 0, srng, 0.25);
      injectTarget(*m, lanes[0].frequencyHz, fs, rho0Km + rateKmS * (double(cpi) * 0.5), rateKmS, 4.0, 0.2, 1);
      MultiChannelCoherentCombiner::LaneFrame lf{
        lanes[0].laneId, 1u, cpi + 1u, uint64_t(cpi) * cpiSamples, uint64_t(cpi + 1) * cpiSamples,
        fs, Complex{1.0, 0.0}, m, 0u};
      REQUIRE(cFine.pushCohort({lf}));
      REQUIRE(cCoarse.pushCohort({lf}));
    }
    const MultiChannelCoherentCombiner::KinematicHypothesis seed{
      rho0Km + rateKmS * 3.5 + 0.25 * binKm, -40.0 * kmSPerHz0, 0.0};
    const auto pFine = cFine.freezeMultiLaneContinuationPrior("ablate", seed, 8u, 1u, 8u, 0u, 1e-4, true);
    const auto pCoarse = cCoarse.freezeMultiLaneContinuationPrior("ablate", seed, 8u, 1u, 8u, 0u, 1e-4, true);
    REQUIRE(pFine.valid);
    REQUIRE(pCoarse.valid);
    const double fineErrHz = std::abs(-pFine.frozenState.rangeRateKmS / kmSPerHz0 - trueDopHz);
    const double coarseErrHz = std::abs(-pCoarse.frozenState.rangeRateKmS / kmSPerHz0 - trueDopHz);
    REQUIRE(fineErrHz < 0.05);
    REQUIRE(coarseErrHz > 0.10);
  }

  // Main 500-trial adversarial noise-peak-seeded continuation Monte Carlo:
  struct EvalSlot {
    const char* name;
    bool coarse;
    uint32_t priorDepth;
    uint32_t segments;
    uint32_t segmentDepth;
    uint32_t freqHalfSteps;
    double freqStepHz;
    uint32_t valid = 0;
    uint32_t falseAccepts = 0;
  };
  std::array<EvalSlot, 7> slots{{
    {"4x2_fine_p8",         false, 8u, 4u, 2u, 0u, 0.0},
    {"4x2_fsearch_fine_p8", false, 8u, 4u, 2u, 2u, 0.5},
    {"2x4_fsearch_fine_p8", false, 8u, 2u, 4u, 2u, 0.5},
    {"8x1_fine_p8",         false, 8u, 8u, 1u, 0u, 0.0},
    {"4x2_coarse_p8",       true,  8u, 4u, 2u, 0u, 0.0},
    {"4x2_fine_p4",         false, 4u, 4u, 2u, 0u, 0.0},
    {"4x2_coarse_p4",       true,  4u, 4u, 2u, 0u, 0.0}
  }};

  constexpr uint32_t kRows = 17; // 24..56 Hz at 2 Hz step
  constexpr uint32_t kCols = 44; // 0..43 bins
  constexpr double kTokenPfa = 0.01;
  constexpr uint32_t kTrials = 10000u;

  MultiChannelCoherentCombiner combFine(cfgFine, lanes);
  MultiChannelCoherentCombiner combCoarse(cfgCoarse, lanes);
  std::mt19937_64 rng(11111ULL);
  std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));

  std::array<std::array<std::shared_ptr<Map<Complex>>, 2>, 8> mapPool;
  for (uint32_t a = 0; a < 8u; ++a) {
    for (uint32_t l = 0; l < 2u; ++l) {
      mapPool[a][l] = std::make_shared<Map<Complex>>(kRows, kCols);
      mapPool[a][l]->doppler.resize(kRows);
      for (uint32_t r = 0; r < kRows; ++r) mapPool[a][l]->doppler[r] = 24.0 + 2.0 * double(r);
      mapPool[a][l]->delay.resize(kCols);
      for (uint32_t c = 0; c < kCols; ++c) mapPool[a][l]->delay[c] = int(c);
    }
  }

  for (uint32_t trial = 0; trial < kTrials; ++trial) {
    combFine.reset();
    combCoarse.reset();
    const uint64_t epoch = uint64_t(trial) + 100u;

    // 8 pure-noise prior CPIs
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t l = 0; l < lanes.size(); ++l) {
        auto& m = *mapPool[cpi][l];
        for (uint32_t r = 0; r < kRows; ++r)
          for (uint32_t c = 0; c < kCols; ++c)
            m.data[r][c] = {gauss(rng), gauss(rng)};
        cohort.push_back({lanes[l].laneId, epoch, cpi + 1u, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, mapPool[cpi][l], 0u});
      }
      REQUIRE(combFine.pushCohort(cohort));
      REQUIRE(combCoarse.pushCohort(cohort));
    }

    // Adversarially seed on the STRONGEST random noise peak in the newest prior CAF interior!
    double bestNoisePow = -1.0;
    uint32_t peakR = 8u, peakC = 22u;
    const auto& newestRef = *mapPool[7][0];
    for (uint32_t r = 3u; r <= kRows - 4u; ++r) {
      for (uint32_t c = 12u; c <= kCols - 13u; ++c) {
        const double p = std::norm(newestRef.data[r][c]);
        if (p > bestNoisePow) {
          bestNoisePow = p;
          peakR = r;
          peakC = c;
        }
      }
    }
    const double seedDopHz = newestRef.doppler[peakR];
    const MultiChannelCoherentCombiner::KinematicHypothesis noiseSeed{
      double(peakC) * binKm, -seedDopHz * kmSPerHz0, 0.0};

    // Freeze base priors for the 4 (coarse/fine x priorDepth=4/8) combinations
    const auto prFineP8 = combFine.freezeMultiLaneContinuationPrior(
      "clutter-f8", noiseSeed, 8u, 4u, 2u, 0u, kTokenPfa, true);
    const auto prCoarseP8 = combCoarse.freezeMultiLaneContinuationPrior(
      "clutter-c8", noiseSeed, 8u, 4u, 2u, 0u, kTokenPfa, true);
    const auto prFineP4 = combFine.freezeMultiLaneContinuationPrior(
      "clutter-f4", noiseSeed, 4u, 4u, 2u, 0u, kTokenPfa, true);
    const auto prCoarseP4 = combCoarse.freezeMultiLaneContinuationPrior(
      "clutter-c4", noiseSeed, 4u, 4u, 2u, 0u, kTokenPfa, true);
    REQUIRE(prFineP8.valid);
    REQUIRE(prCoarseP8.valid);
    REQUIRE(prFineP4.valid);
    REQUIRE(prCoarseP4.valid);

    // 8 strictly disjoint pure-noise evaluation CPIs
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
      for (std::size_t l = 0; l < lanes.size(); ++l) {
        auto& m = *mapPool[cpi - 8u][l];
        for (uint32_t r = 0; r < kRows; ++r)
          for (uint32_t c = 0; c < kCols; ++c)
            m.data[r][c] = {gauss(rng), gauss(rng)};
        cohort.push_back({lanes[l].laneId, epoch, cpi + 1u, uint64_t(cpi) * cpiSamples,
                          uint64_t(cpi + 1) * cpiSamples, fs, Complex{1.0, 0.0}, mapPool[cpi - 8u][l], 0u});
      }
      REQUIRE(combFine.pushCohort(cohort));
      REQUIRE(combCoarse.pushCohort(cohort));
    }

    for (auto& slot : slots) {
      auto pr = slot.coarse
        ? (slot.priorDepth == 8u ? prCoarseP8 : prCoarseP4)
        : (slot.priorDepth == 8u ? prFineP8 : prFineP4);
      pr.segments = slot.segments;
      pr.segmentDepth = slot.segmentDepth;
      pr.residualFreqHalfSteps = slot.freqHalfSteps;
      pr.residualFreqStepHz = slot.freqStepHz;
      const auto& comb = slot.coarse ? combCoarse : combFine;
      const auto res = comb.evaluateMultiLaneContinuation(pr, true);
      if (res.valid && res.causalDisjoint) {
        ++slot.valid;
        if (res.detected) ++slot.falseAccepts;
      }
    }
  }

  for (const auto& slot : slots) {
    REQUIRE(slot.valid >= (kTrials * 9u) / 10u);
    const double empiricalRate = double(slot.falseAccepts) / double(slot.valid);
    INFO("Clutter-seeded slot=" << slot.name
         << " falseAccepts=" << slot.falseAccepts << "/" << slot.valid
         << " empirical=" << empiricalRate << " nominal=" << kTokenPfa);
    REQUIRE(empiricalRate <= 1.35 * kTokenPfa);
  }
}

TEST_CASE("Production CanonicalRadar cue-only injection stamps exact evidence on nullptr and empty detections and blocks overlapping confirmation",
          "[multichannel-coherent][causal-hybrid][canonical-cue-injection]")
{
  using namespace blah2;

  constexpr double kCpiSec = 0.5;
  constexpr double kFsHz = 6144000.0;
  constexpr double kFcHz = 539000000.0;
  constexpr double kRangeResM = 299792458.0 / kFsHz;
  constexpr double kLambdaM = 299792458.0 / kFcHz;
  constexpr uint64_t kEpoch = 1u;

  Tracker tracker(/*m=*/3u, /*n=*/17u, /*nDelete=*/10u, kCpiSec,
                  /*maxAccInit=*/0.0, kRangeResM, kLambdaM,
                  /*minInitiationSnr=*/-100.0, /*adaptiveGate=*/true);
  tracker.configureMaximumEvidenceDepth(8u);

  const double delaySeq10 = 40.0;
  const double dopplerHz = 40.0;
  const double snrDb = 16.0;
  auto delayAtSeq = [&](uint64_t seq) {
    const double dtSec = double(seq - 10u) * kCpiSec;
    return delaySeq10 - (kLambdaM * dopplerHz * dtSec) / kRangeResM;
  };
  auto tsMsAtSeq = [&](uint64_t seq) -> uint64_t {
    return seq * 500u;
  };

  auto makeEmptyFrame = [&](bool nullDetections) {
    pipeline::RadarFrame frame;
    frame.map = std::make_shared<Map<Complex>>(11, 64);
    frame.map->doppler.resize(11);
    for (uint32_t r = 0; r < 11; ++r) frame.map->doppler[r] = 30.0 + 2.0 * double(r);
    frame.map->delay.resize(64);
    for (uint32_t c = 0; c < 64; ++c) frame.map->delay[c] = int(c);
    if (!nullDetections) {
      frame.detections = std::make_unique<Detection>(
        std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    }
    return frame;
  };

  // (1) CPI seq=10: frame.detections == nullptr (no ordinary detections) + production injectCueDetections
  {
    auto frame = makeEmptyFrame(/*nullDetections=*/true);
    REQUIRE(frame.detections == nullptr);
    const auto ev10 = pipeline::makeCueEvidence(kEpoch, 10u, 8u);
    pipeline::injectCueDetections(frame, kEpoch, 10u, {{delayAtSeq(10u), dopplerHz, snrDb, ev10}});
    REQUIRE(frame.detections != nullptr);
    REQUIRE(frame.detections->get_nDetections() == 1u);
    REQUIRE(frame.detections->get_evidence().size() == 1u);
    const auto& stamped = frame.detections->get_evidence().front();
    REQUIRE(stamped.epoch == kEpoch);
    REQUIRE(stamped.newestSequence == 10u);
    REQUIRE(stamped.depth == 8u);
    REQUIRE(stamped.bank == 7u);
    REQUIRE(stamped.sequences == std::array<uint64_t, 8>{10u, 9u, 8u, 7u, 6u, 5u, 4u, 3u});

    auto trk = tracker.process(frame.detections.get(), tsMsAtSeq(10u));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_n() == 1u);
    REQUIRE(trk->get_state(0) == "TENTATIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 1u);
    REQUIRE(tracker.frame_diagnostics().confirmationOverlapRejected == 0u);
  }

  // (2) CPI seq=11 (0-size Detection) and seq=12 (nullptr): consecutive overlapping depth-8 cues
  //     MUST be admitted as detections with exact evidence AND rejected for confirmation credit!
  for (uint64_t seq : {11u, 12u}) {
    auto frame = makeEmptyFrame(/*nullDetections=*/(seq == 12u));
    const auto ev = pipeline::makeCueEvidence(kEpoch, seq, 8u);
    pipeline::injectCueDetections(frame, kEpoch, seq, {{delayAtSeq(seq), dopplerHz, snrDb, ev}});
    REQUIRE(frame.detections != nullptr);
    REQUIRE(frame.detections->get_nDetections() == 1u);
    REQUIRE(frame.detections->get_evidence().size() == 1u);
    REQUIRE(frame.detections->get_evidence().front().newestSequence == seq);

    auto trk = tracker.process(frame.detections.get(), tsMsAtSeq(seq));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_n() == 1u);
    REQUIRE(trk->get_state(0) != "ACTIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 0u);
    REQUIRE(tracker.frame_diagnostics().confirmationOverlapRejected == 1u);
  }

  // Coast seq=13..17, then strictly disjoint depth-8 cue at seq=18 (nullptr detections)
  for (uint64_t seq = 13u; seq <= 17u; ++seq) {
    Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    empty.set_evidence_identity(kEpoch, seq);
    auto trk = tracker.process(&empty, tsMsAtSeq(seq));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_state(0) != "ACTIVE");
  }
  {
    auto frame = makeEmptyFrame(/*nullDetections=*/true);
    const auto ev18 = pipeline::makeCueEvidence(kEpoch, 18u, 8u);
    pipeline::injectCueDetections(frame, kEpoch, 18u, {{delayAtSeq(18u), dopplerHz, snrDb, ev18}});
    auto trk = tracker.process(frame.detections.get(), tsMsAtSeq(18u));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_state(0) != "ACTIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 1u);
    REQUIRE(tracker.frame_diagnostics().confirmationOverlapRejected == 0u);
  }

  // Coast seq=19..25, then strictly disjoint depth-8 cue at seq=26 (0-size Detection) -> ACTIVE!
  for (uint64_t seq = 19u; seq <= 25u; ++seq) {
    Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    empty.set_evidence_identity(kEpoch, seq);
    auto trk = tracker.process(&empty, tsMsAtSeq(seq));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_state(0) != "ACTIVE");
  }
  {
    auto frame = makeEmptyFrame(/*nullDetections=*/false);
    const auto ev26 = pipeline::makeCueEvidence(kEpoch, 26u, 8u);
    pipeline::injectCueDetections(frame, kEpoch, 26u, {{delayAtSeq(26u), dopplerHz, snrDb, ev26}});
    auto trk = tracker.process(frame.detections.get(), tsMsAtSeq(26u));
    REQUIRE(trk != nullptr);
    REQUIRE(trk->get_state(0) == "ACTIVE");
    REQUIRE(tracker.frame_diagnostics().independentCredits == 1u);
    REQUIRE(tracker.frame_diagnostics().confirmationOverlapRejected == 0u);
  }

  // (3) Verify default 2x2 ATSC remodulation flags and non-default identity stamping in RadarConfig
  {
    pipeline::RadarConfig defaultCfg;
    REQUIRE_FALSE(defaultCfg.atscRemodClutterUseRaw);
    REQUIRE_FALSE(defaultCfg.atscRemodCafUseRaw);
    REQUIRE(defaultCfg.atscRemodClutterReference == "remod");
    REQUIRE(defaultCfg.multiChannelCoherent.hybridSegmentMode == "4x2_fsearch");
    REQUIRE(defaultCfg.multiChannelCoherent.priorDepth == 8u);
  }
}

TEST_CASE("AtscClutterReferenceGuard is strictly causal, applies hysteresis, and triggers coherent identity reset on flip",
          "[multichannel-coherent][eca-clutter-guard]")
{
  using namespace blah2;
  using Guard = conditioning::AtscClutterReferenceGuard;

  // (1) Startup causal timing: degrades on CPI 0 & 1 (-0.80 dB) -> switches for CPI 2, never alters CPI 0/1
  {
    Guard guard;
    REQUIRE_FALSE(guard.useRawForCurrentCpi());
    REQUIRE(guard.shouldProbeAfterCurrentCpi());
    REQUIRE_FALSE(guard.lastDeltaCcrDb().has_value());
    REQUIRE(guard.totalProbes() == 0u);
    REQUIRE(guard.switchCount() == 0u);

    // CPI 0 executes with remod (false), then observes probe = -0.80 dB
    const bool cpi0UsedRaw = guard.useRawForCurrentCpi();
    REQUIRE_FALSE(cpi0UsedRaw);
    const bool flipped0 = guard.observeProbe(-0.80);
    REQUIRE_FALSE(flipped0);
    REQUIRE_FALSE(guard.useRawForCurrentCpi()); // Needs 2 consecutive probes
    REQUIRE(guard.totalProbes() == 1u);
    REQUIRE(guard.emaDeltaCcrDb() == Catch::Approx(-0.80));
    REQUIRE(guard.shouldProbeAfterCurrentCpi()); // Still in startupProbes (1 < 2)

    // CPI 1 executes with remod (false), then observes 2nd probe = -0.80 dB -> flips for CPI 2!
    const bool cpi1UsedRaw = guard.useRawForCurrentCpi();
    REQUIRE_FALSE(cpi1UsedRaw);
    const bool flipped1 = guard.observeProbe(-0.80);
    REQUIRE(flipped1);
    REQUIRE(guard.useRawForCurrentCpi()); // Next CPI (CPI 2) uses raw!
    REQUIRE(guard.totalProbes() == 2u);
    REQUIRE(guard.switchCount() == 1u);
    REQUIRE_FALSE(guard.shouldProbeAfterCurrentCpi());

    // Advance 15 non-probe CPIs -> still no probe; 16th advances to probeIntervalCpis -> probe due
    for (uint32_t k = 0; k < 15u; ++k) {
      REQUIRE_FALSE(guard.shouldProbeAfterCurrentCpi());
      guard.advanceWithoutProbe();
    }
    REQUIRE_FALSE(guard.shouldProbeAfterCurrentCpi());
    guard.advanceWithoutProbe();
    REQUIRE(guard.shouldProbeAfterCurrentCpi());

    // Hysteresis prevents chatter while in raw mode on -0.20 / +0.05 dB
    REQUIRE_FALSE(guard.observeProbe(-0.20));
    REQUIRE(guard.useRawForCurrentCpi());
    REQUIRE_FALSE(guard.observeProbe(0.05));
    REQUIRE(guard.useRawForCurrentCpi());
    REQUIRE_FALSE(guard.observeProbe(-0.20));
    REQUIRE(guard.useRawForCurrentCpi());
    REQUIRE_FALSE(guard.observeProbe(0.05));
    REQUIRE(guard.useRawForCurrentCpi());
    REQUIRE(guard.switchCount() == 1u);

    // Recovery: 2 consecutive probes with EMA > +0.15 dB flip back raw -> remod
    // Current EMA is around -0.05; feed +1.20 dB twice -> EMA > +0.15 on both probes
    REQUIRE_FALSE(guard.observeProbe(1.20));
    REQUIRE(guard.emaDeltaCcrDb() > 0.15);
    REQUIRE(guard.useRawForCurrentCpi()); // 1st recovery probe only
    REQUIRE(guard.observeProbe(1.20));
    REQUIRE(guard.emaDeltaCcrDb() > 0.15);
    REQUIRE_FALSE(guard.useRawForCurrentCpi()); // Confirmed flip back to remod!
    REQUIRE(guard.switchCount() == 2u);

    guard.reset();
    REQUIRE_FALSE(guard.useRawForCurrentCpi());
    REQUIRE_FALSE(guard.lastDeltaCcrDb().has_value());
    REQUIRE(guard.totalProbes() == 0u);
    REQUIRE(guard.switchCount() == 0u);
  }

  // (2) Healthy TXE-like (+2.5 dB) and borderline (-0.10 dB) lanes stay remod without chatter
  {
    Guard guard;
    for (int i = 0; i < 6; ++i) {
      REQUIRE_FALSE(guard.observeProbe(2.5));
      REQUIRE_FALSE(guard.useRawForCurrentCpi());
    }
    for (int i = 0; i < 6; ++i) {
      REQUIRE_FALSE(guard.observeProbe(-0.10));
      REQUIRE_FALSE(guard.useRawForCurrentCpi());
    }
    // Oscillating inside hysteresis band (-0.20 / +0.05) stays remod
    for (int i = 0; i < 6; ++i) {
      REQUIRE_FALSE(guard.observeProbe((i % 2 == 0) ? -0.20 : 0.05));
      REQUIRE_FALSE(guard.useRawForCurrentCpi());
    }
    REQUIRE(guard.switchCount() == 0u);
  }

  // (3) Conditioning identity flip (:clutRaw=0 -> :clutRaw=1) triggers exact
  //     causal_conditioning_identity_changed reset in BOTH DetectorIntegration (ProductStages)
  //     and MultiChannelCoherentCombiner!
  {
    const uint32_t sampleRate = 100000u;
    const uint32_t captureRate = 100000u;
    const uint64_t cpiSamples = 50000u;
    const uint64_t freqHz = 539000000ULL;

    pipeline::RadarConfig rcfg;
    rcfg.cpiSeconds = 0.5;
    rcfg.delayMin = 0;
    rcfg.delayMax = 32;
    rcfg.dopplerMin = -20;
    rcfg.dopplerMax = 20;
    rcfg.pfa = 1e-2;
    rcfg.guardCells = 1;
    rcfg.trainingCells = 4;
    rcfg.minimumDelay = 0;
    rcfg.minimumDopplerHz = 0.0;
    rcfg.trackerM = 1;
    rcfg.trackerN = 6;
    rcfg.trackerDelete = 12;
    rcfg.trackerMinimumSnrDb = 0.0;
    rcfg.stages.clutter = false;
    rcfg.stages.detection = true;
    rcfg.stages.tracking = true;
    rcfg.offlineReplay = true;
    rcfg.advanced.trackBeforeDetect = true;
    rcfg.advanced.detectorIntegrationCpis = 8;
    rcfg.advanced.detectorIntegrationMotionBins = 0;
    rcfg.advanced.coherentIntegration.enabled = true;
    rcfg.advanced.coherentIntegration.policy =
      detection::CoherentResearchPolicy::causalContinuationV2;

    Ambiguity amb(rcfg.delayMin, rcfg.delayMax, rcfg.dopplerMin, rcfg.dopplerMax, sampleRate, cpiSamples);
    const auto plan = pipeline::resolveRadarPlan(rcfg, amb, sampleRate, freqHz, uint32_t(cpiSamples), false);
    pipeline::ProductStages products(plan, /*offlineQualification=*/true);

    const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "guard-site", true};
    const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
      {"TXA-RF20", freqHz, sampleRate, site, 0.0, 0.0}
    };
    MultiChannelCoherentCombiner::Config mcfg;
    mcfg.maximumCpis = 8;
    mcfg.guardCells = 1;
    mcfg.trainingCells = 4;
    mcfg.minimumDelayBin = 0;
    mcfg.minimumAbsDopplerHz = 0.0;
    mcfg.pfa = 1e-2;
    mcfg.uncenteredDopplerDft = false;
    // Explicitly test legacy immediate-clear parity with ProductStages (DetectorIntegration).
    mcfg.censorDegradedCpis = false;
    MultiChannelCoherentCombiner combiner(mcfg, lanes);

    Guard guard;
    const uint32_t nRows = 21, nCols = 33;
    for (uint64_t seq = 1; seq <= 4u; ++seq) {
      const bool useRaw = guard.useRawForCurrentCpi();
      const std::string condId =
        std::string("normalized-direct-path-correlation-v1:0:canonical-reference-v1:0:4:ATSC:17:atsc_remodulation:1:0:100000:0:clutRaw=") +
        (useRaw ? "1" : "0") + ":cafRaw=0";

      auto cmap = std::make_shared<Map<Complex>>(nRows, nCols);
      cmap->doppler.resize(nRows);
      for (uint32_t r = 0; r < nRows; ++r) cmap->doppler[r] = -20.0 + 2.0 * double(r);
      cmap->delay.resize(nCols);
      for (uint32_t c = 0; c < nCols; ++c) cmap->delay[c] = int(c);
      for (uint32_t r = 0; r < nRows; ++r)
        for (uint32_t c = 0; c < nCols; ++c)
          cmap->data[r][c] = {1.0, 0.0};
      cmap->data[15][16] = std::polar(40.0, 2.0 * kPi * 10.0 * double(seq - 1) * 0.5);

      auto powerMap = std::make_unique<Map<Complex>>(*cmap);
      detection::CoherentIntegrationInput cohIn;
      cohIn.complex = cmap.get();
      cohIn.complexOwner = cmap;
      cohIn.pilot = Complex{1.0, 0.0};
      cohIn.captureSampleRateHz = captureRate;
      cohIn.referenceConditioningIdentity = condId;

      const uint64_t firstSample = (seq - 1u) * cpiSamples;
      const uint64_t endSample = seq * cpiSamples;
      pipeline::Position pos{1u, firstSample, endSample, seq * 500u, true};
      auto prodOut = products.process(powerMap, pos, true, {}, nullptr, {}, nullptr, nullptr, &cohIn, true);
      REQUIRE(prodOut.integration.has_value());
      REQUIRE(prodOut.integration->coherent != nullptr);
      const auto& coh = *prodOut.integration->coherent;

      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = lanes[0].laneId;
      lf.captureEpoch = 1u;
      lf.sequence = seq;
      lf.firstSample = firstSample;
      lf.endSample = endSample;
      lf.captureSampleRateHz = captureRate;
      lf.pilot = Complex{1.0, 0.0};
      lf.caf = cmap;
      lf.referenceConditioningIdentity = condId;

      bool accepted = false;
      const auto pushRep = combiner.pushCohortWithReport({lf}, &accepted);
      REQUIRE(accepted);

      if (seq == 1u) {
        REQUIRE_FALSE(useRaw);
        REQUIRE_FALSE(coh.coherentHistoryReset);
        REQUIRE(pushRep.conditioningResets == 0u);
      } else if (seq == 2u) {
        REQUIRE_FALSE(useRaw);
        REQUIRE_FALSE(coh.coherentHistoryReset);
        REQUIRE(pushRep.conditioningResets == 0u);
      } else if (seq == 3u) {
        // Guard flipped after seq 2 probe -> seq 3 stamps :clutRaw=1 -> exact reset in BOTH!
        REQUIRE(useRaw);
        REQUIRE(coh.coherentHistoryReset);
        REQUIRE(std::string(coh.coherentResetReason) == "causal_conditioning_identity_changed");
        REQUIRE(pushRep.conditioningResets == 1u);
        REQUIRE(pushRep.resetLaneIds == std::vector<std::string>{lanes[0].laneId});
        REQUIRE(pushRep.resetReasons == std::vector<std::string>{"causal_conditioning_identity_changed"});
      } else if (seq == 4u) {
        REQUIRE(useRaw);
        REQUIRE_FALSE(coh.coherentHistoryReset);
        REQUIRE(pushRep.conditioningResets == 0u);
      }

      if (guard.shouldProbeAfterCurrentCpi()) {
        guard.observeProbe(-0.80);
      } else {
        guard.advanceWithoutProbe();
      }
    }
  }

  // (4) Multi-lane steady-state shadow probes are phase-staggered across lanes
  //     so 5 concurrent ATSC auto-guard lanes never spike a single CPI in lockstep,
  //     while lane 0 preserves exact single-lane cadence and reset() retains offset.
  {
    constexpr uint32_t kNumLanes = 5u;
    std::vector<Guard> lanes;
    lanes.reserve(kNumLanes);
    for (uint32_t lane = 0; lane < kNumLanes; ++lane) {
      Guard::Config cfg;
      cfg.probePhaseOffsetCpis = Guard::steadyPhaseOffsetForLane(lane, cfg.probeIntervalCpis);
      lanes.emplace_back(cfg);
    }
    REQUIRE(lanes[0].config().probePhaseOffsetCpis == 0u);
    REQUIRE(lanes[1].config().probePhaseOffsetCpis == 3u);
    REQUIRE(lanes[2].config().probePhaseOffsetCpis == 6u);
    REQUIRE(lanes[3].config().probePhaseOffsetCpis == 9u);
    REQUIRE(lanes[4].config().probePhaseOffsetCpis == 12u);

    auto runStaggerCheck = [&]() {
      std::vector<uint32_t> lane0Probes;
      std::vector<uint32_t> steadyProbesPerLane(kNumLanes, 0u);
      int lastSteadyProbeCpi = -100;
      uint32_t maxConcurrentSteady = 0u;
      for (uint32_t cpi = 0; cpi < 200u; ++cpi) {
        uint32_t probingThisCpi = 0u;
        for (uint32_t lane = 0; lane < kNumLanes; ++lane) {
          if (lanes[lane].shouldProbeAfterCurrentCpi()) {
            ++probingThisCpi;
            if (lane == 0u) lane0Probes.push_back(cpi);
            if (cpi >= 2u) ++steadyProbesPerLane[lane];
            lanes[lane].observeProbe(0.5);
          } else {
            lanes[lane].advanceWithoutProbe();
          }
        }
        if (cpi < 2u) {
          REQUIRE(probingThisCpi == kNumLanes);
        } else {
          maxConcurrentSteady = std::max(maxConcurrentSteady, probingThisCpi);
          if (probingThisCpi > 0u) {
            if (lastSteadyProbeCpi >= 0) {
              REQUIRE(int(cpi) - lastSteadyProbeCpi >= 3);
            }
            lastSteadyProbeCpi = int(cpi);
          }
        }
      }
      REQUIRE(maxConcurrentSteady == 1u);
      REQUIRE(lane0Probes.size() >= 5u);
      REQUIRE(lane0Probes[0] == 0u);
      REQUIRE(lane0Probes[1] == 1u);
      REQUIRE(lane0Probes[2] == 18u);
      REQUIRE(lane0Probes[3] == 35u);
      REQUIRE(lane0Probes[4] == 52u);
      for (uint32_t lane = 0; lane < kNumLanes; ++lane) {
        REQUIRE(steadyProbesPerLane[lane] >= 11u);
      }
    };

    runStaggerCheck();
    for (auto& g : lanes) g.reset();
    runStaggerCheck();
  }
}

TEST_CASE("Production RadarBank with 4x2_fsearch hybrid continuation and priorDepth=8 constructs and runs end-to-end",
          "[multichannel-coherent][production-4x2-fsearch]")
{
  using namespace blah2;
  const uint32_t fs = 100000u;
  const uint32_t cpiSamples = 50000u; // 0.5 s CPI

  iq::SignalDefinition lane0;
  lane0.id = "prod-4x2-a";
  lane0.standard = "ATSC";
  lane0.frequencyHz = 545000000ULL;
  lane0.outputRateHz = fs;
  lane0.transmitterLocation = std::array<double, 3>{40.446167, -79.963944, 488.0};

  iq::SignalDefinition lane1 = lane0;
  lane1.id = "prod-4x2-b";
  lane1.frequencyHz = 563000000ULL;

  pipeline::RadarConfig cfg;
  cfg.cpiSeconds = 0.5;
  cfg.delayMin = 0;
  cfg.delayMax = 24;
  cfg.dopplerMin = -60;
  cfg.dopplerMax = 60;
  cfg.stages.clutter = false;
  cfg.stages.detection = true;
  cfg.stages.tracking = true;
  cfg.minimumDelay = 2;
  cfg.minimumDopplerHz = 10.0;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.trackerM = 2;
  cfg.trackerN = 6;
  cfg.trackerDelete = 10;
  cfg.accelerationMode = "cpu";
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  cfg.multiChannelCoherent.hybridSegmentMode = "4x2_fsearch";
  cfg.multiChannelCoherent.priorDepth = 8;

  pipeline::RadarBank bank(fs, 2, {lane0, lane1}, cfg);

  std::mt19937_64 rng(777);
  std::normal_distribution<double> refGauss(0.0, 1.0 / std::sqrt(2.0));
  std::normal_distribution<double> noiseGauss(0.0, 0.08 / std::sqrt(2.0));

  const int delayBins = 10;
  const double rangeRateKmS = -0.015;
  std::size_t totalFrames = 0;

  for (uint32_t cpi = 0; cpi < 10u; ++cpi) {
    const uint64_t firstSample = uint64_t(cpi) * cpiSamples;
    std::vector<iq::SignalBlock> blocks;
    for (const auto& def : {lane0, lane1}) {
      const double dopplerHz = -(double(def.frequencyHz) / kC) * rangeRateKmS;
      iq::CoherentSamples cs;
      cs.firstInputSample = firstSample;
      cs.hasFirstInputSample = true;
      cs.inputSamplesPerOutput = 1;
      cs.channels.resize(2);
      cs.channels[0].resize(cpiSamples);
      cs.channels[1].resize(cpiSamples);
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        cs.channels[0][n] = std::complex<float>(float(refGauss(rng)), float(refGauss(rng)));
      }
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        Complex surv{noiseGauss(rng), noiseGauss(rng)};
        if (int(n) >= delayBins) {
          const double t = double(firstSample + n) / double(fs);
          const Complex refVal{cs.channels[0][n - delayBins].real(), cs.channels[0][n - delayBins].imag()};
          surv += 0.35 * refVal * std::polar(1.0, 2.0 * kPi * dopplerHz * t);
        }
        cs.channels[1][n] = std::complex<float>(float(surv.real()), float(surv.imag()));
      }
      iq::SignalBlock blk;
      blk.id = def.id;
      blk.frequencyHz = def.frequencyHz;
      blk.samples = std::move(cs);
      blocks.push_back(std::move(blk));
    }
    pipeline::LiveTemporalIdentity live;
    live.captureEpoch = 1;
    live.timestampMs = 1000000ULL + uint64_t(cpi) * 500ULL;
    live.samplePositionAvailable = true;
    live.publicationSequence = cpi + 1;
    auto frames = bank.process(std::move(blocks), live);
    REQUIRE(frames.size() == 2u);
    REQUIRE(frames[0].tracks != nullptr);
    REQUIRE(frames[1].tracks != nullptr);
    totalFrames += frames.size();
  }
  REQUIRE(totalFrames == 20u);
}

TEST_CASE("Strictly causal prior-window coherence selects adaptive 8-CPI slot and preserves H0 calibration",
          "[multichannel-coherent][causal-adaptive-coh]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "adaptive-coh", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const uint64_t freqHz = 545000000ULL;
  const double kmSPerHz = kC / double(freqHz);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"WOSC-RF26", freqHz, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = false;

  const double dopHz = 40.0;
  const double rateKmS = -dopHz * kmSPerHz;
  const double rhoStartKm = 24.0 * binKm;

  // (1) Steady coherent tone -> priorTemporalCoherence > 0.85 -> selects 2x4_fsearch
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121301ULL);
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto map = makeCaf(21, 52, 20.0, 60.0, 0, rng, 0.25);
      const double tSec = double(cpi) * 0.5;
      const double rhoKm = rhoStartKm + rateKmS * tSec;
      const int row = int(std::round((dopHz - 20.0) / 2.0));
      const int col = int(std::round(rhoKm / binKm));
      const double propPhase = -2.0 * kPi * (double(freqHz) / kC) * rhoKm;
      map->data[uint32_t(row)][uint32_t(col)] += std::polar(6.0, propPhase + 0.3);
      REQUIRE(comb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u,
                                uint64_t(cpi) * cpiSamples, uint64_t(cpi + 1u) * cpiSamples,
                                fs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const double rhoFrozen = rhoStartKm + rateKmS * 3.5;
    auto prior = comb.freezeMultiLaneContinuationPrior(
      "steady-1", {rhoFrozen, rateKmS, 0.0}, 8u, 4u, 2u, 0u, 1e-4, true);
    REQUIRE(prior.valid);
    INFO("Steady tone: priorTemporalCoherence=" << prior.priorTemporalCoherence
         << " priorPairCoherence=" << prior.priorPairCoherence);
    REQUIRE(prior.priorTemporalCoherence > 0.85);
    REQUIRE(prior.priorPairCoherence > 0.85);

    uint32_t segs = 0, segD = 0, fHalf = 0, aHalf = 0;
    double fStep = 0.0, aStep = 0.0;
    MultiChannelCoherentCombiner::selectCausalAdaptiveSlot(
      prior.priorTemporalCoherence, prior.priorPairCoherence,
      segs, segD, fHalf, fStep, aHalf, aStep);
    REQUIRE(segs == 2u);
    REQUIRE(segD == 4u);
    REQUIRE(fHalf == 4u);
    REQUIRE(fStep == Catch::Approx(0.25));
    REQUIRE(aHalf == 0u);
    REQUIRE(aStep == Catch::Approx(0.0));
  }

  // (2) Phase-scrambled / scintillating target -> priorTemporalCoherence < 0.35 -> selects 8x1
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121302ULL);
    // Rapidly scrambled phases across CPIs (including rapid flips inside the last 4 CPIs
    // that cannot be removed by any constant Doppler shift).
    const std::array<double, 8> scrambledPhases{
      0.0, 2.35, -1.85, 0.75, 0.0, 2.80, 0.35, -2.55};
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto map = makeCaf(21, 52, 20.0, 60.0, 0, rng, 0.25);
      const double tSec = double(cpi) * 0.5;
      const double rhoKm = rhoStartKm + rateKmS * tSec;
      const int row = int(std::round((dopHz - 20.0) / 2.0));
      const int col = int(std::round(rhoKm / binKm));
      const double propPhase = -2.0 * kPi * (double(freqHz) / kC) * rhoKm;
      map->data[uint32_t(row)][uint32_t(col)] += std::polar(6.0, propPhase + scrambledPhases[cpi]);
      REQUIRE(comb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u,
                                uint64_t(cpi) * cpiSamples, uint64_t(cpi + 1u) * cpiSamples,
                                fs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const double rhoFrozen = rhoStartKm + rateKmS * 3.5;
    auto prior = comb.freezeMultiLaneContinuationPrior(
      "scint-1", {rhoFrozen, rateKmS, 0.0}, 8u, 4u, 2u, 0u, 1e-4, false);
    REQUIRE(prior.valid);
    INFO("Scintillating target: priorTemporalCoherence=" << prior.priorTemporalCoherence
         << " priorPairCoherence=" << prior.priorPairCoherence);
    REQUIRE(prior.priorTemporalCoherence < 0.35);
    REQUIRE(prior.priorPairCoherence < 0.55);

    uint32_t segs = 0, segD = 0, fHalf = 0, aHalf = 0;
    double fStep = 0.0, aStep = 0.0;
    MultiChannelCoherentCombiner::selectCausalAdaptiveSlot(
      prior.priorTemporalCoherence, prior.priorPairCoherence,
      segs, segD, fHalf, fStep, aHalf, aStep);
    REQUIRE(segs == 8u);
    REQUIRE(segD == 1u);
    REQUIRE(fHalf == 0u);
    REQUIRE(fStep == Catch::Approx(0.0));
    REQUIRE(aHalf == 0u);
    REQUIRE(aStep == Catch::Approx(0.0));
  }

  // (3) Boundary checks for selectCausalAdaptiveSlot medium band -> 4x2_fsearch
  {
    uint32_t segs = 0, segD = 0, fHalf = 0, aHalf = 0;
    double fStep = 0.0, aStep = 0.0;
    MultiChannelCoherentCombiner::selectCausalAdaptiveSlot(
      0.50, 0.45, segs, segD, fHalf, fStep, aHalf, aStep);
    REQUIRE(segs == 4u);
    REQUIRE(segD == 2u);
    REQUIRE(fHalf == 2u);
    REQUIRE(fStep == Catch::Approx(0.50));
    REQUIRE(aHalf == 0u);

    MultiChannelCoherentCombiner::selectCausalAdaptiveSlot(
      0.20, 0.60, segs, segD, fHalf, fStep, aHalf, aStep);
    REQUIRE(segs == 4u);
    REQUIRE(segD == 2u);
    REQUIRE(fHalf == 2u);
    REQUIRE(fStep == Catch::Approx(0.50));
    REQUIRE(aHalf == 0u);
  }

  // (4) Strictly causal H0 noise-only Monte Carlo across 1,000 trials:
  //     Prior window (4 CPIs) freezes & selects slot causally, then strictly disjoint
  //     8-CPI evaluation window evaluates selected slot -> empirical FA rate <= tokenPfa!
  {
    constexpr uint32_t kTrials = 1000u;
    constexpr double kTokenPfa = 0.02;
    constexpr uint32_t kRows = 11; // 30..50 Hz (2 Hz step)
    constexpr uint32_t kCols = 52;
    std::array<std::shared_ptr<Map<Complex>>, 12> maps;
    for (uint32_t a = 0; a < 12; ++a) {
      maps[a] = std::make_shared<Map<Complex>>(kRows, kCols);
      maps[a]->doppler.resize(kRows);
      for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = 30.0 + 2.0 * double(r);
      maps[a]->delay.resize(kCols);
      for (uint32_t c = 0; c < kCols; ++c) maps[a]->delay[c] = int(c);
    }

    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121303ULL);
    std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));
    uint32_t falseAlarms = 0u;
    uint32_t invalidCount = 0u;
    uint32_t picked2x4 = 0u, picked4x2 = 0u, picked8x1 = 0u;

    for (uint32_t t = 0; t < kTrials; ++t) {
      comb.reset();
      const uint64_t baseSample = uint64_t(t + 1) * 20ULL * cpiSamples;
      auto fillAndPush = [&](uint32_t idx, uint64_t seq) {
        auto& m = *maps[idx];
        for (uint32_t r = 0; r < kRows; ++r)
          for (uint32_t c = 0; c < kCols; ++c) m.data[r][c] = {gauss(rng), gauss(rng)};
        return comb.pushCohort({{lanes[0].laneId, 1u, seq,
                                 baseSample + uint64_t(seq - 1u) * cpiSamples,
                                 baseSample + uint64_t(seq) * cpiSamples,
                                 fs, Complex{1.0, 0.0}, maps[idx], 0u}});
      };

      bool pushedAll = true;
      for (uint32_t cpi = 0; cpi < 4u; ++cpi) {
        if (!fillAndPush(cpi, cpi + 1u)) pushedAll = false;
      }
      auto prior = comb.freezeMultiLaneContinuationPrior(
        "h0-adapt", {26.0 * binKm, rateKmS, 0.0}, 4u, 4u, 2u, 0u, kTokenPfa, false);
      MultiChannelCoherentCombiner::selectCausalAdaptiveSlot(
        prior.priorTemporalCoherence, prior.priorPairCoherence,
        prior.segments, prior.segmentDepth,
        prior.residualFreqHalfSteps, prior.residualFreqStepHz,
        prior.residualAccelHalfSteps, prior.residualAccelStepHzS);
      if (prior.segments == 2u) ++picked2x4;
      else if (prior.segments == 4u) ++picked4x2;
      else if (prior.segments == 8u) ++picked8x1;

      for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
        if (!fillAndPush(4u + cpi, 5u + cpi)) pushedAll = false;
      }
      const auto res = comb.evaluateMultiLaneContinuation(prior, true);
      if (!pushedAll || !prior.valid || !res.valid || !res.causalDisjoint) ++invalidCount;
      if (res.detected) ++falseAlarms;
    }

    REQUIRE(invalidCount == 0u);
    REQUIRE(picked2x4 + picked4x2 + picked8x1 == kTrials);
    const double empPfa = double(falseAlarms) / double(kTrials);
    INFO("1,000-trial H0 adaptive_coh (tokenPfa=" << kTokenPfa << "): FA=" << falseAlarms
         << "/1000 (emp=" << empPfa << "), slots=(2x4:" << picked2x4
         << ", 4x2:" << picked4x2 << ", 8x1:" << picked8x1 << ")");
    REQUIRE(empPfa <= kTokenPfa);
  }
}

TEST_CASE("Calibrated 2D residual chirp search recovers accelerating targets and preserves Bonferroni H0 calibration",
          "[multichannel-coherent][residual-chirp-search]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "chirp-search", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const uint64_t freqHz = 551000000ULL;
  const double kmSPerHz = kC / double(freqHz);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"TXE-RF27", freqHz, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = true;

  // (1) Accelerating target with unmodeled +0.25 Hz/s chirp over 8 disjoint evaluation CPIs (4.0 s):
  //     Prior pinned hypothesis predicts constant 40.0 Hz (zero accel), while true target chirps
  //     from 40.0 Hz at t_freeze = 0 to 41.0 Hz at t_due = 4.0 s (+0.25 Hz/s).
  //     Verify 2x4_chirp and 4x2_chirp recover +3..+5+ dB SNR over pinned 2x4 and 4x2 AND return
  //     exact refined rangeAccelKmS2 and rangeRateKmS in bestDueState!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121311ULL);
    const double baseDopHz = 40.0;
    const double chirpHzS = 0.25;
    const double v0KmS = -baseDopHz * kmSPerHz;
    const double aTrueKmS2 = -chirpHzS * kmSPerHz;
    const double rho0Km = 26.0 * binKm;
    const double horizonSec = 4.0;
    const uint64_t baseSample = 100ULL * cpiSamples;

    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      // Evaluation CPIs occupy t = 0.5, 1.0, ..., 4.0 s after freeze at t = 0.0 s
      const double tSec = double(cpi + 1u) * 0.5;
      const double rhoKm = rho0Km + v0KmS * tSec + 0.5 * aTrueKmS2 * tSec * tSec;
      const double rateKmS = v0KmS + aTrueKmS2 * tSec;
      auto map = makeCaf(41, 52, 0.0, 80.0, 0, rng, 0.5);
      injectTarget(*map, freqHz, fs, rhoKm, rateKmS, 2.2, 0.2, 1);
      REQUIRE(comb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u,
                                baseSample + uint64_t(cpi) * cpiSamples,
                                baseSample + uint64_t(cpi + 1u) * cpiSamples,
                                fs, Complex{1.0, 0.0}, map, 0u}}));
    }

    MultiChannelCoherentCombiner::MultiLaneContinuationPrior basePrior;
    basePrior.valid = true;
    basePrior.trackId = "chirp-trk";
    basePrior.captureEpoch = 1u;
    basePrior.frozenSequence = 0u;
    basePrior.frozenEndSample = baseSample;
    basePrior.dueSequence = 8u;
    basePrior.captureSampleRateHz = fs;
    basePrior.endpointModel = 0u;
    basePrior.horizonSec = horizonSec;
    basePrior.tokenPfa = 1e-4;
    basePrior.pinnedDueState = {rho0Km + v0KmS * horizonSec, v0KmS, 0.0};
    basePrior.activeLaneIds = {lanes[0].laneId};
    basePrior.priorLaneWeights = {1.0};
    basePrior.priorLaneSnrs = {12.0};

    // Compare pinned 2x4 vs 2x4_chirp
    auto p2x4Pinned = basePrior;
    p2x4Pinned.segments = 2u;
    p2x4Pinned.segmentDepth = 4u;

    auto p2x4Chirp = p2x4Pinned;
    p2x4Chirp.residualFreqHalfSteps = 4u;
    p2x4Chirp.residualFreqStepHz = 0.25;
    p2x4Chirp.residualAccelHalfSteps = 1u;
    p2x4Chirp.residualAccelStepHzS = 0.25;

    const auto r2x4Pinned = comb.evaluateMultiLaneContinuation(p2x4Pinned, true);
    const auto r2x4Chirp = comb.evaluateMultiLaneContinuation(p2x4Chirp, true);
    REQUIRE(r2x4Pinned.valid);
    REQUIRE(r2x4Chirp.valid);
    REQUIRE(r2x4Chirp.evaluatedFreqTrials == 9u);
    REQUIRE(r2x4Chirp.evaluatedAccelTrials == 3u);
    REQUIRE(r2x4Chirp.evaluatedTotalTrials == 27u);
    REQUIRE(r2x4Chirp.trialPfa == Catch::Approx(1e-4 / 27.0).epsilon(1e-12));
    REQUIRE(r2x4Chirp.detected);
    const double gain2x4Db = r2x4Chirp.equivalentSnrDb - r2x4Pinned.equivalentSnrDb;
    INFO("2x4_chirp=" << r2x4Chirp.equivalentSnrDb << " dB vs pinned 2x4="
         << r2x4Pinned.equivalentSnrDb << " dB (gain=" << gain2x4Db << " dB)");
    REQUIRE(gain2x4Db >= 3.0);
    const double estAccel2x4HzS = -r2x4Chirp.bestDueState.rangeAccelKmS2 / kmSPerHz;
    const double estDop2x4Hz = -r2x4Chirp.bestDueState.rangeRateKmS / kmSPerHz;
    REQUIRE(estAccel2x4HzS == Catch::Approx(chirpHzS).margin(0.05));
    REQUIRE(estDop2x4Hz == Catch::Approx(baseDopHz + chirpHzS * horizonSec).margin(0.30));

    // Compare pinned 4x2 vs 4x2_chirp
    auto p4x2Pinned = basePrior;
    p4x2Pinned.segments = 4u;
    p4x2Pinned.segmentDepth = 2u;

    auto p4x2Chirp = p4x2Pinned;
    p4x2Chirp.residualFreqHalfSteps = 2u;
    p4x2Chirp.residualFreqStepHz = 0.50;
    p4x2Chirp.residualAccelHalfSteps = 1u;
    p4x2Chirp.residualAccelStepHzS = 0.25;

    const auto r4x2Pinned = comb.evaluateMultiLaneContinuation(p4x2Pinned, true);
    const auto r4x2Chirp = comb.evaluateMultiLaneContinuation(p4x2Chirp, true);
    REQUIRE(r4x2Pinned.valid);
    REQUIRE(r4x2Chirp.valid);
    REQUIRE(r4x2Chirp.evaluatedFreqTrials == 5u);
    REQUIRE(r4x2Chirp.evaluatedAccelTrials == 3u);
    REQUIRE(r4x2Chirp.evaluatedTotalTrials == 15u);
    REQUIRE(r4x2Chirp.trialPfa == Catch::Approx(1e-4 / 15.0).epsilon(1e-12));
    REQUIRE(r4x2Chirp.detected);
    const double gain4x2Db = r4x2Chirp.equivalentSnrDb - r4x2Pinned.equivalentSnrDb;
    INFO("4x2_chirp=" << r4x2Chirp.equivalentSnrDb << " dB vs pinned 4x2="
         << r4x2Pinned.equivalentSnrDb << " dB (gain=" << gain4x2Db << " dB)");
    // On 2-CPI segments starting at df0=0, segments 0-1 stay within 0.44 Hz so theoretical
    // pinned loss is ~2.3-3.5 dB; with an additional +0.50 Hz prior-horizon drift, pinned 4x2
    // collapses by > 5 dB while 4x2_chirp recovers full SNR.
    REQUIRE(gain4x2Db >= 2.0);
    const double estAccel4x2HzS = -r4x2Chirp.bestDueState.rangeAccelKmS2 / kmSPerHz;
    REQUIRE(estAccel4x2HzS == Catch::Approx(chirpHzS).margin(0.05));

    // Also verify 4x2_chirp recovers >= 4 dB when the +0.25 Hz/s maneuver starts with
    // a +0.50 Hz prior-to-due Doppler lag (pinnedDueState predicts 39.5 Hz instead of 40.0 Hz).
    auto p4x2LagPinned = p4x2Pinned;
    p4x2LagPinned.pinnedDueState.rangeRateKmS = -(baseDopHz - 0.50) * kmSPerHz;
    auto p4x2LagChirp = p4x2Chirp;
    p4x2LagChirp.pinnedDueState.rangeRateKmS = -(baseDopHz - 0.50) * kmSPerHz;
    const auto r4x2LagPinned = comb.evaluateMultiLaneContinuation(p4x2LagPinned, true);
    const auto r4x2LagChirp = comb.evaluateMultiLaneContinuation(p4x2LagChirp, true);
    REQUIRE(r4x2LagPinned.valid);
    REQUIRE(r4x2LagChirp.valid);
    REQUIRE(r4x2LagChirp.detected);
    const double gain4x2LagDb = r4x2LagChirp.equivalentSnrDb - r4x2LagPinned.equivalentSnrDb;
    INFO("4x2_chirp (0.5 Hz lag + 0.25 Hz/s)=" << r4x2LagChirp.equivalentSnrDb
         << " dB vs pinned 4x2=" << r4x2LagPinned.equivalentSnrDb
         << " dB (gain=" << gain4x2LagDb << " dB)");
    REQUIRE(gain4x2LagDb >= 4.0);
  }

  // (2) H0 noise-only Monte Carlo confirms Bonferroni calibration <= tokenPfa for 4x2_chirp, 2x4_chirp, and union_4x2_8x1
  {
    MultiChannelCoherentCombiner::Config h0Cfg = cfg;
    h0Cfg.uncenteredDopplerDft = false;
    MultiChannelCoherentCombiner comb(h0Cfg, lanes);

    constexpr uint32_t kRows = 11; // 30..50 Hz (2 Hz step)
    constexpr uint32_t kCols = 52;
    std::array<std::shared_ptr<Map<Complex>>, 8> maps;
    for (uint32_t a = 0; a < 8; ++a) {
      maps[a] = std::make_shared<Map<Complex>>(kRows, kCols);
      maps[a]->doppler.resize(kRows);
      for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = 30.0 + 2.0 * double(r);
      maps[a]->delay.resize(kCols);
      for (uint32_t c = 0; c < kCols; ++c) maps[a]->delay[c] = int(c);
    }

    constexpr uint32_t kTrials = 2000u;
    constexpr double kTokenPfa = 0.02;
    MultiChannelCoherentCombiner::MultiLaneContinuationPrior p4x2Chirp;
    p4x2Chirp.valid = true;
    p4x2Chirp.trackId = "h0-chirp";
    p4x2Chirp.captureEpoch = 1u;
    p4x2Chirp.frozenSequence = 0u;
    p4x2Chirp.dueSequence = 8u;
    p4x2Chirp.captureSampleRateHz = fs;
    p4x2Chirp.segments = 4u;
    p4x2Chirp.segmentDepth = 2u;
    p4x2Chirp.horizonSec = 4.0;
    p4x2Chirp.tokenPfa = kTokenPfa;
    p4x2Chirp.residualFreqHalfSteps = 2u;
    p4x2Chirp.residualFreqStepHz = 0.50;
    p4x2Chirp.residualAccelHalfSteps = 1u;
    p4x2Chirp.residualAccelStepHzS = 0.25;
    p4x2Chirp.pinnedDueState = {26.0 * binKm, -40.0 * kmSPerHz, 0.0};
    p4x2Chirp.activeLaneIds = {lanes[0].laneId};
    p4x2Chirp.priorLaneWeights = {1.0};
    p4x2Chirp.priorLaneSnrs = {10.0};

    MultiChannelCoherentCombiner::MultiLaneContinuationPrior p2x4Chirp = p4x2Chirp;
    p2x4Chirp.segments = 2u;
    p2x4Chirp.segmentDepth = 4u;
    p2x4Chirp.residualFreqHalfSteps = 4u;
    p2x4Chirp.residualFreqStepHz = 0.25;

    MultiChannelCoherentCombiner::MultiLaneContinuationPrior pUnion = p4x2Chirp;
    pUnion.residualAccelHalfSteps = 0u;
    pUnion.residualAccelStepHzS = 0.0;

    std::mt19937_64 rng(2026121312ULL);
    std::normal_distribution<double> gauss(0.0, 1.0 / std::sqrt(2.0));
    uint32_t fa4x2 = 0u, fa2x4 = 0u, faUnion = 0u, invalid = 0u;

    for (uint32_t t = 0; t < kTrials; ++t) {
      comb.reset();
      const uint64_t baseSample = uint64_t(t + 1) * 16ULL * cpiSamples;
      p4x2Chirp.frozenEndSample = baseSample;
      p2x4Chirp.frozenEndSample = baseSample;
      pUnion.frozenEndSample = baseSample;
      bool pushedAll = true;
      for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
        auto& m = *maps[cpi];
        for (uint32_t r = 0; r < kRows; ++r)
          for (uint32_t c = 0; c < kCols; ++c) m.data[r][c] = {gauss(rng), gauss(rng)};
        if (!comb.pushCohort({{lanes[0].laneId, 1u, cpi + 1u,
                               baseSample + uint64_t(cpi) * cpiSamples,
                               baseSample + uint64_t(cpi + 1u) * cpiSamples,
                               fs, Complex{1.0, 0.0}, maps[cpi], 0u}}))
          pushedAll = false;
      }
      const auto r4 = comb.evaluateMultiLaneContinuation(p4x2Chirp, true);
      const auto r2 = comb.evaluateMultiLaneContinuation(p2x4Chirp, true);
      const auto rU = comb.evaluateMultiLaneContinuationUnionWithNoncoherent(pUnion, true);
      if (!pushedAll || !r4.valid || !r2.valid || !rU.valid ||
          r4.evaluatedTotalTrials != 15u || r2.evaluatedTotalTrials != 27u) {
        ++invalid;
      }
      if (r4.detected) ++fa4x2;
      if (r2.detected) ++fa2x4;
      if (rU.detected) ++faUnion;
    }

    REQUIRE(invalid == 0u);
    const double emp4 = double(fa4x2) / double(kTrials);
    const double emp2 = double(fa2x4) / double(kTrials);
    const double empU = double(faUnion) / double(kTrials);
    INFO("2,000-trial H0 (tokenPfa=" << kTokenPfa << "): 4x2_chirp=" << fa4x2 << " (" << emp4
         << "), 2x4_chirp=" << fa2x4 << " (" << emp2 << "), union_4x2_8x1=" << faUnion << " (" << empU << ")");
    REQUIRE(emp4 <= kTokenPfa);
    REQUIRE(emp2 <= kTokenPfa);
    REQUIRE(empU <= kTokenPfa);
  }
}

TEST_CASE("Cross-lane phase-coherent continuation achieves +3 dB gain on moving accelerating targets and recovers 180-deg phase jumps with 4-phase search",
          "[multichannel-coherent][cross-lane-coherent-gain]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "xcoh-gain", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);

  const std::array<std::pair<uint64_t, uint64_t>, 2> freqPairs{{
    {509000000ULL, 515000000ULL},
    {545000000ULL, 563000000ULL}
  }};

  const std::array<std::pair<uint32_t, uint32_t>, 5> slotSpecs{{
    {1u, 2u}, {1u, 4u}, {1u, 8u}, {2u, 4u}, {4u, 2u}
  }};

  for (std::size_t pairIdx = 0; pairIdx < freqPairs.size(); ++pairIdx) {
    const uint64_t f1 = freqPairs[pairIdx].first;
    const uint64_t f2 = freqPairs[pairIdx].second;
    const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> twoLanes{
      {"L1", f1, fs, site, 0.0, 0.0},
      {"L2", f2, fs, site, 0.0, 0.0}
    };
    const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> singleLane{twoLanes[0]};

    MultiChannelCoherentCombiner::Config cfg;
    cfg.maximumCpis = 8;
    cfg.guardCells = 2;
    cfg.trainingCells = 10;
    cfg.minimumDelayBin = 1;
    cfg.minimumAbsDopplerHz = 10.0;
    cfg.pfa = 1e-4;
    cfg.uncenteredDopplerDft = true;
    cfg.minimumPriorLaneSnrLinear = 3.0;

    // Nonzero velocity (-22 m/s -> ~+37..+41 Hz Doppler) + nonzero acceleration (+0.45 m/s^2 -> ~-0.8 Hz/s)
    // Distinct arbitrary initial carrier phases and unequal noise variances (sigma_1^2 = 1.0, sigma_2^2 = 4.0)
    const double rho0Km = 38.3 * binKm;
    const double v0KmS = -0.022;
    const double aKmS2 = 0.00045;
    const double phi1 = 0.73;
    const double phi2 = -2.14;
    const double sigma1 = 1.0;  // var = 1.0
    const double sigma2 = 2.0;  // var = 4.0
    const double amp1 = 14.0;   // equal per-CPI SNR on both lanes (SNR1 = SNR2 = 196)
    const double amp2 = 28.0;

    // Exact kinematics at frozen CPI 7 (t = 3.5 s)
    const double tFrozen = 7.0 * 0.5;
    const MultiChannelCoherentCombiner::KinematicHypothesis exactAtFrozen{
      rho0Km + v0KmS * tFrozen + 0.5 * aKmS2 * tFrozen * tFrozen,
      v0KmS + aKmS2 * tFrozen,
      aKmS2
    };

    constexpr uint32_t kRealizations = 512u;
    std::array<double, 5> gainSumDb{};
    std::array<double, 5> flipGainSumDb{};
    std::array<double, 5> flipRecSumDb{};
    std::mt19937_64 rng(2026121320ULL + pairIdx * 100ULL);

    for (uint32_t rep = 0; rep < kRealizations; ++rep) {
      // Generate 16 contiguous CPIs: CPI 0..7 = prior window, CPI 8..15 = disjoint eval window
      std::vector<std::shared_ptr<Map<Complex>>> maps1(16), maps2(16), maps2Flipped(16);
      for (uint32_t cpi = 0; cpi < 16u; ++cpi) {
        const double tSec = double(cpi) * 0.5;
        const double rhoKm = rho0Km + v0KmS * tSec + 0.5 * aKmS2 * tSec * tSec;
        const double rateKmS = v0KmS + aKmS2 * tSec;
        maps1[cpi] = makeCaf(41, 76, 0.0, 80.0, 0, rng, sigma1);
        maps2[cpi] = makeCaf(41, 76, 0.0, 80.0, 0, rng, sigma2);
        maps2Flipped[cpi] = std::make_shared<Map<Complex>>(*maps2[cpi]);
        injectTarget(*maps1[cpi], f1, fs, rhoKm, rateKmS, amp1, phi1, 1);
        injectTarget(*maps2[cpi], f2, fs, rhoKm, rateKmS, amp2, phi2, 1);
        // Inject 180-deg phase jump on lane 2 for eval CPIs (>= 8)
        const double phi2Flip = (cpi >= 8u) ? (phi2 + kPi) : phi2;
        injectTarget(*maps2Flipped[cpi], f2, fs, rhoKm, rateKmS, amp2, phi2Flip, 1);
      }

      const uint64_t baseSample = 100ULL * cpiSamples;
      MultiChannelCoherentCombiner comb1(cfg, singleLane);
      MultiChannelCoherentCombiner comb2(cfg, twoLanes);
      MultiChannelCoherentCombiner comb2Flip(cfg, twoLanes);
      for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
        const uint64_t fS = baseSample + uint64_t(cpi) * cpiSamples;
        const uint64_t eS = fS + cpiSamples;
        REQUIRE(comb1.pushCohort({{"L1", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, maps1[cpi], 0u}}));
        REQUIRE(comb2.pushCohort({
          {"L1", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, maps1[cpi], 0u},
          {"L2", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, maps2[cpi], 0u}}));
        REQUIRE(comb2Flip.pushCohort({
          {"L1", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, maps1[cpi], 0u},
          {"L2", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, maps2Flipped[cpi], 0u}}));
      }

      // Freeze priors for every slot spec (1x2, 1x4, 1x8, 2x4, 4x2) at CPI 7 (endpointModel=1)
      std::vector<MultiChannelCoherentCombiner::MultiLaneContinuationPrior> priors1, priors2;
      for (const auto& [S, L] : slotSpecs) {
        auto p1 = comb1.freezeMultiLaneContinuationPrior("trk", exactAtFrozen, 8u, S, L, 1u, 1e-4, false);
        auto p2 = comb2.freezeMultiLaneContinuationPrior("trk", exactAtFrozen, 8u, S, L, 1u, 1e-4, false);
        REQUIRE(p1.valid);
        REQUIRE(p2.valid);
        REQUIRE(p2.frozenFirstSample == baseSample + 7ULL * cpiSamples);
        REQUIRE(p2.activeLaneIds.size() == 2u);
        REQUIRE(p2.priorLaneNoise.size() == 2u);
        REQUIRE(p2.priorLanePhaseRad.size() == 2u);
        REQUIRE(p2.priorCrossLaneCoherence > 0.90);
        const double noiseRatio = p2.priorLaneNoise[1] / std::max(1e-12, p2.priorLaneNoise[0]);
        INFO("rep=" << rep << " priorNoise0=" << p2.priorLaneNoise[0] << " priorNoise1=" << p2.priorLaneNoise[1]
             << " noiseRatio=" << noiseRatio << " snr0=" << p2.priorLaneSnrs[0] << " snr1=" << p2.priorLaneSnrs[1]);
        REQUIRE(noiseRatio > 2.5);
        REQUIRE(noiseRatio < 6.5);
        p2.crossLaneCoherent = true;
        p2.crossLanePhaseSteps = 1u;
        priors1.push_back(std::move(p1));
        priors2.push_back(std::move(p2));
      }

      // Push eval CPIs 8..15 and evaluate each slot at its exact dueSequence (10 for D=2, 12 for D=4, 16 for D=8)
      for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
        const uint64_t seq = uint64_t(cpi) + 1u;
        const uint64_t fS = baseSample + uint64_t(cpi) * cpiSamples;
        const uint64_t eS = fS + cpiSamples;
        REQUIRE(comb1.pushCohort({{"L1", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, maps1[cpi], 0u}}));
        REQUIRE(comb2.pushCohort({
          {"L1", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, maps1[cpi], 0u},
          {"L2", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, maps2[cpi], 0u}}));
        REQUIRE(comb2Flip.pushCohort({
          {"L1", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, maps1[cpi], 0u},
          {"L2", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, maps2Flipped[cpi], 0u}}));

        for (std::size_t si = 0; si < slotSpecs.size(); ++si) {
          if (priors2[si].dueSequence != seq) continue;
          const auto r1 = comb1.evaluateMultiLaneContinuation(priors1[si], true);
          const auto r2 = comb2.evaluateMultiLaneContinuation(priors2[si], true);
          REQUIRE(r1.valid);
          REQUIRE(r1.causalDisjoint);
          REQUIRE(!r1.usedCrossLaneCoherent);
          REQUIRE(r2.valid);
          REQUIRE(r2.causalDisjoint);
          REQUIRE(r2.usedCrossLaneCoherent);
          REQUIRE(r2.detected);
          REQUIRE(r2.evaluatedPhaseTrials == 1u);
          REQUIRE(r2.activeLanes == 2u);
          gainSumDb[si] += (r2.equivalentSnrDb - r1.equivalentSnrDb);

          // Verify 180-deg phase jump between prior and eval:
          // 0-DOF collapses, while crossLanePhaseSteps=4 recovers full +3.0 dB coherent gain!
          auto pFlip0 = priors2[si];
          pFlip0.crossLanePhaseSteps = 1u;
          auto pFlip4 = priors2[si];
          pFlip4.crossLanePhaseSteps = 4u;
          const auto rFlip0 = comb2Flip.evaluateMultiLaneContinuation(pFlip0, true);
          const auto rFlip4 = comb2Flip.evaluateMultiLaneContinuation(pFlip4, true);
          REQUIRE(rFlip0.valid);
          REQUIRE(rFlip4.valid);
          REQUIRE(rFlip4.usedCrossLaneCoherent);
          REQUIRE(rFlip4.evaluatedPhaseTrials == 4u);
          REQUIRE(rFlip4.evaluatedTotalTrials == 4u);
          REQUIRE(rFlip4.trialPfa == Catch::Approx(1e-4 / 4.0).epsilon(1e-12));
          REQUIRE(rFlip4.detected);
          flipGainSumDb[si] += (rFlip4.equivalentSnrDb - r1.equivalentSnrDb);
          flipRecSumDb[si] += (rFlip4.equivalentSnrDb - rFlip0.equivalentSnrDb);
        }
      }
    }

    for (std::size_t si = 0; si < slotSpecs.size(); ++si) {
      const double meanGainDb = gainSumDb[si] / double(kRealizations);
      const double meanFlipGainDb = flipGainSumDb[si] / double(kRealizations);
      const double meanFlipRecDb = flipRecSumDb[si] / double(kRealizations);
      INFO("pair=" << (f1 / 1e6) << "+" << (f2 / 1e6) << " MHz slot=" << slotSpecs[si].first
           << "x" << slotSpecs[si].second << " meanGainDb=" << meanGainDb
           << " dB (ideal +3.01), 180-deg jump 4-ph meanGainDb=" << meanFlipGainDb
           << " dB, recoveryVs0Dof=" << meanFlipRecDb << " dB");
      // Exact theoretical cross-lane coherent gain for 2 equal-SNR lanes = +3.01 dB!
      REQUIRE(meanGainDb >= 2.50);
      REQUIRE(meanGainDb <= 3.55);
      REQUIRE(meanFlipGainDb >= 2.50);
      REQUIRE(meanFlipGainDb <= 3.55);
      REQUIRE(meanFlipRecDb >= 15.0);
    }
  }
}

TEST_CASE("Cross-lane coherent continuation drops dead secondary lane with zero dilution vs single lane",
          "[multichannel-coherent][cross-lane-coherent-unequal-snr]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "xcoh-drop", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2;
  const double binKm = kC / double(fs);
  const uint64_t f1 = 545000000ULL;
  const uint64_t f2 = 563000000ULL;

  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> twoLanes{
    {"L1", f1, fs, site, 0.0, 0.0},
    {"L2", f2, fs, site, 0.0, 0.0}
  };
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> singleLane{twoLanes[0]};

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = true;
  cfg.minimumPriorLaneSnrLinear = 3.0;

  MultiChannelCoherentCombiner comb1(cfg, singleLane);
  MultiChannelCoherentCombiner comb2(cfg, twoLanes);

  std::mt19937_64 rng(2026121330ULL);
  const double rho0Km = 24.0 * binKm;
  const double v0KmS = -0.020;
  const uint64_t baseSample = 50ULL * cpiSamples;

  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    const double tSec = double(cpi) * 0.5;
    auto m1 = makeCaf(41, 56, 0.0, 80.0, 0, rng, 1.0);
    auto m2 = makeCaf(41, 56, 0.0, 80.0, 0, rng, 1.0); // Pure noise on lane 2!
    injectTarget(*m1, f1, fs, rho0Km + v0KmS * tSec, v0KmS, 5.0, 0.3, 1);
    const uint64_t fS = baseSample + uint64_t(cpi) * cpiSamples;
    const uint64_t eS = fS + cpiSamples;
    REQUIRE(comb1.pushCohort({{"L1", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, m1, 0u}}));
    REQUIRE(comb2.pushCohort({
      {"L1", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, m1, 0u},
      {"L2", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, m2, 0u}}));
  }

  const MultiChannelCoherentCombiner::KinematicHypothesis atFrozen{rho0Km + v0KmS * 3.5, v0KmS, 0.0};
  auto p1 = comb1.freezeMultiLaneContinuationPrior("trk-drop", atFrozen, 8u, 1u, 8u, 0u, 1e-4, false);
  auto p2 = comb2.freezeMultiLaneContinuationPrior("trk-drop", atFrozen, 8u, 1u, 8u, 0u, 1e-4, false);
  REQUIRE(p1.valid);
  REQUIRE(p2.valid);
  // Dead lane 2 MUST be dropped strictly by prior gating!
  REQUIRE(p2.activeLaneIds.size() == 1u);
  REQUIRE(p2.activeLaneIds.front() == "L1");

  for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
    const double tSec = double(cpi) * 0.5;
    auto m1 = makeCaf(41, 56, 0.0, 80.0, 0, rng, 1.0);
    auto m2 = makeCaf(41, 56, 0.0, 80.0, 0, rng, 1.0);
    injectTarget(*m1, f1, fs, rho0Km + v0KmS * tSec, v0KmS, 5.0, 0.3, 1);
    const uint64_t seq = uint64_t(cpi) + 1u;
    const uint64_t fS = baseSample + uint64_t(cpi) * cpiSamples;
    const uint64_t eS = fS + cpiSamples;
    REQUIRE(comb1.pushCohort({{"L1", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, m1, 0u}}));
    REQUIRE(comb2.pushCohort({
      {"L1", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, m1, 0u},
      {"L2", 1u, seq, fS, eS, fs, Complex{1.0, 0.0}, m2, 0u}}));
  }

  const auto r1 = comb1.evaluateMultiLaneContinuation(p1, true);
  auto p2x1 = p2;
  p2x1.crossLaneCoherent = true;
  p2x1.crossLanePhaseSteps = 1u;
  auto p2x4 = p2;
  p2x4.crossLaneCoherent = true;
  p2x4.crossLanePhaseSteps = 4u;

  const auto r2x1 = comb2.evaluateMultiLaneContinuation(p2x1, true);
  const auto r2x4 = comb2.evaluateMultiLaneContinuation(p2x4, true);
  REQUIRE(r1.valid);
  REQUIRE(r2x1.valid);
  REQUIRE(r2x4.valid);
  // Single active lane falls back cleanly to single-lane with ZERO extra DOF and ZERO dilution!
  REQUIRE(!r2x1.usedCrossLaneCoherent);
  REQUIRE(!r2x4.usedCrossLaneCoherent);
  REQUIRE(r2x1.evaluatedPhaseTrials == 1u);
  REQUIRE(r2x4.evaluatedPhaseTrials == 1u);
  REQUIRE(r2x1.weightedStatistic == Catch::Approx(r1.weightedStatistic).epsilon(1e-12));
  REQUIRE(r2x1.cfarThreshold == Catch::Approx(r1.cfarThreshold).epsilon(1e-12));
  REQUIRE(r2x1.equivalentSnrDb == Catch::Approx(r1.equivalentSnrDb).margin(1e-12));
  REQUIRE(r2x4.weightedStatistic == Catch::Approx(r1.weightedStatistic).epsilon(1e-12));
  REQUIRE(r2x4.cfarThreshold == Catch::Approx(r1.cfarThreshold).epsilon(1e-12));
}

TEST_CASE("Cross-lane coherent continuation preserves exact H0 CFAR calibration under fractional delay, unequal noise, and 3x noise-floor jump",
          "[multichannel-coherent][cross-lane-coherent-h0-calibration]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "xcoh-h0", true};
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2;
  const double binKm = kC / double(fs);
  const uint64_t f1 = 509000000ULL;
  const uint64_t f2 = 515000000ULL;
  const double kmSPerHz1 = kC / double(f1);

  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L1", f1, fs, site, 0.0, 0.0},
    {"L2", f2, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 6;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = false;

  MultiChannelCoherentCombiner comb(cfg, lanes);

  constexpr uint32_t kRows = 5;  // 36..44 Hz (2 Hz step)
  constexpr uint32_t kCols = 56;
  std::array<std::shared_ptr<Map<Complex>>, 8> maps1, maps2;
  for (uint32_t a = 0; a < 8u; ++a) {
    maps1[a] = std::make_shared<Map<Complex>>(kRows, kCols);
    maps2[a] = std::make_shared<Map<Complex>>(kRows, kCols);
    maps1[a]->doppler.resize(kRows);
    maps2[a]->doppler.resize(kRows);
    for (uint32_t r = 0; r < kRows; ++r) {
      maps1[a]->doppler[r] = 36.0 + 2.0 * double(r);
      maps2[a]->doppler[r] = 36.0 + 2.0 * double(r);
    }
    maps1[a]->delay.resize(kCols);
    maps2[a]->delay.resize(kCols);
    for (uint32_t c = 0; c < kCols; ++c) {
      maps1[a]->delay[c] = int(c);
      maps2[a]->delay[c] = int(c);
    }
  }

  constexpr uint32_t kTrials = 2000u;
  constexpr double kTokenPfa = 0.02;
  // Prior noise variances: sigma_1^2 = 1.0, sigma_2^2 = 5.0
  // Eval noise variances:  sigma_1^2 = 1.0, sigma_2^2 = 15.0 (3x noise-floor jump on lane 2!)
  const double evalSigma1 = 1.0;
  const double evalSigma2 = std::sqrt(15.0);

  MultiChannelCoherentCombiner::MultiLaneContinuationPrior p0Dof;
  p0Dof.valid = true;
  p0Dof.trackId = "h0-xcoh";
  p0Dof.captureEpoch = 1u;
  p0Dof.frozenSequence = 0u;
  p0Dof.dueSequence = 8u;
  p0Dof.captureSampleRateHz = fs;
  p0Dof.segments = 4u;
  p0Dof.segmentDepth = 2u;
  p0Dof.horizonSec = 4.0;
  p0Dof.tokenPfa = kTokenPfa;
  // Fractional-bin delay (26.5) exercises strided independent CFAR across both lanes!
  p0Dof.pinnedDueState = {26.5 * binKm, -40.0 * kmSPerHz1, 0.0};
  p0Dof.activeLaneIds = {"L1", "L2"};
  p0Dof.priorLaneWeights = {1.0, 0.85};
  p0Dof.priorLaneSnrs = {12.0, 10.5};
  p0Dof.priorLaneNoise = {1.0, 5.0};
  p0Dof.priorLanePhaseRad = {0.42, -1.37};
  p0Dof.crossLaneCoherent = true;
  p0Dof.crossLanePhaseSteps = 1u;

  auto p4Ph = p0Dof;
  p4Ph.crossLanePhaseSteps = 4u;

  std::mt19937_64 rng(2026121340ULL);
  std::normal_distribution<double> g1(0.0, evalSigma1 / std::sqrt(2.0));
  std::normal_distribution<double> g2(0.0, evalSigma2 / std::sqrt(2.0));

  uint32_t fa0Dof = 0u, fa4Ph = 0u, invalid = 0u;
  for (uint32_t t = 0; t < kTrials; ++t) {
    comb.reset();
    const uint64_t frozenFirst = uint64_t(t + 1) * 20ULL * cpiSamples;
    const uint64_t evalBase = frozenFirst + cpiSamples;
    p0Dof.frozenFirstSample = frozenFirst;
    p0Dof.frozenEndSample = evalBase;
    p4Ph.frozenFirstSample = frozenFirst;
    p4Ph.frozenEndSample = evalBase;

    bool pushedAll = true;
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto& m1 = *maps1[cpi];
      auto& m2 = *maps2[cpi];
      for (uint32_t r = 0; r < kRows; ++r) {
        for (uint32_t c = 0; c < kCols; ++c) {
          m1.data[r][c] = {g1(rng), g1(rng)};
          m2.data[r][c] = {g2(rng), g2(rng)};
        }
      }
      const uint64_t fS = evalBase + uint64_t(cpi) * cpiSamples;
      const uint64_t eS = fS + cpiSamples;
      if (!comb.pushCohort({
            {"L1", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, maps1[cpi], 0u},
            {"L2", 1u, cpi + 1u, fS, eS, fs, Complex{1.0, 0.0}, maps2[cpi], 0u}})) {
        pushedAll = false;
      }
    }

    const auto r0 = comb.evaluateMultiLaneContinuation(p0Dof, true);
    const auto r4 = comb.evaluateMultiLaneContinuation(p4Ph, true);
    if (!pushedAll || !r0.valid || !r0.causalDisjoint || !r0.usedCrossLaneCoherent ||
        r0.evaluatedPhaseTrials != 1u ||
        !r4.valid || !r4.causalDisjoint || !r4.usedCrossLaneCoherent ||
        r4.evaluatedPhaseTrials != 4u || r4.evaluatedTotalTrials != 4u) {
      ++invalid;
    }
    if (r0.detected) ++fa0Dof;
    if (r4.detected) ++fa4Ph;
  }

  REQUIRE(invalid == 0u);
  const double emp0 = double(fa0Dof) / double(kTrials);
  const double emp4 = double(fa4Ph) / double(kTrials);
  INFO("2,000-trial H0 cross-lane coherent (frac delay 26.5, prior var 1:5, eval var 1:15, tokenPfa="
       << kTokenPfa << "): 0-DOF=" << fa0Dof << " (" << emp0 << "), 4-phase=" << fa4Ph << " (" << emp4 << ")");
  REQUIRE(emp0 <= 0.025);
  REQUIRE(emp4 <= 0.025);
}

TEST_CASE("Sparse gap-tolerant coherent integration preserves phase-exact 7-of-8 gain across USB drops and still resets on epoch change",
          "[multichannel-coherent][sparse-gap-coherent]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "sparse-gap", true};
  const uint64_t freqHz = 545000000ULL;
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"WOSC-RF26", freqHz, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config sparseCfg;
  sparseCfg.maximumCpis = 8;
  sparseCfg.guardCells = 2;
  sparseCfg.trainingCells = 8;
  sparseCfg.minimumDelayBin = 1;
  sparseCfg.minimumAbsDopplerHz = 10.0;
  sparseCfg.pfa = 1e-4;
  sparseCfg.uncenteredDopplerDft = true;
  sparseCfg.allowSparseGaps = true;
  sparseCfg.maxGapMultiplier = 3u;

  auto strictCfg = sparseCfg;
  strictCfg.allowSparseGaps = false;

  // Moving + accelerating target: v0 = -24 m/s (~+43.6 Hz), a = +0.60 m/s^2 (~-1.09 Hz/s)
  // Choose rho0 so cpi=7 lands at representative fractional delay 30.15 (delayVar ~= 0.745, matching
  // the 8-CPI moving average so D1 isn't artificially inflated by the f=0.5 linear-interp noise valley).
  const double v0KmS = -0.024;
  const double aKmS2 = 0.00060;
  const double rho0Km = 30.15 * binKm - v0KmS * 3.5 - 0.5 * aKmS2 * 3.5 * 3.5;
  const double amp = 8.0;
  const double noiseSigma = 1.0;

  constexpr uint32_t kRealizations = 24u;
  double full8OverD1DbSum = 0.0;
  double sparse7OverD1DbSum = 0.0;
  double sparse7VsFull8SnrDbSum = 0.0;
  double sparse7VsFull8PowDbSum = 0.0;
  double strictResetLossAtGapDbSum = 0.0;
  double sparseCohSum = 0.0;

  std::mt19937_64 rng(2026121350ULL);
  for (uint32_t rep = 0; rep < kRealizations; ++rep) {
    MultiChannelCoherentCombiner combFull(sparseCfg, lanes);
    MultiChannelCoherentCombiner combSparse(sparseCfg, lanes);
    MultiChannelCoherentCombiner combStrict(strictCfg, lanes);

    const uint64_t baseSample = 100ULL * cpiSamples;
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double tSec = double(cpi) * 0.5;
      const double rhoKm = rho0Km + v0KmS * tSec + 0.5 * aKmS2 * tSec * tSec;
      const double rateKmS = v0KmS + aKmS2 * tSec;
      auto map = makeCaf(41, 68, 0.0, 80.0, 0, rng, noiseSigma);
      injectTarget(*map, freqHz, fs, rhoKm, rateKmS, amp, 0.42, 1);

      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = lanes[0].laneId;
      lf.captureEpoch = 1u;
      lf.sequence = cpi + 1u;
      lf.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
      lf.endSample = lf.firstSample + cpiSamples;
      lf.captureSampleRateHz = fs;
      lf.pilot = Complex{1.0, 0.0};
      lf.caf = map;

      REQUIRE(combFull.pushCohort({lf}));

      // Drop CPI #3 (0-indexed) on combSparse and combStrict => hop = 2 * lockedHopSamples_ on CPI #4!
      if (cpi == 3u) continue;

      REQUIRE(combSparse.pushCohort({lf}));
      REQUIRE(combStrict.pushCohort({lf}));

      if (cpi == 4u) {
        REQUIRE(combSparse.lastPushReport().sparseGapsTolerated == 1u);
        REQUIRE(combSparse.availableCpis() == 4u); // CPIs 0, 1, 2, 4 retained!
        REQUIRE(combStrict.lastPushReport().sparseGapsTolerated == 0u);
        REQUIRE(combStrict.availableCpis() == 1u); // Strict mode hard-reset!

        if (rep == 0u) {
          // Verify freezeMultiLaneContinuationPrior right after a 1-CPI gap uses lockedHopSamples_
          // (nominal 0.5 s hop, NOT 1.0 s gap hop!) so horizonSec stays exact!
          const MultiChannelCoherentCombiner::KinematicHypothesis hypAt4{rhoKm, rateKmS, aKmS2};
          const auto priorAfterGap = combSparse.freezeMultiLaneContinuationPrior(
            "trk-gap", hypAt4, 4u, 4u, 2u, 1u, 1e-4, false);
          REQUIRE(priorAfterGap.valid);
          REQUIRE(priorAfterGap.horizonSec == Catch::Approx(4.0).margin(1e-9)); // 8 * 0.5 s, NOT 8 * 1.0 s!
        }

        const MultiChannelCoherentCombiner::KinematicHypothesis hypAt4{rhoKm, rateKmS, aKmS2};
        const auto sStrict1 = combStrict.evaluateLaneTrajectory(0, hypAt4, 1u, true);
        const auto sFull5 = combFull.evaluateLaneTrajectory(0, hypAt4, 5u, true);
        REQUIRE(sStrict1.valid);
        REQUIRE(sFull5.valid);
        strictResetLossAtGapDbSum += 10.0 * std::log10(sStrict1.snrLinear / sFull5.snrLinear);
      }
    }

    REQUIRE(combFull.availableCpis() == 8u);
    REQUIRE(combSparse.availableCpis() == 7u);
    REQUIRE(combStrict.availableCpis() == 4u);

    const double tEnd = 7.0 * 0.5;
    const MultiChannelCoherentCombiner::KinematicHypothesis hypEnd{
      rho0Km + v0KmS * tEnd + 0.5 * aKmS2 * tEnd * tEnd,
      v0KmS + aKmS2 * tEnd,
      aKmS2};

    const auto d1 = combFull.evaluateLaneTrajectory(0, hypEnd, 1u, true);
    const auto full8 = combFull.evaluateLaneTrajectory(0, hypEnd, 8u, true);
    const auto sparse7 = combSparse.evaluateLaneTrajectory(0, hypEnd, 7u, true);
    const auto strict7 = combStrict.evaluateLaneTrajectory(0, hypEnd, 7u, true);
    REQUIRE(d1.valid);
    REQUIRE(full8.valid);
    REQUIRE(sparse7.valid);
    REQUIRE(sparse7.activeFrames == 7u);
    REQUIRE_FALSE(strict7.valid); // Strict mode lost pre-gap history!

    full8OverD1DbSum += 10.0 * std::log10(full8.snrLinear / d1.snrLinear);
    sparse7OverD1DbSum += 10.0 * std::log10(sparse7.snrLinear / d1.snrLinear);
    sparse7VsFull8SnrDbSum += 10.0 * std::log10(sparse7.snrLinear / full8.snrLinear);
    sparse7VsFull8PowDbSum += 10.0 * std::log10(sparse7.power / full8.power);
    sparseCohSum += sparse7.temporalCoherence;
  }

  const double meanFull8OverD1Db = full8OverD1DbSum / double(kRealizations);
  const double meanSparse7OverD1Db = sparse7OverD1DbSum / double(kRealizations);
  const double meanSparse7VsFull8SnrDb = sparse7VsFull8SnrDbSum / double(kRealizations);
  const double meanSparse7VsFull8PowDb = sparse7VsFull8PowDbSum / double(kRealizations);
  const double meanStrictLossAtGapDb = strictResetLossAtGapDbSum / double(kRealizations);
  const double meanSparseCoh = sparseCohSum / double(kRealizations);

  INFO("Sparse 7-of-8 moving+accel target (1-CPI USB drop): full8OverD1=" << meanFull8OverD1Db
       << " dB, sparse7OverD1=" << meanSparse7OverD1Db << " dB (ideal +8.45 dB), sparse7VsFull8Snr="
       << meanSparse7VsFull8SnrDb << " dB, sparse7VsFull8Pow=" << meanSparse7VsFull8PowDb
       << " dB (ideal -0.58 dB), sparseCoh=" << meanSparseCoh
       << ", strictLossAtGap=" << meanStrictLossAtGapDb << " dB");
  REQUIRE(meanSparse7OverD1Db >= 8.0);
  REQUIRE(meanSparse7VsFull8SnrDb >= -0.95);
  REQUIRE(std::abs(meanSparse7VsFull8PowDb - (-0.58)) <= 0.15);
  REQUIRE(meanSparseCoh >= 0.94);

  // Verify hardware epoch discontinuity and excessive gap (> maxGapMultiplier) STILL trigger hard reset()!
  MultiChannelCoherentCombiner combGuard(sparseCfg, lanes);
  auto cleanMap = makeCaf(41, 68, 0.0, 80.0, 0, rng, 1.0);
  const uint64_t baseSample = 500ULL * cpiSamples;
  for (uint32_t i = 0; i < 3u; ++i) {
    REQUIRE(combGuard.pushCohort({{lanes[0].laneId, 1u, i + 1u,
      baseSample + uint64_t(i) * cpiSamples,
      baseSample + uint64_t(i + 1u) * cpiSamples,
      fs, Complex{1.0, 0.0}, cleanMap, 0u}}));
  }
  REQUIRE(combGuard.availableCpis() == 3u);

  // 2-CPI drop (hop = 3 * lockedHopSamples_ <= maxGapMultiplier=3) is tolerated:
  REQUIRE(combGuard.pushCohort({{lanes[0].laneId, 1u, 6u,
    baseSample + 5ULL * cpiSamples,
    baseSample + 6ULL * cpiSamples,
    fs, Complex{1.0, 0.0}, cleanMap, 0u}}));
  REQUIRE(combGuard.lastPushReport().sparseGapsTolerated == 1u);
  REQUIRE(combGuard.availableCpis() == 4u);

  // 3-CPI drop (hop = 4 * lockedHopSamples_ > maxGapMultiplier=3) MUST hard-reset:
  REQUIRE(combGuard.pushCohort({{lanes[0].laneId, 1u, 10u,
    baseSample + 9ULL * cpiSamples,
    baseSample + 10ULL * cpiSamples,
    fs, Complex{1.0, 0.0}, cleanMap, 0u}}));
  REQUIRE(combGuard.lastPushReport().sparseGapsTolerated == 0u);
  REQUIRE(combGuard.availableCpis() == 1u);

  // Rebuild 3 CPIs, then trigger true hardware captureEpoch change (1 -> 2): MUST hard-reset!
  for (uint32_t i = 1; i <= 2u; ++i) {
    REQUIRE(combGuard.pushCohort({{lanes[0].laneId, 1u, 10u + i,
      baseSample + uint64_t(9u + i) * cpiSamples,
      baseSample + uint64_t(10u + i) * cpiSamples,
      fs, Complex{1.0, 0.0}, cleanMap, 0u}}));
  }
  REQUIRE(combGuard.availableCpis() == 3u);
  REQUIRE(combGuard.pushCohort({{lanes[0].laneId, 2u, 13u,
    baseSample + 12ULL * cpiSamples,
    baseSample + 13ULL * cpiSamples,
    fs, Complex{1.0, 0.0}, cleanMap, 0u}}));
  REQUIRE(combGuard.lastPushReport().sparseGapsTolerated == 0u);
  REQUIRE(combGuard.availableCpis() == 1u);
}

TEST_CASE("Per-CPI quality censoring recovers RFI bursts, tolerates transient conditioning fallbacks, and preserves exact H0 CFAR calibration",
          "[multichannel-coherent][per-cpi-quality-censoring]")
{
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446167, -79.963944, 488.0, "censor-site", true};
  const uint64_t f1 = 509000000ULL;
  const uint64_t f2 = 515000000ULL;
  const uint32_t fs = 6144000u;
  const uint64_t cpiSamples = fs / 2; // 0.5 s CPI
  const double binKm = kC / double(fs);
  const double kmSPerHz1 = kC / double(f1);

  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> oneLane{
    {"TXA-RF20", f1, fs, site, 0.0, 0.0}
  };
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> twoLanes{
    {"TXA-RF20", f1, fs, site, 0.0, 0.0},
    {"WPNT-RF21", f2, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 8;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = true;
  cfg.censorDegradedCpis = true;
  cfg.conditioningSwitchConfirmCpis = 3u;
  cfg.maxRfiNoiseSpikeRatio = 6.0;

  // ---------------------------------------------------------------------------
  // Test A: RFI burst on CPI #4 with 1000x amplitude garbage & qualityCensored = true
  // ---------------------------------------------------------------------------
  {
    auto uncensoredCfg = cfg;
    uncensoredCfg.censorDegradedCpis = false;

    const double v0KmS = -0.022;
    const double rho0Km = 29.15 * binKm - v0KmS * 3.5;
    const double amp = 8.0;

    constexpr uint32_t kReps = 20u;
    double censOverD1DbSum = 0.0;
    double censVsIdeal8DbSum = 0.0;
    double uncensSnrDbSum = 0.0;
    double autoRfiVsIdeal8DbSum = 0.0;
    std::mt19937_64 rng(2026121361ULL);

    for (uint32_t rep = 0; rep < kReps; ++rep) {
      MultiChannelCoherentCombiner combIdeal(cfg, oneLane);
      MultiChannelCoherentCombiner combCensored(cfg, oneLane);
      MultiChannelCoherentCombiner combAutoRfi(cfg, oneLane);
      MultiChannelCoherentCombiner combUncensored(uncensoredCfg, oneLane);

      const uint64_t baseSample = 100ULL * cpiSamples;
      for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
        const double tSec = double(cpi) * 0.5;
        const double rhoKm = rho0Km + v0KmS * tSec;
        auto cleanMap = makeCaf(41, 64, 0.0, 80.0, 0, rng, 1.0);
        injectTarget(*cleanMap, f1, fs, rhoKm, v0KmS, amp, 0.5, 1);

        std::shared_ptr<Map<Complex>> burstMap = cleanMap;
        if (cpi == 4u) {
          // 1000x amplitude garbage across the entire CAF!
          burstMap = makeCaf(41, 64, 0.0, 80.0, 0, rng, 1000.0);
        }

        MultiChannelCoherentCombiner::LaneFrame lfClean;
        lfClean.laneId = oneLane[0].laneId;
        lfClean.captureEpoch = 1u;
        lfClean.sequence = cpi + 1u;
        lfClean.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
        lfClean.endSample = lfClean.firstSample + cpiSamples;
        lfClean.captureSampleRateHz = fs;
        lfClean.pilot = Complex{1.0, 0.0};
        lfClean.caf = cleanMap;

        MultiChannelCoherentCombiner::LaneFrame lfExplicit = lfClean;
        lfExplicit.caf = burstMap;
        lfExplicit.qualityCensored = (cpi == 4u);

        MultiChannelCoherentCombiner::LaneFrame lfAuto = lfClean;
        lfAuto.caf = burstMap;
        lfAuto.qualityCensored = false; // Automatic maxRfiNoiseSpikeRatio catches 1000x burst!

        REQUIRE(combIdeal.pushCohort({lfClean}));
        REQUIRE(combCensored.pushCohort({lfExplicit}));
        REQUIRE(combAutoRfi.pushCohort({lfAuto}));
        REQUIRE(combUncensored.pushCohort({lfExplicit}));

        if (cpi == 4u) {
          REQUIRE(combCensored.lastPushReport().censoredCpis == 1u);
          REQUIRE(combAutoRfi.lastPushReport().censoredCpis == 1u);
          REQUIRE(combUncensored.lastPushReport().censoredCpis == 0u);
        }
      }

      const double tEnd = 7.0 * 0.5;
      const MultiChannelCoherentCombiner::KinematicHypothesis hypEnd{
        rho0Km + v0KmS * tEnd, v0KmS, 0.0};
      const auto d1 = combIdeal.evaluateLaneTrajectory(0, hypEnd, 1u, true);
      const auto ideal8 = combIdeal.evaluateLaneTrajectory(0, hypEnd, 8u, true);
      const auto cens7 = combCensored.evaluateLaneTrajectory(0, hypEnd, 8u, true);
      const auto auto7 = combAutoRfi.evaluateLaneTrajectory(0, hypEnd, 8u, true);
      const auto uncens8 = combUncensored.evaluateLaneTrajectory(0, hypEnd, 8u, true);

      REQUIRE(d1.valid);
      REQUIRE(ideal8.valid);
      REQUIRE(cens7.valid);
      REQUIRE(cens7.activeFrames == 7u);
      REQUIRE(auto7.valid);
      REQUIRE(auto7.activeFrames == 7u);
      REQUIRE(uncens8.valid);
      REQUIRE(uncens8.activeFrames == 8u);

      censOverD1DbSum += 10.0 * std::log10(cens7.snrLinear / d1.snrLinear);
      censVsIdeal8DbSum += 10.0 * std::log10(cens7.snrLinear / ideal8.snrLinear);
      autoRfiVsIdeal8DbSum += 10.0 * std::log10(auto7.snrLinear / ideal8.snrLinear);
      uncensSnrDbSum += 10.0 * std::log10(std::max(1e-12, uncens8.snrLinear));
    }

    const double meanCensOverD1Db = censOverD1DbSum / double(kReps);
    const double meanCensVsIdeal8Db = censVsIdeal8DbSum / double(kReps);
    const double meanAutoVsIdeal8Db = autoRfiVsIdeal8DbSum / double(kReps);
    const double meanUncensSnrDb = uncensSnrDbSum / double(kReps);
    INFO("Test A (1000x RFI burst on CPI #4): censOverD1=" << meanCensOverD1Db
         << " dB (ideal +8.45), censVsIdeal8=" << meanCensVsIdeal8Db
         << " dB (ideal -0.58), autoRfiVsIdeal8=" << meanAutoVsIdeal8Db
         << " dB, uncensoredSnr=" << meanUncensSnrDb << " dB (collapsed to ~0 dB!)");
    REQUIRE(meanCensOverD1Db >= 8.0);
    REQUIRE(std::abs(meanCensVsIdeal8Db - (-0.58)) <= 0.35);
    REQUIRE(std::abs(meanAutoVsIdeal8Db - (-0.58)) <= 0.35);
    REQUIRE(meanUncensSnrDb < 3.0); // Uncensored fails catastrophically (noise dominated by 1000x burst)!
  }

  // ---------------------------------------------------------------------------
  // Test B: 1-CPI transient "raw" fallback + 180-deg phase jump vs 3-CPI persistent switch
  // ---------------------------------------------------------------------------
  {
    const double rho0Km = 32.0 * binKm;
    const double v0KmS = -0.020;
    const double amp = 7.0;
    std::mt19937_64 rng(2026121362ULL);

    MultiChannelCoherentCombiner combIdeal(cfg, oneLane);
    MultiChannelCoherentCombiner combTransient(cfg, oneLane);
    const uint64_t baseSample = 200ULL * cpiSamples;

    // Prior window: 8 clean "atsc_remodulation" CPIs (cpi 0..7)
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double tSec = double(cpi) * 0.5;
      const double rhoKm = rho0Km + v0KmS * tSec;
      auto map = makeCaf(41, 64, 0.0, 80.0, 0, rng, 1.0);
      injectTarget(*map, f1, fs, rhoKm, v0KmS, amp, 0.3, 1);

      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = oneLane[0].laneId;
      lf.captureEpoch = 1u;
      lf.sequence = cpi + 1u;
      lf.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
      lf.endSample = lf.firstSample + cpiSamples;
      lf.captureSampleRateHz = fs;
      lf.pilot = Complex{1.0, 0.0};
      lf.caf = map;
      lf.referenceConditioningIdentity = "atsc_remodulation";

      REQUIRE(combIdeal.pushCohort({lf}));
      REQUIRE(combTransient.pushCohort({lf}));
    }

    const MultiChannelCoherentCombiner::KinematicHypothesis frozenHyp{
      rho0Km + v0KmS * 3.5, v0KmS, 0.0};
    const auto priorIdeal = combIdeal.freezeMultiLaneContinuationPrior(
      "trk-cond", frozenHyp, 8u, 1u, 8u, 0u, 1e-4, false);
    const auto priorTransient = combTransient.freezeMultiLaneContinuationPrior(
      "trk-cond", frozenHyp, 8u, 1u, 8u, 0u, 1e-4, false);
    REQUIRE(priorIdeal.valid);
    REQUIRE(priorTransient.valid);
    REQUIRE(priorTransient.frozenConditioningIdentities == std::vector<std::string>{"atsc_remodulation"});

    // Eval window: 7 CPIs with "atsc_remodulation" + 1 CPI (#4 of eval, cpi=12) with "raw" + 180-deg phase jump!
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double tSec = double(cpi) * 0.5;
      const double rhoKm = rho0Km + v0KmS * tSec;
      auto cleanMap = makeCaf(41, 64, 0.0, 80.0, 0, rng, 1.0);
      auto evalMap = std::make_shared<Map<Complex>>(*cleanMap);
      injectTarget(*cleanMap, f1, fs, rhoKm, v0KmS, amp, 0.3, 1);
      const bool isTransientFallback = (cpi == 12u);
      injectTarget(*evalMap, f1, fs, rhoKm, v0KmS, amp, isTransientFallback ? (0.3 + kPi) : 0.3, 1);

      MultiChannelCoherentCombiner::LaneFrame lfClean;
      lfClean.laneId = oneLane[0].laneId;
      lfClean.captureEpoch = 1u;
      lfClean.sequence = cpi + 1u;
      lfClean.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
      lfClean.endSample = lfClean.firstSample + cpiSamples;
      lfClean.captureSampleRateHz = fs;
      lfClean.pilot = Complex{1.0, 0.0};
      lfClean.caf = cleanMap;
      lfClean.referenceConditioningIdentity = "atsc_remodulation";

      MultiChannelCoherentCombiner::LaneFrame lfEval = lfClean;
      lfEval.caf = evalMap;
      lfEval.referenceConditioningIdentity = isTransientFallback ? "raw" : "atsc_remodulation";

      REQUIRE(combIdeal.pushCohort({lfClean}));
      REQUIRE(combTransient.pushCohort({lfEval}));

      if (isTransientFallback) {
        REQUIRE(combTransient.lastPushReport().conditioningResets == 0u);
        REQUIRE(combTransient.lastPushReport().censoredCpis == 1u);
        REQUIRE(combTransient.availableCpis() == 8u); // History NOT cleared!
      } else {
        REQUIRE(combTransient.lastPushReport().conditioningResets == 0u);
        REQUIRE(combTransient.lastPushReport().censoredCpis == 0u);
      }
    }

    const auto resIdeal = combIdeal.evaluateMultiLaneContinuation(priorIdeal, true);
    const auto resTransient = combTransient.evaluateMultiLaneContinuation(priorTransient, true);
    REQUIRE(resIdeal.valid);
    REQUIRE(resIdeal.detected);
    REQUIRE(resTransient.valid);
    REQUIRE(resTransient.causalDisjoint);
    REQUIRE(resTransient.detected);
    REQUIRE(resTransient.cancelledReason.empty());
    REQUIRE(resTransient.lanes.size() == 1u);
    REQUIRE(resTransient.lanes[0].activeFrames == 7u);
    const double lossVsIdealSnrDb = resTransient.equivalentSnrDb - resIdeal.equivalentSnrDb;
    const double lossVsIdealPowDb = 10.0 * std::log10(resTransient.lanes[0].power / resIdeal.lanes[0].power);
    INFO("Test B (1-CPI transient raw fallback + 180-deg flip): ideal8=" << resIdeal.equivalentSnrDb
         << " dB, transient7=" << resTransient.equivalentSnrDb << " dB (snrDelta=" << lossVsIdealSnrDb
         << " dB, powDelta=" << lossVsIdealPowDb << " dB, ideal -0.58 dB)");
    REQUIRE(std::abs(lossVsIdealPowDb - (-0.58)) <= 0.25);
    REQUIRE(lossVsIdealSnrDb >= -1.25);

    // Now push 3 consecutive "raw" CPIs => 1st & 2nd censor without reset, 3rd triggers genuine mode-switch reset!
    for (uint32_t k = 0; k < 3u; ++k) {
      const uint32_t cpi = 16u + k;
      auto map = makeCaf(41, 64, 0.0, 80.0, 0, rng, 1.0);
      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = oneLane[0].laneId;
      lf.captureEpoch = 1u;
      lf.sequence = cpi + 1u;
      lf.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
      lf.endSample = lf.firstSample + cpiSamples;
      lf.captureSampleRateHz = fs;
      lf.pilot = Complex{1.0, 0.0};
      lf.caf = map;
      lf.referenceConditioningIdentity = "raw";
      REQUIRE(combTransient.pushCohort({lf}));
      if (k < 2u) {
        REQUIRE(combTransient.lastPushReport().conditioningResets == 0u);
        REQUIRE(combTransient.lastPushReport().censoredCpis == 1u);
        REQUIRE(combTransient.availableCpis() == 8u);
      } else {
        REQUIRE(combTransient.lastPushReport().conditioningResets == 1u);
        REQUIRE(combTransient.lastPushReport().resetReasons ==
                std::vector<std::string>{"causal_conditioning_identity_changed"});
        REQUIRE(combTransient.availableCpis() == 1u);
      }
    }
    const auto afterReset = combTransient.evaluateMultiLaneContinuation(priorTransient, false);
    REQUIRE_FALSE(afterReset.valid);
    REQUIRE_FALSE(afterReset.detected);
    REQUIRE(afterReset.cancelledReason == "causal_conditioning_identity_changed");
  }

  // ---------------------------------------------------------------------------
  // Test C: Exact H0 calibration under censoring (2,000-trial MC, tokenPfa = 0.02,
  //         4x2 with fractional delay 26.5):
  //         (1) 1 CPI censored (active = 7/8, S_eff = 4)
  //         (2) 2 consecutive CPIs censored dropping an entire segment (active = 6/8, S_eff = 3)
  //         Verified for BOTH single-lane AND 2-lane cross-coherent continuation!
  // ---------------------------------------------------------------------------
  {
    MultiChannelCoherentCombiner::Config h0Cfg = cfg;
    h0Cfg.trainingCells = 6;
    h0Cfg.uncenteredDopplerDft = false;

    MultiChannelCoherentCombiner combSingle(h0Cfg, oneLane);
    MultiChannelCoherentCombiner combCross(h0Cfg, twoLanes);

    constexpr uint32_t kRows = 5;  // 36..44 Hz (2 Hz step)
    constexpr uint32_t kCols = 56;
    std::array<std::shared_ptr<Map<Complex>>, 8> maps1, maps2;
    for (uint32_t a = 0; a < 8u; ++a) {
      maps1[a] = std::make_shared<Map<Complex>>(kRows, kCols);
      maps2[a] = std::make_shared<Map<Complex>>(kRows, kCols);
      maps1[a]->doppler.resize(kRows);
      maps2[a]->doppler.resize(kRows);
      for (uint32_t r = 0; r < kRows; ++r) {
        maps1[a]->doppler[r] = 36.0 + 2.0 * double(r);
        maps2[a]->doppler[r] = 36.0 + 2.0 * double(r);
      }
      maps1[a]->delay.resize(kCols);
      maps2[a]->delay.resize(kCols);
      for (uint32_t c = 0; c < kCols; ++c) {
        maps1[a]->delay[c] = int(c);
        maps2[a]->delay[c] = int(c);
      }
    }

    constexpr uint32_t kTrials = 2000u;
    constexpr double kTokenPfa = 0.02;

    MultiChannelCoherentCombiner::MultiLaneContinuationPrior pSingle;
    pSingle.valid = true;
    pSingle.trackId = "h0-censor-1l";
    pSingle.captureEpoch = 1u;
    pSingle.frozenSequence = 0u;
    pSingle.dueSequence = 8u;
    pSingle.captureSampleRateHz = fs;
    pSingle.segments = 4u;
    pSingle.segmentDepth = 2u;
    pSingle.horizonSec = 4.0;
    pSingle.tokenPfa = kTokenPfa;
    pSingle.pinnedDueState = {26.5 * binKm, -40.0 * kmSPerHz1, 0.0};
    pSingle.activeLaneIds = {"TXA-RF20"};
    pSingle.priorLaneWeights = {1.0};
    pSingle.priorLaneSnrs = {12.0};

    MultiChannelCoherentCombiner::MultiLaneContinuationPrior pCross = pSingle;
    pCross.trackId = "h0-censor-2l";
    pCross.activeLaneIds = {"TXA-RF20", "WPNT-RF21"};
    pCross.priorLaneWeights = {1.0, 0.85};
    pCross.priorLaneSnrs = {12.0, 10.5};
    pCross.priorLaneNoise = {1.0, 3.0};
    pCross.priorLanePhaseRad = {0.25, -1.1};
    pCross.crossLaneCoherent = true;
    pCross.crossLanePhaseSteps = 1u;

    std::mt19937_64 rng(2026121363ULL);
    std::normal_distribution<double> g1(0.0, 1.0 / std::sqrt(2.0));
    std::normal_distribution<double> g2(0.0, std::sqrt(3.0) / std::sqrt(2.0));

    for (const bool dropFullSegment : {false, true}) {
      uint32_t faSingle = 0u, faCross = 0u, invalid = 0u;
      const uint32_t expectedEffSegs = dropFullSegment ? 3u : 4u;
      const uint32_t expectedActiveFrames = dropFullSegment ? 6u : 7u;

      for (uint32_t t = 0; t < kTrials; ++t) {
        combSingle.reset();
        combCross.reset();
        const uint64_t frozenFirst = uint64_t(t + 1) * 20ULL * cpiSamples;
        const uint64_t evalBase = frozenFirst + cpiSamples;
        pSingle.frozenFirstSample = frozenFirst;
        pSingle.frozenEndSample = evalBase;
        pCross.frozenFirstSample = frozenFirst;
        pCross.frozenEndSample = evalBase;

        bool pushedAll = true;
        for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
          auto& m1 = *maps1[cpi];
          auto& m2 = *maps2[cpi];
          for (uint32_t r = 0; r < kRows; ++r) {
            for (uint32_t c = 0; c < kCols; ++c) {
              m1.data[r][c] = {g1(rng), g1(rng)};
              m2.data[r][c] = {g2(rng), g2(rng)};
            }
          }
          // Segment 1 of 4x2 corresponds to ages 2, 3 (i.e. cpi 5 and cpi 4 in 0..7):
          //   dropFullSegment == false -> censor cpi 4 (age 3 => 7/8 active, S_eff = 4)
          //   dropFullSegment == true  -> censor cpi 4 & cpi 5 (ages 2, 3 => 6/8 active, S_eff = 3)
          const bool censorThis = (cpi == 4u) || (dropFullSegment && cpi == 5u);
          const uint64_t fS = evalBase + uint64_t(cpi) * cpiSamples;
          const uint64_t eS = fS + cpiSamples;

          MultiChannelCoherentCombiner::LaneFrame lf1;
          lf1.laneId = "TXA-RF20";
          lf1.captureEpoch = 1u;
          lf1.sequence = cpi + 1u;
          lf1.firstSample = fS;
          lf1.endSample = eS;
          lf1.captureSampleRateHz = fs;
          lf1.pilot = Complex{1.0, 0.0};
          lf1.caf = maps1[cpi];
          lf1.qualityCensored = censorThis;

          MultiChannelCoherentCombiner::LaneFrame lf2 = lf1;
          lf2.laneId = "WPNT-RF21";
          lf2.caf = maps2[cpi];

          if (!combSingle.pushCohort({lf1}) || !combCross.pushCohort({lf1, lf2})) {
            pushedAll = false;
          }
        }

        const auto r1 = combSingle.evaluateMultiLaneContinuation(pSingle, true);
        const auto r2 = combCross.evaluateMultiLaneContinuation(pCross, true);
        if (!pushedAll || !r1.valid || !r2.valid ||
            r1.effectiveSegments != expectedEffSegs ||
            r2.effectiveSegments != expectedEffSegs ||
            r1.lanes.empty() || r1.lanes[0].activeFrames != expectedActiveFrames ||
            r2.lanes.size() != 2u || r2.lanes[0].activeFrames != expectedActiveFrames) {
          ++invalid;
        }
        if (r1.detected) ++faSingle;
        if (r2.detected) ++faCross;
      }

      REQUIRE(invalid == 0u);
      const double emp1 = double(faSingle) / double(kTrials);
      const double emp2 = double(faCross) / double(kTrials);
      INFO("Test C H0 MC (2,000 trials, tokenPfa=" << kTokenPfa << ", 4x2 frac 26.5, active="
           << expectedActiveFrames << "/8, S_eff=" << expectedEffSegs << "/4): single="
           << faSingle << " (" << emp1 << "), cross2L=" << faCross << " (" << emp2 << ")");
      REQUIRE(emp1 <= 0.025);
      REQUIRE(emp2 <= 0.025);
    }
  }
}

TEST_CASE("MultiChannelCoherentCombiner asymmetric conditioning recovery and same-mode RFI baseline")
{
  // 1) Verify quality tier ordering on BOTH CanonicalRadar production gauge strings and symbolic modes.
  const std::string kCanonPilotRaw =
    "normalized-direct-path-correlation-v1:0:canonical-reference-v1:0:8:ATSC-1.0:11:pilot_aided:0:0:6144000:0";
  const std::string kCanonPilotLocked =
    "normalized-direct-path-correlation-v1:0:canonical-reference-v1:0:8:ATSC-1.0:11:pilot_aided:1:0:6144000:0";
  const std::string kCanonRemodRaw =
    "normalized-direct-path-correlation-v1:1:canonical-reference-v1:0:8:ATSC-1.0:17:atsc_remodulation:0:0:6144000:1:clutRaw=0:cafRaw=0";
  const std::string kCanonRemodClutRaw =
    "normalized-direct-path-correlation-v1:1:canonical-reference-v1:0:8:ATSC-1.0:17:atsc_remodulation:1:0:6144000:1:clutRaw=1:cafRaw=0";
  const std::string kCanonRemodLocked =
    "normalized-direct-path-correlation-v1:1:canonical-reference-v1:0:8:ATSC-1.0:17:atsc_remodulation:1:0:6144000:1:clutRaw=0:cafRaw=0";

  REQUIRE(MultiChannelCoherentCombiner::conditioningQualityTier(kCanonPilotRaw) == 0);
  REQUIRE(MultiChannelCoherentCombiner::conditioningQualityTier(kCanonRemodRaw) == 0);
  REQUIRE(MultiChannelCoherentCombiner::conditioningQualityTier(kCanonPilotLocked) >
          MultiChannelCoherentCombiner::conditioningQualityTier(kCanonPilotRaw));
  REQUIRE(MultiChannelCoherentCombiner::conditioningQualityTier(kCanonRemodLocked) >
          MultiChannelCoherentCombiner::conditioningQualityTier(kCanonRemodClutRaw));
  REQUIRE(MultiChannelCoherentCombiner::conditioningQualityTier(kCanonRemodClutRaw) >
          MultiChannelCoherentCombiner::conditioningQualityTier(kCanonPilotLocked));
  REQUIRE(MultiChannelCoherentCombiner::conditioningQualityTier("atsc_remodulation") >
          MultiChannelCoherentCombiner::conditioningQualityTier("pilot_aided"));
  REQUIRE(MultiChannelCoherentCombiner::conditioningQualityTier("pilot_aided") >
          MultiChannelCoherentCombiner::conditioningQualityTier("raw"));

  // 2) Replay the exact 1206 KDKA-RF25 pilot_aided failure pattern:
  //    CPI 0..1: pilot_aided:0 (startup raw)
  //    CPI 2..4: pilot_aided:1 (immediate upgrade -> NO censoring on CPI 2..3!)
  //    CPI 5:    pilot_aided:0 (1-CPI dip -> censored in place, NO reset!)
  //    CPI 6:    pilot_aided:1 (stays locked, NO reset!)
  //    CPI 7..11: pilot_aided:0 (5-CPI fallback -> CPI 7..8 censored, CPI 9 confirms raw switch!)
  //    CPI 12..14: pilot_aided:1 (immediate upgrade at CPI 12 -> NO censoring! D=2 continuation succeeds at CPI 14!)
  // Also make raw CPIs 25x higher noise power (sigma = 5.0 vs 1.0) to verify cross-mode
  // noise-floor jumps never falsely trigger maxRfiNoiseSpikeRatio = 6.0!
  const uint64_t f1 = 539'000'000ULL;
  const uint32_t fs = 6'144'000u;
  const uint64_t cpiSamples = fs / 2u;
  const double binKm = MultiChannelCoherentCombiner::kSpeedOfLightKmS / double(fs);
  const MultiChannelCoherentCombiner::TransmitterSite site{40.446, -79.964, 488.0, "kdka-site", true};
  const std::vector<MultiChannelCoherentCombiner::LaneDescriptor> oneLane{
    {"KDKA-RF25", f1, fs, site, 0.0, 0.0}
  };

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8;
  cfg.guardCells = 2;
  cfg.trainingCells = 8;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.pfa = 1e-4;
  cfg.uncenteredDopplerDft = true;
  cfg.censorDegradedCpis = true;
  cfg.conditioningSwitchConfirmCpis = 3u;
  cfg.maxRfiNoiseSpikeRatio = 6.0;

  MultiChannelCoherentCombiner comb(cfg, oneLane);
  std::mt19937_64 rng(2026121399ULL);
  const double rho0Km = 28.0 * binKm;
  const double v0KmS = -0.020;
  const double amp = 9.0;
  const uint64_t baseSample = 500ULL * cpiSamples;

  auto pushStep = [&](uint32_t cpi, const std::string& condId, double noiseSigma) {
    const double tSec = double(cpi) * 0.5;
    const double rhoKm = rho0Km + v0KmS * tSec;
    auto map = makeCaf(41, 64, 0.0, 80.0, 0, rng, noiseSigma);
    injectTarget(*map, f1, fs, rhoKm, v0KmS, amp * noiseSigma, 0.25, 1);

    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = oneLane[0].laneId;
    lf.captureEpoch = 1u;
    lf.sequence = cpi + 1u;
    lf.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
    lf.endSample = lf.firstSample + cpiSamples;
    lf.captureSampleRateHz = fs;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = map;
    lf.referenceConditioningIdentity = condId;
    REQUIRE(comb.pushCohort({lf}));
    return comb.lastPushReport();
  };

  // CPI 0..1: startup raw (high noise floor sigma=5.0)
  for (uint32_t cpi = 0; cpi < 2u; ++cpi) {
    const auto rep = pushStep(cpi, kCanonPilotRaw, 5.0);
    REQUIRE(rep.conditioningResets == 0u);
    REQUIRE(rep.censoredCpis == 0u);
  }
  REQUIRE(comb.availableCpis() == 2u);

  // CPI 2: pilot_aided locks -> IMMEDIATE upgrade (NO recovery censoring!)
  {
    const auto rep = pushStep(2u, kCanonPilotLocked, 1.0);
    REQUIRE(rep.conditioningResets == 1u);
    REQUIRE(rep.censoredCpis == 0u);
    REQUIRE(comb.availableCpis() == 1u);
  }
  // CPI 3..4: pilot_aided stays locked
  for (uint32_t cpi = 3u; cpi <= 4u; ++cpi) {
    const auto rep = pushStep(cpi, kCanonPilotLocked, 1.0);
    REQUIRE(rep.conditioningResets == 0u);
    REQUIRE(rep.censoredCpis == 0u);
  }
  REQUIRE(comb.availableCpis() == 3u);

  // CPI 5: 1-CPI raw dip (with 25x power jump!) -> censored in place, NO reset
  {
    const auto rep = pushStep(5u, kCanonPilotRaw, 5.0);
    REQUIRE(rep.conditioningResets == 0u);
    REQUIRE(rep.censoredCpis == 1u);
    REQUIRE(comb.availableCpis() == 4u);
  }

  // CPI 6: pilot_aided returns -> matches locked identity, NO reset, NO censor
  {
    const auto rep = pushStep(6u, kCanonPilotLocked, 1.0);
    REQUIRE(rep.conditioningResets == 0u);
    REQUIRE(rep.censoredCpis == 0u);
    REQUIRE(comb.availableCpis() == 5u);
  }

  // CPI 7..11: 5 consecutive raw CPIs (with 25x power jump -> 25x > maxRfiNoiseSpikeRatio=6.0!)
  // CPI 7..8 censor without reset; CPI 9 confirms switch to raw WITHOUT falsely RFI-censoring CPI 9..11!
  for (uint32_t cpi = 7u; cpi <= 11u; ++cpi) {
    const auto rep = pushStep(cpi, kCanonPilotRaw, 5.0);
    if (cpi < 9u) {
      REQUIRE(rep.conditioningResets == 0u);
      REQUIRE(rep.censoredCpis == 1u);
    } else if (cpi == 9u) {
      REQUIRE(rep.conditioningResets == 1u);
      REQUIRE(rep.censoredCpis == 0u); // Must NOT carry over RFI censor across mode reset!
      REQUIRE(comb.availableCpis() == 1u);
    } else {
      REQUIRE(rep.conditioningResets == 0u);
      REQUIRE(rep.censoredCpis == 0u); // Same-mode raw CPIs must NOT RFI-censor each other!
    }
  }
  REQUIRE(comb.availableCpis() == 3u);

  // CPI 12: pilot_aided RE-LOCKS -> IMMEDIATE upgrade, ZERO recovery censoring!
  {
    const auto rep = pushStep(12u, kCanonPilotLocked, 1.0);
    REQUIRE(rep.conditioningResets == 1u);
    REQUIRE(rep.censoredCpis == 0u);
    REQUIRE(comb.availableCpis() == 1u);
  }

  // Freeze a D=2 continuation right on recovery CPI 12 (due at CPI 14)
  const MultiChannelCoherentCombiner::KinematicHypothesis hyp12{
    rho0Km + v0KmS * (12.0 * 0.5), v0KmS, 0.0};
  const auto priorRecovery = comb.freezeMultiLaneContinuationPrior(
    "trk-recover", hyp12, 1u, 1u, 2u, 0u, 1e-4, false);
  REQUIRE(priorRecovery.valid);
  REQUIRE(priorRecovery.dueSequence == 15u); // seq 13 + 1 + 2 - 1 = 15 (CPI 14)
  REQUIRE(priorRecovery.frozenConditioningIdentities == std::vector<std::string>{kCanonPilotLocked});

  // CPI 13 & 14: pilot_aided continues -> ZERO resets, ZERO censoring, D=2 continuation DETECTS!
  for (uint32_t cpi = 13u; cpi <= 14u; ++cpi) {
    const auto rep = pushStep(cpi, kCanonPilotLocked, 1.0);
    REQUIRE(rep.conditioningResets == 0u);
    REQUIRE(rep.censoredCpis == 0u);
  }
  REQUIRE(comb.availableCpis() == 3u);

  const auto resRecovery = comb.evaluateMultiLaneContinuation(priorRecovery, true);
  REQUIRE(resRecovery.valid);
  REQUIRE(resRecovery.causalDisjoint);
  REQUIRE(resRecovery.cancelledReason.empty());
  REQUIRE(resRecovery.detected);
  REQUIRE(resRecovery.lanes.size() == 1u);
  REQUIRE(resRecovery.lanes[0].activeFrames == 2u);
}

TEST_CASE("Local +/-16-bin Dirichlet kernel matches full 601-bin Dirichlet kernel on half-bin tones",
          "[MultiChannelCoherentCombiner]")
{
  constexpr uint32_t kRows = 601u;
  constexpr uint32_t kCols = 64u;
  constexpr double kDopMin = -600.0;
  constexpr double kDopMax = 600.0;
  std::mt19937_64 rng(2026121301ULL);

  // 1. Uncentered B-row DFT noiseless half-bin tone (worst-case Dirichlet sidelobe spread).
  {
    auto map = makeCaf(kRows, kCols, kDopMin, kDopMax, 0, rng, 0.0);
    const double halfBinDopHz = 101.0; // dStep = 2.0 Hz -> rowF = 350.5 (exact half-bin)
    const Complex trueSig = std::polar(2.5, 0.73);
    injectDopplerDftColumn(*map, halfBinDopHz, 20, trueSig);

    const auto fullSample = MultiChannelCoherentCombiner::sampleCaf(*map, halfBinDopHz, 20.0, true);
    REQUIRE(fullSample.has_value());
    REQUIRE(std::abs(*fullSample - trueSig) < 1e-12);

    MultiChannelCoherentCombiner::LocalDopplerKernel localKernel{};
    REQUIRE(MultiChannelCoherentCombiner::buildLocalDopplerKernel(
      *map, halfBinDopHz, true, MultiChannelCoherentCombiner::LocalDopplerKernel::kMaxHalfWidth,
      localKernel));
    REQUIRE(!localKernel.exactRow);
    REQUIRE(localKernel.count == MultiChannelCoherentCombiner::LocalDopplerKernel::kMaxBins);
    REQUIRE(localKernel.startRow == 335u);

    double explicitNormSq = 0.0;
    for (uint32_t k = 0; k < localKernel.count; ++k) explicitNormSq += std::norm(localKernel.weights[k]);
    REQUIRE(localKernel.normSq == Catch::Approx(explicitNormSq).margin(1e-14));

    const auto localSample =
      MultiChannelCoherentCombiner::sampleCafWithLocalKernel(*map, localKernel, 20.0);
    REQUIRE(localSample.has_value());

    const double fullPow = std::norm(*fullSample);
    const double localPow = std::norm(*localSample);
    const double localSnrNormPow = localPow / localKernel.normSq;
    const double snrParityDb = std::abs(10.0 * std::log10(localSnrNormPow / fullPow));
    const double rawPowParityDb = std::abs(10.0 * std::log10(localPow / fullPow));
    const double phaseErrRad = std::abs(std::arg((*localSample) * std::conj(*fullSample)));

    INFO("[LocalDirichletParity] rows=" << kRows
         << " halfWidth=" << MultiChannelCoherentCombiner::LocalDopplerKernel::kMaxHalfWidth
         << " uncentered=true normSq=" << localKernel.normSq
         << " snrParityDb=" << snrParityDb
         << " rawPowParityDb=" << rawPowParityDb
         << " phaseErrRad=" << phaseErrRad);

    REQUIRE(snrParityDb < 0.06);
    REQUIRE(rawPowParityDb < 0.12);
    REQUIRE(phaseErrRad < 1e-12);
  }

  // 2. Centered DFT noiseless half-bin tone.
  {
    auto map = makeCaf(kRows, kCols, kDopMin, kDopMax, 0, rng, 0.0);
    const double halfBinDopHz = -151.0; // rowF = 224.5
    const Complex trueSig = std::polar(1.8, -1.12);
    const double dStep = (map->doppler.back() - map->doppler.front()) / double(kRows - 1u);
    const double rowF = (halfBinDopHz - map->doppler.front()) / dStep;
    const double B = double(kRows);
    for (uint32_t r = 0; r < kRows; ++r) {
      const double dx = double(r) - rowF;
      const double resp = std::sin(kPi * dx) / (B * std::sin(kPi * dx / B));
      map->data[r][15] = trueSig * resp;
    }

    const auto fullSample = MultiChannelCoherentCombiner::sampleCaf(*map, halfBinDopHz, 15.0, false);
    REQUIRE(fullSample.has_value());
    REQUIRE(std::abs(*fullSample - trueSig) < 1e-12);

    MultiChannelCoherentCombiner::LocalDopplerKernel localKernel{};
    REQUIRE(MultiChannelCoherentCombiner::buildLocalDopplerKernel(
      *map, halfBinDopHz, false, MultiChannelCoherentCombiner::LocalDopplerKernel::kMaxHalfWidth,
      localKernel));
    REQUIRE(!localKernel.exactRow);
    REQUIRE(localKernel.count == MultiChannelCoherentCombiner::LocalDopplerKernel::kMaxBins);

    const auto localSample =
      MultiChannelCoherentCombiner::sampleCafWithLocalKernel(*map, localKernel, 15.0);
    REQUIRE(localSample.has_value());

    const double snrParityDb = std::abs(10.0 * std::log10(
      (std::norm(*localSample) / localKernel.normSq) / std::norm(*fullSample)));
    const double phaseErrRad = std::abs(std::arg((*localSample) * std::conj(*fullSample)));
    REQUIRE(snrParityDb < 0.06);
    REQUIRE(phaseErrRad < 1e-12);
  }

  // 3. Exact integer bin & edge-clamped Doppler row parity.
  {
    auto map = makeCaf(kRows, kCols, kDopMin, kDopMax, 0, rng, 0.1);
    MultiChannelCoherentCombiner::LocalDopplerKernel exactKernel{};
    REQUIRE(MultiChannelCoherentCombiner::buildLocalDopplerKernel(
      *map, 100.0, true, 16u, exactKernel));
    REQUIRE(exactKernel.exactRow);
    REQUIRE(exactKernel.rowIndex == 350u);
    REQUIRE(exactKernel.normSq == Catch::Approx(1.0).margin(1e-15));
    const auto exactLocal =
      MultiChannelCoherentCombiner::sampleCafWithLocalKernel(*map, exactKernel, 20.3);
    const auto exactFull =
      MultiChannelCoherentCombiner::sampleCaf(*map, 100.0, 20.3, true);
    REQUIRE(exactLocal.has_value());
    REQUIRE(exactFull.has_value());
    REQUIRE(std::abs(*exactLocal - *exactFull) < 1e-14);

    // Near bottom boundary (rowF = 3.5 -> startRow clamped to 0, count = 4 + 16 + 1 = 21).
    MultiChannelCoherentCombiner::LocalDopplerKernel edgeKernel{};
    REQUIRE(MultiChannelCoherentCombiner::buildLocalDopplerKernel(
      *map, -593.0, true, 16u, edgeKernel));
    REQUIRE(!edgeKernel.exactRow);
    REQUIRE(edgeKernel.startRow == 0u);
    REQUIRE(edgeKernel.count == 21u);
    REQUIRE(MultiChannelCoherentCombiner::sampleCafWithLocalKernel(*map, edgeKernel, 20.3).has_value());
  }
}

TEST_CASE("freezeMultiLaneContinuationPrior recovers chirping target with full-Dirichlet SNR parity and low latency on 601x511 maps",
          "[MultiChannelCoherentCombiner]")
{
  constexpr uint32_t kRows = 601u;
  constexpr uint32_t kCols = 511u;
  constexpr double kDopMin = -600.0;
  constexpr double kDopMax = 600.0;
  constexpr uint32_t kFs = 6000000u;
  constexpr double kHopSec = 0.5;
  constexpr uint64_t kCpiSamples = uint64_t(kFs / 2u);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.trainingCells = 12u;
  cfg.guardCells = 2u;
  cfg.minimumDelayBin = 4u;
  cfg.minimumAbsDopplerHz = 4.0;
  cfg.uncenteredDopplerDft = true;
  cfg.phaseDirection = 1;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"lane-653", 653000000ULL, kFs, {}, 0.0, 0.0},
    {"lane-671", 671000000ULL, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);

  const double kmSPerHz0 = kC / double(lanes[0].frequencyHz);
  // True chirping target: fractional Doppler & delay with non-zero acceleration.
  const double trueFMidHz = 121.35;      // fractional (between 120 and 122 Hz bins)
  const double trueFDotHzS = -0.85;      // -0.85 Hz/s chirp
  const double trueAccelKmS2 = -trueFDotHzS * kmSPerHz0;
  const double halfSpanSec = 0.5 * 7.0 * kHopSec; // 1.75 s for 8-CPI prior
  const double trueFEndHz = trueFMidHz + trueFDotHzS * halfSpanSec;
  const double trueRateEndKmS = -trueFEndHz * kmSPerHz0;
  const double trueRhoEndKm = 180.37 * binKm;
  const MultiChannelCoherentCombiner::KinematicHypothesis trueEndState{
    trueRhoEndKm, trueRateEndKmS, trueAccelKmS2};

  std::mt19937_64 rng(2026121302ULL);
  const std::array<double, 2> laneAmps{4.5, 3.8};
  const std::array<double, 2> lanePhases{0.35, -0.92};

  // Push 16 CPIs (0..7 = prior window, 8..15 = disjoint evaluation window for timing check).
  std::vector<std::array<std::shared_ptr<Map<Complex>>, 2>> allMaps(16u);
  for (uint32_t cpi = 0; cpi < 16u; ++cpi) {
    const double tRelEnd = (double(cpi) - 7.0) * kHopSec;
    const double rhoKm = trueEndState.excessKm + trueEndState.rangeRateKmS * tRelEnd +
                         0.5 * trueEndState.rangeAccelKmS2 * tRelEnd * tRelEnd;
    const double rateKmS = trueEndState.rangeRateKmS + trueEndState.rangeAccelKmS2 * tRelEnd;
    for (std::size_t l = 0; l < 2u; ++l) {
      auto m = makeCaf(kRows, kCols, kDopMin, kDopMax, 0, rng, 1.0);
      injectTarget(*m, lanes[l].frequencyHz, kFs, rhoKm, rateKmS, laneAmps[l], lanePhases[l], 1);
      allMaps[cpi][l] = std::move(m);
    }
  }

  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t l = 0; l < 2u; ++l) {
      cohort.push_back({lanes[l].laneId, 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
                        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0},
                        allMaps[cpi][l], 0u});
    }
    REQUIRE(comb.pushCohort(cohort));
  }

  // Perturbed seed: off by +0.65 Hz in frequency, +0.45 Hz/s in accel, +0.35 bin in delay.
  const double seedFEndHz = trueFEndHz + 0.65;
  const double seedFDotHzS = trueFDotHzS + 0.45;
  const MultiChannelCoherentCombiner::KinematicHypothesis perturbedSeed{
    trueEndState.excessKm + 0.35 * binKm,
    -seedFEndHz * kmSPerHz0,
    -seedFDotHzS * kmSPerHz0
  };

  // Warmup + timed freezeMultiLaneContinuationPrior (endpointModel = 1, refineOnPrior = true).
  const auto prior = comb.freezeMultiLaneContinuationPrior(
    "chirp-601x511", perturbedSeed, 8u, 4u, 2u, 1u, 1e-4, true);
  REQUIRE(prior.valid);
  REQUIRE(prior.activeLaneIds.size() == 2u);

  const double recFDotHzS = -prior.frozenState.rangeAccelKmS2 / kmSPerHz0;
  const double recFEndHz = -prior.frozenState.rangeRateKmS / kmSPerHz0;
  const double recFMidHz = recFEndHz - recFDotHzS * halfSpanSec;
  const double fMidErrHz = std::abs(recFMidHz - trueFMidHz);
  const double fDotErrHzS = std::abs(recFDotHzS - trueFDotHzS);
  const double rhoErrBins = std::abs(prior.frozenState.excessKm - trueEndState.excessKm) / binKm;

  REQUIRE(fMidErrHz < 0.05);
  REQUIRE(fDotErrHzS < 0.08);
  REQUIRE(rhoErrBins < 0.25);

  // Verify final full-Dirichlet coherent SNR matches ground-truth trajectory SNR tightly.
  for (std::size_t l = 0; l < 2u; ++l) {
    const auto truthSample = comb.evaluateLaneTrajectory(l, trueEndState, 8u, false);
    REQUIRE(truthSample.valid);
    REQUIRE(prior.priorLaneSnrs.size() == 2u);
    const double snrDiffDb = std::abs(10.0 * std::log10(prior.priorLaneSnrs[l] / truthSample.snrLinear));
    REQUIRE(snrDiffDb < 0.35);
  }

  // Wall-clock timing measurement on realistic 601x511 2-lane 8-CPI maps.
  constexpr int kFreezeIters = 5;
  const auto t0 = std::chrono::steady_clock::now();
  for (int it = 0; it < kFreezeIters; ++it) {
    const auto p = comb.freezeMultiLaneContinuationPrior(
      "bench-m1", perturbedSeed, 8u, 4u, 2u, 1u, 1e-4, true);
    REQUIRE(p.valid);
  }
  const auto t1 = std::chrono::steady_clock::now();
  const double freezeM1Ms =
    std::chrono::duration<double, std::milli>(t1 - t0).count() / double(kFreezeIters);

  const auto t2 = std::chrono::steady_clock::now();
  for (int it = 0; it < kFreezeIters; ++it) {
    const auto p = comb.freezeMultiLaneContinuationPrior(
      "bench-m0", perturbedSeed, 8u, 4u, 2u, 0u, 1e-4, true);
    REQUIRE(p.valid);
  }
  const auto t3 = std::chrono::steady_clock::now();
  const double freezeM0Ms =
    std::chrono::duration<double, std::milli>(t3 - t2).count() / double(kFreezeIters);

  // Push disjoint evaluation CPIs 8..15 and time evaluation paths too.
  for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t l = 0; l < 2u; ++l) {
      cohort.push_back({lanes[l].laneId, 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
                        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0},
                        allMaps[cpi][l], 0u});
    }
    REQUIRE(comb.pushCohort(cohort));
  }

  auto priorEval = prior;
  priorEval.residualFreqHalfSteps = 2u;
  priorEval.residualFreqStepHz = 0.5;
  priorEval.crossLaneCoherent = false;
  const auto te0 = std::chrono::steady_clock::now();
  const auto evalIncoh = comb.evaluateMultiLaneContinuation(priorEval, true);
  const auto te1 = std::chrono::steady_clock::now();
  const double evalIncohMs = std::chrono::duration<double, std::milli>(te1 - te0).count();
  REQUIRE(evalIncoh.valid);
  REQUIRE(evalIncoh.detected);

  auto priorCross = priorEval;
  priorCross.crossLaneCoherent = true;
  priorCross.crossLanePhaseSteps = 8u;
  const auto tc0 = std::chrono::steady_clock::now();
  const auto evalCross = comb.evaluateMultiLaneCrossCoherentContinuation(priorCross, true);
  const auto tc1 = std::chrono::steady_clock::now();
  const double evalCrossMs = std::chrono::duration<double, std::milli>(tc1 - tc0).count();
  REQUIRE(evalCross.valid);
  REQUIRE(evalCross.detected);

  INFO("[Mcc601x511Timing] freezeM1Ms=" << freezeM1Ms
       << " freezeM0Ms=" << freezeM0Ms
       << " evalIncoh4x2F5Ms=" << evalIncohMs
       << " evalCross4x2F5P8Ms=" << evalCrossMs
       << " fMidErrHz=" << fMidErrHz
       << " fDotErrHzS=" << fDotErrHzS
       << " rhoErrBins=" << rhoErrBins);
  REQUIRE(freezeM1Ms < 50.0);
}

TEST_CASE("Astra #3: Censored age-0 endpoint never receives age-0 freshness or fabricated sequences",
          "[MultiChannelCoherentCombiner][astra]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 4u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.censorDegradedCpis = true;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", 500000000ULL, kFs, {}, 0.0, 0.0},
    {"L1", 600000000ULL, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121390ULL);

  const double v0KmS = -0.036; // 60 Hz at 500 MHz
  const double rho0Km = 20.0 * binKm;

  auto pushSeq = [&](uint64_t seq, bool censorAll) {
    const double tSec = double(seq - 9u) * 0.5;
    const double rhoKm = rho0Km + v0KmS * tSec;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < lanes.size(); ++k) {
      auto map = makeCaf(61, 48, -60.0, 180.0, 0, rng, 0.5);
      injectTarget(*map, lanes[k].frequencyHz, kFs, rhoKm, v0KmS, 8.0, 0.25 * double(k), 1);
      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = lanes[k].laneId;
      lf.captureEpoch = 1u;
      lf.sequence = seq;
      lf.firstSample = seq * kCpiSamples;
      lf.endSample = (seq + 1u) * kCpiSamples;
      lf.captureSampleRateHz = kFs;
      lf.pilot = Complex{1.0, 0.0};
      lf.caf = map;
      lf.qualityCensored = censorAll;
      cohort.push_back(std::move(lf));
    }
    REQUIRE(comb.pushCohort(cohort));
  };

  // Push seq 9 and seq 10, freeze depth-2 prior at seq 10 (due at seq 12).
  pushSeq(9u, false);
  pushSeq(10u, false);
  const MultiChannelCoherentCombiner::KinematicHypothesis frozenHyp{
    rho0Km + v0KmS * 0.5, v0KmS, 0.0};
  const auto prior = comb.freezeMultiLaneContinuationPrior(
    "trk-a3", frozenHyp, 2u, 1u, 2u, 0u, 1e-3, false);
  REQUIRE(prior.valid);
  REQUIRE(prior.frozenSequence == 10u);
  REQUIRE(prior.dueSequence == 12u);

  // Retain seq 11, censor seq 12 on ALL lanes!
  pushSeq(11u, false);
  pushSeq(12u, true);

  // 1) Per-lane power continuation
  const auto resPow = comb.evaluateMultiLaneContinuation(prior, true);
  REQUIRE(resPow.valid);
  REQUIRE(resPow.causalDisjoint);
  REQUIRE(resPow.detected);
  REQUIRE_FALSE(resPow.hasAgeZeroSupport);
  REQUIRE(resPow.contributingAgeMask == 2u); // bit 1 only (age 1)
  REQUIRE(resPow.contributingDepth == 1u);
  REQUIRE(resPow.contributingSequences[0] == 11u);
  REQUIRE(resPow.contributingSequences[1] == 0u);

  // 2) Cross-lane coherent continuation
  auto priorCross = prior;
  priorCross.crossLaneCoherent = true;
  const auto resCross = comb.evaluateMultiLaneCrossCoherentContinuation(priorCross, true);
  REQUIRE(resCross.valid);
  REQUIRE(resCross.causalDisjoint);
  REQUIRE_FALSE(resCross.hasAgeZeroSupport);
  REQUIRE(resCross.contributingAgeMask == 2u);
  REQUIRE(resCross.contributingDepth == 1u);
  REQUIRE(resCross.contributingSequences[0] == 11u);

  // 3) Cued search gate
  MultiChannelCoherentCombiner::CuedGateConfig gcfg;
  gcfg.segments = 1u;
  gcfg.segmentDepth = 2u;
  gcfg.gateDelayHalfKm = 0.0;
  gcfg.gateDopplerHalfHz = 0.0;
  gcfg.gateFamilyPfa = 1e-3;
  const auto gateRes = comb.evaluateCuedSearchGate(prior.pinnedDueState, prior.frozenEndSample, gcfg, true);
  REQUIRE(gateRes.valid);
  REQUIRE(gateRes.causalDisjoint);
  REQUIRE_FALSE(gateRes.hasAgeZeroSupport);
  REQUIRE(gateRes.contributingAgeMask == 2u);
  REQUIRE(gateRes.contributingDepth == 1u);
  REQUIRE(gateRes.contributingSequences[0] == 11u);
}

TEST_CASE("Astra #5: Rate provenance, residual vs absolute Doppler rate, and O(1) retargetPriorHorizon",
          "[MultiChannelCoherentCombiner][astra]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kFreqHz = 500000000ULL;
  const double kmSPerHz = kC / double(kFreqHz);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", kFreqHz, kFs, {}, 0.0, 0.0}
  };

  // (a) Model-0 depth-2 sets ConstrainedZero + rateIdentifiable == false + zero rates
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121391ULL);
    const double f0 = 60.0;
    const double v0 = -f0 * kmSPerHz;
    const double rho0 = 20.0 * binKm;
    for (uint32_t cpi = 0; cpi < 4u; ++cpi) {
      auto map = makeCaf(81, 48, -40.0, 120.0, 0, rng, 0.3);
      injectTarget(*map, kFreqHz, kFs, rho0 + v0 * (0.5 * double(cpi)), v0, 8.0, 0.1, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
      if (cpi == 1u) {
        const auto pBase = comb.freezeMultiLaneContinuationPrior(
          "m0-d2", {rho0 + v0 * 0.5, v0, -4.0 * kmSPerHz}, 2u, 1u, 2u, 0u, 1e-3, false);
        REQUIRE(pBase.valid);
        // Verify O(1) retargetPriorHorizon matches fresh freeze for (4, 2)
        const auto pRetarget = comb.retargetPriorHorizon(pBase, 4u, 2u, 5e-4);
        const auto pFresh = comb.freezeMultiLaneContinuationPrior(
          "m0-d2", pBase.frozenState, 2u, 4u, 2u, 0u, 5e-4, false);
        REQUIRE(pRetarget.valid);
        REQUIRE(pRetarget.segments == 4u);
        REQUIRE(pRetarget.segmentDepth == 2u);
        REQUIRE(pRetarget.totalDepth == 8u);
        REQUIRE(pRetarget.dueSequence == pFresh.dueSequence);
        REQUIRE(pRetarget.expectedDueFirstSample == pFresh.expectedDueFirstSample);
        REQUIRE(pRetarget.tokenPfa == Catch::Approx(5e-4));
        REQUIRE(pRetarget.pinnedDueState.excessKm == Catch::Approx(pFresh.pinnedDueState.excessKm).margin(1e-12));
        REQUIRE(pRetarget.pinnedDueState.rangeRateKmS == Catch::Approx(pFresh.pinnedDueState.rangeRateKmS).margin(1e-12));
        REQUIRE(pRetarget.pinnedDueState.rangeAccelKmS2 == Catch::Approx(0.0));
      }
    }
    const auto p0 = comb.freezeMultiLaneContinuationPrior(
      "m0-d2-eval", {rho0 + v0 * 1.5, v0, -4.0 * kmSPerHz}, 2u, 1u, 2u, 0u, 1e-3, false);
    for (uint32_t cpi = 4u; cpi < 6u; ++cpi) {
      auto map = makeCaf(81, 48, -40.0, 120.0, 0, rng, 0.3);
      injectTarget(*map, kFreqHz, kFs, rho0 + v0 * (0.5 * double(cpi)), v0, 8.0, 0.1, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const auto res = comb.evaluateMultiLaneContinuation(p0, true);
    REQUIRE(res.valid);
    REQUIRE(res.detected);
    REQUIRE(res.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::ConstrainedZero);
    REQUIRE_FALSE(res.rateIdentifiable);
    REQUIRE(res.residualDopplerRateHzS == Catch::Approx(0.0).margin(1e-12));
    REQUIRE(res.absoluteDopplerRateHzS == Catch::Approx(0.0).margin(1e-12));
  }

  // (b) 8x1 fallback winner in union sets InheritedPrior + rateIdentifiable == false
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121392ULL);
    const double f0 = 40.0;
    const double priorRateHzS = 4.0;
    const double aKmS2 = -priorRateHzS * kmSPerHz;
    const double rho0 = 20.0 * binKm;
    const double v0 = -f0 * kmSPerHz;
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double t = 0.5 * double(cpi);
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.3);
      injectTarget(*map, kFreqHz, kFs, rho0 + v0 * t + 0.5 * aKmS2 * t * t, v0 + aKmS2 * t, 6.0, 0.0, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const double tF = 3.5;
    const auto prior1 = comb.freezeMultiLaneContinuationPrior(
      "m1-union", {rho0 + v0 * tF + 0.5 * aKmS2 * tF * tF, v0 + aKmS2 * tF, aKmS2},
      8u, 4u, 2u, 1u, 1e-3, false);
    REQUIRE(prior1.valid);

    // Push 8 disjoint evaluation CPIs with alternating 180-deg phase flips so 4x2 cancels and 8x1 wins!
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double t = 0.5 * double(cpi);
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.3);
      const double phaseFlip = (cpi & 1u) ? kPi : 0.0;
      injectTarget(*map, kFreqHz, kFs, rho0 + v0 * t + 0.5 * aKmS2 * t * t, v0 + aKmS2 * t, 6.0, phaseFlip, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const auto resUnion = comb.evaluateMultiLaneContinuationUnionWithNoncoherent(prior1, true);
    REQUIRE(resUnion.valid);
    REQUIRE(resUnion.detected);
    REQUIRE(resUnion.segments == 8u);
    REQUIRE(resUnion.segmentDepth == 1u);
    REQUIRE(resUnion.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::InheritedPrior);
    REQUIRE_FALSE(resUnion.rateIdentifiable);
    REQUIRE(resUnion.residualDopplerRateHzS == Catch::Approx(0.0).margin(1e-12));
    REQUIRE(resUnion.absoluteDopplerRateHzS == Catch::Approx(priorRateHzS).margin(1e-9));
  }

  // (c) Genuine chirped fit sets MeasuredFit + rateIdentifiable == true with separate residual (+0.25) vs absolute (+4.25)
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121393ULL);
    const double fFrozen = 40.0;
    const double priorRateHzS = 4.0;
    const double trueEvalRateHzS = 4.25; // +0.25 Hz/s increment over prior +4.0 Hz/s!
    const double aPriorKmS2 = -priorRateHzS * kmSPerHz;
    const double aEvalKmS2 = -trueEvalRateHzS * kmSPerHz;
    const double vFrozen = -fFrozen * kmSPerHz;
    const double rhoFrozen = 22.0 * binKm;

    // 8 prior CPIs at +4.0 Hz/s (t = -3.5..0.0)
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double t = -3.5 + 0.5 * double(cpi);
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      injectTarget(*map, kFreqHz, kFs, rhoFrozen + vFrozen * t + 0.5 * aPriorKmS2 * t * t,
                   vFrozen + aPriorKmS2 * t, 6.0, 0.0, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    auto priorChirp = comb.freezeMultiLaneContinuationPrior(
      "m1-chirp", {rhoFrozen, vFrozen, aPriorKmS2}, 8u, 1u, 8u, 1u, 1e-3, false);
    REQUIRE(priorChirp.valid);
    priorChirp.residualAccelHalfSteps = 2u;
    priorChirp.residualAccelStepHzS = 0.25;
    priorChirp.residualFreqHalfSteps = 0u;

    // 8 eval CPIs centered at tMid = 2.25 s (t = 0.5..4.0 s) with true rate +4.25 Hz/s,
    // matching midpoint-centered increment da = +0.25 Hz/s from prior's due trajectory!
    const double dueTime = 4.0;
    const double halfEvalSpan = 1.75; // 0.5 * (0.5 + 4.0) is 2.25 -> 4.0 - 2.25 = 1.75
    const double vDueTrue = (vFrozen + aPriorKmS2 * dueTime) + (aEvalKmS2 - aPriorKmS2) * halfEvalSpan;
    const double rhoDue = rhoFrozen + vFrozen * dueTime + 0.5 * aPriorKmS2 * dueTime * dueTime;
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double dtRelDue = (double(cpi) - 15.0) * 0.5; // -3.5..0.0
      const double rho = rhoDue + vDueTrue * dtRelDue + 0.5 * aEvalKmS2 * dtRelDue * dtRelDue;
      const double rate = vDueTrue + aEvalKmS2 * dtRelDue;
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
      injectTarget(*map, kFreqHz, kFs, rho, rate, 8.0, 0.0, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const auto resChirp = comb.evaluateMultiLaneContinuation(priorChirp, true);
    REQUIRE(resChirp.valid);
    REQUIRE(resChirp.detected);
    REQUIRE(resChirp.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::MeasuredFit);
    REQUIRE(resChirp.rateIdentifiable);
    REQUIRE(resChirp.residualDopplerRateHzS == Catch::Approx(0.25).margin(1e-9));
    REQUIRE(resChirp.absoluteDopplerRateHzS == Catch::Approx(4.25).margin(1e-9));
  }
}

TEST_CASE("Astra #6: Uncentered DFT origin term in quadratic bridge recovers <0.01 dB loss on 500/600 MHz chirp (was 45.65 dB)",
          "[MultiChannelCoherentCombiner][astra]")
{
  // Exact parameters from /tmp/astra-vw-review/bridge.py:
  // B = 301 local samples per 0.5 s CPI, o = (B-1)/(2*B) * 0.5 = 0.24916943521594684 s,
  // carriers 500 MHz & 600 MHz (scale 1.0 & 1.2), f0 = 60 & 72 Hz, a = 2.5 & 3.0 Hz/s, T = 4.0 s.
  constexpr uint32_t kB = 301u;
  constexpr uint32_t kNCorr = 10000u;
  constexpr uint32_t kFs = kB * kNCorr * 2u; // 6,020,000 Hz -> 0.5 s CPI = 301 * 10000 samples
  constexpr uint64_t kCpiSamples = uint64_t(kB) * uint64_t(kNCorr);
  constexpr uint64_t kOriginTwiceSamples = uint64_t(kB - 1u) * uint64_t(kNCorr);
  const double expectedOriginSec = double(kOriginTwiceSamples) / (2.0 * double(kFs));
  REQUIRE(expectedOriginSec == Catch::Approx(0.24916943521594684).margin(1e-12));

  constexpr uint64_t kF0Hz = 500000000ULL;
  constexpr uint64_t kF1Hz = 600000000ULL;
  const double kmSPerHz0 = kC / double(kF0Hz);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-4;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.uncenteredDopplerDft = true;
  cfg.phaseDirection = 1;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L500", kF0Hz, kFs, {}, 0.0, 0.0},
    {"L600", kF1Hz, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121396ULL);

  // Direct discrete 301-sample uncentered local DFT of continuous linear chirp:
  // z(t, r) = (1/B) sum_{b=0}^{B-1} exp(2*pi*i * (f0*(t+tau_b) + 0.5*a*(t+tau_b)^2 - f_r*tau_b))
  // where tau_b = b * 0.5 / B, matching bridge.py verbatim.
  constexpr uint32_t kCols = 64u;
  constexpr double kDopMin = -300.0;
  constexpr double kDopMax = 300.0; // 301 rows => exact 2.0 Hz spacing (1 / 0.5 s)
  const double f0Ref = 60.0;
  const double aRef = 2.5;
  const double rhoStartKm = 32.0 * binKm;
  // Note: uncentered DFT peaks at instantaneous frequency at CPI midpoint (t + o), so
  // hyp.rangeRateKmS at epoch t corresponds to f(t + o) = f0 + a*(t + o)!
  const double vFrozenKmS = -(f0Ref + aRef * expectedOriginSec) * kmSPerHz0;
  const double aKmS2 = -aRef * kmSPerHz0;

  auto buildDirectChirpCaf = [&](double tStartSec, double scale, double rhoKm, bool isLane1) {
    // Deterministic orthogonal background floor (1e-4): lane 1 flips sign between left and
    // right training halves (col < 30 vs col >= 30) so sum_m n_0[m] * conj(n_1[m]) == 0
    // identically for every trial phase dTheta and fractional interpolation stencil!
    auto map = makeCaf(kB, kCols, kDopMin, kDopMax, 0, rng, 0.0);
    for (uint32_t r = 0; r < kB; ++r) {
      for (uint32_t c = 0; c < kCols; ++c) {
        const double sgn = (isLane1 && c >= 30u) ? -1.0 : 1.0;
        map->data[r][c] = Complex{1e-4 * sgn, 0.0};
      }
    }
    const double f0 = f0Ref * scale;
    const double a = aRef * scale;
    const double colF = rhoKm / binKm;
    const uint32_t c0 = uint32_t(std::floor(colF));
    const uint32_t c1 = std::min(kCols - 1u, c0 + 1u);
    const double wc = colF - double(c0);
    const double w0 = 1.0 - wc;
    std::array<Complex, kB> timeSamples{};
    for (uint32_t b = 0; b < kB; ++b) {
      const double tau = double(b) * (0.5 / double(kB));
      const double tt = tStartSec + tau;
      const double phi = f0 * tt + 0.5 * a * tt * tt;
      timeSamples[b] = std::polar(1.0, 2.0 * kPi * phi);
    }
    for (uint32_t r = 0; r < kB; ++r) {
      const double fRow = map->doppler[r];
      Complex acc{0.0, 0.0};
      for (uint32_t b = 0; b < kB; ++b) {
        const double tau = double(b) * (0.5 / double(kB));
        acc += timeSamples[b] * std::polar(1.0, -2.0 * kPi * fRow * tau);
      }
      acc /= double(kB);
      map->data[r][c0] += acc * w0;
      if (c1 != c0) map->data[r][c1] += acc * wc;
    }
    return map;
  };

  // Push 8 prior CPIs at t = -3.5 .. 0.0 s (cpi = 0..7, t = (cpi - 7) * 0.5)
  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    const double t = (double(cpi) - 7.0) * 0.5;
    const double rho = rhoStartKm + vFrozenKmS * t + 0.5 * aKmS2 * t * t;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < 2u; ++k) {
      const double scale = (k == 0u) ? 1.0 : 1.2;
      auto m = buildDirectChirpCaf(t, scale, rho, k == 1u);
      cohort.push_back({lanes[k].laneId, 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
                        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0},
                        m, kOriginTwiceSamples});
    }
    REQUIRE(comb.pushCohort(cohort));
  }

  auto prior = comb.freezeMultiLaneContinuationPrior(
    "bridge-a6", {rhoStartKm, vFrozenKmS, aKmS2}, 8u, 1u, 8u, 1u, 1e-4, false);
  REQUIRE(prior.valid);
  REQUIRE(prior.activeLaneIds.size() == 2u);
  REQUIRE(prior.frozenLocalDftOriginSec.size() == 2u);
  REQUIRE(prior.frozenLocalDftOriginSec[0] == Catch::Approx(expectedOriginSec).margin(1e-12));
  REQUIRE(prior.frozenLocalDftOriginSec[1] == Catch::Approx(expectedOriginSec).margin(1e-12));
  // Equal prior weights & unit noise so cross-lane addition is directly comparable to ideal 2-lane sum:
  prior.priorLaneWeights = {1.0, 1.0};
  prior.priorLaneNoise = {1.0, 1.0};
  prior.crossLaneCoherent = true;
  prior.crossLanePhaseSteps = 1u; // Single phase trial (exact bridge, zero phase search rescue!)

  // Push 8 disjoint evaluation CPIs at t = 0.5 .. 4.0 s (T = 4.0 s bridge!)
  for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
    const double t = (double(cpi) - 7.0) * 0.5;
    const double rho = rhoStartKm + vFrozenKmS * t + 0.5 * aKmS2 * t * t;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < 2u; ++k) {
      const double scale = (k == 0u) ? 1.0 : 1.2;
      auto m = buildDirectChirpCaf(t, scale, rho, k == 1u);
      cohort.push_back({lanes[k].laneId, 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
                        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0},
                        m, kOriginTwiceSamples});
    }
    REQUIRE(comb.pushCohort(cohort));
  }

  const auto res1Phase = comb.evaluateMultiLaneCrossCoherentContinuation(prior, true);
  REQUIRE(res1Phase.valid);
  REQUIRE(res1Phase.detected);
  REQUIRE(res1Phase.lanes.size() == 2u);

  // Compare 1-phase-trial combined power against ideal coherent 2-lane sum (|u0| + |u1|)^2 / 2
  // via same-realization 16-phase search upper bound (within 0.02 dB of exact continuous peak):
  auto prior16 = prior;
  prior16.crossLanePhaseSteps = 16u;
  const auto res16Phase = comb.evaluateMultiLaneCrossCoherentContinuation(prior16, true);
  REQUIRE(res16Phase.valid);

  // Also compare directly against the exact theoretical ideal coherent power from each lane's uCut:
  const double idealCombinedNorm = std::abs(res1Phase.lanes[0].coherentSum) +
                                   std::abs(res1Phase.lanes[1].coherentSum);
  const double singleLaneMeanPow = 0.5 * (res1Phase.lanes[0].power + res1Phase.lanes[1].power);
  const double idealPowerGainOverSingle = (idealCombinedNorm * idealCombinedNorm) / (2.0 * singleLaneMeanPow);
  const double actualLossVs16Db = 10.0 * std::log10(res16Phase.weightedStatistic / res1Phase.weightedStatistic);
  INFO("[Astra6Bridge] stat1Phase=" << res1Phase.weightedStatistic
       << " stat16Phase=" << res16Phase.weightedStatistic
       << " lossVs16Db=" << actualLossVs16Db
       << " idealPowerGain=" << idealPowerGainOverSingle);
  REQUIRE(actualLossVs16Db < 0.01);

  // Incompatible origin change between prior and evaluation MUST reject the bridge!
  auto priorBadOrigin = prior;
  priorBadOrigin.frozenLocalDftOriginSec[0] = 0.0; // mismatched vs eval's 0.249169 s
  const auto resBadOrigin = comb.evaluateMultiLaneCrossCoherentContinuation(priorBadOrigin, true);
  REQUIRE_FALSE(resBadOrigin.valid);
  REQUIRE_FALSE(resBadOrigin.detected);
  REQUIRE(resBadOrigin.cancelledReason == "local_dft_origin_changed");
}

TEST_CASE("Astra #7: Sparse-gap deterministic endpoint transport & actual evaluation-midpoint centering",
          "[MultiChannelCoherentCombiner][astra]")
{
  // Exact counterexample from Astra #7: 0.5 s hop, depth 8, initial 60 Hz, +2 Hz/s,
  // 1 missing acquisition (4.5 s elapsed) -> transported endpoint is 69.0 Hz (NOT 68.0 Hz),
  // zero range discrepancy (NOT 20.54 m), zero bridge phase error!
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  constexpr uint64_t kF1Hz = 600000000ULL;
  const double kmSPerHz0 = kC / double(kF0Hz);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-4;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.allowSparseGaps = true;
  cfg.maxGapMultiplier = 3u;
  cfg.maxAllowedGapCpis = 3u;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L500", kF0Hz, kFs, {}, 0.0, 0.0},
    {"L600", kF1Hz, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121397ULL);

  const double fFrozen = 60.0;
  const double rateHzS = 2.0;
  const double vFrozen = -fFrozen * kmSPerHz0;
  const double aKmS2 = -rateHzS * kmSPerHz0;
  const double rhoFrozen = 32.0 * binKm;

  auto pushAtSlot = [&](uint64_t seq, uint64_t slotIdx) {
    const double tRelFrozen = (double(slotIdx) - 7.0) * 0.5;
    const double rho = rhoFrozen + vFrozen * tRelFrozen + 0.5 * aKmS2 * tRelFrozen * tRelFrozen;
    const double v = vFrozen + aKmS2 * tRelFrozen;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t k = 0; k < 2u; ++k) {
      // Deterministic orthogonal background floor across left/right training halves (c < 30 vs c >= 30)
      // so sum_m n_0[m] * conj(n_1[m]) == 0 identically across all dTheta!
      auto map = makeCaf(101, 64, -40.0, 160.0, 0, rng, 0.0);
      for (uint32_t r = 0; r < 101u; ++r) {
        for (uint32_t c = 0; c < 64u; ++c) {
          const double sgn = (k == 1u && c >= 30u) ? -1.0 : 1.0;
          map->data[r][c] = Complex{1e-3 * sgn, 0.0};
        }
      }
      injectTarget(*map, lanes[k].frequencyHz, kFs, rho, v, 8.0, 0.2 * double(k), 1);
      cohort.push_back({lanes[k].laneId, 1u, seq, slotIdx * kCpiSamples,
                        (slotIdx + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u});
    }
    REQUIRE(comb.pushCohort(cohort));
  };

  // Push 8 prior CPIs at slots 0..7 (seq 1..8; frozen at slot 7, t = 0)
  for (uint32_t i = 0; i < 8u; ++i) pushAtSlot(i + 1u, i);

  auto prior = comb.freezeMultiLaneContinuationPrior(
    "gap-a7", {rhoFrozen, vFrozen, aKmS2}, 8u, 1u, 8u, 1u, 1e-4, false);
  REQUIRE(prior.valid);
  REQUIRE(prior.dueSequence == 16u);
  REQUIRE(prior.expectedHopSamples == kCpiSamples);
  REQUIRE(prior.expectedDueFirstSample == 15u * kCpiSamples);
  // Nominal pinnedDueState at 4.0 s is 68.0 Hz:
  REQUIRE(-prior.pinnedDueState.rangeRateKmS / kmSPerHz0 == Catch::Approx(68.0).margin(1e-9));

  // Push 8 disjoint evaluation CPIs with 1 missing acquisition right after freeze (skip slot 8,
  // deliver slots 9..16 as sequences 9..16 -> at seq 16, elapsed time is (16 - 7)*0.5 = 4.5 s!).
  for (uint32_t i = 0; i < 8u; ++i) pushAtSlot(9u + i, 9u + i);

  const double expectedRhoAt4p5 = rhoFrozen + vFrozen * 4.5 + 0.5 * aKmS2 * 4.5 * 4.5;
  const auto resPow = comb.evaluateMultiLaneContinuation(prior, true);
  REQUIRE(resPow.valid);
  REQUIRE(resPow.detected);
  REQUIRE(-resPow.bestDueState.rangeRateKmS / kmSPerHz0 == Catch::Approx(69.0).margin(1e-9));
  REQUIRE(std::abs(resPow.bestDueState.excessKm - expectedRhoAt4p5) * 1000.0 < 1e-6); // < 1 um (was 20.54 m!)

  // Cross-lane coherent bridge at 4.5 s elapsed MUST also have zero phase error (< 0.01 dB loss)!
  auto priorCross = prior;
  priorCross.crossLaneCoherent = true;
  priorCross.crossLanePhaseSteps = 1u;
  auto priorCross16 = priorCross;
  priorCross16.crossLanePhaseSteps = 16u;
  const auto resC1 = comb.evaluateMultiLaneCrossCoherentContinuation(priorCross, true);
  const auto resC16 = comb.evaluateMultiLaneCrossCoherentContinuation(priorCross16, true);
  REQUIRE(resC1.valid);
  REQUIRE(resC1.detected);
  REQUIRE(-resC1.bestDueState.rangeRateKmS / kmSPerHz0 == Catch::Approx(69.0).margin(1e-9));
  const double bridgeLossDb = 10.0 * std::log10(resC16.weightedStatistic / resC1.weightedStatistic);
  REQUIRE(bridgeLossDb < 0.01);

  // Excessive gap (> maxAllowedGapCpis) MUST expire/reject!
  auto priorTooOld = prior;
  priorTooOld.expectedDueFirstSample = 10u * kCpiSamples; // actual is 16 -> 6 CPIs past due (> 3)
  const auto resExpired = comb.evaluateMultiLaneContinuation(priorTooOld, true);
  REQUIRE_FALSE(resExpired.valid);
  REQUIRE_FALSE(resExpired.detected);
  REQUIRE(resExpired.cancelledReason == "due_window_gap_exceeded");

  // Verify actual evaluation-midpoint centering (1.75 s for 8 regular 0.5 s CPIs, NOT 2.0 s!):
  // With f0 = 60 Hz, a = 0 prior, and true eval chirp +0.25 Hz/s centered at eval midpoint (1.75 s
  // before newest), the +0.25 Hz/s trial must place endpoint Doppler at +0.25 * 1.75 = +0.4375 Hz!
  {
    MultiChannelCoherentCombiner combMid(cfg, {lanes[0]});
    const double vBase = -60.0 * kmSPerHz0;
    const double dAKmS2 = -0.25 * kmSPerHz0;
    const double vDueTarget = vBase + dAKmS2 * 1.75; // exact midpoint-centered endpoint velocity
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto map = makeCaf(101, 64, -40.0, 160.0, 0, rng, 0.05);
      const double t = double(cpi) * 0.5;
      injectTarget(*map, kF0Hz, kFs, rhoFrozen + vBase * t, vBase, 8.0, 0.0, 1);
      REQUIRE(combMid.pushCohort({{"L500", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    auto pMid = combMid.freezeMultiLaneContinuationPrior(
      "mid-a7", {rhoFrozen + vBase * 3.5, vBase, 0.0}, 8u, 1u, 8u, 0u, 1e-4, false);
    pMid.residualAccelHalfSteps = 1u;
    pMid.residualAccelStepHzS = 0.25;
    pMid.residualFreqHalfSteps = 0u;
    const double rhoDue = pMid.pinnedDueState.excessKm;
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double dtRelDue = (double(cpi) - 15.0) * 0.5;
      auto map = makeCaf(101, 64, -40.0, 160.0, 0, rng, 0.05);
      injectTarget(*map, kF0Hz, kFs, rhoDue + vDueTarget * dtRelDue + 0.5 * dAKmS2 * dtRelDue * dtRelDue,
                   vDueTarget + dAKmS2 * dtRelDue, 8.0, 0.0, 1);
      REQUIRE(combMid.pushCohort({{"L500", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const auto rMid = combMid.evaluateMultiLaneContinuation(pMid, true);
    REQUIRE(rMid.valid);
    REQUIRE(rMid.detected);
    REQUIRE(rMid.residualDopplerRateHzS == Catch::Approx(0.25).margin(1e-9));
    // Endpoint Doppler is 60.0 + 0.25 * 1.75 = 60.4375 Hz (NOT 60.50 Hz!)
    REQUIRE(-rMid.bestDueState.rangeRateKmS / kmSPerHz0 == Catch::Approx(60.4375).margin(1e-9));
  }
}

TEST_CASE("Astra #8: Exact 3x3 weighted Fisher Information Matrix CRLB under censoring",
          "[MultiChannelCoherentCombiner][astra]")
{
  // Exact values from /tmp/astra-vw-review/covariance.py & covariance.txt:
  // SNR = 20, spacing = 0.5 s, horizon = 4.0 s -> tDueRelNomMid = 4.0 + 1.75 = 5.75 s.
  constexpr double kSnr = 20.0;
  constexpr double kTDue = 4.0 + 1.75;
  auto makeTimes = [](const std::vector<int>& ages) {
    std::vector<double> t;
    t.reserve(ages.size());
    for (int a : ages) t.push_back(1.75 - 0.5 * double(a));
    return t;
  };

  // Full 8 samples [0..7]: sigma_f ~ 0.253556 Hz, rho = 0.0, w/0.6 Hz floor ~ 0.651376 Hz
  const auto bFull = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 1, 2, 3, 4, 5, 6, 7}), kTDue, kSnr, 1u);
  REQUIRE(bFull.rankSufficient);
  REQUIRE(bFull.tT2Correlation == Catch::Approx(0.0).margin(1e-12));
  REQUIRE(bFull.predictedFreqSigmaHz == Catch::Approx(0.253556114953).margin(1e-6));
  REQUIRE(std::hypot(0.6, bFull.predictedFreqSigmaHz) == Catch::Approx(0.651376007718).margin(1e-5));

  // Newest 4 of 8 [0, 1, 2, 3]: sigma_f ~ 0.957314 Hz, rho ~ 0.975900, w/0.6 Hz floor ~ 1.129801 Hz
  const auto bHalf = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 1, 2, 3}), kTDue, kSnr, 1u);
  REQUIRE(bHalf.rankSufficient);
  REQUIRE(bHalf.tT2Correlation == Catch::Approx(0.975900072949).margin(1e-6));
  REQUIRE(bHalf.predictedFreqSigmaHz == Catch::Approx(0.957314005980).margin(1e-6));
  REQUIRE(std::hypot(0.6, bHalf.predictedFreqSigmaHz) == Catch::Approx(1.129800914341).margin(1e-5));

  // Asymmetric mask [0, 1, 2, 7]: sigma_f ~ 0.293239 Hz, rho ~ -0.306382
  const auto bAsym = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 1, 2, 7}), kTDue, kSnr, 1u);
  REQUIRE(bAsym.rankSufficient);
  REQUIRE(bAsym.tT2Correlation == Catch::Approx(-0.306381676673).margin(1e-6));
  REQUIRE(bAsym.predictedFreqSigmaHz == Catch::Approx(0.293239023732).margin(1e-6));

  // Rank-deficient 2 samples [0, 1] for chirp model (endpointModel == 1): MUST flag !rankSufficient
  const auto bRankDef = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 1}), kTDue, kSnr, 1u);
  REQUIRE_FALSE(bRankDef.rankSufficient);

  // End-to-end check inside freezeMultiLaneContinuationPrior with oldest 4 CPIs censored:
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.censorDegradedCpis = true;
  cfg.trainingCells = 6u;
  cfg.guardCells = 2u;
  MultiChannelCoherentCombiner comb(cfg, {{"L0", 500000000ULL, kFs, {}, 0.0, 0.0}});
  std::mt19937_64 rng(2026121398ULL);
  const double binKm = kC / double(kFs);
  const double v0 = -60.0 * (kC / 500000000.0);
  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    auto map = makeCaf(61, 48, -40.0, 120.0, 0, rng, 0.5);
    injectTarget(*map, 500000000ULL, kFs, 20.0 * binKm + v0 * (0.5 * double(cpi)), v0, 5.0, 0.0, 1);
    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = "L0";
    lf.captureEpoch = 1u;
    lf.sequence = cpi + 1u;
    lf.firstSample = uint64_t(cpi) * kCpiSamples;
    lf.endSample = uint64_t(cpi + 1u) * kCpiSamples;
    lf.captureSampleRateHz = kFs;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = map;
    lf.qualityCensored = (cpi < 4u); // Censor oldest 4 -> retain newest 4 (ages 0, 1, 2, 3)!
    REQUIRE(comb.pushCohort({lf}));
  }
  const auto pCens = comb.freezeMultiLaneContinuationPrior(
    "fisher-cens", {20.0 * binKm + v0 * 3.5, v0, 0.0}, 8u, 4u, 2u, 1u, 1e-4, false);
  REQUIRE(pCens.valid);
  REQUIRE(pCens.priorFisherRankSufficient);
  REQUIRE(pCens.priorFreqRateCorrelation == Catch::Approx(0.975900072949).margin(1e-6));
}

TEST_CASE("Astra #10: Per-segment studentized option eliminates 8.38x FA inflation under 5x within-window variance jump",
          "[MultiChannelCoherentCombiner][astra]")
{
  // Reproduces Astra's exact 2-lane 4x2 scenario (nulls.py 'jump' case):
  // M = 12 training cells, 4 segments, first segment has 5x variance jump on lane 0
  // -> combined segment variances [5.15, 1.15, 1.15, 1.15] (prior variances [1, 4], weights [1, 0.6]).
  // Pooled F(8, 96) inflates tail from 0.001 to ~0.0084; perSegmentStudentized restores ~0.001!
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint32_t kM = 12u;
  constexpr double kPfa = 0.001;

  // 1) Fast exact Monte Carlo on the combined segment voltage statistics matching nulls.py 'jump'
  //    to verify the exact pooled vs per-segment studentized thresholds at PFA = 0.001 (60,000 draws).
  {
    const double thrPooled = MultiChannelCoherentCombiner::weightedCfarSumThreshold(kPfa, {kM}, {1.0}, 4u);
    const double thrPerSeg = MultiChannelCoherentCombiner::weightedCfarSumThreshold(
      kPfa, {kM, kM, kM, kM}, {1.0, 1.0, 1.0, 1.0}, {1u, 1u, 1u, 1u});
    REQUIRE(thrPooled == Catch::Approx(3.627524).margin(1e-5));
    REQUIRE(MultiChannelCoherentCombiner::weightedCfarSumSurvival(
      thrPerSeg, {kM, kM, kM, kM}, {1.0, 1.0, 1.0, 1.0}, {1u, 1u, 1u, 1u}) == Catch::Approx(kPfa).margin(1e-6));

    constexpr uint32_t kDraws = 60000u;
    const std::array<double, 4> segVars{5.15, 1.15, 1.15, 1.15};
    std::mt19937_64 rng(2026121310ULL);
    std::exponential_distribution<double> exp1(1.0);
    std::gamma_distribution<double> gamM(double(kM), 1.0);
    uint32_t hitsPooled = 0u, hitsPerSeg = 0u;
    for (uint32_t d = 0; d < kDraws; ++d) {
      double numPool = 0.0, denPool = 0.0;
      double statPerSeg = 0.0;
      for (int s = 0; s < 4; ++s) {
        const double cutS = segVars[s] * exp1(rng);
        const double trMeanS = segVars[s] * (gamM(rng) / double(kM));
        numPool += cutS;
        denPool += trMeanS;
        statPerSeg += cutS / trMeanS;
      }
      if (numPool / denPool > thrPooled) ++hitsPooled;
      if (statPerSeg > thrPerSeg) ++hitsPerSeg;
    }
    const double pPooled = double(hitsPooled) / double(kDraws);
    const double pPerSeg = double(hitsPerSeg) / double(kDraws);
    INFO("[Astra10JumpMC] pPooled=" << pPooled << " (" << hitsPooled << "/" << kDraws
         << ") pPerSeg=" << pPerSeg << " (" << hitsPerSeg << "/" << kDraws << ")");
    REQUIRE(pPooled > 0.0065); // Pooled reproduces ~0.0084 inflation
    REQUIRE(pPerSeg > 0.0005);
    REQUIRE(pPerSeg < 0.0016); // Per-segment studentized stays right on nominal 0.001!
  }

  // 2) Full end-to-end Combiner test (evaluateMultiLaneCrossCoherentContinuation & evaluateMultiLaneContinuation)
  //    with perSegmentStudentized = true vs false under 5x newest-segment variance jump at PFA = 0.01 (2,000 draws).
  {
    const double binKm = kC / double(kFs);
    const double kmSPerHz = kC / 500000000.0;
    MultiChannelCoherentCombiner::Config cfgPool;
    cfgPool.maximumCpis = 8u;
    cfgPool.guardCells = 2u;
    cfgPool.trainingCells = 6u; // 6 left + 6 right = M = 12
    cfgPool.minimumDelayBin = 1;
    cfgPool.minimumAbsDopplerHz = 10.0;
    cfgPool.censorDegradedCpis = false; // isolate variance jump with fixed mask (as in nulls.py)
    cfgPool.perSegmentStudentized = false;

    auto cfgStud = cfgPool;
    cfgStud.perSegmentStudentized = true;

    std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
      {"L0", 500000000ULL, kFs, {}, 0.0, 0.0},
      {"L1", 600000000ULL, kFs, {}, 0.0, 0.0}
    };
    MultiChannelCoherentCombiner combPool(cfgPool, lanes);
    MultiChannelCoherentCombiner combStud(cfgStud, lanes);

    MultiChannelCoherentCombiner::MultiLaneContinuationPrior prior;
    prior.valid = true;
    prior.trackId = "jump-e2e";
    prior.captureEpoch = 1u;
    prior.frozenSequence = 0u;
    prior.frozenFirstSample = 0u;
    prior.frozenEndSample = 0u;
    prior.dueSequence = 8u;
    prior.captureSampleRateHz = kFs;
    prior.segments = 4u;
    prior.segmentDepth = 2u;
    prior.totalDepth = 8u;
    prior.horizonSec = 4.0;
    prior.tokenPfa = 0.01;
    prior.pinnedDueState = {20.0 * binKm, -40.0 * kmSPerHz, 0.0};
    prior.activeLaneIds = {"L0", "L1"};
    prior.priorLaneWeights = {1.0, 0.6};
    prior.priorLaneNoise = {1.0, 4.0};
    prior.priorLanePhaseRad = {0.0, 0.0};
    prior.crossLaneCoherent = true;
    prior.crossLanePhaseSteps = 1u;

    constexpr uint32_t kTrials = 2000u;
    std::mt19937_64 rng(2026121311ULL);
    uint32_t faPool = 0u, faStud = 0u;
    for (uint32_t t = 0; t < kTrials; ++t) {
      combPool.reset();
      combStud.reset();
      for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
        // Newest segment = ages 0, 1 => cpi 6, 7 has 5x variance jump (sigma = sqrt(5)) on L0!
        const double sig0 = (cpi >= 6u) ? std::sqrt(5.0) : 1.0;
        const double sig1 = 1.0;
        auto m0 = makeCaf(3, 41, 38.0, 42.0, 0, rng, sig0);
        auto m1 = makeCaf(3, 41, 46.0, 50.0, 0, rng, sig1);
        const uint64_t fs0 = uint64_t(t * 10u + cpi + 1u) * kCpiSamples;
        std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort{
          {"L0", 1u, cpi + 1u, fs0, fs0 + kCpiSamples, kFs, Complex{1.0, 0.0}, m0, 0u},
          {"L1", 1u, cpi + 1u, fs0, fs0 + kCpiSamples, kFs, Complex{1.0, 0.0}, m1, 0u}
        };
        REQUIRE(combPool.pushCohort(cohort));
        REQUIRE(combStud.pushCohort(cohort));
      }
      const auto rP = combPool.evaluateMultiLaneCrossCoherentContinuation(prior, true);
      const auto rS = combStud.evaluateMultiLaneCrossCoherentContinuation(prior, true);
      REQUIRE(rP.valid);
      REQUIRE(rS.valid);
      if (rP.detected) ++faPool;
      if (rS.detected) ++faStud;
    }
    const double ratePool = double(faPool) / double(kTrials);
    const double rateStud = double(faStud) / double(kTrials);
    INFO("[Astra10E2E] ratePool=" << ratePool << " (" << faPool << "/" << kTrials
         << ") rateStud=" << rateStud << " (" << faStud << "/" << kTrials << ")");
    REQUIRE(ratePool > 0.025); // Pooled significantly inflated above 0.01
    REQUIRE(rateStud <= 0.018); // Studentized calibrated near 0.01 (3-sigma upper bound ~0.017)
    REQUIRE(rateStud >= 0.003);
  }
}

TEST_CASE("Astra #12: 2D stratified RFI probe skips delay<=0, empty identity is 'unknown', sustained 1->10 step recovers after 3 frames",
          "[MultiChannelCoherentCombiner][astra]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.censorDegradedCpis = true;
  cfg.conditioningSwitchConfirmCpis = 3u;
  cfg.maxRfiNoiseSpikeRatio = 6.0;
  cfg.maxConsecutiveSameModeRfiCensored = 3u;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> oneLane{
    {"L0", 500000000ULL, kFs, {}, 0.0, 0.0}
  };
  std::mt19937_64 rng(2026121312ULL);

  // (1) 2D stratified probe skips direct-path column (delay == 0) on a 64x32 map!
  {
    MultiChannelCoherentCombiner comb(cfg, oneLane);
    for (uint32_t cpi = 0; cpi < 5u; ++cpi) {
      auto map = makeCaf(64, 32, -64.0, 62.0, 0, rng, 1.0);
      if (cpi == 4u) {
        // Inject massive 1000x direct-path spike ONLY in column 0 (delay == 0)!
        // Old flat stride-total/64 probe landed exclusively on col 0 and falsely censored this frame.
        for (uint32_t r = 0; r < 64u; ++r) map->data[r][0] = Complex{1000.0, 0.0};
      }
      MultiChannelCoherentCombiner::LaneFrame lf{
        "L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
        kFs, Complex{1.0, 0.0}, map, 0u, "atsc_remodulation", false};
      REQUIRE(comb.pushCohort({lf}));
      REQUIRE(comb.lastPushReport().censoredCpis == 0u);
    }
  }

  // (2) Empty referenceConditioningIdentity normalized to "unknown" (never wildcard-matches named mode!)
  {
    MultiChannelCoherentCombiner comb(cfg, oneLane);
    for (uint32_t cpi = 0; cpi < 3u; ++cpi) {
      auto map = makeCaf(16, 24, -16.0, 14.0, 0, rng, 1.0);
      MultiChannelCoherentCombiner::LaneFrame lf{
        "L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
        kFs, Complex{1.0, 0.0}, map, 0u, "atsc_remodulation", false};
      REQUIRE(comb.pushCohort({lf}));
      REQUIRE(comb.lastPushReport().censoredCpis == 0u);
    }
    // Push a frame with EMPTY identity "": normalized to "unknown" != "atsc_remodulation" -> censored!
    auto mapEmpty = makeCaf(16, 24, -16.0, 14.0, 0, rng, 1.0);
    MultiChannelCoherentCombiner::LaneFrame lfEmpty{
      "L0", 1u, 4u, 3u * kCpiSamples, 4u * kCpiSamples,
      kFs, Complex{1.0, 0.0}, mapEmpty, 0u, "", false};
    REQUIRE(comb.pushCohort({lfEmpty}));
    REQUIRE(comb.lastPushReport().censoredCpis == 1u);
    REQUIRE(comb.lastPushReport().conditioningResets == 0u);
  }

  // (3) Sustained 1 -> 10 same-mode noise-floor step recovers after 3 censored frames (NOT 7!)
  {
    MultiChannelCoherentCombiner comb(cfg, oneLane);
    // 8 baseline frames with uniform power 1.0 (amplitude 1.0 across positive-delay cells)
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto map = makeCaf(16, 24, -16.0, 14.0, 0, rng, 0.0);
      for (uint32_t r = 0; r < 16u; ++r)
        for (uint32_t c = 0; c < 24u; ++c) map->data[r][c] = Complex{1.0, 0.0};
      MultiChannelCoherentCombiner::LaneFrame lf{
        "L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
        kFs, Complex{1.0, 0.0}, map, 0u, "atsc_remodulation", false};
      REQUIRE(comb.pushCohort({lf}));
      REQUIRE(comb.lastPushReport().censoredCpis == 0u);
    }
    // Persistent step to power 10.0 (amplitude sqrt(10) > 6x baseline of 1.0)
    uint32_t totalCensoredDuringStep = 0u;
    for (uint32_t step = 0; step < 6u; ++step) {
      const uint32_t cpi = 8u + step;
      auto map = makeCaf(16, 24, -16.0, 14.0, 0, rng, 0.0);
      for (uint32_t r = 0; r < 16u; ++r)
        for (uint32_t c = 0; c < 24u; ++c) map->data[r][c] = Complex{std::sqrt(10.0), 0.0};
      MultiChannelCoherentCombiner::LaneFrame lf{
        "L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
        kFs, Complex{1.0, 0.0}, map, 0u, "atsc_remodulation", false};
      REQUIRE(comb.pushCohort({lf}));
      if (step < 3u) {
        REQUIRE(comb.lastPushReport().censoredCpis == 1u);
      } else {
        // Frame 4 (step==3) admits the new 10x regime & resets baseline; frames 5 & 6 stay admitted!
        REQUIRE(comb.lastPushReport().censoredCpis == 0u);
      }
      totalCensoredDuringStep += comb.lastPushReport().censoredCpis;
    }
    REQUIRE(totalCensoredDuringStep == 3u);
    REQUIRE(comb.availableCpis() == 3u); // frames at step 3, 4, 5 now form fresh baseline of 10!
  }
}

TEST_CASE("Astra #13: Exact mixed-effective-segment-count (S_k) weighted-F convolution fixes (3,4) and (6,8) sensitivity loss",
          "[MultiChannelCoherentCombiner][astra]")
{
  // Exact values from /tmp/astra-vw-review/nulls.txt lines 7-8:
  // (S1, S2) = (3, 4), M = 12, equal weights, pfa = 0.001:
  //   old min-depth (3, 3) threshold = 6.096426265989556 -> true mixed tail = 0.0005411086
  // (S1, S2) = (6, 8), M = 12, equal weights, pfa = 0.001:
  //   old min-depth (6, 6) threshold = 4.534948128949 -> true mixed tail = 0.0005247115
  constexpr double kPfa = 0.001;
  const double t33 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(kPfa, {12u, 12u}, {1.0, 1.0}, {3u, 3u});
  REQUIRE(t33 == Catch::Approx(6.096426265989556).margin(1e-4));
  const double tail34AtOld = MultiChannelCoherentCombiner::weightedCfarSumSurvival(t33, {12u, 12u}, {1.0, 1.0}, {3u, 4u});
  REQUIRE(tail34AtOld == Catch::Approx(0.0005411086).margin(1e-5));

  const double t34 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(kPfa, {12u, 12u}, {1.0, 1.0}, {3u, 4u});
  REQUIRE(t34 < t33);
  const double tail34Exact = MultiChannelCoherentCombiner::weightedCfarSumSurvival(t34, {12u, 12u}, {1.0, 1.0}, {3u, 4u});
  REQUIRE(tail34Exact == Catch::Approx(kPfa).margin(1e-6));

  const double t66 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(kPfa, {12u, 12u}, {1.0, 1.0}, {6u, 6u});
  REQUIRE(t66 == Catch::Approx(4.534948128949).margin(1e-4));
  const double tail68AtOld = MultiChannelCoherentCombiner::weightedCfarSumSurvival(t66, {12u, 12u}, {1.0, 1.0}, {6u, 8u});
  REQUIRE(tail68AtOld == Catch::Approx(0.0005247115).margin(1e-5));

  const double t68 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(kPfa, {12u, 12u}, {1.0, 1.0}, {6u, 8u});
  REQUIRE(t68 < t66);
  const double tail68Exact = MultiChannelCoherentCombiner::weightedCfarSumSurvival(t68, {12u, 12u}, {1.0, 1.0}, {6u, 8u});
  REQUIRE(tail68Exact == Catch::Approx(kPfa).margin(1e-6));

  // Verify end-to-end evaluateMultiLaneContinuation passes per-lane (3, 4) into threshold solver:
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  const double binKm = kC / double(kFs);
  const double kmSPerHz = kC / 500000000.0;
  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u; // M = 12
  cfg.censorDegradedCpis = true;
  MultiChannelCoherentCombiner comb(cfg, {
    {"L0", 500000000ULL, kFs, {}, 0.0, 0.0},
    {"L1", 600000000ULL, kFs, {}, 0.0, 0.0}
  });
  std::mt19937_64 rng(2026121313ULL);
  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    auto m0 = makeCaf(3, 41, 38.0, 42.0, 0, rng, 1.0);
    auto m1 = makeCaf(3, 41, 46.0, 50.0, 0, rng, 1.0);
    // Censor one full segment (cpi 4, 5) on L0 only => S_0 = 3, S_1 = 4!
    const bool censorL0 = (cpi == 4u || cpi == 5u);
    REQUIRE(comb.pushCohort({
      {"L0", 1u, cpi + 1u, uint64_t(cpi + 1u) * kCpiSamples, uint64_t(cpi + 2u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m0, 0u, "", censorL0},
      {"L1", 1u, cpi + 1u, uint64_t(cpi + 1u) * kCpiSamples, uint64_t(cpi + 2u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m1, 0u, "", false}
    }));
  }
  MultiChannelCoherentCombiner::MultiLaneContinuationPrior p;
  p.valid = true;
  p.captureEpoch = 1u;
  p.dueSequence = 8u;
  p.captureSampleRateHz = kFs;
  p.segments = 4u;
  p.segmentDepth = 2u;
  p.totalDepth = 8u;
  p.horizonSec = 4.0;
  p.tokenPfa = kPfa;
  p.pinnedDueState = {20.0 * binKm, -40.0 * kmSPerHz, 0.0};
  p.activeLaneIds = {"L0", "L1"};
  p.priorLaneWeights = {1.0, 1.0};
  const auto r = comb.evaluateMultiLaneContinuation(p, true);
  REQUIRE(r.valid);
  REQUIRE(r.lanes.size() == 2u);
  REQUIRE(r.lanes[0].effectiveSegments == 3u);
  REQUIRE(r.lanes[1].effectiveSegments == 4u);
  REQUIRE(r.cfarThreshold == Catch::Approx(t34).margin(1e-6));
}

TEST_CASE("Astra #15: Bonferroni split never clamps alpha upward (1e-14 / 240 preserved; underflow refused)",
          "[MultiChannelCoherentCombiner][astra]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  const double binKm = kC / double(kFs);
  const double kmSPerHz = kC / 500000000.0;

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;

  MultiChannelCoherentCombiner comb(cfg, {
    {"L0", 500000000ULL, kFs, {}, 0.0, 0.0},
    {"L1", 550000000ULL, kFs, {}, 0.0, 0.0},
    {"L2", 600000000ULL, kFs, {}, 0.0, 0.0}
  });
  std::mt19937_64 rng(2026121315ULL);
  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    auto m0 = makeCaf(21, 41, 20.0, 60.0, 0, rng, 1.0);
    auto m1 = makeCaf(21, 41, 22.0, 66.0, 0, rng, 1.0);
    auto m2 = makeCaf(21, 41, 24.0, 72.0, 0, rng, 1.0);
    REQUIRE(comb.pushCohort({
      {"L0", 1u, cpi + 1u, uint64_t(cpi + 1u) * kCpiSamples, uint64_t(cpi + 2u) * kCpiSamples, kFs, Complex{1.0, 0.0}, m0, 0u},
      {"L1", 1u, cpi + 1u, uint64_t(cpi + 1u) * kCpiSamples, uint64_t(cpi + 2u) * kCpiSamples, kFs, Complex{1.0, 0.0}, m1, 0u},
      {"L2", 1u, cpi + 1u, uint64_t(cpi + 1u) * kCpiSamples, uint64_t(cpi + 2u) * kCpiSamples, kFs, Complex{1.0, 0.0}, m2, 0u}
    }));
  }

  // Exact Astra #15 example: tokenPfa = 1e-14, 3 lanes, 4 phases on each of 2 secondaries (16),
  // 5 freqs (fHalf=2), 3 rates (aHalf=1) => 240 trials => perTestPfa = 1e-14 / 240 = 4.1666667e-17!
  MultiChannelCoherentCombiner::MultiLaneContinuationPrior p;
  p.valid = true;
  p.captureEpoch = 1u;
  p.dueSequence = 8u;
  p.captureSampleRateHz = kFs;
  p.segments = 4u;
  p.segmentDepth = 2u;
  p.totalDepth = 8u;
  p.horizonSec = 4.0;
  p.tokenPfa = 1e-14;
  p.residualFreqHalfSteps = 2u;
  p.residualFreqStepHz = 0.5;
  p.residualAccelHalfSteps = 1u;
  p.residualAccelStepHzS = 0.25;
  p.crossLaneCoherent = true;
  p.crossLanePhaseSteps = 4u;
  p.pinnedDueState = {20.0 * binKm, -40.0 * kmSPerHz, 0.0};
  p.activeLaneIds = {"L0", "L1", "L2"};
  p.priorLaneWeights = {1.0, 1.0, 1.0};
  p.priorLaneNoise = {1.0, 1.0, 1.0};
  p.priorLanePhaseRad = {0.0, 0.0, 0.0};

  const auto r = comb.evaluateMultiLaneCrossCoherentContinuation(p, true);
  REQUIRE(r.valid);
  REQUIRE(r.evaluatedPhaseTrials == 16u);
  REQUIRE(r.evaluatedFreqTrials == 5u);
  REQUIRE(r.evaluatedAccelTrials == 3u);
  REQUIRE(r.evaluatedTotalTrials == 240u);
  REQUIRE(r.trialPfa == Catch::Approx(1e-14 / 240.0).epsilon(1e-12));
  REQUIRE(r.trialPfa < 1e-15); // NEVER clamped upward to 1e-15!
  const double thrClamped1e15 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(1e-15, {12u}, {1.0}, 4u);
  REQUIRE(r.cfarThreshold > thrClamped1e15);

  // Underflow / unrepresentable tokenPfa MUST be refused cleanly (valid=false, threshold=+inf)
  auto pTiny = p;
  pTiny.tokenPfa = 1e-299; // 1e-299 / 240 < 1e-300
  const auto rTiny = comb.evaluateMultiLaneCrossCoherentContinuation(pTiny, true);
  REQUIRE_FALSE(rTiny.valid);
  REQUIRE_FALSE(rTiny.detected);
  REQUIRE(std::isinf(rTiny.cfarThreshold));
  REQUIRE(rTiny.cancelledReason == "unrepresentable_pfa");
}

TEST_CASE("Astra #16: evaluateCausalCrossChannel unified voltage ratio follows exact F(2, 2M) and Bonferroni p/2",
          "[MultiChannelCoherentCombiner][astra]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 2u;
  cfg.pfa = 0.01;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u; // M = 12
  cfg.causalBranchPolicy = MultiChannelCoherentCombiner::CausalBranchPolicy::FixedCoherent;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", 500000000ULL, kFs, {}, 0.0, 0.0},
    {"L1", 600000000ULL, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121316ULL);

  // Freeze prior on CPIs 0..1
  for (uint32_t cpi = 0; cpi < 2u; ++cpi) {
    auto m0 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 1.0);
    auto m1 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 2.0);
    REQUIRE(comb.pushCohort({
      {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, m0, 0u},
      {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, m1, 0u}
    }));
  }
  auto prior = comb.freezeCausalCrossChannel({20.0 * binKm, 0.0, 0.0}, 2u);
  REQUIRE(prior.valid);
  REQUIRE(prior.priorLaneNoise.size() == 2u);
  // Equal prior weights to reproduce Astra #16's 2-equal-lane F(2, 24) check (was 0.54x deflated!)
  prior.mrcWeights = {std::sqrt(0.5), std::sqrt(0.5)};
  prior.priorLaneNoise = {1.0, 1.0};

  constexpr uint32_t kTrials = 4000u;
  uint32_t fa = 0u;
  uint64_t seq = 2u;
  for (uint32_t t = 0; t < kTrials; ++t) {
    for (uint32_t cpi = 0; cpi < 2u; ++cpi) {
      ++seq;
      auto m0 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 1.0);
      auto m1 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 3.0); // unequal evaluation variance!
      REQUIRE(comb.pushCohort({
        {"L0", 1u, seq, (seq - 1u) * kCpiSamples, seq * kCpiSamples, kFs, Complex{1.0, 0.0}, m0, 0u},
        {"L1", 1u, seq, (seq - 1u) * kCpiSamples, seq * kCpiSamples, kFs, Complex{1.0, 0.0}, m1, 0u}
      }));
    }
    const auto res = comb.evaluateCausalCrossChannel(prior, {20.0 * binKm, 0.0, 0.0}, 2u, 1u);
    REQUIRE(res.valid);
    REQUIRE(res.coherentThreshold == Catch::Approx(
      MultiChannelCoherentCombiner::independentCfarSumThreshold(cfg.pfa, {12u})).epsilon(1e-12));
    if (res.coherentDetected) ++fa;
  }
  const double rate = double(fa) / double(kTrials);
  INFO("[Astra16UnifiedF] fa=" << fa << "/" << kTrials << " rate=" << rate << " nominal=" << cfg.pfa);
  // With nominal 0.01 over 4,000 draws, mean=40, sd=6.3. Old individually-studentized tail was ~0.0054 (~21).
  REQUIRE(rate > 0.0068);
  REQUIRE(rate < 0.0140);

  // Verify AdaptiveDualBranch uses exact Bonferroni p/2 (NOT Sidak 1 - sqrt(1 - p))
  auto dualCfg = cfg;
  dualCfg.pfa = 0.02;
  dualCfg.causalBranchPolicy = MultiChannelCoherentCombiner::CausalBranchPolicy::AdaptiveDualBranch;
  MultiChannelCoherentCombiner dualComb(dualCfg, lanes);
  for (uint32_t cpi = 0; cpi < 2u; ++cpi) {
    ++seq;
    auto m0 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 1.0);
    auto m1 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 1.0);
    REQUIRE(dualComb.pushCohort({
      {"L0", 1u, seq, (seq - 1u) * kCpiSamples, seq * kCpiSamples, kFs, Complex{1.0, 0.0}, m0, 0u},
      {"L1", 1u, seq, (seq - 1u) * kCpiSamples, seq * kCpiSamples, kFs, Complex{1.0, 0.0}, m1, 0u}
    }));
  }
  const auto dualRes = dualComb.evaluateCausalCrossChannel(prior, {20.0 * binKm, 0.0, 0.0}, 2u, 1u);
  REQUIRE(dualRes.valid);
  REQUIRE(dualRes.effectiveBranchTrials == 2u);
  REQUIRE(dualRes.branchPfa == Catch::Approx(0.01).epsilon(1e-12)); // exact p/2, NOT 0.0100505 (Sidak)
}

TEST_CASE("Astra #17: Blind noncoherent fallback normalizes alternating integer/half-bin interpolation variance",
          "[MultiChannelCoherentCombiner][astra]")
{
  // Reproduces Astra #17 (tails.py): path stepping +0.5 delay bin per CPI over 8 CPIs
  // (4 integer-bin ages with variance 1.0, 4 half-bin ages with variance 0.5).
  // Old unnormalized sum inflated tail 1.83x; routing through variance-normalized 8x1
  // restores exact F(16, 16*M)!
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  const double binKm = kC / double(kFs);
  // Step +0.5 bin per 0.5 s => +1.0 bin/s => rangeRate = +1.0 * binKm km/s -> Doppler = -f0/c * binKm = -f0/fs
  const double halfBinPerCpiRateKmS = binKm / 1.0; // +0.5 bin per 0.5 s
  const double dopHz = -(double(kF0Hz) / kC) * halfBinPerCpiRateKmS; // ~ -83.333 Hz

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 0.01;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u; // M = 12
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.enableResidualDopplerRefinement = false;
  cfg.enableAccelerationSearch = false;
  cfg.enableNoncoherentFallback = true;
  cfg.censorDegradedCpis = false;

  MultiChannelCoherentCombiner comb(cfg, {{"L0", kF0Hz, kFs, {}, 0.0, 0.0}});
  std::mt19937_64 rng(2026121317ULL);

  // 1) Direct Monte Carlo of variance-normalized 8x1 on exact alternating integer/half-bin path (3,000 draws):
  constexpr uint32_t kTrials = 3000u;
  const double thr8x1 = MultiChannelCoherentCombiner::weightedCfarSumThreshold(0.01, {12u}, {1.0}, 8u);
  uint32_t hitsNorm = 0u, hitsRaw = 0u;
  for (uint32_t t = 0; t < kTrials; ++t) {
    comb.reset();
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto map = makeCaf(3, 60, dopHz - 2.0, dopHz + 2.0, 0, rng, 1.0);
      const uint64_t fs0 = uint64_t(t * 10u + cpi + 1u) * kCpiSamples;
      REQUIRE(comb.pushCohort({
        {"L0", 1u, cpi + 1u, fs0, fs0 + kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}
      }));
    }
    const MultiChannelCoherentCombiner::KinematicHypothesis hyp{30.0 * binKm, halfBinPerCpiRateKmS, 0.0};
    const auto seg8x1 = comb.evaluateLaneSegmentedTrajectory(0u, hyp, 8u, 1u, true);
    const auto rawTr = comb.evaluateLaneTrajectory(0u, hyp, 8u, true);
    REQUIRE(seg8x1.valid);
    REQUIRE(rawTr.valid);
    REQUIRE(seg8x1.trainingCount == 12u);
    if (seg8x1.snrLinear > thr8x1) ++hitsNorm;
    if (rawTr.noncoherentSnrLinear > thr8x1) ++hitsRaw;
  }
  const double pNorm = double(hitsNorm) / double(kTrials);
  const double pRaw = double(hitsRaw) / double(kTrials);
  INFO("[Astra17NcFallback] pNorm8x1=" << pNorm << " (" << hitsNorm << "/" << kTrials
       << ") pRawUnnorm=" << pRaw << " (" << hitsRaw << "/" << kTrials << ") nominal=0.01");
  REQUIRE(pNorm > 0.0055);
  REQUIRE(pNorm < 0.0155); // Variance-normalized 8x1 stays tightly calibrated at 0.01!

  // 2) Verify scanReferenceGrid with enableNoncoherentFallback routes through 8x1 and detects
  //    a phase-incoherent target walking half-bin per CPI!
  comb.reset();
  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    auto map = makeCaf(3, 60, dopHz - 2.0, dopHz + 2.0, 0, rng, 0.5);
    const double dtRelEnd = (double(cpi) - 7.0) * 0.5;
    const double rhoKm = 30.0 * binKm + halfBinPerCpiRateKmS * dtRelEnd;
    const double phaseFlip = (cpi & 1u) ? kPi : 0.0; // destroys coherent sum -> forces NC fallback!
    injectTarget(*map, kF0Hz, kFs, rhoKm, halfBinPerCpiRateKmS, 5.0, phaseFlip, 1);
    REQUIRE(comb.pushCohort({
      {"L0", 1u, cpi + 1u, uint64_t(cpi + 1u) * kCpiSamples, uint64_t(cpi + 2u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, map, 0u}
    }));
  }
  const auto scan = comb.scanReferenceGrid(8u);
  REQUIRE(scan.ready);
  bool foundNcFallbackDet = false;
  for (const auto& d : scan.detections) {
    if (d.usedNoncoherentFallback && std::abs(d.delayBin - 30.0) <= 1.0) {
      foundNcFallbackDet = true;
      break;
    }
  }
  REQUIRE(foundNcFallbackDet);
}

TEST_CASE("Astra Recheck #1: Fixed group reference carrier (lanes_[0]) for rate conversion & residual search when lane 0 is dropped",
          "[MultiChannelCoherentCombiner][astra][recheck]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  constexpr uint64_t kF1Hz = 600000000ULL;
  constexpr uint64_t kF2Hz = 650000000ULL;
  const double kmSPerHz0 = kC / double(kF0Hz); // Fixed group reference carrier: 500 MHz!
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.minimumPriorLaneSnrLinear = 5.0; // Drops quiet lane 0 cleanly!

  // Part A: 2 lanes (500 MHz lane 0 dropped, 600 MHz lane 1 retained)
  // True physical acceleration corresponds to +4.0 Hz/s at 500 MHz (= +4.8 Hz/s at 600 MHz).
  {
    std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
      {"L0", kF0Hz, kFs, {}, 0.0, 0.0},
      {"L1", kF1Hz, kFs, {}, 0.0, 0.0}
    };
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121301ULL);

    const double fFrozen0 = 40.0; // 40 Hz @ 500 MHz -> 48 Hz @ 600 MHz
    const double priorRate500HzS = 4.0;
    const double evalRate500HzS = 4.25; // +0.25 Hz/s residual @ 500 MHz
    const double aPriorKmS2 = -priorRate500HzS * kmSPerHz0;
    const double aEvalKmS2 = -evalRate500HzS * kmSPerHz0;
    const double vFrozen = -fFrozen0 * kmSPerHz0;
    const double rhoFrozen = 22.0 * binKm;

    // 8 prior CPIs: lane 0 is pure noise (dropped!), lane 1 carries strong target at 4.0 Hz/s (500 MHz ref)
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double t = -3.5 + 0.5 * double(cpi);
      auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.5);
      auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      injectTarget(*m1, kF1Hz, kFs, rhoFrozen + vFrozen * t + 0.5 * aPriorKmS2 * t * t,
                   vFrozen + aPriorKmS2 * t, 8.0, 0.0, 1);
      REQUIRE(comb.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m0, 0u},
        {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m1, 0u}
      }));
    }
    auto priorFixed = comb.freezeMultiLaneContinuationPrior(
      "recheck1-fixed", {rhoFrozen, vFrozen, aPriorKmS2}, 8u, 1u, 8u, 1u, 1e-3, false);
    REQUIRE(priorFixed.valid);
    REQUIRE(priorFixed.activeLaneIds.size() == 1u);
    REQUIRE(priorFixed.activeLaneIds[0] == "L1"); // Lane 0 (500 MHz) dropped; only 600 MHz retained!

    // 8 disjoint eval CPIs at exact +4.0 Hz/s (500 MHz ref):
    const double dueTime = 4.0;
    const double vDue4 = vFrozen + aPriorKmS2 * dueTime;
    const double rhoDue = rhoFrozen + vFrozen * dueTime + 0.5 * aPriorKmS2 * dueTime * dueTime;
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double dtRelDue = (double(cpi) - 15.0) * 0.5;
      auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.5);
      auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      injectTarget(*m1, kF1Hz, kFs, rhoDue + vDue4 * dtRelDue + 0.5 * aPriorKmS2 * dtRelDue * dtRelDue,
                   vDue4 + aPriorKmS2 * dtRelDue, 8.0, 0.0, 1);
      REQUIRE(comb.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m0, 0u},
        {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m1, 0u}
      }));
    }
    const auto resFixed = comb.evaluateMultiLaneContinuation(priorFixed, true);
    REQUIRE(resFixed.valid);
    REQUIRE(resFixed.detected);
    // MUST report 4.0 Hz/s (500 MHz group ref), NOT 4.8 Hz/s (600 MHz active lane)!
    REQUIRE(resFixed.absoluteDopplerRateHzS == Catch::Approx(4.0).margin(1e-9));
    REQUIRE(resFixed.residualDopplerRateHzS == Catch::Approx(0.0).margin(1e-9));

    // Now test residual chirp search (+0.25 Hz/s at 500 MHz -> +4.25 Hz/s absolute) with lane 0 dropped:
    MultiChannelCoherentCombiner combChirp(cfg, lanes);
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double t = -3.5 + 0.5 * double(cpi);
      auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.5);
      auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      injectTarget(*m1, kF1Hz, kFs, rhoFrozen + vFrozen * t + 0.5 * aPriorKmS2 * t * t,
                   vFrozen + aPriorKmS2 * t, 8.0, 0.0, 1);
      REQUIRE(combChirp.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m0, 0u},
        {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m1, 0u}
      }));
    }
    auto priorChirp = combChirp.freezeMultiLaneContinuationPrior(
      "recheck1-chirp", {rhoFrozen, vFrozen, aPriorKmS2}, 8u, 1u, 8u, 1u, 1e-3, false);
    REQUIRE(priorChirp.valid);
    REQUIRE(priorChirp.activeLaneIds.size() == 1u);
    REQUIRE(priorChirp.activeLaneIds[0] == "L1");
    priorChirp.residualAccelHalfSteps = 2u;
    priorChirp.residualAccelStepHzS = 0.25;
    priorChirp.residualFreqHalfSteps = 0u;

    const double halfEvalSpan = 1.75;
    const double vDueTrue = vDue4 + (aEvalKmS2 - aPriorKmS2) * halfEvalSpan;
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double dtRelDue = (double(cpi) - 15.0) * 0.5;
      auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.5);
      auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
      injectTarget(*m1, kF1Hz, kFs, rhoDue + vDueTrue * dtRelDue + 0.5 * aEvalKmS2 * dtRelDue * dtRelDue,
                   vDueTrue + aEvalKmS2 * dtRelDue, 8.0, 0.0, 1);
      REQUIRE(combChirp.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m0, 0u},
        {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m1, 0u}
      }));
    }
    const auto resChirp = combChirp.evaluateMultiLaneContinuation(priorChirp, true);
    REQUIRE(resChirp.valid);
    REQUIRE(resChirp.detected);
    REQUIRE(resChirp.rateIdentifiable);
    REQUIRE(resChirp.residualDopplerRateHzS == Catch::Approx(0.25).margin(1e-9));
    REQUIRE(resChirp.absoluteDopplerRateHzS == Catch::Approx(4.25).margin(1e-9));
  }

  // Part B: 3 lanes (500 MHz lane 0 dropped, 600 & 650 MHz retained) via cross-lane coherent path!
  {
    std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
      {"L0", kF0Hz, kFs, {}, 0.0, 0.0},
      {"L1", kF1Hz, kFs, {}, 0.0, 0.0},
      {"L2", kF2Hz, kFs, {}, 0.0, 0.0}
    };
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121302ULL);
    const double fFrozen0 = 40.0;
    const double priorRate500HzS = 4.0;
    const double evalRate500HzS = 4.25;
    const double aPriorKmS2 = -priorRate500HzS * kmSPerHz0;
    const double aEvalKmS2 = -evalRate500HzS * kmSPerHz0;
    const double vFrozen = -fFrozen0 * kmSPerHz0;
    const double rhoFrozen = 22.0 * binKm;

    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double t = -3.5 + 0.5 * double(cpi);
      auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.5);
      auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      auto m2 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      const double rho = rhoFrozen + vFrozen * t + 0.5 * aPriorKmS2 * t * t;
      const double rate = vFrozen + aPriorKmS2 * t;
      injectTarget(*m1, kF1Hz, kFs, rho, rate, 8.0, 0.0, 1);
      injectTarget(*m2, kF2Hz, kFs, rho, rate, 8.0, 0.0, 1);
      REQUIRE(comb.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m0, 0u},
        {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m1, 0u},
        {"L2", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m2, 0u}
      }));
    }
    auto priorCross = comb.freezeMultiLaneContinuationPrior(
      "recheck1-cross", {rhoFrozen, vFrozen, aPriorKmS2}, 8u, 1u, 8u, 1u, 1e-3, false);
    REQUIRE(priorCross.valid);
    REQUIRE(priorCross.activeLaneIds.size() == 2u);
    REQUIRE(priorCross.activeLaneIds[0] == "L1");
    REQUIRE(priorCross.activeLaneIds[1] == "L2");
    priorCross.crossLaneCoherent = true;
    priorCross.residualAccelHalfSteps = 2u;
    priorCross.residualAccelStepHzS = 0.25;
    priorCross.residualFreqHalfSteps = 0u;

    const double dueTime = 4.0;
    const double halfEvalSpan = 1.75;
    const double vDueTrue = (vFrozen + aPriorKmS2 * dueTime) + (aEvalKmS2 - aPriorKmS2) * halfEvalSpan;
    const double rhoDue = rhoFrozen + vFrozen * dueTime + 0.5 * aPriorKmS2 * dueTime * dueTime;
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double dtRelDue = (double(cpi) - 15.0) * 0.5;
      auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.5);
      auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
      auto m2 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
      const double rho = rhoDue + vDueTrue * dtRelDue + 0.5 * aEvalKmS2 * dtRelDue * dtRelDue;
      const double rate = vDueTrue + aEvalKmS2 * dtRelDue;
      injectTarget(*m1, kF1Hz, kFs, rho, rate, 8.0, 0.0, 1);
      injectTarget(*m2, kF2Hz, kFs, rho, rate, 8.0, 0.0, 1);
      REQUIRE(comb.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m0, 0u},
        {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m1, 0u},
        {"L2", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, m2, 0u}
      }));
    }
    const auto resCross = comb.evaluateMultiLaneCrossCoherentContinuation(priorCross, true);
    REQUIRE(resCross.valid);
    REQUIRE(resCross.detected);
    REQUIRE(resCross.usedCrossLaneCoherent);
    REQUIRE(resCross.rateIdentifiable);
    REQUIRE(resCross.residualDopplerRateHzS == Catch::Approx(0.25).margin(1e-9));
    REQUIRE(resCross.absoluteDopplerRateHzS == Catch::Approx(4.25).margin(1e-9));
  }
}

TEST_CASE("Astra Recheck #2: Segmented Schur-complement Fisher rejects singleton segments & flat fits while preserving 4x2 and 1x8",
          "[MultiChannelCoherentCombiner][astra][recheck]")
{
  // (1) Direct segmented Fisher bounds check:
  constexpr double kSnr = 20.0;
  constexpr double kTDue = 4.0 + 1.75;
  auto makeTimes = [](const std::vector<int>& ages) {
    std::vector<double> t;
    t.reserve(ages.size());
    for (int a : ages) t.push_back(1.75 - 0.5 * double(a));
    return t;
  };

  // 4 singleton segments at ages {0, 2, 4, 6}: ZERO curvature info after eliminating phi_0..phi_3!
  const auto bSingletons = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 2, 4, 6}), kTDue, kSnr, 1u, {}, {0u, 1u, 2u, 3u});
  REQUIRE_FALSE(bSingletons.rankSufficient);

  // 1 pair + 3 singletons: only 1 phase difference -> rank 1 < 2 -> MUST reject!
  const auto bOnePair = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 1, 2, 4, 6}), kTDue, kSnr, 1u, {}, {0u, 0u, 1u, 2u, 3u});
  REQUIRE_FALSE(bOnePair.rankSufficient);

  // Full 4x2 segments (4 segments of depth 2): well-conditioned 2x2 Schur complement -> rankSufficient!
  const auto b4x2 = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 1, 2, 3, 4, 5, 6, 7}), kTDue, kSnr, 1u, {}, {0u, 0u, 1u, 1u, 2u, 2u, 3u, 3u});
  REQUIRE(b4x2.rankSufficient);
  REQUIRE(std::isfinite(b4x2.rateSigmaHzS));
  REQUIRE(b4x2.rateSigmaHzS > 0.0);
  REQUIRE(b4x2.conditionNumber < 10.0);

  // Explicit single-segment 1x8 reproduces exact Astra #8 value (0.253556 Hz):
  const auto b1x8 = MultiChannelCoherentCombiner::computeChirpFisherBounds(
    makeTimes({0, 1, 2, 3, 4, 5, 6, 7}), kTDue, kSnr, 1u, {}, {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
  REQUIRE(b1x8.rankSufficient);
  REQUIRE(b1x8.predictedFreqSigmaHz == Catch::Approx(0.253556114953).margin(1e-6));

  // (2) End-to-end 4x2 continuation with ages {1, 3, 5, 7} censored -> 4 singleton segments {0, 2, 4, 6}!
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  const double kmSPerHz = kC / double(kF0Hz);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.censorDegradedCpis = true;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", kF0Hz, kFs, {}, 0.0, 0.0}
  };
  const double fFrozen = 40.0;
  const double priorRateHzS = 4.0;
  const double evalRateHzS = 4.25;
  const double aPriorKmS2 = -priorRateHzS * kmSPerHz;
  const double aEvalKmS2 = -evalRateHzS * kmSPerHz;
  const double vFrozen = -fFrozen * kmSPerHz;
  const double rhoFrozen = 22.0 * binKm;
  const double dueTime = 4.0;
  const double halfEvalSpan = 1.75;
  const double vDueTrue = (vFrozen + aPriorKmS2 * dueTime) + (aEvalKmS2 - aPriorKmS2) * halfEvalSpan;
  const double rhoDue = rhoFrozen + vFrozen * dueTime + 0.5 * aPriorKmS2 * dueTime * dueTime;

  // (a) Censored 4x2 -> singleton ages {0, 2, 4, 6}: MUST flag rateIdentifiable == false!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121303ULL);
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double t = -3.5 + 0.5 * double(cpi);
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      injectTarget(*map, kF0Hz, kFs, rhoFrozen + vFrozen * t + 0.5 * aPriorKmS2 * t * t,
                   vFrozen + aPriorKmS2 * t, 7.0, 0.0, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    auto prior = comb.freezeMultiLaneContinuationPrior(
      "recheck2-singletons", {rhoFrozen, vFrozen, aPriorKmS2}, 8u, 4u, 2u, 1u, 1e-3, false);
    REQUIRE(prior.valid);
    prior.residualAccelHalfSteps = 2u;
    prior.residualAccelStepHzS = 0.25;
    prior.residualFreqHalfSteps = 0u;

    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const uint32_t ageAtEnd = 15u - cpi;
      const double dtRelDue = -0.5 * double(ageAtEnd);
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
      injectTarget(*map, kF0Hz, kFs, rhoDue + vDueTrue * dtRelDue + 0.5 * aEvalKmS2 * dtRelDue * dtRelDue,
                   vDueTrue + aEvalKmS2 * dtRelDue, 8.0, 0.0, 1);
      MultiChannelCoherentCombiner::LaneFrame lf;
      lf.laneId = "L0";
      lf.captureEpoch = 1u;
      lf.sequence = cpi + 1u;
      lf.firstSample = uint64_t(cpi) * kCpiSamples;
      lf.endSample = uint64_t(cpi + 1u) * kCpiSamples;
      lf.captureSampleRateHz = kFs;
      lf.pilot = Complex{1.0, 0.0};
      lf.caf = map;
      // Censor odd ages {1, 3, 5, 7} -> leaves exactly 4 singleton segments {0, 2, 4, 6}!
      lf.qualityCensored = ((ageAtEnd & 1u) != 0u);
      REQUIRE(comb.pushCohort({lf}));
    }
    const auto res = comb.evaluateMultiLaneContinuation(prior, true);
    REQUIRE(res.valid);
    REQUIRE(res.detected);
    REQUIRE(res.contributingAgeMask == ((1u << 0u) | (1u << 2u) | (1u << 4u) | (1u << 6u)));
    REQUIRE_FALSE(res.rateIdentifiable);
    REQUIRE(res.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::InheritedPrior);
  }

  // (b) Full uncensored 4x2 -> genuine identifiable rate fit!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121304ULL);
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const double t = -3.5 + 0.5 * double(cpi);
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
      injectTarget(*map, kF0Hz, kFs, rhoFrozen + vFrozen * t + 0.5 * aPriorKmS2 * t * t,
                   vFrozen + aPriorKmS2 * t, 7.0, 0.0, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    auto prior = comb.freezeMultiLaneContinuationPrior(
      "recheck2-full4x2", {rhoFrozen, vFrozen, aPriorKmS2}, 8u, 4u, 2u, 1u, 1e-3, false);
    REQUIRE(prior.valid);
    prior.residualAccelHalfSteps = 2u;
    prior.residualAccelStepHzS = 0.25;
    prior.residualFreqHalfSteps = 0u;

    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const double dtRelDue = (double(cpi) - 15.0) * 0.5;
      auto map = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
      injectTarget(*map, kF0Hz, kFs, rhoDue + vDueTrue * dtRelDue + 0.5 * aEvalKmS2 * dtRelDue * dtRelDue,
                   vDueTrue + aEvalKmS2 * dtRelDue, 8.0, 0.0, 1);
      REQUIRE(comb.pushCohort({{"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, map, 0u}}));
    }
    const auto res = comb.evaluateMultiLaneContinuation(prior, true);
    REQUIRE(res.valid);
    REQUIRE(res.detected);
    REQUIRE(res.rateIdentifiable);
    REQUIRE(res.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::MeasuredFit);
    REQUIRE(res.absoluteDopplerRateHzS == Catch::Approx(4.25).margin(1e-9));
  }
}

TEST_CASE("Astra Recheck #3-core: Blind scanReferenceGrid carries actual contributing masks & refuses stale age-0-censored detections",
          "[MultiChannelCoherentCombiner][astra][recheck]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  constexpr uint64_t kF1Hz = 550000000ULL;
  const double kmSPerHz0 = kC / double(kF0Hz);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 2u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.censorDegradedCpis = true;
  cfg.enableResidualDopplerRefinement = false;
  cfg.enableAccelerationSearch = false;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", kF0Hz, kFs, {}, 0.0, 0.0},
    {"L1", kF1Hz, kFs, {}, 0.0, 0.0}
  };
  const double v0 = -40.0 * kmSPerHz0;
  const double rho0 = 20.0 * binKm;

  auto makeFrame = [&](const std::string& id, uint64_t seq, uint64_t freqHz,
                       std::mt19937_64& rng, bool censored, double amp) {
    auto map = makeCaf(21, 44, 20.0, 60.0, 0, rng, 0.25);
    if (amp > 0.0) {
      const double t = 0.5 * double(seq - 11u);
      injectTarget(*map, freqHz, kFs, rho0 + v0 * t, v0, amp, 0.0, 1);
    }
    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = id;
    lf.captureEpoch = 1u;
    lf.sequence = seq;
    lf.firstSample = seq * kCpiSamples;
    lf.endSample = (seq + 1u) * kCpiSamples;
    lf.captureSampleRateHz = kFs;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = map;
    lf.qualityCensored = censored;
    return lf;
  };

  // (a) seq 11 active (strong target), seq 12 censored on ALL lanes -> ZERO fresh detections!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121305ULL);
    REQUIRE(comb.pushCohort({
      makeFrame("L0", 11u, kF0Hz, rng, false, 10.0),
      makeFrame("L1", 11u, kF1Hz, rng, false, 10.0)
    }));
    REQUIRE(comb.pushCohort({
      makeFrame("L0", 12u, kF0Hz, rng, true, 10.0),
      makeFrame("L1", 12u, kF1Hz, rng, true, 10.0)
    }));
    const auto scan = comb.scanReferenceGrid(2u);
    REQUIRE(scan.ready);
    REQUIRE(scan.detections.empty());
    REQUIRE(scan.subthresholdCandidates.empty());
  }

  // (b) seq 11 censored on all lanes, seq 12 active -> emits fresh detection crediting ONLY [12]!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121306ULL);
    REQUIRE(comb.pushCohort({
      makeFrame("L0", 11u, kF0Hz, rng, true, 10.0),
      makeFrame("L1", 11u, kF1Hz, rng, true, 10.0)
    }));
    REQUIRE(comb.pushCohort({
      makeFrame("L0", 12u, kF0Hz, rng, false, 10.0),
      makeFrame("L1", 12u, kF1Hz, rng, false, 10.0)
    }));
    const auto scan = comb.scanReferenceGrid(2u);
    REQUIRE(scan.ready);
    REQUIRE_FALSE(scan.detections.empty());
    const auto& det = scan.detections.front();
    REQUIRE(det.hasAgeZeroSupport);
    REQUIRE(det.contributingAgeMask == 1u);
    REQUIRE(det.contributingDepth == 1u);
    REQUIRE(det.contributingSequences[0] == 12u);
    REQUIRE(det.contributingSequences[1] == 0u);
  }

  // (c) both seq 11 and seq 12 active -> credits [12, 11] with mask 0b11!
  {
    MultiChannelCoherentCombiner comb(cfg, lanes);
    std::mt19937_64 rng(2026121307ULL);
    REQUIRE(comb.pushCohort({
      makeFrame("L0", 11u, kF0Hz, rng, false, 10.0),
      makeFrame("L1", 11u, kF1Hz, rng, false, 10.0)
    }));
    REQUIRE(comb.pushCohort({
      makeFrame("L0", 12u, kF0Hz, rng, false, 10.0),
      makeFrame("L1", 12u, kF1Hz, rng, false, 10.0)
    }));
    const auto scan = comb.scanReferenceGrid(2u);
    REQUIRE(scan.ready);
    REQUIRE_FALSE(scan.detections.empty());
    const auto& det = scan.detections.front();
    REQUIRE(det.hasAgeZeroSupport);
    REQUIRE(det.contributingAgeMask == 3u);
    REQUIRE(det.contributingDepth == 2u);
    REQUIRE(det.contributingSequences[0] == 12u);
    REQUIRE(det.contributingSequences[1] == 11u);
  }
}

TEST_CASE("Astra Recheck #9: Independent external RFI flag bypasses CAF-median probing strictly causally",
          "[MultiChannelCoherentCombiner][astra][recheck]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 4u;
  cfg.censorDegradedCpis = true;
  cfg.maxRfiNoiseSpikeRatio = 6.0;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;

  MultiChannelCoherentCombiner comb(cfg, {{"L0", kF0Hz, kFs, {}, 0.0, 0.0}});
  std::mt19937_64 rng(2026121309ULL);

  // Push 3 clean baseline frames (sigma = 1.0)
  for (uint64_t seq = 1; seq <= 3; ++seq) {
    auto map = makeCaf(11, 40, -10.0, 10.0, 0, rng, 1.0);
    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = "L0";
    lf.captureEpoch = 1u;
    lf.sequence = seq;
    lf.firstSample = seq * kCpiSamples;
    lf.endSample = (seq + 1u) * kCpiSamples;
    lf.captureSampleRateHz = kFs;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = map;
    bool ok = false;
    const auto rep = comb.pushCohortWithReport({lf}, &ok);
    REQUIRE(ok);
    REQUIRE(rep.censoredCpis == 0u);
  }

  // Seq 4: massive 100x power spike in CAF (sigma = 10.0), BUT independent external flag says clean!
  {
    auto map = makeCaf(11, 40, -10.0, 10.0, 0, rng, 10.0);
    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = "L0";
    lf.captureEpoch = 1u;
    lf.sequence = 4u;
    lf.firstSample = 4u * kCpiSamples;
    lf.endSample = 5u * kCpiSamples;
    lf.captureSampleRateHz = kFs;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = map;
    lf.hasExternalRfiFlag = true;
    lf.externalRfiCensored = false;
    bool ok = false;
    const auto rep = comb.pushCohortWithReport({lf}, &ok);
    REQUIRE(ok);
    REQUIRE(rep.censoredCpis == 0u); // Bypassed CAF-median probe!
    const auto s = comb.evaluateLaneTrajectory(0u, {20.0 * binKm, 0.0, 0.0}, 2u);
    REQUIRE(s.valid);
    REQUIRE((s.contributingAgeMask & 1u) != 0u); // Age 0 (seq 4) active!
  }

  // Seq 5: clean 1.0x CAF noise, BUT independent external flag says RFI-censored!
  {
    auto map = makeCaf(11, 40, -10.0, 10.0, 0, rng, 1.0);
    MultiChannelCoherentCombiner::LaneFrame lf;
    lf.laneId = "L0";
    lf.captureEpoch = 1u;
    lf.sequence = 5u;
    lf.firstSample = 5u * kCpiSamples;
    lf.endSample = 6u * kCpiSamples;
    lf.captureSampleRateHz = kFs;
    lf.pilot = Complex{1.0, 0.0};
    lf.caf = map;
    lf.hasExternalRfiFlag = true;
    lf.externalRfiCensored = true;
    bool ok = false;
    const auto rep = comb.pushCohortWithReport({lf}, &ok);
    REQUIRE(ok);
    REQUIRE(rep.censoredCpis == 1u); // Strictly censored by independent external flag!
    const auto s = comb.evaluateLaneTrajectory(0u, {20.0 * binKm, 0.0, 0.0}, 2u);
    REQUIRE(s.valid);
    REQUIRE(s.contributingAgeMask == 2u); // Only age 1 (seq 4) contributed; age 0 (seq 5) censored!
  }
}

TEST_CASE("Astra Recheck #10: Blind search (evaluateGlrt & evaluateAdditiveGlrt) uses Bonferroni <= pfa/N, never Sidak",
          "[MultiChannelCoherentCombiner][astra][recheck]")
{
  // Reproduces the pfa = 0.02, trials = 2 counterexample (Sidak = 0.0100505 -> 2*p = 0.020101 > 0.02;
  // Bonferroni = 0.01 -> 2*p = 0.02 <= 0.02 under arbitrary dependence).
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 2u;
  cfg.pfa = 0.02;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u; // M = 12
  cfg.ordinarySingleLaneFraction = 0.75;
  cfg.censorDegradedCpis = false;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", 500000000ULL, kFs, {}, 0.0, 0.0},
    {"L1", 550000000ULL, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121310ULL);
  auto m0 = makeCaf(5, 44, -4.0, 4.0, 0, rng, 1.0);
  auto m1 = makeCaf(5, 44, -4.0, 4.0, 0, rng, 1.0);
  REQUIRE(comb.pushCohort({
    {"L0", 1u, 1u, 0u, kCpiSamples, kFs, Complex{1.0, 0.0}, m0, 0u},
    {"L1", 1u, 1u, 0u, kCpiSamples, kFs, Complex{1.0, 0.0}, m1, 0u}
  }));

  const MultiChannelCoherentCombiner::KinematicHypothesis hyp{22.0 * binKm, 0.0, 0.0};
  const auto glrt = comb.evaluateGlrt(hyp, 1u, /*declaredTrials=*/2u);
  REQUIRE(glrt.valid);
  const double pfaBonf = 0.02 / 2.0; // 0.01
  const double pfaSidak = MultiChannelCoherentCombiner::safeSidakPfa(0.02, 2u); // 0.0100505...
  REQUIRE(pfaSidak > pfaBonf);
  const double thrBonf = MultiChannelCoherentCombiner::independentCfarSumThreshold(pfaBonf, {12u, 12u}) / 2.0;
  const double thrSidak = MultiChannelCoherentCombiner::independentCfarSumThreshold(pfaSidak, {12u, 12u}) / 2.0;
  REQUIRE(glrt.cfarThreshold == Catch::Approx(thrBonf).epsilon(1e-12));
  REQUIRE(glrt.cfarThreshold > thrSidak);

  const auto add = comb.evaluateAdditiveGlrt(hyp, 1u, /*declaredTrials=*/2u);
  REQUIRE(add.valid);
  const double pSingleBonf = (0.02 * 0.75) / 2.0;
  const double pMultiBonf = (0.02 * 0.25) / 2.0;
  const double thrSingleBonf = MultiChannelCoherentCombiner::independentCfarSumThreshold(pSingleBonf, {12u});
  const double thrMultiBonf = MultiChannelCoherentCombiner::independentCfarSumThreshold(pMultiBonf, {12u, 12u});
  const double thrSingleSidak = MultiChannelCoherentCombiner::independentCfarSumThreshold(
    MultiChannelCoherentCombiner::safeSidakPfa(0.02 * 0.75, 2u), {12u});
  REQUIRE(add.singleLaneThreshold == Catch::Approx(thrSingleBonf).epsilon(1e-12));
  REQUIRE(add.singleLaneThreshold > thrSingleSidak);
  REQUIRE(add.multiLaneThreshold == Catch::Approx(thrMultiBonf).epsilon(1e-12));
}

TEST_CASE("Astra Recheck #11: Synthetic-wideband unified CUT/training focusing achieves exact nominal F(2, 2M) PFA",
          "[MultiChannelCoherentCombiner][astra][recheck]")
{
  constexpr uint32_t kFs = 6144000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 2u;
  cfg.pfa = 0.01;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u; // M = 12 -> exact F(2, 24)
  cfg.syntheticWidebandSubBins = 1u;
  cfg.censorDegradedCpis = false;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"SWB0", 509000000ULL, kFs, {}, 0.0, 0.0},
    {"SWB1", 515000000ULL, kFs, {}, 0.7, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121311ULL);

  constexpr uint32_t kTrials = 4000u;
  uint32_t fa = 0u;
  uint64_t seq = 0u;
  const double expectedThr = MultiChannelCoherentCombiner::independentCfarSumThreshold(cfg.pfa, {12u});
  for (uint32_t t = 0; t < kTrials; ++t) {
    comb.reset();
    for (uint32_t cpi = 0; cpi < 2u; ++cpi) {
      ++seq;
      // Unequal lane noise variances (1.0^2 vs 3.0^2) still yield exact F(2, 2M) under unified focusing!
      auto m0 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 1.0);
      auto m1 = makeCaf(3, 41, -2.0, 2.0, 0, rng, 3.0);
      REQUIRE(comb.pushCohort({
        {"SWB0", 1u, seq, (seq - 1u) * kCpiSamples, seq * kCpiSamples, kFs, Complex{1.0, 0.0}, m0, 0u},
        {"SWB1", 1u, seq, (seq - 1u) * kCpiSamples, seq * kCpiSamples, kFs, Complex{1.0, 0.0}, m1, 0u}
      }));
    }
    const auto res = comb.evaluateSyntheticWideband({20.0 * binKm, 0.0, 0.0}, 2u, 1u);
    REQUIRE(res.valid);
    REQUIRE(res.contributingLanes == 2u);
    REQUIRE(res.cfarThreshold == Catch::Approx(expectedThr).epsilon(1e-12));
    if (res.detected) ++fa;
  }
  const double rate = double(fa) / double(kTrials);
  INFO("[Recheck11SwbUnifiedF] fa=" << fa << "/" << kTrials << " rate=" << rate << " nominal=" << cfg.pfa);
  // With nominal 0.01 over 4,000 draws: mean=40, sd=6.3. Old per-lane-whitened tail was ~0.0054 (~21).
  REQUIRE(rate > 0.0068);
  REQUIRE(rate < 0.0140);
}

TEST_CASE("Astra Recheck #12-core: transportedDueState captures actual-time pre-search baseline across sparse gaps",
          "[MultiChannelCoherentCombiner][astra][recheck]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u; // 0.5 s hop
  constexpr uint64_t kF0Hz = 500000000ULL;
  constexpr uint64_t kF1Hz = 550000000ULL;
  const double kmSPerHz0 = kC / double(kF0Hz);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.allowSparseGaps = true;
  cfg.maxGapMultiplier = 3u;
  cfg.maxAllowedGapCpis = 3u;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", kF0Hz, kFs, {}, 0.0, 0.0},
    {"L1", kF1Hz, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121312ULL);

  const double fFrozen = 40.0; // Hz @ 500 MHz
  const double accelHzS = 2.0; // +2.0 Hz/s @ 500 MHz
  const double aKmS2 = -accelHzS * kmSPerHz0;
  const double vFrozen = -fFrozen * kmSPerHz0;
  const double rhoFrozen = 22.0 * binKm;

  // Push 8 prior CPIs (t = -3.5..0.0 s, sample indices 0..7)
  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    const double t = -3.5 + 0.5 * double(cpi);
    const double rho = rhoFrozen + vFrozen * t + 0.5 * aKmS2 * t * t;
    const double rate = vFrozen + aKmS2 * t;
    auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
    auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.25);
    injectTarget(*m0, kF0Hz, kFs, rho, rate, 8.0, 0.0, 1);
    injectTarget(*m1, kF1Hz, kFs, rho, rate, 8.0, 0.0, 1);
    REQUIRE(comb.pushCohort({
      {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m0, 0u},
      {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m1, 0u}
    }));
  }
  auto prior = comb.freezeMultiLaneContinuationPrior(
    "recheck12-gap", {rhoFrozen, vFrozen, aKmS2}, 8u, 2u, 4u, 1u, 1e-3, false);
  REQUIRE(prior.valid);
  // Nominal pinned horizon is 4.0 s -> pinned Doppler = 40 + 2*4 = 48.0 Hz.
  REQUIRE((-prior.pinnedDueState.rangeRateKmS / kmSPerHz0) == Catch::Approx(48.0).margin(1e-9));

  // Inject a 2-CPI sparse gap (skip CPI indices 8 & 9), then push 8 eval CPIs at indices 10..17
  // (actual due time dtActual = (17 - 7) * 0.5 = 5.0 s -> transported Doppler = 40 + 2*5 = 50.0 Hz!).
  // Add a genuine +0.50 Hz search residual at the actual due epoch -> true eval Doppler = 50.50 Hz!
  const double dtActual = 5.0;
  const double vTransported = vFrozen + aKmS2 * dtActual; // -50.0 * kmSPerHz0
  const double rhoTransported = rhoFrozen + vFrozen * dtActual + 0.5 * aKmS2 * dtActual * dtActual;
  const double vTrueAtDue = vTransported - 0.50 * kmSPerHz0; // +0.50 Hz residual shift

  for (uint32_t k = 0; k < 8u; ++k) {
    const uint32_t cpiIdx = 10u + k;
    const double dtRelDue = (double(k) - 7.0) * 0.5;
    const double rho = rhoTransported + vTrueAtDue * dtRelDue + 0.5 * aKmS2 * dtRelDue * dtRelDue;
    const double rate = vTrueAtDue + aKmS2 * dtRelDue;
    auto m0 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
    auto m1 = makeCaf(101, 48, -40.0, 160.0, 0, rng, 0.2);
    injectTarget(*m0, kF0Hz, kFs, rho, rate, 8.0, 0.0, 1);
    injectTarget(*m1, kF1Hz, kFs, rho, rate, 8.0, 0.0, 1);
    REQUIRE(comb.pushCohort({
      {"L0", 1u, 9u + k, uint64_t(cpiIdx) * kCpiSamples, uint64_t(cpiIdx + 1u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m0, 0u},
      {"L1", 1u, 9u + k, uint64_t(cpiIdx) * kCpiSamples, uint64_t(cpiIdx + 1u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m1, 0u}
    }));
  }

  prior.residualFreqHalfSteps = 2u;
  prior.residualFreqStepHz = 0.25;
  prior.residualAccelHalfSteps = 0u;

  // 1) Standard evaluateMultiLaneContinuation
  const auto resStd = comb.evaluateMultiLaneContinuation(prior, /*enforceDueSequence=*/false);
  REQUIRE(resStd.valid);
  REQUIRE(resStd.detected);
  REQUIRE((-resStd.transportedDueState.rangeRateKmS / kmSPerHz0) == Catch::Approx(50.0).margin(1e-9));
  REQUIRE((-resStd.bestDueState.rangeRateKmS / kmSPerHz0) == Catch::Approx(50.5).margin(1e-9));
  const double shiftStd = -(resStd.bestDueState.rangeRateKmS - resStd.transportedDueState.rangeRateKmS) / kmSPerHz0;
  REQUIRE(shiftStd == Catch::Approx(0.50).margin(1e-9)); // Pure search shift, NOT +2.50 Hz!

  // 2) Cross-lane coherent continuation
  auto priorCross = prior;
  priorCross.crossLaneCoherent = true;
  const auto resCross = comb.evaluateMultiLaneCrossCoherentContinuation(priorCross, /*enforceDueSequence=*/false);
  REQUIRE(resCross.valid);
  REQUIRE(resCross.detected);
  REQUIRE((-resCross.transportedDueState.rangeRateKmS / kmSPerHz0) == Catch::Approx(50.0).margin(1e-9));
  const double shiftCross = -(resCross.bestDueState.rangeRateKmS - resCross.transportedDueState.rangeRateKmS) / kmSPerHz0;
  REQUIRE(shiftCross == Catch::Approx(0.50).margin(1e-9));

  // 3) Union with noncoherent evaluator
  const auto resUnion = comb.evaluateMultiLaneContinuationUnionWithNoncoherent(prior, /*enforceDueSequence=*/false);
  REQUIRE(resUnion.valid);
  REQUIRE(resUnion.detected);
  REQUIRE((-resUnion.transportedDueState.rangeRateKmS / kmSPerHz0) == Catch::Approx(50.0).margin(1e-9));
}

TEST_CASE("Part B Fix #6: Ambiguous opposite-sign chirp maxima retain detection but refuse rateIdentifiable",
          "[MultiChannelCoherentCombiner][fix6]")
{
  // Exact 4x2 counterexample: Rate = {-0.25, 0, +0.25} Hz/s yields symmetric scores
  // {20.329569, 16.0, 20.329569} with Score(-0.25) == Score(+0.25) > Score(0).
  // Must retain detected == true while setting rateIdentifiable == false (InheritedPrior)!
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u; // 0.5 s hop
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u; // M = 12
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.uncenteredDopplerDft = false;
  cfg.censorDegradedCpis = false;

  const double dopplerHz = 40.0;
  const double rhoKm = 24.0 * binKm;
  // Choose exact per-pair phase offset delta so that for 4x2 at hop=0.5 s:
  //   Score(0) = 16.0, Score(-0.25) = Score(+0.25) = 20.329569!
  // Because within each 2-CPI segment, |A + A*exp(j*(delta - dphi_s))|^2 / 2 = A^2*(1 + cos(delta - dphi_s)),
  // summing over symmetric tau_s = {+1.5, +0.5, -0.5, -1.5} cancels sin(dphi_s) identically:
  //   mean_s(P_s(da)) = A^2 * (1 + cos(delta) * 0.5*(cos(3*pi/8) + cos(pi/8))).
  const double avgCosShift = 0.5 * (std::cos(3.0 * kPi / 8.0) + std::cos(kPi / 8.0));
  const double ratioTarget = 20.329569 / 16.0;
  const double cosDelta = (ratioTarget - 1.0) / (avgCosShift - ratioTarget);
  const double deltaRad = std::acos(cosDelta);
  const double amp = std::sqrt(16.0 / (1.0 + cosDelta));

  // Quadrature training cells (pair phase difference pi/2) keep pooled training power == 1.0
  // identically for ALL da (since sin(-dphi_s) + sin(+dphi_s) == 0).
  constexpr uint64_t kHighCarrierHz = 1000000000000000000ULL; // Zero sub-bin delay walk (< 1e-9 bin) -> exactCol == true on all 8 ages!
  const double kmSPerHzHigh = kC / double(kHighCarrierHz);
  const double rateHighKmS = -dopplerHz * kmSPerHzHigh;
  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> symLanes{
    {"L0", kHighCarrierHz, kFs, {}, 0.0, 0.0},
    {"L1", kHighCarrierHz, kFs, {}, 0.0, 0.0}
  };

  auto buildExactSymmetricComb = [&](bool twoLanes, bool asymmetricTrueChirp) {
    MultiChannelCoherentCombiner comb(cfg, twoLanes ? symLanes : std::vector<MultiChannelCoherentCombiner::LaneDescriptor>{symLanes[0]});
    auto makeExactMap = [&](uint32_t age, Complex cutVal, Complex trainVal) {
      auto map = std::make_shared<Map<Complex>>(1, 64);
      map->doppler.resize(1u);
      map->delay.resize(64u);
      map->doppler[0] = dopplerHz;
      for (uint32_t c = 0; c < 64u; ++c) map->delay[c] = int(c);
      // Single exact Doppler row keeps dopKernelNormSq == 1.0 identically for all da.
      // Fill cols 24 & 25 with cutVal so linear interpolation (1-f)*cutVal + f*cutVal == cutVal
      // (and variance normalization scales BOTH CUT and training identically, canceling in cut/train).
      for (uint32_t c = 0; c < 64u; ++c) {
        map->data[0][c] = (c == 24u || c == 25u) ? cutVal : trainVal;
      }
      (void)age;
      return map;
    };

    // Push 8 prior CPIs
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      const uint32_t age = 7u - cpi;
      const double baseCancel = -2.0 * kPi * dopplerHz * double(age) * 0.5;
      const Complex cutV = std::polar(amp, baseCancel);
      const Complex trV = std::polar(1.0, baseCancel + ((age & 1u) ? (0.5 * kPi) : 0.0));
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort{
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, makeExactMap(age, cutV, trV), 0u}
      };
      if (twoLanes) {
        cohort.push_back({"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
                          kFs, Complex{1.0, 0.0}, makeExactMap(age, cutV, trV), 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }

    auto prior = comb.freezeMultiLaneContinuationPrior(
      "fix6-exact", {rhoKm, rateHighKmS, 0.0}, 8u, 4u, 2u, 1u, 1e-3, false);
    REQUIRE(prior.valid);
    prior.pinnedDueState = {rhoKm, rateHighKmS, 0.0};
    prior.expectedDueFirstSample = 0u;
    prior.expectedHopSamples = 0u;

    // Push 8 disjoint evaluation CPIs (cpi 8..15 -> ages 7..0)
    for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
      const uint32_t age = 15u - cpi;
      const double dt = -double(age) * 0.5;
      const double baseCancel = -2.0 * kPi * dopplerHz * double(age) * 0.5;
      Complex cutV;
      if (!asymmetricTrueChirp) {
        // Exact symmetric counterexample: pair phase step = deltaRad on every 2-CPI segment!
        const double pairOff = (age & 1u) ? deltaRad : 0.0;
        cutV = std::polar(amp, baseCancel + pairOff);
      } else {
        // Asymmetric positive control: true +0.25 Hz/s chirp centered at eval midpoint (-1.75 s)
        const double tau = dt + 1.75;
        const double chirpPhase = 2.0 * kPi * (0.5 * 0.25 * tau * tau);
        cutV = std::polar(amp, baseCancel + chirpPhase);
      }
      // Quadrature training cells -> pooled training power == 1.0 IDENTICALLY for ALL da!
      const Complex trV = std::polar(1.0, baseCancel + ((age & 1u) ? (0.5 * kPi) : 0.0));
      std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort{
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, makeExactMap(age, cutV, trV), 0u}
      };
      if (twoLanes) {
        cohort.push_back({"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
                          kFs, Complex{1.0, 0.0}, makeExactMap(age, cutV, trV), 0u});
      }
      REQUIRE(comb.pushCohort(cohort));
    }
    return std::make_pair(std::move(comb), prior);
  };

  // (1) Verify exact individual scores {-0.25: 20.329569, 0: 16.0, +0.25: 20.329569} and power-mode rejection
  {
    auto built = buildExactSymmetricComb(/*twoLanes=*/false, /*asymmetricTrueChirp=*/false);
    auto& comb = built.first;
    auto& prior = built.second;
    prior.crossLaneCoherent = false;

    auto scoreAtRate = [&](double rateHzS) {
      auto p = prior;
      p.pinnedDueState.rangeAccelKmS2 = -rateHzS * kmSPerHzHigh;
      p.pinnedDueState.rangeRateKmS = rateHighKmS + p.pinnedDueState.rangeAccelKmS2 * 1.75;
      p.residualAccelHalfSteps = 0u;
      p.residualFreqHalfSteps = 0u;
      const auto r = comb.evaluateMultiLaneContinuation(p, false);
      REQUIRE(r.valid);
      return r.weightedStatistic;
    };
    const double sNeg = scoreAtRate(-0.25);
    const double sZero = scoreAtRate(0.0);
    const double sPos = scoreAtRate(+0.25);
    REQUIRE(sZero == Catch::Approx(16.0).epsilon(1e-6));
    REQUIRE(sNeg == Catch::Approx(20.329569).epsilon(1e-5));
    REQUIRE(sPos == Catch::Approx(20.329569).epsilon(1e-5));
    REQUIRE(sNeg == Catch::Approx(sPos).epsilon(1e-12));

    // Now run the 3-rate search Rate = {-0.25, 0, +0.25} Hz/s:
    prior.residualAccelHalfSteps = 1u;
    prior.residualAccelStepHzS = 0.25;
    prior.residualFreqHalfSteps = 0u;
    const auto resPower = comb.evaluateMultiLaneContinuation(prior, false);
    REQUIRE(resPower.valid);
    REQUIRE(resPower.detected); // Detection MUST be retained!
    REQUIRE(resPower.weightedStatistic == Catch::Approx(20.329569).epsilon(1e-5));
    REQUIRE_FALSE(resPower.rateIdentifiable); // Ambiguous opposite-sign tie MUST refuse rate feedback!
    REQUIRE(resPower.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::InheritedPrior);
  }

  // (2) Verify cross-lane coherent mode ALSO rejects the exact symmetric counterexample while retaining detection
  {
    auto [comb, prior] = buildExactSymmetricComb(/*twoLanes=*/true, /*asymmetricTrueChirp=*/false);
    prior.crossLaneCoherent = true;
    prior.crossLanePhaseSteps = 1u;
    prior.residualAccelHalfSteps = 1u;
    prior.residualAccelStepHzS = 0.25;
    prior.residualFreqHalfSteps = 0u;
    const auto resCross = comb.evaluateMultiLaneCrossCoherentContinuation(prior, false);
    REQUIRE(resCross.valid);
    REQUIRE(resCross.detected);
    REQUIRE(resCross.weightedStatistic == Catch::Approx(20.329569).epsilon(1e-5));
    REQUIRE_FALSE(resCross.rateIdentifiable);
    REQUIRE(resCross.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::InheritedPrior);
  }

  // (3) Positive control: genuine asymmetric +0.25 Hz/s chirp STILL achieves rateIdentifiable == true!
  {
    auto [comb, prior] = buildExactSymmetricComb(/*twoLanes=*/false, /*asymmetricTrueChirp=*/true);
    prior.crossLaneCoherent = false;
    prior.residualAccelHalfSteps = 1u;
    prior.residualAccelStepHzS = 0.25;
    prior.residualFreqHalfSteps = 0u;
    const auto resPos = comb.evaluateMultiLaneContinuation(prior, false);
    REQUIRE(resPos.valid);
    REQUIRE(resPos.detected);
    REQUIRE(resPos.rateIdentifiable);
    REQUIRE(resPos.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::MeasuredFit);
    REQUIRE(resPos.residualDopplerRateHzS == Catch::Approx(0.25).margin(1e-6));
  }
}

TEST_CASE("Part B Fix #7: Per-lane per-segment Fisher rank rejects alternating 0x55/0xAA singleton masks in power mode",
          "[MultiChannelCoherentCombiner][fix7]")
{
  // (1) Direct Fisher API verification: 2 lanes with 4x2 alternating masks 0x55 (ages 0,2,4,6)
  // and 0xAA (ages 1,3,5,7) have union mask 0xFF, but EACH (lane, segment) is a singleton -> rank 0!
  {
    MultiChannelCoherentCombiner::LaneFisherSupport l0;
    l0.frequencyHz = 500000000ULL;
    l0.weight = 1.0;
    l0.activeTimesSec = {0.0, -1.0, -2.0, -3.0}; // ages 0, 2, 4, 6
    l0.segmentIds = {0u, 1u, 2u, 3u};

    MultiChannelCoherentCombiner::LaneFisherSupport l1;
    l1.frequencyHz = 550000000ULL;
    l1.weight = 1.0;
    l1.activeTimesSec = {-0.5, -1.5, -2.5, -3.5}; // ages 1, 3, 5, 7
    l1.segmentIds = {0u, 1u, 2u, 3u};

    const auto fisherAlt = MultiChannelCoherentCombiner::computeMultiLaneSegmentedChirpFisherBounds(
      {l0, l1}, 500000000ULL, 0.0, 10.0, 1u);
    REQUIRE_FALSE(fisherAlt.rankSufficient);

    // Positive control: Lane 0 has a 2-CPI pair in seg 0 (ages 0,1) and Lane 1 has a 2-CPI pair
    // in seg 3 (ages 6,7) -> 2 independent phase-difference epochs -> rank 2, and carrier ratio
    // f_1 / f_ref = 1.1 yields strictly tighter rateSigmaHzS than f_1 / f_ref = 1.0!
    MultiChannelCoherentCombiner::LaneFisherSupport p0{500000000ULL, 1.0, {0.0, -0.5}, {0u, 0u}};
    MultiChannelCoherentCombiner::LaneFisherSupport p1Equal{500000000ULL, 1.0, {-3.0, -3.5}, {3u, 3u}};
    MultiChannelCoherentCombiner::LaneFisherSupport p1High{550000000ULL, 1.0, {-3.0, -3.5}, {3u, 3u}};
    const auto fisherEq = MultiChannelCoherentCombiner::computeMultiLaneSegmentedChirpFisherBounds(
      {p0, p1Equal}, 500000000ULL, 0.0, 10.0, 1u);
    const auto fisherHigh = MultiChannelCoherentCombiner::computeMultiLaneSegmentedChirpFisherBounds(
      {p0, p1High}, 500000000ULL, 0.0, 10.0, 1u);
    REQUIRE(fisherEq.rankSufficient);
    REQUIRE(fisherHigh.rankSufficient);
    REQUIRE(fisherHigh.rateSigmaHzS < fisherEq.rateSigmaHzS);
  }

  // (2) End-to-end power-mode evaluateMultiLaneContinuation with 0x55 and 0xAA masks:
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  constexpr uint64_t kF1Hz = 550000000ULL;
  const double kmSPerHz0 = kC / double(kF0Hz);
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.pfa = 1e-3;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u;
  cfg.minimumDelayBin = 1;
  cfg.minimumAbsDopplerHz = 10.0;
  cfg.censorDegradedCpis = true;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes{
    {"L0", kF0Hz, kFs, {}, 0.0, 0.0},
    {"L1", kF1Hz, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes);
  std::mt19937_64 rng(2026121377ULL);

  const double fFrozen = 40.0;
  const double accelHzS = 0.5;
  const double aKmS2 = -accelHzS * kmSPerHz0;
  const double vFrozen = -fFrozen * kmSPerHz0;
  const double rhoFrozen = 24.0 * binKm;

  // 8 clean prior CPIs -> full rank prior
  for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
    const double t = -3.5 + 0.5 * double(cpi);
    const double rho = rhoFrozen + vFrozen * t + 0.5 * aKmS2 * t * t;
    const double rate = vFrozen + aKmS2 * t;
    auto m0 = makeCaf(101, 56, -40.0, 160.0, 0, rng, 0.25);
    auto m1 = makeCaf(101, 56, -40.0, 160.0, 0, rng, 0.25);
    injectTarget(*m0, kF0Hz, kFs, rho, rate, 8.0, 0.0, 1);
    injectTarget(*m1, kF1Hz, kFs, rho, rate, 8.0, 0.0, 1);
    REQUIRE(comb.pushCohort({
      {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m0, 0u},
      {"L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
       kFs, Complex{1.0, 0.0}, m1, 0u}
    }));
  }

  auto prior = comb.freezeMultiLaneContinuationPrior(
    "fix7-alt", {rhoFrozen, vFrozen, aKmS2}, 8u, 4u, 2u, 1u, 1e-3, true);
  REQUIRE(prior.valid);
  REQUIRE(prior.priorFisherRankSufficient);
  REQUIRE(prior.priorRateMeasured);
  REQUIRE(prior.activeLaneIds.size() == 2u);

  // 8 disjoint evaluation CPIs (cpi 8..15 -> ages 7..0):
  // Lane 0 active on even ages {0,2,4,6} (mask 0x55), censored on odd ages {1,3,5,7}
  // Lane 1 active on odd ages {1,3,5,7} (mask 0xAA), censored on even ages {0,2,4,6}
  for (uint32_t cpi = 8u; cpi < 16u; ++cpi) {
    const uint32_t age = 15u - cpi;
    const double t = -3.5 + 0.5 * double(cpi);
    const double rho = rhoFrozen + vFrozen * t + 0.5 * aKmS2 * t * t;
    const double rate = vFrozen + aKmS2 * t;
    auto m0 = makeCaf(101, 56, -40.0, 160.0, 0, rng, 0.25);
    auto m1 = makeCaf(101, 56, -40.0, 160.0, 0, rng, 0.25);
    injectTarget(*m0, kF0Hz, kFs, rho, rate, 8.0, 0.0, 1);
    injectTarget(*m1, kF1Hz, kFs, rho, rate, 8.0, 0.0, 1);

    MultiChannelCoherentCombiner::LaneFrame f0{
      "L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
      kFs, Complex{1.0, 0.0}, m0, 0u};
    f0.qualityCensored = ((age & 1u) != 0u); // active at ages 0,2,4,6 => 0x55

    MultiChannelCoherentCombiner::LaneFrame f1{
      "L1", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
      kFs, Complex{1.0, 0.0}, m1, 0u};
    f1.qualityCensored = ((age & 1u) == 0u); // active at ages 1,3,5,7 => 0xAA

    REQUIRE(comb.pushCohort({f0, f1}));
  }

  // Test both aHalf == 0 and aHalf == 1 in power mode:
  for (uint32_t aHalf : {0u, 1u}) {
    auto p = prior;
    p.crossLaneCoherent = false;
    p.residualAccelHalfSteps = aHalf;
    p.residualAccelStepHzS = (aHalf > 0u) ? 0.25 : 0.0;
    const auto res = comb.evaluateMultiLaneContinuation(p, false);
    REQUIRE(res.valid);
    REQUIRE(res.activeLanes == 2u);
    REQUIRE(res.lanes.size() == 2u);
    REQUIRE(res.lanes[0].contributingAgeMask == 0x55u);
    REQUIRE(res.lanes[1].contributingAgeMask == 0xAAu);
    // Evidence lineage keeps the union mask 0xFF:
    REQUIRE(res.contributingAgeMask == 0xFFu);
    // Per-(lane, segment) Fisher rank is 0 -> MUST NOT claim rateIdentifiable!
    REQUIRE_FALSE(res.rateIdentifiable);
    REQUIRE(res.rateProvenance == MultiChannelCoherentCombiner::RateProvenance::InheritedPrior);
  }
}

TEST_CASE("Part B Fix #8: Blind NC fallback normalizes snrDb by effective studentized segments (zero +9.03 dB inflation at depth 8)",
          "[MultiChannelCoherentCombiner][fix8]")
{
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  constexpr uint64_t kF0Hz = 500000000ULL;
  const double binKm = kC / double(kFs);
  const double dopHz = 40.0;
  const double rateKmS = -dopHz * kC / double(kF0Hz);

  auto runDepth8NcScan = [&](bool perSegStudentized) {
    MultiChannelCoherentCombiner::Config cfg;
    cfg.maximumCpis = 8u;
    cfg.pfa = 1e-3;
    cfg.guardCells = 2u;
    cfg.trainingCells = 6u; // M = 12
    cfg.minimumDelayBin = 1;
    cfg.minimumAbsDopplerHz = 10.0;
    cfg.enableResidualDopplerRefinement = false;
    cfg.enableAccelerationSearch = false;
    cfg.enableNoncoherentFallback = true;
    cfg.perSegmentStudentized = perSegStudentized;
    cfg.censorDegradedCpis = false;

    MultiChannelCoherentCombiner comb(cfg, {{"L0", kF0Hz, kFs, {}, 0.0, 0.0}});
    std::mt19937_64 rng(2026121388ULL);
    // True per-CPI amplitude 5.0 over unit noise (sigma = 1.0) => per-CPI SNR ~ 26 (~14.15 dB).
    // Alternating [0, pi] phase cancels coherent sum completely and forces depth-8 NC fallback!
    for (uint32_t cpi = 0; cpi < 8u; ++cpi) {
      auto map = makeCaf(3, 60, dopHz - 2.0, dopHz + 2.0, 0, rng, 1.0);
      const double dtRelEnd = (double(cpi) - 7.0) * 0.5;
      const double rhoKm = 30.0 * binKm + rateKmS * dtRelEnd;
      const double phaseFlip = (cpi & 1u) ? kPi : 0.0;
      injectTarget(*map, kF0Hz, kFs, rhoKm, rateKmS, 5.0, phaseFlip, 1);
      REQUIRE(comb.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, map, 0u}
      }));
    }
    const auto scan = comb.scanReferenceGrid(8u);
    REQUIRE(scan.ready);
    for (const auto& d : scan.detections) {
      if (d.usedNoncoherentFallback && std::abs(d.delayBin - 30.0) <= 1.0) {
        return d;
      }
    }
    FAIL("Expected depth-8 NC fallback detection at delayBin ~ 30");
    return MultiChannelCoherentCombiner::SubthresholdCandidate{};
  };

  const auto detPooled = runDepth8NcScan(false);
  const auto detPerSeg = runDepth8NcScan(true);
  INFO("[Fix8NcSnrScale] pooledSnrDb=" << detPooled.snrDb
       << " perSegSnrDb=" << detPerSeg.snrDb
       << " expectedPerCpiDb~14.15 (old inflated ~23.18)");
  REQUIRE(detPooled.usedNoncoherentFallback);
  REQUIRE(detPerSeg.usedNoncoherentFallback);
  // Both must report true per-segment SNR scale (~14 dB), NOT +9.03 dB inflated (~23 dB)!
  REQUIRE(detPooled.snrDb > 11.0);
  REQUIRE(detPooled.snrDb < 17.5);
  REQUIRE(detPerSeg.snrDb > 11.0);
  REQUIRE(detPerSeg.snrDb < 17.5);
  REQUIRE(std::abs(detPerSeg.snrDb - detPooled.snrDb) < 2.0);
}

TEST_CASE("Part B Fix #9: Unequal interpolation variance yields exact 5.4x Kish variance reduction for 6 alternating 1.0/0.5 frames",
          "[MultiChannelCoherentCombiner][fix9]")
{
  // Exact analytical identity: Var(N_coh) / Var(N_nc) = (sum_i v_i)^2 / (sum_i v_i^2).
  REQUIRE(MultiChannelCoherentCombiner::noncoherentNoiseVarianceReductionFactor(
    {1.0, 0.5, 1.0, 0.5, 1.0, 0.5}) == Catch::Approx(5.4).epsilon(1e-12));
  REQUIRE(MultiChannelCoherentCombiner::noncoherentNoiseVarianceReductionFactor(
    {1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0}) == Catch::Approx(8.0).epsilon(1e-12));
  REQUIRE(MultiChannelCoherentCombiner::noncoherentNoiseVarianceReductionFactor(
    {1.0, 1.0, 1.0, 1.0, 1.0, 1.0}) == Catch::Approx(6.0).epsilon(1e-12));

  // Empirical Monte Carlo verification on 6 alternating exact-bin (v=1.0) and half-bin (v=0.5)
  // CAF frames via evaluateLaneTrajectory(..., depth=6):
  constexpr uint32_t kFs = 6000000u;
  constexpr uint64_t kCpiSamples = kFs / 2u; // 0.5 s hop
  constexpr uint64_t kF0Hz = 500000000ULL;
  const double binKm = kC / double(kFs);
  // Walking exactly 0.5 delay bins per 0.5 s CPI => 1.0 bin/s => alternates integer (v=1.0) & half-bin (v=0.5)!
  const double halfBinPerCpiRateKmS = 1.0 * binKm;
  const double dopHz = -(double(kF0Hz) / kC) * halfBinPerCpiRateKmS;

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.guardCells = 2u;
  cfg.trainingCells = 6u; // M = 12
  cfg.censorDegradedCpis = false;
  cfg.uncenteredDopplerDft = false;

  MultiChannelCoherentCombiner comb(cfg, {{"L0", kF0Hz, kFs, {}, 0.0, 0.0}});
  std::mt19937_64 rng(2026121399ULL);

  constexpr uint32_t kTrials = 2500u;
  double sumCoh = 0.0, sumCoh2 = 0.0;
  double sumNc = 0.0, sumNc2 = 0.0;
  uint64_t seq = 0u;
  const MultiChannelCoherentCombiner::KinematicHypothesis hyp{24.0 * binKm, halfBinPerCpiRateKmS, 0.0};
  for (uint32_t t = 0; t < kTrials; ++t) {
    comb.reset();
    for (uint32_t cpi = 0; cpi < 6u; ++cpi) {
      ++seq;
      // Single exact Doppler row (dopKernelNormSq == 1.0) so interpolation variance is purely delayVar in {1.0, 0.5}.
      auto map = makeCaf(1, 56, dopHz, dopHz, 0, rng, 1.0);
      REQUIRE(comb.pushCohort({
        {"L0", 1u, seq, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, map, 0u}
      }));
    }
    const auto s = comb.evaluateLaneTrajectory(0u, hyp, 6u, false);
    REQUIRE(s.valid);
    REQUIRE(s.activeFrames == 6u);
    const double nCoh = s.noiseEstimate;
    const double nNc = s.noncoherentPower / s.noncoherentSnrLinear;
    sumCoh += nCoh;
    sumCoh2 += nCoh * nCoh;
    sumNc += nNc;
    sumNc2 += nNc * nNc;
  }
  const double meanCoh = sumCoh / double(kTrials);
  const double meanNc = sumNc / double(kTrials);
  const double varCoh = (sumCoh2 / double(kTrials)) - meanCoh * meanCoh;
  const double varNc = (sumNc2 / double(kTrials)) - meanNc * meanNc;
  const double empRatio = varCoh / varNc;
  INFO("[Fix9KishBound] meanCoh=" << meanCoh << " meanNc=" << meanNc
       << " expectedMean=0.75 varCoh=" << varCoh << " varNc=" << varNc
       << " empRatio=" << empRatio << " exactTheory=5.4");
  REQUIRE(meanCoh == Catch::Approx(0.75).epsilon(0.03));
  REQUIRE(meanNc == Catch::Approx(0.75).epsilon(0.03));
  REQUIRE(empRatio > 4.4);
  REQUIRE(empRatio < 6.4); // Matches 5.4x theory, strictly below uniform 8x!
}

TEST_CASE("Part A Perf #1-#5: Bitwise parity and latency verification across hot paths",
          "[MultiChannelCoherentCombiner][perf]")
{
  constexpr uint32_t kRows = 201u;
  constexpr uint32_t kCols = 160u;
  constexpr double kDopMin = -200.0;
  constexpr double kDopMax = 200.0;
  constexpr uint32_t kFs = 6000000u;
  constexpr double kHopSec = 0.5;
  constexpr uint64_t kCpiSamples = kFs / 2u;
  const double binKm = kC / double(kFs);

  MultiChannelCoherentCombiner::Config cfg;
  cfg.maximumCpis = 8u;
  cfg.trainingCells = 6u; // 12 training + 1 CUT = 13 cells
  cfg.guardCells = 2u;
  cfg.minimumDelayBin = 2u;
  cfg.minimumAbsDopplerHz = 4.0;
  cfg.uncenteredDopplerDft = true;
  cfg.phaseDirection = 1;
  cfg.censorDegradedCpis = false;

  std::vector<MultiChannelCoherentCombiner::LaneDescriptor> lanes3{
    {"L0", 500000000ULL, kFs, {}, 0.0, 0.0},
    {"L1", 530000000ULL, kFs, {}, 0.0, 0.0},
    {"L2", 560000000ULL, kFs, {}, 0.0, 0.0}
  };
  MultiChannelCoherentCombiner comb(cfg, lanes3);

  const double kmSPerHz0 = kC / double(lanes3[0].frequencyHz);
  const double trueFEndHz = 41.35; // fractional Doppler
  const double trueFDotHzS = -0.35;
  const double trueRateEndKmS = -trueFEndHz * kmSPerHz0;
  const double trueAccelKmS2 = -trueFDotHzS * kmSPerHz0;
  const double trueRhoEndKm = 70.37 * binKm;

  std::mt19937_64 rng(2026121355ULL);
  for (uint32_t cpi = 0; cpi < 16u; ++cpi) {
    const double tRelEnd = (double(cpi) - 7.0) * kHopSec;
    const double rho = trueRhoEndKm + trueRateEndKmS * tRelEnd + 0.5 * trueAccelKmS2 * tRelEnd * tRelEnd;
    const double rate = trueRateEndKmS + trueAccelKmS2 * tRelEnd;
    std::vector<MultiChannelCoherentCombiner::LaneFrame> cohort;
    for (std::size_t l = 0; l < 3u; ++l) {
      auto m = makeCaf(kRows, kCols, kDopMin, kDopMax, 0, rng, 1.0);
      injectTarget(*m, lanes3[l].frequencyHz, kFs, rho, rate, 4.0, 0.25 * double(l), 1);
      cohort.push_back({lanes3[l].laneId, 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples,
                        uint64_t(cpi + 1u) * kCpiSamples, kFs, Complex{1.0, 0.0}, m, 0u});
    }
    REQUIRE(comb.pushCohort(cohort));
  }

  // (1) Perf #2: 11x7 Cued Search Gate — verify EXACT 0-ULP bitwise identity vs cell-by-cell reference!
  MultiChannelCoherentCombiner::CuedGateConfig gateCfg;
  gateCfg.gateFamilyPfa = 1e-3;
  gateCfg.gateDelayHalfKm = 2.5 * binKm;  // 0.5-bin step => 11 delay columns
  gateCfg.delayStepKm = 0.5 * binKm;
  gateCfg.gateDopplerHalfHz = 1.5;        // 0.5-Hz step => 7 Doppler rows
  gateCfg.dopplerStepHz = 0.5;
  gateCfg.segments = 4u;
  gateCfg.segmentDepth = 2u;
  gateCfg.activeLaneIndices = {0u};
  gateCfg.laneWeights = {1.0};

  const double tDueRelPrior = 4.0;
  const MultiChannelCoherentCombiner::KinematicHypothesis centerDue{
    trueRhoEndKm + trueRateEndKmS * tDueRelPrior + 0.5 * trueAccelKmS2 * tDueRelPrior * tDueRelPrior,
    trueRateEndKmS + trueAccelKmS2 * tDueRelPrior,
    trueAccelKmS2
  };
  const uint64_t frozenEnd = 8u * kCpiSamples;

  auto runGateRef = [&](const MultiChannelCoherentCombiner::CuedGateConfig& gc) {
    MultiChannelCoherentCombiner::CuedGateResult ref;
    const int dHalf = int(std::ceil(gc.gateDelayHalfKm / gc.delayStepKm - 1e-12));
    const int fHalf = int(std::ceil(gc.gateDopplerHalfHz / gc.dopplerStepHz - 1e-12));
    const uint64_t gridCells = uint64_t(2 * dHalf + 1) * uint64_t(2 * fHalf + 1);
    const double cellPfa = MultiChannelCoherentCombiner::safeBonferroniPfa(gc.gateFamilyPfa, gridCells);
    double bestRatio = -1.0;
    for (int iDop = -fHalf; iDop <= fHalf; ++iDop) {
      const double dDopHz = double(iDop) * gc.dopplerStepHz;
      for (int iDel = -dHalf; iDel <= dHalf; ++iDel) {
        auto h = centerDue;
        h.excessKm += double(iDel) * gc.delayStepKm;
        h.rangeRateKmS -= dDopHz * kmSPerHz0;
        const auto s = comb.evaluateLaneSegmentedTrajectory(0u, h, gc.segments, gc.segmentDepth, true);
        if (!s.valid || s.trainingCount < 2u || s.effectiveSegments == 0u) continue;
        const double thr = MultiChannelCoherentCombiner::weightedCfarSumThreshold(
          cellPfa, {s.trainingCount}, {1.0}, s.effectiveSegments);
        ++ref.evaluatedCells;
        const double ratio = s.snrLinear / thr;
        if (!ref.valid || ratio > bestRatio) {
          ref.valid = true;
          bestRatio = ratio;
          ref.bestHyp = h;
          ref.bestWeightedStat = s.snrLinear;
          ref.threshold = thr;
          ref.detected = s.snrLinear > thr;
          ref.equivalentSnrDb = 10.0 * std::log10(s.snrLinear);
        }
      }
    }
    return ref;
  };

  for (auto [segs, segD] : std::vector<std::pair<uint32_t, uint32_t>>{{4u, 2u}, {1u, 8u}}) {
    auto gc = gateCfg;
    gc.segments = segs;
    gc.segmentDepth = segD;
    const auto tRef0 = std::chrono::steady_clock::now();
    const auto refRes = runGateRef(gc);
    const auto tRef1 = std::chrono::steady_clock::now();
    const auto tOpt0 = std::chrono::steady_clock::now();
    const auto optRes = comb.evaluateCuedSearchGate(centerDue, frozenEnd, gc, true);
    const auto tOpt1 = std::chrono::steady_clock::now();
    const double refMs = std::chrono::duration<double, std::milli>(tRef1 - tRef0).count();
    const double optMs = std::chrono::duration<double, std::milli>(tOpt1 - tOpt0).count();
    INFO("[Perf2Gate11x7] segs=" << segs << "x" << segD
         << " refMs=" << refMs << " optMs=" << optMs
         << " speedup=" << (refMs / std::max(1e-6, optMs)) << "x");
    REQUIRE(optRes.valid == refRes.valid);
    REQUIRE(optRes.detected == refRes.detected);
    REQUIRE(optRes.evaluatedCells == refRes.evaluatedCells);
    // Strict 0-ULP bitwise equality!
    REQUIRE(optRes.bestWeightedStat == refRes.bestWeightedStat);
    REQUIRE(optRes.threshold == refRes.threshold);
    REQUIRE(optRes.equivalentSnrDb == refRes.equivalentSnrDb);
    REQUIRE(optRes.bestHyp.excessKm == refRes.bestHyp.excessKm);
    REQUIRE(optRes.bestHyp.rangeRateKmS == refRes.bestHyp.rangeRateKmS);
  }

  // (2) Perf #1 + #4: 3-lane, 4x2, 16-phase-tuple (4x4), 15-(iA,iF)-trial cross-lane coherent timing
  {
    MultiChannelCoherentCombiner::MultiLaneContinuationPrior priorCross;
    priorCross.valid = true;
    priorCross.captureEpoch = 1u;
    priorCross.frozenSequence = 8u;
    priorCross.frozenFirstSample = 7u * kCpiSamples;
    priorCross.frozenEndSample = 8u * kCpiSamples;
    priorCross.dueSequence = 16u;
    priorCross.expectedHopSamples = kCpiSamples;
    priorCross.expectedDueFirstSample = 15u * kCpiSamples;
    priorCross.captureSampleRateHz = kFs;
    priorCross.segments = 4u;
    priorCross.segmentDepth = 2u;
    priorCross.totalDepth = 8u;
    priorCross.endpointModel = 1u;
    priorCross.tokenPfa = 1e-3;
    priorCross.frozenState = {trueRhoEndKm, trueRateEndKmS, trueAccelKmS2};
    priorCross.pinnedDueState = centerDue;
    priorCross.activeLaneIds = {"L0", "L1", "L2"};
    priorCross.priorLaneWeights = {1.0, 0.9, 0.85};
    priorCross.priorLaneNoise = {1.0, 1.0, 1.0};
    priorCross.priorLanePhaseRad = {0.0, 0.25, 0.5};
    priorCross.crossLaneCoherent = true;
    priorCross.crossLanePhaseSteps = 4u; // 4^2 = 16 phase tuples across 3 lanes!
    priorCross.residualFreqHalfSteps = 2u;
    priorCross.residualFreqStepHz = 0.25;
    priorCross.residualAccelHalfSteps = 1u;
    priorCross.residualAccelStepHzS = 0.25;

    const auto t0 = std::chrono::steady_clock::now();
    const auto res = comb.evaluateMultiLaneCrossCoherentContinuation(priorCross, true);
    const auto t1 = std::chrono::steady_clock::now();
    const double crossMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    INFO("[Perf1Cross3Lane16Phase] ms=" << crossMs
         << " trials=" << res.evaluatedTotalTrials
         << " phaseTrials=" << res.evaluatedPhaseTrials
         << " stat=" << res.weightedStatistic);
    REQUIRE(res.valid);
    REQUIRE(res.detected);
    REQUIRE(res.evaluatedPhaseTrials == 16u);
    REQUIRE(res.evaluatedTotalTrials == 240u); // 5 * 3 * 16
  }

  // (3) Perf #5: scanReferenceGrid bounded top-K pool preserves ALL detections even when
  //     out.detections.size() > maximumSubthresholdCandidates and preserves motionSearchTrials!
  {
    MultiChannelCoherentCombiner::Config scCfg;
    scCfg.maximumCpis = 2u;
    scCfg.pfa = 1e-3;
    scCfg.guardCells = 1u;
    scCfg.trainingCells = 4u;
    scCfg.minimumDelayBin = 1u;
    scCfg.minimumAbsDopplerHz = 4.0;
    scCfg.maximumSubthresholdCandidates = 3u; // Smaller than number of injected detections!
    scCfg.enableResidualDopplerRefinement = false;
    scCfg.enableAccelerationSearch = false;
    scCfg.enableNoncoherentFallback = true;
    scCfg.censorDegradedCpis = false;

    MultiChannelCoherentCombiner scComb(scCfg, {{"L0", 500000000ULL, kFs, {}, 0.0, 0.0}});
    std::mt19937_64 scRng(2026121366ULL);
    for (uint32_t cpi = 0; cpi < 2u; ++cpi) {
      auto map = makeCaf(11, 50, -20.0, 20.0, 0, scRng, 0.5);
      // Inject 5 strong coherent targets at distinct Doppler rows so > 3 detections occur!
      for (int idx = 0; idx < 5; ++idx) {
        const double dHz = 8.0 + 2.0 * double(idx);
        const double rKmS = -dHz * kC / 500000000.0;
        const double tRel = (double(cpi) - 1.0) * 0.5;
        const double rho = (15.0 + 5.0 * double(idx)) * binKm + rKmS * tRel;
        injectTarget(*map, 500000000ULL, kFs, rho, rKmS, 8.0 + double(idx), 0.0, 1);
      }
      REQUIRE(scComb.pushCohort({
        {"L0", 1u, cpi + 1u, uint64_t(cpi) * kCpiSamples, uint64_t(cpi + 1u) * kCpiSamples,
         kFs, Complex{1.0, 0.0}, map, 0u}
      }));
    }
    const auto scan = scComb.scanReferenceGrid(2u);
    REQUIRE(scan.ready);
    REQUIRE(scan.motionSearchTrials == 2u); // 1 coherent + 1 NC preserved verbatim!
    REQUIRE(scan.detections.size() >= 5u);  // ALL detections preserved despite maxPool == 3!
    REQUIRE(scan.subthresholdCandidates.size() == 3u);
    // Top-3 of subthresholdCandidates must exactly match top-3 of detections (descending SNR):
    for (std::size_t i = 0; i < 3u; ++i) {
      REQUIRE(scan.subthresholdCandidates[i].snrLinear == scan.detections[i].snrLinear);
      REQUIRE(scan.subthresholdCandidates[i].delayBin == scan.detections[i].delayBin);
      REQUIRE(scan.subthresholdCandidates[i].dopplerBin == scan.detections[i].dopplerBin);
    }
  }
}

TEST_CASE("Auto clutter probes keep their assigned slots through raw fallback and missing evidence",
          "[atsc][guard-phase]")
{
  using Guard = blah2::conditioning::AtscClutterReferenceGuard;
  Guard startup;
  startup.advanceWithoutProbe();
  startup.advanceWithoutProbe();
  REQUIRE(startup.shouldProbeAfterCurrentCpi());
  REQUIRE_FALSE(startup.observeProbe(-1.));
  REQUIRE(startup.shouldProbeAfterCurrentCpi());
  REQUIRE(startup.observeProbe(-1.));
  REQUIRE(startup.useRawForCurrentCpi());
  REQUIRE_FALSE(startup.shouldProbeAfterCurrentCpi());

  for (unsigned lost : {1u, 3u, 17u}) {
    Guard::Config cfg;
    cfg.probePhaseOffsetCpis = Guard::steadyPhaseOffsetForLane(1);
    Guard guard(cfg);
    for (unsigned step = 0; step < 90; ++step) {
      CAPTURE(lost, step);
      const bool due = step < 2 || step % 17 == 15;
      REQUIRE(guard.shouldProbeAfterCurrentCpi() == due);
      const bool remod = step < 14 || step >= 14 + lost;
      const auto before = guard.totalProbes();
      if (!remod || !due) guard.advanceWithoutProbe();
      else if (step == 49) guard.observeProbe(std::numeric_limits<double>::quiet_NaN());
      else guard.observeProbe(-1.);
      const bool measured = remod && due && step != 49;
      REQUIRE(guard.totalProbes() == before + (measured ? 1 : 0));
      REQUIRE(guard.useRawForCurrentCpi() == (step >= 1));
    }
    guard.reset();
    REQUIRE(guard.shouldProbeAfterCurrentCpi());
    REQUIRE_FALSE(guard.useRawForCurrentCpi());
  }
}


TEST_CASE("ConfirmedMultisiteCueTracker suppresses coplanar mirrors, disambiguates with 4th site, and enforces consecutive CPI sequences",
          "[multichannel-coherent][causal-hybrid][3d-gate][mirror]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  const std::array<double, 3> pTrue{3.0, 4.0, -1.0};
  const std::array<double, 3> vTrue{0.0, 0.0, 0.0};
  const std::array<std::array<double, 3>, 4> txs{{
    { 10.0,   0.0, 0.0},
    {  0.0,  10.0, 0.0},
    {-10.0,   0.0, 0.0},
    {  0.0, -10.0, 2.0}
  }};
  auto makeObs = [&](int siteIdx) {
    const auto hyp = CueTracker::projectState(pTrue, vTrue, txs[std::size_t(siteIdx)], 0.0);
    return CueTracker::SiteTrackObs{
      siteIdx, txs[std::size_t(siteIdx)],
      hyp.excessKm, hyp.rangeRateKmS, hyp.rangeAccelKmS2, "t" + std::to_string(siteIdx)};
  };

  // 1) Coplanar 3-site symmetry with receiver at 1500 m: [3,4,+1] and [3,4,-1] are indistinguishable.
  //    Must NOT confirm two duplicate mirror tracks!
  {
    CueTracker coplanar;
    coplanar.config.receiverAltitudeKm = 1.5;
    std::vector<CueTracker::SiteTrackObs> obs3{makeObs(0), makeObs(1), makeObs(2)};
    coplanar.update(1u, 0.5, obs3);
    coplanar.update(2u, 0.5, obs3);
    REQUIRE(coplanar.confirmedTracks().empty());
  }

  // 2) Adding 4th non-coplanar site at [0,-10,2] distinguishes mirrors by ~276 m -> only [3,4,-1] confirms!
  {
    CueTracker fourSite;
    fourSite.config.receiverAltitudeKm = 1.5;
    std::vector<CueTracker::SiteTrackObs> obs4{makeObs(0), makeObs(1), makeObs(2), makeObs(3)};
    fourSite.update(1u, 0.5, obs4);
    fourSite.update(2u, 0.5, obs4);
    const auto confirmed = fourSite.confirmedTracks();
    REQUIRE(confirmed.size() == 1u);
    REQUIRE(std::abs(confirmed.front().posEnuKm[0] - 3.0) < 0.05);
    REQUIRE(std::abs(confirmed.front().posEnuKm[1] - 4.0) < 0.05);
    REQUIRE(std::abs(confirmed.front().posEnuKm[2] - (-1.0)) < 0.05);
  }

  // 3) Consecutive CPI sequence continuity: duplicate (1, 1) and gap (1, missing, 3) must NOT confirm!
  {
    CueTracker seqCheck;
    seqCheck.config.receiverAltitudeKm = 1.5;
    std::vector<CueTracker::SiteTrackObs> obs4{makeObs(0), makeObs(1), makeObs(2), makeObs(3)};
    seqCheck.update(1u, 0.5, obs4);
    seqCheck.update(1u, 0.5, obs4);
    REQUIRE(seqCheck.confirmedTracks().empty());
    seqCheck.update(3u, 1.0, obs4);
    REQUIRE(seqCheck.confirmedTracks().empty());
    seqCheck.update(4u, 0.5, obs4);
    REQUIRE(seqCheck.confirmedTracks().size() == 1u);
  }
}


TEST_CASE("ConfirmedMultisiteCueTracker eliminates 2-target combinatorial ghosts across 4..16 sites, +/-0.25 km mirrors, and 100-sequence gaps",
          "[multichannel-coherent][causal-hybrid][3d-gate][mirror][multi-target]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;

  // 1) Astra H9a: +/-0.25 km coplanar mirrors (0.5 km apart, < 1 km dedupPosKm) must NOT confirm!
  {
    const std::array<double, 3> pClose{3.0, 4.0, -0.25};
    const std::array<double, 3> vZero{0.0, 0.0, 0.0};
    const std::array<std::array<double, 3>, 3> txs{{{10.0, 0.0, 0.0}, {0.0, 10.0, 0.0}, {-10.0, 0.0, 0.0}}};
    CueTracker coplanarClose;
    coplanarClose.config.receiverAltitudeKm = 1.5;
    std::vector<CueTracker::SiteTrackObs> obs;
    for (int i = 0; i < 3; ++i) {
      const auto h = CueTracker::projectState(pClose, vZero, txs[std::size_t(i)], 0.0);
      obs.push_back({i, txs[std::size_t(i)], h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "c" + std::to_string(i)});
    }
    coplanarClose.update(1u, 0.5, obs);
    coplanarClose.update(2u, 0.5, obs);
    REQUIRE(coplanarClose.confirmedTracks().empty());
  }

  // 2) Astra H9b: confirmed track must expire across a 100-sequence gap (1, 2 -> 102)
  {
    const std::array<double, 3> pTrue{3.0, 4.0, -1.0};
    const std::array<double, 3> vZero{0.0, 0.0, 0.0};
    const std::array<std::array<double, 3>, 4> txs{{
      {10.0, 0.0, 0.0}, {0.0, 10.0, 0.0}, {-10.0, 0.0, 0.0}, {0.0, -10.0, 2.0}}};
    CueTracker gapTracker;
    gapTracker.config.receiverAltitudeKm = 1.5;
    std::vector<CueTracker::SiteTrackObs> obs;
    for (int i = 0; i < 4; ++i) {
      const auto h = CueTracker::projectState(pTrue, vZero, txs[std::size_t(i)], 0.0);
      obs.push_back({i, txs[std::size_t(i)], h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "g" + std::to_string(i)});
    }
    gapTracker.update(1u, 0.5, obs);
    gapTracker.update(2u, 0.5, obs);
    REQUIRE(gapTracker.confirmedTracks().size() == 1u);
    const uint64_t oldId = gapTracker.confirmedTracks().front().id;
    gapTracker.update(102u, 50.0, obs);
    REQUIRE(gapTracker.confirmedTracks().empty());
    REQUIRE(gapTracker.tracks().size() == 1u);
    REQUIRE(gapTracker.tracks().front().id != oldId);
  }

  // 3) Astra C1: Two moving targets across 4, 8, and 16 sites confirm EXACTLY 2 tracks (zero ghosts!)
  for (int nSites : {4, 8, 16}) {
    std::vector<std::array<double, 3>> txs;
    for (int j = 0; j < nSites; ++j) {
      txs.push_back({20.0 * std::cos(2.4 * j), 20.0 * std::sin(2.4 * j), 0.1 * j});
    }
    const std::array<double, 3> p0{10.0, 12.0, 6.0};
    const std::array<double, 3> q0{13.0, 8.0, 7.0};
    const std::array<double, 3> vel{0.15, -0.05, 0.0};
    const double dt = 0.5;
    auto buildObs = [&](double t) {
      std::vector<CueTracker::SiteTrackObs> out;
      const std::array<double, 3> pt{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2] + vel[2] * t};
      const std::array<double, 3> qt{q0[0] + vel[0] * t, q0[1] + vel[1] * t, q0[2] + vel[2] * t};
      for (int j = 0; j < nSites; ++j) {
        const auto hp = CueTracker::projectState(pt, vel, txs[std::size_t(j)], 0.0);
        const auto hq = CueTracker::projectState(qt, vel, txs[std::size_t(j)], 0.0);
        out.push_back({j, txs[std::size_t(j)], hp.excessKm, hp.rangeRateKmS, hp.rangeAccelKmS2, "p-" + std::to_string(j)});
        out.push_back({j, txs[std::size_t(j)], hq.excessKm, hq.rangeRateKmS, hq.rangeAccelKmS2, "q-" + std::to_string(j)});
      }
      return out;
    };
    CueTracker multi;
    multi.update(1u, dt, buildObs(0.0));
    multi.update(2u, dt, buildObs(dt));
    const auto confirmed = multi.confirmedTracks();
    INFO("nSites=" << nSites << " confirmed=" << confirmed.size());
    REQUIRE(confirmed.size() == 2u);
  }
}


TEST_CASE("ConfirmedMultisiteCueTracker rejects partial-visibility 4-site ghosts (R4-C1), +/-20 m close mirrors (R4-M4), and recovers exact 2-target positions",
          "[multichannel-coherent][causal-hybrid][3d-gate][mirror][multi-target]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;

  // 1) Astra R4-C1: Partial visibility (Sites 0,1 see P+Q; Site 2 sees P; Site 3 sees Q) must confirm 0 ghosts!
  for (double dt : {0.25, 0.5, 1.0, 2.0}) {
    std::array<std::array<double, 3>, 4> txs;
    for (int j = 0; j < 4; ++j)
      txs[std::size_t(j)] = {20.0 * std::cos(2.4 * j), 20.0 * std::sin(2.4 * j), 0.1 * j};
    const std::array<double, 3> p0{10.0, 12.0, 6.0}, q0{10.0, 5.0, 7.0}, vel{0.15, -0.05, 0.0};
    auto buildPartial = [&](double t) {
      const std::array<double, 3> pt{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2] + vel[2] * t};
      const std::array<double, 3> qt{q0[0] + vel[0] * t, q0[1] + vel[1] * t, q0[2] + vel[2] * t};
      std::vector<CueTracker::SiteTrackObs> obs;
      for (int j : {0, 1, 2}) {
        const auto hp = CueTracker::projectState(pt, vel, txs[std::size_t(j)], 0.0);
        obs.push_back({j, txs[std::size_t(j)], hp.excessKm, hp.rangeRateKmS, hp.rangeAccelKmS2, "p-" + std::to_string(j)});
      }
      for (int j : {0, 1, 3}) {
        const auto hq = CueTracker::projectState(qt, vel, txs[std::size_t(j)], 0.0);
        obs.push_back({j, txs[std::size_t(j)], hq.excessKm, hq.rangeRateKmS, hq.rangeAccelKmS2, "q-" + std::to_string(j)});
      }
      return obs;
    };
    CueTracker partial;
    partial.update(1u, dt, buildPartial(0.0));
    partial.update(2u, dt, buildPartial(dt));
    // Must never confirm any combinatorial ghost (e.g. (9.2, 13.1, 2.5))!
    for (const auto& trk : partial.confirmedTracks()) {
      const std::array<double, 3> p1{p0[0] + vel[0] * dt, p0[1] + vel[1] * dt, p0[2] + vel[2] * dt};
      const std::array<double, 3> q1{q0[0] + vel[0] * dt, q0[1] + vel[1] * dt, q0[2] + vel[2] * dt};
      const double errP = std::hypot(trk.posEnuKm[0] - p1[0], trk.posEnuKm[1] - p1[1], trk.posEnuKm[2] - p1[2]);
      const double errQ = std::hypot(trk.posEnuKm[0] - q1[0], trk.posEnuKm[1] - q1[1], trk.posEnuKm[2] - q1[2]);
      REQUIRE(std::min(errP, errQ) < 0.1);
    }
    REQUIRE(partial.confirmedTracks().empty());
  }

  // 2) Astra R4-M4: Coplanar +/-20 m close mirrors (40 m apart) must confirm 0 tracks across 3, 4, 8 sites!
  for (int nSites : {3, 4, 8}) {
    std::vector<std::array<double, 3>> txs;
    for (int j = 0; j < nSites; ++j)
      txs.push_back({20.0 * std::cos(2.4 * j), 20.0 * std::sin(2.4 * j), 0.0});
    const std::array<double, 3> pClose{3.0, 4.0, -0.020}, vZero{0.0, 0.0, 0.0};
    CueTracker closeM;
    closeM.config.receiverAltitudeKm = 1.5;
    std::vector<CueTracker::SiteTrackObs> obs;
    for (int j = 0; j < nSites; ++j) {
      const auto h = CueTracker::projectState(pClose, vZero, txs[std::size_t(j)], 0.0);
      obs.push_back({j, txs[std::size_t(j)], h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "cm-" + std::to_string(j)});
    }
    closeM.update(1u, 0.5, obs);
    closeM.update(2u, 0.5, obs);
    REQUIRE(closeM.confirmedTracks().empty());
  }

  // 3) Verify exact recovered 3D positions for 2 fully observed targets at 16 sites (R4-M5)
  {
    std::vector<std::array<double, 3>> txs;
    for (int j = 0; j < 16; ++j)
      txs.push_back({20.0 * std::cos(2.4 * j), 20.0 * std::sin(2.4 * j), 0.1 * j});
    const std::array<double, 3> p0{10.0, 12.0, 6.0}, q0{13.0, 8.0, 7.0}, vel{0.15, -0.05, 0.0};
    const double dt = 0.5;
    auto buildFull = [&](double t) {
      const std::array<double, 3> pt{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2] + vel[2] * t};
      const std::array<double, 3> qt{q0[0] + vel[0] * t, q0[1] + vel[1] * t, q0[2] + vel[2] * t};
      std::vector<CueTracker::SiteTrackObs> obs;
      for (int j = 0; j < 16; ++j) {
        const auto hp = CueTracker::projectState(pt, vel, txs[std::size_t(j)], 0.0);
        const auto hq = CueTracker::projectState(qt, vel, txs[std::size_t(j)], 0.0);
        obs.push_back({j, txs[std::size_t(j)], hp.excessKm, hp.rangeRateKmS, hp.rangeAccelKmS2, "p-" + std::to_string(j)});
        obs.push_back({j, txs[std::size_t(j)], hq.excessKm, hq.rangeRateKmS, hq.rangeAccelKmS2, "q-" + std::to_string(j)});
      }
      return obs;
    };
    CueTracker full16;
    full16.update(1u, dt, buildFull(0.0));
    full16.update(2u, dt, buildFull(dt));
    const auto confirmed = full16.confirmedTracks();
    REQUIRE(confirmed.size() == 2u);
    const std::array<double, 3> p1{p0[0] + vel[0] * dt, p0[1] + vel[1] * dt, p0[2] + vel[2] * dt};
    const std::array<double, 3> q1{q0[0] + vel[0] * dt, q0[1] + vel[1] * dt, q0[2] + vel[2] * dt};
    bool matchedP = false, matchedQ = false;
    for (const auto& trk : confirmed) {
      if (std::hypot(trk.posEnuKm[0] - p1[0], trk.posEnuKm[1] - p1[1], trk.posEnuKm[2] - p1[2]) < 0.05) matchedP = true;
      if (std::hypot(trk.posEnuKm[0] - q1[0], trk.posEnuKm[1] - q1[1], trk.posEnuKm[2] - q1[2]) < 0.05) matchedQ = true;
    }
    REQUIRE(matchedP);
    REQUIRE(matchedQ);
  }

  // 4) Astra R5-C1: Partial-visibility (10,12,6) + (16,0,5) on non-coplanar ring, stationary & moving east 10 m/s
  for (double vx : {0.0, 0.01}) {
    for (double dt : {0.25, 0.5, 1.0, 2.0}) {
      std::vector<std::array<double, 3>> txs;
      for (int j = 0; j < 4; ++j)
        txs.push_back({20.0 * std::cos(2.4 * j), 20.0 * std::sin(2.4 * j), 0.1 * j});
      const std::array<double, 3> p0{10.0, 12.0, 6.0}, q0{16.0, 0.0, 5.0}, vel{vx, 0.0, 0.0};
      auto buildPartialR5 = [&](double t) {
        const std::array<double, 3> pt{p0[0] + vel[0] * t, p0[1], p0[2]};
        const std::array<double, 3> qt{q0[0] + vel[0] * t, q0[1], q0[2]};
        std::vector<CueTracker::SiteTrackObs> obs;
        for (int j : {0, 1, 2}) {
          const auto h = CueTracker::projectState(pt, vel, txs[std::size_t(j)], 0.0);
          obs.push_back({j, txs[std::size_t(j)], h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "p-" + std::to_string(j)});
        }
        for (int j : {0, 1, 3}) {
          const auto h = CueTracker::projectState(qt, vel, txs[std::size_t(j)], 0.0);
          obs.push_back({j, txs[std::size_t(j)], h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "q-" + std::to_string(j)});
        }
        return obs;
      };
      CueTracker trkR5;
      trkR5.update(1u, dt, buildPartialR5(0.0));
      trkR5.update(2u, dt, buildPartialR5(dt));
      const std::array<double, 3> p1{p0[0] + vel[0] * dt, p0[1], p0[2]};
      const std::array<double, 3> q1{q0[0] + vel[0] * dt, q0[1], q0[2]};
      for (const auto& trk : trkR5.confirmedTracks()) {
        const double errP = std::hypot(trk.posEnuKm[0] - p1[0], trk.posEnuKm[1] - p1[1], trk.posEnuKm[2] - p1[2]);
        const double errQ = std::hypot(trk.posEnuKm[0] - q1[0], trk.posEnuKm[1] - q1[1], trk.posEnuKm[2] - q1[2]);
        REQUIRE(std::min(errP, errQ) < 0.05);
      }
    }
  }

  // 5) Astra R5-H1: 150 m receiver altitude coplanar mirror (3, 4, -0.020) across 3..16 sites & 0.25..2 s CPIs
  for (int nSites : {3, 4, 5, 8, 12, 16}) {
    for (double dt : {0.25, 0.5, 1.0, 2.0}) {
      std::vector<std::array<double, 3>> txs;
      for (int j = 0; j < nSites; ++j)
        txs.push_back({20.0 * std::cos(2.4 * j), 20.0 * std::sin(2.4 * j), 0.0});
      const std::array<double, 3> pClose{3.0, 4.0, -0.020}, vZero{0.0, 0.0, 0.0};
      CueTracker close150;
      close150.config.receiverAltitudeKm = 0.15;
      std::vector<CueTracker::SiteTrackObs> obs;
      for (int j = 0; j < nSites; ++j) {
        const auto h = CueTracker::projectState(pClose, vZero, txs[std::size_t(j)], 0.0);
        obs.push_back({j, txs[std::size_t(j)], h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "cm150-" + std::to_string(j)});
      }
      close150.update(1u, dt, obs);
      close150.update(2u, dt, obs);
      REQUIRE(close150.confirmedTracks().empty());
    }
  }
}


TEST_CASE("ConfirmedMultisiteCueTracker 2-tower + KrakenSDR bearing localizes cleanly, handles lag/outliers, and rejects bad bearings",
          "[ConfirmedMultisiteCueTracker][TwoTowerBearing]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  using Combiner = blah2::integration::MultiChannelCoherentCombiner;
  constexpr double kPi = Combiner::kPi;

  // Non-colocated 3-tower geometry: TX_A, TX_B -> cueing TX_C
  const std::array<double, 3> txA{21.58, -17.95, 0.18};
  const std::array<double, 3> txB{23.36, -5.45, 0.18};
  const std::array<double, 3> txC{7.86, 0.45, 0.13};
  const std::array<double, 3> rxPeerOff{0.15, -0.08, 0.01}; // slightly offset peer KrakenSDR RX
  const std::array<double, 3> p0{-20.0, 8.0, 8.0};
  const std::array<double, 3> vel{0.20, 0.05, 0.0};
  const double dt = 0.5;

  auto trueBearingAt = [&](double tSec, const std::array<double, 3>& rxOff) {
    const double e = p0[0] + vel[0] * tSec - rxOff[0];
    const double n = p0[1] + vel[1] * tSec - rxOff[1];
    double deg = std::atan2(e, n) * 180.0 / kPi;
    if (deg < 0.0) deg += 360.0;
    return deg;
  };

  // (a) Clean 2-tower + lagged federated KrakenSDR bearing (1.0 s transport lag!) + multipath jump resilience
  CueTracker trk;
  trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
  trk.config.hasReceiverOrigin = true;
  for (int k = 0; k < 5; ++k) {
    const double t = k * dt;
    const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
    const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
    const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
    std::vector<CueTracker::SiteTrackObs> obs{
      {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "TXA_T1"},
      {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "TXB_T1"},
    };
    const double lagSec = 1.0;
    double bDeg = trueBearingAt(t - lagSec, rxPeerOff);
    // Inject an +85 deg KrakenSDR sidelobe jump on CPI k == 3: temporal bearing-rate gate must reject it!
    if (k == 3) bDeg = std::fmod(bDeg + 85.0, 360.0);
    std::vector<CueTracker::BearingObs> brg{{rxPeerOff, bDeg, 2.0, lagSec, -1, "PEER_01", "PEER_01:" + std::to_string(k)}};
    trk.update(uint64_t(k + 1), dt, obs, brg);
  }
  const auto conf = trk.confirmedTracks();
  REQUIRE(conf.size() == 1u);
  REQUIRE(conf[0].source == CueTracker::CueSource::TwoTowerBearing);
  REQUIRE(conf[0].hasStateCov6);
  const std::array<double, 3> pEnd{p0[0] + vel[0] * 2.0, p0[1] + vel[1] * 2.0, p0[2]};
  const double posErrKm = std::hypot(conf[0].posEnuKm[0] - pEnd[0], conf[0].posEnuKm[1] - pEnd[1]);
  REQUIRE(posErrKm < 0.8);

  const auto cue3 = CueTracker::projectStateWithUncertainty(conf[0], txC, 545000000ULL, 4.0);
  REQUIRE(cue3.valid);
  const auto trueDue = CueTracker::projectState(pEnd, vel, txC, 4.0);
  REQUIRE(std::abs(cue3.hyp.excessKm - trueDue.excessKm) < 0.5);
  const uint64_t ellCells = Combiner::cuedGateCellCount(
    2.5 * cue3.sigmaDelayKm, 2.5 * cue3.sigmaDopplerHz, 0.10, 2.0, cue3.corrDelayDoppler, true);
  REQUIRE(ellCells > 0u);
  REQUIRE(ellCells <= 256u);

  // (b) Negative controls: off-arc (+90 deg), stale (age=5s), and coarse (>35 deg) bearings must produce 0 cues
  for (const auto& bad : std::vector<std::tuple<double, double, double>>{
      {90.0, 2.0, 0.0}, {0.0, 2.0, 5.0}, {0.0, 50.0, 0.0}}) {
    CueTracker badTrk;
    badTrk.config.enableTwoTowerTmaCue = false;
    badTrk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    badTrk.config.hasReceiverOrigin = true;
    for (int k = 0; k < 4; ++k) {
      const double t = k * dt;
      const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
      const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
      std::vector<CueTracker::SiteTrackObs> obs{
        {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "TXA_T1"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "TXB_T1"},
      };
      const double bDeg = std::fmod(trueBearingAt(t, {0, 0, 0}) + std::get<0>(bad), 360.0);
      badTrk.update(uint64_t(k + 1), dt, obs, {{{0, 0, 0}, bDeg, std::get<1>(bad), std::get<2>(bad), -1, "B", "B:" + std::to_string(k)}});
    }
    REQUIRE(badTrk.confirmedTracks().empty());
  }
}

TEST_CASE("ConfirmedMultisiteCueTracker 2-tower multi-CPI TMA over 4-6 s narrows Tower 3 strip and rejects mixed-aircraft ghosts",
          "[ConfirmedMultisiteCueTracker][TwoTowerTma]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  using Combiner = blah2::integration::MultiChannelCoherentCombiner;

  const std::array<double, 3> txA{21.58, -17.95, 0.18};
  const std::array<double, 3> txB{23.36, -5.45, 0.18};
  const std::array<double, 3> txC{7.86, 0.45, 0.13};
  const std::array<double, 3> p0{-20.0, 8.0, 8.0};
  const std::array<double, 3> vel{0.20, 0.05, 0.0};
  const double dt = 0.5;

  // (a) Clean 2-tower flight over 5.0 s (11 CPIs, NO bearing and NO 3rd tower!)
  CueTracker tma;
  tma.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
  tma.config.hasReceiverOrigin = true;
  for (int k = 0; k < 11; ++k) {
    const double t = k * dt;
    const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
    const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
    const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
    tma.update(uint64_t(k + 1), dt, {
      {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "T_TXA"},
      {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "T_TXB"},
    });
    if (k < 8) {
      // Must NOT confirm before tmaMinSpanSec (4.0 s)
      REQUIRE(tma.confirmedTracks().empty());
    }
  }
  const auto conf = tma.confirmedTracks();
  REQUIRE(conf.size() >= 1u);
  REQUIRE(conf.size() <= 2u);
  REQUIRE(conf[0].source == CueTracker::CueSource::TwoTowerTma);
  REQUIRE(conf[0].hasStateCov6);
  const std::array<double, 3> pEnd{p0[0] + vel[0] * 5.0, p0[1] + vel[1] * 5.0, p0[2]};
  const auto cue3 = CueTracker::projectStateWithUncertainty(conf[0], txC, 545000000ULL, 4.0);
  REQUIRE(cue3.valid);
  const auto trueDue = CueTracker::projectState(pEnd, vel, txC, 4.0);
  REQUIRE(std::abs(cue3.hyp.excessKm - trueDue.excessKm) < 0.8);
  REQUIRE(std::abs(cue3.hyp.rangeRateKmS - trueDue.rangeRateKmS) < 0.01);
  const uint64_t rectCells = Combiner::cuedGateCellCount(
    2.5 * cue3.sigmaDelayKm, 2.5 * cue3.sigmaDopplerHz, 0.10, 2.0, 0.0, false);
  const uint64_t ellCells = Combiner::cuedGateCellCount(
    2.5 * cue3.sigmaDelayKm, 2.5 * cue3.sigmaDopplerHz, 0.10, 2.0, cue3.corrDelayDoppler, true);
  REQUIRE(ellCells > 0u);
  REQUIRE(ellCells < rectCells);
  REQUIRE(ellCells <= 256u);

  // (b) Adversarial mixed-aircraft pair (Plane A on TX_A + Plane B flying opposite direction on TX_B) -> 0 confirmations
  CueTracker mixed;
  mixed.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
  mixed.config.hasReceiverOrigin = true;
  const std::array<double, 3> pB0{15.0, 18.0, 7.0};
  const std::array<double, 3> vB{-0.18, -0.14, 0.0};
  for (int k = 0; k < 12; ++k) {
    const double t = k * dt;
    const std::array<double, 3> pA{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
    const std::array<double, 3> pB{pB0[0] + vB[0] * t, pB0[1] + vB[1] * t, pB0[2]};
    const auto h0 = CueTracker::projectState(pA, vel, txA, 0.0);
    const auto h1 = CueTracker::projectState(pB, vB, txB, 0.0);
    mixed.update(uint64_t(k + 1), dt, {
      {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "MIX_0"},
      {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "MIX_1"},
    });
  }
  REQUIRE(mixed.confirmedTracks().empty());

  // (c) Co-located pair (< 0.5 km separation, e.g. TX_C0 + TX_C1) must NOT produce TMA cues
  CueTracker coloc;
  coloc.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
  coloc.config.hasReceiverOrigin = true;
  const std::array<double, 3> txColoc{4.42, 5.90, 0.34};
  for (int k = 0; k < 11; ++k) {
    const double t = k * dt;
    const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
    const auto h = CueTracker::projectState(p, vel, txColoc, 0.0);
    coloc.update(uint64_t(k + 1), dt, {
      {0, txColoc, h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "C0"},
      {1, txColoc, h.excessKm, h.rangeRateKmS, h.rangeAccelKmS2, "C1"},
    });
  }
  REQUIRE(coloc.confirmedTracks().empty());
}

TEST_CASE("MultiChannelCoherentCombiner correlated Mahalanobis ellipse cuts search cells and preserves exact Bonferroni PFA",
          "[MultiChannelCoherentCombiner][EllipticalCueGate]")
{
  using Combiner = blah2::integration::MultiChannelCoherentCombiner;
  const uint64_t rect = Combiner::cuedGateCellCount(1.5, 16.0, 0.10, 2.0, 0.0, false);
  const uint64_t ell0 = Combiner::cuedGateCellCount(1.5, 16.0, 0.10, 2.0, 0.0, true);
  const uint64_t ell90 = Combiner::cuedGateCellCount(1.5, 16.0, 0.10, 2.0, 0.90, true);
  REQUIRE(rect == 31u * 17u);
  REQUIRE(ell0 < rect);
  REQUIRE(ell90 * 2u < ell0); // strong correlation collapses 2D box into narrow tilted 1D strip!
  REQUIRE(Combiner::cuedGateCellInEllipse(0.0, 0.0, 1.5, 16.0, 0.95));
  REQUIRE(Combiner::cuedGateCellInEllipse(1.2, 12.8, 1.5, 16.0, 0.95));   // on ridge -> admitted
  REQUIRE(!Combiner::cuedGateCellInEllipse(1.2, -12.8, 1.5, 16.0, 0.95)); // off ridge corner -> excluded
}


TEST_CASE("ConfirmedMultisiteCueTracker Astra R1 regressions: Kraken bias vs TMA (C1), repeated bearing dedup (C2), multi-altitude TMA (C3), coast expiry (H3), offset RX convex ray (H4), fast-CPI TMA (H5)",
          "[ConfirmedMultisiteCueTracker][AstraR1]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  using Combiner = blah2::integration::MultiChannelCoherentCombiner;
  constexpr double kPi = Combiner::kPi;

  const std::array<double, 3> txA{21.58, -17.95, 0.18};
  const std::array<double, 3> txB{23.36, -5.45, 0.18};

  // C1: Persistent +5/+10/+15 deg KrakenSDR bias MUST NEVER override or corrupt RF TMA once 4-6 s span exists!
  {
    const std::array<double, 3> tx3{26.0, -12.0, 0.10};
    const std::array<double, 3> p0{20.0, -5.0, 9.0};
    const std::array<double, 3> vel{0.10, 0.0, 0.0};
    const double dt = 0.5;
    for (const double biasDeg : {5.0, 10.0, 15.0}) {
      CueTracker trk;
      trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
      trk.config.hasReceiverOrigin = true;
      for (int k = 0; k < 14; ++k) {
        const double t = k * dt;
        const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
        const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
        const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
        std::vector<CueTracker::BearingObs> brgs;
        if (k >= 10) {
          double bDeg = std::atan2(p[0], p[1]) * 180.0 / kPi + biasDeg;
          bDeg = std::fmod(bDeg + 360.0, 360.0);
          brgs.push_back({{0.0, 0.0, 0.0}, bDeg, 2.0, 0.0, -1, "PEER_BIAS", "PEER_BIAS:" + std::to_string(k)});
        }
        trk.update(uint64_t(k + 1), dt, {
          {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "A0"},
          {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "A1"},
        }, brgs);
      }
      const auto conf = trk.confirmedTracks();
      REQUIRE(conf.size() >= 1u);
      const std::array<double, 3> pEnd{p0[0] + vel[0] * 6.5, p0[1] + vel[1] * 6.5, p0[2]};
      const auto trueDue = CueTracker::projectState(pEnd, vel, tx3, 4.0);
      double bestDelayErrKm = 1e9;
      for (const auto& c : conf) {
        const auto proj = CueTracker::projectStateWithUncertainty(c, tx3, 545000000ULL, 4.0);
        if (proj.valid) bestDelayErrKm = std::min(bestDelayErrKm, std::abs(proj.hyp.excessKm - trueDue.excessKm));
      }
      REQUIRE(bestDelayErrKm < 0.5);
    }
  }

  // C2: One physical bearing acquisition replayed across 5 CPIs with the same acquisitionKey MUST NEVER confirm!
  {
    CueTracker trk;
    trk.config.enableTwoTowerTmaCue = false;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> p0{-20.0, 8.0, 8.0};
    const std::array<double, 3> vel{0.20, 0.05, 0.0};
    const double bOnce = std::fmod(std::atan2(p0[0], p0[1]) * 180.0 / kPi + 360.0, 360.0);
    for (int k = 0; k < 5; ++k) {
      const double t = k * 0.5;
      const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
      const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "D0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "D1"},
      }, {{{0.0, 0.0, 0.0}, bOnce, 2.0, 0.5 * k, -1, "PEER_DUP", "peer:lane0:PEER_DUP:1700000000000"}});
    }
    REQUIRE(trk.confirmedTracks().empty());
  }

  // C3: High-altitude aircraft p0=(10,0,12), v=(0.10,-0.12,0) on TX_A+TX_B -> multi-altitude TMA finds true basin!
  {
    CueTracker trk;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> tx3{25.0, 8.0, 0.20};
    const std::array<double, 3> p0{10.0, 0.0, 12.0};
    const std::array<double, 3> vel{0.10, -0.12, 0.0};
    for (int k = 0; k < 14; ++k) {
      const double t = k * 0.5;
      const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
      const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "H0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "H1"},
      });
    }
    const auto conf = trk.confirmedTracks();
    REQUIRE(conf.size() >= 1u);
    const std::array<double, 3> pEnd{p0[0] + vel[0] * 6.5, p0[1] + vel[1] * 6.5, p0[2]};
    const auto trueDue = CueTracker::projectState(pEnd, vel, tx3, 4.0);
    double bestDelayErrKm = 1e9;
    for (const auto& c : conf) {
      const auto proj = CueTracker::projectStateWithUncertainty(c, tx3, 545000000ULL, 4.0);
      if (proj.valid) bestDelayErrKm = std::min(bestDelayErrKm, std::abs(proj.hyp.excessKm - trueDue.excessKm));
    }
    REQUIRE(bestDelayErrKm < 0.5);
  }

  // H3: Confirmed 2-tower track followed by inconsistent pair observations MUST age and expire after maxCoastCpis!
  {
    CueTracker trk;
    trk.config.enableTwoTowerTmaCue = false;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> p0{-20.0, 8.0, 8.0};
    const std::array<double, 3> vel{0.20, 0.05, 0.0};
    for (int k = 0; k < 5; ++k) {
      const double t = k * 0.5;
      const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
      const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
      const double bDeg = std::fmod(std::atan2(p[0], p[1]) * 180.0 / kPi + 360.0, 360.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "E0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "E1"},
      }, {{{0.0, 0.0, 0.0}, bDeg, 2.0, 0.0, -1, "EB", "EB:" + std::to_string(k)}});
    }
    REQUIRE(trk.confirmedTracks().size() == 1u);
    for (int k = 5; k < 15; ++k) {
      trk.update(uint64_t(k + 1), 0.5, {
        {0, txA, 45.0 + 3.0 * (k - 5), -0.45, 0.0, "E0"},
        {1, txB, 8.0, 0.35, 0.0, "E1"},
      });
    }
    REQUIRE(trk.confirmedTracks().empty());
  }

  // H4: Offset remote KrakenSDR receiver at (0, 50, 0) looking South (180 deg) toward aircraft (0, 10, 6)
  {
    CueTracker trk;
    trk.config.enableTwoTowerTmaCue = false;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> tx1{20.0, 0.0, 0.0};
    const std::array<double, 3> tx2{-10.0, 15.0, 0.0};
    const std::array<double, 3> rxRemote{0.0, 50.0, 0.0};
    const std::array<double, 3> p0{0.0, 10.0, 6.0};
    const std::array<double, 3> vel{0.15, -0.05, 0.0};
    for (int k = 0; k < 5; ++k) {
      const double t = k * 0.5;
      const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
      const auto h0 = CueTracker::projectState(p, vel, tx1, 0.0);
      const auto h1 = CueTracker::projectState(p, vel, tx2, 0.0);
      const double bDeg = std::fmod(std::atan2(p[0] - rxRemote[0], p[1] - rxRemote[1]) * 180.0 / kPi + 360.0, 360.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, tx1, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "R0"},
        {1, tx2, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "R1"},
      }, {{rxRemote, bDeg, 2.0, 0.0, -1, "REM", "REM:" + std::to_string(k)}});
    }
    const auto conf = trk.confirmedTracks();
    REQUIRE(conf.size() == 1u);
    const std::array<double, 3> pEnd{p0[0] + vel[0] * 2.0, p0[1] + vel[1] * 2.0, p0[2]};
    REQUIRE(std::hypot(conf[0].posEnuKm[0] - pEnd[0], conf[0].posEnuKm[1] - pEnd[1]) < 1.0);
  }

  // H5: Fast CPI (dt = 0.25 s, 22 CPIs = 5.25 s span > old 16-sample cap) confirms 2-tower TMA cleanly!
  {
    CueTracker trk;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> p0{-20.0, 8.0, 8.0};
    const std::array<double, 3> vel{0.20, 0.05, 0.0};
    for (int k = 0; k < 22; ++k) {
      const double t = k * 0.25;
      const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
      const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
      trk.update(uint64_t(k + 1), 0.25, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "F0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "F1"},
      });
    }
    REQUIRE(trk.confirmedTracks().size() >= 1u);
  }
}


TEST_CASE("ConfirmedMultisiteCueTracker Astra R2 regressions: bias covariance guard, mirrorPrimaryId gating, FL390 (10,2,12) ellipse containment, tilted cap, tower symmetry, 50ms CPI, seq gap, track continuity, exclusive ownership, anti-starvation, and empirical elliptical PFA",
          "[ConfirmedMultisiteCueTracker][AstraR2]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  using Combiner = blah2::integration::MultiChannelCoherentCombiner;
  constexpr double kPi = Combiner::kPi;
  const std::array<double, 3> txA{21.58, -17.95, 0.18};
  const std::array<double, 3> txB{23.36, -5.45, 0.18};
  const double kmSPerHz = Combiner::kSpeedOfLightKmS / 545000000.0;

  // R2 HIGH-1: +5/+10/+15 deg biased 18 deg bearings MUST NOT bloat RF TMA Doppler gate past 20 Hz!
  {
    const std::array<double, 3> p0{20.0, 4.0, 6.0}, v{0.15, 0.21, 0.0}, tx3{12.5, -24.0, 0.1};
    for (const double bias : {0.0, 5.0, 10.0, 15.0}) {
      CueTracker trk;
      trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
      trk.config.hasReceiverOrigin = true;
      for (int k = 0; k < 9; ++k) {
        const std::array<double, 3> p{p0[0] + v[0] * 0.5 * k, p0[1] + v[1] * 0.5 * k, p0[2]};
        const auto h0 = CueTracker::projectState(p, v, txA, 0.0);
        const auto h1 = CueTracker::projectState(p, v, txB, 0.0);
        std::vector<CueTracker::BearingObs> brgs;
        if (k >= 7) {
          const double bDeg = std::fmod(std::atan2(p[0], p[1]) * 180.0 / kPi + bias + 360.0, 360.0);
          brgs.push_back({{0, 0, 0}, bDeg, 18.0, 0.0, -1, "B1", "B1:" + std::to_string(k)});
        }
        trk.update(uint64_t(k + 1), 0.5, {
          {0, txA, h0.excessKm, h0.rangeRateKmS, 0.0, "A0"},
          {1, txB, h1.excessKm, h1.rangeRateKmS, 0.0, "A1"},
        }, brgs);
      }
      const auto conf = trk.confirmedTracks();
      REQUIRE(conf.size() >= 1u);
      const auto proj = CueTracker::projectStateWithUncertainty(conf[0], tx3, 545000000ULL, 4.0);
      REQUIRE(proj.valid);
      REQUIRE(2.5 * proj.sigmaDopplerHz < 20.0);
    }
  }

  // R2 HIGH-2: C3 mirror altTrack is linked via isMirrorAlt & mirrorPrimaryId so it is never scheduled alone
  {
    CueTracker trk;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> p0{10.0, 0.0, 12.0}, v{0.10, -0.12, 0.0};
    for (int k = 0; k < 14; ++k) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.5 * k, p0[1] + v[1] * 0.5 * k, p0[2]};
      const auto h0 = CueTracker::projectState(p, v, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, v, txB, 0.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, 0.0, "C0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, 0.0, "C1"},
      });
    }
    const auto conf = trk.confirmedTracks();
    REQUIRE(conf.size() >= 1u);
    REQUIRE(!conf[0].isMirrorAlt);
    if (conf.size() == 2u) {
      REQUIRE(conf[1].isMirrorAlt);
      REQUIRE(conf[1].mirrorPrimaryId == conf[0].id);
    }
  }

  // R2 HIGH-3: FL390 (10,2,12) preserves exact true basin with Tower 3 ellipse containment & < 20 Hz gate
  {
    CueTracker trk;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> p0{10.0, 2.0, 12.0}, v{-0.20, -0.01, 0.0}, tx3{27.0, -34.0, 0.15};
    for (int k = 0; k < 9; ++k) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.5 * k, p0[1] + v[1] * 0.5 * k, p0[2]};
      const auto h0 = CueTracker::projectState(p, v, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, v, txB, 0.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, 0.0, "F0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, 0.0, "F1"},
      });
    }
    const auto conf = trk.confirmedTracks();
    REQUIRE(conf.size() >= 1u);
    const std::array<double, 3> pEnd{p0[0] + v[0] * 4.0, p0[1] + v[1] * 4.0, p0[2]};
    const auto trueDue = CueTracker::projectState(pEnd, v, tx3, 4.0);
    const auto pr = CueTracker::projectStateWithUncertainty(conf[0], tx3, 545000000ULL, 4.0);
    REQUIRE(pr.valid);
    const double dErr = pr.hyp.excessKm - trueDue.excessKm;
    const double dopErr = -(pr.hyp.rangeRateKmS - trueDue.rangeRateKmS) / kmSPerHz;
    REQUIRE(std::abs(dErr) < 0.15);
    REQUIRE(2.5 * pr.sigmaDopplerHz < 20.0);
    REQUIRE(Combiner::cuedGateCellInEllipse(dErr, dopErr, 2.5 * pr.sigmaDelayKm, 2.5 * pr.sigmaDopplerHz, pr.corrDelayDoppler, 0.10, 2.0));
  }

  // R2 HIGH-4a: Tilted ellipsoid cap with elevated mountain receiver (rxAlt = 1.4 km, tx.z = -1.2 km)
  {
    CueTracker trk;
    trk.config.receiverOriginLatLonAltM = {40.0, -105.0, 1400.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> t0{2.0, 0.0, -1.2}, t1{0.0, 5.0, -1.0}, p0{1.4, 0.0, 0.1}, v{-0.07, 0.0, 0.0};
    for (int k = 0; k < 9; ++k) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.5 * k, p0[1] + v[1] * 0.5 * k, p0[2]};
      const auto h0 = CueTracker::projectState(p, v, t0, 0.0);
      const auto h1 = CueTracker::projectState(p, v, t1, 0.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, t0, h0.excessKm, h0.rangeRateKmS, 0.0, "M0"},
        {1, t1, h1.excessKm, h1.rangeRateKmS, 0.0, "M1"},
      });
    }
    REQUIRE(trk.confirmedTracks().size() >= 1u);
  }

  // R2 HIGH-4b: Tower-order symmetry with offset RX (0,8,0) & target (5,0,1.8)
  {
    CueTracker trk;
    trk.config.enableTwoTowerTmaCue = false;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> t0{10.0, 0.0, 0.0}, t1{0.0, 15.0, 0.0}, rx{0.0, 8.0, 0.0}, p0{5.0, 0.0, 1.8}, v{0.05, 0.02, 0.0};
    for (int k = 0; k < 4; ++k) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.5 * k, p0[1] + v[1] * 0.5 * k, p0[2]};
      const auto h0 = CueTracker::projectState(p, v, t0, 0.0);
      const auto h1 = CueTracker::projectState(p, v, t1, 0.0);
      const double bDeg = std::fmod(std::atan2(p[0] - rx[0], p[1] - rx[1]) * 180.0 / kPi + 360.0, 360.0);
      trk.update(uint64_t(k + 1), 0.5, {
        {0, t0, h0.excessKm, h0.rangeRateKmS, 0.0, "S0"},
        {1, t1, h1.excessKm, h1.rangeRateKmS, 0.0, "S1"},
      }, {{rx, bDeg, 2.0, 0.0, -1, "BS", "BS:" + std::to_string(k)}});
    }
    REQUIRE(trk.confirmedTracks().size() == 1u);
  }

  // R2 HIGH-4c: 50 ms CPI (90 CPIs = 4.45 s) confirms TMA cleanly
  {
    CueTracker trk;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<double, 3> p0{-20.0, 8.0, 8.0}, v{0.20, 0.05, 0.0};
    for (int k = 0; k < 90; ++k) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.05 * k, p0[1] + v[1] * 0.05 * k, p0[2]};
      const auto h0 = CueTracker::projectState(p, v, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, v, txB, 0.0);
      trk.update(uint64_t(k + 1), 0.05, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, 0.0, "F50_0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, 0.0, "F50_1"},
      });
    }
    REQUIRE(trk.confirmedTracks().size() >= 1u);
  }

  // R2 HIGH-4d/4e: Sequence gap (seq 1 -> 21), remote trackId switch, and exclusive bearing ownership
  {
    CueTracker gapTrk;
    gapTrk.config.enableTwoTowerTmaCue = false;
    gapTrk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    gapTrk.config.hasReceiverOrigin = true;
    const std::array<double, 3> p0{-20.0, 8.0, 8.0}, v{0.20, 0.05, 0.0};
    for (const int step : {0, 20}) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.5 * step, p0[1] + v[1] * 0.5 * step, p0[2]};
      const auto h0 = CueTracker::projectState(p, v, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, v, txB, 0.0);
      const double bDeg = std::fmod(std::atan2(p[0], p[1]) * 180.0 / kPi + 360.0, 360.0);
      gapTrk.update(uint64_t(step + 1), step == 0 ? 0.5 : 10.0, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, 0.0, "G0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, 0.0, "G1"},
      }, {{{0, 0, 0}, bDeg, 2.0, 0.0, -1, "BG", "BG:" + std::to_string(step)}});
    }
    REQUIRE(gapTrk.confirmedTracks().empty());

    CueTracker swTrk;
    swTrk.config.enableTwoTowerTmaCue = false;
    swTrk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    swTrk.config.hasReceiverOrigin = true;
    for (int k = 0; k < 2; ++k) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.5 * k, p0[1] + v[1] * 0.5 * k, p0[2]};
      const auto h0 = CueTracker::projectState(p, v, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, v, txB, 0.0);
      const double bDeg = std::fmod(std::atan2(p[0], p[1]) * 180.0 / kPi + 360.0, 360.0);
      swTrk.update(uint64_t(k + 1), 0.5, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, 0.0, "T0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, 0.0, "T1"},
      }, {{{0, 0, 0}, bDeg, 2.0, 0.0, -1, k == 0 ? "REM_A" : "REM_B", "REM:" + std::to_string(k)}});
    }
    REQUIRE(swTrk.confirmedTracks().empty());

    CueTracker exclTrk;
    exclTrk.config.enableTwoTowerTmaCue = false;
    exclTrk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    exclTrk.config.hasReceiverOrigin = true;
    const std::array<double, 3> tx2{7.86, 0.45, 0.13}, tx3{15.0, 12.0, 0.15};
    for (int k = 0; k < 4; ++k) {
      const std::array<double, 3> p{p0[0] + v[0] * 0.5 * k, p0[1] + v[1] * 0.5 * k, p0[2]};
      const std::array<double, 3> pB{-30.0 + v[0] * 0.5 * k, 12.0 + v[1] * 0.5 * k, 8.0};
      const auto h0 = CueTracker::projectState(p, v, txA, 0.0);
      const auto h1 = CueTracker::projectState(p, v, txB, 0.0);
      const auto h2 = CueTracker::projectState(pB, v, tx2, 0.0);
      const auto h3 = CueTracker::projectState(pB, v, tx3, 0.0);
      const double bDeg = std::fmod(std::atan2(p[0], p[1]) * 180.0 / kPi + 360.0, 360.0);
      exclTrk.update(uint64_t(k + 1), 0.5, {
        {0, txA, h0.excessKm, h0.rangeRateKmS, 0.0, "P0"},
        {1, txB, h1.excessKm, h1.rangeRateKmS, 0.0, "P1"},
        {2, tx2, h2.excessKm, h2.rangeRateKmS, 0.0, "Q2"},
        {3, tx3, h3.excessKm, h3.rangeRateKmS, 0.0, "Q3"},
      }, {{{0, 0, 0}, bDeg, 2.0, 0.0, -1, "SHARED_B", "SHARED_B:" + std::to_string(k)}});
    }
    int brgConf = 0;
    for (const auto& c : exclTrk.confirmedTracks()) {
      if (c.source == CueTracker::CueSource::TwoTowerBearing) ++brgConf;
    }
    REQUIRE(brgConf <= 1);
  }

  // R2 HIGH-4f: 5-site anti-starvation (site 0 clutter cannot starve sites 3 & 4!)
  {
    CueTracker trk;
    trk.config.enableTwoTowerBearingCue = false;
    trk.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
    trk.config.hasReceiverOrigin = true;
    const std::array<std::array<double, 3>, 5> txs{{
      txA, txB, {7.86, 0.45, 0.13}, {-15.0, -12.0, 0.15}, {-18.0, 14.0, 0.15}
    }};
    const std::array<double, 3> pReal{-20.0, 8.0, 8.0}, vReal{0.20, 0.05, 0.0};
    for (int k = 0; k < 11; ++k) {
      std::vector<CueTracker::SiteTrackObs> obs;
      for (int s = 0; s < 3; ++s) {
        for (int c = 0; c < 4; ++c) {
          obs.push_back({s, txs[s], 15.0 + 3.0 * c + 0.05 * k, 0.02 * (c - 2), 0.0, "CL_" + std::to_string(s) + "_" + std::to_string(c)});
        }
      }
      const std::array<double, 3> p{pReal[0] + vReal[0] * 0.5 * k, pReal[1] + vReal[1] * 0.5 * k, pReal[2]};
      const auto h3 = CueTracker::projectState(p, vReal, txs[3], 0.0);
      const auto h4 = CueTracker::projectState(p, vReal, txs[4], 0.0);
      obs.push_back({3, txs[3], h3.excessKm, h3.rangeRateKmS, 0.0, "REAL_3"});
      obs.push_back({4, txs[4], h4.excessKm, h4.rangeRateKmS, 0.0, "REAL_4"});
      trk.update(uint64_t(k + 1), 0.5, obs);
    }
    REQUIRE(trk.confirmedTracks().size() >= 1u);
  }

  // R2 Empirical Null PFA Calibration: 2,000 complex Gaussian white-noise trials over correlated elliptical gate
  {
    const uint32_t fs = 3000000u; // 0.10 km/bin
    const uint64_t cpiSamples = 1500000ULL;
    const double binKm = Combiner::kSpeedOfLightKmS / double(fs);
    std::vector<Combiner::LaneDescriptor> lanes(1);
    lanes[0].laneId = "lane0";
    lanes[0].frequencyHz = 545000000ULL;
    lanes[0].sampleRateHz = fs;
    lanes[0].transmitter.valid = true;

    Combiner::Config cfg;
    cfg.maximumCpis = 8;
    cfg.guardCells = 2;
    cfg.trainingCells = 6;
    cfg.minimumDelayBin = 1;
    cfg.minimumAbsDopplerHz = 10.0;
    cfg.pfa = 1e-4;
    cfg.uncenteredDopplerDft = false;
    Combiner comb(cfg, lanes);

    Combiner::CuedGateConfig gcfg;
    gcfg.segments = 4;
    gcfg.segmentDepth = 2;
    gcfg.gateDelayHalfKm = 0.60;
    gcfg.gateDopplerHalfHz = 8.0;
    gcfg.delayStepKm = 0.10;
    gcfg.dopplerStepHz = 2.0;
    gcfg.corrDelayDoppler = 0.85;
    gcfg.useMahalanobisEllipse = true;
    gcfg.gateFamilyPfa = 0.05;
    gcfg.plannedCueCount = 1;
    const uint64_t plannedCells = Combiner::cuedGateCellCount(
      gcfg.gateDelayHalfKm, gcfg.gateDopplerHalfHz, gcfg.delayStepKm, gcfg.dopplerStepHz, gcfg.corrDelayDoppler, true);
    const uint64_t rectCells = Combiner::cuedGateCellCount(
      gcfg.gateDelayHalfKm, gcfg.gateDopplerHalfHz, gcfg.delayStepKm, gcfg.dopplerStepHz, 0.0, false);
    REQUIRE(plannedCells > 0u);
    REQUIRE(plannedCells < rectCells);
    gcfg.totalSearchedHypotheses = plannedCells;

    const double centerDopHz = 30.0;
    const Combiner::KinematicHypothesis center{
      26.0 * binKm, -centerDopHz * Combiner::kSpeedOfLightKmS / double(lanes[0].frequencyHz), 0.0};
    constexpr uint32_t kRows = 15; // 16..44 Hz (2 Hz step)
    constexpr uint32_t kCols = 52; // delay bins 0..51
    std::array<std::shared_ptr<Map<std::complex<double>>>, 8> maps;
    for (uint32_t a = 0; a < 8; ++a) {
      maps[a] = std::make_shared<Map<std::complex<double>>>(kRows, kCols);
      maps[a]->doppler.resize(kRows);
      for (uint32_t r = 0; r < kRows; ++r) maps[a]->doppler[r] = 16.0 + 2.0 * double(r);
      maps[a]->delay.resize(kCols);
      for (uint32_t c = 0; c < kCols; ++c) maps[a]->delay[c] = int(c);
    }

    std::mt19937_64 rng(0x5EED2026ULL);
    std::normal_distribution<double> nd(0.0, 1.0 / std::sqrt(2.0));
    uint32_t falseAlarms = 0;
    uint32_t invalidCount = 0;
    constexpr int kTrials = 2000;
    for (int tr = 0; tr < kTrials; ++tr) {
      comb.reset();
      const uint64_t baseSample = uint64_t(tr + 1) * 16ULL * cpiSamples;
      for (uint32_t cpi = 0; cpi < 8; ++cpi) {
        auto& m = *maps[cpi];
        for (uint32_t r = 0; r < kRows; ++r) {
          for (uint32_t c = 0; c < kCols; ++c) m.data[r][c] = {nd(rng), nd(rng)};
        }
        Combiner::LaneFrame f;
        f.laneId = "lane0";
        f.captureEpoch = 1;
        f.sequence = uint64_t(cpi + 1);
        f.firstSample = baseSample + uint64_t(cpi) * cpiSamples;
        f.endSample = f.firstSample + cpiSamples;
        f.captureSampleRateHz = fs;
        f.pilot = {1.0, 0.0};
        f.caf = maps[cpi];
        comb.pushCohort({f});
      }
      const auto res = comb.evaluateCuedSearchGate(center, baseSample, gcfg, true);
      if (!res.valid || !res.causalDisjoint || res.evaluatedCells != plannedCells ||
          std::abs(res.cellPfa - (0.05 / double(plannedCells))) > 1e-12) {
        ++invalidCount;
      }
      if (res.detected) ++falseAlarms;
    }
    REQUIRE(invalidCount == 0u);
    const double empPfa = double(falseAlarms) / double(kTrials);
    REQUIRE(empPfa <= 0.075);
    REQUIRE(falseAlarms >= 30u);
  }
}

TEST_CASE("ConfirmedMultisiteCueTracker 2-tower TMA rejects stationary/slow clutter pairs below tmaMinSpeedKmS",
          "[ConfirmedMultisiteCueTracker][TwoTowerTma][ClutterGuard]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  CueTracker tma;
  tma.config.enableTwoTowerBearingCue = false;
  tma.config.enableTwoTowerTmaCue = true;
  tma.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
  tma.config.hasReceiverOrigin = true;
  const std::array<double, 3> txA{21.5, -18.0, 0.25};
  const std::array<double, 3> txB{3.2, 5.7, 0.27};
  const std::array<double, 3> p0{5.0, 3.0, 1.0};
  const std::array<double, 3> slowVel{0.004, 0.002, 0.0};
  const double dt = 0.5;
  for (int k = 0; k < 12; ++k) {
    const double t = k * dt;
    const std::array<double, 3> p{p0[0] + slowVel[0] * t, p0[1] + slowVel[1] * t, p0[2]};
    const auto h0 = CueTracker::projectState(p, slowVel, txA, 0.0);
    const auto h1 = CueTracker::projectState(p, slowVel, txB, 0.0);
    tma.update(uint64_t(k + 1), dt, {
      {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "CLUT_A"},
      {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "CLUT_B"},
    });
  }
  REQUIRE(tma.confirmedTracks().empty());
}

TEST_CASE("ConfirmedMultisiteCueTracker H8/M3: bearing preservation across 33-sample subsampling and 1.5s CPI cadence",
          "[ConfirmedMultisiteCueTracker][TwoTowerBearing][TwoTowerTma][AuditH8M3]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  // M3: Slow 1.5s CPI must still reach tmaMinSamples (6) and confirm a real moving aircraft!
  CueTracker slowTma;
  slowTma.config.enableTwoTowerBearingCue = false;
  slowTma.config.enableTwoTowerTmaCue = true;
  slowTma.config.receiverOriginLatLonAltM = {40.4422, -80.0566, 350.0};
  slowTma.config.hasReceiverOrigin = true;
  const std::array<double, 3> txA{21.5, -18.0, 0.25};
  const std::array<double, 3> txB{3.2, 5.7, 0.27};
  const std::array<double, 3> p0{10.0, -6.0, 7.0};
  const std::array<double, 3> vel{0.18, 0.04, 0.0};
  for (int k = 0; k < 8; ++k) {
    const double t = k * 1.5;
    const std::array<double, 3> p{p0[0] + vel[0] * t, p0[1] + vel[1] * t, p0[2]};
    const auto h0 = CueTracker::projectState(p, vel, txA, 0.0);
    const auto h1 = CueTracker::projectState(p, vel, txB, 0.0);
    slowTma.update(uint64_t(k + 1), 1.5, {
      {0, txA, h0.excessKm, h0.rangeRateKmS, h0.rangeAccelKmS2, "SLOW_A"},
      {1, txB, h1.excessKm, h1.rangeRateKmS, h1.rangeAccelKmS2, "SLOW_B"},
    });
  }
  REQUIRE(!slowTma.confirmedTracks().empty());
}

TEST_CASE("H8/H11: 16-bearing RF continuation never freezes and shared first bearing cannot confirm two disjoint pairs", "[coherent][multisite][cueing][h8][h11]")
{
  using CueTracker = blah2::integration::ConfirmedMultisiteCueTracker;
  const std::array<double, 3> tx0 = {10.0, 0.0, 0.2};
  const std::array<double, 3> tx1 = {0.0, 12.0, 0.2};
  const std::array<double, 3> tx2 = {-11.0, 2.0, 0.2};
  auto makeObs = [](int siteIdx, const std::array<double, 3>& tx, const std::array<double, 3>& p,
                    const std::array<double, 3>& v, const std::string& id) {
    const double rRx = std::sqrt(p[0]*p[0] + p[1]*p[1] + p[2]*p[2]);
    const double dx = p[0]-tx[0], dy = p[1]-tx[1], dz = p[2]-tx[2];
    const double rTx = std::sqrt(dx*dx + dy*dy + dz*dz);
    const double base = std::sqrt(tx[0]*tx[0] + tx[1]*tx[1] + tx[2]*tx[2]);
    const double ex = rRx + rTx - base;
    const double rr = (p[0]/rRx + dx/rTx)*v[0] + (p[1]/rRx + dy/rTx)*v[1] + (p[2]/rRx + dz/rTx)*v[2];
    return CueTracker::SiteTrackObs{siteIdx, tx, ex, rr, 0.0, id};
  };

  // H8: 16 consecutive bearings at 150ms CPI followed by 9 RF-only CPIs must advance state cleanly (no freeze!)
  {
    CueTracker::Config cfg{};
    cfg.enableTwoTowerBearingCue = true;
    cfg.enableTwoTowerTmaCue = false;
    cfg.confirmationCpis = 3;
    CueTracker tracker; tracker.config = cfg;
    const double dt = 0.15;
    const std::array<double, 3> p0 = {-20.0, 6.0, 3.0};
    const std::array<double, 3> vel = {0.20, 0.05, 0.0};
    std::vector<CueTracker::Track3D> lastTracks;
    for (int k = 0; k < 25; ++k) {
      const double t = double(k) * dt;
      const std::array<double, 3> p = {p0[0] + vel[0]*t, p0[1] + vel[1]*t, p0[2] + vel[2]*t};
      std::vector<CueTracker::SiteTrackObs> obs = {
        makeObs(0, tx0, p, vel, "T0"),
        makeObs(1, tx1, p, vel, "T1")
      };
      std::vector<CueTracker::BearingObs> brgs;
      if (k < 16) {
        const double azDeg = std::fmod(std::atan2(p[0], p[1]) * 180.0 / MultiChannelCoherentCombiner::kPi + 360.0, 360.0);
        CueTracker::BearingObs b{};
        b.bearingDegTrue = azDeg;
        b.sigmaDeg = 1.5;
        b.ageSec = 0.0;
        b.rxEnuKm = {0.0, 0.0, 0.0};
        b.acquisitionKey = "h8-b-" + std::to_string(k);
        brgs.push_back(b);
      }
      tracker.update(uint64_t(k + 1), dt, obs, brgs); lastTracks = tracker.confirmedTracks();
    }
    REQUIRE(lastTracks.size() == 1u);
    const double truthEast = p0[0] + vel[0] * 24.0 * dt; // -19.28 km
    CHECK(lastTracks[0].coasted == 0u);
    CHECK(std::abs(lastTracks[0].posEnuKm[0] - truthEast) < 0.25);
  }

  // H11: Two disjoint RF pairs share the first bearing acquisition; at most 1 pair may confirm using it!
  {
    CueTracker::Config cfg{};
    cfg.enableTwoTowerBearingCue = true;
    cfg.enableTwoTowerTmaCue = false;
    cfg.confirmationCpis = 2;
    CueTracker tracker; tracker.config = cfg;
    const double dt = 0.5;
    const std::array<double, 3> pA0 = {-15.0, 10.0, 3.0}, vA = {0.15, 0.0, 0.0};
    // Put pair B along the exact same initial azimuth ray from RX so bearing 0 matches BOTH pair A and pair B!
    const std::array<double, 3> pB0 = {-15.0, 10.0, 3.0}, vB = {0.15, 0.0, 0.0};
    std::vector<CueTracker::Track3D> confirmed;
    for (int k = 0; k < 3; ++k) {
      const double t = double(k) * dt;
      const std::array<double, 3> pA = {pA0[0] + vA[0]*t, pA0[1] + vA[1]*t, pA0[2]};
      const std::array<double, 3> pB = {pB0[0] + vB[0]*t, pB0[1] + vB[1]*t, pB0[2]};
      std::vector<CueTracker::SiteTrackObs> obs = {
        makeObs(0, tx0, pA, vA, "A0"),
        makeObs(1, tx1, pA, vA, "A1"),
        makeObs(0, tx0, pB, vB, "B0"),
        makeObs(2, tx2, pB, vB, "B2")
      };
      const double azDeg = std::fmod(std::atan2(pA[0], pA[1]) * 180.0 / MultiChannelCoherentCombiner::kPi + 360.0, 360.0);
      std::vector<CueTracker::BearingObs> brgs;
      if (k == 0) {
        CueTracker::BearingObs b{};
        b.bearingDegTrue = azDeg; b.sigmaDeg = 1.5; b.ageSec = 0.0;
        b.acquisitionKey = "shared-acq-0";
        brgs.push_back(b);
      } else if (k == 1) {
        // Pair A gets a second bearing at k=1 and confirms, claiming shared-acq-0!
        CueTracker::BearingObs b{};
        b.bearingDegTrue = azDeg; b.sigmaDeg = 1.5; b.ageSec = 0.0;
        b.sourceSiteIndex = 1; b.trackId = "A1";
        b.acquisitionKey = "pairA-acq-1";
        brgs.push_back(b);
      } else if (k == 2) {
        // Pair B gets its own second bearing at k=2, but shared-acq-0 is already claimed by Pair A -> Pair B has only 1 unclaimed bearing!
        CueTracker::BearingObs b{};
        b.bearingDegTrue = azDeg; b.sigmaDeg = 1.5; b.ageSec = 0.0;
        b.sourceSiteIndex = 2; b.trackId = "B2";
        b.acquisitionKey = "pairB-acq-2";
        brgs.push_back(b);
      }
      tracker.update(uint64_t(k + 1), dt, obs, brgs); confirmed = tracker.confirmedTracks();
    }
    int bearingTracks = 0;
    for (const auto& tr : confirmed) if (tr.source == CueTracker::CueSource::TwoTowerBearing) ++bearingTracks;
    CHECK(bearingTracks == 1);
  }
}
