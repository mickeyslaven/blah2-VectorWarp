#ifndef OFDM_REFERENCE_CONDITIONER_H
#define OFDM_REFERENCE_CONDITIONER_H

#include "process/utility/ComplexMath.h"
#include "process/utility/FftwThreads.h"

#include <fftw3.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace blah2::conditioning
{

// ATSC 3.0 / OFDM Reference Channel Conditioner.
//
// Produces two distinct conditioned reference streams from a raw received
// OFDM reference channel:
//   1. `ecaRefOut` — Raw passthrough by default (`equalizeReferenceForEca=false`),
//      which is optimal for linear Wiener-Hopf / Sliding-ECA when reference and
//      surveillance share the same channelizer bandwidth. When explicitly enabled,
//      applies a full-bandwidth, strictly causal minimum-phase multipath inverse
//      over discrete multipath quefrencies `[minMultipathDelayBins, maxMultipathDelayBins]`
//      with ZERO band-edge chopping so clutter cancellation (CCR) is preserved.
//   2. `cafRefOut` — Non-amplifying / gain-capped spectral conditioning for CAF:
//      (a) Local-median peak attenuation removes boosted scattered/continual pilots
//          without boosting broadband multipath fades or inverting channel nulls
//          (preventing CAF noise-floor inflation and moving-target SNR loss), and
//      (b) Optional gain-capped (`<= maxSpectralBoostDb`) minimum-phase equalization
//          suppresses discrete reference multipath ghosts (`q in [minQ, maxQ]`)
//          while preserving the full channelizer bandwidth.
class OfdmReferenceConditioner
{
public:
  using Complex = std::complex<double>;

  struct Config
  {
    uint32_t sampleRateHz = 6144000u;
    double occupiedBandwidthHz = 5500000.0;
    uint32_t blockFftSize = 8192u;
    double reciprocalRegularization = 0.05;
    bool equalizeReferenceForEca = false;
    double ecaDeconvRegularization = 0.10;
    uint32_t minMultipathDelayBins = 6u;
    uint32_t maxMultipathDelayBins = 64u;
    double maxSpectralBoostDb = 1.0;
    double localMedianBandwidthHz = 25000.0;
  };

  struct Metrics
  {
    bool applied = false;
    double inputPeakToMeanPsdDb = 0.0;
    double outputPeakToMeanPsdDb = 0.0;
    double pilotRidgeSuppressionDb = 0.0;
    double estimatedMultipathSuppDb = 0.0;
  };

  OfdmReferenceConditioner() = default;

  explicit OfdmReferenceConditioner(Config cfg) : config_(cfg)
  {
    validateConfig(config_);
  }

  ~OfdmReferenceConditioner() { destroyPlans(); }

  OfdmReferenceConditioner(const OfdmReferenceConditioner&) = delete;
  OfdmReferenceConditioner& operator=(const OfdmReferenceConditioner&) = delete;

  OfdmReferenceConditioner(OfdmReferenceConditioner&& other) noexcept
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

  OfdmReferenceConditioner& operator=(OfdmReferenceConditioner&& other) noexcept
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
    validateConfig(config_);
    lastMetrics_ = Metrics{};

    const std::size_t n = refIn.size();
    if (n == 0u)
    {
      ecaRefOut.clear();
      cafRefOut.clear();
      return lastMetrics_;
    }

    double inputPowerSum = 0.0;
    for (const auto& s : refIn)
      inputPowerSum += std::norm(s);
    const double inputRms = std::sqrt(inputPowerSum / static_cast<double>(n));
    if (!(inputRms > 0.0) || !std::isfinite(inputRms))
    {
      ecaRefOut = refIn;
      cafRefOut = refIn;
      return lastMetrics_;
    }

    const uint32_t L = config_.blockFftSize;
    ensurePlans(L);

    // 1. Build passband interior mask used solely for cepstral multipath
    //    estimation and PSD diagnostics (never used to band-chop wEca or wCaf).
    const double fs = static_cast<double>(config_.sampleRateHz);
    const double halfBw = 0.5 * std::min(config_.occupiedBandwidthHz, fs);

    std::vector<uint8_t> inBand(L, 0u);
    std::size_t inBandCount = 0u;
    for (uint32_t k = 0u; k < L; ++k)
    {
      const double signedBin = (k <= L / 2u)
        ? static_cast<double>(k)
        : static_cast<double>(k) - static_cast<double>(L);
      const double freqHz = std::abs(signedBin) * (fs / static_cast<double>(L));
      if (freqHz <= halfBw)
      {
        inBand[k] = 1u;
        ++inBandCount;
      }
    }

    if (inBandCount == 0u)
    {
      ecaRefOut = refIn;
      cafRefOut = refIn;
      return lastMetrics_;
    }

    // 2. Estimate time-averaged reference PSD across 50%-overlapping unwindowed
    //    blocks of length L (exact bin resolution matching ATSC 3.0 8K/16K/32K
    //    subcarriers without mainlobe smearing of scattered pilots).
    const std::size_t hop = L / 2u;
    std::vector<double> avgPsd(L, 0.0);
    std::size_t psdBlocks = 0u;
    if (n >= L)
    {
      for (std::size_t start = 0u; start + L <= n; start += hop)
      {
        std::copy_n(refIn.begin() + static_cast<std::ptrdiff_t>(start), L, fftBuf_.begin());
        fftw_execute(fwdPlan_);
        for (uint32_t k = 0u; k < L; ++k)
          avgPsd[k] += std::norm(fftBuf_[k]);
        ++psdBlocks;
      }
    }
    else
    {
      std::copy(refIn.begin(), refIn.end(), fftBuf_.begin());
      std::fill(fftBuf_.begin() + static_cast<std::ptrdiff_t>(n), fftBuf_.end(), Complex{0.0, 0.0});
      fftw_execute(fwdPlan_);
      for (uint32_t k = 0u; k < L; ++k)
        avgPsd[k] = std::norm(fftBuf_[k]);
      psdBlocks = 1u;
    }

    const double invPsdBlocks = 1.0 / static_cast<double>(psdBlocks);
    double sumInBandPsd = 0.0;
    double maxInBandPsd = 0.0;
    for (uint32_t k = 0u; k < L; ++k)
    {
      avgPsd[k] *= invPsdBlocks;
      if (inBand[k])
      {
        sumInBandPsd += avgPsd[k];
        if (avgPsd[k] > maxInBandPsd) maxInBandPsd = avgPsd[k];
      }
    }
    const double meanInBandPsd = sumInBandPsd / static_cast<double>(inBandCount);
    if (!(meanInBandPsd > 0.0) || !std::isfinite(meanInBandPsd))
    {
      ecaRefOut = refIn;
      cafRefOut = refIn;
      return lastMetrics_;
    }

    lastMetrics_.inputPeakToMeanPsdDb =
      10.0 * std::log10(std::max(maxInBandPsd / meanInBandPsd, 1e-30));

    // 3. Compute smooth local-median PSD P_med(f) in baseband frequency order
    //    and non-amplifying peak-attenuation gain W_peak(f) <= 1.0.
    //    This suppresses boosted scattered/continual pilots without ever
    //    boosting broadband multipath fades or inverting channel nulls.
    const double dfHz = fs / static_cast<double>(L);
    uint32_t medWin = static_cast<uint32_t>(std::llround(config_.localMedianBandwidthHz / dfHz));
    medWin = std::clamp<uint32_t>(medWin, 11u, std::max<uint32_t>(11u, L / 8u));
    if ((medWin & 1u) == 0u) ++medWin;
    const uint32_t halfWin = medWin / 2u;
    const uint32_t halfL = L / 2u;

    std::vector<double> shiftedPsd(L, 0.0);
    for (uint32_t s = 0u; s < L; ++s)
      shiftedPsd[s] = avgPsd[(s + halfL) % L];

    std::vector<double> localMedPsd(L, 0.0);
    std::vector<double> winScratch(medWin, 0.0);
    for (uint32_t s = 0u; s < L; ++s)
    {
      for (uint32_t w = 0u; w < medWin; ++w)
      {
        const int64_t idx = static_cast<int64_t>(s) + static_cast<int64_t>(w) - static_cast<int64_t>(halfWin);
        const uint32_t clamped = static_cast<uint32_t>(std::clamp<int64_t>(idx, 0, static_cast<int64_t>(L - 1u)));
        winScratch[w] = shiftedPsd[clamped];
      }
      auto midIt = winScratch.begin() + static_cast<std::ptrdiff_t>(halfWin);
      std::nth_element(winScratch.begin(), midIt, winScratch.end());
      localMedPsd[(s + halfL) % L] = *midIt;
    }

    const double lambdaEca = std::max(0.0, config_.ecaDeconvRegularization);
    const double lambdaCaf = std::max(1e-6, config_.reciprocalRegularization);
    const double peakEps = 1e-12 * meanInBandPsd;
    std::vector<double> peakAtten(L, 1.0);
    for (uint32_t k = 0u; k < L; ++k)
    {
      const double pm = localMedPsd[k];
      const double p = avgPsd[k];
      const double ratio = ((1.0 + lambdaCaf) * pm + peakEps) / (p + lambdaCaf * pm + peakEps);
      peakAtten[k] = std::min(1.0, std::max(0.0, ratio));
    }

    // 4. Band-limited cepstral liftering on pilot-free localMedPsd to isolate
    //    stationary discrete reference multipath H_mp(f) over quefrencies
    //    [minMultipathDelayBins, maxMultipathDelayBins].
    //    Gerchberg-Papoulis iterations keep all low quefrencies [0..maxQ] so
    //    broadband channel/antenna tilt (q < minQ) and out-of-band rolloff
    //    never leak into discrete multipath taps (q in [minQ..maxQ]).
    const uint32_t maxQ = std::min<uint32_t>(config_.maxMultipathDelayBins, (L / 2u) - 1u);
    const uint32_t minQ = std::max<uint32_t>(1u, config_.minMultipathDelayBins);
    const bool hasDiscreteMpBand = (maxQ >= minQ);

    std::vector<Complex> hMp(L, Complex{1.0, 0.0});
    std::vector<Complex> wEca(L, Complex{1.0, 0.0});
    std::vector<Complex> wMpCaf(L, Complex{1.0, 0.0});
    const double maxBoostLinear = std::pow(10.0, config_.maxSpectralBoostDb / 20.0);

    if (hasDiscreteMpBand)
    {
      double sumMedInBand = 0.0;
      for (uint32_t k = 0u; k < L; ++k)
        if (inBand[k]) sumMedInBand += localMedPsd[k];
      const double meanMedInBand = std::max(sumMedInBand / static_cast<double>(inBandCount), 1e-30);
      const double psdFloor = 1e-4 * meanMedInBand;

      std::vector<double> measuredLogMag(L, 0.0);
      for (uint32_t k = 0u; k < L; ++k)
      {
        if (inBand[k])
          measuredLogMag[k] = 0.5 * std::log((localMedPsd[k] + psdFloor) / meanMedInBand);
      }

      std::vector<Complex> logMagWork(L, Complex{0.0, 0.0});
      for (uint32_t k = 0u; k < L; ++k)
        logMagWork[k] = Complex{inBand[k] ? measuredLogMag[k] : 0.0, 0.0};

      const double invL = 1.0 / static_cast<double>(L);
      std::vector<Complex> cepstrum(L, Complex{0.0, 0.0});
      constexpr int kGpIterations = 6;
      for (int iter = 0; iter < kGpIterations; ++iter)
      {
        std::copy(logMagWork.begin(), logMagWork.end(), fftBuf_.begin());
        fftw_execute(invPlan_);
        for (uint32_t q = 0u; q < L; ++q)
        {
          const bool keep = (q <= maxQ) || (q >= L - maxQ);
          cepstrum[q] = keep ? blah2::math::cscale(fftBuf_[q], invL) : Complex{0.0, 0.0};
        }
        if (iter + 1 < kGpIterations)
        {
          std::copy(cepstrum.begin(), cepstrum.end(), fftBuf_.begin());
          fftw_execute(fwdPlan_);
          for (uint32_t k = 0u; k < L; ++k)
          {
            if (inBand[k])
              logMagWork[k] = Complex{measuredLogMag[k], 0.0};
            else
              logMagWork[k] = Complex{fftBuf_[k].real(), 0.0};
          }
        }
      }

      // Causal minimum-phase complex cepstrum restricted to discrete multipath
      // delays q in [minQ, maxQ] -> Z_mp[k] = FFT(c_mp)[k].
      std::fill(fftBuf_.begin(), fftBuf_.end(), Complex{0.0, 0.0});
      for (uint32_t q = minQ; q <= maxQ; ++q)
        fftBuf_[q] = blah2::math::cscale(cepstrum[q], 2.0);
      fftw_execute(fwdPlan_);

      // Strictly causal minimum-phase full-bandwidth ECA inverse:
      //   W_eca[k] = exp(-alpha * Z_mp[k]), alpha = 1 / (1 + lambdaEca)
      // Zero band-chopping and zero negative-lag energy -> preserves Wiener-Hopf CCR.
      const double ecaAlpha = 1.0 / (1.0 + lambdaEca);
      std::vector<double> inBandHMags;
      inBandHMags.reserve(inBandCount);
      for (uint32_t k = 0u; k < L; ++k)
      {
        const double zRe = std::clamp(fftBuf_[k].real(), -6.0, 6.0);
        const double zIm = fftBuf_[k].imag();
        hMp[k] = std::polar(std::exp(zRe), zIm);
        if (inBand[k]) inBandHMags.push_back(std::abs(hMp[k]));

        const double wRe = std::clamp(-ecaAlpha * zRe, -6.0, 6.0);
        wEca[k] = std::polar(std::exp(wRe), -ecaAlpha * zIm);
      }

      auto hMidIt = inBandHMags.begin() + static_cast<std::ptrdiff_t>(inBandHMags.size() / 2u);
      std::nth_element(inBandHMags.begin(), hMidIt, inBandHMags.end());
      const double medHMag = std::max(*hMidIt, 1e-12);
      const double invMedH = 1.0 / medHMag;
      for (uint32_t k = 0u; k < L; ++k)
        hMp[k] = blah2::math::cscale(hMp[k], invMedH);

      // Gain-capped minimum-phase multipath equalizer for CAF:
      //   |W_mp_caf[k]| <= maxBoostLinear everywhere (never amplifies deep fades).
      for (uint32_t k = 0u; k < L; ++k)
      {
        const double hMag = std::abs(hMp[k]);
        const double h2 = hMag * hMag;
        const double regGain = hMag / (h2 + lambdaCaf);
        const double cappedGain = std::min(maxBoostLinear, regGain);
        if (hMag > 1e-12)
          wMpCaf[k] = blah2::math::cscale(std::conj(hMp[k]), cappedGain / hMag);
        else
          wMpCaf[k] = Complex{0.0, 0.0};
      }
    }

    // 5. Combine gain-capped multipath equalizer and non-amplifying local peak
    //    attenuator across the full channelizer bandwidth (|W_caf[k]| <= maxBoostLinear).
    std::vector<Complex> wCaf(L, Complex{0.0, 0.0});
    std::vector<double> xPsd(L, 0.0);
    double sumXPsd = 0.0;
    double maxXPsd = 0.0;
    for (uint32_t k = 0u; k < L; ++k)
    {
      wCaf[k] = blah2::math::cscale(wMpCaf[k], peakAtten[k]);
      // Effective cross-spectrum magnitude between clean target X_tx and cafRefOut:
      //   |X_tx|^2 * |H_mp * W_mp_caf| * peakAtten = (avgPsd / |H_mp|) * |W_mp_caf| * peakAtten.
      const double hMag = std::max(std::abs(hMp[k]), 1e-12);
      xPsd[k] = (avgPsd[k] / hMag) * std::abs(wCaf[k]);
      if (inBand[k])
      {
        sumXPsd += xPsd[k];
        if (xPsd[k] > maxXPsd) maxXPsd = xPsd[k];
      }
    }

    const double meanXPsd = std::max(sumXPsd / static_cast<double>(inBandCount), 1e-30);
    lastMetrics_.outputPeakToMeanPsdDb =
      10.0 * std::log10(std::max(maxXPsd / meanXPsd, 1e-30));

    // 6. Estimate pilot-ridge suppression and multipath suppression metrics
    //    directly from the frequency-domain ACF/cross-correlation profiles.
    const auto& activeMpEq = config_.equalizeReferenceForEca ? wEca : wMpCaf;
    computeSuppressionMetrics(L, minQ, maxQ, inBand, avgPsd, localMedPsd, peakAtten, hMp, activeMpEq);

    // 7. Apply exact centered 50% overlap-save filtering for cafRefOut (and
    //    ecaRefOut when enabled), then normalize RMS energy to match refIn.
    applyOverlapSaveFilter(refIn, wCaf, cafRefOut);
    normalizeRms(cafRefOut, inputRms);

    if (config_.equalizeReferenceForEca)
    {
      applyOverlapSaveFilter(refIn, wEca, ecaRefOut);
      normalizeRms(ecaRefOut, inputRms);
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

  static void validateConfig(const Config& cfg)
  {
    if (cfg.sampleRateHz == 0u)
      throw std::invalid_argument("OfdmReferenceConditioner sampleRateHz must be positive");
    if (!std::isfinite(cfg.occupiedBandwidthHz) || cfg.occupiedBandwidthHz <= 0.0)
      throw std::invalid_argument("OfdmReferenceConditioner occupiedBandwidthHz must be positive");
    if (cfg.blockFftSize < 64u || (cfg.blockFftSize & (cfg.blockFftSize - 1u)) != 0u)
      throw std::invalid_argument("OfdmReferenceConditioner blockFftSize must be a power of 2 >= 64");
    if (!std::isfinite(cfg.reciprocalRegularization) || cfg.reciprocalRegularization < 0.0)
      throw std::invalid_argument("OfdmReferenceConditioner reciprocalRegularization must be non-negative");
    if (!std::isfinite(cfg.ecaDeconvRegularization) || cfg.ecaDeconvRegularization < 0.0)
      throw std::invalid_argument("OfdmReferenceConditioner ecaDeconvRegularization must be non-negative");
    if (!std::isfinite(cfg.maxSpectralBoostDb) || cfg.maxSpectralBoostDb < 0.0)
      throw std::invalid_argument("OfdmReferenceConditioner maxSpectralBoostDb must be non-negative");
    if (!std::isfinite(cfg.localMedianBandwidthHz) || cfg.localMedianBandwidthHz <= 0.0)
      throw std::invalid_argument("OfdmReferenceConditioner localMedianBandwidthHz must be positive");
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
      throw std::runtime_error("OfdmReferenceConditioner failed to create FFTW plans");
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

  void computeSuppressionMetrics(uint32_t L, uint32_t minQ, uint32_t maxQ,
                                 const std::vector<uint8_t>& inBand,
                                 const std::vector<double>& avgPsd,
                                 const std::vector<double>& localMedPsd,
                                 const std::vector<double>& peakAtten,
                                 const std::vector<Complex>& hMp,
                                 const std::vector<Complex>& wMp)
  {
    // Pilot-ridge suppression: isolate the high-quefrency pilot/comb fine
    // structure relative to the smooth local median envelope, applying a smooth
    // Hann window across the passband interior so rectangular band-edge sinc
    // sidelobes never contaminate the pilot-comb lag measurement.
    const uint32_t halfL = L / 2u;
    std::vector<uint32_t> activeShiftBins;
    activeShiftBins.reserve(L);
    for (uint32_t s = 0u; s < L; ++s)
    {
      const uint32_t k = (s + halfL) % L;
      if (inBand[k]) activeShiftBins.push_back(s);
    }

    if (activeShiftBins.size() >= 8u)
    {
      const uint32_t sMin = activeShiftBins.front();
      const uint32_t sMax = activeShiftBins.back();
      const double span = static_cast<double>(std::max<uint32_t>(1u, sMax - sMin));

      double meanMed = 0.0;
      for (uint32_t s : activeShiftBins)
        meanMed += localMedPsd[(s + halfL) % L];
      meanMed /= static_cast<double>(activeShiftBins.size());
      const double eps = 1e-12 * std::max(meanMed, 1e-30);

      std::fill(fftBuf_.begin(), fftBuf_.end(), Complex{0.0, 0.0});
      for (uint32_t s : activeShiftBins)
      {
        const uint32_t k = (s + halfL) % L;
        const double u = static_cast<double>(s - sMin) / span;
        const double win = 0.5 * (1.0 - std::cos(2.0 * kPi * u));
        fftBuf_[k] = Complex{win * (avgPsd[k] / (localMedPsd[k] + eps)), 0.0};
      }
      fftw_execute(invPlan_);
      const double acfIn0 = std::max(std::abs(fftBuf_[0]), 1e-30);
      double peakRidgeIn = 0.0;
      const uint32_t ridgeStart = std::min<uint32_t>(L / 2u, maxQ + 1u);
      for (uint32_t lag = ridgeStart; lag <= L / 2u; ++lag)
        peakRidgeIn = std::max(peakRidgeIn, std::abs(fftBuf_[lag]) / acfIn0);

      std::fill(fftBuf_.begin(), fftBuf_.end(), Complex{0.0, 0.0});
      for (uint32_t s : activeShiftBins)
      {
        const uint32_t k = (s + halfL) % L;
        const double u = static_cast<double>(s - sMin) / span;
        const double win = 0.5 * (1.0 - std::cos(2.0 * kPi * u));
        fftBuf_[k] = Complex{win * ((avgPsd[k] * peakAtten[k]) / (localMedPsd[k] + eps)), 0.0};
      }
      fftw_execute(invPlan_);
      const double acfOut0 = std::max(std::abs(fftBuf_[0]), 1e-30);
      double peakRidgeOut = 0.0;
      for (uint32_t lag = ridgeStart; lag <= L / 2u; ++lag)
        peakRidgeOut = std::max(peakRidgeOut, std::abs(fftBuf_[lag]) / acfOut0);

      if (peakRidgeIn > 1e-12)
      {
        lastMetrics_.pilotRidgeSuppressionDb =
          20.0 * std::log10(peakRidgeIn / std::max(peakRidgeOut, 1e-12));
      }
    }

    // Multipath suppression: compare peak non-zero multipath tap of H_mp
    // vs equalized H_mp * W_mp over lags [max(2, minQ), maxQ].
    const uint32_t mpLagStart = std::max<uint32_t>(2u, minQ);
    if (maxQ < mpLagStart) return;

    for (uint32_t k = 0u; k < L; ++k)
      fftBuf_[k] = hMp[k];
    fftw_execute(invPlan_);
    const double hIn0 = std::max(std::abs(fftBuf_[0]), 1e-30);
    double peakMpIn = 0.0;
    for (uint32_t lag = mpLagStart; lag <= maxQ; ++lag)
      peakMpIn = std::max(peakMpIn, std::abs(fftBuf_[lag]) / hIn0);

    for (uint32_t k = 0u; k < L; ++k)
      fftBuf_[k] = blah2::math::cmul(hMp[k], wMp[k]);
    fftw_execute(invPlan_);
    const double hOut0 = std::max(std::abs(fftBuf_[0]), 1e-30);
    double peakMpOut = 0.0;
    for (uint32_t lag = mpLagStart; lag <= maxQ; ++lag)
      peakMpOut = std::max(peakMpOut, std::abs(fftBuf_[lag]) / hOut0);

    if (peakMpIn > 1e-12)
    {
      lastMetrics_.estimatedMultipathSuppDb =
        20.0 * std::log10(peakMpIn / std::max(peakMpOut, 1e-12));
    }
  }

  // Centered 50% overlap-save linear filtering: for each output tile of length
  // L/2, transforms the surrounding L samples [outStart - L/4 .. outStart + 3L/4),
  // multiplies by filterFreq[k], IFFTs, and extracts the alias-free middle L/2.
  void applyOverlapSaveFilter(const std::vector<Complex>& in,
                              const std::vector<Complex>& filterFreq,
                              std::vector<Complex>& out)
  {
    const std::size_t n = in.size();
    out.assign(n, Complex{0.0, 0.0});

    const std::size_t L = config_.blockFftSize;
    const std::size_t hop = L / 2u;
    const std::size_t margin = L / 4u;
    const double invL = 1.0 / static_cast<double>(L);

    for (std::size_t outStart = 0u; outStart < n; outStart += hop)
    {
      const int64_t blockStart = static_cast<int64_t>(outStart) - static_cast<int64_t>(margin);
      for (std::size_t m = 0u; m < L; ++m)
      {
        const int64_t idx = blockStart + static_cast<int64_t>(m);
        fftBuf_[m] = (idx >= 0 && static_cast<std::size_t>(idx) < n)
          ? in[static_cast<std::size_t>(idx)]
          : Complex{0.0, 0.0};
      }

      fftw_execute(fwdPlan_);
      for (std::size_t k = 0u; k < L; ++k)
        fftBuf_[k] = blah2::math::cscale(blah2::math::cmul(fftBuf_[k], filterFreq[k]), invL);
      fftw_execute(invPlan_);

      const std::size_t validCount = std::min(hop, n - outStart);
      for (std::size_t m = 0u; m < validCount; ++m)
        out[outStart + m] = fftBuf_[margin + m];
    }
  }

  static void normalizeRms(std::vector<Complex>& signal, double targetRms) noexcept
  {
    if (signal.empty() || !(targetRms > 0.0)) return;
    double powerSum = 0.0;
    for (const auto& s : signal)
      powerSum += std::norm(s);
    const double currentRms = std::sqrt(powerSum / static_cast<double>(signal.size()));
    if (!(currentRms > 0.0) || !std::isfinite(currentRms)) return;
    const double scale = targetRms / currentRms;
    for (auto& s : signal)
      s = blah2::math::cscale(s, scale);
  }

  Config config_{};
  Metrics lastMetrics_{};
  uint32_t plannedSize_ = 0u;
  std::vector<Complex> fftBuf_;
  fftw_plan fwdPlan_ = nullptr;
  fftw_plan invPlan_ = nullptr;
};

} // namespace blah2::conditioning

#endif // OFDM_REFERENCE_CONDITIONER_H
