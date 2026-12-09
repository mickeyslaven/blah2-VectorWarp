#include "process/conditioning/IlluminatorChannelizerBank.h"
#include "process/conditioning/AutomaticInputRoles.h"
#include "process/conditioning/FrontendPlan.h"

#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

namespace
{
constexpr double pi = 3.141592653589793238462643383279502884;

std::complex<double> amplitude(
  const std::vector<std::complex<float>>& values, double frequency,
  double sampleRate, std::size_t discard = 100)
{
  std::complex<double> result{};
  for (std::size_t sample = discard; sample < values.size(); ++sample)
    result += std::complex<double>(values[sample]) *
      std::polar(1.0, -2 * pi * frequency * sample / sampleRate);
  return result / double(values.size() - discard);
}
}

TEST_CASE("one Kraken passband yields two independent FM illuminators")
{
  constexpr uint32_t inputRate = 2400000;
  constexpr uint64_t center = 90900000;
  constexpr std::size_t count = 48000;
  constexpr std::size_t channels = 5;
  const std::vector<double> phase{0, .2, -.35, .71, -1.1};
  std::vector<std::vector<std::complex<float>>> input(channels,
    std::vector<std::complex<float>>(count));
  for (std::size_t sample = 0; sample < count; ++sample)
    for (std::size_t channel = 0; channel < channels; ++channel)
    {
      const auto lower = std::polar(1.0, 2 * pi *
        (-400000.0 + 22000.0) * sample / inputRate + phase[channel]);
      const auto upper = std::polar(.8, 2 * pi *
        (400000.0 - 31000.0) * sample / inputRate - .4 * phase[channel]);
      input[channel][sample] = std::complex<float>(lower + upper);
    }

  blah2::channelizer::IlluminatorChannelizerBank bank(center, inputRate,
    channels, {{"fm-90.5", 90500000, 200000, 300000, 24},
               {"fm-91.3", 91300000, 200000, 300000, 24}});
  const auto output = bank.process(input, 0);
  REQUIRE(output.size() == 2);
  REQUIRE(output[0].id == "fm-90.5");
  REQUIRE(output[1].id == "fm-91.3");
  REQUIRE(output[0].samples.channels.size() == channels);
  REQUIRE(output[1].samples.channels.size() == channels);

  const auto lower = amplitude(output[0].samples.channels[0], 22000, 300000);
  const auto lowerLeak = amplitude(output[1].samples.channels[0], 22000, 300000);
  const auto upper = amplitude(output[1].samples.channels[0], -31000, 300000);
  const auto upperLeak = amplitude(output[0].samples.channels[0], -31000, 300000);
  REQUIRE(std::abs(lower) > .9);
  REQUIRE(std::abs(upper) > .7);
  REQUIRE(20 * std::log10(std::abs(lower) / std::abs(lowerLeak)) > 45);
  REQUIRE(20 * std::log10(std::abs(upper) / std::abs(upperLeak)) > 45);

  for (std::size_t channel = 1; channel < channels; ++channel)
  {
    const auto lowerChannel = amplitude(
      output[0].samples.channels[channel], 22000, 300000);
    const auto upperChannel = amplitude(
      output[1].samples.channels[channel], -31000, 300000);
    REQUIRE(std::abs(std::arg(lowerChannel / lower) - phase[channel]) < 1e-3);
    REQUIRE(std::abs(std::arg(upperChannel / upper) + .4 * phase[channel]) < 1e-3);
  }
}

TEST_CASE("channelizer binds both shared-raster and independent lanes to immutable extraction")
{
  using namespace blah2;
  for (const uint32_t outputRate : {20000, 10000}) {
    std::vector<iq::SignalDefinition> lanes{
      {"a", 100000000, 8000, 20000, 16}, {"b", 100020000, 8000, outputRate, 16}};
    for (auto& lane : lanes) lane.frontendPlan = std::make_shared<const iq::FrontendPlan>(
      100000000, 80000, 2, lane, true, std::vector<uint32_t>{0}, std::vector<uint32_t>{1});
    channelizer::IlluminatorChannelizerBank bank(100000000, 80000, 2, lanes);
    auto output = bank.process(std::vector<std::vector<std::complex<float>>>(2,
      std::vector<std::complex<float>>(800)), 0);
    for (size_t i = 0; i < output.size(); ++i) {
      REQUIRE(output[i].frontendPlan == lanes[i].frontendPlan);
      REQUIRE_NOTHROW(output[i].frontendPlan->validate(output[i].samples));
    }
    lanes.front().occupiedBandwidthHz = 6000;
    REQUIRE_THROWS_AS(channelizer::IlluminatorChannelizerBank(100000000, 80000, 2, lanes),
      std::invalid_argument);
  }
}

TEST_CASE("illuminator bank rejects duplicate and out-of-band stations")
{
  using Bank = blah2::channelizer::IlluminatorChannelizerBank;
  using Definition = blah2::channelizer::IlluminatorDefinition;
  REQUIRE_THROWS(Bank(90900000, 2400000, 5,
    std::vector<Definition>{{"same", 90500000, 200000, 300000, 16},
      {"same", 91300000, 200000, 300000, 16}}));
  REQUIRE_THROWS(Bank(90900000, 2400000, 5,
    std::vector<Definition>{{"outside", 93000000, 200000, 300000, 16}}));
}

TEST_CASE("shared-forward raster matches independent full FIR channelizers")
{
  using Bank = blah2::channelizer::IlluminatorChannelizerBank;
  using Definition = blah2::channelizer::IlluminatorDefinition;
  using Channelizer = blah2::channelizer::SubbandChannelizer;
  constexpr uint32_t inputRate = 2400000;
  constexpr uint32_t outputRate = 300000;
  constexpr uint64_t center = 90900000;
  constexpr uint64_t first = 37;
  constexpr std::size_t channels = 2;
  constexpr std::size_t count = 7319;
  const std::vector<Definition> definitions{
    {"lower", 90500000, 200000, outputRate, 24},
    {"upper", 91300000, 200000, outputRate, 24}};
  std::vector<std::vector<std::complex<float>>> input(channels,
    std::vector<std::complex<float>>(count));
  uint32_t state = 0x971e137bU;
  for (std::size_t sample = 0; sample < count; ++sample)
    for (std::size_t channel = 0; channel < channels; ++channel)
    {
      state = state * 1664525U + 1013904223U;
      const float i = float(int32_t(state)) / 2147483648.0f;
      state = state * 1664525U + 1013904223U;
      const float q = float(int32_t(state)) / 2147483648.0f;
      input[channel][sample] = {i, q};
    }

  Bank bank(center, inputRate, channels, definitions);
  REQUIRE(bank.uses_shared_forward());
  const auto combined = bank.process(input, first);
  const uint64_t afterGapFirst = first + count + 13;
  const auto afterGap = bank.process(input, afterGapFirst);
  REQUIRE(combined.size() == definitions.size());
  for (std::size_t lane = 0; lane < definitions.size(); ++lane)
  {
    const auto& definition = definitions[lane];
    Channelizer scalar({inputRate, outputRate,
      double(int64_t(definition.frequencyHz) - int64_t(center)),
      double(definition.occupiedBandwidthHz), definition.tapsPerPhase},
      channels);
    const auto expected = scalar.process(input, first);
    const auto expectedAfterGap = scalar.process(input, afterGapFirst);
    const auto& actual = combined[lane].samples;
    REQUIRE(actual.hasFirstInputSample == expected.hasFirstInputSample);
    REQUIRE(actual.firstInputSample == expected.firstInputSample);
    REQUIRE(actual.inputSamplesPerOutput == expected.inputSamplesPerOutput);
    REQUIRE(actual.groupDelayInputSamples == expected.groupDelayInputSamples);
    REQUIRE(actual.channels.size() == expected.channels.size());
    for (std::size_t channel = 0; channel < channels; ++channel)
    {
      REQUIRE(actual.channels[channel].size() == expected.channels[channel].size());
      for (std::size_t sample = 0; sample < expected.channels[channel].size();
           ++sample)
      {
        // Both paths evaluate the same 24-tap/phase FIR in double precision;
        // only FFT association and the final float rounding differ.
        REQUIRE(std::abs(actual.channels[channel][sample] -
          expected.channels[channel][sample]) < 2e-5f);
      }
    }
    REQUIRE(afterGap[lane].samples.firstInputSample ==
      expectedAfterGap.firstInputSample);
    for (std::size_t channel = 0; channel < channels; ++channel)
    {
      REQUIRE(afterGap[lane].samples.channels[channel].size() ==
        expectedAfterGap.channels[channel].size());
      for (std::size_t sample = 0;
           sample < expectedAfterGap.channels[channel].size(); ++sample)
        REQUIRE(std::abs(afterGap[lane].samples.channels[channel][sample] -
          expectedAfterGap.channels[channel][sample]) < 2e-5f);
    }
  }
}

TEST_CASE("heterogeneous illuminators retain independent channelizer fallback")
{
  using Bank = blah2::channelizer::IlluminatorChannelizerBank;
  Bank bank(90900000, 2400000, 2,
    {{"wide", 90500000, 200000, 300000, 24},
     {"narrow", 91300000, 100000, 200000, 24}});
  REQUIRE_FALSE(bank.uses_shared_forward());
}

TEST_CASE("automatic per-illuminator input roles select strongest in-band direct path")
{
  const uint64_t fc = 551000000;
  const uint32_t fs = 30720000;
  const std::size_t samples = 16384;
  const double twoPi = 2.0 * std::acos(-1.0);
  // Lane A (-12 MHz, 539 MHz): strong on ch 0 (amp 0.8), weak on ch 1 (amp 0.1)
  // Lane B (+6 MHz, 557 MHz): weak on ch 0 (amp 0.1), strong on ch 1 (amp 0.9)
  // Lane C (0 MHz, 551 MHz): nearly equal on both (~0.2 dB diff) -> stays on default ch 0
  std::vector<std::vector<std::complex<float>>> iq(2, std::vector<std::complex<float>>(samples));
  for (std::size_t n = 0; n < samples; ++n) {
    const double t = double(n) / double(fs);
    const auto a = std::polar(1.0, twoPi * (-12000000.0) * t);
    const auto b = std::polar(1.0, twoPi * (6000000.0) * t);
    const auto c = std::polar(1.0, twoPi * (0.0) * t);
    iq[0][n] = std::complex<float>(0.8 * a + 0.1 * b + 0.50 * c);
    iq[1][n] = std::complex<float>(0.1 * a + 0.9 * b + 0.51 * c);
  }
  std::vector<blah2::iq::SignalDefinition> defs;
  {
    blah2::iq::SignalDefinition d;
    d.id = "lane-a"; d.frequencyHz = 539000000; d.occupiedBandwidthHz = 5380000;
    d.outputRateHz = 6144000; d.automaticInputRoles = true;
    defs.push_back(d);
  }
  {
    blah2::iq::SignalDefinition d;
    d.id = "lane-b"; d.frequencyHz = 557000000; d.occupiedBandwidthHz = 5380000;
    d.outputRateHz = 6144000; d.automaticInputRoles = true;
    defs.push_back(d);
  }
  {
    blah2::iq::SignalDefinition d;
    d.id = "lane-c"; d.frequencyHz = 551000000; d.occupiedBandwidthHz = 5380000;
    d.outputRateHz = 6144000; d.automaticInputRoles = true;
    defs.push_back(d);
  }
  {
    blah2::iq::SignalDefinition d;
    d.id = "manual-lane"; d.frequencyHz = 545000000; d.occupiedBandwidthHz = 5380000;
    d.outputRateHz = 6144000; d.automaticInputRoles = false;
    defs.push_back(d);
  }
  const auto decisions = blah2::conditioning::selectAutomaticInputRolesWideband(
    fc, fs, 2, samples,
    [&](std::size_t ch, std::size_t idx) { return std::complex<double>(iq[ch][idx]); },
    defs, 0);
  REQUIRE(decisions.size() == 3);
  REQUIRE(decisions[0].illuminatorId == "lane-a");
  REQUIRE(decisions[0].referenceChannel == 0);
  REQUIRE(decisions[0].surveillanceChannels == std::vector<uint32_t>{1});
  REQUIRE_FALSE(decisions[0].changedFromDefault);
  REQUIRE(decisions[0].marginDb > 15.0);

  REQUIRE(decisions[1].illuminatorId == "lane-b");
  REQUIRE(decisions[1].referenceChannel == 1);
  REQUIRE(decisions[1].surveillanceChannels == std::vector<uint32_t>{0});
  REQUIRE(decisions[1].changedFromDefault);
  REQUIRE(decisions[1].marginDb > 15.0);

  REQUIRE(decisions[2].illuminatorId == "lane-c");
  REQUIRE(decisions[2].referenceChannel == 0);
  REQUIRE(decisions[2].surveillanceChannels == std::vector<uint32_t>{1});
  REQUIRE_FALSE(decisions[2].changedFromDefault);

  // 4-channel array picks strongest channel and keeps remaining channels sorted.
  const auto fourCh = blah2::conditioning::chooseAutomaticInputRole(
    "four", 551000000, {0.01, 0.02, 0.50, 0.03}, 0);
  REQUIRE(fourCh.referenceChannel == 2);
  REQUIRE(fourCh.surveillanceChannels == std::vector<uint32_t>({0, 1, 3}));
  REQUIRE(fourCh.changedFromDefault);

  // Per-channel LNA gain difference (+2 dB on ch0 vs ch1) must not bias
  // selection when true incident RF power is equal (default ch1 stays ch1).
  const double gainBiasLinear = std::pow(10.0, 2.0 / 10.0);
  const auto equalRfDifferentGain = blah2::conditioning::chooseAutomaticInputRole(
    "equal-rf", 545000000, {0.25 * gainBiasLinear, 0.25}, 1, 0.5, {40.0, 38.0});
  REQUIRE(equalRfDifferentGain.gainNormalized);
  REQUIRE(equalRfDifferentGain.referenceChannel == 1);
  REQUIRE(equalRfDifferentGain.surveillanceChannels == std::vector<uint32_t>{0});
  REQUIRE_FALSE(equalRfDifferentGain.changedFromDefault);
  REQUIRE(std::abs(equalRfDifferentGain.marginDb) < 1e-6);

  // True +5 dB incident RF advantage on ch0 still wins even after subtracting +2 dB LNA bias.
  const auto realAdvantage = blah2::conditioning::chooseAutomaticInputRole(
    "strong-ch0", 539000000, {0.25 * std::pow(10.0, 7.0 / 10.0), 0.25}, 1, 0.5, {40.0, 38.0});
  REQUIRE(realAdvantage.referenceChannel == 0);
  REQUIRE(realAdvantage.changedFromDefault);
  REQUIRE(std::abs(realAdvantage.marginDb - 5.0) < 1e-6);

  // Broadband multipath-notch awareness: ch1 has +0.8 dB higher total power,
  // but suffers a severe two-ray mid-band spectral notch (SFM = -4.8 dB) whereas
  // ch0 is spectrally flat (SFM = -0.6 dB). Effective DFE capacity (Cioffi/Szego
  // geometric-mean PSD) must select the flat ch0 by > 3 dB.
  {
    const std::size_t bbSamples = 65536;
    std::vector<std::vector<std::complex<float>>> bb(2, std::vector<std::complex<float>>(bbSamples));
    // Deterministic wideband QPSK/8-VSB-like broadband signal inside +12 MHz lane (5.38 MHz BW).
    std::vector<std::complex<double>> flat(bbSamples);
    uint64_t state = 0x51A7F00D12345678ULL;
    auto nextRand = [&]() -> double {
      state ^= state << 13; state ^= state >> 7; state ^= state << 17;
      return double(int64_t(state >> 11)) / double(1ULL << 52) - 1.0;
    };
    // Simple 2-tap moving sum in baseband to keep energy broadband inside 5.38 MHz around +12 MHz.
    std::vector<std::complex<double>> rawNoise(bbSamples);
    for (std::size_t n = 0; n < bbSamples; ++n) rawNoise[n] = {nextRand(), nextRand()};
    // 5-tap boxcar lowpass (cutoff ~6 MHz at 30.72 MS/s) modulated to +12 MHz.
    for (std::size_t n = 4; n < bbSamples; ++n) {
      std::complex<double> lp{0.0, 0.0};
      for (int k = 0; k < 5; ++k) lp += rawNoise[n - std::size_t(k)];
      lp *= 0.2;
      const double t = double(n) / double(fs);
      flat[n] = lp * std::polar(1.0, twoPi * 12000000.0 * t);
    }
    // ch0 = clean flat signal; ch1 = deep two-ray multipath notch (1 + 0.96*z^-11) scaled to +0.8 dB total power!
    double p0 = 0.0, p1 = 0.0;
    std::vector<std::complex<double>> notched(bbSamples, {0.0, 0.0});
    for (std::size_t n = 11; n < bbSamples; ++n) {
      notched[n] = flat[n] + 0.96 * flat[n - 11];
      p0 += std::norm(flat[n]);
      p1 += std::norm(notched[n]);
    }
    const double scale1 = std::sqrt((p0 / std::max(p1, 1e-30)) * std::pow(10.0, 0.8 / 10.0));
    for (std::size_t n = 0; n < bbSamples; ++n) {
      bb[0][n] = std::complex<float>(flat[n]);
      bb[1][n] = std::complex<float>(notched[n] * scale1);
    }
    blah2::iq::SignalDefinition notchLane;
    notchLane.id = "notched-broadband";
    notchLane.frequencyHz = 563000000;
    notchLane.occupiedBandwidthHz = 5380000;
    notchLane.outputRateHz = 6144000;
    notchLane.automaticInputRoles = true;
    const auto bbDec = blah2::conditioning::selectAutomaticInputRolesWideband(
      fc, fs, 2, bbSamples,
      [&](std::size_t ch, std::size_t idx) { return std::complex<double>(bb[ch][idx]); },
      {notchLane}, 1, 0.5, {40.0, 40.0});
    REQUIRE(bbDec.size() == 1);
    REQUIRE(bbDec[0].spectralFlatnessWeighted);
    // Verify ch1 genuinely had higher raw power, yet ch0 wins via spectral flatness!
    REQUIRE(bbDec[0].inputReferredPowersDb[1] > bbDec[0].inputReferredPowersDb[0] + 0.5);
    REQUIRE(bbDec[0].spectralFlatnessDb[0] > bbDec[0].spectralFlatnessDb[1] + 2.5);
    REQUIRE(bbDec[0].referenceChannel == 0);
    REQUIRE(bbDec[0].changedFromDefault);
    REQUIRE(bbDec[0].marginDb > 1.5);

    // Narrowband / CW tone on ch0 (+12 dB above flat thermal noise on ch1) inside a
    // wide lane must NEVER be beaten by flat AWGN on ch1!
    std::vector<std::vector<std::complex<float>>> cwVsNoise(
      2, std::vector<std::complex<float>>(bbSamples));
    for (std::size_t n = 0; n < bbSamples; ++n) {
      const double t = double(n) / double(fs);
      cwVsNoise[0][n] = std::complex<float>(std::polar(1.0, twoPi * 12000000.0 * t));
      cwVsNoise[1][n] = std::complex<float>(0.25 * rawNoise[n]);
    }
    const auto cwDec = blah2::conditioning::selectAutomaticInputRolesWideband(
      fc, fs, 2, bbSamples,
      [&](std::size_t ch, std::size_t idx) { return std::complex<double>(cwVsNoise[ch][idx]); },
      {notchLane}, 1, 0.5, {40.0, 40.0});
    REQUIRE(cwDec.size() == 1);
    REQUIRE_FALSE(cwDec[0].spectralFlatnessWeighted);
    REQUIRE(cwDec[0].referenceChannel == 0);
    REQUIRE(cwDec[0].changedFromDefault);
    REQUIRE(cwDec[0].marginDb > 10.0);

    // FM / narrowband (< 1 MHz) lanes must never enable broadband SFM weighting.
    blah2::iq::SignalDefinition fmLane;
    fmLane.id = "fm-narrowband";
    fmLane.frequencyHz = 563000000;
    fmLane.occupiedBandwidthHz = 200000;
    fmLane.outputRateHz = 240000;
    fmLane.standard = "FM";
    fmLane.automaticInputRoles = true;
    const auto fmDec = blah2::conditioning::selectAutomaticInputRolesWideband(
      fc, fs, 2, bbSamples,
      [&](std::size_t ch, std::size_t idx) { return std::complex<double>(bb[ch][idx]); },
      {fmLane}, 0, 0.5, {40.0, 40.0});
    REQUIRE(fmDec.size() == 1);
    REQUIRE_FALSE(fmDec[0].spectralFlatnessWeighted);

    // Stronger notched broadband ATSC on ch1 (+8 dB above flat thermal noise on ch0)
    // must still select the real signal on ch1 despite ch0's flat noise spectrum.
    std::vector<std::vector<std::complex<float>>> notchVsNoise(
      2, std::vector<std::complex<float>>(bbSamples));
    double pNoise = 0.0;
    for (std::size_t n = 0; n < bbSamples; ++n) pNoise += std::norm(rawNoise[n]);
    const double noiseScale = std::sqrt((p1 * scale1 * scale1 / std::max(pNoise, 1e-30)) *
                                        std::pow(10.0, -8.0 / 10.0));
    for (std::size_t n = 0; n < bbSamples; ++n) {
      notchVsNoise[0][n] = std::complex<float>(rawNoise[n] * noiseScale);
      notchVsNoise[1][n] = bb[1][n];
    }
    const auto nvnDec = blah2::conditioning::selectAutomaticInputRolesWideband(
      fc, fs, 2, bbSamples,
      [&](std::size_t ch, std::size_t idx) { return std::complex<double>(notchVsNoise[ch][idx]); },
      {notchLane}, 0, 0.5, {40.0, 40.0});
    REQUIRE(nvnDec.size() == 1);
    REQUIRE(nvnDec[0].referenceChannel == 1);
    REQUIRE(nvnDec[0].changedFromDefault);
  }
}
