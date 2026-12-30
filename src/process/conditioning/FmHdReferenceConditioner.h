#ifndef FM_HD_REFERENCE_CONDITIONER_H
#define FM_HD_REFERENCE_CONDITIONER_H

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <vector>

#include <fftw3.h>

#include "process/utility/ComplexMath.h"
#include "process/utility/FftwThreads.h"

namespace blah2::conditioning
{

// US FM & NRSC-5 HD Radio (IBOC) reference conditioner for passive radar.
//
// Produces two reference streams per CPI:
//   - ecaRefOut: Raw passthrough by default (remodulateReferenceForEca = false)
//     to preserve exact linear Wiener-Hopf ECA clutter cancellation across the
//     full analog + HD sideband footprint. When remodulateReferenceForEca is
//     enabled for offline A/B testing, only the analog core is soft-limited and
//     the HD sideband passband is summed linearly at unity gain (unboosted).
//   - cafRefOut:
//     (1) Analog WBFM constant-envelope projection (|f| <= ~100 kHz):
//         Zero-phase complementary crossover H_a(f) isolates the analog FM core,
//         scale-normalized soft-limiting strips AM noise, AGC pumping, and AM
//         multipath ripple without phase-unwrapping clicks or Doppler drift, and
//         mandatory zero-phase re-filtering by H_a(f) prevents limiter harmonics
//         from leaking into the adjacent -10..-20 dBc HD Radio sidebands.
//     (2) NRSC-5 HD Radio MP1/MP2/MP3 OFDM sidebands (±101.744..198.402 kHz):
//         Hann-windowed 50%-overlap Welch PSD (avoiding rectangular leakage from
//         the analog FM shoulder) independently detects all 6 sub-bands
//         (L_PX2, L_PX1, L_PM, U_PX2, U_PX1, U_PM) using BOTH an SNR gate above
//         the quiet noise floor AND a spectral-flatness gate (rejecting first-
//         adjacent FM interferers). Active sub-bands receive Wiener-weighted,
//         gain-capped equalization (default <= 6 dB to avoid MP1 grating
//         sidelobes and noise mismatch loss), strictly sub-band-clamped
//         local-median peak attenuation (suppressing genuinely boosted
//         tones/combs without synthesizing a 43.422 km ghost on equal-power
//         NRSC-5 reference subcarriers), and >= 4 kHz smooth gain transitions
//         keeping the filter impulse inside margin = L/4.
//
// Strict fail-closed policy: non-finite or zero-energy inputs pass through
// unchanged. Exact mathematical parity with core/GpuFmHdReference.private.h.
class FmHdReferenceConditioner
{
public:
  using Complex = std::complex<double>;

  static constexpr double kNrsc5Px2MinHz = 101744.0;
  static constexpr double kNrsc5Px2MaxHz = 115189.0;
  static constexpr double kNrsc5Px1MinHz = 115553.0;
  static constexpr double kNrsc5Px1MaxHz = 129000.0;
  static constexpr double kNrsc5PmMinHz = 129361.0;
  static constexpr double kNrsc5PmMaxHz = 198402.0;
  static constexpr uint32_t kNumHdSubbands = 6u;

  struct Config
  {
    uint32_t sampleRateHz = 500000u;
    uint32_t blockFftSize = 4096u;
    double analogPassbandHz = 95000.0;
    double analogStopbandHz = 102000.0;
    double softFloorRatio = 0.05;
    bool hdEnabled = true;
    double maxHdBoostDb = 6.0;
    double hdMinSnrDb = 6.0;
    double hdFlatnessMin = 0.45;
    double hdLocalMedianBandwidthHz = 10000.0;
    double hdPeakRegularization = 0.05;
    bool remodulateReferenceForEca = false;
  };

  struct Metrics
  {
    bool applied = false;
    bool analogBypassed = false;
    double inputRms = 0.0;
    double analogRmsNormalized = 0.0;
    double noiseFloorPsd = 0.0;
    uint8_t activeSubbandMask = 0u; // bits 0..5 = L_PX2, L_PX1, L_PM, U_PX2, U_PX1, U_PM
    std::array<double, kNumHdSubbands> subbandSnrDb{};
    std::array<double, kNumHdSubbands> subbandFlatness{};
    std::array<double, kNumHdSubbands> subbandGainLinear{};
    double analogEnvelopeVarianceBefore = 0.0;
    double analogEnvelopeVarianceAfter = 0.0;
  };

  FmHdReferenceConditioner() = default;

  explicit FmHdReferenceConditioner(Config cfg) : config_(cfg)
  {
    validateConfig(config_);
  }

  ~FmHdReferenceConditioner() { destroyPlans(); }

  FmHdReferenceConditioner(const FmHdReferenceConditioner&) = delete;
  FmHdReferenceConditioner& operator=(const FmHdReferenceConditioner&) = delete;

  FmHdReferenceConditioner(FmHdReferenceConditioner&& other) noexcept
    : config_(other.config_),
      lastMetrics_(other.lastMetrics_),
      plannedSize_(other.plannedSize_),
      fftBuf_(std::move(other.fftBuf_)),
      fwdPlan_(other.fwdPlan_),
      invPlan_(other.invPlan_)
  {
    other.plannedSize_ = 0u;
    other.fwdPlan_ = nullptr;
    other.invPlan_ = nullptr;
  }

  FmHdReferenceConditioner& operator=(FmHdReferenceConditioner&& other) noexcept
  {
    if (this != &other)
    {
      destroyPlans();
      config_ = other.config_;
      lastMetrics_ = other.lastMetrics_;
      plannedSize_ = other.plannedSize_;
      fftBuf_ = std::move(other.fftBuf_);
      fwdPlan_ = other.fwdPlan_;
      invPlan_ = other.invPlan_;
      other.plannedSize_ = 0u;
      other.fwdPlan_ = nullptr;
      other.invPlan_ = nullptr;
    }
    return *this;
  }

  const Config& config() const noexcept { return config_; }
  const Metrics& metrics() const noexcept { return lastMetrics_; }

  Metrics process(const std::vector<Complex>& refIn,
                  std::vector<Complex>& ecaRefOut,
                  std::vector<Complex>& cafRefOut)
  {
    lastMetrics_ = Metrics{};
    const std::size_t n = refIn.size();
    if (n == 0u)
    {
      ecaRefOut.clear();
      cafRefOut.clear();
      return lastMetrics_;
    }

    // 1. Input energy & finiteness guard.
    double inPowerSum = 0.0;
    for (const auto& s : refIn)
    {
      if (!std::isfinite(s.real()) || !std::isfinite(s.imag()))
      {
        ecaRefOut = refIn;
        cafRefOut = refIn;
        return lastMetrics_;
      }
      inPowerSum += std::norm(s);
    }
    const double inputRms = std::sqrt(inPowerSum / static_cast<double>(n));
    lastMetrics_.inputRms = inputRms;
    if (!(inputRms > 0.0) || !std::isfinite(inputRms))
    {
      ecaRefOut = refIn;
      cafRefOut = refIn;
      return lastMetrics_;
    }

    // Scale-normalize u[n] = refIn[n] / inputRms so RMS(u) == 1.0 (matches GPU FP32 range).
    const double invInputRms = 1.0 / inputRms;
    std::vector<Complex> u(n);
    for (std::size_t i = 0u; i < n; ++i)
      u[i] = blah2::math::cscale(refIn[i], invInputRms);

    const double fs = static_cast<double>(config_.sampleRateHz);
    const bool bypassSplit = (!config_.hdEnabled && fs <= 220000.0);
    lastMetrics_.analogBypassed = bypassSplit;

    if (bypassSplit)
    {
      // Direct constant-envelope soft-limiting without narrowband LPF ringing at fs <= 220 kHz.
      const double rmsA = 1.0;
      lastMetrics_.analogRmsNormalized = rmsA;
      const double eps = config_.softFloorRatio * rmsA;
      const double eps2 = eps * eps;

      std::vector<Complex> y(n);
      double magSumBefore = 0.0, mag2SumBefore = 0.0;
      double magSumAfter = 0.0, mag2SumAfter = 0.0;
      double outPow = 0.0;
      for (std::size_t i = 0u; i < n; ++i)
      {
        const double p2 = std::norm(u[i]);
        const double magB = std::sqrt(p2);
        magSumBefore += magB;
        mag2SumBefore += p2;
        const double scale = rmsA / std::sqrt(p2 + eps2);
        y[i] = blah2::math::cscale(u[i], scale);
        const double pA = std::norm(y[i]);
        magSumAfter += std::sqrt(pA);
        mag2SumAfter += pA;
        outPow += pA;
      }
      const double invN = 1.0 / static_cast<double>(n);
      const double meanB = magSumBefore * invN;
      const double meanA = magSumAfter * invN;
      lastMetrics_.analogEnvelopeVarianceBefore = std::max(0.0, mag2SumBefore * invN - meanB * meanB);
      lastMetrics_.analogEnvelopeVarianceAfter = std::max(0.0, mag2SumAfter * invN - meanA * meanA);

      const double outRms = std::sqrt(outPow * invN);
      if (!(outRms > 0.0) || !std::isfinite(outRms))
      {
        ecaRefOut = refIn;
        cafRefOut = refIn;
        return lastMetrics_;
      }
      const double finalScale = inputRms / outRms;
      cafRefOut.resize(n);
      for (std::size_t i = 0u; i < n; ++i)
        cafRefOut[i] = blah2::math::cscale(y[i], finalScale);
      ecaRefOut = config_.remodulateReferenceForEca ? cafRefOut : refIn;
      lastMetrics_.applied = true;
      return lastMetrics_;
    }

    const uint32_t L = config_.blockFftSize;
    ensurePlans(L);

    // 2. Complementary zero-phase crossover H_a[k] + H_hd[k] == 1.0.
    const double dfHz = fs / static_cast<double>(L);
    const double fStop = std::min(config_.analogStopbandHz, 0.48 * fs);
    const double fPass = std::min(config_.analogPassbandHz, std::max(1000.0, fStop - 5000.0));
    const double transWidth = std::max(1.0, fStop - fPass);

    std::vector<double> hAnalog(L, 0.0);
    std::vector<double> hHd(L, 0.0);
    for (uint32_t k = 0u; k < L; ++k)
    {
      const double fAbs = std::abs(signedFreqHz(k, L, dfHz));
      double ha = 0.0;
      if (fAbs <= fPass)
        ha = 1.0;
      else if (fAbs >= fStop)
        ha = 0.0;
      else
        ha = 0.5 * (1.0 + std::cos(kPi * (fAbs - fPass) / transWidth));
      hAnalog[k] = ha;
      hHd[k] = 1.0 - ha;
    }

    // 3. Optional Hann-windowed Welch PSD & 6-subband NRSC-5 HD Radio filter design.
    //    Require fs >= 400 kHz so NRSC-5 PM sidebands (±129.4..198.4 kHz) and a quiet
    //    guard region exist without overlapping active PX1/PX2 partitions.
    const bool hdPossible = config_.hdEnabled && (fs >= 400000.0) && (fs > 2.0 * fStop) && (L >= 256u);
    std::vector<double> wHd(L, 0.0);
    bool hdAnyActive = false;

    if (hdPossible)
    {
      std::vector<double> hann(L, 0.0);
      double hannPowSum = 0.0;
      for (uint32_t m = 0u; m < L; ++m)
      {
        const double w = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(m) / static_cast<double>(L)));
        hann[m] = w;
        hannPowSum += w * w;
      }

      const std::size_t hop = L / 2u;
      std::vector<double> avgPsd(L, 0.0);
      std::size_t blockCount = 0u;
      if (n >= L)
      {
        for (std::size_t start = 0u; start + L <= n; start += hop)
        {
          for (uint32_t m = 0u; m < L; ++m)
            fftBuf_[m] = blah2::math::cscale(u[start + m], hann[m]);
          fftw_execute(fwdPlan_);
          for (uint32_t k = 0u; k < L; ++k)
            avgPsd[k] += std::norm(fftBuf_[k]);
          ++blockCount;
        }
      }
      else
      {
        std::fill(fftBuf_.begin(), fftBuf_.end(), Complex{0.0, 0.0});
        for (std::size_t m = 0u; m < n; ++m)
          fftBuf_[m] = blah2::math::cscale(u[m], hann[m]);
        fftw_execute(fwdPlan_);
        for (uint32_t k = 0u; k < L; ++k)
          avgPsd[k] = std::norm(fftBuf_[k]);
        blockCount = 1u;
      }

      const double psdNorm = 1.0 / (static_cast<double>(blockCount) * std::max(hannPowSum, 1e-30));
      for (uint32_t k = 0u; k < L; ++k)
        avgPsd[k] *= psdNorm;

      // Noise floor N_0 from quiet guard regions (gap [100,128] kHz p10 + outer [201, min(0.47*fs,240)] kHz p15).
      std::vector<double> gapVals;
      std::vector<double> hiVals;
      const double hiMaxHz = std::min(0.47 * fs, 240000.0);
      const bool useHiGuard = (fs >= 420000.0) && (hiMaxHz > 201000.0);
      double analogPsdSum = 0.0;
      uint32_t analogBins = 0u;

      for (uint32_t k = 0u; k < L; ++k)
      {
        const double fAbs = std::abs(signedFreqHz(k, L, dfHz));
        if (fAbs <= fPass)
        {
          analogPsdSum += avgPsd[k];
          ++analogBins;
        }
        if (fAbs >= 100000.0 && fAbs <= 128000.0)
          gapVals.push_back(avgPsd[k]);
        if (useHiGuard && fAbs >= 201000.0 && fAbs <= hiMaxHz)
          hiVals.push_back(avgPsd[k]);
      }

      const double analogMeanPsd = (analogBins > 0u) ? (analogPsdSum / static_cast<double>(analogBins)) : 1.0;
      double n0 = 1e30;
      bool hasN0 = false;
      if (gapVals.size() >= 8u)
      {
        n0 = std::min(n0, percentile(gapVals, 0.10));
        hasN0 = true;
      }
      if (hiVals.size() >= 8u)
      {
        n0 = std::min(n0, percentile(hiVals, 0.15));
        hasN0 = true;
      }
      if (!hasN0 || !std::isfinite(n0)) n0 = 1e-12;
      n0 = std::max(n0, 1e-12);
      lastMetrics_.noiseFloorPsd = n0;

      // 6 independent NRSC-5 sub-bands: L_PX2, L_PX1, L_PM, U_PX2, U_PX1, U_PM
      // (cleanly resolves MP1, MP2 [PX1 only], MP3 [PX1+PX2], and asymmetric power without flickering).
      // Clamp ALL upper edges strictly to 0.47 * fs so no sub-band ever reaches Nyquist.
      const double fEdgeMax = 0.47 * fs;
      const double fPx2Max = std::min(kNrsc5Px2MaxHz, fEdgeMax);
      const double fPx1Max = std::min(kNrsc5Px1MaxHz, fEdgeMax);
      const double fHdMax = std::min(kNrsc5PmMaxHz, fEdgeMax);
      const std::array<std::pair<double, double>, kNumHdSubbands> subbandFreqs{{
        {-fPx2Max, -kNrsc5Px2MinHz},
        {-fPx1Max, -kNrsc5Px1MinHz},
        {-fHdMax, -kNrsc5PmMinHz},
        {kNrsc5Px2MinHz, fPx2Max},
        {kNrsc5Px1MinHz, fPx1Max},
        {kNrsc5PmMinHz, fHdMax}
      }};

      const uint32_t halfL = L / 2u;
      const double maxBoostLin = std::pow(10.0, config_.maxHdBoostDb / 20.0);
      const double peakReg = std::max(1e-6, config_.hdPeakRegularization);

      std::vector<double> gRawShift(L, 0.0);
      std::vector<double> wPeak(L, 1.0);
      std::vector<double> scratchWin;

      for (uint32_t sb = 0u; sb < kNumHdSubbands; ++sb)
      {
        const double fLo = subbandFreqs[sb].first;
        const double fHi = subbandFreqs[sb].second;
        if (fHi <= fLo) continue;

        uint32_t sLo = L, sHi = 0u, count = 0u;
        double sumP = 0.0;
        double sumLogP = 0.0;
        for (uint32_t s = 0u; s < L; ++s)
        {
          const uint32_t k = (s + halfL) % L;
          const double fk = signedFreqHz(k, L, dfHz);
          if (fk >= fLo && fk <= fHi)
          {
            if (s < sLo) sLo = s;
            if (s > sHi) sHi = s;
            const double pk = std::max(avgPsd[k], 0.0);
            sumP += pk;
            sumLogP += std::log(std::max(pk, 1e-12));
            ++count;
          }
        }
        if (count < 16u) continue;

        const double meanP = sumP / static_cast<double>(count);
        const double sigP = std::max(meanP - n0, 0.0);
        const double snrDb = 10.0 * std::log10(std::max(sigP / n0, 1e-12));
        const double flatness = std::exp(sumLogP / static_cast<double>(count)) / std::max(meanP, 1e-12);
        lastMetrics_.subbandSnrDb[sb] = snrDb;
        lastMetrics_.subbandFlatness[sb] = flatness;

        if (snrDb >= config_.hdMinSnrDb && flatness >= config_.hdFlatnessMin)
        {
          const double wiener = sigP / std::max(meanP, 1e-12);
          const double gRaw = std::sqrt(std::max(analogMeanPsd, 1e-12) / std::max(meanP, 1e-12)) * wiener;
          const double gCap = std::clamp(gRaw, 1.0, maxBoostLin);
          lastMetrics_.activeSubbandMask |= static_cast<uint8_t>(1u << sb);
          lastMetrics_.subbandGainLinear[sb] = gCap;
          hdAnyActive = true;

          for (uint32_t s = sLo; s <= sHi; ++s)
            gRawShift[s] = gCap;

          // Strictly sub-band-clamped local-median peak attenuator (<= 1.0).
          uint32_t medWin = static_cast<uint32_t>(std::llround(config_.hdLocalMedianBandwidthHz / dfHz));
          const uint32_t maxWin = std::max<uint32_t>(7u, (sHi - sLo + 1u) / 2u);
          medWin = std::clamp<uint32_t>(medWin, 7u, maxWin);
          if ((medWin & 1u) == 0u) ++medWin;
          const uint32_t halfWin = medWin / 2u;
          const double peakEps = 1e-12 * std::max(meanP, 1e-30);

          scratchWin.resize(medWin);
          for (uint32_t s = sLo; s <= sHi; ++s)
          {
            for (uint32_t w = 0u; w < medWin; ++w)
            {
              const int64_t idx = std::clamp<int64_t>(
                static_cast<int64_t>(s) + static_cast<int64_t>(w) - static_cast<int64_t>(halfWin),
                static_cast<int64_t>(sLo), static_cast<int64_t>(sHi));
              const uint32_t kWin = (static_cast<uint32_t>(idx) + halfL) % L;
              scratchWin[w] = avgPsd[kWin];
            }
            auto mid = scratchWin.begin() + static_cast<std::ptrdiff_t>(halfWin);
            std::nth_element(scratchWin.begin(), mid, scratchWin.end());
            const double pm = *mid;
            const uint32_t k = (s + halfL) % L;
            const double p = avgPsd[k];
            const double ratio = ((1.0 + peakReg) * pm + peakEps) / (p + peakReg * pm + peakEps);
            wPeak[k] = std::clamp(ratio, 0.0, 1.0);
          }
        }
      }

      if (hdAnyActive)
      {
        // Smooth sub-band gain transitions with >= 4 kHz Hann kernel so impulse fits well inside margin = L/4.
        uint32_t smoothBins = static_cast<uint32_t>(std::llround(4000.0 / dfHz));
        smoothBins = std::clamp<uint32_t>(smoothBins, 3u, std::max<uint32_t>(3u, L / 16u));
        if ((smoothBins & 1u) == 0u) ++smoothBins;
        const int64_t sHalf = static_cast<int64_t>(smoothBins / 2u);
        std::vector<double> sKern(smoothBins, 0.0);
        double sSum = 0.0;
        for (uint32_t j = 0u; j < smoothBins; ++j)
        {
          const double v = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(j + 1u) /
                                                  static_cast<double>(smoothBins + 1u)));
          sKern[j] = v;
          sSum += v;
        }
        for (double& v : sKern) v /= sSum;

        for (uint32_t s = 0u; s < L; ++s)
        {
          double acc = 0.0;
          for (uint32_t j = 0u; j < smoothBins; ++j)
          {
            const int64_t idx = std::clamp<int64_t>(
              static_cast<int64_t>(s) + static_cast<int64_t>(j) - sHalf,
              0, static_cast<int64_t>(L) - 1);
            acc += sKern[j] * gRawShift[static_cast<std::size_t>(idx)];
          }
          const uint32_t k = (s + halfL) % L;
          wHd[k] = hHd[k] * acc * wPeak[k];
        }
      }
    }

    // 4. Pass 1: Shared forward FFT centered 50% overlap-save split of normalized u[n].
    std::vector<Complex> uAnalog(n, Complex{0.0, 0.0});
    std::vector<Complex> yHd;
    std::vector<Complex> xHdEca;
    if (hdAnyActive) yHd.assign(n, Complex{0.0, 0.0});
    if (config_.remodulateReferenceForEca) xHdEca.assign(n, Complex{0.0, 0.0});

    const std::size_t hop = L / 2u;
    const std::size_t margin = L / 4u;
    const double invL = 1.0 / static_cast<double>(L);
    std::vector<Complex> tileSpec(L);

    for (std::size_t outStart = 0u; outStart < n; outStart += hop)
    {
      const int64_t blockStart = static_cast<int64_t>(outStart) - static_cast<int64_t>(margin);
      for (std::size_t m = 0u; m < L; ++m)
      {
        const int64_t idx = blockStart + static_cast<int64_t>(m);
        fftBuf_[m] = (idx >= 0 && static_cast<std::size_t>(idx) < n)
          ? u[static_cast<std::size_t>(idx)]
          : Complex{0.0, 0.0};
      }
      fftw_execute(fwdPlan_);
      std::copy(fftBuf_.begin(), fftBuf_.end(), tileSpec.begin());

      const std::size_t validCount = std::min(hop, n - outStart);

      // Analog core branch
      for (std::size_t k = 0u; k < L; ++k)
        fftBuf_[k] = blah2::math::cscale(tileSpec[k], hAnalog[k] * invL);
      fftw_execute(invPlan_);
      for (std::size_t m = 0u; m < validCount; ++m)
        uAnalog[outStart + m] = fftBuf_[margin + m];

      // CAF HD sideband branch
      if (hdAnyActive)
      {
        for (std::size_t k = 0u; k < L; ++k)
          fftBuf_[k] = blah2::math::cscale(tileSpec[k], wHd[k] * invL);
        fftw_execute(invPlan_);
        for (std::size_t m = 0u; m < validCount; ++m)
          yHd[outStart + m] = fftBuf_[margin + m];
      }

      // Optional ECA unboosted linear HD passband branch
      if (config_.remodulateReferenceForEca)
      {
        for (std::size_t k = 0u; k < L; ++k)
          fftBuf_[k] = blah2::math::cscale(tileSpec[k], hHd[k] * invL);
        fftw_execute(invPlan_);
        for (std::size_t m = 0u; m < validCount; ++m)
          xHdEca[outStart + m] = fftBuf_[margin + m];
      }
    }

    // 5. Analog WBFM soft constant-envelope projection in place on uAnalog.
    double analogPowSum = 0.0;
    for (const auto& s : uAnalog) analogPowSum += std::norm(s);
    const double rmsA = std::sqrt(analogPowSum / static_cast<double>(n));
    lastMetrics_.analogRmsNormalized = rmsA;
    if (!(rmsA > 0.0) || !std::isfinite(rmsA))
    {
      ecaRefOut = refIn;
      cafRefOut = refIn;
      return lastMetrics_;
    }

    const double eps = config_.softFloorRatio * rmsA;
    const double eps2 = eps * eps;
    double magSumBefore = 0.0, mag2SumBefore = 0.0;
    double magSumAfter = 0.0, mag2SumAfter = 0.0;
    for (std::size_t i = 0u; i < n; ++i)
    {
      const double p2 = std::norm(uAnalog[i]);
      const double magB = std::sqrt(p2);
      magSumBefore += magB;
      mag2SumBefore += p2;
      const double scale = rmsA / std::sqrt(p2 + eps2);
      uAnalog[i] = blah2::math::cscale(uAnalog[i], scale);
      const double pA = std::norm(uAnalog[i]);
      magSumAfter += std::sqrt(pA);
      mag2SumAfter += pA;
    }
    const double invN = 1.0 / static_cast<double>(n);
    const double meanB = magSumBefore * invN;
    const double meanA = magSumAfter * invN;
    lastMetrics_.analogEnvelopeVarianceBefore = std::max(0.0, mag2SumBefore * invN - meanB * meanB);
    lastMetrics_.analogEnvelopeVarianceAfter = std::max(0.0, mag2SumAfter * invN - meanA * meanA);

    // 6. Pass 2: Mandatory zero-phase re-filtering of limited analog core by H_a[k]
    //    to strip limiter harmonics above ±analogStopbandHz before summing HD sidebands.
    std::vector<Complex> yFmLp(n, Complex{0.0, 0.0});
    for (std::size_t outStart = 0u; outStart < n; outStart += hop)
    {
      const int64_t blockStart = static_cast<int64_t>(outStart) - static_cast<int64_t>(margin);
      for (std::size_t m = 0u; m < L; ++m)
      {
        const int64_t idx = blockStart + static_cast<int64_t>(m);
        fftBuf_[m] = (idx >= 0 && static_cast<std::size_t>(idx) < n)
          ? uAnalog[static_cast<std::size_t>(idx)]
          : Complex{0.0, 0.0};
      }
      fftw_execute(fwdPlan_);
      for (std::size_t k = 0u; k < L; ++k)
        fftBuf_[k] = blah2::math::cscale(fftBuf_[k], hAnalog[k] * invL);
      fftw_execute(invPlan_);

      const std::size_t validCount = std::min(hop, n - outStart);
      for (std::size_t m = 0u; m < validCount; ++m)
        yFmLp[outStart + m] = fftBuf_[margin + m];
    }

    // 7. Recombine + restore exact input RMS energy (fail closed on zero/non-finite).
    cafRefOut.resize(n);
    double cafPowSum = 0.0;
    for (std::size_t i = 0u; i < n; ++i)
    {
      const Complex v = hdAnyActive ? (yFmLp[i] + yHd[i]) : yFmLp[i];
      cafRefOut[i] = v;
      cafPowSum += std::norm(v);
    }
    const double cafRms = std::sqrt(cafPowSum * invN);
    if (!(cafRms > 0.0) || !std::isfinite(cafRms))
    {
      ecaRefOut = refIn;
      cafRefOut = refIn;
      return lastMetrics_;
    }
    const double cafScale = inputRms / cafRms;
    for (auto& s : cafRefOut)
      s = blah2::math::cscale(s, cafScale);

    if (config_.remodulateReferenceForEca)
    {
      ecaRefOut.resize(n);
      double ecaPowSum = 0.0;
      for (std::size_t i = 0u; i < n; ++i)
      {
        const Complex v = yFmLp[i] + xHdEca[i];
        ecaRefOut[i] = v;
        ecaPowSum += std::norm(v);
      }
      const double ecaRms = std::sqrt(ecaPowSum * invN);
      if (!(ecaRms > 0.0) || !std::isfinite(ecaRms))
      {
        ecaRefOut = refIn;
      }
      else
      {
        const double ecaScale = inputRms / ecaRms;
        for (auto& s : ecaRefOut)
          s = blah2::math::cscale(s, ecaScale);
      }
    }
    else
    {
      ecaRefOut = refIn;
    }

    lastMetrics_.applied = true;
    return lastMetrics_;
  }

private:
  static constexpr double kPi = 3.141592653589793238462643383279502884;

  static double signedFreqHz(uint32_t k, uint32_t L, double dfHz) noexcept
  {
    // Standard monotonic fftshift convention: k in [0, L/2-1] -> [0, +fs/2), k = L/2 -> -fs/2.
    const double signedBin = (k < L / 2u) ? static_cast<double>(k)
                                          : (static_cast<double>(k) - static_cast<double>(L));
    return signedBin * dfHz;
  }

  static double percentile(std::vector<double>& vals, double frac) noexcept
  {
    if (vals.empty()) return 0.0;
    const std::size_t idx = std::min(
      vals.size() - 1u,
      static_cast<std::size_t>(std::floor(frac * static_cast<double>(vals.size() - 1u))));
    auto it = vals.begin() + static_cast<std::ptrdiff_t>(idx);
    std::nth_element(vals.begin(), it, vals.end());
    return *it;
  }

  static void validateConfig(const Config& cfg)
  {
    if (cfg.sampleRateHz == 0u)
      throw std::invalid_argument("FmHdReferenceConditioner sampleRateHz must be positive");
    if (cfg.blockFftSize < 64u || (cfg.blockFftSize & (cfg.blockFftSize - 1u)) != 0u)
      throw std::invalid_argument("FmHdReferenceConditioner blockFftSize must be a power of 2 >= 64");
    if (!std::isfinite(cfg.analogPassbandHz) || cfg.analogPassbandHz <= 0.0)
      throw std::invalid_argument("FmHdReferenceConditioner analogPassbandHz must be positive");
    if (!std::isfinite(cfg.analogStopbandHz) || cfg.analogStopbandHz <= cfg.analogPassbandHz)
      throw std::invalid_argument("FmHdReferenceConditioner analogStopbandHz must exceed analogPassbandHz");
    if (!std::isfinite(cfg.softFloorRatio) || cfg.softFloorRatio < 0.001 || cfg.softFloorRatio > 0.5)
      throw std::invalid_argument("FmHdReferenceConditioner softFloorRatio must be in [0.001, 0.5]");
    if (!std::isfinite(cfg.maxHdBoostDb) || cfg.maxHdBoostDb < 0.0 || cfg.maxHdBoostDb > 12.0)
      throw std::invalid_argument("FmHdReferenceConditioner maxHdBoostDb must be in [0, 12]");
    if (!std::isfinite(cfg.hdMinSnrDb) || cfg.hdMinSnrDb < 0.0 || cfg.hdMinSnrDb > 40.0)
      throw std::invalid_argument("FmHdReferenceConditioner hdMinSnrDb must be in [0, 40]");
    if (!std::isfinite(cfg.hdFlatnessMin) || cfg.hdFlatnessMin < 0.0 || cfg.hdFlatnessMin > 1.0)
      throw std::invalid_argument("FmHdReferenceConditioner hdFlatnessMin must be in [0, 1]");
    if (!std::isfinite(cfg.hdLocalMedianBandwidthHz) || cfg.hdLocalMedianBandwidthHz <= 0.0)
      throw std::invalid_argument("FmHdReferenceConditioner hdLocalMedianBandwidthHz must be positive");
    if (!std::isfinite(cfg.hdPeakRegularization) || cfg.hdPeakRegularization < 0.0)
      throw std::invalid_argument("FmHdReferenceConditioner hdPeakRegularization must be non-negative");
  }

  void ensurePlans(uint32_t fftSize)
  {
    if (plannedSize_ == fftSize && fwdPlan_ && invPlan_) return;
    destroyPlans();
    fftBuf_.assign(fftSize, Complex{0.0, 0.0});
    std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
    const int savedThreads = blah2::fftw_planner_threads();
    blah2::set_fftw_planner_threads(1);
    fwdPlan_ = fftw_plan_dft_1d(static_cast<int>(fftSize),
      reinterpret_cast<fftw_complex*>(fftBuf_.data()),
      reinterpret_cast<fftw_complex*>(fftBuf_.data()),
      FFTW_FORWARD, FFTW_ESTIMATE);
    invPlan_ = fftw_plan_dft_1d(static_cast<int>(fftSize),
      reinterpret_cast<fftw_complex*>(fftBuf_.data()),
      reinterpret_cast<fftw_complex*>(fftBuf_.data()),
      FFTW_BACKWARD, FFTW_ESTIMATE);
    blah2::set_fftw_planner_threads(savedThreads);
    if (!fwdPlan_ || !invPlan_)
    {
      if (fwdPlan_) { fftw_destroy_plan(fwdPlan_); fwdPlan_ = nullptr; }
      if (invPlan_) { fftw_destroy_plan(invPlan_); invPlan_ = nullptr; }
      throw std::runtime_error("FmHdReferenceConditioner failed to create FFTW plans");
    }
    plannedSize_ = fftSize;
  }

  void destroyPlans() noexcept
  {
    if (!fwdPlan_ && !invPlan_) return;
    std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
    if (fwdPlan_) { fftw_destroy_plan(fwdPlan_); fwdPlan_ = nullptr; }
    if (invPlan_) { fftw_destroy_plan(invPlan_); invPlan_ = nullptr; }
    plannedSize_ = 0u;
  }

  Config config_{};
  Metrics lastMetrics_{};
  uint32_t plannedSize_ = 0u;
  std::vector<Complex> fftBuf_;
  fftw_plan fwdPlan_ = nullptr;
  fftw_plan invPlan_ = nullptr;
};

} // namespace blah2::conditioning

#endif // FM_HD_REFERENCE_CONDITIONER_H
