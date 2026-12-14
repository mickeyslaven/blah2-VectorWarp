#ifndef TIME_DOMAIN_CLEAN_H
#define TIME_DOMAIN_CLEAN_H

#include "data/Map.h"
#include "process/utility/ComplexMath.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace blah2::clutter
{

// Two-stage time-domain iterative CLEAN (Kulpa / Xie) for passive radar.
//
// Identifies strong moving-target peaks outside the clutter/direct-path core
// in the first-pass CAF, refines their fractional (delay, Doppler) parameters,
// constructs exact fractional-delay + Doppler-shifted reference replicas
// matching Ambiguity.cpp's sign convention:
//   r_m[n] = ref[n - tau_m] * exp(+j * 2*pi * f_{d,m} * n / fs)
// and jointly solves the regularized M x M Hermitian normal equations
//   (R^H R + eps * I) a = R^H x_surv
// to subtract the strong echoes and their sidelobe pedestals from surveillance
// IQ while returning the excised target list to preserve loud detections.
class TimeDomainClean
{
public:
  using Complex = std::complex<double>;

  struct Config
  {
    uint32_t maxPeaks = 6u;
    double minPeakSnrDb = 18.0;
    int32_t minDelayBin = 16;
    double minAbsDopplerHz = 15.0;
    int32_t peakExclusionDelayBins = 6;
    double peakExclusionDopplerHz = 8.0;
    double ridgeReg = 1e-6;
    int32_t cfarGuard = 4;
    int32_t cfarTrain = 16;
  };

  struct CleanedTarget
  {
    double delayBins = 0.0;
    double dopplerHz = 0.0;
    double snrDb = 0.0;
    Complex amplitude{0.0, 0.0};
  };

  struct Result
  {
    std::vector<CleanedTarget> targets;
    double removedPowerDb = 0.0;
    bool applied = false;
  };

  TimeDomainClean() = default;
  explicit TimeDomainClean(Config cfg) : config_(cfg) {}

  const Config& config() const noexcept { return config_; }

  Result process(const std::vector<Complex>& ref,
                 const std::vector<Complex>& surv,
                 const Map<Complex>& firstPassCaf,
                 uint32_t sampleRateHz,
                 std::vector<Complex>& cleanedSurvOut) const
  {
    Result result{};
    cleanedSurvOut = surv;

    const std::size_t n = ref.size();
    const uint32_t rows = firstPassCaf.rows();
    const uint32_t cols = firstPassCaf.cols();
    if (n == 0u || surv.size() != n || sampleRateHz == 0u ||
        config_.maxPeaks == 0u || rows == 0u || cols == 0u ||
        firstPassCaf.data.size() != rows ||
        firstPassCaf.doppler.size() != rows ||
        firstPassCaf.delay.size() != cols)
    {
      return result;
    }

    // 1. Precompute cell power across the CAF.
    std::vector<double> power(static_cast<std::size_t>(rows) * cols, 0.0);
    for (uint32_t r = 0u; r < rows; ++r)
    {
      if (firstPassCaf.data[r].size() != cols) return result;
      const std::size_t rowOff = static_cast<std::size_t>(r) * cols;
      for (uint32_t c = 0u; c < cols; ++c)
        power[rowOff + c] = std::norm(firstPassCaf.data[r][c]);
    }

    // 2. Scan outside clutter exclusion zone, compute 1D delay-axis CA-CFAR SNR,
    //    and collect 2D local maxima exceeding minPeakSnrDb.
    struct Candidate
    {
      uint32_t row = 0u;
      uint32_t col = 0u;
      double peakPower = 0.0;
      double snrDb = 0.0;
    };

    const int32_t guard = std::max<int32_t>(0, config_.cfarGuard);
    const int32_t train = std::max<int32_t>(1, config_.cfarTrain);

    std::vector<Candidate> candidates;
    for (uint32_t r = 0u; r < rows; ++r)
    {
      const double doppHz = firstPassCaf.doppler[r];
      if (std::abs(doppHz) < config_.minAbsDopplerHz) continue;

      const std::size_t rowOff = static_cast<std::size_t>(r) * cols;
      for (uint32_t c = 0u; c < cols; ++c)
      {
        if (firstPassCaf.delay[c] < config_.minDelayBin) continue;

        const double p = power[rowOff + c];
        if (!(p > 0.0) || !std::isfinite(p)) continue;

        // Require a 3x3 local maximum.
        bool isLocalMax = true;
        const uint32_t rMin = (r > 0u) ? (r - 1u) : 0u;
        const uint32_t rMax = std::min<uint32_t>(rows - 1u, r + 1u);
        const uint32_t cMin = (c > 0u) ? (c - 1u) : 0u;
        const uint32_t cMax = std::min<uint32_t>(cols - 1u, c + 1u);
        for (uint32_t nr = rMin; nr <= rMax && isLocalMax; ++nr)
        {
          const std::size_t nOff = static_cast<std::size_t>(nr) * cols;
          for (uint32_t nc = cMin; nc <= cMax; ++nc)
          {
            if (nr == r && nc == c) continue;
            if (power[nOff + nc] > p)
            {
              isLocalMax = false;
              break;
            }
          }
        }
        if (!isLocalMax) continue;

        // 1D delay-axis CA-CFAR background estimate (preferring cells outside
        // the direct-path clutter core).
        double noiseSum = 0.0;
        uint32_t noiseCount = 0u;
        double fallbackSum = 0.0;
        uint32_t fallbackCount = 0u;

        const int32_t ci = static_cast<int32_t>(c);
        const int32_t leftBegin = std::max<int32_t>(0, ci - guard - train);
        const int32_t leftEnd = ci - guard - 1;
        for (int32_t j = leftBegin; j <= leftEnd; ++j)
        {
          const double v = power[rowOff + static_cast<std::size_t>(j)];
          fallbackSum += v;
          ++fallbackCount;
          if (firstPassCaf.delay[static_cast<std::size_t>(j)] >= config_.minDelayBin)
          {
            noiseSum += v;
            ++noiseCount;
          }
        }

        const int32_t rightBegin = ci + guard + 1;
        const int32_t rightEnd = std::min<int32_t>(static_cast<int32_t>(cols) - 1, ci + guard + train);
        for (int32_t j = rightBegin; j <= rightEnd; ++j)
        {
          const double v = power[rowOff + static_cast<std::size_t>(j)];
          fallbackSum += v;
          ++fallbackCount;
          if (firstPassCaf.delay[static_cast<std::size_t>(j)] >= config_.minDelayBin)
          {
            noiseSum += v;
            ++noiseCount;
          }
        }

        const double noiseMean = (noiseCount >= 4u)
          ? (noiseSum / static_cast<double>(noiseCount))
          : (fallbackCount > 0u ? (fallbackSum / static_cast<double>(fallbackCount)) : 0.0);
        if (!(noiseMean > 0.0)) continue;

        const double snrDb = 10.0 * std::log10(p / noiseMean);
        if (snrDb >= config_.minPeakSnrDb)
          candidates.push_back(Candidate{r, c, p, snrDb});
      }
    }

    if (candidates.empty()) return result;

    // Sort by descending peak power (loudest interferer excised first).
    std::sort(candidates.begin(), candidates.end(),
      [](const Candidate& a, const Candidate& b)
      {
        if (a.peakPower != b.peakPower) return a.peakPower > b.peakPower;
        return a.snrDb > b.snrDb;
      });

    // 3. Greedy NMS with (peakExclusionDelayBins, peakExclusionDopplerHz) separation.
    std::vector<Candidate> selected;
    selected.reserve(config_.maxPeaks);
    for (const auto& cand : candidates)
    {
      if (selected.size() >= config_.maxPeaks) break;
      const double cDelay = static_cast<double>(firstPassCaf.delay[cand.col]);
      const double cDopp = firstPassCaf.doppler[cand.row];
      bool suppressed = false;
      for (const auto& kept : selected)
      {
        const double kDelay = static_cast<double>(firstPassCaf.delay[kept.col]);
        const double kDopp = firstPassCaf.doppler[kept.row];
        if (std::abs(cDelay - kDelay) <= static_cast<double>(config_.peakExclusionDelayBins) &&
            std::abs(cDopp - kDopp) <= config_.peakExclusionDopplerHz)
        {
          suppressed = true;
          break;
        }
      }
      if (!suppressed) selected.push_back(cand);
    }

    if (selected.empty()) return result;

    // 4. Parabolic sub-bin refinement + split-CPI fine Doppler lock, then build
    //    exact fractional-delay + Doppler-shifted replicas r_m[n].
    const std::size_t M = selected.size();
    result.targets.resize(M);
    std::vector<std::vector<Complex>> replicas(M, std::vector<Complex>(n, Complex{0.0, 0.0}));

    const double dopplerBinStep = (rows >= 2u)
      ? std::abs(firstPassCaf.doppler[1] - firstPassCaf.doppler[0])
      : (static_cast<double>(sampleRateHz) / static_cast<double>(n));

    for (std::size_t m = 0u; m < M; ++m)
    {
      const uint32_t r = selected[m].row;
      const uint32_t c = selected[m].col;

      // 3-point parabolic interpolation in delay (around peak magnitude).
      double delayRefined = static_cast<double>(firstPassCaf.delay[c]);
      if (c > 0u && c + 1u < cols)
      {
        const double ym = std::abs(firstPassCaf.data[r][c - 1u]);
        const double y0 = std::abs(firstPassCaf.data[r][c]);
        const double yp = std::abs(firstPassCaf.data[r][c + 1u]);
        const double dc = parabolicOffset(ym, y0, yp);
        const double step = (dc >= 0.0)
          ? static_cast<double>(firstPassCaf.delay[c + 1u] - firstPassCaf.delay[c])
          : static_cast<double>(firstPassCaf.delay[c] - firstPassCaf.delay[c - 1u]);
        delayRefined += dc * step;
      }

      // 3-point parabolic interpolation in Doppler (around peak magnitude).
      double doppRefined = firstPassCaf.doppler[r];
      if (r > 0u && r + 1u < rows)
      {
        const double ym = std::abs(firstPassCaf.data[r - 1u][c]);
        const double y0 = std::abs(firstPassCaf.data[r][c]);
        const double yp = std::abs(firstPassCaf.data[r + 1u][c]);
        const double dr = parabolicOffset(ym, y0, yp);
        const double step = (dr >= 0.0)
          ? (firstPassCaf.doppler[r + 1u] - firstPassCaf.doppler[r])
          : (firstPassCaf.doppler[r] - firstPassCaf.doppler[r - 1u]);
        doppRefined += dr * step;
      }

      // Build initial replica and refine fractional Doppler via split-CPI phase slope
      // (strictly guarded to improve |r^H x| and clamped within 0.6 Doppler bins).
      buildReplica(ref, delayRefined, doppRefined, sampleRateHz, replicas[m]);
      const double refinedDopp = refineDopplerPhaseSlope(
        replicas[m], surv, doppRefined, sampleRateHz, dopplerBinStep);
      if (refinedDopp != doppRefined)
      {
        std::vector<Complex> trial(n, Complex{0.0, 0.0});
        buildReplica(ref, delayRefined, refinedDopp, sampleRateHz, trial);
        if (correlationMagnitudeSq(trial, surv) > correlationMagnitudeSq(replicas[m], surv))
        {
          doppRefined = refinedDopp;
          replicas[m].swap(trial);
        }
      }

      result.targets[m].delayBins = delayRefined;
      result.targets[m].dopplerHz = doppRefined;
      result.targets[m].snrDb = selected[m].snrDb;
    }

    // 5. Assemble and solve the M x M Hermitian positive-definite normal equations:
    //    (R^H R + eps * I) a = R^H x_surv
    std::vector<Complex> gram(M * M, Complex{0.0, 0.0});
    std::vector<Complex> rhs(M, Complex{0.0, 0.0});

    for (std::size_t i = 0u; i < M; ++i)
    {
      const auto& ri = replicas[i];
      Complex bi{0.0, 0.0};
      for (std::size_t k = 0u; k < n; ++k)
        bi += blah2::math::conj_cmul(ri[k], surv[k]);
      rhs[i] = bi;

      for (std::size_t j = i; j < M; ++j)
      {
        const auto& rj = replicas[j];
        Complex gij{0.0, 0.0};
        for (std::size_t k = 0u; k < n; ++k)
          gij += blah2::math::conj_cmul(ri[k], rj[k]);
        gram[i * M + j] = gij;
        if (j != i)
          gram[j * M + i] = std::conj(gij);
      }
    }

    double diagMean = 0.0;
    for (std::size_t i = 0u; i < M; ++i)
      diagMean += std::max(0.0, gram[i * M + i].real());
    diagMean /= static_cast<double>(M);
    if (!(diagMean > 0.0) || !std::isfinite(diagMean))
    {
      result.targets.clear();
      return result;
    }

    const double reg = std::max(0.0, config_.ridgeReg) * diagMean;
    for (std::size_t i = 0u; i < M; ++i)
      gram[i * M + i] = Complex{gram[i * M + i].real() + reg, 0.0};

    std::vector<Complex> weights(M, Complex{0.0, 0.0});
    if (!solveHermitianCholesky(gram, rhs, M, weights))
    {
      if (!solveLinearGaussian(gram, rhs, M, weights))
      {
        result.targets.clear();
        return result;
      }
    }

    // 6. Subtract reconstructed echoes from surveillance IQ and measure power drop.
    double inputPower = 0.0;
    double residualPower = 0.0;
    for (std::size_t k = 0u; k < n; ++k)
    {
      const Complex sIn = surv[k];
      inputPower += std::norm(sIn);
      Complex sOut = sIn;
      for (std::size_t m = 0u; m < M; ++m)
        sOut -= blah2::math::cmul(weights[m], replicas[m][k]);
      cleanedSurvOut[k] = sOut;
      residualPower += std::norm(sOut);
    }

    for (std::size_t m = 0u; m < M; ++m)
      result.targets[m].amplitude = weights[m];

    result.removedPowerDb =
      10.0 * std::log10(std::max(inputPower, 1e-300) / std::max(residualPower, 1e-300));
    result.applied = true;
    return result;
  }

private:
  static constexpr double kTwoPi = 6.283185307179586476925286766559005768;

  static double parabolicOffset(double ym, double y0, double yp) noexcept
  {
    const double denom = 2.0 * (ym - 2.0 * y0 + yp);
    if (std::abs(denom) <= 1e-18) return 0.0;
    return std::clamp((ym - yp) / denom, -0.5, 0.5);
  }

  static double correlationMagnitudeSq(const std::vector<Complex>& replica,
                                       const std::vector<Complex>& surv) noexcept
  {
    Complex acc{0.0, 0.0};
    const std::size_t n = replica.size();
    for (std::size_t k = 0u; k < n; ++k)
      acc += blah2::math::conj_cmul(replica[k], surv[k]);
    return std::norm(acc);
  }

  // Split-CPI phase-slope Doppler refinement: measures phase rotation between
  // first and second halves of the CPI to lock fractional Doppler precisely.
  static double refineDopplerPhaseSlope(const std::vector<Complex>& replica,
                                        const std::vector<Complex>& surv,
                                        double currentDopplerHz,
                                        uint32_t sampleRateHz,
                                        double dopplerBinStepHz) noexcept
  {
    const std::size_t n = replica.size();
    const std::size_t half = n / 2u;
    if (half < 8u) return currentDopplerHz;

    Complex z1{0.0, 0.0};
    Complex z2{0.0, 0.0};
    for (std::size_t k = 0u; k < half; ++k)
      z1 += blah2::math::cmul_conj(surv[k], replica[k]);
    for (std::size_t k = half; k < 2u * half; ++k)
      z2 += blah2::math::cmul_conj(surv[k], replica[k]);

    if (std::norm(z1) <= 1e-30 || std::norm(z2) <= 1e-30) return currentDopplerHz;

    const Complex cross = blah2::math::cmul_conj(z2, z1);
    const double dPhi = std::atan2(cross.imag(), cross.real());
    const double dtSec = static_cast<double>(half) / static_cast<double>(sampleRateHz);
    const double maxShift = 0.6 * dopplerBinStepHz;
    const double deltaFd = std::clamp(dPhi / (kTwoPi * dtSec), -maxShift, maxShift);
    return currentDopplerHz + deltaFd;
  }

  // Build r[n] = ref[n - delayBins] * exp(+j * 2*pi * dopplerHz * n / fs)
  // using 4-tap cubic Lagrange interpolation for fractional delays.
  static void buildReplica(const std::vector<Complex>& ref,
                           double delayBins,
                           double dopplerHz,
                           uint32_t sampleRateHz,
                           std::vector<Complex>& out) noexcept
  {
    const std::size_t n = ref.size();
    out.resize(n);

    const double omega = kTwoPi * dopplerHz / static_cast<double>(sampleRateHz);
    const Complex rotStep = std::polar(1.0, omega);

    const double delayFloorD = std::floor(delayBins);
    const int64_t p = static_cast<int64_t>(delayFloorD);
    const double frac = delayBins - delayFloorD;

    const bool exactInteger = (frac < 1e-12) || (1.0 - frac < 1e-12);
    const int64_t intDelay = exactInteger ? static_cast<int64_t>(std::llround(delayBins)) : p;

    // For fractional delay: n - (p + frac) = (n - p - 1) + (1 - frac).
    const double s = 1.0 - frac;
    const double wm1 = -(s * (s - 1.0) * (s - 2.0)) / 6.0;
    const double w0  =  ((s + 1.0) * (s - 1.0) * (s - 2.0)) / 2.0;
    const double w1  = -((s + 1.0) * s * (s - 2.0)) / 2.0;
    const double w2  =  ((s + 1.0) * s * (s - 1.0)) / 6.0;

    auto sampleAt = [&](int64_t idx) noexcept -> Complex
    {
      if (idx < 0 || static_cast<std::size_t>(idx) >= n) return Complex{0.0, 0.0};
      return ref[static_cast<std::size_t>(idx)];
    };

    Complex osc{1.0, 0.0};
    for (std::size_t k = 0u; k < n; ++k)
    {
      if (k != 0u && (k & 4095u) == 0u)
        osc = std::polar(1.0, omega * static_cast<double>(k));

      Complex delayed{0.0, 0.0};
      if (exactInteger)
      {
        delayed = sampleAt(static_cast<int64_t>(k) - intDelay);
      }
      else
      {
        const int64_t base = static_cast<int64_t>(k) - p - 1;
        const Complex ym1 = sampleAt(base - 1);
        const Complex y0  = sampleAt(base);
        const Complex y1  = sampleAt(base + 1);
        const Complex y2  = sampleAt(base + 2);
        delayed = Complex{
          wm1 * ym1.real() + w0 * y0.real() + w1 * y1.real() + w2 * y2.real(),
          wm1 * ym1.imag() + w0 * y0.imag() + w1 * y1.imag() + w2 * y2.imag()};
      }

      out[k] = blah2::math::cmul(delayed, osc);
      osc = blah2::math::cmul(osc, rotStep);
    }
  }

  // Solve Hermitian positive-definite A x = b via Cholesky factorization A = L L^H.
  static bool solveHermitianCholesky(const std::vector<Complex>& a,
                                     const std::vector<Complex>& b,
                                     std::size_t m,
                                     std::vector<Complex>& x)
  {
    std::vector<Complex> L(m * m, Complex{0.0, 0.0});
    for (std::size_t i = 0u; i < m; ++i)
    {
      for (std::size_t j = 0u; j <= i; ++j)
      {
        Complex sum = a[i * m + j];
        for (std::size_t k = 0u; k < j; ++k)
          sum -= blah2::math::cmul_conj(L[i * m + k], L[j * m + k]);

        if (i == j)
        {
          const double diag = sum.real();
          if (!(diag > 0.0) || !std::isfinite(diag)) return false;
          L[i * m + i] = Complex{std::sqrt(diag), 0.0};
        }
        else
        {
          L[i * m + j] = sum / L[j * m + j].real();
        }
      }
    }

    // Forward substitution: L y = b
    std::vector<Complex> y(m, Complex{0.0, 0.0});
    for (std::size_t i = 0u; i < m; ++i)
    {
      Complex sum = b[i];
      for (std::size_t k = 0u; k < i; ++k)
        sum -= blah2::math::cmul(L[i * m + k], y[k]);
      y[i] = sum / L[i * m + i].real();
    }

    // Back substitution: L^H x = y
    x.assign(m, Complex{0.0, 0.0});
    for (std::size_t ii = m; ii > 0u; --ii)
    {
      const std::size_t i = ii - 1u;
      Complex sum = y[i];
      for (std::size_t k = i + 1u; k < m; ++k)
        sum -= blah2::math::conj_cmul(L[k * m + i], x[k]);
      x[i] = sum / L[i * m + i].real();
    }
    return true;
  }

  // Fallback complex Gaussian elimination with partial pivoting.
  static bool solveLinearGaussian(std::vector<Complex> a,
                                  std::vector<Complex> b,
                                  std::size_t m,
                                  std::vector<Complex>& x)
  {
    for (std::size_t col = 0u; col < m; ++col)
    {
      std::size_t pivot = col;
      double bestAbs = std::abs(a[col * m + col]);
      for (std::size_t row = col + 1u; row < m; ++row)
      {
        const double candAbs = std::abs(a[row * m + col]);
        if (candAbs > bestAbs)
        {
          bestAbs = candAbs;
          pivot = row;
        }
      }
      if (!(bestAbs > 1e-30) || !std::isfinite(bestAbs)) return false;

      if (pivot != col)
      {
        for (std::size_t k = col; k < m; ++k)
          std::swap(a[col * m + k], a[pivot * m + k]);
        std::swap(b[col], b[pivot]);
      }

      const Complex diag = a[col * m + col];
      for (std::size_t row = col + 1u; row < m; ++row)
      {
        const Complex factor = a[row * m + col] / diag;
        a[row * m + col] = Complex{0.0, 0.0};
        for (std::size_t k = col + 1u; k < m; ++k)
          a[row * m + k] -= blah2::math::cmul(factor, a[col * m + k]);
        b[row] -= blah2::math::cmul(factor, b[col]);
      }
    }

    x.assign(m, Complex{0.0, 0.0});
    for (std::size_t ii = m; ii > 0u; --ii)
    {
      const std::size_t i = ii - 1u;
      Complex sum = b[i];
      for (std::size_t k = i + 1u; k < m; ++k)
        sum -= blah2::math::cmul(a[i * m + k], x[k]);
      x[i] = sum / a[i * m + i];
    }
    return true;
  }

  Config config_{};
};

} // namespace blah2::clutter

#endif // TIME_DOMAIN_CLEAN_H
