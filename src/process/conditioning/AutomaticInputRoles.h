#pragma once

#include "data/CanonicalSignal.h"
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace blah2::conditioning {

struct AutomaticInputRoleDecision {
  std::string illuminatorId;
  uint64_t frequencyHz = 0;
  uint32_t referenceChannel = 0;
  std::vector<uint32_t> surveillanceChannels;
  std::vector<double> channelPowersDbfs;
  std::vector<double> inputReferredPowersDb;
  std::vector<double> spectralFlatnessDb;
  std::vector<double> effectiveQualityDb;
  bool gainNormalized = false;
  bool spectralFlatnessWeighted = false;
  double marginDb = 0.0;
  bool changedFromDefault = false;
};

namespace detail {

inline void fftRadix2InPlace(std::vector<std::complex<double>>& data) {
  const std::size_t n = data.size();
  if (n <= 1) return;
  for (std::size_t i = 1, j = 0; i < n; ++i) {
    std::size_t bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(data[i], data[j]);
  }
  const double twoPi = 2.0 * std::acos(-1.0);
  for (std::size_t len = 2; len <= n; len <<= 1) {
    const double angle = -twoPi / double(len);
    const std::complex<double> wStep(std::cos(angle), std::sin(angle));
    for (std::size_t start = 0; start < n; start += len) {
      std::complex<double> w(1.0, 0.0);
      const std::size_t half = len >> 1;
      for (std::size_t k = 0; k < half; ++k) {
        const auto u = data[start + k];
        const auto v = data[start + k + half] * w;
        data[start + k] = u + v;
        data[start + k + half] = u - v;
        w *= wStep;
      }
    }
  }
}

inline double linearPowerToDbfs(double linearPower) {
  if (!std::isfinite(linearPower) || linearPower <= 0.0) return -300.0;
  return 10.0 * std::log10(std::max(linearPower, 1e-30));
}

inline bool isBroadbandSfmEligible(const iq::SignalDefinition& def) {
  const uint32_t bwHz = def.occupiedBandwidthHz ? def.occupiedBandwidthHz : def.outputRateHz;
  if (bwHz < 1000000u) return false;
  std::string stdLower;
  stdLower.reserve(def.standard.size());
  for (unsigned char c : def.standard) {
    if (c >= 'A' && c <= 'Z') stdLower.push_back(char(c - 'A' + 'a'));
    else stdLower.push_back(char(c));
  }
  if (stdLower == "fm" || stdLower == "wbfm" || stdLower == "nbfm" ||
      stdLower == "am" || stdLower == "cw" || stdLower == "narrowband" ||
      stdLower.rfind("fm-", 0) == 0 || stdLower.rfind("fm_", 0) == 0 ||
      stdLower.rfind("am-", 0) == 0 || stdLower.rfind("am_", 0) == 0) {
    return false;
  }
  return true;
}

} // namespace detail

inline AutomaticInputRoleDecision chooseAutomaticInputRole(
    const std::string& illuminatorId, uint64_t frequencyHz,
    const std::vector<double>& linearPowers, uint32_t defaultReferenceChannel,
    double minSwitchMarginDb = 0.5,
    const std::vector<double>& channelGainDb = {},
    const std::vector<double>& channelSpectralFlatnessDb = {}) {
  if (linearPowers.size() < 2)
    throw std::invalid_argument(
      "Automatic per-illuminator input roles require at least two coherent input channels");
  if (defaultReferenceChannel >= linearPowers.size())
    throw std::invalid_argument(
      "Default reference channel is outside the available coherent input channels");

  const bool useGainNormalization =
    channelGainDb.size() == linearPowers.size() &&
    std::all_of(channelGainDb.begin(), channelGainDb.end(),
      [](double g) { return std::isfinite(g); });
  const bool useSpectralFlatness =
    channelSpectralFlatnessDb.size() == linearPowers.size() &&
    std::all_of(channelSpectralFlatnessDb.begin(), channelSpectralFlatnessDb.end(),
      [](double s) { return std::isfinite(s) && s <= 1e-9; });

  AutomaticInputRoleDecision decision;
  decision.illuminatorId = illuminatorId;
  decision.frequencyHz = frequencyHz;
  decision.gainNormalized = useGainNormalization;
  decision.spectralFlatnessWeighted = useSpectralFlatness;
  decision.channelPowersDbfs.reserve(linearPowers.size());
  decision.inputReferredPowersDb.reserve(linearPowers.size());
  decision.effectiveQualityDb.reserve(linearPowers.size());
  if (useSpectralFlatness) decision.spectralFlatnessDb = channelSpectralFlatnessDb;

  // Normalize out per-channel LNA gain so antenna role selection reflects true
  // incident RF power at the antenna connector rather than receiver gain bias.
  // When broadband spectral flatness (Wiener entropy: geometric/arithmetic PSD)
  // is supplied, weight by bounded SFM ([-6, 0] dB) so deep multipath notches
  // are penalized according to Cioffi/Szego MMSE-DFE effective channel capacity
  // without allowing a much weaker flat noise floor to outrank a real signal.
  std::vector<bool> hasPower(linearPowers.size(), false);
  uint32_t bestChannel = defaultReferenceChannel;
  double bestEffDb = -std::numeric_limits<double>::infinity();
  bool anyHasPower = false;
  for (std::size_t ch = 0; ch < linearPowers.size(); ++ch) {
    const double rawP = (std::isfinite(linearPowers[ch]) && linearPowers[ch] > 0.0)
      ? linearPowers[ch] : 0.0;
    const bool validP = rawP > 0.0;
    hasPower[ch] = validP;
    const double rawDbfs = detail::linearPowerToDbfs(rawP);
    decision.channelPowersDbfs.push_back(rawDbfs);
    const double rfDb =
      useGainNormalization ? (validP ? rawDbfs - channelGainDb[ch] : -300.0) : rawDbfs;
    decision.inputReferredPowersDb.push_back(rfDb);
    const double sfmPenaltyDb = useSpectralFlatness
      ? std::clamp(channelSpectralFlatnessDb[ch], -6.0, 0.0) : 0.0;
    const double effDb = validP ? (rfDb + sfmPenaltyDb) : -300.0;
    decision.effectiveQualityDb.push_back(effDb);
    if (validP && (!anyHasPower || effDb > bestEffDb)) {
      anyHasPower = true;
      bestEffDb = effDb;
      bestChannel = uint32_t(ch);
    }
  }

  uint32_t chosen = defaultReferenceChannel;
  if (anyHasPower) {
    if (bestChannel != defaultReferenceChannel) {
      const double defaultEffDb = decision.effectiveQualityDb[defaultReferenceChannel];
      const double gainOverDefaultDb = bestEffDb - defaultEffDb;
      if (gainOverDefaultDb >= minSwitchMarginDb) chosen = bestChannel;
    }
  }

  double runnerUpEffDb = -300.0;
  bool anyRunnerUp = false;
  for (std::size_t ch = 0; ch < linearPowers.size(); ++ch) {
    if (ch == chosen) continue;
    if (!anyRunnerUp || decision.effectiveQualityDb[ch] > runnerUpEffDb) {
      anyRunnerUp = true;
      runnerUpEffDb = decision.effectiveQualityDb[ch];
    }
  }
  if (hasPower[chosen]) {
    decision.marginDb = decision.effectiveQualityDb[chosen] - runnerUpEffDb;
  } else {
    decision.marginDb = 0.0;
  }

  decision.referenceChannel = chosen;
  decision.changedFromDefault = (chosen != defaultReferenceChannel);
  decision.surveillanceChannels.reserve(linearPowers.size() - 1);
  for (uint32_t ch = 0; ch < uint32_t(linearPowers.size()); ++ch) {
    if (ch != chosen) decision.surveillanceChannels.push_back(ch);
  }
  return decision;
}

template <typename SampleAccessor>
inline std::vector<AutomaticInputRoleDecision> selectAutomaticInputRolesWideband(
    uint64_t captureCenterHz, uint32_t captureSampleRateHz,
    std::size_t channelCount, std::size_t sampleCount,
    SampleAccessor&& sampleAt,
    const std::vector<iq::SignalDefinition>& definitions,
    uint32_t defaultReferenceChannel, double minSwitchMarginDb = 0.5,
    const std::vector<double>& channelGainDb = {}) {
  std::vector<AutomaticInputRoleDecision> decisions;
  const bool anyAutomatic = std::any_of(definitions.begin(), definitions.end(),
    [](const auto& def) { return def.automaticInputRoles; });
  if (!anyAutomatic) return decisions;
  if (channelCount < 2)
    throw std::invalid_argument(
      "Automatic per-illuminator input roles require at least two coherent input channels");
  if (!captureSampleRateHz)
    throw std::invalid_argument("Automatic input role selection requires positive sample rate");

  // Compute averaged Hann-windowed power spectra across up to 8 evenly spaced
  // segments so burst/fading variations across the CPI average out cleanly.
  std::size_t fftSize = 8192;
  while (fftSize > sampleCount && fftSize > 64) fftSize >>= 1;
  const bool useFft = sampleCount >= 64 && fftSize >= 64;

  std::vector<std::vector<double>> psd(channelCount);
  std::vector<double> widebandPowers(channelCount, 0.0);

  if (useFft) {
    const std::size_t maxSegments = 8;
    const std::size_t segments = std::min(maxSegments, std::max<std::size_t>(1, sampleCount / fftSize));
    std::vector<double> window(fftSize, 0.0);
    double windowPower = 0.0;
    const double twoPi = 2.0 * std::acos(-1.0);
    for (std::size_t n = 0; n < fftSize; ++n) {
      window[n] = 0.5 * (1.0 - std::cos(twoPi * double(n) / double(fftSize - 1)));
      windowPower += window[n] * window[n];
    }
    const double scale = 1.0 / (double(segments) * std::max(windowPower, 1e-30) * double(fftSize));
    std::vector<std::complex<double>> buf(fftSize);
    for (std::size_t ch = 0; ch < channelCount; ++ch) {
      psd[ch].assign(fftSize, 0.0);
      for (std::size_t seg = 0; seg < segments; ++seg) {
        const std::size_t offset = (segments == 1)
          ? 0
          : (seg * (sampleCount - fftSize)) / (segments - 1);
        for (std::size_t n = 0; n < fftSize; ++n)
          buf[n] = sampleAt(ch, offset + n) * window[n];
        detail::fftRadix2InPlace(buf);
        for (std::size_t k = 0; k < fftSize; ++k)
          psd[ch][k] += std::norm(buf[k]) * scale;
      }
    }
  } else {
    for (std::size_t ch = 0; ch < channelCount; ++ch) {
      double sum = 0.0;
      for (std::size_t n = 0; n < sampleCount; ++n)
        sum += std::norm(sampleAt(ch, n));
      widebandPowers[ch] = sampleCount ? sum / double(sampleCount) : 0.0;
    }
  }

  decisions.reserve(definitions.size());
  for (const auto& def : definitions) {
    if (!def.automaticInputRoles) continue;
    std::vector<double> lanePowers(channelCount, 0.0);
    std::vector<double> laneFlatnessDb;
    if (useFft) {
      const double offsetHz = double(int64_t(def.frequencyHz) - int64_t(captureCenterHz));
      const double halfBwHz = 0.5 * double(def.occupiedBandwidthHz ? def.occupiedBandwidthHz : def.outputRateHz);
      // Evaluate Wiener spectral flatness on the inner 85% of occupied bandwidth
      // to avoid filter roll-off skirts and adjacent-channel spillover.
      const double innerHalfBwHz = 0.85 * halfBwHz;
      const double binHz = double(captureSampleRateHz) / double(fftSize);
      std::size_t matchedBins = 0;
      std::size_t innerBins = 0;
      std::size_t nearestBin = 0;
      double nearestDist = std::numeric_limits<double>::infinity();
      std::vector<double> innerArith(channelCount, 0.0);
      std::vector<double> innerLogSum(channelCount, 0.0);
      for (std::size_t k = 0; k < fftSize; ++k) {
        const double signedBin = (k <= fftSize / 2) ? double(k) : double(k) - double(fftSize);
        const double binFreq = signedBin * binHz;
        const double dist = std::abs(binFreq - offsetHz);
        if (dist < nearestDist) {
          nearestDist = dist;
          nearestBin = k;
        }
        if (dist <= halfBwHz) {
          ++matchedBins;
          for (std::size_t ch = 0; ch < channelCount; ++ch)
            lanePowers[ch] += psd[ch][k];
        }
        if (dist <= innerHalfBwHz) {
          ++innerBins;
          for (std::size_t ch = 0; ch < channelCount; ++ch) {
            const double rawBin = psd[ch][k];
            const double p = (std::isfinite(rawBin) && rawBin > 1e-30) ? rawBin : 1e-30;
            innerArith[ch] += p;
            innerLogSum[ch] += std::log(p);
          }
        }
      }
      if (matchedBins == 0) {
        for (std::size_t ch = 0; ch < channelCount; ++ch)
          lanePowers[ch] = psd[ch][nearestBin];
      } else if (innerBins >= 16 && detail::isBroadbandSfmEligible(def)) {
        const bool useGainNorm =
          channelGainDb.size() == channelCount &&
          std::all_of(channelGainDb.begin(), channelGainDb.end(),
            [](double g) { return std::isfinite(g); });
        std::size_t strongestRfCh = 0;
        double maxRfDb = -std::numeric_limits<double>::infinity();
        bool anyLanePower = false;
        for (std::size_t ch = 0; ch < channelCount; ++ch) {
          const double rawP = (std::isfinite(lanePowers[ch]) && lanePowers[ch] > 0.0)
            ? lanePowers[ch] : 0.0;
          if (rawP > 0.0) {
            const double rawDbfs = detail::linearPowerToDbfs(rawP);
            const double rfDb = useGainNorm ? (rawDbfs - channelGainDb[ch]) : rawDbfs;
            if (!anyLanePower || rfDb > maxRfDb) {
              anyLanePower = true;
              maxRfDb = rfDb;
              strongestRfCh = ch;
            }
          }
        }
        std::vector<double> sfmDb(channelCount, -300.0);
        for (std::size_t ch = 0; ch < channelCount; ++ch) {
          const double meanP = innerArith[ch] / double(innerBins);
          const double geomP = std::exp(innerLogSum[ch] / double(innerBins));
          if (meanP > 1e-29 && geomP > 0.0) {
            sfmDb[ch] = std::min(0.0, 10.0 * std::log10(std::max(geomP, 1e-30) / meanP));
          }
        }
        // Only apply broadband spectral-flatness weighting when the strongest
        // incident-RF channel genuinely fills the broadband lane (SFM > -15 dB);
        // narrowband/CW/FM signals stay on pure power even if another channel
        // carries flat thermal noise.
        if (anyLanePower && sfmDb[strongestRfCh] > -15.0) {
          laneFlatnessDb = std::move(sfmDb);
        }
      }
    } else {
      lanePowers = widebandPowers;
    }
    decisions.push_back(chooseAutomaticInputRole(
      def.id, def.frequencyHz, lanePowers, defaultReferenceChannel,
      minSwitchMarginDb, channelGainDb, laneFlatnessDb));
  }
  return decisions;
}

inline AutomaticInputRoleDecision selectAutomaticInputRolesBaseband(
    const iq::SignalDefinition& definition, const iq::CoherentSamples& samples,
    uint32_t defaultReferenceChannel, double minSwitchMarginDb = 0.5,
    const std::vector<double>& channelGainDb = {}) {
  const std::size_t channelCount = samples.channelCount();
  std::vector<double> powers(channelCount, 0.0);
  for (std::size_t ch = 0; ch < channelCount; ++ch) {
    double sum = 0.0;
    std::size_t count = 0;
    samples.visitChannel(ch, [&](const auto& view) {
      count = view.size();
      for (std::size_t n = 0; n < count; ++n) {
        const std::complex<double> v(view[n]);
        sum += std::norm(v);
      }
    });
    powers[ch] = count ? sum / double(count) : 0.0;
  }
  return chooseAutomaticInputRole(
    definition.id, definition.frequencyHz, powers, defaultReferenceChannel,
    minSwitchMarginDb, channelGainDb);
}

} // namespace blah2::conditioning
