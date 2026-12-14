#include "process/conditioning/AtscFullRemodulator.h"
#include "process/utility/ComplexMath.h"
#include "process/utility/FftwThreads.h"

#include <algorithm>
#include <armadillo>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <numeric>
#include <stdexcept>

#include <fftw3.h>

namespace blah2::conditioning {
namespace {

constexpr double kPi = 3.14159265358979323846;

std::mutex& remodFftwMutex() { return blah2::fftw_planner_mutex(); }

inline double hardSlice8Vsb(double y) {
  const double q = 2.0 * std::round((y + 1.0) * 0.5) - 1.0;
  return std::clamp(q, -7.0, 7.0);
}

void renormalizeUnit(std::complex<double>& z) {
  const double m = std::abs(z);
  if (m > 0.0 && std::isfinite(m)) z /= m;
}

std::size_t nextPow2(std::size_t v) {
  std::size_t p = 1;
  while (p < v) p <<= 1;
  return p;
}

void executeSingleFft(std::vector<std::complex<double>>& buf, bool inverse) {
  const int n = static_cast<int>(buf.size());
  fftw_plan plan = nullptr;
  {
    std::lock_guard<std::mutex> lock(remodFftwMutex());
    plan = fftw_plan_dft_1d(n,
                            reinterpret_cast<fftw_complex*>(buf.data()),
                            reinterpret_cast<fftw_complex*>(buf.data()),
                            inverse ? FFTW_BACKWARD : FFTW_FORWARD,
                            FFTW_ESTIMATE);
  }
  if (!plan) throw std::runtime_error("FFTW plan creation failed in AtscFullRemodulator");
  fftw_execute(plan);
  {
    std::lock_guard<std::mutex> lock(remodFftwMutex());
    fftw_destroy_plan(plan);
  }
  if (inverse) {
    const double invN = 1.0 / static_cast<double>(n);
    for (auto& v : buf) v *= invN;
  }
}

// Estimate coarse + fine pilot CFO in Hz.
// Returns false if input has non-finite values or zero energy.
template <typename SampleAt>
bool estimatePilotCfo(std::size_t samples,
                      SampleAt sampleAt,
                      double sampleRateHz,
                      double maxAbsCfoHz,
                      double& outCfoHz) {
  // Decimate pilot-shifted signal to ~48 kHz for wide-range FFT search (+-maxAbsCfoHz).
  const double targetRate = std::max(48000.0, 2.5 * maxAbsCfoHz);
  const std::size_t decim = std::max<std::size_t>(
      1, static_cast<std::size_t>(std::floor(sampleRateHz / targetRate)));
  const double decRate = sampleRateHz / static_cast<double>(decim);
  const std::size_t maxDecSamples = std::min<std::size_t>(16384, samples / decim);
  if (maxDecSamples < 64) return false;

  const std::complex<double> step = std::polar(1.0, -2.0 * kPi * kAtscPilotOffsetHz / sampleRateHz);
  std::complex<double> osc{1.0, 0.0};
  std::vector<std::complex<double>> decBuf(maxDecSamples, {0.0, 0.0});
  double totalPower = 0.0;
  for (std::size_t b = 0; b < maxDecSamples; ++b) {
    std::complex<double> acc{0.0, 0.0};
    const std::size_t base = b * decim;
    for (std::size_t j = 0; j < decim; ++j) {
      const std::complex<double> x = sampleAt(base + j);
      if (!std::isfinite(x.real()) || !std::isfinite(x.imag())) return false;
      totalPower += std::norm(x);
      acc += x * osc;
      osc *= step;
    }
    if ((b & 63u) == 63u) renormalizeUnit(osc);
    decBuf[b] = acc / static_cast<double>(decim);
  }
  if (!(totalPower > 0.0)) return false;

  const std::size_t fftSize = nextPow2(maxDecSamples);
  std::vector<std::complex<double>> spec(fftSize, {0.0, 0.0});
  for (std::size_t i = 0; i < maxDecSamples; ++i) {
    const double w = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) /
                                           static_cast<double>(maxDecSamples - 1)));
    spec[i] = decBuf[i] * w;
  }
  executeSingleFft(spec, false);

  const double binHz = decRate / static_cast<double>(fftSize);
  std::size_t bestBin = 0;
  double bestMag2 = -1.0;
  for (std::size_t k = 0; k < fftSize; ++k) {
    const double signedBin = (k <= fftSize / 2)
        ? static_cast<double>(k)
        : static_cast<double>(k) - static_cast<double>(fftSize);
    const double f = signedBin * binHz;
    if (std::abs(f) > maxAbsCfoHz) continue;
    const double m2 = std::norm(spec[k]);
    if (m2 > bestMag2) {
      bestMag2 = m2;
      bestBin = k;
    }
  }
  if (!(bestMag2 > 0.0)) return false;

  // Parabolic interpolation on log-magnitude around peak bin.
  const std::size_t prevBin = (bestBin + fftSize - 1) % fftSize;
  const std::size_t nextBin = (bestBin + 1) % fftSize;
  const double y0 = std::log(std::max(std::norm(spec[prevBin]), 1e-30));
  const double y1 = std::log(std::max(std::norm(spec[bestBin]), 1e-30));
  const double y2 = std::log(std::max(std::norm(spec[nextBin]), 1e-30));
  const double denom = (y0 - 2.0 * y1 + y2);
  const double delta = (std::abs(denom) > 1e-12) ? std::clamp(0.5 * (y0 - y2) / denom, -0.5, 0.5) : 0.0;
  const double signedPeak = (bestBin <= fftSize / 2)
      ? static_cast<double>(bestBin)
      : static_cast<double>(bestBin) - static_cast<double>(fftSize);
  const double coarseCfo = (signedPeak + delta) * binHz;

  // Fine CFO refinement via 1 ms block differential phase correlation across the full CPI.
  const std::size_t blockSamples = std::max<std::size_t>(
      256, static_cast<std::size_t>(std::llround(0.001 * sampleRateHz)));
  const std::size_t numBlocks = samples / blockSamples;
  if (numBlocks < 8) {
    outCfoHz = coarseCfo;
    return true;
  }

  const double mixFreq = -(kAtscPilotOffsetHz + coarseCfo);
  const std::complex<double> fineStep = std::polar(1.0, 2.0 * kPi * mixFreq / sampleRateHz);
  std::complex<double> fineOsc{1.0, 0.0};
  std::complex<double> prevBlock{0.0, 0.0};
  std::complex<double> diffCorr{0.0, 0.0};
  for (std::size_t b = 0; b < numBlocks; ++b) {
    std::complex<double> acc{0.0, 0.0};
    const std::size_t base = b * blockSamples;
    for (std::size_t j = 0; j < blockSamples; ++j) {
      const std::complex<double> x = sampleAt(base + j);
      if (!std::isfinite(x.real()) || !std::isfinite(x.imag())) return false;
      acc += x * fineOsc;
      fineOsc *= fineStep;
    }
    renormalizeUnit(fineOsc);
    if (b > 0) diffCorr += acc * std::conj(prevBlock);
    prevBlock = acc;
  }

  double fineResidual = 0.0;
  if (std::abs(diffCorr) > 0.0) {
    fineResidual = std::arg(diffCorr) * sampleRateHz /
                   (2.0 * kPi * static_cast<double>(blockSamples));
    if (!std::isfinite(fineResidual) || std::abs(fineResidual) > 0.45 * (sampleRateHz / static_cast<double>(blockSamples))) {
      fineResidual = 0.0;
    }
  }
  outCfoHz = coarseCfo + fineResidual;
  return std::isfinite(outCfoHz) && std::abs(outCfoHz) <= maxAbsCfoHz;
}

// Overlap-save CFO removal + exact symmetric RRC matched filter + 2x FFT upsampling.
// Output `r2x` has length `2 * samples`, where index `2*k` aligns with input sample `k`.
template <typename SampleAt>
void matchedFilterAndUpsample2x(std::size_t samples,
                                SampleAt sampleAt,
                                double sampleRateHz,
                                double cfoHz,
                                std::vector<std::complex<double>>& r2x) {
  constexpr std::size_t kFftIn = 8192;
  constexpr std::size_t kOverlapIn = 256;
  constexpr std::size_t kStepIn = kFftIn - 2u * kOverlapIn; // 7680
  constexpr std::size_t kFftOut = 2u * kFftIn;              // 16384
  constexpr std::size_t kOverlapOut = 2u * kOverlapIn;      // 512
  constexpr std::size_t kStepOut = 2u * kStepIn;            // 15360

  std::vector<double> hRrc;
  buildAtscCenteredRrcFilter(kFftIn, sampleRateHz, hRrc);

  std::vector<std::complex<double>> inBuf(kFftIn);
  std::vector<std::complex<double>> outBuf(kFftOut);
  fftw_plan fwdPlan = nullptr;
  fftw_plan invPlan = nullptr;
  {
    std::lock_guard<std::mutex> lock(remodFftwMutex());
    fwdPlan = fftw_plan_dft_1d(static_cast<int>(kFftIn),
                               reinterpret_cast<fftw_complex*>(inBuf.data()),
                               reinterpret_cast<fftw_complex*>(inBuf.data()),
                               FFTW_FORWARD, FFTW_ESTIMATE);
    invPlan = fftw_plan_dft_1d(static_cast<int>(kFftOut),
                               reinterpret_cast<fftw_complex*>(outBuf.data()),
                               reinterpret_cast<fftw_complex*>(outBuf.data()),
                               FFTW_BACKWARD, FFTW_ESTIMATE);
  }
  if (!fwdPlan || !invPlan) {
    std::lock_guard<std::mutex> lock(remodFftwMutex());
    if (fwdPlan) fftw_destroy_plan(fwdPlan);
    if (invPlan) fftw_destroy_plan(invPlan);
    throw std::runtime_error("FFTW plan creation failed in matchedFilterAndUpsample2x");
  }

  r2x.assign(2u * samples, {0.0, 0.0});
  const double dPhi = -2.0 * kPi * cfoHz / sampleRateHz;
  const std::complex<double> rotStep = std::polar(1.0, dPhi);
  // Note: 2x zero-padded IFFT scales by 1 / kFftIn (NOT 1 / kFftOut) to preserve exact amplitude!
  const double invScale = 1.0 / static_cast<double>(kFftIn);

  for (std::size_t outSamplePos = 0; outSamplePos < samples; outSamplePos += kStepIn) {
    const int64_t inStart = static_cast<int64_t>(outSamplePos) - static_cast<int64_t>(kOverlapIn);
    std::complex<double> osc = std::polar(1.0, dPhi * static_cast<double>(inStart));
    for (std::size_t j = 0; j < kFftIn; ++j) {
      const int64_t idx = inStart + static_cast<int64_t>(j);
      if (idx >= 0 && idx < static_cast<int64_t>(samples)) {
        inBuf[j] = sampleAt(static_cast<std::size_t>(idx)) * osc;
      } else {
        inBuf[j] = {0.0, 0.0};
      }
      osc *= rotStep;
      if ((j & 1023u) == 1023u) renormalizeUnit(osc);
    }
    fftw_execute(fwdPlan);

    std::fill(outBuf.begin(), outBuf.end(), std::complex<double>{0.0, 0.0});
    // Positive frequencies [0 .. kFftIn/2 - 1]
    for (std::size_t k = 0; k < kFftIn / 2; ++k) {
      outBuf[k] = inBuf[k] * hRrc[k];
    }
    // Split Nyquist bin symmetrically
    outBuf[kFftIn / 2] = 0.5 * inBuf[kFftIn / 2] * hRrc[kFftIn / 2];
    outBuf[kFftOut - kFftIn / 2] = 0.5 * inBuf[kFftIn / 2] * hRrc[kFftIn / 2];
    // Negative frequencies
    for (std::size_t k = kFftIn / 2 + 1; k < kFftIn; ++k) {
      outBuf[kFftOut - kFftIn + k] = inBuf[k] * hRrc[k];
    }
    fftw_execute(invPlan);

    const std::size_t validOut = std::min(kStepOut, 2u * samples - 2u * outSamplePos);
    for (std::size_t j = 0; j < validOut; ++j) {
      r2x[2u * outSamplePos + j] = outBuf[kOverlapOut + j] * invScale;
    }
  }

  {
    std::lock_guard<std::mutex> lock(remodFftwMutex());
    fftw_destroy_plan(fwdPlan);
    fftw_destroy_plan(invPlan);
  }
}

// Resample `r2x` onto symbol grid `m(n) = startPos2x + n * step2x`, optionally apply
// residual CFO rotation anchored at input sample k = 0, and shift pilot to DC via (* j^n).
void resampleAndShiftToSymbolGrid(const KaiserSincResampler& resampler,
                                  const std::vector<std::complex<double>>& r2x,
                                  double startPos2x,
                                  double step2x,
                                  std::size_t numSymbols,
                                  double sampleRateHz,
                                  double residualCfoHz,
                                  std::vector<std::complex<double>>& zOut) {
  zOut.resize(numSymbols);
  static constexpr std::complex<double> kPosJ[4] = {
      {1.0, 0.0}, {0.0, 1.0}, {-1.0, 0.0}, {0.0, -1.0}};
  const bool applyRot = std::abs(residualCfoHz) > 1e-6;
  const double tStart = 0.5 * startPos2x / sampleRateHz;
  const double dt = 0.5 * step2x / sampleRateHz;
  std::complex<double> osc = applyRot ? std::polar(1.0, -2.0 * kPi * residualCfoHz * tStart)
                                      : std::complex<double>{1.0, 0.0};
  const std::complex<double> rotStep = applyRot ? std::polar(1.0, -2.0 * kPi * residualCfoHz * dt)
                                                : std::complex<double>{1.0, 0.0};
  for (std::size_t n = 0; n < numSymbols; ++n) {
    std::complex<double> u = resampler.sampleAt(
        r2x.data(), r2x.size(), startPos2x + static_cast<double>(n) * step2x);
    if (applyRot) {
      u *= osc;
      osc *= rotStep;
      if ((n & 4095u) == 4095u) renormalizeUnit(osc);
    }
    zOut[n] = u * kPosJ[n & 3u];
  }
}

struct FieldSyncHit {
  std::size_t intStart = 0;    // Integer symbol index of start of Field Sync segment (SegSync[0])
  double fracStart = 0.0;      // Fractional refined symbol index of start of Field Sync segment
  std::complex<double> peak{}; // Complex PN511 correlation peak
  double normCorr = 0.0;       // Normalized correlation magnitude in [0, 1]
  bool oddField = false;       // Middle PN63 inverted?
};

// Build zero-pilot complex VSB PN511 template (511 symbols) and PN63 template (63 symbols).
const std::vector<std::complex<double>>& complexPn511Template() {
  static const std::vector<std::complex<double>> kTmpl = [] {
    const auto full = buildAtscComplexFieldSync(false, false);
    return std::vector<std::complex<double>>(full.begin() + 4, full.begin() + 4 + 511);
  }();
  return kTmpl;
}

const std::vector<std::complex<double>>& complexPn63MidTemplate() {
  static const std::vector<std::complex<double>> kTmpl = [] {
    const auto full = buildAtscComplexFieldSync(false, false);
    // Middle PN63 starts at offset 4 + 511 + 63 = 578.
    return std::vector<std::complex<double>>(full.begin() + 578, full.begin() + 578 + 63);
  }();
  return kTmpl;
}

// Evaluate normalized PN511 correlation at a single candidate Field Sync start `fsIdx`.
void evalPn511At(const std::vector<std::complex<double>>& z,
                 std::complex<double> zMean,
                 const std::vector<std::complex<double>>& pn511Tmpl,
                 double tmplNorm,
                 std::size_t fsIdx,
                 std::complex<double>& outCorr,
                 double& outNormCorr) {
  const std::size_t start = fsIdx + 4u;
  if (start + 511u > z.size()) {
    outCorr = {0.0, 0.0};
    outNormCorr = 0.0;
    return;
  }
  std::complex<double> dot{0.0, 0.0};
  double zPow = 0.0;
  for (std::size_t i = 0; i < 511u; ++i) {
    const std::complex<double> v = z[start + i] - zMean;
    dot += v * std::conj(pn511Tmpl[i]);
    zPow += std::norm(v);
  }
  outCorr = dot;
  const double denom = std::sqrt(std::max(zPow, 1e-30)) * tmplNorm;
  outNormCorr = (denom > 0.0) ? (std::abs(dot) / denom) : 0.0;
}

// Acquire first Field Sync in `[0, searchLen)` using FFT cross-correlation, then track all
// subsequent Field Syncs spaced by `kAtscFieldSymbols`.
bool detectFieldSyncs(const std::vector<std::complex<double>>& z,
                      double minNormCorr,
                      std::vector<FieldSyncHit>& hits) {
  hits.clear();
  if (z.size() < kAtscFieldSyncKnownSymbols + 32u) return false;

  const auto& pn511Tmpl = complexPn511Template();
  const auto& pn63MidTmpl = complexPn63MidTemplate();
  double tmplPow = 0.0;
  for (const auto& v : pn511Tmpl) tmplPow += std::norm(v);
  const double tmplNorm = std::sqrt(tmplPow);

  // Estimate mean DC pilot in z so correlation is strictly zero-mean.
  std::complex<double> zMean{0.0, 0.0};
  const std::size_t meanCount = std::min<std::size_t>(z.size(), 131072u);
  for (std::size_t i = 0; i < meanCount; ++i) zMean += z[i];
  zMean /= static_cast<double>(meanCount);

  // FFT cross-correlation across the first ~1.05 Data Fields (guaranteed to include a Field Sync).
  const std::size_t searchSpan = std::min<std::size_t>(
      z.size() - kAtscFieldSyncKnownSymbols, kAtscFieldSymbols + 8192u);
  const std::size_t fftSize = nextPow2(searchSpan + 511u + 16u);
  std::vector<std::complex<double>> zFft(fftSize, {0.0, 0.0});
  std::vector<std::complex<double>> tFft(fftSize, {0.0, 0.0});
  const std::size_t copyLen = std::min(z.size(), searchSpan + 515u);
  for (std::size_t i = 0; i < copyLen; ++i) zFft[i] = z[i] - zMean;
  for (std::size_t i = 0; i < 511u; ++i) tFft[i] = pn511Tmpl[i];

  executeSingleFft(zFft, false);
  executeSingleFft(tFft, false);
  for (std::size_t k = 0; k < fftSize; ++k) zFft[k] *= std::conj(tFft[k]);
  executeSingleFft(zFft, true);

  // Find strongest correlation peak (corresponding to PN511 start = fsIdx + 4).
  std::size_t bestFsIdx = 0;
  double bestMag2 = -1.0;
  for (std::size_t fsIdx = 0; fsIdx < searchSpan; ++fsIdx) {
    const double m2 = std::norm(zFft[fsIdx + 4u]);
    if (m2 > bestMag2) {
      bestMag2 = m2;
      bestFsIdx = fsIdx;
    }
  }

  auto buildHit = [&](std::size_t centerFs, std::size_t radius) -> FieldSyncHit {
    FieldSyncHit h{};
    const std::size_t lo = (centerFs > radius) ? (centerFs - radius) : 0u;
    const std::size_t hi = std::min(z.size() - kAtscFieldSyncKnownSymbols, centerFs + radius);
    std::size_t bestIdx = centerFs;
    std::complex<double> bestC{0.0, 0.0};
    double bestNorm = -1.0;
    for (std::size_t idx = lo; idx <= hi; ++idx) {
      std::complex<double> c{};
      double nc = 0.0;
      evalPn511At(z, zMean, pn511Tmpl, tmplNorm, idx, c, nc);
      if (nc > bestNorm) {
        bestNorm = nc;
        bestC = c;
        bestIdx = idx;
      }
    }
    h.intStart = bestIdx;
    h.peak = bestC;
    h.normCorr = std::max(0.0, bestNorm);
    // Fractional refinement via parabolic interpolation of |C| at bestIdx-1, bestIdx, bestIdx+1.
    double delta = 0.0;
    if (bestIdx > 0 && bestIdx + 1u + kAtscFieldSyncKnownSymbols <= z.size()) {
      std::complex<double> cm{}, cp{};
      double nm = 0.0, np = 0.0;
      evalPn511At(z, zMean, pn511Tmpl, tmplNorm, bestIdx - 1u, cm, nm);
      evalPn511At(z, zMean, pn511Tmpl, tmplNorm, bestIdx + 1u, cp, np);
      const double y0 = std::abs(cm);
      const double y1 = std::abs(bestC);
      const double y2 = std::abs(cp);
      const double den = y0 - 2.0 * y1 + y2;
      if (std::abs(den) > 1e-12) {
        delta = std::clamp(0.5 * (y0 - y2) / den, -0.5, 0.5);
      }
    }
    h.fracStart = static_cast<double>(bestIdx) + delta;

    // Even/odd field parity via middle PN63 phase relative to PN511 peak.
    std::complex<double> midDot{0.0, 0.0};
    const std::size_t midBase = bestIdx + 578u;
    if (midBase + 63u <= z.size()) {
      for (std::size_t i = 0; i < 63u; ++i) {
        midDot += (z[midBase + i] - zMean) * std::conj(pn63MidTmpl[i]);
      }
    }
    h.oddField = std::real(midDot * std::conj(bestC)) < 0.0;
    return h;
  };

  FieldSyncHit firstHit = buildHit(bestFsIdx, 8u);
  if (firstHit.normCorr < minNormCorr) return false;
  // Always backstep to Field 0 when the initial peak landed on Field 1+ within the search span.
  while (firstHit.intStart >= kAtscFieldSymbols) {
    const FieldSyncHit prevHit = buildHit(firstHit.intStart - kAtscFieldSymbols, 128u);
    if (prevHit.normCorr >= 0.7 * minNormCorr) {
      firstHit = prevHit;
    } else {
      break;
    }
  }
  hits.push_back(firstHit);

  // Track all subsequent Field Syncs spaced by kAtscFieldSymbols across the CPI.
  std::size_t nextPred = firstHit.intStart + kAtscFieldSymbols;
  while (nextPred + kAtscFieldSyncKnownSymbols < z.size()) {
    FieldSyncHit nextHit = buildHit(nextPred, 128u);
    if (nextHit.normCorr >= 0.7 * minNormCorr) {
      hits.push_back(nextHit);
      nextPred = nextHit.intStart + kAtscFieldSymbols;
    } else {
      nextPred += kAtscFieldSymbols;
    }
  }
  return !hits.empty();
}

// Cached Ridge Least-Squares complex multipath CIR estimator from one Field Sync
// (704 known complex VSB symbols), supporting BOTH dense real-world channelizer/RF
// filter responses AND discrete long-delay pre-echoes [-L_pre..-1] and post-echoes
// [+1..+L_post]. Precomputes the regularized pseudoinverse (X^H X + lam*I)^{-1} X^H
// ONCE per (lPre, lPost) geometry so every Field Sync solve is a single O(L * nEq) GEMV!
struct FieldSyncOmpCache {
  int32_t lPre = 0;
  int32_t lPost = 0;
  std::size_t rStart = 0;
  std::size_t rEnd = 0;
  arma::cx_mat xEven;
  arma::cx_mat xOdd;
  arma::cx_mat pinvEven;
  arma::cx_mat pinvOdd;

  void prepare(int32_t pre, int32_t post) {
    if (lPre == pre && lPost == post && xEven.n_rows > 0) return;
    lPre = pre;
    lPost = post;
    const std::size_t L = static_cast<std::size_t>(lPre + lPost + 1);
    rStart = static_cast<std::size_t>(lPost) + 24u;
    rEnd = kAtscFieldSyncKnownSymbols - static_cast<std::size_t>(lPre) - 24u;
    const std::size_t nEq = rEnd - rStart;
    const auto xfsEven = buildAtscComplexFieldSync(false, true);
    const auto xfsOdd = buildAtscComplexFieldSync(true, true);

    xEven.set_size(nEq, L);
    xOdd.set_size(nEq, L);
    for (std::size_t idx = 0; idx < nEq; ++idx) {
      const std::size_t row = rStart + idx;
      for (std::size_t c = 0; c < L; ++c) {
        const int32_t lag = static_cast<int32_t>(c) - lPre;
        const std::size_t src = static_cast<std::size_t>(static_cast<int32_t>(row) - lag);
        xEven(idx, c) = xfsEven[src];
        xOdd(idx, c) = xfsOdd[src];
      }
    }
    auto buildPinv = [&](const arma::cx_mat& X) -> arma::cx_mat {
      arma::cx_mat G = X.t() * X;
      const double lam = 2e-3 * std::max(arma::trace(G).real() / static_cast<double>(L), 1e-12);
      G.diag() += lam;
      return arma::solve(G, X.t());
    };
    pinvEven = buildPinv(xEven);
    pinvOdd = buildPinv(xOdd);
  }
};

void estimateCirOmp(const FieldSyncOmpCache& cache,
                    const std::vector<std::complex<double>>& z,
                    std::size_t fsStart,
                    bool oddField,
                    std::vector<std::complex<double>>& hOut,
                    double& outResidualVar) {
  const arma::cx_mat& X = oddField ? cache.xOdd : cache.xEven;
  const arma::cx_mat& P = oddField ? cache.pinvOdd : cache.pinvEven;
  const std::size_t nEq = X.n_rows;
  const std::size_t L = X.n_cols;

  arma::cx_vec y(nEq);
  for (std::size_t idx = 0; idx < nEq; ++idx) {
    y(idx) = z[fsStart + cache.rStart + idx];
  }
  const arma::cx_vec h = P * y;
  const arma::cx_vec res = y - X * h;
  const double resNorm2 = arma::cdot(res, res).real();

  hOut.resize(L);
  for (std::size_t l = 0; l < L; ++l) hOut[l] = h(l);
  const double yNorm2 = std::max(arma::cdot(y, y).real(), 1e-30);
  // Degrees-of-freedom correction for L fitted CIR taps over nEq interior Field Sync equations
  // prevents ~2x noise-variance underestimation on weak/deep-notch channels.
  const double dofDen = static_cast<double>(std::max(
      std::max<std::size_t>(1u, nEq / 4u),
      (nEq > L) ? (nEq - L) : 0u));
  outResidualVar = std::max(resNorm2 / dofDen, 1e-6 * (yNorm2 / static_cast<double>(nEq)));
}

// Compute Segment Sync score across CPI after equalization: average correlation with [+5,-5,-5,+5].
double measureSegmentSyncScore(const std::vector<double>& yEq,
                               std::size_t firstFsStart) {
  const auto& seg = atscSegmentSyncSymbols();
  double sumCorr = 0.0;
  std::size_t count = 0;
  const std::size_t startMod = firstFsStart % kAtscSegmentSymbols;
  for (std::size_t pos = startMod; pos + 4u <= yEq.size(); pos += kAtscSegmentSymbols) {
    double c = 0.0;
    for (std::size_t j = 0; j < 4u; ++j) c += yEq[pos + j] * seg[j];
    sumCorr += c / 100.0; // 4 * 25 = 100 for exact match
    ++count;
  }
  return (count > 0) ? (sumCorr / static_cast<double>(count)) : 0.0;
}

struct EqFftCache {
  static constexpr std::size_t kEqFft = 16384;
  std::complex<double>* zBlock = nullptr;
  std::complex<double>* hBlock = nullptr;
  std::complex<double>* xBlock = nullptr;
  std::complex<double>* eqBlock = nullptr;
  fftw_plan fwdZ = nullptr;
  fftw_plan fwdH = nullptr;
  fftw_plan fwdX = nullptr;
  fftw_plan invEq = nullptr;
  std::vector<double> hVsb;
  std::vector<double> mRc;
  std::vector<double> inBand;
  double sumMRc = 0.0;
  double meanMRc = 0.0;

  void ensure() {
    if (fwdZ && fwdH && fwdX && invEq) return;
    buildAtscSymbolRateVsbFilter(kEqFft, hVsb, mRc);
    inBand.assign(kEqFft, 0.0);
    sumMRc = 0.0;
    for (std::size_t k = 0; k < kEqFft; ++k) {
      if (mRc[k] > 1e-6) inBand[k] = 1.0;
      sumMRc += mRc[k];
    }
    meanMRc = sumMRc / static_cast<double>(kEqFft);
    auto allocBuf = []() -> std::complex<double>* {
      auto* p = static_cast<std::complex<double>*>(
          fftw_malloc(sizeof(std::complex<double>) * kEqFft));
      if (!p) throw std::bad_alloc();
      return p;
    };
    zBlock = allocBuf();
    hBlock = allocBuf();
    xBlock = allocBuf();
    eqBlock = allocBuf();
    std::lock_guard<std::mutex> lock(remodFftwMutex());
    fwdZ = fftw_plan_dft_1d(static_cast<int>(kEqFft),
                            reinterpret_cast<fftw_complex*>(zBlock),
                            reinterpret_cast<fftw_complex*>(zBlock),
                            FFTW_FORWARD, FFTW_ESTIMATE);
    fwdH = fftw_plan_dft_1d(static_cast<int>(kEqFft),
                            reinterpret_cast<fftw_complex*>(hBlock),
                            reinterpret_cast<fftw_complex*>(hBlock),
                            FFTW_FORWARD, FFTW_ESTIMATE);
    fwdX = fftw_plan_dft_1d(static_cast<int>(kEqFft),
                            reinterpret_cast<fftw_complex*>(xBlock),
                            reinterpret_cast<fftw_complex*>(xBlock),
                            FFTW_FORWARD, FFTW_ESTIMATE);
    invEq = fftw_plan_dft_1d(static_cast<int>(kEqFft),
                             reinterpret_cast<fftw_complex*>(eqBlock),
                             reinterpret_cast<fftw_complex*>(eqBlock),
                             FFTW_BACKWARD, FFTW_ESTIMATE);
    if (!fwdZ || !fwdH || !fwdX || !invEq) {
      if (fwdZ) fftw_destroy_plan(fwdZ);
      if (fwdH) fftw_destroy_plan(fwdH);
      if (fwdX) fftw_destroy_plan(fwdX);
      if (invEq) fftw_destroy_plan(invEq);
      fwdZ = fwdH = fwdX = invEq = nullptr;
      fftw_free(zBlock); fftw_free(hBlock); fftw_free(xBlock); fftw_free(eqBlock);
      zBlock = hBlock = xBlock = eqBlock = nullptr;
      throw std::runtime_error("FFTW plan creation failed in AtscFullRemodulator IB-DFE");
    }
  }

  ~EqFftCache() {
    if (fwdZ || fwdH || fwdX || invEq) {
      std::lock_guard<std::mutex> lock(remodFftwMutex());
      if (fwdZ) fftw_destroy_plan(fwdZ);
      if (fwdH) fftw_destroy_plan(fwdH);
      if (fwdX) fftw_destroy_plan(fwdX);
      if (invEq) fftw_destroy_plan(invEq);
    }
    if (zBlock) fftw_free(zBlock);
    if (hBlock) fftw_free(hBlock);
    if (xBlock) fftw_free(xBlock);
    if (eqBlock) fftw_free(eqBlock);
  }
};

// Apply a linear phase trajectory exp(j * (phiAtAnchor + (k - anchor) * slope))
// over [begin, end) using a 4-way unrolled phasor recurrence re-anchored every 4096 samples.
template <typename ApplyFn>
void applyLinearPhasorSegment(std::size_t begin, std::size_t end,
                              double mag, double anchor, double phiAtAnchor,
                              double slope, ApplyFn&& apply) {
  if (begin >= end) return;
  const std::complex<double> step1 = std::polar(1.0, slope);
  const std::complex<double> step4 = std::polar(1.0, 4.0 * slope);
  constexpr std::size_t kReanchor = 4096;
  for (std::size_t chunk = begin; chunk < end; chunk += kReanchor) {
    const std::size_t chunkEnd = std::min(end, chunk + kReanchor);
    std::complex<double> o0 = std::polar(mag, phiAtAnchor + (static_cast<double>(chunk) - anchor) * slope);
    std::complex<double> o1 = blah2::math::cmul(o0, step1);
    std::complex<double> o2 = blah2::math::cmul(o1, step1);
    std::complex<double> o3 = blah2::math::cmul(o2, step1);
    std::size_t k = chunk;
    for (; k + 3u < chunkEnd; k += 4u) {
      apply(k, o0);
      apply(k + 1u, o1);
      apply(k + 2u, o2);
      apply(k + 3u, o3);
      o0 = blah2::math::cmul(o0, step4);
      o1 = blah2::math::cmul(o1, step4);
      o2 = blah2::math::cmul(o2, step4);
      o3 = blah2::math::cmul(o3, step4);
    }
    for (; k < chunkEnd; ++k) {
      apply(k, o0);
      o0 = blah2::math::cmul(o0, step1);
    }
  }
}

struct WhitenFftCache {
  static constexpr std::size_t kFft = 8192;
  static constexpr std::size_t kOverlap = 512;
  static constexpr std::size_t kStep = kFft - 2u * kOverlap; // 7168
  std::complex<double>* fftBuf = nullptr;
  fftw_plan fwdPlan = nullptr;
  fftw_plan invPlan = nullptr;
  std::vector<double> hann;

  void ensure() {
    if (fwdPlan && invPlan && fftBuf) return;
    hann.resize(kFft);
    for (std::size_t j = 0; j < kFft; ++j) {
      hann[j] = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(j) /
                                      static_cast<double>(kFft - 1u)));
    }
    fftBuf = static_cast<std::complex<double>*>(
        fftw_malloc(sizeof(std::complex<double>) * kFft));
    if (!fftBuf) throw std::bad_alloc();
    std::lock_guard<std::mutex> lock(remodFftwMutex());
    fwdPlan = fftw_plan_dft_1d(static_cast<int>(kFft),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               FFTW_FORWARD, FFTW_ESTIMATE);
    invPlan = fftw_plan_dft_1d(static_cast<int>(kFft),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               FFTW_BACKWARD, FFTW_ESTIMATE);
    if (!fwdPlan || !invPlan) {
      if (fwdPlan) fftw_destroy_plan(fwdPlan);
      if (invPlan) fftw_destroy_plan(invPlan);
      fwdPlan = invPlan = nullptr;
      fftw_free(fftBuf);
      fftBuf = nullptr;
      throw std::runtime_error("FFTW plan creation failed in AtscFullRemodulator whitener");
    }
  }

  ~WhitenFftCache() {
    if (fwdPlan || invPlan) {
      std::lock_guard<std::mutex> lock(remodFftwMutex());
      if (fwdPlan) fftw_destroy_plan(fwdPlan);
      if (invPlan) fftw_destroy_plan(invPlan);
    }
    if (fftBuf) fftw_free(fftBuf);
  }
};

// Mild zero-phase regularized spectral whitening across the ATSC 1.0 passband
// ([-2.69 MHz, +2.69 MHz] shifted to `centerFreqHz`, with smooth RRC rolloff taper
// to strictly zero out-of-band energy), preserving exact phase and RMS energy.
bool whitenAtscAmbiguityWaveform(std::vector<std::complex<double>>& buf,
                                 double sampleRateHz,
                                 double centerFreqHz,
                                 double symbolRateHz,
                                 double reg) {
  const std::size_t n = buf.size();
  if (n == 0u) return false;

  double inPow = 0.0;
  for (const auto& v : buf) inPow += v.real() * v.real() + v.imag() * v.imag();
  if (!(inPow > 0.0) || !std::isfinite(inPow)) return false;

  static thread_local WhitenFftCache cache;
  cache.ensure();
  constexpr std::size_t kFft = WhitenFftCache::kFft;
  constexpr std::size_t kOverlap = WhitenFftCache::kOverlap;
  constexpr std::size_t kStep = WhitenFftCache::kStep;
  auto* fftBuf = cache.fftBuf;
  const auto& hann = cache.hann;

  // Pass 1: Welch 50%-overlapping Hann-windowed PSD estimate across the full CPI.
  std::vector<double> psd(kFft, 0.0);
  std::size_t numBlocks = 0;
  if (n >= kFft) {
    constexpr std::size_t kHop = kFft / 2u;
    for (std::size_t start = 0; start + kFft <= n; start += kHop) {
      for (std::size_t j = 0; j < kFft; ++j) {
        fftBuf[j] = blah2::math::cscale(buf[start + j], hann[j]);
      }
      fftw_execute(cache.fwdPlan);
      for (std::size_t k = 0; k < kFft; ++k) {
        psd[k] += fftBuf[k].real() * fftBuf[k].real() + fftBuf[k].imag() * fftBuf[k].imag();
      }
      ++numBlocks;
    }
  } else {
    for (std::size_t j = 0; j < kFft; ++j) {
      if (j < n) {
        const double w = (n > 1u)
            ? (0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(j) / static_cast<double>(n - 1u))))
            : 1.0;
        fftBuf[j] = blah2::math::cscale(buf[j], w);
      } else {
        fftBuf[j] = {0.0, 0.0};
      }
    }
    fftw_execute(cache.fwdPlan);
    for (std::size_t k = 0; k < kFft; ++k) {
      psd[k] = fftBuf[k].real() * fftBuf[k].real() + fftBuf[k].imag() * fftBuf[k].imag();
    }
    numBlocks = 1u;
  }
  if (numBlocks == 0u) return false;

  const double invBlocks = 1.0 / static_cast<double>(numBlocks);
  for (double& p : psd) p *= invBlocks;
  if (numBlocks < 16u) {
    std::vector<double> smoothed(kFft, 0.0);
    for (std::size_t k = 0; k < kFft; ++k) {
      const std::size_t km = (k + kFft - 1u) % kFft;
      const std::size_t kp = (k + 1u) % kFft;
      smoothed[k] = 0.25 * psd[km] + 0.5 * psd[k] + 0.25 * psd[kp];
    }
    psd.swap(smoothed);
  }

  // Build zero-phase in-band whitening weights W(f) = H_rrc(f - fc) / sqrt(P(f) + reg * meanInBandPow).
  const double f0 = 0.25 * symbolRateHz; // 2.690559 MHz half-bandwidth
  const double f1 = (1.0 - kAtscRrcRolloff) * f0;
  const double f2 = (1.0 + kAtscRrcRolloff) * f0;
  const double dfBin = sampleRateHz / static_cast<double>(kFft);

  std::vector<double> hRrcMask(kFft, 0.0);
  double inBandPowSum = 0.0;
  std::size_t inBandBins = 0;
  for (std::size_t k = 0; k < kFft; ++k) {
    const double signedBin = (k <= kFft / 2u)
        ? static_cast<double>(k)
        : static_cast<double>(k) - static_cast<double>(kFft);
    const double f = signedBin * dfBin;
    const double af = std::abs(std::remainder(f - centerFreqHz, sampleRateHz));
    if (af <= f0) {
      inBandPowSum += psd[k];
      ++inBandBins;
    }
    double hRc = 0.0;
    if (af <= f1) {
      hRc = 1.0;
    } else if (af < f2) {
      hRc = 0.5 * (1.0 + std::cos(kPi * (af - f1) / (f2 - f1)));
    }
    hRrcMask[k] = std::sqrt(hRc);
  }
  if (inBandBins == 0u) return false;
  const double meanInBandPow = inBandPowSum / static_cast<double>(inBandBins);
  if (!(meanInBandPow > 0.0) || !std::isfinite(meanInBandPow)) return false;

  const double regFloor = reg * meanInBandPow;
  std::vector<double> weights(kFft, 0.0);
  for (std::size_t k = 0; k < kFft; ++k) {
    if (hRrcMask[k] > 0.0) {
      weights[k] = hRrcMask[k] / std::sqrt(psd[k] + regFloor);
    }
  }

  // Pass 2: Overlap-save zero-phase spectral whitening.
  std::vector<std::complex<double>> out(n, {0.0, 0.0});
  const double invN = 1.0 / static_cast<double>(kFft);
  double outPow = 0.0;
  for (std::size_t outPos = 0; outPos < n; outPos += kStep) {
    const int64_t inStart = static_cast<int64_t>(outPos) - static_cast<int64_t>(kOverlap);
    for (std::size_t j = 0; j < kFft; ++j) {
      const int64_t idx = inStart + static_cast<int64_t>(j);
      fftBuf[j] = (idx >= 0 && idx < static_cast<int64_t>(n))
          ? buf[static_cast<std::size_t>(idx)]
          : std::complex<double>{0.0, 0.0};
    }
    fftw_execute(cache.fwdPlan);
    for (std::size_t k = 0; k < kFft; ++k) {
      fftBuf[k] = blah2::math::cscale(fftBuf[k], weights[k]);
    }
    fftw_execute(cache.invPlan);
    const std::size_t validCount = std::min(kStep, n - outPos);
    for (std::size_t j = 0; j < validCount; ++j) {
      const auto v = blah2::math::cscale(fftBuf[kOverlap + j], invN);
      out[outPos + j] = v;
      outPow += v.real() * v.real() + v.imag() * v.imag();
    }
  }

  if (!(outPow > 0.0) || !std::isfinite(outPow)) return false;
  const double rmsScale = std::sqrt(inPow / outPow);
  for (auto& v : out) v = blah2::math::cscale(v, rmsScale);
  buf.swap(out);
  return true;
}

} // namespace

// ============================================================================
// AtscFullRemodulator
// ============================================================================

AtscFullRemodulator::AtscFullRemodulator(Config config) : config_(config) {
  if (config_.minimumSampleRateHz < 5400000u ||
      !(config_.minimumDurationSeconds > 0.0) ||
      !(config_.maximumAbsoluteCfoHz > 0.0) ||
      config_.precursorTaps < 0 || config_.postcursorTaps < 0 ||
      config_.precursorTaps + config_.postcursorTaps > 512 ||
      !std::isfinite(config_.minimumDurationSeconds) ||
      !std::isfinite(config_.maximumAbsoluteCfoHz) ||
      !std::isfinite(config_.ambiguityWhiteningReg) ||
      !(config_.ambiguityWhiteningReg > 0.0) ||
      !std::isfinite(config_.minimumFieldSyncCorr) ||
      !std::isfinite(config_.minimumMerDb) ||
      !std::isfinite(config_.minimumRemodCorrelation) ||
      !std::isfinite(config_.holdMinimumMerDb) ||
      !std::isfinite(config_.holdMinimumRemodCorrelation) ||
      config_.holdMinimumMerDb > config_.minimumMerDb ||
      config_.holdMinimumRemodCorrelation > config_.minimumRemodCorrelation) {
    throw std::invalid_argument("Invalid AtscFullRemodulator configuration");
  }
}

void AtscFullRemodulator::reset() {
  hasTrackedState_ = false;
  trackedCfoHz_ = 0.0;
  trackedScoPpm_ = 0.0;
  lockHeld_ = false;
  consecutiveGraceCpis_ = 0u;
  consecutiveFailCpis_ = 0u;
}

AtscFullRemodulator::Metrics AtscFullRemodulator::process(
    const std::vector<std::complex<double>>& input,
    std::vector<std::complex<double>>& clutterOutput,
    std::vector<std::complex<double>>& ambiguityOutput) {
  return process(IqSampleView(input.data(), input.size()), clutterOutput, ambiguityOutput);
}

AtscFullRemodulator::Metrics AtscFullRemodulator::process(
    const std::deque<std::complex<double>>& input,
    std::vector<std::complex<double>>& clutterOutput,
    std::vector<std::complex<double>>& ambiguityOutput) {
  return process(IqSampleView(input), clutterOutput, ambiguityOutput);
}

AtscFullRemodulator::Metrics AtscFullRemodulator::process(
    IqSampleView input,
    std::vector<std::complex<double>>& clutterOutput,
    std::vector<std::complex<double>>& ambiguityOutput) {
  const auto tStart = std::chrono::steady_clock::now();
  Metrics metrics{};
  metrics.sampleRateHz = config_.sampleRateHz;
  metrics.requiredMinSampleRateHz = config_.minimumSampleRateHz;
  metrics.samples = input.size();

  auto finish = [&](const std::string& reason) -> Metrics {
    metrics.reason = reason;
    const auto tEnd = std::chrono::steady_clock::now();
    metrics.processingMs = std::chrono::duration<double, std::milli>(tEnd - tStart).count();
    return metrics;
  };
  auto finishFail = [&](const std::string& reason) -> Metrics {
    lockHeld_ = false;
    consecutiveGraceCpis_ = 0u;
    ++consecutiveFailCpis_;
    if (consecutiveFailCpis_ > config_.maxTrackedStateCoastCpis) {
      hasTrackedState_ = false;
      trackedCfoHz_ = 0.0;
      trackedScoPpm_ = 0.0;
    }
    return finish(reason);
  };

  // Stage 1: Explicit 6.0 MHz physical bandwidth & duration admission gate (fail-closed).
  if (config_.sampleRateHz < config_.minimumSampleRateHz) {
    metrics.bandwidthSufficient = false;
    return finishFail("insufficient_bandwidth_for_8vsb_remod");
  }
  metrics.bandwidthSufficient = true;

  const double fs = static_cast<double>(config_.sampleRateHz);
  const std::size_t minSamples = static_cast<std::size_t>(
      std::ceil(config_.minimumDurationSeconds * fs));
  if (input.size() < std::max<std::size_t>(1024u, minSamples)) {
    return finishFail("insufficient_samples");
  }
  metrics.available = true;

  // Normalize input to exact unit RMS internally so all thresholds, regularization,
  // and MMSE gamma are 100% invariant to SDR ADC scaling (1e-6 .. 1e+6).
  double sumPow = 0.0;
  const std::size_t rmsStep = std::max<std::size_t>(1u, input.size() / 65536u);
  std::size_t rmsCount = 0;
  for (std::size_t i = 0; i < input.size(); i += rmsStep) {
    const auto v = input.at(i);
    if (!std::isfinite(v.real()) || !std::isfinite(v.imag())) {
      return finishFail("non_finite_input");
    }
    sumPow += std::norm(v);
    ++rmsCount;
  }
  const double inputRms = std::sqrt(sumPow / static_cast<double>(std::max<std::size_t>(1u, rmsCount)));
  if (!(inputRms > 0.0) || !std::isfinite(inputRms)) {
    return finishFail("zero_input_energy");
  }
  const double invInputRms = 1.0 / inputRms;

  auto sampleAt = [&](std::size_t i) -> std::complex<double> {
    return input.at(i) * invInputRms;
  };

  // Stage 2: Coarse + fine pilot CFO estimation.
  double pilotCfoHz = 0.0;
  if (!estimatePilotCfo(input.size(), sampleAt, fs, config_.maximumAbsoluteCfoHz, pilotCfoHz)) {
    return finishFail("cfo_estimation_failed");
  }
  metrics.cfoHz = pilotCfoHz;

  // Stage 3: Matched RRC filter + 2x FFT upsampling to 2*fs.
  std::vector<std::complex<double>> r2x;
  matchedFilterAndUpsample2x(input.size(), sampleAt, fs, pilotCfoHz, r2x);

  // Stage 4: Fast Field Sync acquisition (only resample the first ~1.06 Data Fields to acquire
  // Field Sync 0, then narrow windows around subsequent Field Syncs spaced by 260,416 symbols!).
  // This avoids resampling all 5.38M symbols twice on a 500 ms CPI while keeping exact SCO lock!
  static const KaiserSincResampler kResampler(0.39, 8.0);
  const double initSymRate = hasTrackedState_
      ? kAtscSymbolRateHz * (1.0 + trackedScoPpm_ * 1e-6)
      : kAtscSymbolRateHz;
  const double initStep2x = (2.0 * fs) / initSymRate;
  const std::size_t initNumSyms = static_cast<std::size_t>(
      std::floor(static_cast<double>(r2x.size() - 24u) / initStep2x));
  if (initNumSyms < kAtscFieldSyncKnownSymbols + 1024u) {
    return finishFail("insufficient_symbols");
  }

  std::vector<FieldSyncHit> hits;
  {
    // Acquire Field Sync 0 from just the first ~1.05 Data Fields (~270K symbols).
    const std::size_t acqSyms = std::min<std::size_t>(
        initNumSyms, kAtscFieldSymbols + 12288u);
    std::vector<std::complex<double>> zAcq;
    resampleAndShiftToSymbolGrid(kResampler, r2x, 0.0, initStep2x, acqSyms, fs, 0.0, zAcq);

    std::vector<FieldSyncHit> firstHits;
    if (!detectFieldSyncs(zAcq, config_.minimumFieldSyncCorr, firstHits)) {
      return finishFail("field_sync_not_locked");
    }
    hits.push_back(firstHits.front());

    // Estimate mean DC pilot from acquisition slice for narrow-window tracking across the full CPI.
    std::complex<double> zMean{0.0, 0.0};
    const std::size_t meanCount = std::min<std::size_t>(zAcq.size(), 131072u);
    for (std::size_t i = 0; i < meanCount; ++i) zMean += zAcq[i];
    zMean /= static_cast<double>(meanCount);

    const auto& pn511Tmpl = complexPn511Template();
    const auto& pn63MidTmpl = complexPn63MidTemplate();
    double tmplPow = 0.0;
    for (const auto& v : pn511Tmpl) tmplPow += std::norm(v);
    const double tmplNorm = std::sqrt(tmplPow);

    // Track all subsequent Field Syncs via tiny ~1,024-symbol resampled windows!
    std::size_t nextPred = hits.front().intStart + kAtscFieldSymbols;
    constexpr std::size_t kWinRadius = 160u;
    std::vector<std::complex<double>> zWin;
    while (nextPred + kAtscFieldSyncKnownSymbols + kWinRadius < initNumSyms) {
      const std::size_t winStart = (nextPred > kWinRadius) ? (nextPred - kWinRadius) : 0u;
      const std::size_t winLen = std::min<std::size_t>(
          2u * kWinRadius + kAtscFieldSyncKnownSymbols + 8u, initNumSyms - winStart);
      zWin.resize(winLen);
      static constexpr std::complex<double> kPosJ[4] = {
          {1.0, 0.0}, {0.0, 1.0}, {-1.0, 0.0}, {0.0, -1.0}};
      for (std::size_t j = 0; j < winLen; ++j) {
        const std::size_t symN = winStart + j;
        zWin[j] = kResampler.sampleAt(
            r2x.data(), r2x.size(), static_cast<double>(symN) * initStep2x) * kPosJ[symN & 3u];
      }

      std::size_t bestLocal = 0;
      std::complex<double> bestC{0.0, 0.0};
      double bestNorm = -1.0;
      const std::size_t searchEnd = winLen - kAtscFieldSyncKnownSymbols;
      for (std::size_t idx = 0; idx <= searchEnd; ++idx) {
        std::complex<double> c{};
        double nc = 0.0;
        evalPn511At(zWin, zMean, pn511Tmpl, tmplNorm, idx, c, nc);
        if (nc > bestNorm) {
          bestNorm = nc;
          bestC = c;
          bestLocal = idx;
        }
      }
      if (bestNorm >= 0.7 * config_.minimumFieldSyncCorr) {
        FieldSyncHit h{};
        h.intStart = winStart + bestLocal;
        h.peak = bestC;
        h.normCorr = bestNorm;
        double delta = 0.0;
        if (bestLocal > 0 && bestLocal + 1u + kAtscFieldSyncKnownSymbols <= winLen) {
          std::complex<double> cm{}, cp{};
          double nm = 0.0, np = 0.0;
          evalPn511At(zWin, zMean, pn511Tmpl, tmplNorm, bestLocal - 1u, cm, nm);
          evalPn511At(zWin, zMean, pn511Tmpl, tmplNorm, bestLocal + 1u, cp, np);
          const double y0 = std::abs(cm), y1 = std::abs(bestC), y2 = std::abs(cp);
          const double den = y0 - 2.0 * y1 + y2;
          if (std::abs(den) > 1e-12) delta = std::clamp(0.5 * (y0 - y2) / den, -0.5, 0.5);
        }
        h.fracStart = static_cast<double>(h.intStart) + delta;
        std::complex<double> midDot{0.0, 0.0};
        const std::size_t midBase = bestLocal + 578u;
        if (midBase + 63u <= winLen) {
          for (std::size_t i = 0; i < 63u; ++i) {
            midDot += (zWin[midBase + i] - zMean) * std::conj(pn63MidTmpl[i]);
          }
        }
        h.oddField = std::real(midDot * std::conj(bestC)) < 0.0;
        hits.push_back(h);
        nextPred = h.intStart + kAtscFieldSymbols;
      } else {
        nextPred += kAtscFieldSymbols;
      }
    }
  }

  // Compute exact symbol clock offset (SCO) & fractional timing offset from Field Sync positions.
  double refinedStep2x = initStep2x;
  double mFs0 = hits[0].fracStart * initStep2x;

  if (hits.size() >= 2) {
    const std::size_t M = hits.size();
    const double basePos = hits[0].fracStart;
    double sumX = 0.0, sumY = 0.0, sumXX = 0.0, sumXY = 0.0;
    for (std::size_t i = 0; i < M; ++i) {
      const double fieldIdx = std::round(
          (hits[i].fracStart - basePos) / static_cast<double>(kAtscFieldSymbols));
      const double x = fieldIdx * static_cast<double>(kAtscFieldSymbols);
      sumX += x;
      sumY += hits[i].fracStart;
      sumXX += x * x;
      sumXY += x * hits[i].fracStart;
    }
    const double nD = static_cast<double>(M);
    const double denom = nD * sumXX - sumX * sumX;
    if (denom > 1e-6) {
      const double slopePos = (nD * sumXY - sumX * sumY) / denom;
      const double interceptPos = (sumY - slopePos * sumX) / nD;
      // Guard against outlier false peaks: SCO must be physically plausible (< 200 ppm).
      if (std::abs(slopePos - 1.0) < 2e-4) {
        refinedStep2x = initStep2x * slopePos;
      }
      mFs0 = interceptPos * initStep2x;
    }
  }
  // Exact startPos2x so Field Sync 0 at physical position mFs0 lands on an EXACT integer
  // symbol index under refinedStep2x (even when mFs0 is hundreds of thousands of symbols
  // into the CPI and SCO != 0!).
  double startPos2x = mFs0 - std::round(mFs0 / refinedStep2x) * refinedStep2x;

  const double actualSymRateHz = (2.0 * fs) / refinedStep2x;
  const double scoPpm = (actualSymRateHz / kAtscSymbolRateHz - 1.0) * 1e6;
  // Critical ATSC VSB physics: pilot frequency is -actualSymRateHz/4 + trueCfoHz.
  // Stage 2 removed pilotCfoHz relative to nominal -kAtscSymbolRateHz/4, leaving the pilot
  // at -kAtscSymbolRateHz/4 in r2x. Multiplying by (+j)^n at actualSymRateHz shifts the
  // spectrum up by +actualSymRateHz/4, introducing +(actualSymRateHz - kAtscSymbolRateHz)/4 Hz
  // unless we compensate that exact SCO frequency shift here!
  const double scoPilotShiftHz = 0.25 * (actualSymRateHz - kAtscSymbolRateHz);

  // Resample ONCE onto the exact symbol-locked, timing-aligned grid with SCO pilot shift removed!
  if (startPos2x < 0.0) startPos2x += refinedStep2x;
  const std::size_t numSyms = static_cast<std::size_t>(
      std::floor((static_cast<double>(r2x.size() - 24u) - startPos2x) / refinedStep2x));
  if (numSyms < kAtscFieldSyncKnownSymbols + 1024u) {
    return finishFail("insufficient_symbols_after_lock");
  }
  std::vector<std::complex<double>> z;
  resampleAndShiftToSymbolGrid(
      kResampler, r2x, startPos2x, refinedStep2x, numSyms, fs, scoPilotShiftHz, z);
  // Update Field Sync peaks cleanly using narrow +-8-symbol windows around the locked integer positions!
  {
    std::complex<double> zMean{0.0, 0.0};
    const std::size_t meanCount = std::min<std::size_t>(z.size(), 131072u);
    for (std::size_t i = 0; i < meanCount; ++i) zMean += z[i];
    zMean /= static_cast<double>(meanCount);
    const auto& pn511Tmpl = complexPn511Template();
    const auto& pn63MidTmpl = complexPn63MidTemplate();
    double tmplPow = 0.0;
    for (const auto& v : pn511Tmpl) tmplPow += std::norm(v);
    const double tmplNorm = std::sqrt(tmplPow);

    const std::size_t lockedFs0 = static_cast<std::size_t>(
        std::llround((mFs0 - startPos2x) / refinedStep2x));
    std::vector<FieldSyncHit> lockedHits;
    for (std::size_t k = 0;; ++k) {
      const std::size_t pred = lockedFs0 + k * kAtscFieldSymbols;
      if (pred + kAtscFieldSyncKnownSymbols > numSyms) break;
      const std::size_t lo = (pred > 8u) ? (pred - 8u) : 0u;
      const std::size_t hi = std::min(numSyms - kAtscFieldSyncKnownSymbols, pred + 8u);
      std::size_t bestIdx = pred;
      std::complex<double> bestC{0.0, 0.0};
      double bestNorm = -1.0;
      for (std::size_t idx = lo; idx <= hi; ++idx) {
        std::complex<double> c{};
        double nc = 0.0;
        evalPn511At(z, zMean, pn511Tmpl, tmplNorm, idx, c, nc);
        if (nc > bestNorm) {
          bestNorm = nc;
          bestC = c;
          bestIdx = idx;
        }
      }
      if (bestNorm >= 0.7 * config_.minimumFieldSyncCorr) {
        FieldSyncHit h{};
        h.intStart = bestIdx;
        h.fracStart = static_cast<double>(bestIdx);
        h.peak = bestC;
        h.normCorr = bestNorm;
        std::complex<double> midDot{0.0, 0.0};
        const std::size_t midBase = bestIdx + 578u;
        if (midBase + 63u <= numSyms) {
          for (std::size_t i = 0; i < 63u; ++i) {
            midDot += (z[midBase + i] - zMean) * std::conj(pn63MidTmpl[i]);
          }
        }
        h.oddField = std::real(midDot * std::conj(bestC)) < 0.0;
        lockedHits.push_back(h);
      }
    }
    if (lockedHits.empty()) return finishFail("field_sync_lost_after_refinement");
    hits = std::move(lockedHits);
  }

  // Now track the exact per-Field-Sync carrier phase trajectory across all locked Field Syncs
  // (compensating for any (+j)^deltaN quarter-turn) so BOTH constant residual CFO AND real-world
  // SDR crystal thermal drift / slow LO phase wander over 500 ms are cleanly removed from z[n]!
  double residualCfoHz = 0.0;
  if (hits.size() >= 2) {
    const std::size_t M = hits.size();
    std::vector<double> unwrappedPhase(M, 0.0);
    std::vector<double> symPos(M, 0.0);
    std::vector<double> symTimes(M, 0.0);
    const std::size_t baseInt = hits[0].intStart;
    double prevAngle = std::arg(hits[0].peak);
    unwrappedPhase[0] = prevAngle;
    symPos[0] = static_cast<double>(baseInt);
    symTimes[0] = 0.0;
    for (std::size_t i = 1; i < M; ++i) {
      const int64_t deltaN = static_cast<int64_t>(hits[i].intStart) - static_cast<int64_t>(baseInt);
      const int mod4 = static_cast<int>(((deltaN % 4) + 4) % 4);
      static constexpr std::complex<double> kNegJ[4] = {
          {1.0, 0.0}, {0.0, -1.0}, {-1.0, 0.0}, {0.0, 1.0}};
      const double ang = std::arg(hits[i].peak * kNegJ[mod4]);
      double diff = ang - prevAngle;
      while (diff > kPi) diff -= 2.0 * kPi;
      while (diff < -kPi) diff += 2.0 * kPi;
      unwrappedPhase[i] = unwrappedPhase[i - 1] + diff;
      prevAngle = ang;
      symPos[i] = static_cast<double>(hits[i].intStart);
      symTimes[i] = static_cast<double>(deltaN) / actualSymRateHz;
    }
    double sumT = 0.0, sumP = 0.0, sumTT = 0.0, sumTP = 0.0;
    for (std::size_t i = 0; i < M; ++i) {
      sumT += symTimes[i];
      sumP += unwrappedPhase[i];
      sumTT += symTimes[i] * symTimes[i];
      sumTP += symTimes[i] * unwrappedPhase[i];
    }
    const double nD = static_cast<double>(M);
    const double denom = nD * sumTT - sumT * sumT;
    if (denom > 1e-12) {
      const double candResid = ((nD * sumTP - sumT * sumP) / denom) / (2.0 * kPi);
      if (std::isfinite(candResid) && std::abs(candResid) < 20.0) {
        residualCfoHz = candResid;
      }
    }

    // De-rotate z[n] using smooth piecewise-linear phase relative to Field Sync 0 so
    // non-linear SDR LO thermal chirp across a 500 ms CPI never degrades edge-field MER!
    const double basePhase = unwrappedPhase[0];
    const double firstSlope = (symPos[1] > symPos[0])
        ? ((unwrappedPhase[1] - unwrappedPhase[0]) / (symPos[1] - symPos[0]))
        : 0.0;
    const double lastSlope = (symPos[M - 1] > symPos[M - 2])
        ? ((unwrappedPhase[M - 1] - unwrappedPhase[M - 2]) / (symPos[M - 1] - symPos[M - 2]))
        : 0.0;
    auto derotateAt = [&](std::size_t idx, const std::complex<double>& rot) {
      z[idx] = blah2::math::cmul(z[idx], rot);
    };
    std::size_t cur = 0;
    if (symPos[0] >= 0.0) {
      const std::size_t firstEnd = std::min(numSyms, static_cast<std::size_t>(std::floor(symPos[0])) + 1u);
      applyLinearPhasorSegment(cur, firstEnd, 1.0, symPos[0], 0.0, -firstSlope, derotateAt);
      cur = firstEnd;
    }
    for (std::size_t s = 0; s + 1u < M && cur < numSyms; ++s) {
      const double t0 = symPos[s], t1 = symPos[s + 1u];
      const std::size_t segEnd = (t1 >= 0.0)
          ? std::min(numSyms, static_cast<std::size_t>(std::floor(t1)) + 1u)
          : 0u;
      if (segEnd > cur) {
        const double slope = (t1 > t0) ? ((unwrappedPhase[s + 1u] - unwrappedPhase[s]) / (t1 - t0)) : 0.0;
        applyLinearPhasorSegment(cur, segEnd, 1.0, t0, -(unwrappedPhase[s] - basePhase), -slope, derotateAt);
        cur = segEnd;
      }
    }
    if (cur < numSyms) {
      applyLinearPhasorSegment(cur, numSyms, 1.0, symPos[M - 1], -(unwrappedPhase[M - 1] - basePhase), -lastSlope, derotateAt);
    }
  }

  const double totalCfoHz = pilotCfoHz + scoPilotShiftHz + residualCfoHz;
  metrics.cfoHz = totalCfoHz;
  metrics.residualCfoHz = residualCfoHz;
  metrics.symbolClockOffsetPpm = scoPpm;

  metrics.fieldSyncCount = hits.size();
  metrics.decodedSymbols = numSyms;
  double meanCorr = 0.0;
  for (const auto& h : hits) meanCorr += h.normCorr;
  metrics.fieldSyncCorr = meanCorr / static_cast<double>(hits.size());
  if (metrics.fieldSyncCorr < config_.minimumFieldSyncCorr) {
    return finishFail("field_sync_corr_below_threshold");
  }
  metrics.locked = true;

  // Stage 5: Per-Field OMP Complex Multipath Channel Estimation.
  const int32_t lPre = config_.precursorTaps;
  const int32_t lPost = config_.postcursorTaps;
  const std::size_t L = static_cast<std::size_t>(lPre + lPost + 1);
  static thread_local FieldSyncOmpCache ompCache;
  ompCache.prepare(lPre, lPost);

  std::vector<std::size_t> validFsStarts;
  std::vector<bool> validFsOdd;
  std::vector<std::vector<std::complex<double>>> fieldCirs;
  double meanNoiseVar = 0.0;

  for (const auto& h : hits) {
    if (h.intStart + kAtscFieldSyncKnownSymbols <= numSyms) {
      std::vector<std::complex<double>> cir;
      double resVar = 0.0;
      estimateCirOmp(ompCache, z, h.intStart, h.oddField, cir, resVar);
      if (std::abs(cir[static_cast<std::size_t>(lPre)]) > 1e-12) {
        validFsStarts.push_back(h.intStart);
        validFsOdd.push_back(h.oddField);
        fieldCirs.push_back(std::move(cir));
        meanNoiseVar += resVar;
      }
    }
  }
  if (fieldCirs.empty()) {
    return finishFail("channel_estimation_failed");
  }
  meanNoiseVar /= static_cast<double>(fieldCirs.size());

  bool channelStaticAcrossCpi = false;
  // Check temporal stationarity across Field Syncs: if quasi-static, smooth/average to reduce CIR noise.
  if (fieldCirs.size() >= 2) {
    double minPairCorr = 1.0;
    for (std::size_t i = 1; i < fieldCirs.size(); ++i) {
      std::complex<double> dot{0.0, 0.0};
      double p0 = 0.0, p1 = 0.0;
      for (std::size_t l = 0; l < L; ++l) {
        dot += fieldCirs[i][l] * std::conj(fieldCirs[i - 1][l]);
        p0 += std::norm(fieldCirs[i - 1][l]);
        p1 += std::norm(fieldCirs[i][l]);
      }
      const double corr = (p0 > 0.0 && p1 > 0.0) ? (std::abs(dot) / std::sqrt(p0 * p1)) : 0.0;
      minPairCorr = std::min(minPairCorr, corr);
    }
    double halfCorr = 0.0;
    double evenOddCorr = 0.0;
    if (fieldCirs.size() >= 4) {
      const std::size_t half = fieldCirs.size() / 2;
      std::vector<std::complex<double>> hA(L, {0.0, 0.0}), hB(L, {0.0, 0.0});
      std::vector<std::complex<double>> hEv(L, {0.0, 0.0}), hOd(L, {0.0, 0.0});
      for (std::size_t i = 0; i < fieldCirs.size(); ++i) {
        auto& hHalf = (i < half) ? hA : hB;
        auto& hPar = ((i & 1u) == 0u) ? hEv : hOd;
        for (std::size_t l = 0; l < L; ++l) {
          hHalf[l] += fieldCirs[i][l];
          hPar[l] += fieldCirs[i][l];
        }
      }
      auto cirCorr = [&](const std::vector<std::complex<double>>& u,
                         const std::vector<std::complex<double>>& v) -> double {
        std::complex<double> dot{0.0, 0.0};
        double pU = 0.0, pV = 0.0;
        for (std::size_t l = 0; l < L; ++l) {
          dot += v[l] * std::conj(u[l]);
          pU += std::norm(u[l]);
          pV += std::norm(v[l]);
        }
        return (pU > 0.0 && pV > 0.0) ? (std::abs(dot) / std::sqrt(pU * pV)) : 0.0;
      };
      halfCorr = cirCorr(hA, hB);
      evenOddCorr = cirCorr(hEv, hOd);
    }
    const bool staticByHalves = fieldCirs.size() >= 4 &&
        ((minPairCorr > 0.95 && halfCorr > 0.995) ||
         (minPairCorr > 0.90 && halfCorr > 0.990 && evenOddCorr > 0.993));
    if (minPairCorr > 0.992 || staticByHalves) {
      channelStaticAcrossCpi = true;
      // Strictly static channel across CPI: coherent average gives +10*log10(M) dB CIR SNR!
      std::vector<std::complex<double>> avg(L, {0.0, 0.0});
      for (const auto& c : fieldCirs) {
        for (std::size_t l = 0; l < L; ++l) avg[l] += c[l];
      }
      const double invM = 1.0 / static_cast<double>(fieldCirs.size());
      for (auto& v : avg) v *= invM;
      for (auto& c : fieldCirs) c = avg;
    } else if (minPairCorr > 0.94 && fieldCirs.size() >= 3) {
      // Slowly varying channel: 3-point triangular smoothing [0.25, 0.5, 0.25] + endpoint smoothing.
      auto orig = fieldCirs;
      const std::size_t last = fieldCirs.size() - 1;
      for (std::size_t l = 0; l < L; ++l) {
        fieldCirs[0][l] = 0.75 * orig[0][l] + 0.25 * orig[1][l];
        fieldCirs[last][l] = 0.75 * orig[last][l] + 0.25 * orig[last - 1][l];
      }
      for (std::size_t i = 1; i + 1 < fieldCirs.size(); ++i) {
        for (std::size_t l = 0; l < L; ++l) {
          fieldCirs[i][l] = 0.25 * orig[i - 1][l] + 0.5 * orig[i][l] + 0.25 * orig[i + 1][l];
        }
      }
    }
  }

  // Helper to linearly interpolate CIR at any symbol position `symPos`.
  auto interpCirAt = [&](double symPos, std::vector<std::complex<double>>& hOut) {
    hOut.resize(L);
    if (fieldCirs.size() == 1 || symPos <= static_cast<double>(validFsStarts.front())) {
      hOut = fieldCirs.front();
      return;
    }
    if (symPos >= static_cast<double>(validFsStarts.back())) {
      hOut = fieldCirs.back();
      return;
    }
    auto it = std::upper_bound(validFsStarts.begin(), validFsStarts.end(),
                               static_cast<std::size_t>(symPos));
    const std::size_t idx1 = static_cast<std::size_t>(std::distance(validFsStarts.begin(), it));
    const std::size_t idx0 = idx1 - 1u;
    const double t0 = static_cast<double>(validFsStarts[idx0]);
    const double t1 = static_cast<double>(validFsStarts[idx1]);
    const double w = (t1 > t0) ? std::clamp((symPos - t0) / (t1 - t0), 0.0, 1.0) : 0.0;
    for (std::size_t l = 0; l < L; ++l) {
      hOut[l] = (1.0 - w) * fieldCirs[idx0][l] + w * fieldCirs[idx1][l];
    }
  };

  // Compute pre-equalizer MER (direct-path phase-aligned only, NO multipath cancellation)
  // and multipath impulse response telemetry.
  {
    const auto& hMid = fieldCirs[fieldCirs.size() / 2];
    const std::complex<double> h0 = hMid[static_cast<std::size_t>(lPre)];
    const double h0Pow = std::max(std::norm(h0), 1e-30);
    double mpPow = 0.0;
    double weightedTau = 0.0;
    double weightedTau2 = 0.0;
    double totalPow = 0.0;
    double maxPreUs = 0.0;
    double maxPostUs = 0.0;
    for (std::size_t l = 0; l < L; ++l) {
      const double p = std::norm(hMid[l]);
      const int32_t lag = static_cast<int32_t>(l) - lPre;
      const double tauUs = static_cast<double>(lag) / kAtscSymbolRateHz * 1e6;
      if (lag != 0) mpPow += p;
      if (p > 0.005 * h0Pow) {
        totalPow += p;
        weightedTau += p * tauUs;
        weightedTau2 += p * tauUs * tauUs;
        if (lag < 0) maxPreUs = std::max(maxPreUs, -tauUs);
        if (lag > 0) maxPostUs = std::max(maxPostUs, tauUs);
      }
    }
    metrics.multipathEnergyRatioDb = (mpPow > 1e-30)
        ? (10.0 * std::log10(mpPow / h0Pow))
        : -100.0;
    metrics.preEchoDelayUs = maxPreUs;
    metrics.postEchoDelayUs = maxPostUs;
    if (totalPow > 0.0) {
      const double meanTau = weightedTau / totalPow;
      metrics.delaySpreadUs = std::sqrt(std::max(0.0, weightedTau2 / totalPow - meanTau * meanTau));
    }

    // Measure pre-equalizer MER on a 65536-symbol sample around the first Field Sync.
    const std::size_t sampleStart = validFsStarts.front();
    const std::size_t sampleCount = std::min<std::size_t>(65536u, numSyms - sampleStart);
    double preMse = 0.0;
    const std::complex<double> invH0 = std::conj(h0) / h0Pow;
    for (std::size_t i = 0; i < sampleCount; ++i) {
      const double yRaw = std::real(z[sampleStart + i] * invH0) - kAtscPilotAmplitude;
      const double d = yRaw - hardSlice8Vsb(yRaw);
      preMse += d * d;
    }
    preMse /= static_cast<double>(std::max<std::size_t>(1, sampleCount));
    metrics.preEqualizerMerDb = 10.0 * std::log10(21.0 / std::max(preMse, 1e-12));
  }

  // Stage 6: Turbo IB-DFE Complex Equalizer + 12-Way Viterbi + RS(207,187) FEC!
  constexpr std::size_t kEqFft = EqFftCache::kEqFft;
  constexpr std::size_t kEqOverlap = 512;
  constexpr std::size_t kEqStep = kEqFft - 2u * kEqOverlap; // 15360

  static thread_local EqFftCache eqCache;
  eqCache.ensure();
  const auto& hVsb = eqCache.hVsb;
  const auto& mRc = eqCache.mRc;
  const auto& inBand = eqCache.inBand;
  const double sumMRc = eqCache.sumMRc;
  const double meanMRc = eqCache.meanMRc;
  auto* zBlock = eqCache.zBlock;
  auto* hBlock = eqCache.hBlock;
  auto* xBlock = eqCache.xBlock;
  auto* eqBlock = eqCache.eqBlock;
  const fftw_plan fwdZ = eqCache.fwdZ;
  const fftw_plan fwdH = eqCache.fwdH;
  const fftw_plan fwdX = eqCache.fwdX;
  const fftw_plan invEq = eqCache.invEq;

  std::vector<double> yEq(numSyms, 0.0);
  std::vector<double> aClean(numSyms, 0.0);
  std::vector<std::complex<double>> hLocal(L);
  const double invEqN = 1.0 / static_cast<double>(kEqFft);
  const double curNoiseVarInit = std::max(meanNoiseVar, 1e-12);
  double curNoiseVar = curNoiseVarInit;
  double rho = 0.0;
  AtscFecStats finalFecStats{};
  const uint32_t totalPasses = config_.ibdfeIterations + 1u;

  const std::size_t numEqBlocks = (numSyms + kEqStep - 1u) / kEqStep;
  const bool cacheZFreq = (totalPasses > 1u) && (numEqBlocks * kEqFft <= 8u * 1024u * 1024u);
  std::vector<std::complex<double>> zFreqCache;
  if (cacheZFreq) {
    zFreqCache.resize(numEqBlocks * kEqFft);
    for (std::size_t b = 0; b < numEqBlocks; ++b) {
      const std::size_t outPos = b * kEqStep;
      const int64_t inStart = static_cast<int64_t>(outPos) - static_cast<int64_t>(kEqOverlap);
      for (std::size_t j = 0; j < kEqFft; ++j) {
        const int64_t idx = inStart + static_cast<int64_t>(j);
        zBlock[j] = (idx >= 0 && idx < static_cast<int64_t>(numSyms))
            ? z[static_cast<std::size_t>(idx)]
            : std::complex<double>{0.0, 0.0};
      }
      fftw_execute(fwdZ);
      std::copy_n(zBlock, kEqFft, zFreqCache.data() + b * kEqFft);
    }
  }

  auto loadAndFftH = [&](const std::vector<std::complex<double>>& cir) {
    std::fill_n(hBlock, kEqFft, std::complex<double>{0.0, 0.0});
    for (int32_t l = 0; l <= lPost; ++l) {
      hBlock[static_cast<std::size_t>(l)] = cir[static_cast<std::size_t>(lPre + l)];
    }
    for (int32_t l = -lPre; l < 0; ++l) {
      hBlock[kEqFft + static_cast<std::size_t>(l)] = cir[static_cast<std::size_t>(lPre + l)];
    }
    fftw_execute(fwdH);
  };

  const bool staticChannel = channelStaticAcrossCpi || fieldCirs.size() == 1u;
  std::vector<std::complex<double>> staticFNorm;
  std::vector<std::complex<double>> staticBVal;
  if (staticChannel) {
    staticFNorm.resize(kEqFft);
    staticBVal.resize(kEqFft);
  }

  for (uint32_t pass = 0; pass < totalPasses; ++pass) {
    // Compute scale-invariant mean channel power |H|^2 across passband so gamma
    // always reflects true SNR regardless of input amplitude scaling!
    double refCirPow = 0.0;
    for (const auto& tap : fieldCirs[fieldCirs.size() / 2]) refCirPow += std::norm(tap);
    refCirPow = std::max(refCirPow, 1e-18);
    const double gamma = std::max(
        (curNoiseVar / std::max(meanMRc, 1e-6)) / (4.0 * 22.5625),
        1e-4 * refCirPow);
    const double oneMinusRho2 = std::max(0.0, 1.0 - rho * rho);

    if (staticChannel) {
      loadAndFftH(fieldCirs.front());
      double muSum = 0.0;
      for (std::size_t k = 0; k < kEqFft; ++k) {
        if (inBand[k] == 0.0) {
          staticFNorm[k] = {0.0, 0.0};
          continue;
        }
        const auto hk = hBlock[k];
        const double hAbs2 = hk.real() * hk.real() + hk.imag() * hk.imag();
        const double invDen = 1.0 / (oneMinusRho2 * hAbs2 + gamma);
        const std::complex<double> fVal{hk.real() * invDen, -hk.imag() * invDen};
        staticFNorm[k] = fVal;
        muSum += (hAbs2 * invDen) * mRc[k];
      }
      const double mu = std::max(muSum / std::max(sumMRc, 1e-12), 1e-12);
      const double invMu = 1.0 / mu;
      for (std::size_t k = 0; k < kEqFft; ++k) {
        if (inBand[k] == 0.0) {
          staticFNorm[k] = {0.0, 0.0};
          staticBVal[k] = {0.0, 0.0};
        } else {
          const auto fn = blah2::math::cscale(staticFNorm[k], invMu);
          staticFNorm[k] = fn;
          if (pass > 0) {
            const auto fh = blah2::math::cmul(fn, hBlock[k]);
            staticBVal[k] = blah2::math::cscale({fh.real() - 1.0, fh.imag()}, hVsb[k]);
          }
        }
      }
    }

    for (std::size_t b = 0; b < numEqBlocks; ++b) {
      const std::size_t outPos = b * kEqStep;
      const std::size_t validCount = std::min(kEqStep, numSyms - outPos);
      const int64_t inStart = static_cast<int64_t>(outPos) - static_cast<int64_t>(kEqOverlap);

      const std::complex<double>* zFreq = nullptr;
      if (cacheZFreq) {
        zFreq = zFreqCache.data() + b * kEqFft;
      } else {
        for (std::size_t j = 0; j < kEqFft; ++j) {
          const int64_t idx = inStart + static_cast<int64_t>(j);
          zBlock[j] = (idx >= 0 && idx < static_cast<int64_t>(numSyms))
              ? z[static_cast<std::size_t>(idx)]
              : std::complex<double>{0.0, 0.0};
        }
        fftw_execute(fwdZ);
        zFreq = zBlock;
      }

      if (staticChannel) {
        if (pass == 0) {
          for (std::size_t k = 0; k < kEqFft; ++k) {
            eqBlock[k] = blah2::math::cmul(staticFNorm[k], zFreq[k]);
          }
        } else {
          for (std::size_t j = 0; j < kEqFft; ++j) {
            const int64_t idx = inStart + static_cast<int64_t>(j);
            xBlock[j] = (idx >= 0 && idx < static_cast<int64_t>(numSyms))
                ? std::complex<double>{aClean[static_cast<std::size_t>(idx)] + kAtscPilotAmplitude, 0.0}
                : std::complex<double>{0.0, 0.0};
          }
          fftw_execute(fwdX);
          for (std::size_t k = 0; k < kEqFft; ++k) {
            if (inBand[k] == 0.0) {
              eqBlock[k] = {0.0, 0.0};
              continue;
            }
            eqBlock[k] = blah2::math::cmul(staticFNorm[k], zFreq[k]) -
                         blah2::math::cmul(staticBVal[k], xBlock[k]);
          }
        }
      } else {
        const double midSym = static_cast<double>(outPos) + 0.5 * static_cast<double>(validCount);
        interpCirAt(midSym, hLocal);
        loadAndFftH(hLocal);

        double muSum = 0.0;
        for (std::size_t k = 0; k < kEqFft; ++k) {
          if (inBand[k] == 0.0) {
            eqBlock[k] = {0.0, 0.0};
            continue;
          }
          const auto hk = hBlock[k];
          const double hAbs2 = hk.real() * hk.real() + hk.imag() * hk.imag();
          const double invDen = 1.0 / (oneMinusRho2 * hAbs2 + gamma);
          eqBlock[k] = {hk.real() * invDen, -hk.imag() * invDen};
          muSum += (hAbs2 * invDen) * mRc[k];
        }
        const double mu = std::max(muSum / std::max(sumMRc, 1e-12), 1e-12);
        const double invMu = 1.0 / mu;

        if (pass == 0) {
          for (std::size_t k = 0; k < kEqFft; ++k) {
            eqBlock[k] = blah2::math::cmul(blah2::math::cscale(eqBlock[k], invMu), zFreq[k]);
          }
        } else {
          for (std::size_t j = 0; j < kEqFft; ++j) {
            const int64_t idx = inStart + static_cast<int64_t>(j);
            xBlock[j] = (idx >= 0 && idx < static_cast<int64_t>(numSyms))
                ? std::complex<double>{aClean[static_cast<std::size_t>(idx)] + kAtscPilotAmplitude, 0.0}
                : std::complex<double>{0.0, 0.0};
          }
          fftw_execute(fwdX);
          for (std::size_t k = 0; k < kEqFft; ++k) {
            if (inBand[k] == 0.0) {
              eqBlock[k] = {0.0, 0.0};
              continue;
            }
            const auto fNorm = blah2::math::cscale(eqBlock[k], invMu);
            const auto fh = blah2::math::cmul(fNorm, hBlock[k]);
            const std::complex<double> bVal{fh.real() - 1.0, fh.imag()};
            const auto xTil = blah2::math::cscale(xBlock[k], hVsb[k]);
            eqBlock[k] = blah2::math::cmul(fNorm, zFreq[k]) - blah2::math::cmul(bVal, xTil);
          }
        }
      }

      fftw_execute(invEq);
      for (std::size_t j = 0; j < validCount; ++j) {
        yEq[outPos + j] = eqBlock[kEqOverlap + j].real() * invEqN - kAtscPilotAmplitude;
      }
    }

    // Check convergence cheaply before Viterbi using full-CPI hard-sliced MER (exact GPU parity):
    // on pass >= 1, if hard-sliced MER already >= 19 dB, run final RS(207,187) FEC directly.
    bool earlyConverged = false;
    if (pass >= 1 && pass + 1u < totalPasses && numSyms > 0u) {
      double pMse = 0.0;
      for (std::size_t i = 0; i < numSyms; ++i) {
        const double y = yEq[i];
        const double d = y - hardSlice8Vsb(y);
        pMse += d * d;
      }
      const double estMer = 10.0 * std::log10(21.0 / std::max(pMse / static_cast<double>(numSyms), 1e-12));
      if (estMer >= 19.0) earlyConverged = true;
    }

    // Run 12-way Soft-Decision Viterbi (and full RS(207,187) on the final/converged pass!).
    const bool runRsNow = (earlyConverged || pass + 1u == totalPasses) && config_.enableRsFec;
    finalFecStats = AtscTrellisCodec::decodeAndReencodeSymbols(
        yEq, validFsStarts, validFsOdd, runRsNow, aClean);

    // Measure post-equalizer MSE & MER against the Viterbi/RS-decoded clean symbols!
    double mse = 0.0;
    std::size_t hardMismatch = 0;
    for (std::size_t i = 0; i < numSyms; ++i) {
      const double err = yEq[i] - aClean[i];
      mse += err * err;
      if (hardSlice8Vsb(yEq[i]) != aClean[i]) ++hardMismatch;
    }
    mse /= static_cast<double>(numSyms);
    metrics.equalizerMse = mse;
    metrics.postEqualizerMerDb = 10.0 * std::log10(21.0 / std::max(mse, 1e-12));
    metrics.estimatedSer = static_cast<double>(hardMismatch) / static_cast<double>(numSyms);

    if (earlyConverged) break;

    // After 12-way Viterbi, residual symbol error power is ~10-50x lower than hard-sliced MSE;
    // compute conservative reliability rho for the next IB-DFE pass.
    const double hardSer = metrics.estimatedSer;
    // Approximate post-Viterbi residual SER conservatively from hardSer:
    const double estVitSer = std::min(hardSer, 0.5 * hardSer * hardSer + 0.02 * hardSer);
    rho = std::clamp(1.0 - (4.0 * estVitSer) / 21.0, 0.0, 0.996);

    // Data-Aided CIR Refinement after pass 0 ONLY when Viterbi achieved genuinely clean
    // decisions (rho > 0.96, MER >= 15.5 dB, hard SER < 0.12) so noisy weak-channel
    // Pass-0 decisions never corrupt a clean averaged Field-Sync CIR.
    // Uses linear 16K overlap-save VSB filtering and exact linear correlation over the
    // 15360-block-aligned interior window (zero circular wrap-around, exact GPU parity).
    if (pass == 0 && pass + 1u < totalPasses && numSyms >= 16384u && rho > 0.96 &&
        metrics.postEqualizerMerDb >= 15.5 && hardSer < 0.12) {
      constexpr std::size_t kDaWinSyms = 65536u;
      const std::size_t numSolves = channelStaticAcrossCpi ? 1u : fieldCirs.size();
      std::vector<std::complex<double>> uTxDa;
      bool anySolved = false;
      for (std::size_t fIdx = 0; fIdx < numSolves; ++fIdx) {
        const std::size_t center = channelStaticAcrossCpi
            ? validFsStarts[fieldCirs.size() / 2]
            : validFsStarts[fIdx];
        const std::size_t winLen = std::min(kDaWinSyms, numSyms);
        const std::size_t winStart = (center + winLen <= numSyms) ? center : (numSyms - winLen);
        const std::size_t daBlocks = (winLen + kEqStep - 1u) / kEqStep;
        const std::size_t firstBlk = winStart / kEqStep;
        const std::size_t alignedStart = firstBlk * kEqStep;
        const std::size_t alignedLen = std::min(daBlocks * kEqStep, numSyms - alignedStart);
        if (alignedLen <= L + 256u) continue;

        uTxDa.resize(alignedLen);
        for (std::size_t b = 0; b < daBlocks; ++b) {
          const std::size_t outPos = (firstBlk + b) * kEqStep;
          const int64_t inStart = static_cast<int64_t>(outPos) - static_cast<int64_t>(kEqOverlap);
          for (std::size_t j = 0; j < kEqFft; ++j) {
            const int64_t idx = inStart + static_cast<int64_t>(j);
            xBlock[j] = (idx >= 0 && idx < static_cast<int64_t>(numSyms))
                ? std::complex<double>{aClean[static_cast<std::size_t>(idx)] + kAtscPilotAmplitude, 0.0}
                : std::complex<double>{0.0, 0.0};
          }
          fftw_execute(fwdX);
          for (std::size_t k = 0; k < kEqFft; ++k) {
            eqBlock[k] = blah2::math::cscale(xBlock[k], hVsb[k]);
          }
          fftw_execute(invEq);
          const std::size_t validCount = std::min(kEqStep, alignedLen - b * kEqStep);
          for (std::size_t j = 0; j < validCount; ++j) {
            uTxDa[b * kEqStep + j] = blah2::math::cscale(eqBlock[kEqOverlap + j], invEqN);
          }
        }

        const std::size_t nStart = std::max<std::size_t>(static_cast<std::size_t>(lPre) + 256u, L);
        if (alignedLen <= nStart + L) continue;
        const std::size_t nEnd = alignedLen - L;

        arma::cx_vec rhs(L);
        std::vector<std::complex<double>> rxx(L, {0.0, 0.0});
        const char* fftDaCirEnv = std::getenv("VW_ATSC_DACIR_FFT");
        const bool fftDaCirEnabled = !(fftDaCirEnv && std::strcmp(fftDaCirEnv, "0") == 0);
        const std::size_t leftHalo = (L > 0u) ? (L - 1u) : 0u;
        const std::size_t rightHalo = static_cast<std::size_t>(lPre);
        if (fftDaCirEnabled && kEqFft > leftHalo + rightHalo && nEnd > nStart) {
          // Masked tiled 16384-pt FFT correlation (exact finite-window linear correlation,
          // zero circular wrap-around aliasing: leftHalo = L-1, rightHalo = lPre,
          // maxCoreLen = 16384 - (L-1) - lPre -> 16096 for L=241, lPre=48 -> 5 tiles).
          const std::size_t maxCoreLen = kEqFft - leftHalo - rightHalo;
          std::vector<std::complex<double>> sZx(kEqFft, {0.0, 0.0});
          std::vector<std::complex<double>> sXx(kEqFft, {0.0, 0.0});
          for (std::size_t tileStart = nStart; tileStart < nEnd; tileStart += maxCoreLen) {
            const std::size_t tileEnd = std::min(tileStart + maxCoreLen, nEnd);
            const std::size_t coreLen = tileEnd - tileStart;
            std::copy_n(z.data() + alignedStart + tileStart, coreLen, zBlock);
            std::fill_n(zBlock + coreLen, kEqFft - coreLen, std::complex<double>{0.0, 0.0});
            std::copy_n(uTxDa.data() + tileStart, coreLen, hBlock);
            std::fill_n(hBlock + coreLen, kEqFft - coreLen, std::complex<double>{0.0, 0.0});
            const std::size_t refPrefix = coreLen + rightHalo;
            std::copy_n(uTxDa.data() + tileStart, refPrefix, xBlock);
            std::fill_n(xBlock + refPrefix, kEqFft - leftHalo - refPrefix, std::complex<double>{0.0, 0.0});
            if (leftHalo > 0u) {
              std::copy_n(uTxDa.data() + tileStart - leftHalo, leftHalo, xBlock + kEqFft - leftHalo);
            }
            fftw_execute(fwdZ);
            fftw_execute(fwdH);
            fftw_execute(fwdX);
            for (std::size_t k = 0; k < kEqFft; ++k) {
              sZx[k] += blah2::math::cmul_conj(zBlock[k], xBlock[k]);
              sXx[k] += blah2::math::cmul_conj(hBlock[k], xBlock[k]);
            }
          }
          std::copy_n(sZx.data(), kEqFft, eqBlock);
          fftw_execute(invEq);
          for (std::size_t c = 0; c < L; ++c) {
            const int32_t lagZx = static_cast<int32_t>(c) - lPre;
            const std::size_t idxZx = (lagZx >= 0)
                ? static_cast<std::size_t>(lagZx)
                : (kEqFft - static_cast<std::size_t>(-lagZx));
            rhs(c) = blah2::math::cscale(eqBlock[idxZx], invEqN);
          }
          std::copy_n(sXx.data(), kEqFft, eqBlock);
          fftw_execute(invEq);
          for (std::size_t c = 0; c < L; ++c) {
            rxx[c] = blah2::math::cscale(eqBlock[c], invEqN);
          }
          rxx[0] = {rxx[0].real(), 0.0};
        } else {
          for (std::size_t c = 0; c < L; ++c) {
            const int32_t lagZx = static_cast<int32_t>(c) - lPre;
            const int32_t lagXx = static_cast<int32_t>(c);
            std::complex<double> accZx{0.0, 0.0}, accXx{0.0, 0.0};
            for (std::size_t n = nStart; n < nEnd; ++n) {
              const auto& zn = z[alignedStart + n];
              const auto& xn = uTxDa[n];
              accZx += blah2::math::cmul_conj(zn, uTxDa[static_cast<std::size_t>(static_cast<int64_t>(n) - lagZx)]);
              accXx += blah2::math::cmul_conj(xn, uTxDa[static_cast<std::size_t>(static_cast<int64_t>(n) - lagXx)]);
            }
            rhs(c) = accZx;
            rxx[c] = accXx;
          }
        }

        arma::cx_mat R(L, L);
        const double r0 = std::max(rxx[0].real(), 1e-12);
        for (std::size_t i = 0; i < L; ++i) {
          for (std::size_t j = 0; j < L; ++j) {
            R(i, j) = (i >= j) ? rxx[i - j] : std::conj(rxx[j - i]);
          }
          R(i, i) += 2e-4 * r0;
        }
        arma::cx_vec hRefined;
        if (arma::solve(hRefined, R, rhs, arma::solve_opts::fast)) {
          anySolved = true;
          if (channelStaticAcrossCpi) {
            for (auto& cir : fieldCirs) {
              for (std::size_t l = 0; l < L; ++l) cir[l] = hRefined(l);
            }
          } else {
            for (std::size_t l = 0; l < L; ++l) fieldCirs[fIdx][l] = hRefined(l);
          }
        }
      }
      // Scale post-equalizer symbol MSE back into channel-output noise variance units!
      if (anySolved) {
        curNoiseVar = std::max((mse / 21.0) * refCirPow * 4.0 * 22.5625 * meanMRc,
                               1e-5 * refCirPow * meanMRc * 4.0 * 22.5625);
      }
    }
  }

  // Compute channel-model fit correlation `remodCorrelation = |<z, h*x_clean>| / (||z||*||h*x_clean||)`
  // across the full CPI using the cached thread-local eq FFT buffers.
  {
    std::complex<double> dot{0.0, 0.0};
    double pZ = 0.0, pM = 0.0;
    std::vector<std::complex<double>> staticHVsbH;
    if (staticChannel) {
      loadAndFftH(fieldCirs.front());
      staticHVsbH.resize(kEqFft);
      for (std::size_t k = 0; k < kEqFft; ++k)
        staticHVsbH[k] = blah2::math::cscale(hBlock[k], hVsb[k]);
    }
    for (std::size_t outPos = 0; outPos < numSyms; outPos += kEqStep) {
      const std::size_t validCount = std::min(kEqStep, numSyms - outPos);
      if (!staticChannel) {
        const double midSym = static_cast<double>(outPos) + 0.5 * static_cast<double>(validCount);
        interpCirAt(midSym, hLocal);
        loadAndFftH(hLocal);
      }

      const int64_t inStart = static_cast<int64_t>(outPos) - static_cast<int64_t>(kEqOverlap);
      for (std::size_t j = 0; j < kEqFft; ++j) {
        const int64_t idx = inStart + static_cast<int64_t>(j);
        xBlock[j] = (idx >= 0 && idx < static_cast<int64_t>(numSyms))
            ? std::complex<double>{aClean[static_cast<std::size_t>(idx)] + kAtscPilotAmplitude, 0.0}
            : std::complex<double>{0.0, 0.0};
      }
      fftw_execute(fwdX);
      if (staticChannel) {
        for (std::size_t k = 0; k < kEqFft; ++k) {
          eqBlock[k] = blah2::math::cmul(xBlock[k], staticHVsbH[k]);
        }
      } else {
        for (std::size_t k = 0; k < kEqFft; ++k) {
          eqBlock[k] = blah2::math::cmul(blah2::math::cscale(xBlock[k], hVsb[k]), hBlock[k]);
        }
      }
      fftw_execute(invEq);

      // Avoid edge margin where overlap-save starts/ends at CPI boundary.
      const std::size_t jBegin = (outPos == 0) ? 256u : 0u;
      const std::size_t jEnd = (outPos + validCount == numSyms && validCount > 256u)
          ? (validCount - 256u)
          : validCount;
      for (std::size_t j = jBegin; j < jEnd; ++j) {
        const auto zm = blah2::math::cscale(eqBlock[kEqOverlap + j], invEqN);
        const auto zr = z[outPos + j];
        dot += blah2::math::cmul_conj(zr, zm);
        pZ += zr.real() * zr.real() + zr.imag() * zr.imag();
        pM += zm.real() * zm.real() + zm.imag() * zm.imag();
      }
    }
    metrics.remodCorrelation = (pZ > 0.0 && pM > 0.0)
        ? (std::abs(dot) / std::sqrt(pZ * pM))
        : 0.0;
  }

  metrics.segmentSyncScore = measureSegmentSyncScore(yEq, validFsStarts.front());
  metrics.rsTotalSegments = finalFecStats.totalRsSegments;
  metrics.rsCorrectedSegments = finalFecStats.correctedRsSegments;
  metrics.rsUncorrectedSegments = finalFecStats.uncorrectedRsSegments;
  metrics.rsCorrectedBytes = finalFecStats.correctedRsBytes;

  // Fail-closed acquire/hold hysteresis quality gates BEFORE committing outputs!
  const bool merFinite = std::isfinite(metrics.postEqualizerMerDb);
  const bool corrFinite = std::isfinite(metrics.remodCorrelation);
  const bool inAcquire = merFinite && corrFinite &&
      metrics.postEqualizerMerDb >= config_.minimumMerDb &&
      metrics.remodCorrelation >= config_.minimumRemodCorrelation;
  const bool inHold = !inAcquire && lockHeld_ &&
      (consecutiveGraceCpis_ < config_.maxHoldGraceCpis) &&
      merFinite && corrFinite &&
      metrics.postEqualizerMerDb >= config_.holdMinimumMerDb &&
      metrics.remodCorrelation >= config_.holdMinimumRemodCorrelation;
  if (!inAcquire && !inHold) {
    const double merFloor = (lockHeld_ && consecutiveGraceCpis_ < config_.maxHoldGraceCpis)
        ? config_.holdMinimumMerDb
        : config_.minimumMerDb;
    if (!merFinite || metrics.postEqualizerMerDb < merFloor) {
      return finishFail("mer_below_threshold");
    }
    return finishFail("remod_correlation_below_threshold");
  }

  // Stage 7: Clean 8-VSB Remodulation & Exact Direct-Path Phase/Gain/Timing Alignment!
  AtscModulationParams modParams{};
  modParams.sampleRateHz = fs;
  modParams.symbolRateHz = actualSymRateHz;
  modParams.startSymbolOffset = -startPos2x / refinedStep2x;
  modParams.cfoHz = totalCfoHz;
  modParams.complexGain = {1.0, 0.0};
  modParams.includePilot = true;

  std::vector<std::complex<double>> uTx;
  buildAtscSymbolRateTxWaveform(aClean, modParams.includePilot, uTx);

  std::vector<std::complex<double>> xUnitWithPilot;
  resampleAndModulateAtscTxWaveform(uTx, input.size(), modParams, xUnitWithPilot);

  std::vector<std::complex<double>> xUnitNoPilot;
  subtractAtscAnalyticalPilot(xUnitWithPilot, modParams, xUnitNoPilot);

  // Fine sub-sample direct-path delay polish: evaluate |<r[k], xUnitNoPilot[k - lag]>| at
  // lags -1, 0, +1 (samples) over an interior slice so any tiny fractional timing residual
  // absorbed by the equalizer's mainlobe taps h[-1..+1] is removed to <0.002 samples!
  {
    const std::size_t evalStart = std::min<std::size_t>(2048u, input.size() / 8u);
    const std::size_t evalLen = std::min<std::size_t>(input.size() - 2u * evalStart, 65536u);
    if (evalLen > 1024u) {
      auto corrAtLag = [&](int lag) -> double {
        std::complex<double> dot{0.0, 0.0};
        for (std::size_t k = 0; k < evalLen; ++k) {
          dot += blah2::math::cmul_conj(sampleAt(evalStart + k), xUnitNoPilot[evalStart + k - lag]);
        }
        return std::abs(dot);
      };
      const double cm = corrAtLag(-1);
      const double c0 = corrAtLag(0);
      const double cp = corrAtLag(+1);
      const double den = cm - 2.0 * c0 + cp;
      if (std::abs(den) > 1e-12 && c0 >= cm && c0 >= cp) {
        const double lagSamples = std::clamp(0.5 * (cm - cp) / den, -0.5, 0.5);
        if (std::abs(lagSamples) > 0.003) {
          // If peak is at r[k] ~ x[k - lagSamples], x needs to shift later by +lagSamples
          // -> startSymbolOffset shifts by -lagSamples * (actualSymRateHz / fs)!
          modParams.startSymbolOffset -= lagSamples * (actualSymRateHz / fs);
          resampleAndModulateAtscTxWaveform(uTx, input.size(), modParams, xUnitWithPilot);
          subtractAtscAnalyticalPilot(xUnitWithPilot, modParams, xUnitNoPilot);
        }
      }
    }
  }

  // Measure exact direct-path complex gain & smooth common-mode SDR LO phase trajectory
  // across the CPI by projecting received input onto the zero-mean pilot-free remodulated
  // data signal in ~5 ms coherent blocks (orthogonal to pilot & all echoes |tau| >= 1 sym!).
  // Tracking the smooth direct-path LO phase preserves common-mode phase coherence between
  // the remodulated reference and surveillance channel even under SDR crystal thermal drift!
  const std::size_t margin = std::min<std::size_t>(512u, input.size() / 8u);
  const std::size_t blockSamples = std::max<std::size_t>(
      4096u, static_cast<std::size_t>(std::llround(0.005 * fs)));
  const std::size_t usableStart = margin;
  const std::size_t usableEnd = input.size() - margin;
  const std::size_t usableLen = (usableEnd > usableStart) ? (usableEnd - usableStart) : 0u;
  const std::size_t numBlocks = std::max<std::size_t>(1u, usableLen / blockSamples);

  std::vector<double> blockCenter(numBlocks, 0.0);
  std::vector<double> blockPhase(numBlocks, 0.0);
  double pRefTotal = 0.0, pInTotal = 0.0, magDotSum = 0.0;

  for (std::size_t b = 0; b < numBlocks; ++b) {
    const std::size_t bStart = usableStart + (b * usableLen) / numBlocks;
    const std::size_t bEnd = usableStart + ((b + 1u) * usableLen) / numBlocks;
    std::complex<double> bDot{0.0, 0.0};
    double bRefPow = 0.0;
    for (std::size_t k = bStart; k < bEnd; ++k) {
      const std::complex<double> r = sampleAt(k);
      const std::complex<double> x = xUnitNoPilot[k];
      bDot += blah2::math::cmul_conj(r, x);
      bRefPow += x.real() * x.real() + x.imag() * x.imag();
      pInTotal += r.real() * r.real() + r.imag() * r.imag();
    }
    pRefTotal += bRefPow;
    magDotSum += std::abs(bDot);
    blockCenter[b] = 0.5 * static_cast<double>(bStart + bEnd);
    double ang = std::arg(bDot);
    if (b > 0) {
      double diff = ang - blockPhase[b - 1];
      while (diff > kPi) diff -= 2.0 * kPi;
      while (diff < -kPi) diff += 2.0 * kPi;
      blockPhase[b] = blockPhase[b - 1] + diff;
    } else {
      blockPhase[b] = ang;
    }
  }
  if (!(pRefTotal > 0.0) || !(pInTotal > 0.0)) {
    return finishFail("remod_energy_zero");
  }

  // Fit average residual frequency slope across blocks for accurate CFO telemetry.
  double finePhaseSlopeRadPerSample = 0.0;
  if (numBlocks >= 2) {
    double sumK = 0.0, sumP = 0.0, sumKK = 0.0, sumKP = 0.0;
    for (std::size_t b = 0; b < numBlocks; ++b) {
      sumK += blockCenter[b];
      sumP += blockPhase[b];
      sumKK += blockCenter[b] * blockCenter[b];
      sumKP += blockCenter[b] * blockPhase[b];
    }
    const double nB = static_cast<double>(numBlocks);
    const double den = nB * sumKK - sumK * sumK;
    if (den > 1e-6) {
      finePhaseSlopeRadPerSample = (nB * sumKP - sumK * sumP) / den;
    }
  }

  const double directMag = (magDotSum / pRefTotal) * inputRms;
  if (!std::isfinite(directMag) || !(directMag > 0.0)) {
    return finishFail("direct_path_gain_invalid");
  }
  const double phaseAt0 = (numBlocks >= 2)
      ? (blockPhase[0] - (blockPhase[1] - blockPhase[0]) * blockCenter[0] /
                             std::max(blockCenter[1] - blockCenter[0], 1.0))
      : blockPhase[0];
  metrics.directPathGain = std::polar(directMag, phaseAt0);
  metrics.directPathCorrelation = magDotSum / std::sqrt(pInTotal * pRefTotal);
  metrics.cfoHz = totalCfoHz + finePhaseSlopeRadPerSample * fs / (2.0 * kPi);

  // Optional ATSC 1.0 Mismatched CAF Reference (Palmer, Searle, Kulpa):
  // Zero-weight Data Segment Syncs (4 symbols/segment) and Data Field Syncs (832 symbols/field)
  // on a separate `aAmbiguity` symbol stream BEFORE pulse shaping & upsampling so pulse shaping
  // avoids out-of-band splatter, while keeping `clutterOutput` (ECA reference) 100% untouched!
  std::vector<std::complex<double>> xUnitAmbigBlanked;
  const std::vector<std::complex<double>>* ambigSource =
      config_.suppressPilotInAmbiguityOutput ? &xUnitNoPilot : &xUnitWithPilot;
  double ambigRmsScale = 1.0;
  if (config_.blankSyncsInAmbiguityOutput && !validFsStarts.empty()) {
    std::vector<double> aAmbiguity = aClean;
    const int64_t fs0 = static_cast<int64_t>(validFsStarts.front());
    std::size_t blankedCount = 0;
    // Symmetrically energy-balance the 4 data segments before and 4 after Field Sync segment 0
    // (+12.5% -> 8 * 828 * 0.125 = 828 data symbols) so zeroing the 832-symbol Field Sync removes
    // all non-zero-delay Field Sync ghosts WITHOUT inducing a periodic -49.9 dB zero-delay
    // power-notch ghost at +-41.33 Hz / +-82.66 Hz!
    constexpr std::size_t kBalanceHalfSegs = 4u;
    constexpr double kBalanceGain = 1.0 + 1.0 / (2.0 * static_cast<double>(kBalanceHalfSegs));
    for (std::size_t i = 0; i < numSyms; ++i) {
      const int64_t rel = static_cast<int64_t>(i) - fs0;
      const int64_t fieldNum = (rel >= 0)
          ? (rel / static_cast<int64_t>(kAtscFieldSymbols))
          : -(((-rel - 1) / static_cast<int64_t>(kAtscFieldSymbols)) + 1);
      const std::size_t inField = static_cast<std::size_t>(
          rel - fieldNum * static_cast<int64_t>(kAtscFieldSymbols));
      const std::size_t segInField = inField / kAtscSegmentSymbols;
      const std::size_t symInSeg = inField % kAtscSegmentSymbols;
      if (segInField == 0u || symInSeg < kAtscSegmentSyncSymbols) {
        aAmbiguity[i] = 0.0;
        ++blankedCount;
      } else if (segInField <= kBalanceHalfSegs ||
                 segInField >= kAtscFieldTotalSegments - kBalanceHalfSegs) {
        aAmbiguity[i] *= kBalanceGain;
      }
    }

    const bool ambigIncludePilot = !config_.suppressPilotInAmbiguityOutput;
    std::vector<std::complex<double>> uTxAmbig;
    buildAtscSymbolRateTxWaveform(aAmbiguity, ambigIncludePilot, uTxAmbig);
    resampleAndModulateAtscTxWaveform(uTxAmbig, input.size(), modParams, xUnitAmbigBlanked);

    double refPow = 0.0;
    double blkPow = 0.0;
    const auto& refUnit = *ambigSource;
    for (std::size_t k = 0; k < input.size(); ++k) {
      refPow += refUnit[k].real() * refUnit[k].real() + refUnit[k].imag() * refUnit[k].imag();
      blkPow += xUnitAmbigBlanked[k].real() * xUnitAmbigBlanked[k].real() +
                xUnitAmbigBlanked[k].imag() * xUnitAmbigBlanked[k].imag();
    }
    if (refPow > 0.0 && blkPow > 0.0 && std::isfinite(refPow) && std::isfinite(blkPow)) {
      ambigRmsScale = std::sqrt(refPow / blkPow);
      ambigSource = &xUnitAmbigBlanked;
      metrics.syncsBlankedInAmbiguity = true;
      metrics.blankedSymbolFraction =
          (numSyms > 0u) ? (static_cast<double>(blankedCount) / static_cast<double>(numSyms)) : 0.0;
    }
  }

  // Produce final aligned clutterOutput (with clean pilot) and ambiguityOutput (pilot removed if configured)
  // with smooth piecewise-linear common-mode LO phase tracking restored to original input scale!
  clutterOutput.resize(input.size());
  ambiguityOutput.resize(input.size());
  const double startSlope = (numBlocks >= 2)
      ? ((blockPhase[1] - blockPhase[0]) / std::max(blockCenter[1] - blockCenter[0], 1.0))
      : 0.0;
  const double endSlope = (numBlocks >= 2)
      ? ((blockPhase[numBlocks - 1] - blockPhase[numBlocks - 2]) /
         std::max(blockCenter[numBlocks - 1] - blockCenter[numBlocks - 2], 1.0))
      : 0.0;
  const bool useSeparateAmbig = (ambigSource != &xUnitWithPilot);
  const auto& ambigUnit = *ambigSource;
  auto applyGainAt = [&](std::size_t k, const std::complex<double>& gainK) {
    const auto cOut = blah2::math::cmul(xUnitWithPilot[k], gainK);
    clutterOutput[k] = cOut;
    ambiguityOutput[k] = useSeparateAmbig
        ? blah2::math::cmul(ambigUnit[k], gainK)
        : cOut;
  };
  if (numBlocks < 2u) {
    const std::complex<double> gainK = std::polar(directMag, blockPhase[0]);
    for (std::size_t k = 0; k < input.size(); ++k) applyGainAt(k, gainK);
  } else {
    const std::size_t totalK = input.size();
    std::size_t cur = 0;
    if (blockCenter[0] >= 0.0) {
      const std::size_t firstEnd = std::min(totalK, static_cast<std::size_t>(std::floor(blockCenter[0])) + 1u);
      applyLinearPhasorSegment(cur, firstEnd, directMag, blockCenter[0], blockPhase[0], startSlope, applyGainAt);
      cur = firstEnd;
    }
    for (std::size_t b = 0; b + 1u < numBlocks && cur < totalK; ++b) {
      const double c0 = blockCenter[b], c1 = blockCenter[b + 1u];
      const std::size_t segEnd = (c1 >= 0.0)
          ? std::min(totalK, static_cast<std::size_t>(std::floor(c1)) + 1u)
          : 0u;
      if (segEnd > cur) {
        const double slope = (c1 > c0) ? ((blockPhase[b + 1u] - blockPhase[b]) / (c1 - c0)) : 0.0;
        applyLinearPhasorSegment(cur, segEnd, directMag, c0, blockPhase[b], slope, applyGainAt);
        cur = segEnd;
      }
    }
    if (cur < totalK) {
      applyLinearPhasorSegment(cur, totalK, directMag, blockCenter[numBlocks - 1], blockPhase[numBlocks - 1], endSlope, applyGainAt);
    }
  }
  if (metrics.syncsBlankedInAmbiguity && ambigRmsScale != 1.0) {
    for (auto& v : ambiguityOutput) v = blah2::math::cscale(v, ambigRmsScale);
  }
  if (config_.whitenAmbiguityOutput) {
    metrics.whitenedInAmbiguity = whitenAtscAmbiguityWaveform(
        ambiguityOutput, fs, metrics.cfoHz, actualSymRateHz, config_.ambiguityWhiteningReg);
  }

  // Measure actual observed multipath ghost suppression directly on the output waveform:
  // compare autocorrelation at the strongest detected multipath echo lag in raw input vs ambiguityOutput!
  {
    const auto& hMid = fieldCirs[fieldCirs.size() / 2];
    const double h0Pow = std::max(std::norm(hMid[static_cast<std::size_t>(lPre)]), 1e-30);
    int32_t strongestMpLagSym = 0;
    double strongestMpPow = 0.0;
    for (std::size_t l = 0; l < L; ++l) {
      const int32_t lag = static_cast<int32_t>(l) - lPre;
      if (std::abs(lag) < 3) continue; // skip direct-path mainlobe
      const double p = std::norm(hMid[l]);
      if (p > strongestMpPow) {
        strongestMpPow = p;
        strongestMpLagSym = lag;
      }
    }
    if (strongestMpPow > 1e-4 * h0Pow) {
      const int64_t lagSamples = static_cast<int64_t>(
          std::llround(static_cast<double>(std::abs(strongestMpLagSym)) * fs / actualSymRateHz));
      if (lagSamples >= 2 && static_cast<std::size_t>(lagSamples) + 2048u < input.size()) {
        const std::size_t lagU = static_cast<std::size_t>(lagSamples);
        const std::size_t nEval = std::min<std::size_t>(input.size() - lagU - 512u, 262144u);
        // Remove raw pilot from input copy for fair multipath-only autocorrelation comparison.
        std::complex<double> rawAuto{0.0, 0.0}, cleanAuto{0.0, 0.0};
        double rawPow = 0.0, cleanPow = 0.0;
        const std::complex<double> pilotStep = std::polar(
            1.0, 2.0 * kPi * (kAtscPilotOffsetHz + metrics.cfoHz) / fs);
        std::complex<double> pOsc{1.0, 0.0}, pMean{0.0, 0.0};
        for (std::size_t k = 256u; k < 256u + nEval; ++k) {
          pMean += sampleAt(k) * std::conj(pOsc);
          pOsc *= pilotStep;
          if ((k & 4095u) == 4095u) renormalizeUnit(pOsc);
        }
        pMean /= static_cast<double>(nEval);

        std::complex<double> oscA{1.0, 0.0};
        std::complex<double> oscB = std::polar(
            1.0, 2.0 * kPi * (kAtscPilotOffsetHz + metrics.cfoHz) * static_cast<double>(lagU) / fs);
        for (std::size_t k = 256u; k < 256u + nEval; ++k) {
          const std::complex<double> rA = sampleAt(k) - pMean * oscA;
          const std::complex<double> rB = sampleAt(k + lagU) - pMean * oscB;
          rawAuto += rB * std::conj(rA);
          rawPow += std::norm(rA);
          cleanAuto += ambiguityOutput[k + lagU] * std::conj(ambiguityOutput[k]);
          cleanPow += std::norm(ambiguityOutput[k]);
          oscA *= pilotStep;
          oscB *= pilotStep;
          if ((k & 4095u) == 4095u) {
            renormalizeUnit(oscA);
            renormalizeUnit(oscB);
          }
        }
        const double rawRatio = (rawPow > 0.0) ? (std::abs(rawAuto) / rawPow) : 0.0;
        const double cleanRatio = (cleanPow > 0.0) ? (std::abs(cleanAuto) / cleanPow) : 1e-6;
        if (rawRatio > 1e-6) {
          metrics.multipathGhostSuppressionDb =
              20.0 * std::log10(rawRatio / std::max(cleanRatio, 1e-6));
        }
      }
    }
  }

  // Update tracked state & lock-retention hysteresis state.
  hasTrackedState_ = true;
  trackedCfoHz_ = metrics.cfoHz;
  trackedScoPpm_ = metrics.symbolClockOffsetPpm;
  lockHeld_ = true;
  consecutiveFailCpis_ = 0u;
  if (inHold) {
    ++consecutiveGraceCpis_;
  } else {
    consecutiveGraceCpis_ = 0u;
  }

  metrics.applied = true;
  return finish(inHold ? "qualified_atsc_full_remodulation_hold"
                       : "qualified_atsc_full_remodulation");
}

} // namespace blah2::conditioning
