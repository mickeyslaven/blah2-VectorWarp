#include "process/clutter/SlidingEca.h"
#include "process/utility/FixedExecutor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <vector>

namespace blah2::clutter {

bool SlidingEca::solveHermitian(uint32_t n, const std::complex<double>* upperTri,
  const std::complex<double>* rhs, std::complex<double>* out) {
  if (!n || n > SlidingEcaConfig::kMaxTaps || !upperTri || !rhs || !out)
    return false;

  // Lower-triangular Cholesky factor L such that A = L * L^H.
  // upperTri stores upper triangle (r <= c) packed row-major:
  // idx(r, c) = r * n - r * (r - 1) / 2 + (c - r).
  auto upperAt = [n, upperTri](uint32_t r, uint32_t c) -> std::complex<double> {
    if (r <= c) {
      const uint32_t idx = r * n - (r * (r - 1u)) / 2u + (c - r);
      return upperTri[idx];
    }
    const uint32_t idx = c * n - (c * (c - 1u)) / 2u + (r - c);
    return std::conj(upperTri[idx]);
  };

  std::complex<double> L[SlidingEcaConfig::kMaxTaps][SlidingEcaConfig::kMaxTaps]{};
  double diag[SlidingEcaConfig::kMaxTaps]{};

  for (uint32_t i = 0; i < n; ++i) {
    for (uint32_t j = 0; j < i; ++j) {
      std::complex<double> sum = upperAt(i, j);
      for (uint32_t m = 0; m < j; ++m)
        sum -= L[i][m] * std::conj(L[j][m]);
      L[i][j] = sum / diag[j];
    }
    double d = upperAt(i, i).real();
    for (uint32_t m = 0; m < i; ++m)
      d -= std::norm(L[i][m]);
    if (!std::isfinite(d) || !(d > 1e-30))
      return false;
    diag[i] = std::sqrt(d);
    L[i][i] = {diag[i], 0.0};
  }

  std::complex<double> y[SlidingEcaConfig::kMaxTaps]{};
  for (uint32_t i = 0; i < n; ++i) {
    std::complex<double> sum = rhs[i];
    for (uint32_t m = 0; m < i; ++m)
      sum -= L[i][m] * y[m];
    y[i] = sum / diag[i];
  }

  for (int32_t i = int32_t(n) - 1; i >= 0; --i) {
    std::complex<double> sum = y[i];
    for (uint32_t m = uint32_t(i) + 1u; m < n; ++m)
      sum -= std::conj(L[m][i]) * out[m];
    const std::complex<double> val = sum / diag[i];
    if (!std::isfinite(val.real()) || !std::isfinite(val.imag()))
      return false;
    out[i] = val;
  }
  return true;
}

namespace {

inline uint32_t triIndex(uint32_t n, uint32_t r, uint32_t c) {
  return r * n - (r * (r - 1u)) / 2u + (c - r);
}

template <typename SampleT>
SlidingEcaMetrics runSlidingEca(
  const SlidingEcaConfig& config,
  const SlidingEcaGeometry& g,
  const std::complex<SampleT>* leftRef, std::size_t leftCountRaw,
  const std::complex<SampleT>* cpiRef,
  const std::complex<SampleT>* rightRef, std::size_t rightCountRaw,
  const std::complex<SampleT>* leftSurv,
  const std::complex<SampleT>* cpiSurv,
  const std::complex<SampleT>* rightSurv,
  std::complex<SampleT>* outSurv,
  blah2::utility::FixedExecutor* executor) {
  if (!cpiRef || !cpiSurv || !outSurv)
    throw std::invalid_argument("Sliding ECA received null CPI buffer");
  const auto started = std::chrono::steady_clock::now();

  const std::size_t leftCount = (leftRef && leftSurv) ?
    std::min<std::size_t>(leftCountRaw, g.contextSamples) : 0;
  const std::size_t rightCount = (rightRef && rightSurv) ?
    std::min<std::size_t>(rightCountRaw, g.contextSamples) : 0;

  const uint32_t K = g.numTaps;
  const uint32_t triSize = (K * (K + 1u)) / 2u;
  const uint32_t H = g.halfStepSamples;
  const uint32_t leftHalves = std::min<uint32_t>(g.marginHalves, uint32_t(leftCount / H));
  const uint32_t rightHalves = std::min<uint32_t>(g.marginHalves, uint32_t(rightCount / H));
  const uint32_t totalHalves = leftHalves + g.cpiHalves + rightHalves;

  const int64_t N = int64_t(g.cpiSamples);
  const int64_t minValid = -int64_t(leftCount);
  const int64_t maxValid = N + int64_t(rightCount);

  const auto readRef = [&](int64_t idx) -> std::complex<double> {
    if (idx < minValid || idx >= maxValid) return {};
    if (idx < 0) return std::complex<double>(leftRef[leftCount + std::size_t(idx)]);
    if (idx < N) return std::complex<double>(cpiRef[std::size_t(idx)]);
    return std::complex<double>(rightRef[std::size_t(idx - N)]);
  };

  const auto readSurv = [&](int64_t idx) -> std::complex<double> {
    if (idx < minValid || idx >= maxValid) return {};
    if (idx < 0) return std::complex<double>(leftSurv[leftCount + std::size_t(idx)]);
    if (idx < N) return std::complex<double>(cpiSurv[std::size_t(idx)]);
    return std::complex<double>(rightSurv[std::size_t(idx - N)]);
  };

  // Per-half-step Hermitian Gram upper triangle + cross-correlation vector.
  std::vector<std::complex<double>> halfGram(std::size_t(totalHalves) * triSize);
  std::vector<std::complex<double>> halfCross(std::size_t(totalHalves) * K);

  const auto computeHalf = [&](std::size_t h) {
    const int64_t a = (int64_t(h) - int64_t(leftHalves)) * int64_t(H);
    const int64_t b = std::min<int64_t>(a + int64_t(H), maxValid);
    std::complex<double>* G = halfGram.data() + h * triSize;
    std::complex<double>* B = halfCross.data() + h * K;

    std::complex<double> row0[SlidingEcaConfig::kMaxTaps]{};
    std::complex<double> cross[SlidingEcaConfig::kMaxTaps]{};

    const int64_t minLag = int64_t(g.minLag);
    const int64_t maxLag = int64_t(g.maxLag);

    // Fast inner path when all lagged accesses stay strictly inside cpiRef/cpiSurv.
    if (a >= 0 && b <= N && a - maxLag >= 0 && b - minLag <= N) {
      for (int64_t n = a; n < b; ++n) {
        const std::complex<double> r0 = std::complex<double>(cpiRef[std::size_t(n - minLag)]);
        const std::complex<double> r0c = std::conj(r0);
        const std::complex<double> s = std::complex<double>(cpiSurv[std::size_t(n)]);
        for (uint32_t k = 0; k < K; ++k) {
          const std::complex<double> rk = std::complex<double>(cpiRef[std::size_t(n - (minLag + int64_t(k)))]);
          row0[k] += r0c * rk;
          cross[k] += std::conj(rk) * s;
        }
      }
    } else {
      for (int64_t n = a; n < b; ++n) {
        const std::complex<double> r0 = readRef(n - minLag);
        const std::complex<double> r0c = std::conj(r0);
        const std::complex<double> s = readSurv(n);
        for (uint32_t k = 0; k < K; ++k) {
          const std::complex<double> rk = readRef(n - (minLag + int64_t(k)));
          row0[k] += r0c * rk;
          cross[k] += std::conj(rk) * s;
        }
      }
    }

    // Exact shift recursion fills the entire upper triangle of G = D^H D
    // from row 0 without recomputing the interior O(H) sums:
    // G[p+1, q+1] = G[p, q] + r*[a - 1 - l_p]*r[a - 1 - l_q] - r*[b - 1 - l_p]*r[b - 1 - l_q].
    for (uint32_t q = 0; q < K; ++q) {
      std::complex<double> val = row0[q];
      G[triIndex(K, 0, q)] = val;
      for (uint32_t p = 0; p + 1u < K && q + p + 1u < K; ++p) {
        const int64_t lp = minLag + int64_t(p);
        const int64_t lq = minLag + int64_t(q + p);
        const std::complex<double> enter = std::conj(readRef(a - 1 - lp)) * readRef(a - 1 - lq);
        const std::complex<double> leave = std::conj(readRef(b - 1 - lp)) * readRef(b - 1 - lq);
        val += enter - leave;
        G[triIndex(K, p + 1u, q + p + 1u)] = val;
      }
    }
    for (uint32_t k = 0; k < K; ++k) B[k] = cross[k];
  };

  if (executor && executor->size() > 1 && totalHalves >= 8) {
    executor->parallel_for(totalHalves, computeHalf);
  } else {
    for (std::size_t h = 0; h < totalHalves; ++h) computeHalf(h);
  }

  // Prefix sums over half-steps for O(1) window queries.
  std::vector<std::complex<double>> prefixGram(std::size_t(totalHalves + 1u) * triSize);
  std::vector<std::complex<double>> prefixCross(std::size_t(totalHalves + 1u) * K);
  for (uint32_t h = 0; h < totalHalves; ++h) {
    const std::complex<double>* prevG = prefixGram.data() + std::size_t(h) * triSize;
    const std::complex<double>* curG = halfGram.data() + std::size_t(h) * triSize;
    std::complex<double>* nextG = prefixGram.data() + std::size_t(h + 1u) * triSize;
    for (uint32_t i = 0; i < triSize; ++i) nextG[i] = prevG[i] + curG[i];

    const std::complex<double>* prevB = prefixCross.data() + std::size_t(h) * K;
    const std::complex<double>* curB = halfCross.data() + std::size_t(h) * K;
    std::complex<double>* nextB = prefixCross.data() + std::size_t(h + 1u) * K;
    for (uint32_t k = 0; k < K; ++k) nextB[k] = prevB[k] + curB[k];
  }

  const uint32_t F = g.fragmentCount;
  const uint32_t halfWin = g.fittedHalves / 2u;
  const uint32_t effectiveWindowHalves = std::min(g.fittedHalves, totalHalves);
  std::vector<std::complex<SampleT>> coeffs(std::size_t(F) * K);
  std::vector<double> tapNorms(F, 0.0);

  for (uint32_t f = 0; f < F; ++f) {
    const int64_t center = int64_t(leftHalves) + int64_t(2u * f + 1u);
    int64_t begin = center - int64_t(halfWin);
    const int64_t maxBegin = int64_t(totalHalves) - int64_t(effectiveWindowHalves);
    if (begin < 0) begin = 0;
    if (begin > maxBegin) begin = maxBegin;
    const uint32_t uBegin = uint32_t(begin);
    const uint32_t uEnd = uBegin + effectiveWindowHalves;

    std::complex<double> normal[SlidingEcaConfig::kMaxTaps * (SlidingEcaConfig::kMaxTaps + 1u) / 2u]{};
    std::complex<double> rhs[SlidingEcaConfig::kMaxTaps]{};
    const std::complex<double>* gEnd = prefixGram.data() + std::size_t(uEnd) * triSize;
    const std::complex<double>* gBeg = prefixGram.data() + std::size_t(uBegin) * triSize;
    for (uint32_t i = 0; i < triSize; ++i) normal[i] = gEnd[i] - gBeg[i];

    const std::complex<double>* bEnd = prefixCross.data() + std::size_t(uEnd) * K;
    const std::complex<double>* bBeg = prefixCross.data() + std::size_t(uBegin) * K;
    for (uint32_t k = 0; k < K; ++k) rhs[k] = bEnd[k] - bBeg[k];

    double trace = 0.0;
    for (uint32_t k = 0; k < K; ++k) {
      const uint32_t diagIdx = triIndex(K, k, k);
      normal[diagIdx] = {normal[diagIdx].real(), 0.0};
      trace += normal[diagIdx].real();
    }

    std::complex<double> solved[SlidingEcaConfig::kMaxTaps]{};
    if (std::isfinite(trace) && trace > 0.0) {
      const double loading = config.diagonalLoading * (trace / double(K));
      for (uint32_t k = 0; k < K; ++k)
        normal[triIndex(K, k, k)] += std::complex<double>(loading, 0.0);
      if (!SlidingEca::solveHermitian(K, normal, rhs, solved)) {
        for (uint32_t k = 0; k < K; ++k) solved[k] = {};
      }
    }

    double normSq = 0.0;
    for (uint32_t k = 0; k < K; ++k) {
      normSq += std::norm(solved[k]);
      coeffs[std::size_t(f) * K + k] = std::complex<SampleT>(
        SampleT(solved[k].real()), SampleT(solved[k].imag()));
    }
    tapNorms[f] = std::sqrt(normSq);
  }

  // Apply fragment tap weights and subtract short-delay direct path from surveillance.
  std::vector<double> fragPre(F, 0.0);
  std::vector<double> fragPost(F, 0.0);
  const int64_t minLag = int64_t(g.minLag);
  const int64_t maxLag = int64_t(g.maxLag);

  const auto applyFragment = [&](std::size_t f) {
    const int64_t start = int64_t(f) * int64_t(g.stepSamples);
    const int64_t stop = std::min<int64_t>(start + int64_t(g.stepSamples), N);
    const std::complex<SampleT>* w = coeffs.data() + f * K;
    double pre = 0.0, post = 0.0;

    if (start - maxLag >= 0 && stop - minLag <= N) {
      for (int64_t n = start; n < stop; ++n) {
        std::complex<SampleT> pred{};
        for (uint32_t k = 0; k < K; ++k) {
          pred += cpiRef[std::size_t(n - (minLag + int64_t(k)))] * w[k];
        }
        const std::complex<SampleT> s = cpiSurv[std::size_t(n)];
        const std::complex<SampleT> clean = s - pred;
        outSurv[std::size_t(n)] = clean;
        pre += double(s.real()) * double(s.real()) + double(s.imag()) * double(s.imag());
        post += double(clean.real()) * double(clean.real()) + double(clean.imag()) * double(clean.imag());
      }
    } else {
      for (int64_t n = start; n < stop; ++n) {
        std::complex<SampleT> pred{};
        for (uint32_t k = 0; k < K; ++k) {
          const auto rv = readRef(n - (minLag + int64_t(k)));
          pred += std::complex<SampleT>(SampleT(rv.real()), SampleT(rv.imag())) * w[k];
        }
        const std::complex<SampleT> s = cpiSurv[std::size_t(n)];
        const std::complex<SampleT> clean = s - pred;
        outSurv[std::size_t(n)] = clean;
        pre += double(s.real()) * double(s.real()) + double(s.imag()) * double(s.imag());
        post += double(clean.real()) * double(clean.real()) + double(clean.imag()) * double(clean.imag());
      }
    }
    fragPre[f] = pre;
    fragPost[f] = post;
  };

  if (executor && executor->size() > 1 && F >= 8) {
    executor->parallel_for(F, applyFragment);
  } else {
    for (std::size_t f = 0; f < F; ++f) applyFragment(f);
  }

  double totalPre = 0.0, totalPost = 0.0;
  for (uint32_t f = 0; f < F; ++f) {
    totalPre += fragPre[f];
    totalPost += fragPost[f];
  }

  SlidingEcaMetrics metrics;
  metrics.applied = true;
  metrics.numTaps = K;
  metrics.fragments = F;
  metrics.leftContextSamples = uint32_t(leftCount);
  metrics.rightContextSamples = uint32_t(rightCount);
  if (!tapNorms.empty()) {
    std::sort(tapNorms.begin(), tapNorms.end());
    metrics.minTapNorm = tapNorms.front();
    metrics.medianTapNorm = tapNorms[tapNorms.size() / 2u];
    metrics.maxTapNorm = tapNorms.back();
  }
  const double preMean = totalPre / double(g.cpiSamples);
  const double postMean = std::max(0.0, totalPost) / double(g.cpiSamples);
  if (std::isfinite(preMean) && preMean > 1e-30 && std::isfinite(postMean)) {
    metrics.prePowerDb = 10.0 * std::log10(preMean);
    metrics.postPowerDb = 10.0 * std::log10(std::max(1e-30, postMean));
    metrics.reductionDb = std::min(120.0, 10.0 * std::log10(preMean / std::max(postMean, preMean * 1e-12)));
  }
  metrics.elapsedMs = std::chrono::duration<double, std::milli>(
    std::chrono::steady_clock::now() - started).count();
  return metrics;
}

} // namespace

SlidingEca::SlidingEca(const SlidingEcaConfig& config, uint32_t sampleRateHz, uint32_t cpiSamples)
  : config_(config), geometry_(SlidingEcaGeometry::resolve(config, sampleRateHz, cpiSamples)) {}

SlidingEcaMetrics SlidingEca::cancel(
  const std::complex<float>* leftRef, std::size_t leftCount,
  const std::complex<float>* cpiRef,
  const std::complex<float>* rightRef, std::size_t rightCount,
  const std::complex<float>* leftSurv,
  const std::complex<float>* cpiSurv,
  const std::complex<float>* rightSurv,
  std::complex<float>* outSurv,
  blah2::utility::FixedExecutor* executor) const {
  return runSlidingEca<float>(config_, geometry_, leftRef, leftCount, cpiRef, rightRef, rightCount,
    leftSurv, cpiSurv, rightSurv, outSurv, executor);
}

SlidingEcaMetrics SlidingEca::cancel(
  const std::complex<double>* leftRef, std::size_t leftCount,
  const std::complex<double>* cpiRef,
  const std::complex<double>* rightRef, std::size_t rightCount,
  const std::complex<double>* leftSurv,
  const std::complex<double>* cpiSurv,
  const std::complex<double>* rightSurv,
  std::complex<double>* outSurv,
  blah2::utility::FixedExecutor* executor) const {
  return runSlidingEca<double>(config_, geometry_, leftRef, leftCount, cpiRef, rightRef, rightCount,
    leftSurv, cpiSurv, rightSurv, outSurv, executor);
}

} // namespace blah2::clutter
