#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace blah2::utility { class FixedExecutor; }

namespace blah2::clutter {

struct SlidingEcaConfig {
  static constexpr uint32_t kMaxTaps = 16;
  static constexpr int32_t kMaxAbsLag = 64;
  static constexpr int32_t kMaxSparseAbsLag = 65536;

  bool enabled = false;
  int32_t minLag = -4;
  int32_t maxLag = 4;
  double windowMs = 25.0;
  double stepMs = 2.5;
  double diagonalLoading = 1e-3;
  // Optional explicit sparse lag list (empty => contiguous [minLag..maxLag]).
  std::vector<int32_t> sparseLags;

  inline void setSparseLags(const std::vector<int32_t>& lags) {
    std::vector<int32_t> cleaned;
    cleaned.reserve(std::min<std::size_t>(lags.size(), kMaxTaps));
    for (int32_t lag : lags) {
      if (std::find(cleaned.begin(), cleaned.end(), lag) == cleaned.end()) {
        cleaned.push_back(lag);
        if (cleaned.size() == kMaxTaps) break;
      }
    }
    std::sort(cleaned.begin(), cleaned.end());
    sparseLags = std::move(cleaned);
  }

  inline void validate() const {
    if (sparseLags.empty()) {
      if (minLag > maxLag)
        throw std::invalid_argument("Sliding ECA min_lag must not exceed max_lag");
      if (std::abs(int64_t(minLag)) > kMaxAbsLag || std::abs(int64_t(maxLag)) > kMaxAbsLag)
        throw std::invalid_argument("Sliding ECA lag magnitude exceeds supported bound");
      const int64_t taps = int64_t(maxLag) - int64_t(minLag) + 1;
      if (taps < 1 || taps > int64_t(kMaxTaps))
        throw std::invalid_argument("Sliding ECA tap count must be between 1 and 16");
    } else {
      if (sparseLags.size() > kMaxTaps)
        throw std::invalid_argument("Sliding ECA sparse_lags count must be between 1 and 16");
      for (std::size_t i = 0; i < sparseLags.size(); ++i) {
        if (std::abs(int64_t(sparseLags[i])) > kMaxSparseAbsLag)
          throw std::invalid_argument("Sliding ECA sparse lag magnitude exceeds supported bound");
        for (std::size_t j = i + 1; j < sparseLags.size(); ++j) {
          if (sparseLags[i] == sparseLags[j])
            throw std::invalid_argument("Sliding ECA sparse_lags must not contain duplicates");
        }
      }
    }
    if (!std::isfinite(windowMs) || windowMs <= 0.0 || windowMs > 1000.0)
      throw std::invalid_argument("Sliding ECA window_ms must be finite in (0, 1000]");
    if (!std::isfinite(stepMs) || stepMs <= 0.0 || stepMs > windowMs)
      throw std::invalid_argument("Sliding ECA step_ms must be finite in (0, window_ms]");
    if (!std::isfinite(diagonalLoading) || diagonalLoading < 0.0 || diagonalLoading > 1.0)
      throw std::invalid_argument("Sliding ECA diagonal_loading must be finite in [0, 1]");
  }
  inline bool operator==(const SlidingEcaConfig& other) const {
    return enabled == other.enabled &&
      minLag == other.minLag &&
      maxLag == other.maxLag &&
      windowMs == other.windowMs &&
      stepMs == other.stepMs &&
      diagonalLoading == other.diagonalLoading &&
      sparseLags == other.sparseLags;
  }
  bool operator!=(const SlidingEcaConfig& other) const { return !(*this == other); }
};

struct SlidingEcaGeometry {
  uint32_t sampleRateHz = 0;
  uint32_t cpiSamples = 0;
  int32_t minLag = -4;
  int32_t maxLag = 4;
  uint32_t numTaps = 9;
  uint32_t maxAbsLag = 4;
  bool isContiguous = true;
  std::vector<int32_t> activeLags;
  uint32_t halfStepSamples = 0;
  uint32_t stepSamples = 0;
  uint32_t fittedHalves = 0;
  uint32_t windowSamples = 0;
  uint32_t marginHalves = 0;
  uint32_t marginSamples = 0;
  uint32_t contextSamples = 0;
  uint32_t cpiHalves = 0;
  uint32_t fragmentCount = 0;

  static inline SlidingEcaGeometry resolve(const SlidingEcaConfig& config,
    uint32_t sampleRateHz, uint32_t cpiSamples) {
    config.validate();
    if (!sampleRateHz || !cpiSamples)
      throw std::invalid_argument("Sliding ECA requires positive sample rate and CPI length");

    SlidingEcaGeometry g;
    g.sampleRateHz = sampleRateHz;
    g.cpiSamples = cpiSamples;
    if (config.sparseLags.empty()) {
      g.minLag = config.minLag;
      g.maxLag = config.maxLag;
      g.numTaps = uint32_t(int64_t(config.maxLag) - int64_t(config.minLag) + 1);
      g.activeLags.resize(g.numTaps);
      for (uint32_t k = 0; k < g.numTaps; ++k)
        g.activeLags[k] = config.minLag + int32_t(k);
      g.isContiguous = true;
    } else {
      g.activeLags = config.sparseLags;
      std::sort(g.activeLags.begin(), g.activeLags.end());
      g.minLag = g.activeLags.front();
      g.maxLag = g.activeLags.back();
      g.numTaps = uint32_t(g.activeLags.size());
      g.isContiguous = (int64_t(g.maxLag) - int64_t(g.minLag) + 1 == int64_t(g.numTaps));
    }
    g.maxAbsLag = uint32_t(std::max(std::abs(int64_t(g.minLag)), std::abs(int64_t(g.maxLag))));

    const double rawHalfStep = double(sampleRateHz) * config.stepMs / 2000.0;
    g.halfStepSamples = uint32_t(std::max<int64_t>(1, std::llround(rawHalfStep)));
    g.stepSamples = g.halfStepSamples * 2u;

    const double rawHalves = (double(sampleRateHz) * config.windowMs / 1000.0) / double(g.halfStepSamples);
    const uint32_t halfWindow = uint32_t(std::max<int64_t>(1, std::llround(rawHalves * 0.5)));
    g.fittedHalves = halfWindow * 2u;
    g.windowSamples = g.fittedHalves * g.halfStepSamples;

    g.marginHalves = halfWindow - 1u;
    g.marginSamples = g.marginHalves * g.halfStepSamples;
    g.contextSamples = g.marginSamples + g.maxAbsLag;
    g.cpiHalves = (cpiSamples + g.halfStepSamples - 1u) / g.halfStepSamples;
    g.fragmentCount = (cpiSamples + g.stepSamples - 1u) / g.stepSamples;
    return g;
  }
};

struct SlidingEcaMetrics {
  bool applied = false;
  uint32_t numTaps = 0;
  uint32_t fragments = 0;
  uint32_t leftContextSamples = 0;
  uint32_t rightContextSamples = 0;
  double minTapNorm = 0;
  double medianTapNorm = 0;
  double maxTapNorm = 0;
  double preMeanPower = 0;
  double postMeanPower = 0;
  double prePowerDb = 0;
  double postPowerDb = 0;
  double reductionDb = 0;
  double elapsedMs = 0;
};

// Colone et al. (2016) Sliding Extensive Cancellation Algorithm (ECA-S),
// Eqs. (18)-(19), over a short-delay raw-reference dictionary ahead of the
// main Wiener-Hopf clutter canceller.
class SlidingEca {
public:
  using Config = SlidingEcaConfig;

  SlidingEca(const SlidingEcaConfig& config, uint32_t sampleRateHz, uint32_t cpiSamples);

  const SlidingEcaConfig& config() const { return config_; }
  const SlidingEcaGeometry& geometry() const { return geometry_; }

  // Update the active sparse lag dictionary (deduplicated, sorted, clamped to <= kMaxTaps).
  // Passing an empty vector reverts to the contiguous [minLag..maxLag] dictionary.
  void setSparseLags(const std::vector<int32_t>& lags);

  // Causal sparse lag selector (Colone et al., Sparse ECA-S / ECA-CD):
  // Always retains the full direct-path core [coreMinLag..coreMaxLag] (default [-4..+4],
  // never shrinking the ±3, ±4 direct-path skirt), then selects up to
  // maxTotalTaps - coreCount strongest local magnitude peaks from whWeights strictly
  // outside the near-field exclusion zone (|lag| > minDistantAbsLag, default 8),
  // separated by at least peakGuardBins and above minPeakRatioToCore * max(|w_core|).
  static std::vector<int32_t> selectSparseLagsFromWeights(
    const std::vector<std::complex<double>>& whWeights,
    int32_t whMinLag,
    int32_t coreMinLag = -4,
    int32_t coreMaxLag = 4,
    uint32_t maxTotalTaps = SlidingEcaConfig::kMaxTaps,
    int32_t peakGuardBins = 2,
    double minPeakRatioToCore = 1e-4,
    int32_t minDistantAbsLag = 8);

  // Cancel short-delay direct-path coupling from one surveillance channel using
  // the raw reference channel. Reference samples are never modified.
  //
  // leftRef/leftSurv cover [-leftCount, 0) immediately preceding the CPI;
  // cpiRef/cpiSurv cover [0, cpiSamples);
  // rightRef/rightSurv cover [cpiSamples, cpiSamples + rightCount).
  // leftCount and rightCount are clamped to geometry().contextSamples.
  SlidingEcaMetrics cancel(
    const std::complex<float>* leftRef, std::size_t leftCount,
    const std::complex<float>* cpiRef,
    const std::complex<float>* rightRef, std::size_t rightCount,
    const std::complex<float>* leftSurv,
    const std::complex<float>* cpiSurv,
    const std::complex<float>* rightSurv,
    std::complex<float>* outSurv,
    ::blah2::utility::FixedExecutor* executor = nullptr) const;

  SlidingEcaMetrics cancel(
    const std::complex<double>* leftRef, std::size_t leftCount,
    const std::complex<double>* cpiRef,
    const std::complex<double>* rightRef, std::size_t rightCount,
    const std::complex<double>* leftSurv,
    const std::complex<double>* cpiSurv,
    const std::complex<double>* rightSurv,
    std::complex<double>* outSurv,
    ::blah2::utility::FixedExecutor* executor = nullptr) const;

  // Exposed for unit testing exact Hermitian positive-definite Cholesky solve.
  static bool solveHermitian(uint32_t n, const std::complex<double>* upperTri,
    const std::complex<double>* rhs, std::complex<double>* out);

private:
  SlidingEcaConfig config_;
  SlidingEcaGeometry geometry_;
};

// =============================================================================
// Post-WH Sparse ECA-CD (Colone et al., IEEE TAES — Doppler-Expanded Basis)
// =============================================================================
// Designed to run AFTER Stage-1 contiguous SlidingEca [-4..+4] and Stage-2
// full-lag WienerHopf clutter cancellation. Cancels low-Doppler broadened
// distant multipath ridges (e.g. wind-blown hills/trees at ±2..±4 Hz) using
// DFT-grid Doppler shifts m / T_cpi (|m| <= dopplerHalfSpanBins) on the top-K
// distant clutter lags.
//
// Why Post-WH + DFT-grid ECA-CD instead of Pre-WH 25 ms sparse ECA-S:
// 1. Running after WienerHopf removes stationary clutter at other lags first,
//    reducing cross-lag weight-noise leakage.
// 2. Restricting time-varying weights to low-Doppler DFT multiples m / T_cpi
//    (|m| <= 2 => {-4, -2, 0, +2, +4} Hz for a 0.5 s CPI) provides approximate
//    clutter/target separation for quasi-stationary, near-constant-envelope
//    references at target Dopplers well separated from [-halfSpan/T_cpi, +halfSpan/T_cpi].
//    This is NOT universal 0.00 dB target loss: finite-support lag truncation,
//    off-grid (fractional-bin) target Doppler, reference envelope AM modulation
//    (where |r[n]|^2 has spectral power near f_target - m/T_cpi), and cross-lag
//    reference ambiguity coupling all introduce non-zero projection loss, and
//    decreasing total residual power does not guarantee preservation of any
//    individual moving echo.
// 3. Requires zero inter-CPI lookahead context buffer.
//
// Shared CPU/GPU lag-selection & acceptance contract:
// - Lag energy is sum_{d != halfSpan} |corrS[d][lag]|^2. The float API rounds
//   correlation energies to IEEE-754 binary32 for parity with the GPU FP32
//   correlation path; the double API retains full binary64 precision. Lags
//   within FP32 rounding tolerance (~1e-6 relative) of minRidgeToMedianRatio *
//   median(energy) lie in a discontinuous boundary band between FP32 and FP64.
// - Thresholding uses the upper median at index spanCount / 2 and retains lags
//   with finite energy > 0 and energy >= threshold, breaking ties by descending
//   energy, ascending |lag|, then ascending lag (output sorted ascending).
// - Both CPU and GPU evaluate residuals into scratch and commit ONLY when the
//   solve succeeds, all residuals are finite, and total post-energy <= pre-energy;
//   on rejection the surveillance buffer is preserved bitwise.
struct SparseEcaCdConfig {
  static constexpr uint32_t kMaxLags = 32;
  static constexpr uint32_t kMaxDopplerHalfSpanBins = 4;
  static constexpr int32_t kMaxAbsLag = 65536;

  bool enabled = false;
  int32_t minLag = 9;
  int32_t maxLag = 400;
  uint32_t maxLags = 16;
  // DFT-grid Doppler bins m in [-dopplerHalfSpanBins .. +dopplerHalfSpanBins]
  // corresponding to f_m = m * (sampleRateHz / cpiSamples) = m / T_cpi.
  // For T_cpi = 0.5 s, dopplerHalfSpanBins = 2 gives {-4, -2, 0, +2, +4} Hz.
  uint32_t dopplerHalfSpanBins = 2;
  double diagonalLoading = 1e-3;
  // When explicitLags is empty, dynamic selection retains lags whose low-Doppler
  // residual energy exceeds minRidgeToMedianRatio * median(lagEnergy[minLag..maxLag]).
  // Set <= 0 to always select top maxLags without gating.
  double minRidgeToMedianRatio = 4.0;
  // Optional explicit lag list (empty => auto-select top dynamic low-Doppler lags in [minLag..maxLag]).
  std::vector<int32_t> explicitLags;

  inline void setExplicitLags(const std::vector<int32_t>& lags) {
    std::vector<int32_t> cleaned;
    cleaned.reserve(std::min<std::size_t>(lags.size(), kMaxLags));
    for (int32_t lag : lags) {
      if (std::find(cleaned.begin(), cleaned.end(), lag) == cleaned.end()) {
        cleaned.push_back(lag);
        if (cleaned.size() == kMaxLags) break;
      }
    }
    std::sort(cleaned.begin(), cleaned.end());
    explicitLags = std::move(cleaned);
  }

  inline void validate() const {
    if (explicitLags.empty()) {
      if (minLag > maxLag)
        throw std::invalid_argument("Sparse ECA-CD minLag must not exceed maxLag");
      if (std::abs(int64_t(minLag)) > kMaxAbsLag || std::abs(int64_t(maxLag)) > kMaxAbsLag)
        throw std::invalid_argument("Sparse ECA-CD lag magnitude exceeds supported bound");
      if (maxLags == 0u || maxLags > kMaxLags)
        throw std::invalid_argument("Sparse ECA-CD maxLags must be between 1 and 32");
    } else {
      if (explicitLags.size() > kMaxLags)
        throw std::invalid_argument("Sparse ECA-CD explicitLags count must not exceed 32");
      for (std::size_t i = 0; i < explicitLags.size(); ++i) {
        if (std::abs(int64_t(explicitLags[i])) > kMaxAbsLag)
          throw std::invalid_argument("Sparse ECA-CD explicit lag magnitude exceeds supported bound");
        for (std::size_t j = i + 1; j < explicitLags.size(); ++j) {
          if (explicitLags[i] == explicitLags[j])
            throw std::invalid_argument("Sparse ECA-CD explicitLags must not contain duplicates");
        }
      }
    }
    if (dopplerHalfSpanBins == 0u || dopplerHalfSpanBins > kMaxDopplerHalfSpanBins)
      throw std::invalid_argument("Sparse ECA-CD dopplerHalfSpanBins must be between 1 and 4");
    if (!std::isfinite(diagonalLoading) || diagonalLoading < 0.0 || diagonalLoading > 1.0)
      throw std::invalid_argument("Sparse ECA-CD diagonalLoading must be finite in [0, 1]");
    if (!std::isfinite(minRidgeToMedianRatio) || minRidgeToMedianRatio < 0.0)
      throw std::invalid_argument("Sparse ECA-CD minRidgeToMedianRatio must be finite and >= 0");
  }

  inline bool operator==(const SparseEcaCdConfig& other) const {
    return enabled == other.enabled &&
      minLag == other.minLag &&
      maxLag == other.maxLag &&
      maxLags == other.maxLags &&
      dopplerHalfSpanBins == other.dopplerHalfSpanBins &&
      diagonalLoading == other.diagonalLoading &&
      minRidgeToMedianRatio == other.minRidgeToMedianRatio &&
      explicitLags == other.explicitLags;
  }
  bool operator!=(const SparseEcaCdConfig& other) const { return !(*this == other); }
};

struct SparseEcaCdMetrics {
  bool applied = false;
  uint32_t numLags = 0;
  uint32_t numDopplerBins = 0;
  uint32_t basisSize = 0;
  std::vector<int32_t> selectedLags;
  double prePowerDb = 0.0;
  double postPowerDb = 0.0;
  double reductionDb = 0.0;
  // Reference envelope variation diagnostic: peak(|r[n]|^2) / mean(|r[n]|^2).
  // Equals 1.0 for a constant-envelope reference; larger values indicate AM or
  // burstiness that increases projection coupling to moving targets.
  double refPeakToMeanPower = 0.0;
  double elapsedMs = 0.0;
};

class SparseEcaCd {
public:
  using Config = SparseEcaCdConfig;

  explicit SparseEcaCd(const SparseEcaCdConfig& config);

  const SparseEcaCdConfig& config() const { return config_; }

  void setExplicitLags(const std::vector<int32_t>& lags);

  // Cancel low-Doppler broadened distant multipath from one post-WH surveillance
  // channel using the raw reference channel over [0, cpiSamples).
  // Reference samples are never modified.
  SparseEcaCdMetrics cancel(
    const std::complex<double>* cpiRef,
    const std::complex<double>* cpiSurv,
    std::complex<double>* outSurv,
    uint32_t cpiSamples,
    ::blah2::utility::FixedExecutor* executor = nullptr) const;

  SparseEcaCdMetrics cancel(
    const std::complex<float>* cpiRef,
    const std::complex<float>* cpiSurv,
    std::complex<float>* outSurv,
    uint32_t cpiSamples,
    ::blah2::utility::FixedExecutor* executor = nullptr) const;

  // Exposed for unit testing exact dynamic-size Hermitian positive-definite Cholesky solve.
  static bool solveHermitianDynamic(uint32_t n, const std::complex<double>* upperTri,
    const std::complex<double>* rhs, std::complex<double>* out);

private:
  SparseEcaCdConfig config_;
};

} // namespace blah2::clutter
