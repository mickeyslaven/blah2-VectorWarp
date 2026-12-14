#include <catch2/catch_test_macros.hpp>

#include "data/IqData.h"
#include "process/ambiguity/Ambiguity.h"
#include "process/clutter/TimeDomainClean.h"
#include "process/clutter/WienerHopf.h"
#include "process/conditioning/OfdmReferenceConditioner.h"
#include "process/utility/FftwThreads.h"

#include <fftw3.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <random>
#include <vector>

namespace
{
using Complex = std::complex<double>;
constexpr double kTwoPi = 6.283185307179586476925286766559005768;

// Synthesize an ATSC 3.0-like 8K OFDM baseband waveform at fs = 6.144 MSPS,
// 5.5 MHz occupied BW, unit-power QPSK data subcarriers, and +6 dB boosted
// scattered pilots spaced every 12 subcarriers (creating periodic range
// sidelobe ridges at lags +/- m * 8192 / 12 ~= +/- 683 bins).
std::vector<Complex> synthesizeAtsc3Ofdm(uint32_t sampleRateHz,
                                         double occupiedBandwidthHz,
                                         std::size_t totalSamples,
                                         uint32_t fftSize,
                                         uint32_t cpLen,
                                         uint32_t pilotSpacing,
                                         double pilotBoostLinear,
                                         uint64_t seed)
{
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> qpskDist(0, 3);
  static constexpr double kInvSqrt2 = 0.70710678118654752440;
  const Complex qpskMap[4] = {
    { kInvSqrt2,  kInvSqrt2},
    {-kInvSqrt2,  kInvSqrt2},
    {-kInvSqrt2, -kInvSqrt2},
    { kInvSqrt2, -kInvSqrt2}
  };

  const double df = static_cast<double>(sampleRateHz) / static_cast<double>(fftSize);
  const int maxActiveBin = static_cast<int>(std::floor((0.5 * occupiedBandwidthHz) / df));

  std::vector<Complex> freq(fftSize, Complex{0.0, 0.0});
  std::vector<Complex> time(fftSize, Complex{0.0, 0.0});

  fftw_plan invPlan = nullptr;
  {
    std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
    const int saved = blah2::fftw_planner_threads();
    blah2::set_fftw_planner_threads(1);
    invPlan = fftw_plan_dft_1d(static_cast<int>(fftSize),
      reinterpret_cast<fftw_complex*>(freq.data()),
      reinterpret_cast<fftw_complex*>(time.data()),
      FFTW_BACKWARD, FFTW_ESTIMATE);
    blah2::set_fftw_planner_threads(saved);
  }
  REQUIRE(invPlan != nullptr);

  std::vector<Complex> out;
  out.reserve(totalSamples);

  const double scale = 1.0 / std::sqrt(static_cast<double>(fftSize));
  while (out.size() < totalSamples)
  {
    std::fill(freq.begin(), freq.end(), Complex{0.0, 0.0});
    for (int k = -maxActiveBin; k <= maxActiveBin; ++k)
    {
      if (k == 0) continue; // DC null subcarrier
      const uint32_t bin = (k >= 0) ? static_cast<uint32_t>(k)
                                    : static_cast<uint32_t>(static_cast<int>(fftSize) + k);
      const bool isPilot = (std::abs(k) % static_cast<int>(pilotSpacing) == 0);
      const Complex sym = qpskMap[qpskDist(rng)];
      freq[bin] = isPilot ? (sym * pilotBoostLinear) : sym;
    }

    fftw_execute(invPlan);

    // Prepend cyclic prefix, then active symbol.
    for (uint32_t i = 0u; i < cpLen && out.size() < totalSamples; ++i)
      out.push_back(time[fftSize - cpLen + i] * scale);
    for (uint32_t i = 0u; i < fftSize && out.size() < totalSamples; ++i)
      out.push_back(time[i] * scale);
  }

  {
    std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
    fftw_destroy_plan(invPlan);
  }

  // Normalize to unit RMS.
  double powerSum = 0.0;
  for (const auto& s : out) powerSum += std::norm(s);
  const double invRms = 1.0 / std::sqrt(powerSum / static_cast<double>(out.size()));
  for (auto& s : out) s *= invRms;
  return out;
}

uint32_t nearestDopplerRow(const Map<Complex>& map, double targetHz)
{
  uint32_t best = 0u;
  double bestErr = std::abs(map.doppler[0] - targetHz);
  for (uint32_t r = 1u; r < map.rows(); ++r)
  {
    const double err = std::abs(map.doppler[r] - targetHz);
    if (err < bestErr)
    {
      bestErr = err;
      best = r;
    }
  }
  return best;
}

uint32_t delayCol(const Map<Complex>& map, int32_t targetDelay)
{
  for (uint32_t c = 0u; c < map.cols(); ++c)
    if (map.delay[c] == targetDelay) return c;
  REQUIRE(false);
  return 0u;
}

double peakPowerInWindow(const Map<Complex>& map,
                         uint32_t rMin, uint32_t rMax,
                         uint32_t cMin, uint32_t cMax)
{
  double best = 0.0;
  for (uint32_t r = rMin; r <= rMax && r < map.rows(); ++r)
    for (uint32_t c = cMin; c <= cMax && c < map.cols(); ++c)
      best = std::max(best, std::norm(map.data[r][c]));
  return best;
}

double meanPowerInWindow(const Map<Complex>& map,
                         uint32_t rMin, uint32_t rMax,
                         uint32_t cMin, uint32_t cMax)
{
  double sum = 0.0;
  uint64_t count = 0u;
  for (uint32_t r = rMin; r <= rMax && r < map.rows(); ++r)
  {
    for (uint32_t c = cMin; c <= cMax && c < map.cols(); ++c)
    {
      sum += std::norm(map.data[r][c]);
      ++count;
    }
  }
  return count > 0u ? (sum / static_cast<double>(count)) : 0.0;
}

double measureCfarSnrDb(const Map<Complex>& map, uint32_t row, uint32_t col,
                        int32_t guard, int32_t train, int32_t minDelayBin)
{
  const double peakP = std::norm(map.data[row][col]);
  double sum = 0.0;
  uint32_t count = 0u;
  const int32_t ci = static_cast<int32_t>(col);
  const int32_t cols = static_cast<int32_t>(map.cols());
  for (int32_t j = std::max<int32_t>(0, ci - guard - train); j <= ci - guard - 1; ++j)
  {
    if (map.delay[static_cast<std::size_t>(j)] < minDelayBin) continue;
    sum += std::norm(map.data[row][static_cast<std::size_t>(j)]);
    ++count;
  }
  for (int32_t j = ci + guard + 1; j <= std::min<int32_t>(cols - 1, ci + guard + train); ++j)
  {
    if (map.delay[static_cast<std::size_t>(j)] < minDelayBin) continue;
    sum += std::norm(map.data[row][static_cast<std::size_t>(j)]);
    ++count;
  }
  REQUIRE(count >= 4u);
  const double noiseMean = sum / static_cast<double>(count);
  return 10.0 * std::log10(peakP / std::max(noiseMean, 1e-300));
}

void fillIqData(IqData& iq, const std::vector<Complex>& samples)
{
  auto& dst = iq.resize_contiguous_for_write(static_cast<uint32_t>(samples.size()));
  std::copy(samples.begin(), samples.end(), dst.begin());
}

} // namespace

TEST_CASE("OfdmReferenceConditioner suppresses ATSC 3.0 scattered-pilot ridges and reference multipath ghosts with <1 dB SNR loss",
          "[ofdm-reciprocal-filter]")
{
  using blah2::conditioning::OfdmReferenceConditioner;

  constexpr uint32_t kFs = 6144000u;
  constexpr double kBwHz = 5500000.0;
  constexpr std::size_t kSamples = 3072000u; // 0.5 s CPI
  constexpr uint32_t kOfdmFft = 8192u;
  constexpr uint32_t kOfdmCp = 512u;
  constexpr uint32_t kPilotSpacing = 12u;
  constexpr double kPilotBoost = 2.0; // +6.02 dB power boost

  // 1. Synthesize clean transmitted ATSC 3.0-like 8K OFDM signal.
  const std::vector<Complex> tx = synthesizeAtsc3Ofdm(
    kFs, kBwHz, kSamples, kOfdmFft, kOfdmCp, kPilotSpacing, kPilotBoost, 20261213ULL);

  // 2. Build reference channel with 2-tap -6 dB multipath ghost at delay +25 bins.
  constexpr int32_t kMultipathDelay = 25;
  const Complex mpTap = std::polar(0.5, 0.85); // -6.02 dB
  std::vector<Complex> ref(kSamples, Complex{0.0, 0.0});
  for (std::size_t n = 0u; n < kSamples; ++n)
  {
    ref[n] = tx[n];
    if (n >= static_cast<std::size_t>(kMultipathDelay))
      ref[n] += mpTap * tx[n - static_cast<std::size_t>(kMultipathDelay)];
  }

  // 3. Build surveillance channel with a moving aircraft target at delay +90 bins,
  //    Doppler +50 Hz, plus white thermal noise.
  constexpr int32_t kTargetDelay = 90;
  constexpr double kTargetDopplerHz = 50.0;
  constexpr double kTargetAmp = 0.08;
  constexpr double kNoiseSigma = 0.45;
  std::mt19937_64 noiseRng(987654321ULL);
  std::normal_distribution<double> gauss(0.0, kNoiseSigma / std::sqrt(2.0));

  std::vector<Complex> surv(kSamples, Complex{0.0, 0.0});
  const double omegaTgt = kTwoPi * kTargetDopplerHz / static_cast<double>(kFs);
  const Complex rotStep = std::polar(1.0, omegaTgt);
  Complex osc{1.0, 0.0};
  for (std::size_t n = 0u; n < kSamples; ++n)
  {
    if (n != 0u && (n & 4095u) == 0u)
      osc = std::polar(1.0, omegaTgt * static_cast<double>(n));
    Complex s{gauss(noiseRng), gauss(noiseRng)};
    if (n >= static_cast<std::size_t>(kTargetDelay))
      s += kTargetAmp * tx[n - static_cast<std::size_t>(kTargetDelay)] * osc;
    surv[n] = s;
    osc *= rotStep;
  }

  // 4. Condition the reference channel.
  OfdmReferenceConditioner::Config cfg;
  cfg.sampleRateHz = kFs;
  cfg.occupiedBandwidthHz = kBwHz;
  cfg.blockFftSize = kOfdmFft;
  cfg.reciprocalRegularization = 0.05;
  cfg.equalizeReferenceForEca = true;
  cfg.ecaDeconvRegularization = 0.10;
  cfg.maxMultipathDelayBins = 64u;

  OfdmReferenceConditioner conditioner(cfg);
  std::vector<Complex> ecaRef;
  std::vector<Complex> cafRef;
  const auto metrics = conditioner.process(ref, ecaRef, cafRef);

  REQUIRE(metrics.applied);
  REQUIRE(ecaRef.size() == kSamples);
  REQUIRE(cafRef.size() == kSamples);
  REQUIRE(metrics.outputPeakToMeanPsdDb < metrics.inputPeakToMeanPsdDb);
  REQUIRE(metrics.pilotRidgeSuppressionDb >= 10.0);
  REQUIRE(metrics.estimatedMultipathSuppDb >= 8.0);

  // 5. Evaluate real Ambiguity CAF covering target (+90), reference multipath
  //    ghost (+65 and mirror +115), and first scattered-pilot ridge (+90 + 683 = +773).
  Ambiguity amb(-10, 850, -100, 100, kFs, static_cast<uint32_t>(kSamples), true);
  IqData survIq(static_cast<uint32_t>(kSamples));
  fillIqData(survIq, surv);

  // Copy raw, ideal-tx, and conditioned CAF maps for exact side-by-side comparison.
  const auto rawMap = *amb.process(IqSampleView(ref.data(), ref.size()), &survIq, true);
  const auto idealMap = *amb.process(IqSampleView(tx.data(), tx.size()), &survIq, true);
  const auto condMap = *amb.process(IqSampleView(cafRef.data(), cafRef.size()), &survIq, true);
  const auto ecaMap = *amb.process(IqSampleView(ecaRef.data(), ecaRef.size()), &survIq, true);

  const uint32_t tgtRow = nearestDopplerRow(rawMap, kTargetDopplerHz);
  const uint32_t tgtCol = delayCol(rawMap, kTargetDelay);
  const uint32_t ghostCol = delayCol(rawMap, kTargetDelay - kMultipathDelay);       // +65
  const uint32_t mirrorGhostCol = delayCol(rawMap, kTargetDelay + kMultipathDelay); // +115
  const uint32_t ridgeCenterCol = delayCol(rawMap, kTargetDelay + 683);             // +773

  // Clean noise-floor patch well away from target Doppler (+50 Hz).
  const uint32_t noiseR0 = nearestDopplerRow(rawMap, -80.0);
  const uint32_t noiseR1 = nearestDopplerRow(rawMap, -40.0);
  const uint32_t noiseC0 = delayCol(rawMap, 200);
  const uint32_t noiseC1 = delayCol(rawMap, 600);

  const double rawPeakP = std::norm(rawMap.data[tgtRow][tgtCol]);
  const double idealPeakP = std::norm(idealMap.data[tgtRow][tgtCol]);
  const double condPeakP = std::norm(condMap.data[tgtRow][tgtCol]);
  const double ecaPeakP = std::norm(ecaMap.data[tgtRow][tgtCol]);

  const double rawNoiseP = meanPowerInWindow(rawMap, noiseR0, noiseR1, noiseC0, noiseC1);
  const double idealNoiseP = meanPowerInWindow(idealMap, noiseR0, noiseR1, noiseC0, noiseC1);
  const double condNoiseP = meanPowerInWindow(condMap, noiseR0, noiseR1, noiseC0, noiseC1);
  const double ecaNoiseP = meanPowerInWindow(ecaMap, noiseR0, noiseR1, noiseC0, noiseC1);

  const double rawSnrDb = 10.0 * std::log10(rawPeakP / rawNoiseP);
  const double idealSnrDb = 10.0 * std::log10(idealPeakP / idealNoiseP);
  const double condSnrDb = 10.0 * std::log10(condPeakP / condNoiseP);
  const double ecaSnrDb = 10.0 * std::log10(ecaPeakP / ecaNoiseP);
  const double snrLossVsRawDb = rawSnrDb - condSnrDb;
  const double snrLossVsIdealDb = idealSnrDb - condSnrDb;

  // Periodic scattered-pilot range sidelobe ridge around delay +773 (+/- 3 bins).
  const double rawRidgeP = peakPowerInWindow(rawMap, tgtRow, tgtRow, ridgeCenterCol - 3u, ridgeCenterCol + 3u);
  const double condRidgeP = peakPowerInWindow(condMap, tgtRow, tgtRow, ridgeCenterCol - 3u, ridgeCenterCol + 3u);
  const double rawRidgeRelDb = 10.0 * std::log10(rawRidgeP / rawPeakP);
  const double condRidgeRelDb = 10.0 * std::log10(condRidgeP / condPeakP);
  const double pilotRidgeSuppDb = rawRidgeRelDb - condRidgeRelDb;

  // Reference multipath ghost at delay +65 (and ensure no mirror ghost at +115).
  const double rawGhostP = std::norm(rawMap.data[tgtRow][ghostCol]);
  const double condGhostP = std::max(
    std::norm(condMap.data[tgtRow][ghostCol]),
    std::norm(condMap.data[tgtRow][mirrorGhostCol]));
  const double ecaGhostP = std::max(
    std::norm(ecaMap.data[tgtRow][ghostCol]),
    std::norm(ecaMap.data[tgtRow][mirrorGhostCol]));
  const double rawGhostRelDb = 10.0 * std::log10(rawGhostP / rawPeakP);
  const double condGhostRelDb = 10.0 * std::log10(condGhostP / condPeakP);
  const double ecaGhostRelDb = 10.0 * std::log10(ecaGhostP / ecaPeakP);
  const double multipathGhostSuppDb = rawGhostRelDb - condGhostRelDb;
  const double ecaMultipathGhostSuppDb = rawGhostRelDb - ecaGhostRelDb;

  std::cout << "[ofdm-reciprocal-filter] "
            << "rawSnr=" << rawSnrDb << " dB, idealTxSnr=" << idealSnrDb
            << " dB, condSnr=" << condSnrDb << " dB, ecaSnr=" << ecaSnrDb
            << " dB, snrLossVsRaw=" << snrLossVsRawDb
            << " dB, snrLossVsIdeal=" << snrLossVsIdealDb << " dB | "
            << "pilotRidge raw=" << rawRidgeRelDb << " dBc, cond=" << condRidgeRelDb
            << " dBc, supp=" << pilotRidgeSuppDb << " dB | "
            << "mpGhost raw=" << rawGhostRelDb << " dBc, cond=" << condGhostRelDb
            << " dBc, supp=" << multipathGhostSuppDb << " dB (ecaSupp=" << ecaMultipathGhostSuppDb
            << " dB) | metrics(inP2M=" << metrics.inputPeakToMeanPsdDb
            << " dB, outP2M=" << metrics.outputPeakToMeanPsdDb
            << " dB, ridgeSupp=" << metrics.pilotRidgeSuppressionDb
            << " dB, mpSupp=" << metrics.estimatedMultipathSuppDb << " dB)\n";

  REQUIRE(pilotRidgeSuppDb >= 10.0);
  REQUIRE(multipathGhostSuppDb >= 8.0);
  REQUIRE(ecaMultipathGhostSuppDb >= 8.0);
  REQUIRE(snrLossVsRawDb < 1.0);
  REQUIRE(snrLossVsIdealDb < 1.0);

  // Verify default Config keeps equalizeReferenceForEca == false and cleanly copies refIn to ecaRefOut.
  OfdmReferenceConditioner::Config defaultCfg;
  REQUIRE_FALSE(defaultCfg.equalizeReferenceForEca);
  cfg.equalizeReferenceForEca = false;
  OfdmReferenceConditioner noEcaConditioner(cfg);
  std::vector<Complex> ecaPassthrough;
  std::vector<Complex> cafRef2;
  const auto m2 = noEcaConditioner.process(ref, ecaPassthrough, cafRef2);
  REQUIRE(m2.applied);
  REQUIRE(ecaPassthrough.size() == ref.size());
  REQUIRE(std::equal(ecaPassthrough.begin(), ecaPassthrough.end(), ref.begin()));
}

TEST_CASE("OfdmReferenceConditioner preserves ECA CCR without band-chopping and avoids CAF noise amplification under deep broadband multipath fades",
          "[ofdm-reciprocal-filter][ofdm-fade-regression]")
{
  using blah2::conditioning::OfdmReferenceConditioner;

  constexpr uint32_t kFs = 6144000u;
  constexpr double kSignalBwHz = 5500000.0;
  constexpr double kConfigBwHz = 5164800.0; // Deliberately narrower than signal BW (mirrors 5.38 MHz * 0.96)
  constexpr std::size_t kSamples = 1536000u; // 0.25 s CPI
  constexpr uint32_t kOfdmFft = 8192u;
  constexpr uint32_t kOfdmCp = 512u;
  constexpr uint32_t kPilotSpacing = 12u;
  constexpr double kPilotBoost = 2.0; // +6.02 dB

  // 1. Synthesize 5.5 MHz ATSC 3.0 OFDM signal.
  const std::vector<Complex> tx = synthesizeAtsc3Ofdm(
    kFs, kSignalBwHz, kSamples, kOfdmFft, kOfdmCp, kPilotSpacing, kPilotBoost, 20261214ULL);

  // 2. Apply a deep broadband frequency-selective multipath fade (~10-12 dB
  //    notch across upper band, mirroring WPNT-RF21's close-in lag 1..4 channel)
  //    PLUS a discrete lag-25 multipath ghost.
  const Complex fadeTap1 = std::polar(0.62, -1.9); // close-in broadband tilt/fade
  const Complex fadeTap4 = std::polar(0.24, 0.7);  // ~200 m reflection
  const Complex discTap25 = std::polar(0.35, -0.6);
  std::vector<Complex> ref(kSamples, Complex{0.0, 0.0});
  for (std::size_t n = 0u; n < kSamples; ++n)
  {
    Complex v = tx[n];
    if (n >= 1u) v += fadeTap1 * tx[n - 1u];
    if (n >= 4u) v += fadeTap4 * tx[n - 4u];
    if (n >= 25u) v += discTap25 * tx[n - 25u];
    ref[n] = v;
  }

  // 3. Build surveillance channel with strong full-5.5 MHz direct-path clutter
  //    (shared with ref) + colored post-ECA-like noise (stronger where ref is
  //    faded) + moving target at delay +90, Doppler -42 Hz.
  constexpr int32_t kTargetDelay = 90;
  constexpr double kTargetDopplerHz = -42.0;
  constexpr double kTargetAmp = 0.06;
  std::mt19937_64 rng(11223344ULL);
  std::normal_distribution<double> gauss(0.0, 0.12 / std::sqrt(2.0));

  // Generate white noise and color it with anti-correlated 1-tap filter (1 - 0.55*e^{-j1.9} z^-1)
  // so noise peaks where ref's broadband fade dips (matching real post-ECA WPNT-RF21).
  std::vector<Complex> wNoise(kSamples);
  for (std::size_t n = 0u; n < kSamples; ++n)
    wNoise[n] = Complex{gauss(rng), gauss(rng)};

  std::vector<Complex> survClutter(kSamples, Complex{0.0, 0.0});
  std::vector<Complex> survPostEca(kSamples, Complex{0.0, 0.0});
  const double omegaTgt = kTwoPi * kTargetDopplerHz / static_cast<double>(kFs);
  for (std::size_t n = 0u; n < kSamples; ++n)
  {
    Complex coloredNoise = wNoise[n];
    if (n >= 1u) coloredNoise -= fadeTap1 * wNoise[n - 1u];

    Complex tgt{0.0, 0.0};
    if (n >= static_cast<std::size_t>(kTargetDelay))
      tgt = kTargetAmp * tx[n - static_cast<std::size_t>(kTargetDelay)] *
            std::polar(1.0, omegaTgt * static_cast<double>(n));

    survPostEca[n] = coloredNoise + tgt;

    // Clutter channel: direct path + close ground reflections (40 dB above noise)
    Complex clutter = 12.0 * ref[n];
    if (n >= 3u) clutter += Complex{3.0, -2.0} * ref[n - 3u];
    if (n >= 12u) clutter += Complex{-1.5, 1.0} * ref[n - 12u];
    survClutter[n] = clutter + survPostEca[n];
  }

  // 4. Condition with narrower occupiedBandwidthHz (5.16 MHz < 5.5 MHz) and equalizeReferenceForEca=true.
  OfdmReferenceConditioner::Config cfg;
  cfg.sampleRateHz = kFs;
  cfg.occupiedBandwidthHz = kConfigBwHz;
  cfg.blockFftSize = kOfdmFft;
  cfg.reciprocalRegularization = 0.05;
  cfg.equalizeReferenceForEca = true;
  cfg.ecaDeconvRegularization = 0.10;
  cfg.maxMultipathDelayBins = 64u;

  OfdmReferenceConditioner conditioner(cfg);
  std::vector<Complex> ecaRef;
  std::vector<Complex> cafRef;
  const auto metrics = conditioner.process(ref, ecaRef, cafRef);
  REQUIRE(metrics.applied);

  // 5. Verify Wiener-Hopf CCR using ecaRef does NOT collapse despite 5.16 MHz config BW!
  WienerHopf wh(-16, 128, static_cast<uint32_t>(kSamples), WienerHopf::Workspace::Pi, 0.0, 2u);
  IqData iqRef(static_cast<uint32_t>(kSamples));
  IqData iqSurv(static_cast<uint32_t>(kSamples));

  fillIqData(iqRef, ref);
  fillIqData(iqSurv, survClutter);
  wh.process(&iqRef, &iqSurv, false);
  const double rawCcrDb = wh.last_metrics().ccrDb;

  fillIqData(iqRef, ecaRef);
  fillIqData(iqSurv, survClutter);
  wh.process(&iqRef, &iqSurv, false);
  const double eqCcrDb = wh.last_metrics().ccrDb;
  const double ccrDeltaDb = eqCcrDb - rawCcrDb;

  // 6. Verify CAF noise floor does NOT inflate and target SNR does NOT degrade under deep fade!
  Ambiguity amb(-10, 850, -100, 100, kFs, static_cast<uint32_t>(kSamples), true);
  fillIqData(iqSurv, survPostEca);
  const auto rawMap = *amb.process(IqSampleView(ref.data(), ref.size()), &iqSurv, true);
  const auto condMap = *amb.process(IqSampleView(cafRef.data(), cafRef.size()), &iqSurv, true);

  const uint32_t tgtRow = nearestDopplerRow(rawMap, kTargetDopplerHz);
  const uint32_t tgtCol = delayCol(rawMap, kTargetDelay);
  const uint32_t ridgeCenterCol = delayCol(rawMap, kTargetDelay + 683);
  const uint32_t noiseR0 = nearestDopplerRow(rawMap, 30.0);
  const uint32_t noiseR1 = nearestDopplerRow(rawMap, 80.0);
  const uint32_t noiseC0 = delayCol(rawMap, 200);
  const uint32_t noiseC1 = delayCol(rawMap, 600);

  const double rawNoiseP = meanPowerInWindow(rawMap, noiseR0, noiseR1, noiseC0, noiseC1);
  const double condNoiseP = meanPowerInWindow(condMap, noiseR0, noiseR1, noiseC0, noiseC1);
  const double nfDeltaDb = 10.0 * std::log10(condNoiseP / std::max(rawNoiseP, 1e-30));

  const double rawPeakP = std::norm(rawMap.data[tgtRow][tgtCol]);
  const double condPeakP = std::norm(condMap.data[tgtRow][tgtCol]);
  const double rawSnrDb = 10.0 * std::log10(rawPeakP / std::max(rawNoiseP, 1e-30));
  const double condSnrDb = 10.0 * std::log10(condPeakP / std::max(condNoiseP, 1e-30));
  const double snrLossDb = rawSnrDb - condSnrDb;

  const double rawRidgeP = peakPowerInWindow(rawMap, tgtRow, tgtRow, ridgeCenterCol - 3u, ridgeCenterCol + 3u);
  const double condRidgeP = peakPowerInWindow(condMap, tgtRow, tgtRow, ridgeCenterCol - 3u, ridgeCenterCol + 3u);
  const double pilotRidgeSuppDb =
    10.0 * std::log10(rawRidgeP / rawPeakP) - 10.0 * std::log10(condRidgeP / condPeakP);

  std::cout << "[ofdm-fade-regression] "
            << "rawCCR=" << rawCcrDb << " dB, eqCCR=" << eqCcrDb << " dB (delta=" << ccrDeltaDb
            << " dB) | nfDelta=" << nfDeltaDb << " dB | rawSnr=" << rawSnrDb
            << " dB -> condSnr=" << condSnrDb << " dB (loss=" << snrLossDb
            << " dB) | pilotRidgeSupp=" << pilotRidgeSuppDb << " dB\n";

  REQUIRE(rawCcrDb >= 30.0);
  REQUIRE(ccrDeltaDb >= -0.5);
  REQUIRE(nfDeltaDb <= 0.25);
  REQUIRE(snrLossDb <= 0.3);
  REQUIRE(pilotRidgeSuppDb >= 10.0);
}

TEST_CASE("TimeDomainClean cancels loud close-in target, drops sidelobe pedestal, and unmasks buried weak distant target",
          "[time-domain-clean]")
{
  using blah2::clutter::TimeDomainClean;

  constexpr uint32_t kFs = 128000u;
  constexpr std::size_t kSamples = 32000u; // 0.25 s CPI

  // 1. Synthesize unit-RMS complex baseband reference waveform.
  std::mt19937_64 rng(2026121302ULL);
  std::normal_distribution<double> unitGauss(0.0, 1.0 / std::sqrt(2.0));
  std::vector<Complex> ref(kSamples);
  double refPower = 0.0;
  for (std::size_t n = 0u; n < kSamples; ++n)
  {
    ref[n] = Complex{unitGauss(rng), unitGauss(rng)};
    refPower += std::norm(ref[n]);
  }
  const double invRefRms = 1.0 / std::sqrt(refPower / static_cast<double>(kSamples));
  for (auto& s : ref) s *= invRefRms;

  // 2. Synthesize surveillance signal:
  //    - Loud close-in target at delay +40 bins, Doppler +60 Hz (whose CAF
  //      sidelobe pedestal dominates thermal noise by ~14 dB)
  //    - Weak distant target at delay +160 bins, Doppler -95 Hz (completely
  //      buried in the loud target's sidelobe floor in Pass 1!)
  //    - White thermal noise
  constexpr int32_t kLoudDelay = 40;
  constexpr double kLoudDopplerHz = 60.0;
  const Complex kLoudAmp = std::polar(1.0, 0.42);

  constexpr int32_t kWeakDelay = 160;
  constexpr double kWeakDopplerHz = -95.0;
  const Complex kWeakAmp = std::polar(0.015, -1.15);

  constexpr double kNoiseSigma = 0.20;
  std::normal_distribution<double> noiseGauss(0.0, kNoiseSigma / std::sqrt(2.0));

  std::vector<Complex> surv(kSamples);
  for (std::size_t n = 0u; n < kSamples; ++n)
  {
    Complex s{noiseGauss(rng), noiseGauss(rng)};
    const double t = static_cast<double>(n) / static_cast<double>(kFs);
    if (n >= static_cast<std::size_t>(kLoudDelay))
      s += kLoudAmp * ref[n - static_cast<std::size_t>(kLoudDelay)] *
           std::polar(1.0, kTwoPi * kLoudDopplerHz * t);
    if (n >= static_cast<std::size_t>(kWeakDelay))
      s += kWeakAmp * ref[n - static_cast<std::size_t>(kWeakDelay)] *
           std::polar(1.0, kTwoPi * kWeakDopplerHz * t);
    surv[n] = s;
  }

  // 3. Pass 1: Real Ambiguity CAF.
  Ambiguity amb(0, 200, -120, 120, kFs, static_cast<uint32_t>(kSamples), false);
  IqData survIq(static_cast<uint32_t>(kSamples));
  fillIqData(survIq, surv);

  const auto pass1Caf = *amb.process(IqSampleView(ref.data(), ref.size()), &survIq, true);

  const uint32_t loudRow = nearestDopplerRow(pass1Caf, kLoudDopplerHz);
  const uint32_t loudCol = delayCol(pass1Caf, kLoudDelay);
  const uint32_t weakRow = nearestDopplerRow(pass1Caf, kWeakDopplerHz);
  const uint32_t weakCol = delayCol(pass1Caf, kWeakDelay);

  // Measure Pass 1 metrics.
  const double loudPass1SnrDb = measureCfarSnrDb(pass1Caf, loudRow, loudCol, 4, 16, 16);
  const double weakPass1SnrDb = measureCfarSnrDb(pass1Caf, weakRow, weakCol, 4, 16, 16);
  const double loudPass1PeakP = std::norm(pass1Caf.data[loudRow][loudCol]);

  // Background sidelobe pedestal region far from both targets (Doppler [-40, +20] Hz, delay [70, 130]).
  const uint32_t pedR0 = nearestDopplerRow(pass1Caf, -40.0);
  const uint32_t pedR1 = nearestDopplerRow(pass1Caf, 20.0);
  const uint32_t pedC0 = delayCol(pass1Caf, 70);
  const uint32_t pedC1 = delayCol(pass1Caf, 130);
  const double pass1PedestalP = meanPowerInWindow(pass1Caf, pedR0, pedR1, pedC0, pedC1);

  // Confirm loud target is >= +28 dB and weak target is buried in Pass 1.
  REQUIRE(loudPass1SnrDb >= 28.0);
  REQUIRE(weakPass1SnrDb < 11.0);

  // 4. Run TimeDomainClean::process.
  TimeDomainClean::Config cleanCfg;
  cleanCfg.maxPeaks = 6u;
  cleanCfg.minPeakSnrDb = 18.0;
  cleanCfg.minDelayBin = 16;
  cleanCfg.minAbsDopplerHz = 15.0;
  cleanCfg.peakExclusionDelayBins = 6;
  cleanCfg.peakExclusionDopplerHz = 8.0;
  cleanCfg.ridgeReg = 1e-6;
  cleanCfg.cfarGuard = 4;
  cleanCfg.cfarTrain = 16;

  TimeDomainClean cleaner(cleanCfg);
  std::vector<Complex> cleanedSurv;
  const auto cleanRes = cleaner.process(ref, surv, pass1Caf, kFs, cleanedSurv);

  REQUIRE(cleanRes.applied);
  REQUIRE(cleanedSurv.size() == kSamples);
  REQUIRE(!cleanRes.targets.empty());
  REQUIRE(std::abs(cleanRes.targets[0].delayBins - static_cast<double>(kLoudDelay)) <= 0.25);
  REQUIRE(std::abs(cleanRes.targets[0].dopplerHz - kLoudDopplerHz) <= 0.5);
  REQUIRE(std::abs(cleanRes.targets[0].amplitude - kLoudAmp) < 0.05);

  // 5. Pass 2: Re-run Ambiguity CAF on the cleaned surveillance residual.
  fillIqData(survIq, cleanedSurv);
  const auto pass2Caf = *amb.process(IqSampleView(ref.data(), ref.size()), &survIq, true);

  const double loudPass2PeakP = std::norm(pass2Caf.data[loudRow][loudCol]);
  const double loudCancelDb = 10.0 * std::log10(loudPass1PeakP / std::max(loudPass2PeakP, 1e-300));
  const double pass2PedestalP = meanPowerInWindow(pass2Caf, pedR0, pedR1, pedC0, pedC1);
  const double pedestalDropDb = 10.0 * std::log10(pass1PedestalP / std::max(pass2PedestalP, 1e-300));
  const double weakPass2SnrDb = measureCfarSnrDb(pass2Caf, weakRow, weakCol, 4, 16, 16);
  const double weakSnrGainDb = weakPass2SnrDb - weakPass1SnrDb;

  std::cout << "[time-domain-clean] "
            << "loudPass1Snr=" << loudPass1SnrDb << " dB, loudCancel=" << loudCancelDb
            << " dB, pedestalDrop=" << pedestalDropDb << " dB | "
            << "weakPass1Snr=" << weakPass1SnrDb << " dB -> weakPass2Snr=" << weakPass2SnrDb
            << " dB (gain=" << weakSnrGainDb << " dB) | "
            << "removedPower=" << cleanRes.removedPowerDb << " dB, excisedTargets="
            << cleanRes.targets.size() << " (delay=" << cleanRes.targets[0].delayBins
            << ", dopp=" << cleanRes.targets[0].dopplerHz << " Hz)\n";

  REQUIRE(loudCancelDb >= 25.0);
  REQUIRE(pedestalDropDb >= 6.0);
  REQUIRE(weakSnrGainDb >= 4.0);
  REQUIRE(weakPass2SnrDb >= 14.0);

  // Verify clutter-core exclusion: strong zero-Doppler / low-delay returns must never be excised.
  std::vector<Complex> clutterOnlySurv(kSamples);
  for (std::size_t n = 0u; n < kSamples; ++n)
  {
    Complex s{noiseGauss(rng), noiseGauss(rng)};
    if (n >= 5u) s += 2.0 * ref[n - 5u]; // delay +5 (< minDelayBin=16), Doppler 0 (< minAbsDopplerHz=15)
    clutterOnlySurv[n] = s;
  }
  fillIqData(survIq, clutterOnlySurv);
  const auto clutterCaf = *amb.process(IqSampleView(ref.data(), ref.size()), &survIq, true);
  std::vector<Complex> clutterOut;
  const auto clutterRes = cleaner.process(ref, clutterOnlySurv, clutterCaf, kFs, clutterOut);
  REQUIRE_FALSE(clutterRes.applied);
  REQUIRE(clutterRes.targets.empty());
}
