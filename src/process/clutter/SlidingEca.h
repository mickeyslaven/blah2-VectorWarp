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

  bool enabled = false;
  int32_t minLag = -4;
  int32_t maxLag = 4;
  double windowMs = 25.0;
  double stepMs = 2.5;
  double diagonalLoading = 1e-3;

  inline void validate() const {
    if (minLag > maxLag)
      throw std::invalid_argument("Sliding ECA min_lag must not exceed max_lag");
    if (std::abs(int64_t(minLag)) > kMaxAbsLag || std::abs(int64_t(maxLag)) > kMaxAbsLag)
      throw std::invalid_argument("Sliding ECA lag magnitude exceeds supported bound");
    const int64_t taps = int64_t(maxLag) - int64_t(minLag) + 1;
    if (taps < 1 || taps > int64_t(kMaxTaps))
      throw std::invalid_argument("Sliding ECA tap count must be between 1 and 16");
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
      diagonalLoading == other.diagonalLoading;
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
    g.minLag = config.minLag;
    g.maxLag = config.maxLag;
    g.numTaps = uint32_t(int64_t(config.maxLag) - int64_t(config.minLag) + 1);
    g.maxAbsLag = uint32_t(std::max(std::abs(int64_t(config.minLag)), std::abs(int64_t(config.maxLag))));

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
  SlidingEca(const SlidingEcaConfig& config, uint32_t sampleRateHz, uint32_t cpiSamples);

  const SlidingEcaConfig& config() const { return config_; }
  const SlidingEcaGeometry& geometry() const { return geometry_; }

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

} // namespace blah2::clutter
