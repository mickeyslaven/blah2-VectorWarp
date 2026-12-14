#include "process/fusion/CoherentBeamBank.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <random>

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

TEST_CASE("Frozen spatial weights eliminate beam-boundary phase steps across 8 CPIs",
          "[frozen-window-spatial-weights]")
{
  // 5-element Kraken UCA geometry referenced to CH0 so adjacent beams have distinct
  // spatial phase transfers at their midpoint (matching physical Kraken array phase center).
  CoherentBeamBank::Config config;
  config.frequencyHz = 539000000.0;
  config.beams = 12;
  config.directPathAzimuthRad = 0.0;
  config.directPathNullDb = 20.0;
  const double radius = 0.2;
  for (int c = 0; c < 5; ++c)
  {
    const double angle = -2.0 * PI * double(c) / 5.0;
    config.positionsM.push_back({radius * std::cos(angle) - radius,
                                 radius * std::sin(angle), 0.0});
  }
  const double kWave = 2.0 * PI * config.frequencyHz / C;
  auto steeringForAz = [&](double azRad) {
    std::vector<std::complex<double>> a(5);
    const double ux = std::cos(azRad), uy = std::sin(azRad);
    for (int c = 0; c < 5; ++c)
      a[c] = std::polar(1.0, -kWave * (config.positionsM[c][0] * ux +
                                       config.positionsM[c][1] * uy));
    return a;
  };

  const auto aDirect = steeringForAz(config.directPathAzimuthRad);
  std::vector<std::complex<double>> directWeights(5);
  for (int c = 0; c < 5; ++c) directWeights[c] = aDirect[c] / std::sqrt(5.0);

  CoherentBeamBank bank(config);
  bank.calibrate(directWeights);

  // Locate the exact equal-power boundary between adjacent beams b=2 (60 deg) and b+1=3 (90 deg).
  const uint32_t beamA = 2;
  const uint32_t beamB = 3;
  double lo = 2.0 * PI * double(beamA) / double(config.beams);
  double hi = 2.0 * PI * double(beamB) / double(config.beams);
  for (int iter = 0; iter < 60; ++iter)
  {
    const double mid = 0.5 * (lo + hi);
    const auto powers = bank.powerBank(steeringForAz(mid));
    if (powers[beamA] > powers[beamB]) lo = mid;
    else hi = mid;
  }
  const double boundaryAz = 0.5 * (lo + hi);
  const auto aTarget = steeringForAz(boundaryAz);
  const auto aBeamA = steeringForAz(2.0 * PI * double(beamA) / double(config.beams));
  const auto aBeamB = steeringForAz(2.0 * PI * double(beamB) / double(config.beams));

  // Verify the target sits squarely on the beamA/beamB crossover with a real inter-beam phase step.
  const auto boundaryBank = bank.complexBank(aTarget);
  REQUIRE(std::norm(boundaryBank[beamA]) == Catch::Approx(std::norm(boundaryBank[beamB])).epsilon(1e-9));
  const double interBeamPhaseStepRad = std::abs(std::arg(boundaryBank[beamB] * std::conj(boundaryBank[beamA])));
  REQUIRE(interBeamPhaseStepRad > 0.5); // substantial phase jump (>28 deg) across adjacent beams

  // Build 8 CPIs where a tiny per-CPI perturbation nudges naive max-beam selection to alternate
  // between beamA and beamB while the true target phase remains constant across the window.
  constexpr std::size_t nCpis = 8;
  const double targetAmp = 100.0;
  const double targetPhase = 0.42;
  const std::complex<double> targetSignal = std::polar(targetAmp, targetPhase);
  const double eps = 0.015 * targetAmp; // small perturbation (< -36 dB) to flip the tie

  std::vector<std::vector<Map<std::complex<double>>>> cpiStorage(nCpis);
  std::vector<std::vector<Map<std::complex<double>>*>> cpiPtrs(nCpis);
  for (std::size_t t = 0; t < nCpis; ++t)
  {
    const auto& nudge = (t % 2 == 0) ? aBeamA : aBeamB;
    cpiStorage[t].reserve(5);
    for (int c = 0; c < 5; ++c)
    {
      cpiStorage[t].emplace_back(1, 1);
      cpiStorage[t].back().data[0][0] = targetSignal * aTarget[c] + eps * std::polar(1.0, targetPhase) * nudge[c];
    }
    for (auto& m : cpiStorage[t]) cpiPtrs[t].push_back(&m);
  }

  // Naive per-CPI max-beam coherent projection alternates beams and suffers phase-step loss.
  std::vector<std::complex<double>> naiveSeries(nCpis);
  std::vector<uint32_t> naiveBeams(nCpis);
  for (std::size_t t = 0; t < nCpis; ++t)
  {
    Map<std::complex<double>> coh(1, 1);
    std::vector<uint32_t> sel;
    bank.process_coherent_into(cpiPtrs[t], coh, &sel);
    naiveSeries[t] = coh.data[0][0];
    naiveBeams[t] = sel[0];
  }
  for (std::size_t t = 0; t < nCpis; ++t)
    REQUIRE(naiveBeams[t] == ((t % 2 == 0) ? (beamA + 1) : (beamB + 1)));

  // Freeze conventional spatial weights on CPI 0 and apply across all 8 CPIs.
  const auto frozen = bank.freezeBeamWeightsAt(cpiPtrs[0], 0, 0, nullptr);
  REQUIRE(frozen.valid);
  REQUIRE(!frozen.usedLcmv);
  REQUIRE(frozen.beamIndex == beamA + 1);
  REQUIRE(frozen.weights == bank.calibratedWeights()[beamA]);
  double expectedWng = 0.0;
  for (const auto& w : frozen.weights) expectedWng += std::norm(w);
  REQUIRE(frozen.whiteNoiseGain == Catch::Approx(expectedWng).epsilon(1e-12));

  std::vector<std::complex<double>> frozenSeries(nCpis);
  for (std::size_t t = 0; t < nCpis; ++t)
  {
    const auto z = bank.projectCellWithFrozenWeights(cpiPtrs[t], 0, 0, frozen);
    REQUIRE(z.has_value());
    frozenSeries[t] = *z;
  }
  // Exact match to conventional coherent projection on the seed CPI.
  REQUIRE(std::abs(frozenSeries[0] - naiveSeries[0]) < 1e-12);

  auto computeMetrics = [](const std::vector<std::complex<double>>& series) {
    std::complex<double> cohSum{0.0, 0.0};
    double ampSum = 0.0;
    double powSum = 0.0;
    for (const auto& z : series)
    {
      cohSum += z;
      ampSum += std::abs(z);
      powSum += std::norm(z);
    }
    const double coherence = std::abs(cohSum) / ampSum;
    const double gainDb = 10.0 * std::log10(std::norm(cohSum) / powSum);
    return std::pair<double, double>{coherence, gainDb};
  };

  const auto [naiveCoherence, naiveGainDb] = computeMetrics(naiveSeries);
  const auto [frozenCoherence, frozenGainDb] = computeMetrics(frozenSeries);

  // Naive switching degrades coherence and loses coherent gain; frozen weights preserve full +9.03 dB.
  REQUIRE(naiveCoherence < 0.90);
  REQUIRE(naiveGainDb < 8.2);
  REQUIRE(frozenCoherence > 0.999);
  REQUIRE(frozenGainDb == Catch::Approx(10.0 * std::log10(double(nCpis))).margin(0.02));
  REQUIRE(frozenGainDb > naiveGainDb + 0.8);
}

TEST_CASE("Frozen LCMV spatial weights preserve 20 dB direct-path null and 0 deg phase step under changing interference",
          "[frozen-window-spatial-weights]")
{
  CoherentBeamBank::Config baseCfg;
  baseCfg.frequencyHz = 539000000.0;
  baseCfg.beams = 12;
  baseCfg.directPathAzimuthRad = 0.0;
  baseCfg.directPathNullDb = 0.0;
  const double radius = 0.2;
  for (int c = 0; c < 5; ++c)
  {
    const double angle = -2.0 * PI * double(c) / 5.0;
    baseCfg.positionsM.push_back({radius * std::cos(angle), radius * std::sin(angle), 0.0});
  }
  CoherentBeamBank::Config nullCfg = baseCfg;
  nullCfg.directPathNullDb = 20.0;

  const double kWave = 2.0 * PI * baseCfg.frequencyHz / C;
  auto steeringForAz = [&](double azRad) {
    std::vector<std::complex<double>> a(5);
    const double ux = std::cos(azRad), uy = std::sin(azRad);
    for (int c = 0; c < 5; ++c)
      a[c] = std::polar(1.0, -kWave * (baseCfg.positionsM[c][0] * ux +
                                       baseCfg.positionsM[c][1] * uy));
    return a;
  };

  const auto aDirect = steeringForAz(0.0);
  std::vector<std::complex<double>> directWeights(5);
  for (int c = 0; c < 5; ++c) directWeights[c] = aDirect[c] / std::sqrt(5.0);

  CoherentBeamBank unnulledBank(baseCfg);
  unnulledBank.calibrate(directWeights);
  CoherentBeamBank nulledBank(nullCfg);
  nulledBank.calibrate(directWeights);

  const uint32_t rows = 15, cols = 15;
  const uint32_t tRow = 7, tCol = 7;
  CoherentBeamBank::MvdrConfig mvdr;
  mvdr.guardRadius = 1;
  mvdr.trainingRadius = 5;
  mvdr.diagonalLoading = 0.05;

  // Off-grid target (82 deg, near beam 4 = 90 deg) with constant complex phase,
  // while a strong off-axis interferer moves and changes power across all 8 CPIs.
  constexpr std::size_t nCpis = 8;
  const double targetAz = 82.0 * PI / 180.0;
  const auto aTarget = steeringForAz(targetAz);
  const double truePhase = 0.73;
  const std::complex<double> targetSignal = std::polar(50.0, truePhase);
  const std::array<double, nCpis> jamAzDeg{{150.0, 180.0, 210.0, 240.0, 270.0, 300.0, 330.0, 125.0}};
  const std::array<double, nCpis> jamAmps{{12.0, 35.0, 60.0, 20.0, 45.0, 15.0, 55.0, 30.0}};

  std::mt19937_64 rng(20261213ULL);
  std::normal_distribution<double> whiteNoise(0.0, 0.05 / std::sqrt(2.0));

  auto buildCpiMaps = [&](std::size_t cpi, const std::vector<std::complex<double>>& cutVec) {
    const auto aJam = steeringForAz(jamAzDeg[cpi] * PI / 180.0);
    std::normal_distribution<double> jamDist(0.0, jamAmps[cpi] / std::sqrt(2.0));
    std::vector<Map<std::complex<double>>> storage(5, Map<std::complex<double>>(rows, cols));
    for (int c = 0; c < 5; ++c)
    {
      storage[c].delay = {0, int(cols - 1)};
      storage[c].doppler.resize(rows);
      for (uint32_t r = 0; r < rows; ++r) storage[c].doppler[r] = double(r) - 7.0;
    }
    for (uint32_t r = 0; r < rows; ++r)
    {
      for (uint32_t col = 0; col < cols; ++col)
      {
        const std::complex<double> jam{jamDist(rng), jamDist(rng)};
        for (int c = 0; c < 5; ++c)
          storage[c].data[r][col] = std::complex<double>{whiteNoise(rng), whiteNoise(rng)} + jam * aJam[c];
      }
    }
    for (int c = 0; c < 5; ++c) storage[c].data[tRow][tCol] = cutVec[c];
    return storage;
  };

  std::vector<std::complex<double>> targetCut(5), dpCut(5);
  for (int c = 0; c < 5; ++c)
  {
    targetCut[c] = targetSignal * aTarget[c];
    dpCut[c] = 100.0 * aDirect[c];
  }

  // Seed CPI (CPI 0): freeze LCMV weights on target CUT and verify exact parity with process_mvdr_coherent_into.
  auto seedTargetMaps = buildCpiMaps(0, targetCut);
  std::vector<Map<std::complex<double>>*> seedTargetPtrs(5);
  for (int c = 0; c < 5; ++c) seedTargetPtrs[c] = &seedTargetMaps[c];

  Map<std::complex<double>> seedFused(rows, cols), seedComplex(rows, cols);
  std::vector<uint32_t> seedBeams;
  nulledBank.process_mvdr_coherent_into(seedTargetPtrs, mvdr, seedFused, &seedBeams, &seedComplex, false);

  const auto frozenLcmv = nulledBank.freezeBeamWeightsAt(seedTargetPtrs, tRow, tCol, &mvdr);
  REQUIRE(frozenLcmv.valid);
  REQUIRE(frozenLcmv.usedLcmv);
  REQUIRE(frozenLcmv.beamIndex == seedBeams[tRow * cols + tCol]);
  REQUIRE(frozenLcmv.weights.size() == 5);
  REQUIRE(frozenLcmv.whiteNoiseGain > 0.0);

  const auto seedFrozenProj = nulledBank.projectCellWithFrozenWeights(seedTargetPtrs, tRow, tCol, frozenLcmv);
  REQUIRE(seedFrozenProj.has_value());
  REQUIRE(std::abs(*seedFrozenProj - seedComplex.data[tRow][tCol]) < 1e-12);

  // Measure unnulled bank reference direct-path response on the seed covariance.
  auto seedDpMaps = seedTargetMaps;
  std::vector<Map<std::complex<double>>*> seedDpPtrs(5);
  for (int c = 0; c < 5; ++c)
  {
    seedDpMaps[c].data[tRow][tCol] = dpCut[c];
    seedDpPtrs[c] = &seedDpMaps[c];
  }
  Map<std::complex<double>> unnulledDpFused(rows, cols);
  std::vector<uint32_t> unnulledDpBeams;
  unnulledBank.process_mvdr_coherent_into(seedDpPtrs, mvdr, unnulledDpFused, &unnulledDpBeams);
  const double unnulledDpAmp = std::abs(unnulledDpFused.data[tRow][tCol]);
  REQUIRE(unnulledDpAmp > 0.0);

  // Also freeze LCMV weights directly on a direct-path-dominated CUT to verify worst-case nulling.
  const auto frozenDpLcmv = nulledBank.freezeBeamWeightsAt(seedDpPtrs, tRow, tCol, &mvdr);
  REQUIRE(frozenDpLcmv.valid);
  REQUIRE(frozenDpLcmv.usedLcmv);

  // Across all 8 CPIs with moving/changing colored interference, frozen LCMV weights maintain:
  // (1) 0.0 deg phase step on the target (100% phase stability / coherence = 1.0, +9.03 dB gain), AND
  // (2) >= 20.0 dB direct-path attenuation on every CPI!
  std::complex<double> targetSum{0.0, 0.0};
  double targetAmpSum = 0.0;
  double targetPowSum = 0.0;
  const double refPhase = std::arg(*seedFrozenProj);

  for (std::size_t cpi = 0; cpi < nCpis; ++cpi)
  {
    auto targetMaps = (cpi == 0) ? seedTargetMaps : buildCpiMaps(cpi, targetCut);
    std::vector<Map<std::complex<double>>*> tPtrs(5);
    for (int c = 0; c < 5; ++c) tPtrs[c] = &targetMaps[c];

    const auto zTarget = nulledBank.projectCellWithFrozenWeights(tPtrs, tRow, tCol, frozenLcmv);
    REQUIRE(zTarget.has_value());

    const double phaseStepRad = std::abs(std::arg(*zTarget * std::polar(1.0, -refPhase)));
    const double phaseStepDeg = phaseStepRad * (180.0 / PI);
    REQUIRE(phaseStepDeg < 1e-9); // exact 0.0 deg phase step across all 8 CPIs

    targetSum += *zTarget;
    targetAmpSum += std::abs(*zTarget);
    targetPowSum += std::norm(*zTarget);

    // Inject direct-path probe at CUT on this CPI and verify >= 20 dB attenuation under both frozen vectors.
    auto dpMaps = targetMaps;
    std::vector<Map<std::complex<double>>*> dPtrs(5);
    for (int c = 0; c < 5; ++c)
    {
      dpMaps[c].data[tRow][tCol] = dpCut[c];
      dPtrs[c] = &dpMaps[c];
    }
    const auto zDpOnTargetWeights = nulledBank.projectCellWithFrozenWeights(dPtrs, tRow, tCol, frozenLcmv);
    const auto zDpOnDpWeights = nulledBank.projectCellWithFrozenWeights(dPtrs, tRow, tCol, frozenDpLcmv);
    REQUIRE(zDpOnTargetWeights.has_value());
    REQUIRE(zDpOnDpWeights.has_value());

    const double attenTargetWeightsDb = 20.0 * std::log10(unnulledDpAmp / std::abs(*zDpOnTargetWeights));
    const double attenDpWeightsDb = 20.0 * std::log10(unnulledDpAmp / std::abs(*zDpOnDpWeights));
    REQUIRE(attenTargetWeightsDb >= 19.999);
    REQUIRE(attenDpWeightsDb >= 19.999);
  }

  const double coherence = std::abs(targetSum) / targetAmpSum;
  const double gainDb = 10.0 * std::log10(std::norm(targetSum) / targetPowSum);
  REQUIRE(coherence == Catch::Approx(1.0).epsilon(1e-12));
  REQUIRE(gainDb == Catch::Approx(10.0 * std::log10(double(nCpis))).margin(1e-9));

  // Verify clean fallback to calibrated conventional weights when MVDR config is ill-conditioned.
  CoherentBeamBank::MvdrConfig invalidMvdr;
  invalidMvdr.guardRadius = 5;
  invalidMvdr.trainingRadius = 5; // trainingRadius <= guardRadius triggers fallback
  invalidMvdr.diagonalLoading = 1.0;
  const auto fallbackFrozen = nulledBank.freezeBeamWeightsAt(seedDpPtrs, tRow, tCol, &invalidMvdr);
  REQUIRE(fallbackFrozen.valid);
  REQUIRE(!fallbackFrozen.usedLcmv);
  const auto fallbackDpVal = nulledBank.projectCellWithFrozenWeights(seedDpPtrs, tRow, tCol, fallbackFrozen);
  REQUIRE(fallbackDpVal.has_value());
  const double whiteUnnulledDpAmp = std::abs(unnulledBank.process(seedDpPtrs)->data[tRow][tCol]);
  REQUIRE(20.0 * std::log10(whiteUnnulledDpAmp / std::abs(*fallbackDpVal)) ==
          Catch::Approx(20.0).margin(1e-9));
}

TEST_CASE("Frozen spatial weight map projection matches cell projection and preserves axis metadata",
          "[frozen-window-spatial-weights]")
{
  CoherentBeamBank::Config config;
  config.frequencyHz = 539000000.0;
  config.beams = 12;
  config.directPathAzimuthRad = 0.3;
  config.directPathNullDb = 20.0;
  const double radius = 0.2;
  for (int c = 0; c < 5; ++c)
  {
    const double angle = -2.0 * PI * double(c) / 5.0;
    config.positionsM.push_back({radius * std::cos(angle), radius * std::sin(angle), 0.0});
  }
  const double kWave = 2.0 * PI * config.frequencyHz / C;
  std::vector<std::complex<double>> direct(5);
  for (int c = 0; c < 5; ++c)
  {
    const double ph = -kWave * (config.positionsM[c][0] * std::cos(config.directPathAzimuthRad) +
                                config.positionsM[c][1] * std::sin(config.directPathAzimuthRad));
    direct[c] = std::polar(1.0 / std::sqrt(5.0), ph);
  }
  CoherentBeamBank bank(config);
  bank.calibrate(direct);

  const uint32_t rows = 13, cols = 15;
  std::mt19937_64 rng(424242ULL);
  std::normal_distribution<double> dist(0.0, 1.0);
  std::vector<Map<std::complex<double>>> storage(5, Map<std::complex<double>>(rows, cols));
  std::vector<Map<std::complex<double>>*> ptrs(5);
  const std::deque<int> expectedDelay{10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
  std::deque<double> expectedDoppler(rows);
  for (uint32_t r = 0; r < rows; ++r) expectedDoppler[r] = -60.0 + 10.0 * double(r);

  for (int c = 0; c < 5; ++c)
  {
    storage[c].delay = expectedDelay;
    storage[c].doppler = expectedDoppler;
    for (uint32_t r = 0; r < rows; ++r)
      for (uint32_t col = 0; col < cols; ++col)
        storage[c].data[r][col] = {dist(rng), dist(rng)};
    ptrs[c] = &storage[c];
  }

  CoherentBeamBank::MvdrConfig mvdr;
  mvdr.guardRadius = 1;
  mvdr.trainingRadius = 4;
  mvdr.diagonalLoading = 0.5;

  for (const bool useMvdr : {false, true})
  {
    const auto frozen = bank.freezeBeamWeightsAt(ptrs, 6, 7, useMvdr ? &mvdr : nullptr);
    REQUIRE(frozen.valid);
    REQUIRE(frozen.usedLcmv == useMvdr);

    Map<std::complex<double>> projected(rows, cols);
    bank.projectMapWithFrozenWeights(ptrs, frozen, projected);

    REQUIRE(projected.delay == expectedDelay);
    REQUIRE(projected.doppler == expectedDoppler);

    for (uint32_t r = 0; r < rows; ++r)
    {
      for (uint32_t col = 0; col < cols; ++col)
      {
        const auto cell = bank.projectCellWithFrozenWeights(ptrs, r, col, frozen);
        REQUIRE(cell.has_value());
        REQUIRE(std::abs(projected.data[r][col] - *cell) < 1e-13);
      }
    }
  }

  // Error handling checks
  CoherentBeamBank::FrozenWindowWeights invalidFrozen;
  REQUIRE(!bank.projectCellWithFrozenWeights(ptrs, 0, 0, invalidFrozen).has_value());
  Map<std::complex<double>> out(rows, cols);
  REQUIRE_THROWS_AS(bank.projectMapWithFrozenWeights(ptrs, invalidFrozen, out), std::invalid_argument);

  const auto validFrozen = bank.freezeBeamWeightsAt(ptrs, 6, 7, nullptr);
  REQUIRE(!bank.projectCellWithFrozenWeights(ptrs, rows, 0, validFrozen).has_value());
  REQUIRE(!bank.projectCellWithFrozenWeights(ptrs, 0, cols, validFrozen).has_value());
  Map<std::complex<double>> wrongOut(rows - 1, cols);
  REQUIRE_THROWS_AS(bank.projectMapWithFrozenWeights(ptrs, validFrozen, wrongOut), std::invalid_argument);
}
