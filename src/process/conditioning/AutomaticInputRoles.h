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
  bool gainNormalized = false;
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

} // namespace detail

inline AutomaticInputRoleDecision chooseAutomaticInputRole(
    const std::string& illuminatorId, uint64_t frequencyHz,
    const std::vector<double>& linearPowers, uint32_t defaultReferenceChannel,
    double minSwitchMarginDb = 0.5,
    const std::vector<double>& channelGainDb = {}) {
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

  AutomaticInputRoleDecision decision;
  decision.illuminatorId = illuminatorId;
  decision.frequencyHz = frequencyHz;
  decision.gainNormalized = useGainNormalization;
  decision.channelPowersDbfs.reserve(linearPowers.size());
  decision.inputReferredPowersDb.reserve(linearPowers.size());

  // Normalize out per-channel LNA gain so antenna role selection reflects true
  // incident RF power at the antenna connector rather than receiver gain bias.
  std::vector<double> effectivePowers(linearPowers.size(), 0.0);
  uint32_t bestChannel = defaultReferenceChannel;
  double bestPower = -1.0;
  for (std::size_t ch = 0; ch < linearPowers.size(); ++ch) {
    const double rawP = (std::isfinite(linearPowers[ch]) && linearPowers[ch] > 0.0)
      ? linearPowers[ch] : 0.0;
    const double rawDbfs = detail::linearPowerToDbfs(rawP);
    decision.channelPowersDbfs.push_back(rawDbfs);
    const double effP = (useGainNormalization && rawP > 0.0)
      ? rawP * std::pow(10.0, -channelGainDb[ch] / 10.0) : rawP;
    effectivePowers[ch] = effP;
    decision.inputReferredPowersDb.push_back(
      useGainNormalization ? (rawP > 0.0 ? rawDbfs - channelGainDb[ch] : -300.0) : rawDbfs);
    if (effP > bestPower) {
      bestPower = effP;
      bestChannel = uint32_t(ch);
    }
  }

  uint32_t chosen = defaultReferenceChannel;
  if (bestPower > 0.0) {
    const double defaultPower = effectivePowers[defaultReferenceChannel];
    if (bestChannel != defaultReferenceChannel) {
      const double gainOverDefaultDb =
        10.0 * std::log10(bestPower / std::max(defaultPower, 1e-30));
      if (gainOverDefaultDb >= minSwitchMarginDb) chosen = bestChannel;
    }
  }

  double runnerUpPower = 0.0;
  for (std::size_t ch = 0; ch < effectivePowers.size(); ++ch) {
    if (ch == chosen) continue;
    if (effectivePowers[ch] > runnerUpPower) runnerUpPower = effectivePowers[ch];
  }
  const double chosenPower = effectivePowers[chosen];
  if (chosenPower > 0.0) {
    decision.marginDb =
      10.0 * std::log10(chosenPower / std::max(runnerUpPower, 1e-30));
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
    if (useFft) {
      const double offsetHz = double(int64_t(def.frequencyHz) - int64_t(captureCenterHz));
      const double halfBwHz = 0.5 * double(def.occupiedBandwidthHz ? def.occupiedBandwidthHz : def.outputRateHz);
      const double binHz = double(captureSampleRateHz) / double(fftSize);
      std::size_t matchedBins = 0;
      std::size_t nearestBin = 0;
      double nearestDist = std::numeric_limits<double>::infinity();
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
      }
      if (matchedBins == 0) {
        for (std::size_t ch = 0; ch < channelCount; ++ch)
          lanePowers[ch] = psd[ch][nearestBin];
      }
    } else {
      lanePowers = widebandPowers;
    }
    decisions.push_back(chooseAutomaticInputRole(
      def.id, def.frequencyHz, lanePowers, defaultReferenceChannel,
      minSwitchMarginDb, channelGainDb));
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
