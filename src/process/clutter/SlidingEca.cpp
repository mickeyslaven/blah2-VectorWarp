#include "process/clutter/SlidingEca.h"
#include "process/utility/FftwThreads.h"
#include "process/utility/FixedExecutor.h"

#include <fftw3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <type_traits>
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

  int64_t activeLags[SlidingEcaConfig::kMaxTaps]{};
  for (uint32_t k = 0; k < K; ++k) activeLags[k] = int64_t(g.activeLags[k]);

  const auto computeHalf = [&](std::size_t h) {
    const int64_t a = (int64_t(h) - int64_t(leftHalves)) * int64_t(H);
    const int64_t b = std::min<int64_t>(a + int64_t(H), maxValid);
    std::complex<double>* G = halfGram.data() + h * triSize;
    std::complex<double>* B = halfCross.data() + h * K;

    const int64_t minLag = int64_t(g.minLag);
    const int64_t maxLag = int64_t(g.maxLag);

    if (g.isContiguous) {
      std::complex<double> row0[SlidingEcaConfig::kMaxTaps]{};
      std::complex<double> cross[SlidingEcaConfig::kMaxTaps]{};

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
    } else {
      // Sparse lag dictionary: accumulate the exact upper triangle of G = D^H D directly.
      std::complex<double> gram[SlidingEcaConfig::kMaxTaps * (SlidingEcaConfig::kMaxTaps + 1u) / 2u]{};
      std::complex<double> cross[SlidingEcaConfig::kMaxTaps]{};
      std::complex<double> rv[SlidingEcaConfig::kMaxTaps]{};
      std::complex<double> rvc[SlidingEcaConfig::kMaxTaps]{};

      if (a >= 0 && b <= N && a - maxLag >= 0 && b - minLag <= N) {
        for (int64_t n = a; n < b; ++n) {
          const std::complex<double> s = std::complex<double>(cpiSurv[std::size_t(n)]);
          for (uint32_t k = 0; k < K; ++k) {
            rv[k] = std::complex<double>(cpiRef[std::size_t(n - activeLags[k])]);
            rvc[k] = std::conj(rv[k]);
            cross[k] += rvc[k] * s;
          }
          uint32_t idx = 0;
          for (uint32_t p = 0; p < K; ++p) {
            const std::complex<double> rp = rvc[p];
            for (uint32_t q = p; q < K; ++q) {
              gram[idx++] += rp * rv[q];
            }
          }
        }
      } else {
        for (int64_t n = a; n < b; ++n) {
          const std::complex<double> s = readSurv(n);
          for (uint32_t k = 0; k < K; ++k) {
            rv[k] = readRef(n - activeLags[k]);
            rvc[k] = std::conj(rv[k]);
            cross[k] += rvc[k] * s;
          }
          uint32_t idx = 0;
          for (uint32_t p = 0; p < K; ++p) {
            const std::complex<double> rp = rvc[p];
            for (uint32_t q = p; q < K; ++q) {
              gram[idx++] += rp * rv[q];
            }
          }
        }
      }
      for (uint32_t i = 0; i < triSize; ++i) G[i] = gram[i];
      for (uint32_t k = 0; k < K; ++k) B[k] = cross[k];
    }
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
          pred += cpiRef[std::size_t(n - activeLags[k])] * w[k];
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
          const auto rv = readRef(n - activeLags[k]);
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
  if (std::isfinite(preMean) && preMean > 0.0) metrics.preMeanPower = preMean;
  if (std::isfinite(postMean) && postMean > 0.0) metrics.postMeanPower = postMean;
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

void SlidingEca::setSparseLags(const std::vector<int32_t>& lags) {
  SlidingEcaConfig updated = config_;
  updated.setSparseLags(lags);
  SlidingEcaGeometry resolved = SlidingEcaGeometry::resolve(
    updated, geometry_.sampleRateHz, geometry_.cpiSamples);
  config_ = std::move(updated);
  geometry_ = std::move(resolved);
}

std::vector<int32_t> SlidingEca::selectSparseLagsFromWeights(
  const std::vector<std::complex<double>>& whWeights,
  int32_t whMinLag,
  int32_t coreMinLag,
  int32_t coreMaxLag,
  uint32_t maxTotalTaps,
  int32_t peakGuardBins,
  double minPeakRatioToCore,
  int32_t minDistantAbsLag) {
  const uint32_t cap = std::min<uint32_t>(maxTotalTaps, SlidingEcaConfig::kMaxTaps);
  if (cap == 0u) return {};

  std::vector<int32_t> selected;
  selected.reserve(cap);
  if (coreMinLag <= coreMaxLag) {
    for (int64_t lag = int64_t(coreMinLag); lag <= int64_t(coreMaxLag) && selected.size() < cap; ++lag) {
      if (std::abs(lag) <= int64_t(SlidingEcaConfig::kMaxSparseAbsLag)) {
        selected.push_back(int32_t(lag));
      }
    }
  }
  if (whWeights.empty() || selected.size() >= cap) {
    std::sort(selected.begin(), selected.end());
    return selected;
  }

  const std::size_t n = whWeights.size();
  std::vector<double> mag(n, 0.0);
  double coreMaxMag = 0.0;
  double overallMaxMag = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    const double re = whWeights[i].real();
    const double im = whWeights[i].imag();
    if (!std::isfinite(re) || !std::isfinite(im)) continue;
    const double m = std::hypot(re, im);
    mag[i] = m;
    if (m > overallMaxMag) overallMaxMag = m;
    const int64_t lag = int64_t(whMinLag) + int64_t(i);
    if (coreMinLag <= coreMaxLag && lag >= int64_t(coreMinLag) && lag <= int64_t(coreMaxLag)) {
      if (m > coreMaxMag) coreMaxMag = m;
    }
  }

  const double refMag = (coreMaxMag > 0.0) ? coreMaxMag : overallMaxMag;
  if (!(refMag > 0.0)) {
    std::sort(selected.begin(), selected.end());
    return selected;
  }
  const double ratio = (std::isfinite(minPeakRatioToCore) && minPeakRatioToCore > 0.0)
    ? minPeakRatioToCore : 0.0;
  const double threshold = refMag * ratio;
  const int64_t minDist = std::max<int64_t>(0, int64_t(minDistantAbsLag));

  struct Candidate {
    double mag;
    int32_t lag;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    const int64_t lag = int64_t(whMinLag) + int64_t(i);
    if (std::abs(lag) > int64_t(SlidingEcaConfig::kMaxSparseAbsLag)) continue;
    if (coreMinLag <= coreMaxLag && lag >= int64_t(coreMinLag) && lag <= int64_t(coreMaxLag)) continue;
    if (std::abs(lag) <= minDist) continue;
    const double m = mag[i];
    if (!(m > 0.0) || m < threshold) continue;
    const bool geLeft = (i == 0u) || (m >= mag[i - 1u]);
    const bool geRight = (i + 1u == n) || (m >= mag[i + 1u]);
    const bool strictNeighbor = (n == 1u) ||
      (i > 0u && m > mag[i - 1u]) ||
      (i + 1u < n && m > mag[i + 1u]);
    if (geLeft && geRight && strictNeighbor) {
      candidates.push_back({m, int32_t(lag)});
    }
  }

  std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
    if (a.mag != b.mag) return a.mag > b.mag;
    const int64_t absA = std::abs(int64_t(a.lag));
    const int64_t absB = std::abs(int64_t(b.lag));
    if (absA != absB) return absA < absB;
    return a.lag < b.lag;
  });

  const int64_t guard = std::max<int64_t>(1, int64_t(peakGuardBins));
  std::vector<int32_t> pickedPeaks;
  pickedPeaks.reserve(cap - selected.size());
  for (const auto& cand : candidates) {
    if (selected.size() >= cap) break;
    bool tooClose = false;
    for (int32_t prev : pickedPeaks) {
      if (std::abs(int64_t(cand.lag) - int64_t(prev)) < guard) {
        tooClose = true;
        break;
      }
    }
    if (tooClose) continue;
    pickedPeaks.push_back(cand.lag);
    selected.push_back(cand.lag);
  }

  std::sort(selected.begin(), selected.end());
  return selected;
}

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

// =============================================================================
// SparseEcaCd implementation (Post-WH DFT-Grid Doppler-Expanded ECA)
// =============================================================================

bool SparseEcaCd::solveHermitianDynamic(uint32_t n, const std::complex<double>* upperTri,
  const std::complex<double>* rhs, std::complex<double>* out) {
  constexpr uint32_t kMaxBasis =
    SparseEcaCdConfig::kMaxLags * (2u * SparseEcaCdConfig::kMaxDopplerHalfSpanBins + 1u);
  if (!n || n > kMaxBasis || !upperTri || !rhs || !out)
    return false;

  auto upperAt = [n, upperTri](uint32_t r, uint32_t c) -> std::complex<double> {
    if (r <= c) {
      const uint32_t idx = r * n - (r * (r - 1u)) / 2u + (c - r);
      return upperTri[idx];
    }
    const uint32_t idx = c * n - (c * (c - 1u)) / 2u + (r - c);
    return std::conj(upperTri[idx]);
  };

  std::vector<std::complex<double>> L(std::size_t(n) * n, std::complex<double>{});
  std::vector<double> diag(n, 0.0);

  for (uint32_t i = 0; i < n; ++i) {
    std::complex<double>* Li = L.data() + std::size_t(i) * n;
    for (uint32_t j = 0; j < i; ++j) {
      const std::complex<double>* Lj = L.data() + std::size_t(j) * n;
      std::complex<double> sum = upperAt(i, j);
      for (uint32_t m = 0; m < j; ++m)
        sum -= Li[m] * std::conj(Lj[m]);
      Li[j] = sum / diag[j];
    }
    double d = upperAt(i, i).real();
    for (uint32_t m = 0; m < i; ++m)
      d -= std::norm(Li[m]);
    if (!std::isfinite(d) || !(d > 1e-30))
      return false;
    diag[i] = std::sqrt(d);
    Li[i] = {diag[i], 0.0};
  }

  std::vector<std::complex<double>> y(n, std::complex<double>{});
  for (uint32_t i = 0; i < n; ++i) {
    const std::complex<double>* Li = L.data() + std::size_t(i) * n;
    std::complex<double> sum = rhs[i];
    for (uint32_t m = 0; m < i; ++m)
      sum -= Li[m] * y[m];
    y[i] = sum / diag[i];
  }

  for (int32_t i = int32_t(n) - 1; i >= 0; --i) {
    const uint32_t ui = uint32_t(i);
    std::complex<double> sum = y[ui];
    for (uint32_t m = ui + 1u; m < n; ++m)
      sum -= std::conj(L[std::size_t(m) * n + ui]) * out[m];
    const std::complex<double> val = sum / diag[ui];
    if (!std::isfinite(val.real()) || !std::isfinite(val.imag()))
      return false;
    out[ui] = val;
  }
  return true;
}

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;

inline std::complex<double> dftPhasor(int64_t signedCycles, int64_t N, double invN) {
  int64_t rem = signedCycles % N;
  if (rem < 0) rem += N;
  const double ang = kTwoPi * double(rem) * invN;
  return {std::cos(ang), std::sin(ang)};
}

template <typename SampleT>
void copySurvWithMetrics(
  const std::complex<SampleT>* cpiSurv,
  std::complex<SampleT>* outSurv,
  uint32_t cpiSamples,
  SparseEcaCdMetrics& metrics) {
  if (outSurv != cpiSurv) {
    std::memcpy(outSurv, cpiSurv, std::size_t(cpiSamples) * sizeof(std::complex<SampleT>));
  }
  double totalPre = 0.0;
  for (uint32_t n = 0; n < cpiSamples; ++n) {
    const auto s = cpiSurv[n];
    totalPre += double(s.real()) * double(s.real()) + double(s.imag()) * double(s.imag());
  }
  const double preMean = totalPre / double(cpiSamples);
  if (std::isfinite(preMean) && preMean > 1e-30) {
    metrics.prePowerDb = 10.0 * std::log10(preMean);
    metrics.postPowerDb = metrics.prePowerDb;
    metrics.reductionDb = 0.0;
  }
}

template <typename SampleT>
SparseEcaCdMetrics runSparseEcaCdImpl(
  const SparseEcaCdConfig& config,
  const std::complex<SampleT>* cpiRef,
  const std::complex<SampleT>* cpiSurv,
  std::complex<SampleT>* outSurv,
  uint32_t cpiSamples,
  blah2::utility::FixedExecutor* executor) {
  if (!cpiRef || !cpiSurv || !outSurv || !cpiSamples)
    throw std::invalid_argument("Sparse ECA-CD received null CPI buffer or zero length");
  const auto started = std::chrono::steady_clock::now();

  SparseEcaCdMetrics metrics;
  const uint32_t halfSpan = config.dopplerHalfSpanBins;
  const uint32_t D = 2u * halfSpan + 1u;
  metrics.numDopplerBins = D;

  if (!config.enabled) {
    copySurvWithMetrics(cpiSurv, outSurv, cpiSamples, metrics);
    metrics.elapsedMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    return metrics;
  }

  const int64_t N = int64_t(cpiSamples);
  const double invN = 1.0 / double(cpiSamples);

  // Reference envelope variation diagnostic: peak(|r|^2) / mean(|r|^2).
  {
    double refPowerSum = 0.0;
    double refPeakPower = 0.0;
    for (uint32_t n = 0; n < cpiSamples; ++n) {
      const double p = std::norm(std::complex<double>(cpiRef[n]));
      if (std::isfinite(p)) {
        refPowerSum += p;
        if (p > refPeakPower) refPeakPower = p;
      }
    }
    const double refMeanPower = refPowerSum * invN;
    if (std::isfinite(refMeanPower) && refMeanPower > 1e-30 && std::isfinite(refPeakPower)) {
      metrics.refPeakToMeanPower = refPeakPower / refMeanPower;
    }
  }

  const bool autoSelect = config.explicitLags.empty();
  const int32_t searchMinLag = autoSelect ? config.minLag : config.explicitLags.front();
  const int32_t searchMaxLag = autoSelect ? config.maxLag : config.explicitLags.back();

  const int64_t lagSpan = std::max<int64_t>(0, int64_t(searchMaxLag) - int64_t(searchMinLag));
  const int64_t padLeft = std::max<int64_t>({int64_t(0), int64_t(searchMaxLag), lagSpan});
  const int64_t basePadRight = std::max<int64_t>(int64_t(0), -int64_t(searchMinLag));
  const int64_t gramPadRight = std::max<int64_t>(basePadRight, lagSpan);
  const int64_t gramMaxShift = padLeft + gramPadRight;

  // Use exact per-sample modulated overlap-save FFT + exact finite-support edge correction
  // for fast dynamic lag selection and/or fast large-N Gram assembly (matches direct normal
  // equations to machine precision across the N = 65536 / 65537 switch).
  const bool useFftGram = (cpiSamples > 65536u) && (gramMaxShift * 4 < N);
  const bool needFftPass = autoSelect || useFftGram;
  const int64_t maxShift = useFftGram ? gramMaxShift : (padLeft + basePadRight);

  std::vector<int32_t> selectedLags;
  std::vector<std::vector<std::complex<double>>> corrS;
  std::vector<std::vector<std::complex<double>>> corrR;
  std::size_t fftN = 0;

  if (needFftPass) {
    fftN = 256u;
    const std::size_t minFftForOverlap = std::size_t(std::max<int64_t>(1, maxShift * 8));
    while (fftN < minFftForOverlap && fftN < 65536u) fftN <<= 1u;
    while (fftN < std::size_t(maxShift * 2 + 64)) fftN <<= 1u;
    if (cpiSamples >= 65536u && fftN < 4096u) fftN = 4096u;

    const std::size_t hop = std::max<std::size_t>(1u, fftN - std::size_t(maxShift));
    const std::size_t numBlocks = (std::size_t(cpiSamples) + hop - 1u) / hop;

    fftw_plan fwdPlan = nullptr;
    fftw_plan invPlan = nullptr;
    {
      std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
      const int prevThreads = blah2::fftw_planner_threads();
      blah2::set_fftw_planner_threads(1);
      std::vector<std::complex<double>> pIn(fftN), pOut(fftN);
      fwdPlan = fftw_plan_dft_1d(int(fftN),
        reinterpret_cast<fftw_complex*>(pIn.data()),
        reinterpret_cast<fftw_complex*>(pOut.data()),
        FFTW_FORWARD, FFTW_ESTIMATE);
      invPlan = fftw_plan_dft_1d(int(fftN),
        reinterpret_cast<fftw_complex*>(pIn.data()),
        reinterpret_cast<fftw_complex*>(pOut.data()),
        FFTW_BACKWARD, FFTW_ESTIMATE);
      blah2::set_fftw_planner_threads(prevThreads);
    }

    const std::size_t numThreads = (executor && executor->size() > 1 && numBlocks >= 8u)
      ? std::min<std::size_t>(executor->size(), numBlocks) : 1u;
    std::vector<std::vector<std::complex<double>>> threadSAcc(
      numThreads, std::vector<std::complex<double>>(std::size_t(D) * fftN, std::complex<double>{}));
    // corrR stores q in [0 .. 2*halfSpan] (count = D) at both +v and -v via symmetry:
    //   C_R[q][-v] = exp(-j 2*pi*q*v/N) * conj(C_R[-q][+v]).
    std::vector<std::vector<std::complex<double>>> threadRAcc;
    if (useFftGram) {
      threadRAcc.assign(numThreads,
        std::vector<std::complex<double>>(std::size_t(D) * fftN, std::complex<double>{}));
    }

    std::vector<std::complex<double>> stepS(D), stepR(D);
    for (uint32_t d = 0; d < D; ++d) {
      const int32_t md = int32_t(d) - int32_t(halfSpan);
      const double angS = -kTwoPi * double(md) * invN;
      stepS[d] = {std::cos(angS), std::sin(angS)};
      const double angR = kTwoPi * double(d) * invN;
      stepR[d] = {std::cos(angR), std::sin(angR)};
    }

    auto processChunk = [&](std::size_t tid) {
      const std::size_t bStart = (numBlocks * tid) / numThreads;
      const std::size_t bEnd = (numBlocks * (tid + 1u)) / numThreads;
      std::vector<std::complex<double>> rFull(fftN), sValid(fftN), rValid(useFftGram ? fftN : 0u);
      std::vector<std::complex<double>> Rfull(fftN), conjRfull(fftN), Svalid(fftN), Rvalid(useFftGram ? fftN : 0u);
      auto& sAcc = threadSAcc[tid];
      const std::size_t validOff = std::size_t(padLeft);

      for (std::size_t b = bStart; b < bEnd; ++b) {
        const int64_t outStart = int64_t(b * hop);
        const int64_t outEnd = std::min<int64_t>(outStart + int64_t(hop), N);
        const std::size_t outLen = std::size_t(outEnd - outStart);
        const int64_t refStart = outStart - padLeft;

        for (std::size_t i = 0; i < fftN; ++i) {
          const int64_t ri = refStart + int64_t(i);
          rFull[i] = (ri >= 0 && ri < N) ? std::complex<double>(cpiRef[std::size_t(ri)]) : std::complex<double>{};
        }
        fftw_execute_dft(fwdPlan,
          reinterpret_cast<fftw_complex*>(rFull.data()),
          reinterpret_cast<fftw_complex*>(Rfull.data()));
        for (std::size_t k = 0; k < fftN; ++k) {
          conjRfull[k] = std::conj(Rfull[k]);
        }

        // Exact per-sample Doppler modulation for corrS[d] (m_d = d - halfSpan):
        // sValid_d[padLeft + j] = s[outStart + j] * exp(-j 2*pi*m_d*(outStart + j)/N).
        for (uint32_t d = 0; d < D; ++d) {
          const int32_t md = int32_t(d) - int32_t(halfSpan);
          std::fill(sValid.begin(), sValid.begin() + std::ptrdiff_t(validOff), std::complex<double>{});
          std::fill(sValid.begin() + std::ptrdiff_t(validOff + outLen), sValid.end(), std::complex<double>{});
          if (md == 0) {
            for (std::size_t j = 0; j < outLen; ++j) {
              sValid[validOff + j] = std::complex<double>(cpiSurv[std::size_t(outStart) + j]);
            }
          } else {
            const std::complex<double> stp = stepS[d];
            std::complex<double> ph{1.0, 0.0};
            for (std::size_t j = 0; j < outLen; ++j) {
              const int64_t n = outStart + int64_t(j);
              if ((j & 255u) == 0u) ph = dftPhasor(-int64_t(md) * n, N, invN);
              sValid[validOff + j] = std::complex<double>(cpiSurv[std::size_t(n)]) * ph;
              ph *= stp;
            }
          }
          fftw_execute_dft(fwdPlan,
            reinterpret_cast<fftw_complex*>(sValid.data()),
            reinterpret_cast<fftw_complex*>(Svalid.data()));
          std::complex<double>* dst = sAcc.data() + std::size_t(d) * fftN;
          for (std::size_t k = 0; k < fftN; ++k) {
            dst[k] += Svalid[k] * conjRfull[k];
          }
        }

        if (useFftGram) {
          // Exact per-sample Doppler modulation for corrR[q] (q in [0 .. 2*halfSpan]):
          // rValid_q[padLeft + j] = r[outStart + j] * exp(+j 2*pi*q*(outStart + j)/N).
          auto& rAcc = threadRAcc[tid];
          for (uint32_t q = 0; q < D; ++q) {
            std::fill(rValid.begin(), rValid.begin() + std::ptrdiff_t(validOff), std::complex<double>{});
            std::fill(rValid.begin() + std::ptrdiff_t(validOff + outLen), rValid.end(), std::complex<double>{});
            if (q == 0u) {
              for (std::size_t j = 0; j < outLen; ++j) {
                rValid[validOff + j] = std::complex<double>(cpiRef[std::size_t(outStart) + j]);
              }
            } else {
              const std::complex<double> stp = stepR[q];
              std::complex<double> ph{1.0, 0.0};
              for (std::size_t j = 0; j < outLen; ++j) {
                const int64_t n = outStart + int64_t(j);
                if ((j & 255u) == 0u) ph = dftPhasor(int64_t(q) * n, N, invN);
                rValid[validOff + j] = std::complex<double>(cpiRef[std::size_t(n)]) * ph;
                ph *= stp;
              }
            }
            fftw_execute_dft(fwdPlan,
              reinterpret_cast<fftw_complex*>(rValid.data()),
              reinterpret_cast<fftw_complex*>(Rvalid.data()));
            std::complex<double>* dst = rAcc.data() + std::size_t(q) * fftN;
            for (std::size_t k = 0; k < fftN; ++k) {
              dst[k] += Rvalid[k] * conjRfull[k];
            }
          }
        }
      }
    };

    if (numThreads > 1u) {
      executor->parallel_for(numThreads, processChunk);
    } else {
      processChunk(0u);
    }

    const double invFftN = 1.0 / double(fftN);
    std::vector<std::complex<double>> spec(fftN), ifftOut(fftN);
    corrS.assign(D, std::vector<std::complex<double>>(fftN));
    for (uint32_t d = 0; d < D; ++d) {
      std::fill(spec.begin(), spec.end(), std::complex<double>{});
      for (std::size_t tid = 0; tid < numThreads; ++tid) {
        const std::complex<double>* src = threadSAcc[tid].data() + std::size_t(d) * fftN;
        for (std::size_t k = 0; k < fftN; ++k) spec[k] += src[k];
      }
      fftw_execute_dft(invPlan,
        reinterpret_cast<fftw_complex*>(spec.data()),
        reinterpret_cast<fftw_complex*>(ifftOut.data()));
      for (std::size_t u = 0; u < fftN; ++u) corrS[d][u] = ifftOut[u] * invFftN;
    }

    if (useFftGram) {
      corrR.assign(D, std::vector<std::complex<double>>(fftN));
      for (uint32_t q = 0; q < D; ++q) {
        std::fill(spec.begin(), spec.end(), std::complex<double>{});
        for (std::size_t tid = 0; tid < numThreads; ++tid) {
          const std::complex<double>* src = threadRAcc[tid].data() + std::size_t(q) * fftN;
          for (std::size_t k = 0; k < fftN; ++k) spec[k] += src[k];
        }
        fftw_execute_dft(invPlan,
          reinterpret_cast<fftw_complex*>(spec.data()),
          reinterpret_cast<fftw_complex*>(ifftOut.data()));
        for (std::size_t u = 0; u < fftN; ++u) corrR[q][u] = ifftOut[u] * invFftN;
      }
    }

    {
      std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
      if (fwdPlan) fftw_destroy_plan(fwdPlan);
      if (invPlan) fftw_destroy_plan(invPlan);
    }

    if (autoSelect) {
      // Shared CPU/GPU lag-selection precision contract:
      // - For SampleT == float, quantize corrS entries to binary32 and evaluate
      //   summed norm + median + threshold in binary32 (matching GPU corrBuf_/lagEnergy).
      // - For SampleT == double, retain full binary64 precision.
      using EnergyT = std::conditional_t<std::is_same_v<SampleT, float>, float, double>;
      struct Cand { EnergyT energy; int32_t lag; };
      std::vector<Cand> cands;
      std::vector<EnergyT> energies;
      const std::size_t spanCount = std::size_t(int64_t(searchMaxLag) - int64_t(searchMinLag) + 1);
      cands.reserve(spanCount);
      energies.reserve(spanCount);
      for (int32_t l = searchMinLag; l <= searchMaxLag; ++l) {
        const std::size_t u = (l >= 0) ? std::size_t(l) : (fftN - std::size_t(-l));
        double eSum = 0.0;
        for (uint32_t d = 0; d < D; ++d) {
          if (d == halfSpan) continue; // exclude static 0 Hz (already cancelled by Wiener-Hopf)
          if constexpr (std::is_same_v<SampleT, float>) {
            const float cx = float(corrS[d][u].real());
            const float cy = float(corrS[d][u].imag());
            eSum += double(cx) * double(cx) + double(cy) * double(cy);
          } else {
            eSum += std::norm(corrS[d][u]);
          }
        }
        const EnergyT e = (std::isfinite(eSum) && eSum > 0.0) ? EnergyT(eSum) : EnergyT(0);
        energies.push_back(e);
        cands.push_back({e, l});
      }
      EnergyT medianEnergy = EnergyT(0);
      if (!energies.empty()) {
        std::nth_element(energies.begin(), energies.begin() + energies.size() / 2u, energies.end());
        medianEnergy = energies[energies.size() / 2u];
      }
      const EnergyT ratio = EnergyT(config.minRidgeToMedianRatio);
      const EnergyT threshold = (ratio > EnergyT(0)) ? EnergyT(ratio * medianEnergy) : EnergyT(0);

      std::vector<Cand> passing;
      passing.reserve(cands.size());
      for (const auto& c : cands) {
        if (std::isfinite(c.energy) && c.energy > EnergyT(0) && c.energy >= threshold) {
          passing.push_back(c);
        }
      }
      std::sort(passing.begin(), passing.end(), [](const Cand& a, const Cand& b) {
        if (a.energy != b.energy) return a.energy > b.energy;
        const int64_t absA = std::abs(int64_t(a.lag));
        const int64_t absB = std::abs(int64_t(b.lag));
        if (absA != absB) return absA < absB;
        return a.lag < b.lag;
      });
      const std::size_t pickCount = std::min<std::size_t>(config.maxLags, passing.size());
      selectedLags.reserve(pickCount);
      for (std::size_t i = 0; i < pickCount; ++i) selectedLags.push_back(passing[i].lag);
      std::sort(selectedLags.begin(), selectedLags.end());
    } else {
      selectedLags = config.explicitLags;
    }
  } else {
    selectedLags = config.explicitLags;
  }

  if (selectedLags.empty()) {
    copySurvWithMetrics(cpiSurv, outSurv, cpiSamples, metrics);
    metrics.elapsedMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    return metrics;
  }

  const uint32_t K = uint32_t(selectedLags.size());
  const uint32_t M = K * D;
  const uint32_t triSize = (M * (M + 1u)) / 2u;
  std::vector<std::complex<double>> normal(triSize, std::complex<double>{});
  std::vector<std::complex<double>> rhs(M, std::complex<double>{});

  if (useFftGram) {
    const uint32_t numDiffBins = 4u * halfSpan + 1u;
    const uint32_t zeroDm = 2u * halfSpan;
    std::vector<std::complex<double>> edgeStep(numDiffBins), edgePhasor(numDiffBins), edgeSum(numDiffBins);
    for (uint32_t idx = 0; idx < numDiffBins; ++idx) {
      const int32_t dm = int32_t(idx) - int32_t(zeroDm);
      const double ang = kTwoPi * double(dm) * invN;
      edgeStep[idx] = {std::cos(ang), std::sin(ang)};
    }

    for (uint32_t k1 = 0; k1 < K; ++k1) {
      const int64_t l1 = int64_t(selectedLags[k1]);
      const std::size_t u1 = (l1 >= 0) ? std::size_t(l1) : (fftN - std::size_t(-l1));
      for (uint32_t d1 = 0; d1 < D; ++d1) {
        rhs[k1 * D + d1] = corrS[d1][u1];
      }

      for (uint32_t k2 = k1; k2 < K; ++k2) {
        const int64_t l2 = int64_t(selectedLags[k2]);
        // selectedLags is sorted ascending => l2 >= l1 always when k2 >= k1.
        const int64_t v = l2 - l1;
        const std::size_t uv = std::size_t(v);
        const std::size_t negUv = (uv == 0u) ? 0u : (fftN - uv);

        // Compute exact finite-support excess edge terms across all dm in [-2*halfSpan .. +2*halfSpan]
        // in one pass over the excess samples:
        //   Full FFT sum covers u in [v, N-1];
        //   True finite support covers u in [max(v, -l1), min(N-1, N-1-l1)].
        std::fill(edgeSum.begin(), edgeSum.end(), std::complex<double>{});
        int64_t uStart = 0, uEnd = 0;
        if (l1 > 0) {
          uStart = std::max<int64_t>(v, std::max<int64_t>(0, N - l1));
          uEnd = N;
        } else if (l1 < 0 && l2 < 0) {
          uStart = v;
          uEnd = std::min<int64_t>(N, -l1);
        }
        if (uStart < uEnd) {
          for (int64_t u = uStart; u < uEnd; ++u) {
            if (((u - uStart) & 255) == 0) {
              const int64_t nIdx = u + l1;
              const std::complex<double> zPos = dftPhasor(nIdx, N, invN);
              const std::complex<double> zNeg(zPos.real(), -zPos.imag());
              edgePhasor[zeroDm] = {1.0, 0.0};
              for (uint32_t step = 1u; step <= zeroDm; ++step) {
                edgePhasor[zeroDm + step] = edgePhasor[zeroDm + step - 1u] * zPos;
                edgePhasor[zeroDm - step] = edgePhasor[zeroDm - step + 1u] * zNeg;
              }
            }
            const std::complex<double> prod =
              std::conj(std::complex<double>(cpiRef[std::size_t(u)])) *
              std::complex<double>(cpiRef[std::size_t(u - v)]);
            for (uint32_t idx = 0; idx < numDiffBins; ++idx) {
              edgeSum[idx] += prod * edgePhasor[idx];
              if (idx != zeroDm) edgePhasor[idx] *= edgeStep[idx];
            }
          }
        }

        for (uint32_t d1 = 0; d1 < D; ++d1) {
          const uint32_t row = k1 * D + d1;
          const int32_t m1 = int32_t(d1) - int32_t(halfSpan);
          const uint32_t d2Start = (k2 == k1) ? d1 : 0u;
          for (uint32_t d2 = d2Start; d2 < D; ++d2) {
            const uint32_t col = k2 * D + d2;
            const int32_t m2 = int32_t(d2) - int32_t(halfSpan);
            const int32_t dm = m2 - m1; // in [-2*halfSpan .. +2*halfSpan]
            std::complex<double> gVal;
            if (dm <= 0) {
              const uint32_t q = uint32_t(-dm);
              const std::complex<double> ph = (q == 0u)
                ? std::complex<double>{1.0, 0.0}
                : dftPhasor(int64_t(dm) * l1, N, invN);
              gVal = ph * std::conj(corrR[q][uv]);
            } else {
              const uint32_t q = uint32_t(dm);
              const std::complex<double> ph = dftPhasor(int64_t(dm) * l2, N, invN);
              gVal = ph * corrR[q][negUv];
            }
            gVal -= edgeSum[uint32_t(int32_t(zeroDm) + dm)];
            normal[triIndex(M, row, col)] = gVal;
          }
        }
      }
    }
  } else {
    // Exact direct sample-by-sample normal equations for small CPIs (N <= 65536).
    std::vector<std::complex<double>> phi(M), phic(M);
    std::vector<std::complex<double>> phasor(D), step(D);
    for (uint32_t d = 0; d < D; ++d) {
      const int32_t md = int32_t(d) - int32_t(halfSpan);
      const double omega = kTwoPi * double(md) * invN;
      phasor[d] = {1.0, 0.0};
      step[d] = {std::cos(omega), std::sin(omega)};
    }
    for (int64_t n = 0; n < N; ++n) {
      if ((n & 255) == 0) {
        const std::complex<double> zPos = dftPhasor(n, N, invN);
        const std::complex<double> zNeg(zPos.real(), -zPos.imag());
        phasor[halfSpan] = {1.0, 0.0};
        for (uint32_t s = 1u; s <= halfSpan; ++s) {
          phasor[halfSpan + s] = phasor[halfSpan + s - 1u] * zPos;
          phasor[halfSpan - s] = phasor[halfSpan - s + 1u] * zNeg;
        }
      }
      const std::complex<double> s(cpiSurv[std::size_t(n)]);
      for (uint32_t k = 0; k < K; ++k) {
        const int64_t idx = n - int64_t(selectedLags[k]);
        const std::complex<double> rv = (idx >= 0 && idx < N)
          ? std::complex<double>(cpiRef[std::size_t(idx)]) : std::complex<double>{};
        for (uint32_t d = 0; d < D; ++d) {
          const uint32_t i = k * D + d;
          phi[i] = rv * phasor[d];
          phic[i] = std::conj(phi[i]);
          rhs[i] += phic[i] * s;
        }
      }
      uint32_t u = 0;
      for (uint32_t p = 0; p < M; ++p) {
        const std::complex<double> pp = phic[p];
        for (uint32_t q = p; q < M; ++q) {
          normal[u++] += pp * phi[q];
        }
      }
      for (uint32_t d = 0; d < D; ++d) {
        if (d != halfSpan) phasor[d] *= step[d];
      }
    }
  }

  double trace = 0.0;
  for (uint32_t i = 0; i < M; ++i) {
    const uint32_t dIdx = triIndex(M, i, i);
    normal[dIdx] = {normal[dIdx].real(), 0.0};
    trace += normal[dIdx].real();
  }

  std::vector<std::complex<double>> solved(M, std::complex<double>{});
  bool solvedOk = false;
  if (std::isfinite(trace) && trace > 0.0) {
    const double loading = config.diagonalLoading * (trace / double(M));
    for (uint32_t i = 0; i < M; ++i) {
      normal[triIndex(M, i, i)] += std::complex<double>(loading, 0.0);
    }
    solvedOk = SparseEcaCd::solveHermitianDynamic(M, normal.data(), rhs.data(), solved.data());
  }

  if (!solvedOk) {
    copySurvWithMetrics(cpiSurv, outSurv, cpiSamples, metrics);
    metrics.elapsedMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    return metrics;
  }

  // Subtract Doppler-expanded sparse clutter estimate into a scratch buffer using
  // exact per-sample complex phasor recurrence (re-anchored every 256 samples for
  // < 1e-13 phase drift, matching GPU per-sample phasors with zero chord error).
  // Commit to outSurv ONLY if all residuals are finite and post-energy <= pre-energy;
  // on rejection, preserve cpiSurv bitwise (matching GPU reversible commit policy).
  const std::size_t subBlock = 4096u;
  const std::size_t numSubBlocks = (std::size_t(cpiSamples) + subBlock - 1u) / subBlock;
  std::vector<std::complex<SampleT>> scratch(cpiSamples);
  std::vector<double> blkPre(numSubBlocks, 0.0), blkPost(numSubBlocks, 0.0);
  std::vector<uint8_t> blkBad(numSubBlocks, 0u);

  std::vector<std::complex<double>> synthStep(D);
  for (uint32_t d = 0; d < D; ++d) {
    const int32_t md = int32_t(d) - int32_t(halfSpan);
    const double omega = kTwoPi * double(md) * invN;
    synthStep[d] = {std::cos(omega), std::sin(omega)};
  }

  const int64_t minSel = int64_t(selectedLags.front());
  const int64_t maxSel = int64_t(selectedLags.back());

  auto applySubBlock = [&](std::size_t b) {
    const int64_t a = int64_t(b * subBlock);
    const int64_t end = std::min<int64_t>(a + int64_t(subBlock), N);
    double pre = 0.0, post = 0.0;
    uint8_t bad = 0u;

    std::vector<std::complex<double>> phasor(D);
    const bool interior = (a - maxSel >= 0) && (end - minSel <= N);

    for (int64_t n = a; n < end; ++n) {
      if (((n - a) & 255) == 0) {
        const std::complex<double> zPos = dftPhasor(n, N, invN);
        const std::complex<double> zNeg(zPos.real(), -zPos.imag());
        phasor[halfSpan] = {1.0, 0.0};
        for (uint32_t s = 1u; s <= halfSpan; ++s) {
          phasor[halfSpan + s] = phasor[halfSpan + s - 1u] * zPos;
          phasor[halfSpan - s] = phasor[halfSpan - s + 1u] * zNeg;
        }
      }
      std::complex<double> pred{};
      if (interior) {
        for (uint32_t k = 0; k < K; ++k) {
          std::complex<double> wk{};
          const std::complex<double>* ck = solved.data() + std::size_t(k) * D;
          for (uint32_t d = 0; d < D; ++d) wk += ck[d] * phasor[d];
          pred += std::complex<double>(cpiRef[std::size_t(n - int64_t(selectedLags[k]))]) * wk;
        }
      } else {
        for (uint32_t k = 0; k < K; ++k) {
          const int64_t idx = n - int64_t(selectedLags[k]);
          if (idx >= 0 && idx < N) {
            std::complex<double> wk{};
            const std::complex<double>* ck = solved.data() + std::size_t(k) * D;
            for (uint32_t d = 0; d < D; ++d) wk += ck[d] * phasor[d];
            pred += std::complex<double>(cpiRef[std::size_t(idx)]) * wk;
          }
        }
      }
      const std::complex<double> s(cpiSurv[std::size_t(n)]);
      const std::complex<double> clean = s - pred;
      const std::complex<SampleT> outVal(SampleT(clean.real()), SampleT(clean.imag()));
      if (!std::isfinite(s.real()) || !std::isfinite(s.imag()) ||
          !std::isfinite(pred.real()) || !std::isfinite(pred.imag()) ||
          !std::isfinite(double(outVal.real())) || !std::isfinite(double(outVal.imag()))) {
        bad = 1u;
      } else {
        scratch[std::size_t(n)] = outVal;
        pre += std::norm(s);
        post += std::norm(std::complex<double>(outVal));
      }
      for (uint32_t d = 0; d < D; ++d) {
        if (d != halfSpan) phasor[d] *= synthStep[d];
      }
    }
    blkPre[b] = pre;
    blkPost[b] = post;
    blkBad[b] = bad;
  };

  if (executor && executor->size() > 1 && numSubBlocks >= 8u) {
    executor->parallel_for(numSubBlocks, applySubBlock);
  } else {
    for (std::size_t b = 0; b < numSubBlocks; ++b) applySubBlock(b);
  }

  double totalPre = 0.0, totalPost = 0.0;
  bool anyBad = false;
  for (std::size_t b = 0; b < numSubBlocks; ++b) {
    totalPre += blkPre[b];
    totalPost += blkPost[b];
    if (blkBad[b]) anyBad = true;
  }

  const bool accept = !anyBad && std::isfinite(totalPre) && std::isfinite(totalPost) && (totalPost <= totalPre);
  if (!accept) {
    copySurvWithMetrics(cpiSurv, outSurv, cpiSamples, metrics);
    metrics.elapsedMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    return metrics;
  }

  std::memcpy(outSurv, scratch.data(), std::size_t(cpiSamples) * sizeof(std::complex<SampleT>));

  metrics.applied = true;
  metrics.numLags = K;
  metrics.basisSize = M;
  metrics.selectedLags = std::move(selectedLags);
  const double preMean = totalPre * invN;
  const double postMean = std::max(0.0, totalPost) * invN;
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

SparseEcaCd::SparseEcaCd(const SparseEcaCdConfig& config) : config_(config) {
  config_.validate();
}

void SparseEcaCd::setExplicitLags(const std::vector<int32_t>& lags) {
  SparseEcaCdConfig updated = config_;
  updated.setExplicitLags(lags);
  updated.validate();
  config_ = std::move(updated);
}

SparseEcaCdMetrics SparseEcaCd::cancel(
  const std::complex<double>* cpiRef,
  const std::complex<double>* cpiSurv,
  std::complex<double>* outSurv,
  uint32_t cpiSamples,
  blah2::utility::FixedExecutor* executor) const {
  return runSparseEcaCdImpl<double>(config_, cpiRef, cpiSurv, outSurv, cpiSamples, executor);
}

SparseEcaCdMetrics SparseEcaCd::cancel(
  const std::complex<float>* cpiRef,
  const std::complex<float>* cpiSurv,
  std::complex<float>* outSurv,
  uint32_t cpiSamples,
  blah2::utility::FixedExecutor* executor) const {
  return runSparseEcaCdImpl<float>(config_, cpiRef, cpiSurv, outSurv, cpiSamples, executor);
}

} // namespace blah2::clutter
