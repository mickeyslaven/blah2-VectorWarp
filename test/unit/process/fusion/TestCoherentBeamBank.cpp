#include "process/fusion/CoherentBeamBank.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cmath>
#include <limits>

namespace
{
constexpr double C = 299792458.0;
constexpr double PI = 3.1415926535897932384626433832795;
}

TEST_CASE("coherent beam bank recovers array gain in a steered direction")
{
  CoherentBeamBank::Config config;
  config.frequencyHz = 539000000;
  config.beams = 12;
  const double radius = .2;
  for (int channel = 0; channel < 5; ++channel)
  {
    const double angle = -2 * PI * channel / 5;
    config.positionsM.push_back({radius * std::cos(angle), radius * std::sin(angle), 0});
  }

  std::vector<Map<std::complex<double>>> storage;
  std::vector<Map<std::complex<double>>*> maps;
  const double targetAzimuth = 2 * PI * 3 / config.beams;
  const double waveNumber = 2 * PI * config.frequencyHz / C;
  for (const auto& position : config.positionsM)
  {
    storage.emplace_back(1, 1);
    const double phase = -waveNumber * (position[0] * std::cos(targetAzimuth) +
      position[1] * std::sin(targetAzimuth));
    storage.back().data[0][0] = std::polar(1.0, phase);
  }
  for (auto& map : storage) maps.push_back(&map);

  CoherentBeamBank fusion(config);
  std::vector<std::complex<double>> direct;
  for (const auto& position : config.positionsM)
    direct.push_back(std::polar(1.0 / std::sqrt(5.0),
      -waveNumber * position[0]));
  fusion.calibrate(direct);
  const auto result = fusion.process(maps);
  Map<std::complex<double>> coherent(1, 1);
  std::vector<uint32_t> selected;
  fusion.process_coherent_into(maps, coherent, &selected);
  const auto bank = fusion.powerBankAt(maps, 0, 0);
  REQUIRE(bank.size() == config.beams);
  REQUIRE(*std::max_element(bank.begin(), bank.end()) ==
    Catch::Approx(std::norm(result->data[0][0])).epsilon(1e-12));
  std::vector<std::complex<double>> sameIq;
  for (const auto& map : storage) sameIq.push_back(map.data[0][0]);
  REQUIRE(fusion.powerBank(sameIq) == bank);
  REQUIRE(std::abs(result->data[0][0]) == Catch::Approx(std::sqrt(5.0)).epsilon(1e-12));
  REQUIRE(result->data[0][0].imag() == 0.0);
  REQUIRE(selected == std::vector<uint32_t>{4});
  REQUIRE(std::norm(coherent.data[0][0]) ==
    Catch::Approx(std::norm(result->data[0][0])).epsilon(1e-12));
  REQUIRE(std::arg(coherent.data[0][0]) == Catch::Approx(0).margin(1e-12));
}

TEST_CASE("coherent beam projection retains common phase without changing power")
{
  CoherentBeamBank::Config config{100000000, 4, {{0, 0, 0}}};
  CoherentBeamBank fusion(config);
  fusion.calibrate({{1, 0}});
  Map<std::complex<double>> input(1, 1), power(1, 1), coherent(1, 1);
  input.data[0][0] = std::polar(3.0, .73);
  std::vector<uint32_t> powerBeam, coherentBeam;
  REQUIRE_THROWS_AS(fusion.process_coherent_into({&input}, coherent, nullptr),
    std::invalid_argument);
  fusion.process_into({&input}, power, &powerBeam);
  fusion.process_coherent_into({&input}, coherent, &coherentBeam);
  REQUIRE(powerBeam == coherentBeam);
  REQUIRE(std::norm(coherent.data[0][0]) ==
    Catch::Approx(std::norm(power.data[0][0])).epsilon(1e-12));
  REQUIRE(std::arg(coherent.data[0][0]) == Catch::Approx(.73).margin(1e-12));
  const auto values = fusion.complexBank({input.data[0][0]});
  REQUIRE(values.size() == 4);
  REQUIRE(std::arg(values.front()) == Catch::Approx(.73).margin(1e-12));
}

TEST_CASE("coherent beam bank rejects mismatched map geometry")
{
  CoherentBeamBank::Config config{539000000, 12, {{0, 0, 0}, {.1, 0, 0}}};
  CoherentBeamBank fusion(config);
  Map<std::complex<double>> only(1, 1);
  REQUIRE_THROWS_AS(fusion.process({&only}), std::invalid_argument);
  Map<std::complex<double>> wrong(2, 1);
  REQUIRE_THROWS_AS(fusion.process_into({&only, &only}, wrong), std::invalid_argument);
  REQUIRE_THROWS_AS(fusion.process_into({&only, &wrong}, only), std::invalid_argument);
  REQUIRE_THROWS_AS(fusion.process_into({&only, nullptr}, only), std::invalid_argument);
  REQUIRE_THROWS_AS(fusion.process_into({}, only), std::invalid_argument);
  Map<std::complex<double>> other(1, 1);
  only.doppler = {1}; other.doppler = {2};
  std::vector<uint32_t> selected;
  REQUIRE_THROWS_AS(fusion.process_coherent_into({&only, &other}, only, &selected),
    std::invalid_argument);
  other.doppler = only.doppler;
  other.data[0][0] = {std::numeric_limits<double>::quiet_NaN(), 0};
  REQUIRE_THROWS_AS(fusion.process_coherent_into({&only, &other}, only, &selected),
    std::runtime_error);
}

TEST_CASE("coherent beam bank rejects geometry beyond the resident channel bound")
{
  CoherentBeamBank::Config config;
  config.frequencyHz=539000000;config.beams=12;
  config.positionsM.resize(9,{0,0,0});
  REQUIRE_THROWS_AS(CoherentBeamBank(config),std::invalid_argument);
}

TEST_CASE("coherent beam bank removes receiver chain phase")
{
  CoherentBeamBank::Config config;
  config.frequencyHz = 539000000;
  config.beams = 8;
  config.directPathAzimuthRad = 0;
  const double radius = .2;
  for (int channel = 0; channel < 5; ++channel)
  {
    const double angle = -2 * PI * channel / 5;
    config.positionsM.push_back({radius * std::cos(angle), radius * std::sin(angle), 0});
  }
  const double waveNumber = 2 * PI * config.frequencyHz / C;
  const double targetAzimuth = 2 * PI * 2 / config.beams;
  const std::array<double, 5> chainPhase{{0, .7, -1.1, 2.0, -.4}};
  std::vector<std::complex<double>> direct;
  std::vector<Map<std::complex<double>>> storage;
  std::vector<Map<std::complex<double>>*> maps;
  for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
  {
    const auto& position = config.positionsM[channel];
    const double directPhase = -waveNumber * position[0] + chainPhase[channel];
    direct.push_back(std::polar(1.0 / std::sqrt(5.0), directPhase));
    storage.emplace_back(1, 1);
    const double targetPhase = -waveNumber * (position[0] * std::cos(targetAzimuth) +
      position[1] * std::sin(targetAzimuth)) + chainPhase[channel];
    storage.back().data[0][0] = std::polar(1.0, targetPhase);
  }
  for (auto& map : storage) maps.push_back(&map);

  CoherentBeamBank fusion(config);
  fusion.calibrate(direct);
  const auto result = fusion.process(maps);
  REQUIRE(std::abs(result->data[0][0]) == Catch::Approx(std::sqrt(5.0)).epsilon(1e-12));
}

TEST_CASE("coherent beam bank applies a calibrated soft direct-path null")
{
  CoherentBeamBank::Config baseline;
  baseline.frequencyHz = 539000000;
  baseline.beams = 12;
  baseline.directPathAzimuthRad = 0;
  const double radius = .2;
  const double waveNumber = 2 * PI * baseline.frequencyHz / C;
  std::vector<std::complex<double>> direct;
  std::vector<Map<std::complex<double>>> storage;
  std::vector<Map<std::complex<double>>*> maps;
  for (int channel = 0; channel < 5; ++channel)
  {
    const double angle = -2 * PI * channel / 5;
    baseline.positionsM.push_back({radius * std::cos(angle), radius * std::sin(angle), 0});
    const double phase = -waveNumber * baseline.positionsM.back()[0];
    direct.push_back(std::polar(1.0 / std::sqrt(5.0), phase));
    storage.emplace_back(1, 1);
    storage.back().data[0][0] = std::polar(1.0, phase);
  }
  for (auto& map : storage) maps.push_back(&map);
  CoherentBeamBank unnulled(baseline);
  unnulled.calibrate(direct);
  baseline.directPathNullDb = 20;
  CoherentBeamBank nulled(baseline);
  nulled.calibrate(direct);
  REQUIRE(std::abs(nulled.process(maps)->data[0][0]) ==
    Catch::Approx(std::abs(unnulled.process(maps)->data[0][0]) * .1).epsilon(1e-11));
}

TEST_CASE("coherent beam bank uses measured target to direct ratios")
{
  CoherentBeamBank::Config config;
  config.frequencyHz = 563000000;
  config.beams = 12;
  config.directPathAzimuthRad = 0;
  const double radius = .2;
  for (int channel = 0; channel < 5; ++channel)
  {
    const double angle = -2 * PI * channel / 5;
    config.positionsM.push_back({radius * std::cos(angle), radius * std::sin(angle), 0});
  }

  const std::size_t targetBeam = 4;
  const std::array<std::complex<double>, 5> directManifold{{
    {1.0, .2}, {.7, -.4}, {1.2, .5}, {.8, .1}, {.6, -.7}}};
  const std::array<std::complex<double>, 5> targetRatio{{
    std::polar(.7, -.4), std::polar(1.4, .8), std::polar(.9, -1.2),
    std::polar(1.1, 2.1), std::polar(.6, .3)}};
  const auto rowPhase = std::polar(1.0, 1.73);
  config.measuredResponses.resize(config.beams * config.positionsM.size());
  for (std::size_t beam = 0; beam < config.beams; ++beam)
    for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
      config.measuredResponses[beam * config.positionsM.size() + channel] =
        directManifold[channel];
  for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
    config.measuredResponses[targetBeam * config.positionsM.size() + channel] =
      rowPhase * directManifold[channel] * targetRatio[channel];
  config.measuredDirectResponse.assign(directManifold.begin(), directManifold.end());

  std::vector<std::complex<double>> direct;
  std::vector<Map<std::complex<double>>> storage;
  std::vector<Map<std::complex<double>>*> maps;
  double rawTargetNorm = 0;
  for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
  {
    direct.push_back(std::polar(1.0 / std::sqrt(5.0), .31 * channel));
    const auto target = direct.back() * targetRatio[channel];
    rawTargetNorm += std::norm(target);
    storage.emplace_back(1, 1);
    storage.back().data[0][0] = target;
  }
  const double targetScale = 1.0 / std::sqrt(rawTargetNorm);
  for (auto& map : storage)
  {
    map.data[0][0] *= targetScale * std::sqrt(5.0);
    maps.push_back(&map);
  }

  CoherentBeamBank fusion(config);
  fusion.calibrate(direct);
  REQUIRE(std::abs(fusion.process(maps)->data[0][0]) ==
    Catch::Approx(std::sqrt(5.0)).epsilon(1e-12));
}

TEST_CASE("coherent beam bank rejects a mismatched measured manifold")
{
  CoherentBeamBank::Config config{563000000, 12,
    {{0, 0, 0}, {.1, 0, 0}}, 0, 0, {{1, 0}}};
  REQUIRE_THROWS_AS(CoherentBeamBank(config), std::invalid_argument);
}

TEST_CASE("measured target at direct azimuth remains distinct from direct anchor")
{
  CoherentBeamBank::Config config;
  config.frequencyHz=563000000;config.beams=4;
  config.positionsM={{0,0,0},{.1,0,0}};
  config.measuredDirectResponse={{1,0},{1,0}};
  config.measuredResponses.assign(8,{1,0});
  config.measuredResponses[0]={1,0};
  config.measuredResponses[1]={0,1};
  const std::vector<std::complex<double>> direct{{1/std::sqrt(2.0),0},
    {1/std::sqrt(2.0),0}};
  CoherentBeamBank fusion(config);fusion.calibrate(direct);
  const auto powers=fusion.powerBank({{1,0},{0,1}});
  REQUIRE(powers[0]==Catch::Approx(2.0).epsilon(1e-12));
  REQUIRE(powers[0]>powers[1]);
}

TEST_CASE("measured coherent beam bank preserves the soft direct-path null")
{
  CoherentBeamBank::Config config;
  config.frequencyHz = 563000000;
  config.beams = 12;
  config.directPathNullDb = 20;
  config.positionsM = {{0, 0, 0}, {.1, 0, 0}, {0, .1, 0}};
  const std::array<std::complex<double>, 3> measuredDirect{{
    {1, .2}, {.7, -.4}, {.8, .6}}};
  config.measuredResponses.resize(config.beams * config.positionsM.size());
  for (std::size_t beam = 0; beam < config.beams; ++beam)
    for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
      config.measuredResponses[beam * config.positionsM.size() + channel] =
        std::polar(1.0, .17 * beam) * measuredDirect[channel];
  config.measuredDirectResponse.assign(measuredDirect.begin(), measuredDirect.end());

  std::vector<std::complex<double>> direct;
  std::vector<Map<std::complex<double>>> storage;
  std::vector<Map<std::complex<double>>*> maps;
  for (std::size_t channel = 0; channel < config.positionsM.size(); ++channel)
  {
    direct.push_back(std::polar(1.0 / std::sqrt(3.0), .4 * channel));
    storage.emplace_back(1, 1);
    storage.back().data[0][0] = direct.back() * std::sqrt(3.0);
  }
  for (auto& map : storage) maps.push_back(&map);

  CoherentBeamBank fusion(config);
  fusion.calibrate(direct);
  REQUIRE(std::abs(fusion.process(maps)->data[0][0]) ==
    Catch::Approx(std::sqrt(3.0) * .1).epsilon(1e-11));
}


TEST_CASE("CoherentBeamBank automatically guards against rooftop direct-path multipath nulls")
{
  constexpr double twoPi = 6.283185307179586476925286766559;
  CoherentBeamBank::Config config;
  config.frequencyHz = 509000000.0;
  config.beams = 12;
  config.directPathAzimuthRad = 0.7;
  config.directPathNullDb = 0.0;
  const double radius = 0.25;
  for (int c = 0; c < 5; ++c)
  {
    const double angle = twoPi * double(c) / 5.0;
    config.positionsM.push_back({radius * std::cos(angle), radius * std::sin(angle), 0.0});
  }
  const double k = twoPi * config.frequencyHz / 299792458.0;

  // Skyward plane wave arriving at beam 3 (90 deg) with flat amplitude across dipoles.
  const double targetAz = twoPi * 3.0 / 12.0;
  std::vector<Map<std::complex<double>>> skyStorage;
  std::vector<Map<std::complex<double>>*> skyMaps;
  for (int c = 0; c < 5; ++c)
  {
    skyStorage.emplace_back(1, 1);
    const double phase = k * (config.positionsM[c][0] * std::cos(targetAz) +
                              config.positionsM[c][1] * std::sin(targetAz));
    skyStorage.back().data[0][0] = std::polar(1.0, -phase);
  }
  for (auto& m : skyStorage) skyMaps.push_back(&m);

  // Case A: Moderate spread (<6 dB, max/min^2 = 2.25 < 4.0) keeps direct-path anchoring.
  const std::vector<std::complex<double>> mildDirect{
    std::polar(1.0, 0.2), std::polar(1.2, -0.5), std::polar(1.5, 1.1),
    std::polar(1.1, -1.7), std::polar(1.3, 0.8)};
  CoherentBeamBank mildBank(config);
  mildBank.calibrate(mildDirect);
  const auto mildW = mildBank.calibratedWeights();
  REQUIRE(std::abs(mildW[0][2]) > std::abs(mildW[0][0]) * 1.4);

  // Case B: Deep rooftop direct-path null (>6 dB, CH2 at -12.6 dB) triggers
  // automatic geometric fallback and recovers full sqrt(5) skyward coherent gain.
  const std::vector<std::complex<double>> roofDirect{
    std::polar(0.83, 0.4), std::polar(1.02, -1.2), std::polar(0.23, 2.5),
    std::polar(1.13, -0.3), std::polar(1.38, 1.7)};
  CoherentBeamBank roofBank(config);
  roofBank.calibrate(roofDirect);
  const auto fused = roofBank.process(skyMaps);
  REQUIRE(std::abs(fused->data[0][0]) == Catch::Approx(std::sqrt(5.0)).epsilon(1e-11));

  // Verify exact U(1) eigenvector gauge covariance so multi-CPI phase-coherent
  // integration stays phase-locked under arbitrary eigensolver global phase.
  const std::complex<double> rot = std::polar(1.0, 1.2345);
  std::vector<std::complex<double>> rotatedDirect;
  for (auto z : roofDirect) rotatedDirect.push_back(rot * z);
  CoherentBeamBank rotatedBank(config);
  rotatedBank.calibrate(rotatedDirect);
  const auto w0 = roofBank.calibratedWeights();
  const auto w1 = rotatedBank.calibratedWeights();
  for (std::size_t b = 0; b < w0.size(); ++b)
    for (std::size_t c = 0; c < w0[b].size(); ++c)
      REQUIRE(std::abs(w1[b][c] - std::conj(rot) * w0[b][c]) < 1e-12);
}
