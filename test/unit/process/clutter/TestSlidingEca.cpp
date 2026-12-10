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

} // namespace

int main() {
  testGeometryAtLaneRate();
  testExactParityAndBoundaryContinuity();
  testRadarBankLookaheadAndTimestamps();
  testResidentWireRoundTrip();
  testOneSidedLagWindowsBoundarySafety();
  std::cout << "ALL TestSlidingEca CHECKS PASSED\n";
  return 0;
}
