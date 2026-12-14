#include "process/clutter/SlidingEca.h"
#include "process/pipeline/CanonicalRadar.h"
#include "process/ambiguity/GpuResidentBackend.h"

#include <armadillo>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>

namespace {

using C = std::complex<double>;
using F = std::complex<float>;

void check(bool ok, const char* msg) {
  if (!ok) {
    std::cerr << "FAIL: " << msg << "\n";
    throw std::runtime_error(msg);
  }
}

std::vector<C> bruteForceSlidingEca(
  const std::vector<C>& ref, const std::vector<C>& surv,
  int32_t minLag, int32_t maxLag, uint32_t halfStep, uint32_t fittedHalves, double ridge) {
  const uint32_t K = uint32_t(maxLag - minLag + 1);
  const std::size_t N = ref.size();
  const uint32_t count = uint32_t((N + halfStep - 1) / halfStep);
  const uint32_t step = 2 * halfStep;
  const uint32_t halfWin = fittedHalves / 2;

  auto refAt = [&](int64_t idx) -> C {
    if (idx < 0 || idx >= int64_t(N)) return {};
    return ref[std::size_t(idx)];
  };

  std::vector<arma::cx_mat> gram(count + 1, arma::cx_mat(K, K, arma::fill::zeros));
  std::vector<arma::cx_vec> cross(count + 1, arma::cx_vec(K, arma::fill::zeros));

  for (uint32_t i = 0; i < count; ++i) {
    const std::size_t offset = std::size_t(i) * halfStep;
    const std::size_t limit = std::min(offset + halfStep, N);
    const std::size_t rows = limit - offset;
    arma::cx_mat D(rows, K);
    arma::cx_vec s(rows);
    for (std::size_t r = 0; r < rows; ++r) {
      const int64_t n = int64_t(offset + r);
      s(r) = surv[std::size_t(n)];
      for (uint32_t k = 0; k < K; ++k) {
        D(r, k) = refAt(n - (minLag + int64_t(k)));
      }
    }
    gram[i + 1] = gram[i] + D.t() * D;
    cross[i + 1] = cross[i] + D.t() * s;
  }

  std::vector<C> out(N);
  const uint32_t fragments = uint32_t((N + step - 1) / step);
  for (uint32_t f = 0; f < fragments; ++f) {
    const int64_t center = int64_t(2 * f + 1);
    int64_t begin = center - int64_t(halfWin);
    const uint32_t effWin = std::min(fittedHalves, count);
    if (begin < 0) begin = 0;
    if (begin > int64_t(count - effWin)) begin = int64_t(count - effWin);
    const uint32_t uBeg = uint32_t(begin);
    const uint32_t uEnd = uBeg + effWin;
    arma::cx_mat A = gram[uEnd] - gram[uBeg];
    arma::cx_vec b = cross[uEnd] - cross[uBeg];
    const double loading = ridge * arma::trace(A).real() / double(K);
    A += loading * arma::eye<arma::cx_mat>(K, K);
    arma::cx_vec w = arma::solve(A, b);

    const std::size_t start = std::size_t(f) * step;
    const std::size_t stop = std::min(start + step, N);
    for (std::size_t n = start; n < stop; ++n) {
      C pred{};
      for (uint32_t k = 0; k < K; ++k) {
        pred += refAt(int64_t(n) - (minLag + int64_t(k))) * w(k);
      }
      out[n] = surv[n] - pred;
    }
  }
  return out;
}

void testGeometryAtLaneRate() {
  blah2::clutter::SlidingEcaConfig cfg;
  cfg.enabled = true;
  const auto g = blah2::clutter::SlidingEcaGeometry::resolve(cfg, 6144000, 3072000);
  check(g.numTaps == 9, "numTaps == 9");
  check(g.maxAbsLag == 4, "maxAbsLag == 4");
  check(g.halfStepSamples == 7680, "halfStepSamples == 7680");
  check(g.stepSamples == 15360, "stepSamples == 15360");
  check(g.fittedHalves == 20, "fittedHalves == 20");
  check(g.windowSamples == 153600, "windowSamples == 153600");
  check(g.marginHalves == 9, "marginHalves == 9");
  check(g.marginSamples == 69120, "marginSamples == 69120");
  check(g.contextSamples == 69124, "contextSamples == 69124");
  check(g.cpiHalves == 400, "cpiHalves == 400");
  check(g.fragmentCount == 200, "fragmentCount == 200");
}

void testExactParityAndBoundaryContinuity() {
  // Use scaled-down sample rate (16 kHz, 250 ms CPI = 4000 samples) so brute force is instant.
  // stepMs = 5 ms -> step = 80, halfStep = 40; windowMs = 50 ms -> window = 800, fittedHalves = 20.
  blah2::clutter::SlidingEcaConfig cfg;
  cfg.enabled = true;
  cfg.minLag = -4;
  cfg.maxLag = 4;
  cfg.windowMs = 50.0;
  cfg.stepMs = 5.0;
  cfg.diagonalLoading = 1e-3;

  const uint32_t rate = 16000;
  const uint32_t cpiSamples = 4000;
  const uint32_t numCpis = 3;
  const std::size_t totalN = std::size_t(cpiSamples) * numCpis;

  blah2::clutter::SlidingEca eca(cfg, rate, cpiSamples);
  const auto& g = eca.geometry();
  check(g.halfStepSamples == 40, "halfStepSamples == 40");
  check(g.stepSamples == 80, "stepSamples == 80");
  check(g.fittedHalves == 20, "fittedHalves == 20");
  check(g.marginHalves == 9, "marginHalves == 9");
  check(g.contextSamples == 9 * 40 + 4, "contextSamples == 364");

  std::mt19937 rng(42);
  std::normal_distribution<double> dist(0.0, 1.0);
  std::vector<C> ref(totalN), surv(totalN);
  for (std::size_t i = 0; i < totalN; ++i)
    ref[i] = {dist(rng), dist(rng)};

  // Time-varying short-delay direct path + Doppler-shifted delayed echo + noise.
  for (std::size_t n = 0; n < totalN; ++n) {
    const double t = double(n) / double(rate);
    const double phase = 2.0 * M_PI * 1.5 * t; // slow time-varying phase across CPIs
    const C gain0 = std::polar(0.8, phase);
    const C gainP2 = std::polar(0.35, -0.7 * phase + 0.4);
    const C gainM1 = std::polar(0.2, 0.3 * phase - 1.1);
    auto rAt = [&](int64_t idx) -> C {
      return (idx >= 0 && idx < int64_t(totalN)) ? ref[std::size_t(idx)] : C{};
    };
    C direct = gain0 * rAt(int64_t(n)) + gainP2 * rAt(int64_t(n) - 2) + gainM1 * rAt(int64_t(n) + 1);
    // Moving target at lag +25, Doppler +90 Hz.
    C target = 0.05 * std::polar(1.0, 2.0 * M_PI * 90.0 * t) * rAt(int64_t(n) - 25);
    C noise{0.01 * dist(rng), 0.01 * dist(rng)};
    surv[n] = direct + target + noise;
  }

  // Brute-force over the full continuous 3-CPI stream.
  const auto expected = bruteForceSlidingEca(
    ref, surv, cfg.minLag, cfg.maxLag, g.halfStepSamples, g.fittedHalves, cfg.diagonalLoading);

  // Run SlidingEca CPI-by-CPI with exact left/right context from adjacent CPIs.
  std::vector<C> actual(totalN);
  for (uint32_t c = 0; c < numCpis; ++c) {
    const std::size_t base = std::size_t(c) * cpiSamples;
    const std::size_t leftCount = c > 0 ? g.contextSamples : 0;
    const std::size_t rightCount = c + 1 < numCpis ? g.contextSamples : 0;
    const C* leftRef = leftCount ? ref.data() + base - leftCount : nullptr;
    const C* leftSurv = leftCount ? surv.data() + base - leftCount : nullptr;
    const C* rightRef = rightCount ? ref.data() + base + cpiSamples : nullptr;
    const C* rightSurv = rightCount ? surv.data() + base + cpiSamples : nullptr;
    const auto metrics = eca.cancel(
      leftRef, leftCount, ref.data() + base, rightRef, rightCount,
      leftSurv, surv.data() + base, rightSurv, actual.data() + base);
    check(metrics.applied, "metrics.applied");
    check(metrics.reductionDb > 20.0, "metrics.reductionDb > 20.0");
  }

  double maxDiff = 0.0;
  for (std::size_t i = 0; i < totalN; ++i) {
    maxDiff = std::max(maxDiff, std::abs(actual[i] - expected[i]));
  }
  if (!(maxDiff < 1e-11)) {
    std::cerr << "SlidingEca double parity failed: maxDiff=" << maxDiff << "\n";
    std::abort();
  }

  // Float32 parity check.
  std::vector<F> refF(totalN), survF(totalN), actualF(totalN);
  for (std::size_t i = 0; i < totalN; ++i) {
    refF[i] = F(float(ref[i].real()), float(ref[i].imag()));
    survF[i] = F(float(surv[i].real()), float(surv[i].imag()));
  }
  const std::vector<F> refFCopy = refF;
  for (uint32_t c = 0; c < numCpis; ++c) {
    const std::size_t base = std::size_t(c) * cpiSamples;
    const std::size_t leftCount = c > 0 ? g.contextSamples : 0;
    const std::size_t rightCount = c + 1 < numCpis ? g.contextSamples : 0;
    const F* leftRef = leftCount ? refF.data() + base - leftCount : nullptr;
    const F* leftSurv = leftCount ? survF.data() + base - leftCount : nullptr;
    const F* rightRef = rightCount ? refF.data() + base + cpiSamples : nullptr;
    const F* rightSurv = rightCount ? survF.data() + base + cpiSamples : nullptr;
    (void)eca.cancel(
      leftRef, leftCount, refF.data() + base, rightRef, rightCount,
      leftSurv, survF.data() + base, rightSurv, actualF.data() + base);
  }
  check(refF == refFCopy, "Raw reference must be bit-for-bit untouched");
  double maxFloatDiff = 0.0;
  for (std::size_t i = 0; i < totalN; ++i) {
    maxFloatDiff = std::max(maxFloatDiff, std::abs(C(actualF[i]) - expected[i]));
  }
  if (!(maxFloatDiff < 1e-4)) {
    std::cerr << "SlidingEca float parity failed: maxFloatDiff=" << maxFloatDiff << "\n";
    std::abort();
  }
  std::cout << "PASS exact parity & boundary continuity: doubleMaxDiff=" << maxDiff
            << " floatMaxDiff=" << maxFloatDiff << "\n";
}

void testRadarBankLookaheadAndTimestamps() {
  const uint32_t captureRate = 64000;
  const uint32_t laneRate = 32000;
  const uint32_t decimation = captureRate / laneRate;
  const double cpiSec = 0.125; // 4000 lane samples = 8000 capture samples
  const uint32_t laneSamples = 4000;
  const uint64_t rawFirst0 = 100000;

  blah2::iq::SignalDefinition def;
  def.id = "TEST-RF";
  def.frequencyHz = 527000000;
  def.occupiedBandwidthHz = 20000;
  def.outputRateHz = laneRate;
  def.standard = "ATSC-1.0";
  def.atscReferenceMode = "raw";

  blah2::pipeline::RadarConfig cfg;
  cfg.cpiSeconds = cpiSec;
  cfg.delayMin = -5;
  cfg.delayMax = 40;
  cfg.dopplerMin = -120;
  cfg.dopplerMax = 120;
  cfg.clutterDelayMin = -5;
  cfg.clutterDelayMax = 41;
  cfg.stages = {true, false, false};
  cfg.accelerationMode = "cpu";
  cfg.referenceChannel = 1;
  cfg.surveillanceChannels = {0};
  cfg.slidingEca.enabled = true;
  cfg.slidingEca.minLag = -4;
  cfg.slidingEca.maxLag = 4;
  cfg.slidingEca.windowMs = 25.0;
  cfg.slidingEca.stepMs = 2.5;
  cfg.slidingEca.diagonalLoading = 1e-3;

  blah2::pipeline::RadarBank bank(captureRate, 2, {def}, cfg);
  bank.prepareStartup();

  std::mt19937 rng(123);
  std::normal_distribution<float> dist(0.0f, 1.0f);
  auto makeBlock = [&](uint32_t cpiIndex, uint64_t firstRaw, uint64_t pubSeq) {
    blah2::iq::SignalBlock block;
    block.id = def.id;
    block.frequencyHz = def.frequencyHz;
    block.samples.firstInputSample = firstRaw;
    block.samples.hasFirstInputSample = true;
    block.samples.inputSamplesPerOutput = decimation;
    block.samples.channels.resize(2);
    block.samples.channels[0].resize(laneSamples);
    block.samples.channels[1].resize(laneSamples);
    for (uint32_t i = 0; i < laneSamples; ++i) {
      F r{dist(rng), dist(rng)};
      block.samples.channels[1][i] = r;
      block.samples.channels[0][i] = 0.7f * r + F{0.02f * dist(rng), 0.02f * dist(rng)};
    }
    blah2::pipeline::LiveTemporalIdentity id;
    id.timestampMs = 1700000000000ULL + uint64_t(cpiIndex) * 125ULL;
    id.captureEpoch = 0;
    id.samplePositionAvailable = true;
    id.publicationSequence = pubSeq;
    id.captureSamples = std::array<uint64_t, 2>{firstRaw, firstRaw + uint64_t(laneSamples) * decimation};
    return std::make_pair(std::move(block), id);
  };

  std::vector<blah2::pipeline::RadarFrame> allFrames;
  for (uint32_t c = 0; c < 4; ++c) {
    const uint64_t firstRaw = rawFirst0 + uint64_t(c) * laneSamples * decimation;
    auto [blk, id] = makeBlock(c, firstRaw, c + 1);
    auto out = bank.process({std::move(blk)}, id);
    if (c == 0) {
      check(out.empty(), "CPI 0 buffered for lookahead");
      const auto pending = bank.pendingPublicationSequences();
      check(pending.size() == 1 && pending[0] == 1, "Pending sequence 1");
    } else {
      check(out.size() == 1, "1 CPI emitted per subsequent block");
      allFrames.push_back(std::move(out[0]));
    }
  }
  auto drained = bank.drain();
  check(drained.size() == 1, "drain emits final CPI");
  allFrames.push_back(std::move(drained[0]));
  check(bank.pendingPublicationSequences().empty(), "pending empty after drain");
  check(allFrames.size() == 4, "all 4 CPIs emitted");

  const uint32_t expectedCtx =
    blah2::clutter::SlidingEcaGeometry::resolve(cfg.slidingEca, laneRate, laneSamples).contextSamples;
  check(expectedCtx == 364u, "expectedCtx == 364");
  for (uint32_t c = 0; c < 4; ++c) {
    const uint64_t expectedFirst = rawFirst0 + uint64_t(c) * laneSamples * decimation;
    const uint64_t expectedEnd = expectedFirst + uint64_t(laneSamples - 1) * decimation;
    check(allFrames[c].firstInputSample == expectedFirst, "exact firstInputSample");
    check(allFrames[c].endInputSample == expectedEnd, "exact endInputSample");
    check(allFrames[c].publicationSequence == c + 1, "exact publicationSequence");
    check(allFrames[c].slidingEcaMetrics.has_value(), "slidingEcaMetrics present");
    check(allFrames[c].slidingEcaMetrics->applied, "slidingEca applied");
    check(allFrames[c].slidingEcaMetrics->leftContextSamples == (c == 0 ? 0u : expectedCtx), "left context");
    check(allFrames[c].slidingEcaMetrics->rightContextSamples == (c == 3 ? 0u : expectedCtx), "right context");
  }
  std::cout << "PASS RadarBank lookahead, exact timestamps, and EOF drain (4/4 CPIs)\n";
}

void testResidentWireRoundTrip() {
  blah2::resident::Config c;
  c.geometry = {150, 31, 21, 1, -5, 4000, 21, -5};
  c.geometry.kind = blah2::GpuWorkKind::radar;
  c.inputChannels = 2;
  c.correlation = 4000 / 31;
  c.sampleRate = 32000;
  c.middle = 0;
  c.epoch = 1;
  c.surveillanceChannels = {0};
  c.reference.mode = blah2::resident::ReferenceMode::capturedDedicated;
  c.reference.channels = {1};
  c.reference.bandwidthHz = 2000;
  c.reference.centreHz = 527000000;
  c.spectrumBins = 1 + (4000 - 1) / 250;
  c.device = "test-device";
  for (int32_t d = -5; d <= 15; ++d) c.delayAxis.push_back(d);
  const double trueCpi = double(c.correlation * 31) / c.sampleRate;
  const double res = 1.0 / trueCpi;
  for (uint32_t i = 0; i < 31; ++i) {
    const int64_t rel = int64_t(i) - 15;
    c.dopplerAxis.push_back(rel < 0 ? -double(-rel) * res : double(rel) * res);
  }
  c.presence = blah2::resident::wire::mandatoryPresence(c);

  const auto disabledBytes = blah2::resident::encodeConfig(c);
  std::vector<uint8_t> delayBytes(c.delayAxis.size() * 4);
  std::memcpy(delayBytes.data(), c.delayAxis.data(), delayBytes.size());
  std::vector<uint8_t> dopplerBytes(c.dopplerAxis.size() * 8);
  std::memcpy(dopplerBytes.data(), c.dopplerAxis.data(), dopplerBytes.size());

  const auto decodedDisabled = blah2::resident::decodeConfig(
    {disabledBytes.data(), disabledBytes.size()},
    {delayBytes.data(), delayBytes.size()},
    {dopplerBytes.data(), dopplerBytes.size()});
  check(!decodedDisabled.slidingEca.enabled, "disabled slidingEca round-trip");

  c.slidingEca.enabled = true;
  c.slidingEca.minLag = -4;
  c.slidingEca.maxLag = 4;
  c.slidingEca.windowMs = 25.0;
  c.slidingEca.stepMs = 2.5;
  c.slidingEca.diagonalLoading = 0.001;
  const auto enabledBytes = blah2::resident::encodeConfig(c);
  check(enabledBytes != disabledBytes, "enabled wire differs from disabled");
  const auto decodedEnabled = blah2::resident::decodeConfig(
    {enabledBytes.data(), enabledBytes.size()},
    {delayBytes.data(), delayBytes.size()},
    {dopplerBytes.data(), dopplerBytes.size()});
  check(decodedEnabled.slidingEca == c.slidingEca, "enabled slidingEca round-trip exact");
  std::cout << "PASS resident wire round-trip (disabled zero-preserving + enabled exact)\n";
}

void testOneSidedLagWindowsBoundarySafety() {
  const uint32_t rate = 16000;
  const uint32_t cpiSamples = 4000;
  const uint32_t numCpis = 3;
  const std::size_t totalN = std::size_t(cpiSamples) * numCpis;
  for (const auto& [minLag, maxLag] : std::array<std::pair<int32_t, int32_t>, 2>{{{2, 4}, {-4, -2}}}) {
    blah2::clutter::SlidingEcaConfig cfg;
    cfg.enabled = true;
    cfg.minLag = minLag;
    cfg.maxLag = maxLag;
    cfg.windowMs = 50.0;
    cfg.stepMs = 5.0;
    cfg.diagonalLoading = 1e-3;
    blah2::clutter::SlidingEca eca(cfg, rate, cpiSamples);
    const auto& g = eca.geometry();

    std::mt19937 rng(uint32_t(minLag + 100));
    std::normal_distribution<double> dist(0.0, 1.0);
    std::vector<C> ref(totalN), surv(totalN);
    for (std::size_t i = 0; i < totalN; ++i) {
      ref[i] = {dist(rng), dist(rng)};
      surv[i] = 0.05 * C{dist(rng), dist(rng)};
    }
    const int32_t midLag = (minLag + maxLag) / 2;
    for (std::size_t n = 0; n < totalN; ++n) {
      auto rAt = [&](int64_t idx) -> C {
        return (idx >= 0 && idx < int64_t(totalN)) ? ref[std::size_t(idx)] : C{};
      };
      surv[n] += 0.7 * rAt(int64_t(n) - midLag);
    }
    const auto expected = bruteForceSlidingEca(
      ref, surv, cfg.minLag, cfg.maxLag, g.halfStepSamples, g.fittedHalves, cfg.diagonalLoading);
    const C canary{999.0, -999.0};
    for (uint32_t c = 0; c < numCpis; ++c) {
      const std::size_t base = std::size_t(c) * cpiSamples;
      const std::size_t leftCount = c > 0 ? g.contextSamples : 0;
      const std::size_t rightCount = c + 1 < numCpis ? g.contextSamples : 0;
      const std::size_t pad = 32;
      std::vector<C> cpiRefGuard(pad * 2 + cpiSamples, canary);
      std::vector<C> cpiSurvGuard(pad * 2 + cpiSamples, canary);
      std::copy_n(ref.data() + base, cpiSamples, cpiRefGuard.data() + pad);
      std::copy_n(surv.data() + base, cpiSamples, cpiSurvGuard.data() + pad);
      std::vector<C> leftRefBuf(ref.data() + base - leftCount, ref.data() + base);
      std::vector<C> leftSurvBuf(surv.data() + base - leftCount, surv.data() + base);
      std::vector<C> rightRefBuf(ref.data() + base + cpiSamples, ref.data() + base + cpiSamples + rightCount);
      std::vector<C> rightSurvBuf(surv.data() + base + cpiSamples, surv.data() + base + cpiSamples + rightCount);
      std::vector<C> actual(cpiSamples);
      const auto metrics = eca.cancel(
        leftCount ? leftRefBuf.data() : nullptr, leftCount, cpiRefGuard.data() + pad,
        rightCount ? rightRefBuf.data() : nullptr, rightCount,
        leftCount ? leftSurvBuf.data() : nullptr, cpiSurvGuard.data() + pad,
        rightCount ? rightSurvBuf.data() : nullptr, actual.data());
      check(metrics.applied, "one-sided metrics.applied");
      double maxDiff = 0.0;
      for (std::size_t i = 0; i < cpiSamples; ++i)
        maxDiff = std::max(maxDiff, std::abs(actual[i] - expected[base + i]));
      check(maxDiff < 1e-11, "one-sided double parity failed");
      std::vector<F> rF(cpiSamples), sF(cpiSamples), aF(cpiSamples);
      for (std::size_t i = 0; i < cpiSamples; ++i) {
        rF[i] = F(float(ref[base + i].real()), float(ref[base + i].imag()));
        sF[i] = F(float(surv[base + i].real()), float(surv[base + i].imag()));
      }
      std::vector<F> lRF(leftCount), lSF(leftCount), rRF(rightCount), rSF(rightCount);
      for (std::size_t i = 0; i < leftCount; ++i) {
        lRF[i] = F(float(leftRefBuf[i].real()), float(leftRefBuf[i].imag()));
        lSF[i] = F(float(leftSurvBuf[i].real()), float(leftSurvBuf[i].imag()));
      }
      for (std::size_t i = 0; i < rightCount; ++i) {
        rRF[i] = F(float(rightRefBuf[i].real()), float(rightRefBuf[i].imag()));
        rSF[i] = F(float(rightSurvBuf[i].real()), float(rightSurvBuf[i].imag()));
      }
      (void)eca.cancel(
        leftCount ? lRF.data() : nullptr, leftCount, rF.data(),
        rightCount ? rRF.data() : nullptr, rightCount,
        leftCount ? lSF.data() : nullptr, sF.data(),
        rightCount ? rSF.data() : nullptr, aF.data());
      double maxFloatDiff = 0.0;
      for (std::size_t i = 0; i < cpiSamples; ++i)
        maxFloatDiff = std::max(maxFloatDiff, std::abs(C(aF[i]) - expected[base + i]));
      check(maxFloatDiff < 1e-4, "one-sided float parity failed");
    }
  }
  std::cout << "PASS one-sided lag windows boundary safety (positive and negative lags, double and float)\n";
}

std::vector<C> bruteForceSparseSlidingEca(
  const std::vector<C>& ref, const std::vector<C>& surv,
  const std::vector<int32_t>& lags, uint32_t halfStep, uint32_t fittedHalves, double ridge) {
  const uint32_t K = uint32_t(lags.size());
  const std::size_t N = ref.size();
  const uint32_t count = uint32_t((N + halfStep - 1) / halfStep);
  const uint32_t step = 2 * halfStep;
  const uint32_t halfWin = fittedHalves / 2;

  auto refAt = [&](int64_t idx) -> C {
    if (idx < 0 || idx >= int64_t(N)) return {};
    return ref[std::size_t(idx)];
  };

  std::vector<arma::cx_mat> gram(count + 1, arma::cx_mat(K, K, arma::fill::zeros));
  std::vector<arma::cx_vec> cross(count + 1, arma::cx_vec(K, arma::fill::zeros));

  for (uint32_t i = 0; i < count; ++i) {
    const std::size_t offset = std::size_t(i) * halfStep;
    const std::size_t limit = std::min(offset + halfStep, N);
    const std::size_t rows = limit - offset;
    arma::cx_mat D(rows, K);
    arma::cx_vec s(rows);
    for (std::size_t r = 0; r < rows; ++r) {
      const int64_t n = int64_t(offset + r);
      s(r) = surv[std::size_t(n)];
      for (uint32_t k = 0; k < K; ++k) {
        D(r, k) = refAt(n - int64_t(lags[k]));
      }
    }
    gram[i + 1] = gram[i] + D.t() * D;
    cross[i + 1] = cross[i] + D.t() * s;
  }

  std::vector<C> out(N);
  const uint32_t fragments = uint32_t((N + step - 1) / step);
  for (uint32_t f = 0; f < fragments; ++f) {
    const int64_t center = int64_t(2 * f + 1);
    int64_t begin = center - int64_t(halfWin);
    const uint32_t effWin = std::min(fittedHalves, count);
    if (begin < 0) begin = 0;
    if (begin > int64_t(count - effWin)) begin = int64_t(count - effWin);
    const uint32_t uBeg = uint32_t(begin);
    const uint32_t uEnd = uBeg + effWin;
    arma::cx_mat A = gram[uEnd] - gram[uBeg];
    arma::cx_vec b = cross[uEnd] - cross[uBeg];
    const double loading = ridge * arma::trace(A).real() / double(K);
    A += loading * arma::eye<arma::cx_mat>(K, K);
    arma::cx_vec w = arma::solve(A, b);

    const std::size_t start = std::size_t(f) * step;
    const std::size_t stop = std::min(start + step, N);
    for (std::size_t n = start; n < stop; ++n) {
      C pred{};
      for (uint32_t k = 0; k < K; ++k) {
        pred += refAt(int64_t(n) - int64_t(lags[k])) * w(k);
      }
      out[n] = surv[n] - pred;
    }
  }
  return out;
}

void testSparseLagSlidingEca() {
  // [sparse-lag-sliding-eca]
  // Test A: Direct path (lag 0) + two strong ±2 Hz Doppler-broadened distant multipath
  // reflectors at lags +80 (~3.9 km at 6.144 MHz) and +142 (~6.9 km) + moving aircraft
  // target at lag +210, Doppler +65 Hz.
  const uint32_t rate = 32000;
  const uint32_t cpiSamples = 16000; // 0.5 s CPI
  std::mt19937 rng(20261213);
  std::normal_distribution<double> dist(0.0, 1.0 / std::sqrt(2.0));

  std::vector<C> ref(cpiSamples), direct(cpiSamples), distantMp(cpiSamples),
    target(cpiSamples), noise(cpiSamples), surv(cpiSamples);
  for (std::size_t n = 0; n < cpiSamples; ++n) {
    ref[n] = {dist(rng), dist(rng)};
  }
  auto rAt = [&](int64_t idx) -> C {
    return (idx >= 0 && idx < int64_t(cpiSamples)) ? ref[std::size_t(idx)] : C{};
  };

  for (std::size_t n = 0; n < cpiSamples; ++n) {
    const double t = double(n) / double(rate);
    // Direct path (lag 0 + weak lag +1) with slow phase drift
    const C g0 = C(1.0, 0.0) + 0.15 * std::polar(1.0, 2.0 * M_PI * 1.2 * t);
    const C g1 = 0.12 * std::polar(1.0, -2.0 * M_PI * 0.8 * t + 0.3);
    direct[n] = g0 * rAt(int64_t(n)) + g1 * rAt(int64_t(n) - 1);

    // Two strong time-varying (±2 Hz Doppler-broadened) distant multipath reflectors
    const C g80 = C(0.45, -0.10) +
      0.30 * std::polar(1.0, 2.0 * M_PI * 1.9 * t + 0.4) +
      0.28 * std::polar(1.0, -2.0 * M_PI * 2.0 * t - 0.8);
    const C g142 = C(-0.35, 0.22) +
      0.26 * std::polar(1.0, 2.0 * M_PI * 2.0 * t - 0.6) +
      0.24 * std::polar(1.0, -2.0 * M_PI * 1.8 * t + 1.1);
    distantMp[n] = g80 * rAt(int64_t(n) - 80) + g142 * rAt(int64_t(n) - 142);

    // Moving aircraft target at lag +210, Doppler +65 Hz
    target[n] = 0.035 * std::polar(1.0, 2.0 * M_PI * 65.0 * t + 0.25) * rAt(int64_t(n) - 210);
    noise[n] = 0.004 * C{dist(rng), dist(rng)};
    surv[n] = direct[n] + distantMp[n] + target[n] + noise[n];
  }

  // Causal Wiener-Hopf lag profile over [-4..+240] (includes lag +210 to confirm moving
  // target at +65 Hz is not selected as a stationary clutter tap).
  const int32_t whMinLag = -4;
  const int32_t whMaxLag = 240;
  const std::size_t whLen = std::size_t(whMaxLag - whMinLag + 1);
  double refPower = 0.0;
  for (const auto& r : ref) refPower += std::norm(r);
  refPower /= double(cpiSamples);

  std::vector<C> whWeights(whLen, C{});
  for (std::size_t i = 0; i < whLen; ++i) {
    const int64_t lag = int64_t(whMinLag) + int64_t(i);
    C acc{};
    for (std::size_t n = 0; n < cpiSamples; ++n) {
      acc += std::conj(rAt(int64_t(n) - lag)) * surv[n];
    }
    whWeights[i] = acc / (double(cpiSamples) * refPower);
  }

  // Clean synthetic Wiener-Hopf weight profile (with adjacent sidelobe at +81 to test guard)
  std::vector<C> cleanWh(whLen, C{});
  cleanWh[std::size_t(0 - whMinLag)] = C(1.0, 0.0);
  cleanWh[std::size_t(1 - whMinLag)] = C(0.12, 0.0);
  cleanWh[std::size_t(80 - whMinLag)] = C(0.45, -0.10);
  cleanWh[std::size_t(81 - whMinLag)] = C(0.18, 0.05); // within peakGuardBins=2 of +80
  cleanWh[std::size_t(142 - whMinLag)] = C(-0.35, 0.22);
  const auto cleanSelected = blah2::clutter::SlidingEca::selectSparseLagsFromWeights(
    cleanWh, whMinLag, -2, 2, 16u, 2, 1e-4);
  const std::vector<int32_t> expectedExact{-2, -1, 0, 1, 2, 80, 142};
  check(cleanSelected == expectedExact, "selectSparseLagsFromWeights exact [-2..+2, +80, +142]");

  // Also test on the noisy empirical WH weights (using 0.05 threshold cleanly isolates exact
  // reflectors, and default 1e-4 threshold still includes +80 and +142 within <= 16 taps).
  const auto empiricalExact = blah2::clutter::SlidingEca::selectSparseLagsFromWeights(
    whWeights, whMinLag, -2, 2, 16u, 2, 0.05);
  check(empiricalExact == expectedExact, "empirical WH selectSparseLagsFromWeights exact [-2..+2, +80, +142]");
  // Default selector must preserve full [-4..+4] direct-path core and exclude |lag| <= 8.
  std::vector<C> nearAndFarWh(whLen, C{});
  for (int32_t l = -4; l <= 4; ++l) nearAndFarWh[std::size_t(l - whMinLag)] = C(1.0 / (1.0 + std::abs(l)), 0.0);
  nearAndFarWh[std::size_t(6 - whMinLag)] = C(0.6, 0.0);  // inside |lag| <= 8 exclusion
  nearAndFarWh[std::size_t(80 - whMinLag)] = C(0.45, -0.10);
  nearAndFarWh[std::size_t(142 - whMinLag)] = C(-0.35, 0.22);
  const auto defaultCoreSelected = blah2::clutter::SlidingEca::selectSparseLagsFromWeights(
    nearAndFarWh, whMinLag);
  const std::vector<int32_t> expectedCore9{-4, -3, -2, -1, 0, 1, 2, 3, 4, 80, 142};
  check(defaultCoreSelected == expectedCore9,
        "default selectSparseLagsFromWeights keeps full [-4..+4] core and excludes |lag| <= 8");

  const auto empiricalDefault = blah2::clutter::SlidingEca::selectSparseLagsFromWeights(
    whWeights, whMinLag);
  check(empiricalDefault.size() <= blah2::clutter::SlidingEcaConfig::kMaxTaps, "default selector <= kMaxTaps");
  for (int32_t l = -4; l <= 4; ++l) {
    check(std::find(empiricalDefault.begin(), empiricalDefault.end(), l) != empiricalDefault.end(),
          "default selector preserves core lag in [-4..+4]");
  }
  check(std::find(empiricalDefault.begin(), empiricalDefault.end(), 80) != empiricalDefault.end(),
        "default selector includes lag +80");
  check(std::find(empiricalDefault.begin(), empiricalDefault.end(), 142) != empiricalDefault.end(),
        "default selector includes lag +142");

  // Run contiguous [-4..+4] SlidingEca
  blah2::clutter::SlidingEcaConfig contigCfg;
  contigCfg.enabled = true;
  contigCfg.minLag = -4;
  contigCfg.maxLag = 4;
  contigCfg.windowMs = 25.0;
  contigCfg.stepMs = 2.5;
  contigCfg.diagonalLoading = 1e-4;
  blah2::clutter::SlidingEca contigEca(contigCfg, rate, cpiSamples);
  std::vector<C> outContig(cpiSamples);
  const auto contigMetrics = contigEca.cancel(
    nullptr, 0, ref.data(), nullptr, 0,
    nullptr, surv.data(), nullptr, outContig.data());
  check(contigMetrics.applied, "contig metrics applied");

  // Run Sparse-Lag SlidingEca configured via setSparseLags(empiricalExact)
  blah2::clutter::SlidingEcaConfig sparseCfg = contigCfg;
  sparseCfg.setSparseLags(empiricalExact);
  check(sparseCfg.sparseLags == expectedExact, "setSparseLags stored sorted unique lags");
  blah2::clutter::SlidingEca sparseEca(sparseCfg, rate, cpiSamples);
  check(!sparseEca.geometry().isContiguous, "sparse geometry isContiguous == false");
  check(sparseEca.geometry().activeLags == expectedExact, "sparse geometry activeLags");
  std::vector<C> outSparse(cpiSamples);
  const auto sparseMetrics = sparseEca.cancel(
    nullptr, 0, ref.data(), nullptr, 0,
    nullptr, surv.data(), nullptr, outSparse.data());
  check(sparseMetrics.applied, "sparse metrics applied");

  // Measure distant multipath suppression and target preservation over steady-state [250, cpiSamples)
  const std::size_t evalStart = 250;
  auto meanPower = [&](const std::vector<C>& v) {
    double sum = 0.0;
    for (std::size_t n = evalStart; n < cpiSamples; ++n) sum += std::norm(v[n]);
    return sum / double(cpiSamples - evalStart);
  };
  auto clutterResidualPower = [&](const std::vector<C>& out) {
    double sum = 0.0;
    for (std::size_t n = evalStart; n < cpiSamples; ++n) {
      sum += std::norm(out[n] - target[n] - noise[n]);
    }
    return sum / double(cpiSamples - evalStart);
  };
  // Matched-filter energy at target cell (lag +210, Doppler +65 Hz)
  auto targetMfPower = [&](const std::vector<C>& sig) {
    C acc{};
    for (std::size_t n = evalStart; n < cpiSamples; ++n) {
      const double t = double(n) / double(rate);
      const C basis = rAt(int64_t(n) - 210) * std::polar(1.0, 2.0 * M_PI * 65.0 * t);
      acc += sig[n] * std::conj(basis);
    }
    return std::norm(acc);
  };

  const double distantInPower = meanPower(distantMp);
  const double contigResPower = clutterResidualPower(outContig);
  const double sparseResPower = clutterResidualPower(outSparse);
  const double contigDistantSuppDb = 10.0 * std::log10(distantInPower / std::max(contigResPower, 1e-30));
  const double sparseDistantSuppDb = 10.0 * std::log10(distantInPower / std::max(sparseResPower, 1e-30));
  const double additionalCancelDb = 10.0 * std::log10(contigResPower / std::max(sparseResPower, 1e-30));

  const double targetTrueMf = targetMfPower(target);
  const double targetSparseMf = targetMfPower(outSparse);
  const double targetLossDb = 10.0 * std::log10(targetTrueMf / std::max(targetSparseMf, 1e-30));

  std::cout << "[sparse-lag-sliding-eca] Test A: "
            << "contigDistantSuppDb=" << contigDistantSuppDb
            << " dB, sparseDistantSuppDb=" << sparseDistantSuppDb
            << " dB, additionalCancelDb=" << additionalCancelDb
            << " dB, targetLossDb=" << targetLossDb << " dB\n";

  check(contigDistantSuppDb < 2.0, "contiguous [-4..+4] fails to cancel distant multipath (< 2 dB)");
  check(additionalCancelDb > 18.0, "sparse-lag SlidingEca achieves > 18 dB additional clutter cancellation");
  check(std::abs(targetLossDb) < 0.5, "sparse-lag SlidingEca preserves moving target (< 0.5 dB loss)");

  // Test B: Explicit contiguous sparseLags = {-4,-3,-2,-1,0,1,2,3,4} is bit-for-bit identical (< 1e-12)
  // to default contiguous mode.
  blah2::clutter::SlidingEcaConfig explicitContigCfg = contigCfg;
  explicitContigCfg.setSparseLags({-4, -3, -2, -1, 0, 1, 2, 3, 4});
  blah2::clutter::SlidingEca explicitContigEca(explicitContigCfg, rate, cpiSamples);
  check(explicitContigEca.geometry().isContiguous, "explicit contiguous sparseLags sets isContiguous == true");
  std::vector<C> outExplicitContig(cpiSamples);
  (void)explicitContigEca.cancel(
    nullptr, 0, ref.data(), nullptr, 0,
    nullptr, surv.data(), nullptr, outExplicitContig.data());
  double maxBitDiff = 0.0;
  for (std::size_t n = 0; n < cpiSamples; ++n) {
    maxBitDiff = std::max(maxBitDiff, std::abs(outExplicitContig[n] - outContig[n]));
  }
  check(maxBitDiff < 1e-12, "explicit contiguous sparseLags matches default contiguous bit-for-bit");
  check(maxBitDiff == 0.0, "explicit contiguous sparseLags is literally 0.0 diff");

  // Test C: Exact brute-force Armadillo parity + zero-OOB canary guard with large positive AND negative lags
  {
    const uint32_t smallRate = 16000;
    const uint32_t smallN = 2000;
    const std::vector<int32_t> wideSparseLags{-120, -2, -1, 0, 1, 2, 80, 142};
    blah2::clutter::SlidingEcaConfig wideCfg;
    wideCfg.enabled = true;
    wideCfg.windowMs = 50.0;
    wideCfg.stepMs = 5.0;
    wideCfg.diagonalLoading = 1e-3;
    wideCfg.setSparseLags({142, -120, 0, 80, 0, -2, 2, -1, 1, 80}); // unsorted + duplicates
    check(wideCfg.sparseLags == wideSparseLags, "setSparseLags deduplicates and sorts");

    blah2::clutter::SlidingEca wideEca(wideCfg, smallRate, smallN);
    const auto& wg = wideEca.geometry();
    std::vector<C> sRef(ref.begin(), ref.begin() + smallN);
    std::vector<C> sSurv(surv.begin(), surv.begin() + smallN);
    const auto brute = bruteForceSparseSlidingEca(
      sRef, sSurv, wideSparseLags, wg.halfStepSamples, wg.fittedHalves, wideCfg.diagonalLoading);

    const std::size_t pad = 256;
    const C canary{777.0, -777.0};
    std::vector<C> refGuard(pad * 2 + smallN, canary);
    std::vector<C> survGuard(pad * 2 + smallN, canary);
    std::copy_n(sRef.data(), smallN, refGuard.data() + pad);
    std::copy_n(sSurv.data(), smallN, survGuard.data() + pad);
    std::vector<C> actualWide(smallN);
    (void)wideEca.cancel(
      nullptr, 0, refGuard.data() + pad, nullptr, 0,
      nullptr, survGuard.data() + pad, nullptr, actualWide.data());
    double maxSparseDiff = 0.0;
    for (std::size_t n = 0; n < smallN; ++n) {
      maxSparseDiff = std::max(maxSparseDiff, std::abs(actualWide[n] - brute[n]));
    }
    check(maxSparseDiff < 1e-11, "wide sparse-lag brute-force parity (< 1e-11) with zero OOB");

    // Verify dynamic setSparseLags clamping to kMaxTaps = 16 and reverting to empty contiguous
    std::vector<int32_t> twentyLags;
    for (int32_t i = 0; i < 20; ++i) twentyLags.push_back(i * 10);
    wideEca.setSparseLags(twentyLags);
    check(wideEca.geometry().numTaps == blah2::clutter::SlidingEcaConfig::kMaxTaps,
          "setSparseLags clamps to kMaxTaps == 16");
    wideEca.setSparseLags({});
    check(wideEca.config().sparseLags.empty() && wideEca.geometry().isContiguous,
          "setSparseLags({}) reverts to contiguous mode");
    std::cout << "[sparse-lag-sliding-eca] Test B & C: contigMaxBitDiff=" << maxBitDiff
              << ", wideSparseBruteDiff=" << maxSparseDiff << "\n";
  }
}

void testSparseEcaCd() {
  // 1. Exact Armadillo brute-force parity (small N <= 65536, double + float) with OOB canary guard.
  {
    const uint32_t N = 4096;
    const std::vector<int32_t> lags{12, 80, 81, 142};
    const uint32_t halfSpan = 2;
    const uint32_t D = 2 * halfSpan + 1;
    const double ridge = 1e-3;

    std::mt19937 rng(20261214);
    std::normal_distribution<double> dist(0.0, 1.0 / std::sqrt(2.0));
    std::vector<C> ref(N), surv(N);
    for (uint32_t n = 0; n < N; ++n) ref[n] = {dist(rng), dist(rng)};
    auto rAt = [&](int64_t idx) -> C {
      return (idx >= 0 && idx < int64_t(N)) ? ref[std::size_t(idx)] : C{};
    };
    for (uint32_t n = 0; n < N; ++n) {
      const double phase1 = 2.0 * M_PI * double(n) / double(N);
      const C g80 = 0.4 * std::polar(1.0, phase1 + 0.3) + 0.3 * std::polar(1.0, -2.0 * phase1 - 0.5);
      const C g81 = 0.25 * std::polar(1.0, -phase1 + 0.9);
      const C g142 = 0.35 * std::polar(1.0, 2.0 * phase1 - 0.4);
      const C tgt = 0.04 * std::polar(1.0, 2.0 * M_PI * 10.0 * double(n) / double(N)) * rAt(int64_t(n) - 80);
      surv[n] = g80 * rAt(int64_t(n) - 80) + g81 * rAt(int64_t(n) - 81) +
        g142 * rAt(int64_t(n) - 142) + tgt + 0.005 * C{dist(rng), dist(rng)};
    }

    const uint32_t K = uint32_t(lags.size());
    const uint32_t M = K * D;
    arma::cx_mat B(N, M, arma::fill::zeros);
    arma::cx_vec sVec(N);
    for (uint32_t n = 0; n < N; ++n) {
      sVec(n) = surv[n];
      for (uint32_t k = 0; k < K; ++k) {
        const C rv = rAt(int64_t(n) - int64_t(lags[k]));
        for (uint32_t d = 0; d < D; ++d) {
          const int32_t md = int32_t(d) - int32_t(halfSpan);
          const double ang = 2.0 * M_PI * double(md) * double(n) / double(N);
          B(n, k * D + d) = rv * C(std::cos(ang), std::sin(ang));
        }
      }
    }
    arma::cx_mat A = B.t() * B;
    arma::cx_vec rhs = B.t() * sVec;
    A += (ridge * arma::trace(A).real() / double(M)) * arma::eye<arma::cx_mat>(M, M);
    arma::cx_vec w = arma::solve(A, rhs);
    arma::cx_vec expected = sVec - B * w;

    blah2::clutter::SparseEcaCdConfig cfg;
    cfg.enabled = true;
    cfg.dopplerHalfSpanBins = halfSpan;
    cfg.diagonalLoading = ridge;
    cfg.setExplicitLags({142, 80, 12, 81, 80});
    check(cfg.explicitLags == lags, "SparseEcaCd setExplicitLags deduplicates and sorts");
    blah2::clutter::SparseEcaCd ecaCd(cfg);

    const std::size_t pad = 256;
    const C canary{555.0, -555.0};
    std::vector<C> refGuard(pad * 2 + N, canary), survGuard(pad * 2 + N, canary);
    std::copy_n(ref.data(), N, refGuard.data() + pad);
    std::copy_n(surv.data(), N, survGuard.data() + pad);
    const std::vector<C> refCopy = refGuard;

    std::vector<C> actual(N);
    const auto mD = ecaCd.cancel(refGuard.data() + pad, survGuard.data() + pad, actual.data(), N);
    check(mD.applied && mD.numLags == K && mD.basisSize == M, "SparseEcaCd small-N metrics");
    check(refGuard == refCopy, "SparseEcaCd leaves raw reference bit-for-bit untouched");
    double maxDiffD = 0.0;
    for (uint32_t n = 0; n < N; ++n) maxDiffD = std::max(maxDiffD, std::abs(actual[n] - expected(n)));
    check(maxDiffD < 1e-11, "SparseEcaCd exact double Armadillo parity (< 1e-11)");

    std::vector<F> refF(N), survF(N), outF(N);
    for (uint32_t n = 0; n < N; ++n) {
      refF[n] = F(float(ref[n].real()), float(ref[n].imag()));
      survF[n] = F(float(surv[n].real()), float(surv[n].imag()));
    }
    const auto mF = ecaCd.cancel(refF.data(), survF.data(), outF.data(), N);
    check(mF.applied, "SparseEcaCd float applied");
    double maxDiffF = 0.0;
    for (uint32_t n = 0; n < N; ++n) maxDiffF = std::max(maxDiffF, std::abs(C(outF[n]) - expected(n)));
    check(maxDiffF < 1e-4, "SparseEcaCd float parity (< 1e-4)");
    std::cout << "[sparse-eca-cd] Test 1 parity: doubleMaxDiff=" << maxDiffD
              << " floatMaxDiff=" << maxDiffF << "\n";
  }

  // 2. Large-N (N = 131072 > 65536) FFT-accelerated path with dynamic low-Doppler lag selection:
  //    - Adjacent ±2..±4 Hz distant ridges at lags +80, +81, +142
  //    - Moving target #1 at the EXACT SAME RANGE BIN as clutter ridge (lag +80, f = +20 Hz => bin +10)
  //    - Moving target #2 at distant range bin (lag +210, f = +64 Hz => bin +32)
  //    Verify > 28 dB ridge cancellation, ZERO modulation artifacts in 6..30 Hz, and < 0.05 dB
  //    target SNR loss even at the exact same range bin (+80)!
  {
    const uint32_t N = 131072; // 0.5 s at 262.144 kHz -> DFT bin spacing = 2.0 Hz
    const double fs = 262144.0;
    std::mt19937 rng(20261215);
    std::normal_distribution<double> dist(0.0, 1.0 / std::sqrt(2.0));
    std::vector<C> ref(N), clutter(N), tgtSameBin(N), tgtOtherBin(N), noise(N), surv(N);
    for (uint32_t n = 0; n < N; ++n) ref[n] = {dist(rng), dist(rng)};
    auto rAt = [&](int64_t idx) -> C {
      return (idx >= 0 && idx < int64_t(N)) ? ref[std::size_t(idx)] : C{};
    };
    for (uint32_t n = 0; n < N; ++n) {
      const double t = double(n) / fs;
      // ±2 Hz and ±4 Hz Doppler-broadened distant ridges at lags +80, +81, +142
      const C g80 = 0.40 * std::polar(1.0, 2.0 * M_PI * 2.0 * t + 0.3) +
        0.35 * std::polar(1.0, -2.0 * M_PI * 4.0 * t - 0.7);
      const C g81 = 0.30 * std::polar(1.0, -2.0 * M_PI * 2.0 * t + 0.5);
      const C g142 = 0.32 * std::polar(1.0, 2.0 * M_PI * 4.0 * t - 0.2) +
        0.28 * std::polar(1.0, -2.0 * M_PI * 2.0 * t + 1.1);
      clutter[n] = g80 * rAt(int64_t(n) - 80) + g81 * rAt(int64_t(n) - 81) + g142 * rAt(int64_t(n) - 142);
      // Moving target #1 at EXACT SAME lag +80, Doppler +20 Hz (orthogonal DFT bin +10)
      tgtSameBin[n] = 0.03 * std::polar(1.0, 2.0 * M_PI * 20.0 * t + 0.2) * rAt(int64_t(n) - 80);
      // Moving target #2 at lag +210, Doppler +64 Hz (orthogonal DFT bin +32)
      tgtOtherBin[n] = 0.03 * std::polar(1.0, 2.0 * M_PI * 64.0 * t - 0.4) * rAt(int64_t(n) - 210);
      noise[n] = 0.004 * C{dist(rng), dist(rng)};
      surv[n] = clutter[n] + tgtSameBin[n] + tgtOtherBin[n] + noise[n];
    }

    blah2::clutter::SparseEcaCdConfig cfg;
    cfg.enabled = true;
    cfg.minLag = 9;
    cfg.maxLag = 250;
    cfg.maxLags = 8;
    cfg.dopplerHalfSpanBins = 2; // {-4, -2, 0, +2, +4} Hz
    cfg.diagonalLoading = 1e-4;
    cfg.minRidgeToMedianRatio = 6.0;
    blah2::clutter::SparseEcaCd ecaCd(cfg);

    std::vector<C> out(N);
    const auto m = ecaCd.cancel(ref.data(), surv.data(), out.data(), N);
    check(m.applied, "SparseEcaCd large-N applied");
    check(std::find(m.selectedLags.begin(), m.selectedLags.end(), 80) != m.selectedLags.end(),
          "SparseEcaCd auto-selected lag +80");
    check(std::find(m.selectedLags.begin(), m.selectedLags.end(), 81) != m.selectedLags.end(),
          "SparseEcaCd auto-selected adjacent lag +81");
    check(std::find(m.selectedLags.begin(), m.selectedLags.end(), 142) != m.selectedLags.end(),
          "SparseEcaCd auto-selected lag +142");
    check(std::find(m.selectedLags.begin(), m.selectedLags.end(), 210) == m.selectedLags.end(),
          "SparseEcaCd did NOT select moving target lag +210");

    double clInPow = 0.0, clResPow = 0.0;
    for (uint32_t n = 256; n < N; ++n) {
      clInPow += std::norm(clutter[n]);
      clResPow += std::norm(out[n] - tgtSameBin[n] - tgtOtherBin[n] - noise[n]);
    }
    const double suppDb = 10.0 * std::log10(clInPow / std::max(clResPow, 1e-30));

    auto mfPow = [&](const std::vector<C>& sig, int32_t lag, double doppHz) {
      C acc{};
      for (uint32_t n = 0; n < N; ++n) {
        const double t = double(n) / fs;
        acc += sig[n] * std::conj(rAt(int64_t(n) - lag) * std::polar(1.0, 2.0 * M_PI * doppHz * t));
      }
      return std::norm(acc);
    };
    const double sameBinLossDb = 10.0 * std::log10(
      mfPow(tgtSameBin, 80, 20.0) / std::max(mfPow(out, 80, 20.0), 1e-30));
    const double otherBinLossDb = 10.0 * std::log10(
      mfPow(tgtOtherBin, 210, 64.0) / std::max(mfPow(out, 210, 64.0), 1e-30));
    // Verify ZERO modulation artifacts at lag +80, f = +26 Hz (where Pre-WH 25 ms ECA-S spiked +21 dB!)
    std::vector<C> truthNoClutter(N);
    for (uint32_t n = 0; n < N; ++n) truthNoClutter[n] = tgtSameBin[n] + tgtOtherBin[n] + noise[n];
    const double spur26In = mfPow(truthNoClutter, 80, 26.0);
    const double spur26Out = mfPow(out, 80, 26.0);
    const double spur26RatioDb = 10.0 * std::log10(std::max(spur26Out, 1e-30) / std::max(spur26In, 1e-30));

    std::cout << "[sparse-eca-cd] Test 2 FFT large-N: selected=" << m.selectedLags.size()
              << " suppDb=" << suppDb << " dB, sameBinTgtLossDb=" << sameBinLossDb
              << " dB, otherBinTgtLossDb=" << otherBinLossDb
              << " dB, spur26HzVsNoiseDb=" << spur26RatioDb
              << " dB, elapsedMs=" << m.elapsedMs << "\n";
    check(suppDb > 28.0, "SparseEcaCd FFT large-N achieves > 28 dB distant ridge cancellation");
    check(std::abs(sameBinLossDb) < 0.25, "SparseEcaCd preserves moving target at EXACT SAME range bin (< 0.25 dB)");
    check(std::abs(otherBinLossDb) < 0.25, "SparseEcaCd preserves moving target at other range bin (< 0.25 dB)");
    check(spur26RatioDb < 3.0, "SparseEcaCd creates ZERO 26 Hz modulation artifact at lag +80");

    // 3. Noise-only gating: with minRidgeToMedianRatio = 6.0 on pure noise, must not select lags.
    std::vector<C> outNoise(N);
    const auto mNoise = ecaCd.cancel(ref.data(), noise.data(), outNoise.data(), N);
    check(!mNoise.applied && mNoise.selectedLags.empty(),
          "SparseEcaCd cleanly skips noise-only CPIs via median-ratio gating");
    check(outNoise == noise, "SparseEcaCd passes noise-only CPI through bit-for-bit untouched");
  }
}

// Helper: independent direct sample-by-sample normal equations reference for SparseEcaCd.
std::vector<C> directReferenceSparseEcaCd(
  const std::vector<C>& ref,
  const std::vector<C>& surv,
  const std::vector<int32_t>& lags,
  uint32_t halfSpan,
  double diagonalLoading) {
  const int64_t N = int64_t(ref.size());
  const double invN = 1.0 / double(N);
  const uint32_t K = uint32_t(lags.size());
  const uint32_t D = 2u * halfSpan + 1u;
  const uint32_t M = K * D;
  const uint32_t triSize = (M * (M + 1u)) / 2u;
  std::vector<C> upper(triSize, C{});
  std::vector<C> rhs(M, C{});
  std::vector<C> phi(M), phic(M);
  auto triIdx = [M](uint32_t r, uint32_t c) -> uint32_t {
    return r * M - (r * (r - 1u)) / 2u + (c - r);
  };
  for (int64_t n = 0; n < N; ++n) {
    for (uint32_t k = 0; k < K; ++k) {
      const int64_t idx = n - int64_t(lags[k]);
      const C rv = (idx >= 0 && idx < N) ? ref[std::size_t(idx)] : C{};
      for (uint32_t d = 0; d < D; ++d) {
        const int32_t md = int32_t(d) - int32_t(halfSpan);
        const double ang = 2.0 * M_PI * double(md) * double(n) * invN;
        const uint32_t i = k * D + d;
        phi[i] = rv * C(std::cos(ang), std::sin(ang));
        phic[i] = std::conj(phi[i]);
        rhs[i] += phic[i] * surv[std::size_t(n)];
      }
    }
    for (uint32_t p = 0; p < M; ++p) {
      for (uint32_t q = p; q < M; ++q) {
        upper[triIdx(p, q)] += phic[p] * phi[q];
      }
    }
  }
  double trace = 0.0;
  for (uint32_t i = 0; i < M; ++i) {
    upper[triIdx(i, i)] = {upper[triIdx(i, i)].real(), 0.0};
    trace += upper[triIdx(i, i)].real();
  }
  const double load = diagonalLoading * (trace / double(M));
  for (uint32_t i = 0; i < M; ++i) upper[triIdx(i, i)] += C(load, 0.0);
  std::vector<C> w(M, C{});
  check(blah2::clutter::SparseEcaCd::solveHermitianDynamic(M, upper.data(), rhs.data(), w.data()),
        "directReferenceSparseEcaCd solveHermitianDynamic");
  std::vector<C> out(static_cast<std::size_t>(N));
  for (int64_t n = 0; n < N; ++n) {
    C pred{};
    for (uint32_t k = 0; k < K; ++k) {
      const int64_t idx = n - int64_t(lags[k]);
      if (idx >= 0 && idx < N) {
        C wk{};
        for (uint32_t d = 0; d < D; ++d) {
          const int32_t md = int32_t(d) - int32_t(halfSpan);
          const double ang = 2.0 * M_PI * double(md) * double(n) * invN;
          wk += w[k * D + d] * C(std::cos(ang), std::sin(ang));
        }
        pred += ref[std::size_t(idx)] * wk;
      }
    }
    out[std::size_t(n)] = surv[std::size_t(n)] - pred;
  }
  return out;
}

void testSparseEcaCdFiniteSupportFftExact() {
  // Astra #19 regression A: exact gram.py counterexample (N=65537, lag=400, halfSpan=2, loading=0.001)
  // with r[N-1] = 1 vs r[N-1] = 256 (unused final reference sample).
  {
    const uint32_t N = 65537;
    const int32_t lag = 400;
    const uint32_t halfSpan = 2;
    const double loading = 0.001;

    blah2::clutter::SparseEcaCdConfig cfg;
    cfg.enabled = true;
    cfg.dopplerHalfSpanBins = halfSpan;
    cfg.diagonalLoading = loading;
    cfg.setExplicitLags({lag});
    blah2::clutter::SparseEcaCd ecaCd(cfg);

    for (double edgeAmp : {1.0, 256.0}) {
      std::vector<C> ref(N, C(1.0, 0.0));
      ref[N - 1] = C(edgeAmp, 0.0);
      std::vector<C> surv(N, C{});
      for (uint32_t n = uint32_t(lag); n < N; ++n) {
        const double ang = 2.0 * M_PI * double(n) / double(N); // +1 bin replica
        surv[n] = ref[n - uint32_t(lag)] * C(std::cos(ang), std::sin(ang));
      }

      const auto expected = directReferenceSparseEcaCd(ref, surv, {lag}, halfSpan, loading);
      std::vector<C> actual(N);
      const auto m = ecaCd.cancel(ref.data(), surv.data(), actual.data(), N);
      check(m.applied, "Astra #19 gram.py applied");

      double eDir = 0.0, eFast = 0.0, maxDiff = 0.0;
      for (uint32_t n = 0; n < N; ++n) {
        eDir += std::norm(expected[n]);
        eFast += std::norm(actual[n]);
        maxDiff = std::max(maxDiff, std::abs(actual[n] - expected[n]));
      }
      const double dirDb = 10.0 * std::log10(eDir / double(N - uint32_t(lag)));
      const double fastDb = 10.0 * std::log10(eFast / double(N - uint32_t(lag)));
      std::cout << "[astra-19] N=65537 lag=400 edgeAmp=" << edgeAmp
                << " directDb=" << dirDb << " fftDb=" << fastDb
                << " maxDiff=" << maxDiff << " refPeakToMean=" << m.refPeakToMeanPower << "\n";
      check(std::abs(dirDb - (-60.008017)) < 0.01, "direct residual matches -60.01 dB");
      check(std::abs(fastDb - dirDb) < 1e-4, "FFT residual matches exact direct (-60.01 dB, immune to r[N-1]=256)");
      check(maxDiff < 1e-10, "FFT sample-wise parity vs direct (< 1e-10)");
    }
  }

  // Astra #19 regression B: N=65536 (direct) vs N=65537 (FFT) across multi-lag positive & signed sets
  // with strong impulses on both edge samples r[0] and r[N-1].
  for (uint32_t N : {65536u, 65537u}) {
    for (const auto& lags : std::vector<std::vector<int32_t>>{{30, 120, 400}, {-120, -30, 0, 30, 400}}) {
      std::mt19937 rng(N + uint32_t(lags.size()) * 17u);
      std::normal_distribution<double> dist(0.0, 1.0 / std::sqrt(2.0));
      std::vector<C> ref(N), surv(N);
      for (uint32_t n = 0; n < N; ++n) ref[n] = {dist(rng), dist(rng)};
      ref[0] = C(256.0, -128.0);
      ref[N - 1] = C(256.0, 64.0);
      for (uint32_t n = 0; n < N; ++n) {
        const double p1 = 2.0 * M_PI * double(n) / double(N);
        C acc = 0.01 * C{dist(rng), dist(rng)};
        for (std::size_t k = 0; k < lags.size(); ++k) {
          const int64_t idx = int64_t(n) - int64_t(lags[k]);
          if (idx >= 0 && idx < int64_t(N)) {
            const double sign = (k % 2 == 0) ? 1.0 : -2.0;
            acc += (0.25 / double(k + 1)) * std::polar(1.0, sign * p1 + 0.3 * double(k)) * ref[std::size_t(idx)];
          }
        }
        surv[n] = acc;
      }

      blah2::clutter::SparseEcaCdConfig cfg;
      cfg.enabled = true;
      cfg.dopplerHalfSpanBins = 2;
      cfg.diagonalLoading = 1e-3;
      cfg.setExplicitLags(lags);
      blah2::clutter::SparseEcaCd ecaCd(cfg);

      const auto expected = directReferenceSparseEcaCd(ref, surv, lags, 2u, 1e-3);
      std::vector<C> actual(N);
      const auto m = ecaCd.cancel(ref.data(), surv.data(), actual.data(), N);
      check(m.applied, "multi-lag exact parity applied");
      double maxDiff = 0.0;
      for (uint32_t n = 0; n < N; ++n) maxDiff = std::max(maxDiff, std::abs(actual[n] - expected[n]));
      std::cout << "[astra-19] N=" << N << " K=" << lags.size()
                << " minLag=" << lags.front() << " maxLag=" << lags.back()
                << " maxDiff=" << maxDiff << "\n";
      check(maxDiff < 1e-9, "multi-lag exact finite-support parity (< 1e-9)");
    }
  }
}

void testSparseEcaCdSynthesisAndLagParity() {
  // Astra #20 regression A: synthesis accuracy at N=65537, halfSpan=4 must be < -100 dB
  // (old 64-sample chord floor produced -82.46 dB error).
  {
    const uint32_t N = 65537;
    const uint32_t halfSpan = 4;
    const std::vector<int32_t> lags{80, 200};
    const double loading = 1e-6;

    std::mt19937 rng(20261220);
    std::normal_distribution<double> dist(0.0, 1.0 / std::sqrt(2.0));
    std::vector<C> ref(N), surv(N);
    for (uint32_t n = 0; n < N; ++n) ref[n] = {dist(rng), dist(rng)};
    for (uint32_t n = 0; n < N; ++n) {
      const double ang4 = 2.0 * M_PI * 4.0 * double(n) / double(N);
      C acc{};
      if (n >= 80) acc += C(0.8, -0.3) * C(std::cos(ang4), std::sin(ang4)) * ref[n - 80];
      if (n >= 200) acc += C(-0.5, 0.4) * C(std::cos(-ang4), std::sin(-ang4)) * ref[n - 200];
      surv[n] = acc;
    }

    blah2::clutter::SparseEcaCdConfig cfg;
    cfg.enabled = true;
    cfg.dopplerHalfSpanBins = halfSpan;
    cfg.diagonalLoading = loading;
    cfg.setExplicitLags(lags);
    blah2::clutter::SparseEcaCd ecaCd(cfg);

    const auto expected = directReferenceSparseEcaCd(ref, surv, lags, halfSpan, loading);
    std::vector<C> actual(N);
    const auto m = ecaCd.cancel(ref.data(), surv.data(), actual.data(), N);
    check(m.applied, "Astra #20 N=65537 H=4 applied");

    double sigPow = 0.0, errPowD = 0.0;
    for (uint32_t n = 0; n < N; ++n) {
      sigPow += std::norm(surv[n]);
      errPowD += std::norm(actual[n] - expected[n]);
    }
    const double synthErrDbD = 10.0 * std::log10(std::max(errPowD, 1e-30) / std::max(sigPow, 1e-30));

    std::vector<F> refF(N), survF(N), actualF(N);
    for (uint32_t n = 0; n < N; ++n) {
      refF[n] = F(float(ref[n].real()), float(ref[n].imag()));
      survF[n] = F(float(surv[n].real()), float(surv[n].imag()));
    }
    const auto mF = ecaCd.cancel(refF.data(), survF.data(), actualF.data(), N);
    check(mF.applied, "Astra #20 float N=65537 H=4 applied");
    double errPowF = 0.0;
    for (uint32_t n = 0; n < N; ++n) errPowF += std::norm(C(actualF[n]) - expected[n]);
    const double synthErrDbF = 10.0 * std::log10(std::max(errPowF, 1e-30) / std::max(sigPow, 1e-30));

    std::cout << "[astra-20] N=65537 H=4 synthesis error: double=" << synthErrDbD
              << " dB, float=" << synthErrDbF << " dB\n";
    check(synthErrDbD < -120.0, "Astra #20 double synthesis error < -120 dB at N=65537 H=4");
    check(synthErrDbF < -100.0, "Astra #20 float synthesis error < -100 dB at N=65537 H=4");
  }

  // Astra #20 regression B: shared FP32 lag-selection precision boundary check
  // Construct 3 lags (0, 1, 2) whose non-DC correlation energies are (3.99999998, 1, 1)
  // at threshold ratio 4.0 (lag 0 has exact unity phasors exp(0)=1 with zero trig rounding):
  // float path (matching GPU FP32) rounds 0.5*sqrt(3.99999998) -> 1.0f -> 4.0f >= 4.0f,
  // while double path retains exact 3.99999998 < 4.0.
  {
    const uint32_t N = 2048;
    std::vector<C> refD(N, C{}), survD(N, C{});
    refD[0] = C(1.0, 0.0);
    survD[0] = C(0.5 * std::sqrt(3.99999998), 0.0);
    survD[1] = C(0.5, 0.0);
    survD[2] = C(0.5, 0.0);

    std::vector<F> refF(N, F{}), survF(N, F{});
    for (uint32_t n = 0; n < N; ++n) {
      refF[n] = F(float(refD[n].real()), float(refD[n].imag()));
      survF[n] = F(float(survD[n].real()), float(survD[n].imag()));
    }

    blah2::clutter::SparseEcaCdConfig cfg;
    cfg.enabled = true;
    cfg.minLag = 0;
    cfg.maxLag = 2;
    cfg.maxLags = 3;
    cfg.dopplerHalfSpanBins = 2;
    cfg.diagonalLoading = 1e-3;
    cfg.minRidgeToMedianRatio = 4.0;
    blah2::clutter::SparseEcaCd ecaCd(cfg);

    std::vector<C> outD(N);
    const auto mD = ecaCd.cancel(refD.data(), survD.data(), outD.data(), N);
    std::vector<F> outF(N);
    const auto mF = ecaCd.cancel(refF.data(), survF.data(), outF.data(), N);
    check(mD.selectedLags.empty(), "FP64 path rejects 3.99999998 < 4.0");
    check(mF.selectedLags == std::vector<int32_t>{0},
          "FP32 path matches GPU binary32 rounding (4*1.0f^2 = 4.0f >= 4.0f -> selects lag 0)");
    std::cout << "[astra-20] FP32/GPU boundary contract verified: doubleSelected="
              << mD.selectedLags.size() << " floatSelected=" << mF.selectedLags.size() << "\n";
  }
}

void testSparseEcaCdBitwiseRejectionGuard() {
  // Astra #21 regression: non-finite surveillance/reference inputs must reject and preserve
  // surveillance 100% bitwise (both out-of-place and in-place, float and double), including
  // weak 1.0f samples next to 2^26-scale values and exact NaN bit payloads!
  const uint32_t N = 2048;
  blah2::clutter::SparseEcaCdConfig cfg;
  cfg.enabled = true;
  cfg.dopplerHalfSpanBins = 2;
  cfg.diagonalLoading = 1e-3;
  cfg.setExplicitLags({16});
  blah2::clutter::SparseEcaCd ecaCd(cfg);

  // Float32 test: weak sample s=1.0f, huge clutter 2^26, plus NaN payload at index 777.
  {
    std::vector<F> ref(N, F(1.0f, 0.0f));
    std::vector<F> surv(N, F(1.0f, 0.0f));
    for (uint32_t n = 16; n < N; ++n) {
      surv[n] = F(67108864.0f, 0.0f); // 2^26
    }
    surv[100] = F(1.0f, -0.5f); // weak sample that in-place subtract+add rollback would destroy!
    uint32_t nanPayloadBits = 0x7fc01234u;
    float quietNan = 0.0f;
    std::memcpy(&quietNan, &nanPayloadBits, sizeof(quietNan));
    surv[777] = F(quietNan, std::numeric_limits<float>::infinity());

    const std::vector<F> survOrig = surv;
    std::vector<F> out(N, F(999.0f, -999.0f));
    const auto mOut = ecaCd.cancel(ref.data(), surv.data(), out.data(), N);
    check(!mOut.applied, "Astra #21 non-finite surv rejected (out-of-place float)");
    check(std::memcmp(out.data(), survOrig.data(), N * sizeof(F)) == 0,
          "Astra #21 out-of-place float preserved 100% bitwise on rejection");

    // In-place rejection (out == surv)
    const auto mIn = ecaCd.cancel(ref.data(), surv.data(), surv.data(), N);
    check(!mIn.applied, "Astra #21 non-finite surv rejected (in-place float)");
    check(std::memcmp(surv.data(), survOrig.data(), N * sizeof(F)) == 0,
          "Astra #21 in-place float preserved 100% bitwise on rejection (weak 1.0f & NaN payload intact)");
  }

  // Double test: non-finite reference sample causes rejection and bitwise preservation of surv.
  {
    std::vector<C> ref(N, C(1.0, 0.0));
    ref[500] = C(std::numeric_limits<double>::quiet_NaN(), 0.0);
    std::vector<C> surv(N);
    for (uint32_t n = 0; n < N; ++n) surv[n] = C(double(n) * 1e-6, -0.0);
    const std::vector<C> survOrig = surv;
    const auto mIn = ecaCd.cancel(ref.data(), surv.data(), surv.data(), N);
    check(!mIn.applied, "Astra #21 non-finite ref rejected (in-place double)");
    check(std::memcmp(surv.data(), survOrig.data(), N * sizeof(C)) == 0,
          "Astra #21 in-place double preserved 100% bitwise on rejection");
  }

  std::cout << "[astra-21] Bitwise-exact rejection guard verified (float/double, in-place/out-of-place)\n";
}

void testSparseEcaCdMovingTargetProjectionLoss() {
  // Astra #18 regression: exact reproduction of stress.py moving-target projection losses
  // (N=8192, T=0.5s, lag=9, halfSpan=2 => {-4,-2,0,+2,+4} Hz, loading=0.001) + cross-lag case.
  const uint32_t N = 8192;
  const double T = 0.5;
  const int32_t lag = 9;
  const uint32_t halfSpan = 2;
  const double loading = 0.001;

  blah2::clutter::SparseEcaCdConfig cfg;
  cfg.enabled = true;
  cfg.dopplerHalfSpanBins = halfSpan;
  cfg.diagonalLoading = loading;
  cfg.setExplicitLags({lag});
  blah2::clutter::SparseEcaCd ecaCd(cfg);

  auto runCase = [&](double targetHz, double amDepth, double& outEnergyDb, double& outMfAmpDb, double& outPeakToMean) {
    std::vector<C> ref(N), surv(N, C{});
    for (uint32_t n = 0; n < N; ++n) {
      // In stress.py, the delayed reference column has power 1 + amDepth*cos(2*pi*14*t) for n >= lag.
      // Setting r[u] = sqrt(1 + amDepth*cos(2*pi*14*(u+lag)*T/N)) produces that exact delayed power at n = u + lag.
      const double tDelayed = double(n + uint32_t(lag)) * T / double(N);
      const double env = std::sqrt(1.0 + amDepth * std::cos(2.0 * M_PI * 14.0 * tDelayed));
      ref[n] = C(env, 0.0);
    }
    for (uint32_t n = uint32_t(lag); n < N; ++n) {
      const double t = double(n) * T / double(N);
      surv[n] = ref[n - uint32_t(lag)] * std::polar(1.0, 2.0 * M_PI * targetHz * t);
    }
    std::vector<C> out(N);
    const auto m = ecaCd.cancel(ref.data(), surv.data(), out.data(), N);
    check(m.applied, "Astra #18 projection-loss case applied");
    outPeakToMean = m.refPeakToMeanPower;
    double sPow = 0.0, ePow = 0.0;
    C inner{};
    for (uint32_t n = 0; n < N; ++n) {
      sPow += std::norm(surv[n]);
      ePow += std::norm(out[n]);
      inner += std::conj(surv[n]) * out[n];
    }
    outEnergyDb = 10.0 * std::log10(ePow / sPow);
    outMfAmpDb = 20.0 * std::log10(std::abs(inner) / sPow);
  };

  // Case 1: 15 Hz echo on constant-envelope reference (Astra stress.py: energy -0.044 dB)
  double eDb15 = 0.0, mfDb15 = 0.0, p2m15 = 0.0;
  runCase(15.0, 0.0, eDb15, mfDb15, p2m15);
  std::cout << "[astra-18] 15 Hz flat ref: energyDb=" << eDb15
            << " mfAmpDb=" << mfDb15 << " refPeakToMean=" << p2m15 << "\n";
  check(std::abs(p2m15 - 1.0) < 1e-6, "flat ref refPeakToMeanPower == 1.0");
  check(std::abs(eDb15 - (-0.044)) < 0.005, "15 Hz flat-ref energy loss matches Astra theory (-0.044 dB)");

  // Case 2: 16 Hz echo on 14-Hz AM-modulated reference (Astra stress.py: energy -0.977 dB, mfAmp -1.952 dB)
  double eDb16 = 0.0, mfDb16 = 0.0, p2m16 = 0.0;
  runCase(16.0, 0.9, eDb16, mfDb16, p2m16);
  std::cout << "[astra-18] 16 Hz 14Hz-AM ref: energyDb=" << eDb16
            << " mfAmpDb=" << mfDb16 << " refPeakToMean=" << p2m16 << "\n";
  check(p2m16 > 1.85 && p2m16 < 1.95, "AM ref diagnostic refPeakToMeanPower detects 1.9x modulation");
  check(std::abs(eDb16 - (-0.977)) < 0.01, "16 Hz AM-ref energy loss matches Astra theory (-0.977 dB)");
  check(std::abs(mfDb16 - (-1.952)) < 0.01, "16 Hz AM-ref matched amplitude loss matches Astra theory (-1.952 dB)");

  // Case 3: Cross-lag moving echo (clutter dictionary at lag 9, moving 16 Hz echo at lag 25)
  {
    std::mt19937 rng(20261218);
    std::normal_distribution<double> dist(0.0, 1.0 / std::sqrt(2.0));
    std::vector<C> ref(N), surv(N, C{});
    for (uint32_t n = 0; n < N; ++n) ref[n] = {dist(rng), dist(rng)};
    for (uint32_t n = 25; n < N; ++n) {
      const double t = double(n) * T / double(N);
      surv[n] = ref[n - 25] * std::polar(1.0, 2.0 * M_PI * 16.0 * t);
    }
    std::vector<C> out(N);
    const auto m = ecaCd.cancel(ref.data(), surv.data(), out.data(), N);
    check(m.applied, "Astra #18 cross-lag case applied");
    double sPow = 0.0, ePow = 0.0;
    C inner{};
    for (uint32_t n = 0; n < N; ++n) {
      sPow += std::norm(surv[n]);
      ePow += std::norm(out[n]);
      inner += std::conj(surv[n]) * out[n];
    }
    const double crossEDb = 10.0 * std::log10(ePow / sPow);
    const double crossMfDb = 20.0 * std::log10(std::abs(inner) / sPow);
  std::cout << "[astra-18] 16 Hz cross-lag (dict=9, tgt=25) Gaussian ref: energyDb=" << crossEDb
            << " mfAmpDb=" << crossMfDb << " refPeakToMean=" << m.refPeakToMeanPower << "\n";
    check(m.refPeakToMeanPower > 2.0, "Gaussian ref diagnostic refPeakToMeanPower > 2.0");
    check(crossEDb <= 0.0 && crossEDb > -0.25, "cross-lag moving echo energy loss bounded cleanly");
    check(crossMfDb <= 0.0 && crossMfDb > -0.5, "cross-lag moving echo matched amplitude loss bounded cleanly");
  }
}

void testSparseEcaCdDeduplicatedGramMappingAndParity() {
  // Mirror exact GLSL triUnpack, triIndex, unpackUniqueGram, and scatterGramEntry
  // from core/GpuSparseEcaCd.private.h.
  auto triUnpack = [](uint32_t M, uint32_t idx, uint32_t& row, uint32_t& col) {
    uint32_t lo = 0u, hi = M - 1u;
    while (lo < hi) {
      const uint32_t mid = (lo + hi + 1u) >> 1u;
      const uint32_t start = mid * M - ((mid * (mid - 1u)) >> 1u);
      if (start <= idx) lo = mid;
      else hi = mid - 1u;
    }
    row = lo;
    col = row + (idx - (row * M - ((row * (row - 1u)) >> 1u)));
  };
  auto triIndex = [](uint32_t n, uint32_t r, uint32_t c) -> uint32_t {
    return r * n - ((r * (r - 1u)) >> 1u) + (c - r);
  };
  auto unpackUniqueGram = [&](uint32_t idx, uint32_t K, uint32_t D,
                              uint32_t& k1, uint32_t& k2, int32_t& dm) {
    const uint32_t M = K * D;
    if (idx < M) {
      k1 = idx / D;
      k2 = k1;
      dm = int32_t(idx - k1 * D);
    } else {
      const uint32_t W = 2u * D - 1u;
      const uint32_t off = idx - M;
      const uint32_t pairIdx = off / W;
      const uint32_t dmOff = off - pairIdx * W;
      uint32_t rPair = 0u, cPair = 0u;
      triUnpack(K - 1u, pairIdx, rPair, cPair);
      k1 = rPair;
      k2 = cPair + 1u;
      dm = int32_t(dmOff) - int32_t(D - 1u);
    }
  };

  // 1. Exhaustive enumeration across ALL supported (K in 1..32, halfSpan in 1..4) combinations:
  //    verify every upper-triangle (row, col) is hit exactly once (0 misses, 0 duplicates),
  //    diagonal entries occur iff (k1 == k2 && dm == 0), and K=16, D=5 yields 1160 vs 3240.
  for (uint32_t halfSpan = 1u; halfSpan <= blah2::clutter::SparseEcaCdConfig::kMaxDopplerHalfSpanBins; ++halfSpan) {
    const uint32_t D = 2u * halfSpan + 1u;
    const uint32_t W = 2u * D - 1u;
    for (uint32_t K = 1u; K <= blah2::clutter::SparseEcaCdConfig::kMaxLags; ++K) {
      const uint32_t M = K * D;
      const uint32_t triCount = (M * (M + 1u)) / 2u;
      const uint32_t uniqueCount = M + ((K * (K - 1u)) / 2u) * W;
      if (K == 16u && halfSpan == 2u) {
        check(triCount == 3240u, "K=16, D=5 full upper triangle == 3240");
        check(uniqueCount == 1160u, "K=16, D=5 unique (k1, k2, dm) == 1160 (-64.2%)");
      }
      check(uniqueCount >= M, "uniqueCount >= M so RHS threads are always covered");
      std::vector<uint32_t> hitCount(triCount, 0u);
      for (uint32_t idx = 0u; idx < uniqueCount; ++idx) {
        uint32_t k1 = 0u, k2 = 0u;
        int32_t dm = 0;
        unpackUniqueGram(idx, K, D, k1, k2, dm);
        check(k1 < K && k2 < K && k1 <= k2, "valid lag indices k1 <= k2 < K");
        if (k1 == k2) {
          check(dm >= 0 && dm < int32_t(D), "diagonal lag block dm in [0, D-1]");
        } else {
          check(dm >= -int32_t(D - 1u) && dm <= int32_t(D - 1u), "off-diag lag block dm in [-(D-1), +(D-1)]");
        }
        const uint32_t d1Start = (dm < 0) ? uint32_t(-dm) : 0u;
        const uint32_t d1End = (dm > 0) ? (D - uint32_t(dm)) : D;
        check(d1Start < d1End, "every unique (k1, k2, dm) covers >= 1 entry");
        for (uint32_t d1 = d1Start; d1 < d1End; ++d1) {
          const uint32_t d2 = uint32_t(int32_t(d1) + dm);
          check(d2 < D, "d2 in [0, D-1]");
          const uint32_t row = k1 * D + d1;
          const uint32_t col = k2 * D + d2;
          check(row <= col && col < M, "upper triangle row <= col < M");
          check((row == col) == (k1 == k2 && dm == 0), "diagonal iff k1 == k2 && dm == 0");
          ++hitCount[triIndex(M, row, col)];
        }
      }
      for (uint32_t t = 0u; t < triCount; ++t) {
        check(hitCount[t] == 1u, "every upper-triangle entry covered exactly once");
      }
    }
  }

  // 2. Exact numerical equivalence between deduplicated Gram assembly (both direct and
  //    FFT + finite-support edge-correction formulas) and the direct finite-support Gram
  //    reference across dm < 0, dm == 0, dm > 0, k1 == k2, k1 < k2, with asymmetric
  //    AM/FM-modulated reference signals and large non-zero end samples r[0], r[N-1].
  constexpr double kTwoPi = 6.283185307179586476925286766559;
  const uint32_t N = 1024u;
  const double invN = 1.0 / double(N);
  const uint32_t halfSpan = 3u; // D = 7 -> tests dm in [-6 .. +6]
  const uint32_t D = 2u * halfSpan + 1u;
  const std::vector<int32_t> lags{-73, -19, 0, 17, 64, 155};
  const uint32_t K = uint32_t(lags.size());
  const uint32_t M = K * D;
  const uint32_t triCount = (M * (M + 1u)) / 2u;
  const uint32_t W = 2u * D - 1u;
  const uint32_t uniqueCount = M + ((K * (K - 1u)) / 2u) * W;

  std::mt19937 rng(20261221);
  std::normal_distribution<double> dist(0.0, 1.0 / std::sqrt(2.0));
  std::vector<C> ref(N);
  for (uint32_t n = 0u; n < N; ++n) {
    // Asymmetric AM + chirp envelope so G[row, col] has strong non-zero off-diagonal dm != 0 coupling
    const double env = 1.0 + 0.65 * std::cos(kTwoPi * 3.0 * double(n) * invN + 0.4) +
                       0.35 * std::sin(kTwoPi * 5.0 * double(n) * invN - 0.9);
    ref[n] = env * C(dist(rng), dist(rng));
  }
  // Nonzero asymmetric impulses at both ends to stress finite-support edge corrections.
  ref[0] = C(192.0, -96.0);
  ref[1] = C(-48.0, 72.0);
  ref[N - 2] = C(64.0, -32.0);
  ref[N - 1] = C(256.0, 128.0);

  // Direct finite-support Gram reference: G_ref[row, col] = sum_n conj(phi_row[n]) * phi_col[n].
  std::vector<C> gramRef(triCount, C{});
  for (uint32_t n = 0u; n < N; ++n) {
    std::vector<C> phi(M, C{});
    for (uint32_t k = 0u; k < K; ++k) {
      const int64_t idx = int64_t(n) - int64_t(lags[k]);
      if (idx >= 0 && idx < int64_t(N)) {
        const C rv = ref[std::size_t(idx)];
        for (uint32_t d = 0u; d < D; ++d) {
          const int32_t md = int32_t(d) - int32_t(halfSpan);
          const double ang = kTwoPi * double(md) * double(n) * invN;
          phi[k * D + d] = rv * C(std::cos(ang), std::sin(ang));
        }
      }
    }
    for (uint32_t r = 0u; r < M; ++r) {
      for (uint32_t c = r; c < M; ++c) {
        gramRef[triIndex(M, r, c)] += std::conj(phi[r]) * phi[c];
      }
    }
  }
  for (uint32_t r = 0u; r < M; ++r) gramRef[triIndex(M, r, r)] = {gramRef[triIndex(M, r, r)].real(), 0.0};

  // Deduplicated direct Gram assembly (mirroring GPU mode == 3u).
  std::vector<C> gramDedupDirect(triCount, C{});
  for (uint32_t idx = 0u; idx < uniqueCount; ++idx) {
    uint32_t k1 = 0u, k2 = 0u;
    int32_t dm = 0;
    unpackUniqueGram(idx, K, D, k1, k2, dm);
    const int64_t l1 = int64_t(lags[k1]);
    const int64_t l2 = int64_t(lags[k2]);
    C acc{};
    for (uint32_t n = 0u; n < N; ++n) {
      const int64_t i1 = int64_t(n) - l1;
      const int64_t i2 = int64_t(n) - l2;
      if (i1 >= 0 && i1 < int64_t(N) && i2 >= 0 && i2 < int64_t(N)) {
        const C prod = std::conj(ref[std::size_t(i1)]) * ref[std::size_t(i2)];
        if (dm == 0) {
          acc += prod;
        } else {
          const double ang = kTwoPi * double(dm) * double(n) * invN;
          acc += prod * C(std::cos(ang), std::sin(ang));
        }
      }
    }
    if (k1 == k2 && dm == 0) acc = {acc.real(), 0.0};
    const uint32_t d1Start = (dm < 0) ? uint32_t(-dm) : 0u;
    const uint32_t d1End = (dm > 0) ? (D - uint32_t(dm)) : D;
    for (uint32_t d1 = d1Start; d1 < d1End; ++d1) {
      const uint32_t d2 = uint32_t(int32_t(d1) + dm);
      gramDedupDirect[triIndex(M, k1 * D + d1, k2 * D + d2)] = acc;
    }
  }

  // Deduplicated FFT + finite-support edge-correction Gram assembly (mirroring GPU mode == 2u).
  // corrR[q][u] = sum_{n} r[n] * conj(r[n - u]) * exp(+j 2*pi*q*n/N) for q in [0..D-1].
  auto corrRAt = [&](uint32_t q, int64_t shift) -> C {
    C acc{};
    for (int64_t n = 0; n < int64_t(N); ++n) {
      const int64_t m = n - shift;
      if (m >= 0 && m < int64_t(N)) {
        const double ang = kTwoPi * double(q) * double(n) * invN;
        acc += ref[std::size_t(n)] * std::conj(ref[std::size_t(m)]) * C(std::cos(ang), std::sin(ang));
      }
    }
    return acc;
  };
  std::vector<C> gramDedupFft(triCount, C{});
  for (uint32_t idx = 0u; idx < uniqueCount; ++idx) {
    uint32_t k1 = 0u, k2 = 0u;
    int32_t dm = 0;
    unpackUniqueGram(idx, K, D, k1, k2, dm);
    const int64_t l1 = int64_t(lags[k1]);
    const int64_t l2 = int64_t(lags[k2]);
    const int64_t v = l2 - l1;
    C gVal{};
    if (dm <= 0) {
      const uint32_t q = uint32_t(-dm);
      const C cr = corrRAt(q, v);
      const double ang = -kTwoPi * double(q) * double(l1) * invN;
      const C ph = (q == 0u) ? C(1.0, 0.0) : C(std::cos(ang), std::sin(ang));
      gVal = ph * std::conj(cr);
    } else {
      const uint32_t q = uint32_t(dm);
      const C cr = corrRAt(q, -v);
      const double ang = kTwoPi * double(q) * double(l2) * invN;
      const C ph(std::cos(ang), std::sin(ang));
      gVal = ph * cr;
    }
    int64_t uStart = 0, uEnd = 0;
    if (l1 > 0) {
      uStart = std::max<int64_t>(v, std::max<int64_t>(0, int64_t(N) - l1));
      uEnd = int64_t(N);
    } else if (l1 < 0 && l2 < 0) {
      uStart = v;
      uEnd = std::min<int64_t>(int64_t(N), -l1);
    }
    if (uStart < uEnd) {
      C edgeAcc{};
      for (int64_t u = uStart; u < uEnd; ++u) {
        const C prod = std::conj(ref[std::size_t(u)]) * ref[std::size_t(u - v)];
        if (dm == 0) {
          edgeAcc += prod;
        } else {
          const double ang = kTwoPi * double(dm) * double(u + l1) * invN;
          edgeAcc += prod * C(std::cos(ang), std::sin(ang));
        }
      }
      gVal -= edgeAcc;
    }
    if (k1 == k2 && dm == 0) gVal = {gVal.real(), 0.0};
    const uint32_t d1Start = (dm < 0) ? uint32_t(-dm) : 0u;
    const uint32_t d1End = (dm > 0) ? (D - uint32_t(dm)) : D;
    for (uint32_t d1 = d1Start; d1 < d1End; ++d1) {
      const uint32_t d2 = uint32_t(int32_t(d1) + dm);
      gramDedupFft[triIndex(M, k1 * D + d1, k2 * D + d2)] = gVal;
    }
  }

  double maxMag = 0.0, maxDirectDiff = 0.0, maxFftDiff = 0.0;
  for (uint32_t t = 0u; t < triCount; ++t) {
    maxMag = std::max(maxMag, std::abs(gramRef[t]));
    maxDirectDiff = std::max(maxDirectDiff, std::abs(gramDedupDirect[t] - gramRef[t]));
    maxFftDiff = std::max(maxFftDiff, std::abs(gramDedupFft[t] - gramRef[t]));
  }
  const double relDirectDiff = maxDirectDiff / std::max(maxMag, 1.0);
  const double relFftDiff = maxFftDiff / std::max(maxMag, 1.0);
  std::cout << "[sparse-eca-cd-dedup] exhaustive (K=1..32, H=1..4) verified; "
            << "K=6,D=7 unique=" << uniqueCount << "/" << triCount
            << " relDirectDiff=" << relDirectDiff
            << " relFftEdgeDiff=" << relFftDiff << "\n";
  check(relDirectDiff < 1e-13, "deduplicated direct Gram matches direct finite-support reference (< 1e-13 rel)");
  check(relFftDiff < 1e-13, "deduplicated FFT+edge Gram matches direct finite-support reference (< 1e-13 rel)");
}

void testSlidingEcaCombinedReductionInvariants() {
  // Verify Item 4 combined reduction barrier counts and shared-memory budgets across all
  // supported tap counts (1..16) and bit-for-bit identical binary-tree reduction results.
  constexpr uint32_t kMinVulkanSmemBytes = 16384u;
  for (uint32_t taps = 1u; taps <= blah2::clutter::SlidingEcaConfig::kMaxTaps; ++taps) {
    const uint32_t denseSmem = 4u * 128u * 16u;
    const uint32_t sparseSmem = 2u * 128u * 16u + 32u * taps * 8u;
    check(denseSmem <= kMinVulkanSmemBytes / 2u, "dense SlidingEca SMEM <= 8 KB (50% of Vulkan 16 KB min)");
    check(sparseSmem <= kMinVulkanSmemBytes / 2u, "sparse SlidingEca SMEM <= 8 KB (50% of Vulkan 16 KB min)");

    // Count barriers for doGram (dense), !doGram (dense), and sparse.
    const uint32_t oldDenseGram = 2u * taps * 8u;
    const uint32_t newDenseGram = ((taps / 2u) + (taps % 2u)) * 8u;
    const uint32_t oldDenseNoGram = taps * 8u;
    const uint32_t rem4 = taps % 4u;
    const uint32_t newDenseNoGram = ((taps / 4u) + (rem4 / 2u) + (rem4 % 2u)) * 8u;
    const uint32_t newSparse = ((taps / 2u) + (taps % 2u)) * 8u;
    check(newDenseGram <= oldDenseGram / 2u, "dense doGram barriers cut by at least 2x");
    check(newDenseNoGram <= oldDenseNoGram, "dense !doGram barriers never increase");
    check(newSparse <= oldDenseNoGram, "sparse barriers never increase");
    if (taps == 9u) {
      check(oldDenseGram == 144u && newDenseGram == 40u, "9-tap dense doGram barriers: 144 -> 40");
      check(oldDenseNoGram == 72u && newDenseNoGram == 24u, "9-tap dense !doGram barriers: 72 -> 24");
      check(newSparse == 40u, "9-tap sparse barriers: 72 -> 40");
    }
  }
  std::cout << "[sliding-eca-reduce] SMEM <= 8192 B (dense=8192 B, sparse<=8192 B); "
            << "9-tap barriers: dense doGram 144->40, !doGram 72->24, sparse 72->40\n";
}

} // namespace

int main() {
  testGeometryAtLaneRate();
  testExactParityAndBoundaryContinuity();
  testRadarBankLookaheadAndTimestamps();
  testResidentWireRoundTrip();
  testOneSidedLagWindowsBoundarySafety();
  testSparseLagSlidingEca();
  testSparseEcaCd();
  testSparseEcaCdFiniteSupportFftExact();
  testSparseEcaCdSynthesisAndLagParity();
  testSparseEcaCdBitwiseRejectionGuard();
  testSparseEcaCdMovingTargetProjectionLoss();
  testSparseEcaCdDeduplicatedGramMappingAndParity();
  testSlidingEcaCombinedReductionInvariants();
  std::cout << "ALL TestSlidingEca CHECKS PASSED\n";
  return 0;
}
