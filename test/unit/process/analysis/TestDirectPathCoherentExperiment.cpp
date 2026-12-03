#include "process/integration/DirectPathCoherentExperiment.h"
#include "process/integration/CoherentFamilySelector.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <random>
#include <iostream>

namespace {
using Experiment = blah2::integration::DirectPathCoherentExperiment;
using Complex = Experiment::Complex;
Experiment::Config experimentConfig() {
  Experiment::Config config;
  config.channelIds = {7, 2}; config.anchorChannelId = 7;
  config.spatialCoefficients = {1 / std::sqrt(2.0), Complex{0, -1 / std::sqrt(2.0)}};
  config.temporal.delayMotionBins = config.temporal.dopplerMotionBins = 0;
  config.temporal.minimumCoherence = .8;
  return config;
}
Experiment::Frame lineage(uint64_t sequence) {
  return {3, sequence, (sequence - 1) * 8, sequence * 8, 527000000, 9, 80, true, true};
}
Experiment::ComplexMap oneCell(double doppler = 0) {
  Experiment::ComplexMap map(1, 1); map.delay = {0}; map.doppler = {doppler}; return map;
}
std::optional<Experiment::Pilot> pilot(const Experiment::Frame& frame, double phase) {
  std::vector<Complex> reference(8, std::polar(1.0, -phase)), anchor(8, Complex{1, 0});
  return Experiment::estimatePilot(reference.data(), anchor.data(), anchor.size(), frame, 7);
}
Experiment::Config dyadicConfig() {
  auto config = experimentConfig(); config.temporal.minimumCoherence = 0;
  config.temporal.dyadicMinimumCoherence = .8;
  return config;
}
Experiment::Result dyadicStep(Experiment& engine, const Experiment::Frame& frame,
    Complex value, bool phaseAvailable = true) {
  auto first = oneCell(), second = oneCell(), power = oneCell();
  first.data[0][0] = value; second.data[0][0] = Complex{0, 1} * value;
  power.data[0][0] = 2 * std::norm(value);
  auto result = engine.process({&first, &second}, {7, 2}, frame,
    phaseAvailable ? pilot(frame, 0) : std::nullopt, power);
  result.powerFallback = nullptr; // The returned owned banks outlive this local input.
  return result;
}
}

TEST_CASE("direct-path experiment preserves spatial and temporal coherent gain", "[direct-path-experiment]") {
  Experiment engine(experimentConfig(), true);
  auto first = oneCell(2.5), second = oneCell(2.5), fallback = oneCell(2.5);
  fallback.data[0][0] = {13, 0};
  Experiment::Result result;
  constexpr double tau = 6.2831853071795864769;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    const double referenceGauge = .37 * double(sequence * sequence);
    const auto signal = std::polar(1.0, tau * 2.5 * .1 * double(sequence - 1) + referenceGauge);
    first.data[0][0] = signal; second.data[0][0] = Complex{0, 1} * signal;
    const auto frame = lineage(sequence);
    result = engine.process({&first, &second}, {7, 2}, frame, pilot(frame, referenceGauge), fallback);
  }
  REQUIRE(result.powerFallback == &fallback);
  REQUIRE(fallback.data[0][0] == Complex{13, 0});
  REQUIRE_FALSE(result.nullCalibrated);
  REQUIRE(result.declaredPerCellTrials == 3);
  for (std::size_t bank = 0; bank < 3; ++bank) {
    REQUIRE_FALSE(result.usePowerFallback(bank, 0));
    REQUIRE(result.banks[bank].coherence[0] == Catch::Approx(1).margin(1e-12));
    REQUIRE(std::norm(result.banks[bank].map->data[0][0]) ==
      Catch::Approx(2.0 * double(2u << bank)).margin(1e-10));
    const auto hybrid = result.hybridAt(bank, 0);
    REQUIRE(hybrid.valid); REQUIRE(hybrid.coherent);
    REQUIRE(hybrid.amplitude == result.banks[bank].map->data[0][0]);
    REQUIRE(result.noncoherent.banks[bank + 1].detectorPower[0] == 13);
  }
  REQUIRE(result.sourceCount == 8);
  REQUIRE(result.sources[0].firstSample == 56);
  REQUIRE(result.sources[7].endSample == 8);
  REQUIRE(result.banks[2].sampleRateHz == 80);
  REQUIRE(result.banks[2].firstSamples == std::array<uint64_t, 8>{56, 48, 40, 32, 24, 16, 8, 0});
  REQUIRE(result.banks[2].lineageAt(0).supportSequences() ==
    std::vector<uint64_t>{8, 7, 6, 5, 4, 3, 2, 1});
}

TEST_CASE("dyadic expiry retains the longest coherent eight-CPI segment", "[direct-path-experiment][dyadic-expiry]") {
  auto config = dyadicConfig(); Experiment engine(config, true);
  Experiment::Result coherent;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    coherent = dyadicStep(engine, lineage(sequence), {1, 0});
  const auto result = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0);
  REQUIRE(result.valid); REQUIRE_FALSE(result.nullCalibrated);
  REQUIRE(std::string(result.partitionPolicy) == blah2::integration::CoherentPathEvidence::dyadicPartitionPolicy);
  REQUIRE(result.minimumCoherence == .8);
  REQUIRE(result.segmentCount == 1); REQUIRE(result.examinedSegments == 1);
  REQUIRE(result.segments[0].firstAge == 0); REQUIRE(result.segments[0].length == 8);
  REQUIRE(result.segments[0].coherence == Catch::Approx(1));
  REQUIRE(result.score == Catch::Approx(16));
  REQUIRE(result.score == Catch::Approx(coherent.coherentAt(2, 0).power));
  REQUIRE(result.lineage.supportSequences() == coherent.banks[2].lineageAt(0).supportSequences());
  const auto hash = Experiment::configurationSha256(config);
  config.temporal.dyadicMinimumCoherence = .9;
  REQUIRE(Experiment::configurationSha256(config) != hash);
  config.temporal.dyadicMinimumCoherence.reset();
  REQUIRE(Experiment::configurationSha256(config) != hash);
}

TEST_CASE("dyadic expiry splits a phase break without crossing it", "[direct-path-experiment][dyadic-expiry]") {
  Experiment engine(dyadicConfig(), true);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    dyadicStep(engine, lineage(sequence), {sequence <= 4 ? 1. : -1., 0});
  const auto result = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0);
  REQUIRE(result.valid); REQUIRE(result.segmentCount == 2); REQUIRE(result.examinedSegments == 3);
  REQUIRE(result.score == Catch::Approx(8));
  for (uint32_t group = 0; group < 2; ++group) {
    REQUIRE(result.segments[group].firstAge == group * 4);
    REQUIRE(result.segments[group].length == 4);
    REQUIRE(result.segments[group].coherence == Catch::Approx(1));
  }
}

TEST_CASE("dyadic expiry emits a disjoint mixed partition with exact source lineage", "[direct-path-experiment][dyadic-expiry]") {
  Experiment engine(dyadicConfig(), true);
  const std::array<double, 8> newestFirst{1, 1, 1, 1, -1, -1, 1, -1};
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    dyadicStep(engine, lineage(sequence), {newestFirst[8 - sequence], 0});
  const auto result = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0);
  REQUIRE(result.valid); REQUIRE(result.segmentCount == 4); REQUIRE(result.examinedSegments == 7);
  const std::array<uint32_t, 4> lengths{4, 2, 1, 1};
  std::vector<uint64_t> covered; uint32_t first = 0; double weighted = 0;
  for (uint32_t group = 0; group < result.segmentCount; ++group) {
    const auto& segment = result.segments[group];
    weighted += segment.power * segment.length / 8.;
    REQUIRE(segment.length == lengths[group]); REQUIRE(segment.firstAge == first);
    REQUIRE(segment.lineage.depth == segment.length);
    REQUIRE(segment.lineage.epoch == 3);
    REQUIRE(segment.lineage.newestSequence == 8 - first);
    for (uint32_t age = 0; age < segment.length; ++age) {
      const auto sequence = 8 - first - age; const auto source = lineage(sequence);
      REQUIRE(segment.lineage.sequences[age] == sequence);
      REQUIRE(segment.lineage.firstSamples[age] == source.firstSample);
      REQUIRE(segment.lineage.endSamples[age] == source.endSample);
      covered.push_back(sequence);
    }
    first += segment.length;
  }
  REQUIRE(result.score == weighted);
  REQUIRE(first == 8); REQUIRE(covered == result.lineage.supportSequences());
  std::sort(covered.begin(), covered.end());
  REQUIRE(std::adjacent_find(covered.begin(), covered.end()) == covered.end());
}

TEST_CASE("dyadic singleton limit equals matched noncoherent eight-CPI power", "[direct-path-experiment][dyadic-expiry]") {
  Experiment engine(dyadicConfig(), true); Experiment::Result noncoherent;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    noncoherent = dyadicStep(engine, lineage(sequence), {sequence % 2 ? 1. : -2., 0});
  const auto result = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0);
  REQUIRE(result.valid); REQUIRE(result.segmentCount == 8); REQUIRE(result.examinedSegments == 15);
  REQUIRE(result.score == Catch::Approx(5));
  REQUIRE(result.score == result.matchedNoncoherentScore);
  REQUIRE(result.score == Catch::Approx(noncoherent.noncoherentAt(2, 0).power));
  for (uint32_t group = 0; group < 8; ++group) {
    REQUIRE(result.segments[group].firstAge == group); REQUIRE(result.segments[group].length == 1);
  }
}

TEST_CASE("dyadic segment scales preserve a weak coherent sibling and exact native singletons", "[direct-path-experiment][dyadic-expiry]") {
  auto config = dyadicConfig(); config.spatialCoefficients = {1., 0.}; config.matchedProjectionPower = true;
  config.temporal.refineDopplerPhase = true;
  Experiment engine(config, true); Experiment::Result native;
  std::array<double, 8> newestFirst{1e150, -1e150, 1e150, -1e150, 1e-20, 1e-20, 1e-20, 1e-20};
  SECTION("a weak coherent child owns its own numerical scale") {}
  SECTION("all singletons equal canonical NC8 bit for bit") {
    newestFirst = {0x1.c1521233f71d5p+0, -0x1.961517ac73d4fp+0, 0x1.b291fcf6ebee5p+0,
      -0x1.93758fb9a67f2p+0, 0x1.8c8593562c0e9p+0, -0x1.86b5db44fd5a1p+0,
      0x1.f951f85907cafp-1, -0x1.c5ab5fabeca34p+0};
  }
  auto first = oneCell(), second = oneCell(), power = oneCell();
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    first.data[0][0] = {newestFirst[8 - sequence], 0}; power.data[0][0] = std::norm(first.data[0][0]);
    const auto frame = lineage(sequence);
    native = engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), power);
  }
  const auto result = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0);
  REQUIRE(result.valid); REQUIRE(result.canonicalNcComparable);
  REQUIRE(result.score >= result.matchedNoncoherentScore);
  if (newestFirst[0] == 1e150) {
    REQUIRE(result.segmentCount == 5); REQUIRE(result.segments[4].firstAge == 4);
    REQUIRE(result.segments[4].length == 4); REQUIRE(result.segments[4].coherence == Catch::Approx(1));
    REQUIRE(result.segments[4].power == Catch::Approx(4e-40).epsilon(1e-12));
    double weighted = 0;
    for (uint32_t group = 0; group < result.segmentCount; ++group)
      weighted += result.segments[group].power * result.segments[group].length / 8.;
    REQUIRE(result.score == Catch::Approx(weighted).epsilon(1e-14));
    REQUIRE(std::isfinite(result.score));
    REQUIRE(result.score >= native.noncoherentAt(2, 0).power);
  } else {
    REQUIRE(result.segmentCount == 8);
    REQUIRE(result.score == native.noncoherentAt(2, 0).power);
    const auto residual = engine.dyadicCoherenceExpiry({8, 0, 10, {}}, 0);
    REQUIRE(residual.segmentCount == 8); REQUIRE(residual.score == native.noncoherentAt(2, 0).power);
  }
  const auto audit = engine.auditPowerPath(0, 8, 0, 0);
  for (uint32_t group = 0; group < result.segmentCount; ++group) if (result.segments[group].length == 1) {
    const auto age = result.segments[group].firstAge;
    REQUIRE(result.segments[group].power == audit.samples[age]);
    REQUIRE(result.sourceCells[age] == audit.cells[age]);
    REQUIRE(result.segments[group].lineage.sequences[0] == result.lineage.sequences[age]);
  }
}

TEST_CASE("dyadic fractional singletons remain distinct from canonical nearest-cell NC", "[direct-path-experiment][dyadic-expiry]") {
  auto config = dyadicConfig(); config.spatialCoefficients = {1., 0.}; config.matchedProjectionPower = true;
  config.temporal.interpolateDelay = true; config.temporal.delayDriftPerHz = -.5;
  Experiment engine(config, true);
  Experiment::ComplexMap first(1, 33), second(1, 33), power(1, 33);
  for (auto* map : {&first, &second, &power}) {
    map->doppler = {.25}; for (int column = 0; column < 33; ++column) map->delay.push_back(column);
  }
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (uint32_t column = 0; column < 33; ++column) {
      first.data[0][column] = std::polar(1 + .1 * column, 2 * std::acos(-1.) * .025 * (sequence - 1)) *
        (sequence % 2 ? 1. : -1.);
      power.data[0][column] = std::norm(first.data[0][column]);
    }
    const auto frame = lineage(sequence);
    engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), power);
  }
  const auto result = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 16);
  REQUIRE(result.valid); REQUIRE_FALSE(result.canonicalNcComparable); REQUIRE(result.segmentCount == 8);
  REQUIRE(std::isfinite(result.score));
  REQUIRE(std::find(result.sourceCells.begin(), result.sourceCells.end(), UINT64_MAX) != result.sourceCells.end());
}

TEST_CASE("dyadic children retain their declared eight-CPI residual phase trajectory", "[direct-path-experiment][dyadic-expiry]") {
  auto config = dyadicConfig(); config.temporal.refineDopplerPhase = true;
  Experiment engine(config, true);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    dyadicStep(engine, lineage(sequence), std::polar(1., std::acos(-1.) * (sequence - 1) / 4));
  const auto matched = engine.dyadicCoherenceExpiry({8, 0, 10, {}}, 0);
  REQUIRE(matched.valid); REQUIRE(matched.segmentCount == 1); REQUIRE(matched.score == Catch::Approx(16));
  const auto fixedZero = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0);
  REQUIRE(fixedZero.valid); REQUIRE(fixedZero.segmentCount == 4);
  REQUIRE(fixedZero.hypothesis.phase == 0);
  REQUIRE(fixedZero.score == Catch::Approx(2 + std::sqrt(2.)));
  for (uint32_t group = 0; group < 4; ++group) REQUIRE(fixedZero.segments[group].length == 2);
  REQUIRE(fixedZero.fullWindowCoherence == Catch::Approx(0).margin(1e-28));
  REQUIRE(matched.fullWindowCoherence == Catch::Approx(1));
  // Enumerating the declared family cannot change sampling, denominators or
  // source lineage. The direct phasor sum is independent of the partitioner.
  for (uint32_t phase = 0; phase < 16; ++phase) {
    const auto trial = engine.dyadicCoherenceExpiry({8, 0, phase, {}}, 0);
    const int offset = !phase ? 0 : phase <= 8 ? int(phase) - 9 : int(phase) - 8;
    Complex sum{};
    for (uint32_t age = 0; age < 8; ++age)
      sum += std::polar(1., 2 * std::acos(-1.) * (offset - 2) * age / 16.);
    REQUIRE(trial.fullWindowCoherence == Catch::Approx(std::norm(sum) / 64.).margin(1e-14));
    REQUIRE(trial.valid); REQUIRE_FALSE(trial.nullCalibrated);
    REQUIRE(trial.matchedNoncoherentScore == fixedZero.matchedNoncoherentScore);
    REQUIRE(trial.sourceCells == fixedZero.sourceCells);
    REQUIRE(trial.lineage.sequences == fixedZero.lineage.sequences);
    REQUIRE(trial.lineage.firstSamples == fixedZero.lineage.firstSamples);
    REQUIRE(trial.lineage.endSamples == fixedZero.lineage.endSamples);
  }
  REQUIRE(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0).score == fixedZero.score);
}

TEST_CASE("dyadic expiry preserves one moving trajectory through a phase break", "[direct-path-experiment][dyadic-expiry]") {
  auto config = dyadicConfig(); config.temporal.delayMotionBins = config.temporal.dopplerMotionBins = 1;
  Experiment engine(config, true);
  Experiment::ComplexMap first(9, 9), second(9, 9), power(9, 9);
  for (auto* map : {&first, &second, &power}) for (int index = 0; index < 9; ++index) {
    map->delay.push_back(index); map->doppler.push_back(index);
  }
  double cycles = 0;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (auto* map : {&first, &second, &power})
      for (auto& row : map->data) std::fill(row.begin(), row.end(), Complex{});
    if (sequence > 1) cycles += .1 * (double(sequence) - .5);
    first.data[sequence][sequence] = std::polar(1., 2 * std::acos(-1.) * cycles) * (sequence <= 4 ? 1. : -1.);
    second.data[sequence][sequence] = Complex{0, 1} * first.data[sequence][sequence];
    power.data[sequence][sequence] = 2;
    const auto frame = lineage(sequence);
    engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), power);
  }
  const auto result = engine.dyadicCoherenceExpiry({8, 0, 0, {1, 1}}, 80);
  REQUIRE(result.valid); REQUIRE(result.segmentCount == 2); REQUIRE(result.score == Catch::Approx(8));
  REQUIRE(result.hypothesis.motion.delay == 1); REQUIRE(result.hypothesis.motion.doppler == 1);
  for (uint32_t group = 0; group < 2; ++group) {
    REQUIRE(result.segments[group].length == 4);
    REQUIRE(result.segments[group].lineage.delayMotion == 1);
    REQUIRE(result.segments[group].lineage.dopplerMotion == 1);
  }
}

TEST_CASE("dyadic expiry refuses unavailable histories and invalid policy boundaries", "[direct-path-experiment][dyadic-expiry]") {
  using Evidence = blah2::integration::CoherentPathEvidence;
  for (double threshold : {0., -1., 1.01, std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity()}) {
    auto config = dyadicConfig(); config.temporal.dyadicMinimumCoherence = threshold;
    REQUIRE_THROWS_AS(Experiment(config, true), std::invalid_argument);
  }
  auto config = dyadicConfig(); Experiment engine(config, true);
  for (uint64_t sequence = 1; sequence <= 7; ++sequence)
    dyadicStep(engine, lineage(sequence), {1, 0});
  REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
  dyadicStep(engine, lineage(8), {1, 0});
  REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({4, 0, 0, {}}, 0), std::invalid_argument);
  REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 1), std::invalid_argument);
  REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 1, 0, {}}, 0), std::invalid_argument);
  REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 1, {}}, 0), std::invalid_argument);
  blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
  REQUIRE_THROWS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0, &expired));
  SECTION("phase loss resets the entire coherent history") {
    dyadicStep(engine, lineage(9), {1, 0}, false);
    REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
    for (uint64_t sequence = 10; sequence <= 16; ++sequence)
      dyadicStep(engine, lineage(sequence), {1, 0});
    REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
    dyadicStep(engine, lineage(17), {1, 0});
    REQUIRE(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0).lineage.supportSequences() ==
      std::vector<uint64_t>{17, 16, 15, 14, 13, 12, 11, 10});
  }
  SECTION("gaps and reordered sources cannot be partitioned across") {
    dyadicStep(engine, lineage(10), {1, 0});
    REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
    dyadicStep(engine, lineage(10), {1, 0});
    REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
  }
  SECTION("exact capture intervals are required even for canonical generic history") {
    Evidence generic(config.temporal); auto map = oneCell(); map.data[0][0] = {1, 0};
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      generic.process(map, 3, sequence, (sequence - 1) * 8, 80);
    REQUIRE_THROWS_AS(generic.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
  }
  SECTION("the policy is disabled unless explicitly bound") {
    config.temporal.dyadicMinimumCoherence.reset(); Experiment disabled(config, true);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      dyadicStep(disabled, lineage(sequence), {1, 0});
    REQUIRE_THROWS_AS(disabled.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
  }
  SECTION("unsupported source geometry cannot be rescued by singleton segments") {
    config.temporal.delayMotionBins = 1; Evidence generic(config.temporal);
    auto map = oneCell(); map.data[0][0] = {1, 0};
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      generic.process(map, 3, sequence, (sequence - 1) * 8, 80, nullptr, sequence * 8);
    const auto unsupported = generic.dyadicCoherenceExpiry({8, 0, 0, {1, 0}}, 0);
    REQUIRE_FALSE(unsupported.valid); REQUIRE(unsupported.segmentCount == 0);
    REQUIRE(unsupported.examinedSegments == 0);
  }
  SECTION("nonfinite input invalidates the history") {
    dyadicStep(engine, lineage(9), {std::numeric_limits<double>::quiet_NaN(), 0});
    REQUIRE_THROWS_AS(engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0), std::invalid_argument);
  }
  SECTION("zero energy reaches finite zero-power singletons") {
    engine.reset();
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      dyadicStep(engine, lineage(sequence), {0, 0});
    const auto zero = engine.dyadicCoherenceExpiry({8, 0, 0, {}}, 0);
    REQUIRE(zero.valid); REQUIRE(zero.segmentCount == 8); REQUIRE(zero.examinedSegments == 15);
    REQUIRE(zero.score == 0);
  }
}

TEST_CASE("independent evidence families overlap with exact results and joined failures", "[direct-path-experiment][family-overlap]") {
  using Reduction = blah2::integration::CoherentReduction;
  struct Failure {};
  struct Backend : Reduction::Backend {
    std::function<void()> entered;
    bool fail = false;
    bool exactFloat64Available() const noexcept override { return true; }
    Reduction::Status execute(const Reduction::Request&, std::vector<Reduction::Cell>&) override {
      if (entered) entered();
      if (fail) throw Failure{};
      return Reduction::Status::unsupported;
    }
    std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
      std::vector<Reduction::Cell> ignored; execute(*requests.front(), ignored);
      return std::vector<Reduction::Result>(requests.size());
    }
  };
  for (bool selected : {false, true}) {
    auto config = experimentConfig(); config.temporal.delayMotionBins = config.temporal.dopplerMotionBins = 1;
    config.temporal.refineDopplerPhase = true; config.temporal.minimumCoherence = .1;
    if (selected) {
      config.selectedBeamProjection = true; config.spatialCoefficients.clear(); config.declaredSpatialTrials = 2;
      config.temporal.beamCount = config.fallbackBeamCount = 2; config.fallbackBeamTolerance = 0;
    }
    auto backend = std::make_shared<Backend>();
    Experiment serial(config, true), parallel(config, true, backend);
    blah2::utility::FixedExecutor executor(2);
    Experiment::ComplexMap first(7, 11), second(7, 11), winner(7, 11), power(7, 11);
    std::vector<uint32_t> beams(77);
    for (auto* map : {&first, &second, &winner, &power}) {
      for (unsigned c = 0; c < 11; ++c) map->delay.push_back(c);
      for (int r = -3; r <= 3; ++r) map->doppler.push_back(r);
    }
    const auto step = [&](Experiment& engine, uint64_t sequence, blah2::utility::FixedExecutor* workers,
        bool phaseAvailable = true) {
      const auto frame = lineage(sequence);
      return engine.process({&first, &second}, config.channelIds, frame,
        phaseAvailable ? pilot(frame, 0) : std::nullopt, power,
        selected ? &beams : nullptr, nullptr, nullptr, selected ? &winner : nullptr, workers);
    };
    const auto equal = [&](const Experiment::Result& a, const Experiment::Result& b) {
      REQUIRE(a.reason == b.reason); REQUIRE(a.sourceCount == b.sourceCount);
      REQUIRE(a.producer().configurationSha256 == b.producer().configurationSha256);
      for (size_t bank = 0; bank < 3; ++bank) for (uint64_t cell = 0; cell < 77; ++cell)
        for (bool coherent : {false, true}) {
          const auto x = coherent ? a.coherentAt(bank, cell) : a.noncoherentAt(bank, cell);
          const auto y = coherent ? b.coherentAt(bank, cell) : b.noncoherentAt(bank, cell);
          REQUIRE(x.valid == y.valid); REQUIRE(x.amplitude == y.amplitude); REQUIRE(x.power == y.power);
          REQUIRE(x.lineage.supportSequences() == y.lineage.supportSequences());
          REQUIRE(x.lineage.firstSamples == y.lineage.firstSamples); REQUIRE(x.lineage.endSamples == y.lineage.endSamples);
          REQUIRE(x.lineage.delayMotion == y.lineage.delayMotion); REQUIRE(x.lineage.dopplerMotion == y.lineage.dopplerMotion);
        }
    };
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      for (unsigned r = 0; r < 7; ++r) for (unsigned c = 0; c < 11; ++c) {
        const auto cell = r * 11 + c; beams[cell] = cell % 2 + 1;
        first.data[r][c] = std::polar(1. + cell % 9, .11 * sequence * (r + 1));
        second.data[r][c] = first.data[r][c] * Complex{.25, 1};
        winner.data[r][c] = beams[cell] == 1 ? first.data[r][c] : second.data[r][c];
        power.data[r][c] = std::norm(winner.data[r][c]);
      }
      auto expected = step(serial, sequence, nullptr);
      if (sequence != 2) { equal(expected, step(parallel, sequence, &executor)); continue; }
      // Hold both existing workers so NC cannot start. The coherent backend
      // must run on the caller and release them: serial NC-first scheduling
      // reaches the bounded deadline and fails this test.
      std::array<std::promise<void>, 2> ready;
      std::promise<void> release; auto released = release.get_future().share();
      std::atomic<bool> timedOut{false}; std::array<std::future<void>, 2> blockers;
      for (size_t i = 0; i < blockers.size(); ++i) blockers[i] = executor.submit([&, i] {
        ready[i].set_value();
        if (released.wait_until(std::chrono::steady_clock::now() + std::chrono::seconds(5)) != std::future_status::ready)
          timedOut = true;
      });
      bool admitted = true;
      for (auto& item : ready) admitted &= item.get_future().wait_until(std::chrono::steady_clock::now() +
        std::chrono::seconds(5)) == std::future_status::ready;
      if (!admitted) { release.set_value(); for (auto& blocker : blockers) blocker.get(); }
      REQUIRE(admitted);
      bool sawReduction = false;
      backend->entered = [&] { sawReduction = true; release.set_value(); };
      auto actual = step(parallel, sequence, &executor);
      for (auto& blocker : blockers) blocker.get();
      backend->entered = {};
      REQUIRE(sawReduction); REQUIRE_FALSE(timedOut); equal(expected, actual);
    }
    equal(step(serial, 9, nullptr, false), step(parallel, 9, &executor, false));
    equal(step(serial, 10, nullptr), step(parallel, 10, &executor));
    // Both branches fail: retain the serial NC rejection, discard speculative
    // coherent banks and restart both histories only after the worker joins.
    power.data[0][0] = {-1, 0}; backend->fail = true;
    auto rejected = step(parallel, 11, &executor);
    equal(step(serial, 11, nullptr), rejected);
    REQUIRE(rejected.reason == "power_lineage_or_numeric_rejection"); REQUIRE(rejected.sourceCount == 0);
    for (const auto& bank : rejected.banks) REQUIRE_FALSE(bank.ready);
    power.data[0][0] = {1, 0}; backend->fail = false;
    equal(step(serial, 12, nullptr), step(parallel, 12, &executor));
    backend->fail = true;
    REQUIRE_THROWS_AS(step(parallel, 13, &executor), Failure);
    backend->fail = false;
    REQUIRE(step(parallel, 14, &executor).reason == "warmup");
  }
}

TEST_CASE("direct-path pilot measures reference gauge independently of eigenweights", "[direct-path-experiment]") {
  const auto frame = lineage(1);
  const auto first = pilot(frame, .2), rotated = pilot(frame, 1.1);
  REQUIRE(first); REQUIRE(rotated);
  REQUIRE(std::arg(rotated->normalizedCorrelation / first->normalizedCorrelation) ==
    Catch::Approx(.9).margin(1e-12));
  REQUIRE(rotated->coherence == Catch::Approx(1));
  auto invalidFrame = frame; invalidFrame.endSample++;
  std::vector<Complex> values(8, Complex{1, 0});
  REQUIRE_FALSE(Experiment::estimatePilot(values.data(), values.data(), 8, invalidFrame, 7));
  values[0] = {std::numeric_limits<double>::quiet_NaN(), 0};
  REQUIRE_FALSE(Experiment::estimatePilot(values.data(), values.data(), 8, frame, 7));
}

TEST_CASE("dedicated physical pilot gauge is separate from surveillance CAF channels", "[direct-path-experiment][coherent-b210]") {
  auto config = experimentConfig();
  config.channelIds = {1}; config.spatialCoefficients = {1.}; config.anchorChannelId = 0;
  Experiment engine(config, true);
  auto map = oneCell(), fallback = oneCell(); fallback.data[0][0] = 1.;
  for (uint64_t sequence = 1; sequence <= 9; ++sequence) {
    const auto frame = lineage(sequence);
    const double phase = .37 * sequence * sequence;
    std::vector<Complex> reference(8, std::polar(1., -phase)), rawReference(8, Complex{1., 0});
    const auto measured = Experiment::estimatePilot(reference.data(), rawReference.data(), 8, frame,
      sequence == 9 ? 1 : 0);
    REQUIRE(measured);
    map.data[0][0] = std::polar(1., phase);
    const auto result = engine.process({&map}, {1}, frame, measured, fallback);
    for (size_t bank = 0; bank < result.banks.size(); ++bank) {
      const uint32_t depth = 2u << bank;
      REQUIRE(result.noncoherent.banks[bank + 1].ready == (sequence >= depth));
      REQUIRE(result.banks[bank].ready == (sequence >= depth && sequence < 9));
      if (sequence >= depth) REQUIRE(result.noncoherent.banks[bank + 1].detectorPower[0] == 1.);
      if (result.banks[bank].ready)
        REQUIRE(std::norm(result.banks[bank].map->data[0][0]) == Catch::Approx(double(depth)).margin(1e-10));
    }
    if (sequence == 9) REQUIRE(result.reason == "pilot_identity_unavailable");
  }
  config.anchorChannelId = UINT32_MAX;
  REQUIRE_THROWS_AS(Experiment(config, true), std::invalid_argument);
}

TEST_CASE("direct-path experiment falls back without bridging invalid input", "[direct-path-experiment]") {
  Experiment engine(experimentConfig(), true);
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  first.data[0][0] = 1; second.data[0][0] = Complex{0, 1}; fallback.data[0][0] = 7;
  const auto step = [&](Experiment::Frame frame, std::optional<Experiment::Pilot> anchor) {
    return engine.process({&first, &second}, {7, 2}, frame, anchor, fallback);
  };
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) step(lineage(sequence), pilot(lineage(sequence), 0));
  auto weak = pilot(lineage(3), 0); weak->normalizedCorrelation = .1; weak->coherence = .01;
  auto result = step(lineage(3), weak);
  REQUIRE(result.reason == "pilot_quality"); REQUIRE(result.usePowerFallback(0, 0));
  REQUIRE(result.powerFallback == &fallback);
  REQUIRE(result.hybridAt(0, 0).valid);
  REQUIRE_FALSE(result.hybridAt(0, 0).coherent);
  REQUIRE(result.hybridAt(0, 0).power == 7);
  REQUIRE(result.hybridAt(0, 0).lineage.supportSequences() == std::vector<uint64_t>{3, 2});
  REQUIRE(step(lineage(4), pilot(lineage(4), 0)).reason == "warmup");
  REQUIRE_FALSE(step(lineage(5), pilot(lineage(5), 0)).usePowerFallback(0, 0));
  auto changed = lineage(6); changed.gainCalibrationEpoch++;
  result = step(changed, pilot(changed, 0));
  REQUIRE(result.reason == "lineage_reset"); REQUIRE(result.usePowerFallback(0, 0));
  result = step(lineage(7), pilot(lineage(6), 0));
  REQUIRE(result.reason == "pilot_identity_unavailable");
  REQUIRE(result.usePowerFallback(0, 0)); REQUIRE(fallback.data[0][0] == Complex{7, 0});
}

TEST_CASE("direct-path experiment rejects changed hops and incoherent paths", "[direct-path-experiment]") {
  Experiment engine(experimentConfig(), true);
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  const auto step = [&](Experiment::Frame frame, double phase) {
    first.data[0][0] = std::polar(1.0, phase); second.data[0][0] = Complex{0, 1} * first.data[0][0];
    return engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), fallback);
  };
  step(lineage(1), 0);
  auto result = step(lineage(2), 3.14159265358979323846);
  REQUIRE(result.banks[0].ready); REQUIRE(result.usePowerFallback(0, 0));
  auto gap = lineage(3); gap.firstSample += 8; gap.endSample += 8;
  result = step(gap, 0);
  REQUIRE(result.reason == "lineage_reset"); REQUIRE(result.usePowerFallback(0, 0));
  auto unavailable = lineage(4); unavailable.samplePositionAvailable = false;
  result = step(unavailable, 0);
  REQUIRE(result.reason == "capture_lineage_unavailable");
}

TEST_CASE("direct-path experiment bounds and trial count are explicit", "[direct-path-experiment]") {
  auto config = experimentConfig();
  REQUIRE_THROWS(Experiment(config, false));
  config.spatialCoefficients[0] = 1;
  REQUIRE_THROWS(Experiment(config, true));
  config = experimentConfig(); config.temporal.delayMotionBins = 2;
  config.temporal.dopplerMotionBins = 4; config.declaredSpatialTrials = 12;
  Experiment engine(config, true);
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  auto frame = lineage(1);
  auto result = engine.process({&first, &second}, {2, 7}, frame, pilot(frame, 0), fallback);
  REQUIRE(result.reason == "channel_identity");
  REQUIRE(result.declaredPerCellTrials == 12 * 3 * 5 * 9);
  REQUIRE_FALSE(result.nullCalibrated);
  first.data[0][0] = {std::numeric_limits<double>::infinity(), 0};
  result = engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), fallback);
  REQUIRE(result.reason == "map_invalid");
}

TEST_CASE("direct-path experiment integrates moving complex paths", "[direct-path-experiment]") {
  auto config = experimentConfig();
  config.temporal.delayMotionBins = config.temporal.dopplerMotionBins = 1;
  Experiment engine(config, true);
  Experiment::ComplexMap first(9, 9), second(9, 9), fallback(9, 9);
  for (auto* map : {&first, &second, &fallback}) {
    for (int index = 0; index < 9; ++index) {
      map->delay.push_back(index); map->doppler.push_back(index);
    }
  }
  double phaseCycles = 0;
  Experiment::Result result;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (auto* map : {&first, &second})
      for (auto& row : map->data) std::fill(row.begin(), row.end(), Complex{});
    if (sequence > 1) phaseCycles += .1 * (double(sequence) - .5);
    const double gauge = -.43 * double(sequence);
    first.data[sequence][sequence] = std::polar(1.0, 6.2831853071795864769 * phaseCycles + gauge);
    second.data[sequence][sequence] = Complex{0, 1} * first.data[sequence][sequence];
    const auto frame = lineage(sequence);
    result = engine.process({&first, &second}, {7, 2}, frame, pilot(frame, gauge), fallback);
  }
  REQUIRE_FALSE(result.usePowerFallback(2, 80));
  REQUIRE(std::norm(result.banks[2].map->data[8][8]) == Catch::Approx(16).margin(1e-10));
  REQUIRE(result.banks[2].motion[80].delay == 1);
  REQUIRE(result.banks[2].motion[80].doppler == 1);
  REQUIRE(result.declaredPerCellTrials == 27);
}

TEST_CASE("fixed direct-path coherent statistic preserves independent noise scale", "[direct-path-experiment]") {
  auto config = experimentConfig(); config.temporal.minimumCoherence = 0;
  Experiment engine(config, true);
  std::mt19937 generator(9031);
  std::normal_distribution<double> normal(0, 1 / std::sqrt(2.0));
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  double total = 0;
  for (unsigned trial = 0; trial < 512; ++trial) {
    engine.reset();
    Experiment::Result result;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      first.data[0][0] = {normal(generator), normal(generator)};
      second.data[0][0] = {normal(generator), normal(generator)};
      const auto frame = lineage(sequence);
      result = engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), fallback);
    }
    REQUIRE_FALSE(result.usePowerFallback(2, 0));
    total += std::norm(result.banks[2].map->data[0][0]);
  }
  // One fixed path and beam, independent complex Gaussian channels/CPIs.
  // This checks normalization only, not the searched detector's null tail.
  REQUIRE(total / 512 == Catch::Approx(1).margin(.15));
}

TEST_CASE("direct-path coherent accumulation scales large finite inputs", "[direct-path-experiment]") {
  auto config = experimentConfig();
  config.channelIds = {7}; config.spatialCoefficients = {1};
  Experiment engine(config, true);
  auto channel = oneCell(), fallback = oneCell();
  Experiment::Result result;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    channel.data[0][0] = {1e200, 0};
    const auto frame = lineage(sequence);
    result = engine.process({&channel}, {7}, frame, pilot(frame, 0), fallback);
  }
  REQUIRE_FALSE(result.usePowerFallback(2, 0));
  REQUIRE(std::isfinite(result.banks[2].map->data[0][0].real()));
  REQUIRE(result.banks[2].map->data[0][0].real() ==
    Catch::Approx(std::sqrt(8.0) * 1e200).epsilon(1e-12));
  REQUIRE(result.banks[2].coherence[0] == Catch::Approx(1));

  engine.reset();
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    channel.data[0][0] = {1.7e308, 0};
    const auto frame = lineage(sequence);
    result = engine.process({&channel}, {7}, frame, pilot(frame, 0), fallback);
  }
  REQUIRE(result.usePowerFallback(0, 0));
  REQUIRE(result.banks[0].map->data[0][0] == Complex{});
}

TEST_CASE("hybrid phase fallback preserves exact canonical power and source CPI deduplication",
  "[direct-path-experiment]") {
  Experiment engine(experimentConfig(), true);
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  blah2::integration::ConfirmationLedger ledger;
  Experiment::Result result;
  for (uint64_t sequence = 1; sequence <= 16; ++sequence) {
    const double phase = sequence <= 8 || sequence % 2 == 0 ? 0 : 3.14159265358979323846;
    first.data[0][0] = std::polar(1.0, phase);
    second.data[0][0] = Complex{0, 1} * first.data[0][0];
    // This exact power is lost by sqrt/norm rounding; every bank must keep it.
    const double power = std::nextafter(1.0, 2.0);
    fallback.data[0][0] = power;
    result = engine.process({&first, &second}, {7, 2}, lineage(sequence),
      pilot(lineage(sequence), 0), fallback);
    if (sequence == 8) {
      REQUIRE(result.hybridAt(2, 0).coherent);
      REQUIRE(ledger.credit("target", result.hybridAt(2, 0).lineage));
      REQUIRE_FALSE(ledger.credit("target", result.hybridAt(0, 0).lineage));
    }
    if (sequence == 9) {
      REQUIRE_FALSE(result.hybridAt(2, 0).coherent);
      REQUIRE_FALSE(ledger.credit("target", result.hybridAt(2, 0).lineage));
    }
  }
  for (std::size_t bank = 0; bank < 3; ++bank) {
    const auto cell = result.hybridAt(bank, 0);
    REQUIRE(cell.valid); REQUIRE_FALSE(cell.coherent);
    REQUIRE(cell.power == std::nextafter(1.0, 2.0));
    REQUIRE(cell.power == result.noncoherent.banks[bank + 1].detectorPower[0]);
    REQUIRE(cell.amplitude == result.noncoherent.banks[bank + 1].map->data[0][0]);
    REQUIRE(cell.lineage.depth == (2u << bank));
  }
  REQUIRE(ledger.credit("target", result.hybridAt(2, 0).lineage));
  REQUIRE_FALSE(result.nullCalibrated);
  REQUIRE_FALSE(result.hybridAt(3, 0).valid);
  REQUIRE_FALSE(result.hybridAt(0, 1).valid);
}

TEST_CASE("hybrid capture refusal cannot bridge or double count reordered frames",
  "[direct-path-experiment]") {
  auto config = experimentConfig(); config.temporal.maximumCpis = 2;
  Experiment engine(config, true);
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  first.data[0][0] = 1; second.data[0][0] = Complex{0, 1}; fallback.data[0][0] = 1;
  const auto step = [&](Experiment::Frame frame) {
    return engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), fallback);
  };
  step(lineage(1));
  REQUIRE(step(lineage(2)).hybridAt(0, 0).valid);
  for (int attempt = 0; attempt < 2; ++attempt) {
    const auto duplicate = step(lineage(2));
    REQUIRE(duplicate.reason == "capture_reordered");
    REQUIRE_FALSE(duplicate.hybridAt(0, 0).valid);
    REQUIRE(duplicate.sourceCount == 0);
  }
  REQUIRE_FALSE(step(lineage(3)).hybridAt(0, 0).valid);
  const auto recovered = step(lineage(4));
  REQUIRE(recovered.hybridAt(0, 0).lineage.supportSequences() == std::vector<uint64_t>{4, 3});
  REQUIRE(recovered.declaredPerCellTrials == 1);
  REQUIRE_FALSE(recovered.hybridAt(1, 0).valid);
  auto changed = lineage(5); changed.captureEpoch++;
  REQUIRE_FALSE(step(changed).hybridAt(0, 0).valid);
  fallback.data[0][0] = {-1, 0};
  REQUIRE(step(lineage(6)).reason == "power_lineage_or_numeric_rejection");
}

TEST_CASE("hybrid fallback obeys canonical beam compatibility and phase loss",
  "[direct-path-experiment]") {
  auto config = experimentConfig(); config.fallbackBeamCount = 4; config.fallbackBeamTolerance = 0;
  Experiment engine(config, true);
  blah2::integration::TemporalEvidence oracle({8, 0, 0, 0, 4, 0});
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    fallback.data[0][0] = double(sequence);
    std::vector<uint32_t> beams{sequence < 3 ? 1u : 2u};
    const auto frame = lineage(sequence);
    const auto expected = oracle.process(fallback, frame.captureEpoch, sequence, nullptr,
      &beams, blah2::integration::TemporalEvidence::Input::realPower);
    // Missing pilot disables only coherence; noncoherent history continues.
    const auto result = engine.process({&first, &second}, {7, 2}, frame, {}, fallback, &beams);
    for (std::size_t bank = 0; bank < 3; ++bank) {
      const auto& baseline = expected.banks[bank + 1];
      const auto selected = result.hybridAt(bank, 0);
      REQUIRE(selected.valid == bool(baseline.lineageAt(0).depth));
      if (selected.valid) {
        REQUIRE_FALSE(selected.coherent);
        REQUIRE(selected.power == baseline.detectorPower[0]);
        REQUIRE(selected.lineage.supportSequences() == baseline.lineageAt(0).supportSequences());
      }
    }
  }
}

TEST_CASE("hybrid prefers a valid fixed-spatial coherent path over an incompatible fallback beam",
  "[direct-path-experiment]") {
  auto config = experimentConfig(); config.temporal.maximumCpis = 2;
  config.fallbackBeamCount = 4; config.fallbackBeamTolerance = 0;
  Experiment engine(config, true);
  auto first = oneCell(), second = oneCell(), fallback = oneCell();
  Experiment::Result result;
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    first.data[0][0] = 1; second.data[0][0] = Complex{0, 1}; fallback.data[0][0] = 3;
    // The canonical power bank must reject this beam switch, while the fixed
    // spatial phasor remains a complete coherent path.
    std::vector<uint32_t> beams{uint32_t(sequence)};
    result = engine.process({&first, &second}, {7, 2}, lineage(sequence),
      pilot(lineage(sequence), 0), fallback, &beams);
  }
  const auto cell = result.hybridAt(0, 0);
  REQUIRE(cell.valid); REQUIRE(cell.coherent);
  REQUIRE(cell.lineage.firstSamples == std::array<uint64_t, 8>{8, 0, 0, 0, 0, 0, 0, 0});
  REQUIRE(cell.lineage.endSamples == std::array<uint64_t, 8>{16, 8, 0, 0, 0, 0, 0, 0});
}

TEST_CASE("two-CPI beam-gated fallback remains a valid declared replay plan",
  "[direct-path-experiment]") {
  auto config = experimentConfig(); config.temporal.maximumCpis = 2;
  config.fallbackBeamCount = 4; config.fallbackBeamTolerance = 0;
  REQUIRE_NOTHROW(Experiment(config, true));
}

TEST_CASE("offline sparse coherent readout preserves dense values and full source support",
  "[direct-path-experiment][sparse-coherent]") {
  auto config = experimentConfig(); config.spatialCoefficients = {1, 0};
  auto& t = config.temporal; t.delayMotionBins = t.dopplerMotionBins = 1;
  t.minimumCoherence = 0; t.refineDopplerPhase = t.interpolateDelay = true;
  t.delayDriftPerHz = -.125; t.sourceDomain = {true, 8, 1};
  Experiment dense(config, true), sparse(config, true);
  auto first = Experiment::ComplexMap(9, 41), second = Experiment::ComplexMap(9, 41), power = Experiment::ComplexMap(9, 41);
  for (auto* map : {&first, &second, &power}) {
    for (int column = 0; column < 41; ++column) map->delay.push_back(column);
    for (int row = 0; row < 9; ++row) map->doppler.push_back(row - 4);
  }
  std::mt19937_64 random(248); std::normal_distribution<double> normal;
  unsigned coherentAvailable = 0, ncAvailable = 0;
  for (uint64_t sequence = 1; sequence <= 12; ++sequence) {
    for (uint32_t row = 0; row < 9; ++row) for (uint32_t column = 0; column < 41; ++column) {
      first.data[row][column] = {normal(random), normal(random)};
      second.data[row][column] = {normal(random), normal(random)};
      power.data[row][column] = {std::norm(first.data[row][column]), 0};
    }
    // Different selections every CPI must read unselected older source cells.
    const auto cells = Experiment::selectTerminals(first, t.sourceDomain, 17);
    REQUIRE(cells.size() == 17);
    const auto frame = lineage(sequence);
    const auto measuredPilot = sequence == 9 ? std::optional<Experiment::Pilot>{} : pilot(frame, .13 * sequence);
    const auto a = dense.process({&first, &second}, {7, 2}, frame, measuredPilot, power);
    const auto b = sparse.process({&first, &second}, {7, 2}, frame, measuredPilot, power, nullptr, nullptr, &cells);
    REQUIRE(a.declaredPerCellTrials == 252); REQUIRE(b.declaredPerCellTrials == a.declaredPerCellTrials);
    REQUIRE_FALSE(b.nullCalibrated); REQUIRE(a.reason == b.reason);
    for (uint32_t bank = 0; bank < 3; ++bank) {
      REQUIRE(a.banks[bank].ready == b.banks[bank].ready);
      if (b.banks[bank].ready) {
        REQUIRE(b.banks[bank].map->get_nRows() == 1);
        REQUIRE(b.banks[bank].map->get_nCols() == cells.size());
        REQUIRE(b.banks[bank].terminalCells == cells);
        REQUIRE(b.banks[bank].phaseTrials == 2 * (2u << bank));
        REQUIRE(b.banks[bank].map->delay.empty()); // Compact values are not a physical map.
      }
      for (auto cell : cells) for (bool coherent : {false, true}) {
        const auto left = coherent ? a.coherentAt(bank, cell) : a.noncoherentAt(bank, cell);
        const auto right = coherent ? b.coherentAt(bank, cell) : b.noncoherentAt(bank, cell);
        REQUIRE(left.valid == right.valid);
        if (!left.valid) continue;
        (coherent ? coherentAvailable : ncAvailable)++;
        REQUIRE(left.amplitude == right.amplitude); REQUIRE(left.power == right.power);
        REQUIRE(left.lineage.sequences == right.lineage.sequences);
        REQUIRE(left.lineage.firstSamples == right.lineage.firstSamples);
        REQUIRE(left.lineage.endSamples == right.lineage.endSamples);
        REQUIRE(left.lineage.delayMotion == right.lineage.delayMotion);
        REQUIRE(left.lineage.dopplerMotion == right.lineage.dopplerMotion);
      }
      REQUIRE_FALSE(b.coherentAt(bank, 0).valid); // Never replace an unselected cell with NC.
      if (sequence == 9) { REQUIRE_FALSE(b.banks[bank].ready); REQUIRE(b.noncoherent.banks[bank + 1].ready); }
    }
  }
  REQUIRE(coherentAvailable > 0); REQUIRE(ncAvailable > coherentAvailable);
}

TEST_CASE("offline sparse policy and refusal boundaries are deterministic", "[sparse-coherent]") {
  auto map = Experiment::ComplexMap(1, 5); map.delay = {0, 1, 2, 3, 4}; map.doppler = {2};
  for (auto& value : map.data[0]) value = {1, 0};
  REQUIRE(Experiment::selectTerminals(map, {true, 1, 1}, 2) == std::vector<uint64_t>{1, 2});
  REQUIRE(Experiment::selectTerminals(map, {true, 1, 3}, 2).empty());
  REQUIRE_THROWS(Experiment::selectTerminals(map, {}, 0));
  REQUIRE_THROWS(Experiment::selectTerminals(map, {}, 257));
  // Native currentPower must be ranked directly, without squaring/overflow or
  // a sqrt round-trip collapsing adjacent representable powers into ties.
  map.data[0][3] = std::nextafter(1., 2.);
  REQUIRE(Experiment::selectTerminals(map, {}, 2, true) == std::vector<uint64_t>{0, 3});
  map.data[0][4] = std::numeric_limits<double>::max();
  REQUIRE(Experiment::selectTerminals(map, {}, 2, true) == std::vector<uint64_t>{3, 4});
  map.data[0][4] = {-1, 0}; REQUIRE_THROWS(Experiment::selectTerminals(map, {}, 2, true));
  map.data[0][4] = {1, 1}; REQUIRE_THROWS(Experiment::selectTerminals(map, {}, 2, true));
  map.data[0][3] = map.data[0][4] = {1, 0};
  auto config = experimentConfig(); Experiment experiment(config, true);
  auto power = map;
  for (const auto& cells : {std::vector<uint64_t>{}, {1, 1}, {2, 1}, {5}, std::vector<uint64_t>(257, 1)})
    REQUIRE_THROWS(experiment.process({&map, &map}, {7, 2}, lineage(1), pilot(lineage(1), 0), power, nullptr, nullptr, &cells));
  blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
  const std::vector<uint64_t> cells{1, 2};
  REQUIRE_THROWS(experiment.process({&map, &map}, {7, 2}, lineage(1), pilot(lineage(1), 0), power, nullptr, &expired, &cells));
  map.data[0][0] = {NAN, 0}; REQUIRE_THROWS(Experiment::selectTerminals(map, {}, 2));
}

TEST_CASE("frozen native cell audit observes one window without changing evidence", "[direct-path-experiment][fixed-audit]") {
  auto config = experimentConfig(); config.temporal.minimumCoherence = 0;
  config.temporal.refineDopplerPhase = true;
  Experiment baseline(config, true);
  config.fixedHypothesisCfar.emplace(); auto& cfar = *config.fixedHypothesisCfar;
  cfar.pfa = .05; cfar.guard = 0; cfar.training = 1;
  config.fixedHypothesisAudit = Experiment::Config::FixedAudit{{1, 3}, 8, std::string(64, 'a'), std::string(64, 'b')};
  const auto originalHash = Experiment::configurationSha256(config);
  auto changed = config; changed.fixedHypothesisAudit->cells = {1, 2};
  REQUIRE(Experiment::configurationSha256(changed) != originalHash);
  changed = config; ++changed.fixedHypothesisAudit->sequence;
  REQUIRE(Experiment::configurationSha256(changed) != originalHash);
  changed = config; changed.fixedHypothesisAudit->snapshotSha256[0] = 'b';
  REQUIRE(Experiment::configurationSha256(changed) != originalHash);
  changed = config; changed.fixedHypothesisAudit->inputSha256[0] = 'c';
  REQUIRE(Experiment::configurationSha256(changed) != originalHash);
  changed = config; changed.fixedHypothesisCfar.reset(); REQUIRE_THROWS(Experiment(changed, true));
  changed = config; changed.fixedHypothesisAudit->sequence = 0; REQUIRE_THROWS(Experiment(changed, true));
  changed = config; changed.fixedHypothesisAudit->snapshotSha256 = "invalid"; REQUIRE_THROWS(Experiment(changed, true));
  changed = config; changed.fixedHypothesisAudit->inputSha256.clear(); REQUIRE_THROWS(Experiment(changed, true));
  changed = config; changed.fixedHypothesisAudit->dyadicHypotheses = {{8, 0, 0, {}}, {8, 0, 0, {}}};
  REQUIRE_THROWS(Experiment(changed, true));
  changed.temporal.dyadicMinimumCoherence = .8;
  REQUIRE_NOTHROW(Experiment(changed, true));
  const auto dyadicHash = Experiment::configurationSha256(changed);
  REQUIRE(dyadicHash != originalHash);
  changed.fixedHypothesisAudit->dyadicPhaseFamily = true;
  REQUIRE(Experiment::configurationSha256(changed) != dyadicHash);
  REQUIRE_NOTHROW(Experiment(changed, true));
  changed.temporal.refineDopplerPhase = false;
  REQUIRE_THROWS(Experiment(changed, true));
  changed.temporal.refineDopplerPhase = true;
  changed.fixedHypothesisAudit->dyadicPhaseFamily = false;
  changed.fixedHypothesisAudit->dyadicHypotheses[0].phase = 1;
  REQUIRE(Experiment::configurationSha256(changed) != dyadicHash);
  REQUIRE_THROWS(Experiment(changed, true));
  for (const auto& cells : {std::vector<uint64_t>{}, {1, 1}, {3, 1}, std::vector<uint64_t>(65, 1)}) {
    changed = config; changed.fixedHypothesisAudit->cells = cells; REQUIRE_THROWS(Experiment(changed, true));
  }
  Experiment audited(config, true);
  Experiment::ComplexMap first(1, 5), second(1, 5), power(1, 5);
  for (auto* map : {&first, &second, &power}) { map->delay = {0, 1, 2, 3, 4}; map->doppler = {0}; }
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (size_t cell = 0; cell < 5; ++cell) {
      first.data[0][cell] = {1. + cell, .1 * sequence}; second.data[0][cell] = Complex{0, 1} * first.data[0][cell];
      power.data[0][cell] = std::norm(first.data[0][cell]);
    }
    const auto frame = lineage(sequence);
    const auto expected = baseline.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), power);
    const auto actual = audited.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), power);
    REQUIRE_FALSE(actual.fixedHypothesisCfar); REQUIRE(bool(actual.fixedHypothesisAudit) == (sequence == 8));
    for (size_t bank = 0; bank < 3; ++bank) {
      REQUIRE(expected.noncoherent.banks[bank + 1].detectorPower == actual.noncoherent.banks[bank + 1].detectorPower);
      REQUIRE(expected.banks[bank].valid == actual.banks[bank].valid);
      if (expected.banks[bank].ready) REQUIRE(expected.banks[bank].map->data == actual.banks[bank].map->data);
    }
    if (sequence != 8) continue;
    const auto& audit = *actual.fixedHypothesisAudit;
    REQUIRE(audit.available); REQUIRE(audit.complete); REQUIRE(audit.cells.size() == 6);
    REQUIRE(audit.declaredTrials == 28); REQUIRE(audit.readyTrials == 28);
    REQUIRE(audit.hypothesisPfa == Catch::Approx(.05 * .25 / 28));
    for (const auto& cell : audit.cells) {
      REQUIRE((cell.cell == 1 || cell.cell == 3)); REQUIRE(cell.window.newestSequence == 8);
      REQUIRE(cell.examined > 0); REQUIRE(cell.supported == cell.examined);
    }
  }
}

TEST_CASE("native audit strata retain integrated-only cells with deterministic bounded dedup", "[direct-path-experiment][fixed-audit]") {
  Experiment::ComplexMap current(1, 12); current.doppler = {2};
  for (int cell = 0; cell < 12; ++cell) { current.delay.push_back(cell); current.data[0][cell] = 100 - cell; }
  Experiment::Result result; result.powerFallback = &current;
  for (size_t family = 1; family < 4; ++family) {
    auto& bank = result.noncoherent.banks[family]; bank.ready = true;
    bank.map = std::make_unique<Experiment::ComplexMap>(current);
    bank.detectorPower.assign(12, 0); bank.detectorPower[8 + family] = 1000;
  }
  REQUIRE(Experiment::selectNativeAuditCells(result, {}, 4) == std::vector<uint64_t>{0, 9, 10, 11});
  // Invalid NC paths cannot enter selection; each stratum continues through
  // duplicates until it contributes a new coordinate or exhausts its prefix.
  auto& two = result.noncoherent.banks[1]; two.validCells.assign(12, 1); two.validCells[9] = 0;
  two.detectorPower[8] = 900;
  REQUIRE(Experiment::selectNativeAuditCells(result, {}, 4) == std::vector<uint64_t>{0, 8, 10, 11});
  for (size_t family = 1; family < 4; ++family) {
    auto& bank = result.noncoherent.banks[family]; bank.validCells.clear();
    for (size_t cell = 0; cell < 12; ++cell) bank.detectorPower[cell] = 100 - cell;
  }
  REQUIRE(Experiment::selectNativeAuditCells(result, {}, 5) == std::vector<uint64_t>{0, 1, 2, 3, 4});
  for (size_t family = 1; family < 4; ++family) result.noncoherent.banks[family].ready = false;
  REQUIRE(Experiment::selectNativeAuditCells(result, {true, 3, 1}, 2) == std::vector<uint64_t>{3, 4});
  REQUIRE_THROWS(Experiment::selectNativeAuditCells(result, {}, 0));
  REQUIRE_THROWS(Experiment::selectNativeAuditCells(result, {}, 65));
  REQUIRE_THROWS(Experiment::selectNativeAuditCells(result, {true, 0, 3}, 2));
}

TEST_CASE("hybrid fractional delay motion shares canonical path geometry",
  "[direct-path-experiment]") {
  auto config = experimentConfig(); config.temporal.delayDriftPerHz = -.5;
  Experiment engine(config, true);
  Experiment::ComplexMap first(1, 8), second(1, 8), fallback(1, 8);
  for (auto* map : {&first, &second, &fallback}) {
    map->delay = {0, 1, 2, 3, 4, 5, 6, 7}; map->doppler = {2};
  }
  Experiment::Result result;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (auto* map : {&first, &second, &fallback})
      std::fill(map->data[0].begin(), map->data[0].end(), Complex{});
    const auto column = 8 - sequence;
    first.data[0][column] = std::polar(1.0, 6.2831853071795864769 * .2 * double(sequence - 1));
    second.data[0][column] = Complex{0, 1} * first.data[0][column];
    fallback.data[0][column] = 2;
    const auto frame = lineage(sequence);
    result = engine.process({&first, &second}, {7, 2}, frame, pilot(frame, 0), fallback);
  }
  const auto selected = result.hybridAt(2, 0);
  REQUIRE(selected.valid); REQUIRE(selected.coherent);
  REQUIRE(selected.power == Catch::Approx(16).margin(1e-10));
  REQUIRE(selected.lineage.delayMotion == 0);
  REQUIRE(result.noncoherent.banks[3].detectorPower[0] == 2);
  REQUIRE_FALSE(result.hybridAt(2, 7).valid); // No complete path, not measured zero.
}

namespace {
using Selector = blah2::integration::CoherentFamilySelector;
Selector::Contract selectorContract(uint32_t fit = 128, uint32_t joint = 128, uint32_t evaluation = 256) {
  Selector::Contract c; c.experiment = experimentConfig();
  c.experiment.temporal.delayMotionBins = c.experiment.temporal.dopplerMotionBins = 1;
  c.experiment.temporal.minimumCoherence = 0; c.experiment.temporal.refineDopplerPhase = true;
  c.experiment.temporal.sourceDomain = {true, 0, 0}; c.experiment.temporal.cpiHopSeconds = .1;
  c.delay = {0, 1, 2, 3, 4}; c.doppler = {0}; c.column = 2;
  c.sampleRateHz = 80; c.cpiSamples = c.hopSamples = 8; c.rates = {0, -4, 4};
  c.fitWindows = fit; c.jointWindows = joint; c.evaluationWindows = evaluation;
  c.planSha256 = std::string(64, 'a'); c.generatorSha256 = std::string(64, 'b');
  c.experiment.upstreamPlanSha256 = c.planSha256;
  c.fitSplitSha256 = std::string(64, 'c'); c.jointSplitSha256 = std::string(64, 'd');
  return c;
}
Selector::Observation scoreObservation(const Selector& selector, uint64_t id,
  const std::array<double, 18>& ratios) {
  Selector::Observation o; o.contractSha256 = selector.contractSha256();
  o.window = {17, id * 64, (id + 1) * 64};
  for (uint32_t i = 0; i < 18; ++i) {
    auto& f = o.families[i]; f.raw.valid = f.available = true;
    f.raw.coherent = i >= 9; f.raw.power = f.ratio = ratios[i]; f.rowMedian = 1;
    f.validCount = 5; f.rateIndex = (i % 9) / 3; f.bankIndex = i % 3;
    f.rate = std::array<double, 3>{0, -4, 4}[f.rateIndex]; f.column = 2; f.delay = 2;
    auto& l = f.raw.lineage; l.depth = uint8_t(2u << (i % 3)); l.epoch = 17; l.newestSequence = 8;
    for (uint32_t age = 0; age < l.depth; ++age) {
      l.sequences[age] = 8 - age; l.firstSamples[age] = id * 64 + (7 - age) * 8;
      l.endSamples[age] = l.firstSamples[age] + 8;
    }
  }
  return o;
}
std::array<double, 18> constantScores(double value) {
  std::array<double, 18> scores; scores.fill(value); return scores;
}
void fitSimple(Selector& selector) {
  for (uint32_t i = 0; i < 128; ++i) selector.addFit(scoreObservation(selector, i, constantScores(i + 1)));
  selector.freezeFit();
  for (uint32_t i = 0; i < 128; ++i) selector.addJoint(scoreObservation(selector, 128 + i, constantScores(i + 1)));
  selector.freezeJoint();
}
}

TEST_CASE("selector retains independent family denominators and exact canonical gain", "[coherent-selector]") {
  auto c = selectorContract();
  c.delay.clear(); for (int i = 0; i < 33; ++i) c.delay.push_back(i);
  c.doppler = {-4, -3, -2, -1, 0, 1, 2, 3, 4}; c.row = 4; c.column = 16;
  Selector selector(c);
  std::array<Experiment::Result, 8> results;
  std::array<const Experiment::Result*, 3> inputs;
  std::mt19937_64 rng(0x248001);
  for (uint32_t r = 0; r < results.size(); ++r) {
    auto bound = c.experiment; bound.migrationRateIndex = r < 3 ? r : 0;
    bound.migrationRateCount = 3; bound.migrationRate = c.rates[bound.migrationRateIndex];
    if (r == 3) bound.minimumPilotCoherence = .5;
    if (r == 4) bound.migrationRateCount = 2;
    if (r == 5) bound.upstreamPlanSha256 = std::string(64, 'e');
    if (r == 6) { bound.migrationRateIndex = UINT32_MAX; bound.migrationRateCount = 0; bound.fallbackBeamCount = 6; }
    if (r == 7) bound.migrationRate = 4;
    const auto producerHash = Experiment::configurationSha256(bound);
    Experiment engine(bound, true);
    bound.migrationRate = 123; // A caller mutation cannot relabel the immutable owner.
    Experiment::ComplexMap first(9, 33), second(9, 33), fallback(9, 33);
    const std::vector<uint32_t> beams(9 * 33, 1);
    for (auto* map : {&first, &second, &fallback}) { map->delay = c.delay; map->doppler = c.doppler; }
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      for (uint32_t row = 0; row < 9; ++row) for (uint32_t column = 0; column < 33; ++column) {
        const double angle = double(rng() >> 11) * 0x1p-53 * 6.2831853071795864769;
        first.data[row][column] = std::polar(1 / std::sqrt(2.0), angle);
        second.data[row][column] = Complex{0, 1} * first.data[row][column]; fallback.data[row][column] = 1;
      }
      first.data[4][16] = std::sqrt(32.0); second.data[4][16] = Complex{0, 1} * std::sqrt(32.0);
      fallback.data[4][16] = 64;
      results[r] = engine.process({&first, &second}, {7, 2}, lineage(sequence), pilot(lineage(sequence), 0), fallback,
        r == 6 ? &beams : nullptr);
    }
    REQUIRE(results[r].sourceCount == 8);
    REQUIRE(results[r].producer().configurationSha256 == producerHash);
    if (r < 3) inputs[r] = &results[r];
  }
  auto o = selector.readout(inputs, {3, 0, 64}, selector.contractSha256());
  for (uint32_t r = 0; r < 3; ++r) {
    REQUIRE(results[r].producer().rateIndex == r); REQUIRE(results[r].producer().rate == c.rates[r]);
    REQUIRE(results[r].producer().rateCorrectedFallback);
    REQUIRE(results[r].producer().perRateTrials == 279); REQUIRE(results[r].producer().combinedTrials == 837);
    REQUIRE(o.families[r * 3].rateIndex == r); REQUIRE(o.families[r * 3].rate == c.rates[r]);
  }
  for (uint32_t bank = 0; bank < 3; ++bank) {
    const auto& nc = o.families[bank]; const auto& coherent = o.families[9 + bank];
    REQUIRE(nc.available); REQUIRE(coherent.available);
    REQUIRE(nc.raw.power == 64); REQUIRE(nc.rowMedian == 1); REQUIRE(nc.ratio == 64);
    REQUIRE(coherent.raw.power / nc.raw.power == Catch::Approx(2u << bank).margin(1e-12));
    REQUIRE(coherent.rowMedian > nc.rowMedian);
    REQUIRE(coherent.ratio == coherent.raw.power / coherent.rowMedian);
    REQUIRE(coherent.raw.lineage.firstSamples[0] == 56);
    // Removing coherent availability cannot alter the independent NC scale.
    results[0].banks[bank].valid[4 * 33 + 16] = 0;
  }
  const auto missing = selector.readout(inputs, {3, 0, 64}, selector.contractSha256());
  for (uint32_t bank = 0; bank < 3; ++bank) {
    REQUIRE_FALSE(missing.families[9 + bank].available);
    REQUIRE(missing.families[bank].ratio == o.families[bank].ratio);
    REQUIRE(missing.families[bank].rowMedian == o.families[bank].rowMedian);
  }
  std::swap(inputs[0], inputs[2]); // Pointer-only swap: no external labels exist.
  REQUIRE_THROWS(selector.readout(inputs, {3, 0, 64}, selector.contractSha256()));
  std::swap(inputs[0], inputs[2]); inputs[1] = inputs[0];
  REQUIRE_THROWS(selector.readout(inputs, {3, 0, 64}, selector.contractSha256()));
  inputs[2] = inputs[0]; // Repeating one result under all three rates also refuses.
  REQUIRE_THROWS(selector.readout(inputs, {3, 0, 64}, selector.contractSha256()));
  inputs = {&results[0], &results[1], &results[2]};
  for (uint32_t r = 3; r < results.size(); ++r) {
    inputs[0] = &results[r];
    REQUIRE_THROWS(selector.readout(inputs, {3, 0, 64}, selector.contractSha256()));
  }
  REQUIRE_FALSE(results[6].producer().rateCorrectedFallback);
  REQUIRE(results[6].producer().perRateTrials == 414); // 252 coherent + 162 beam-max NC.
  inputs[0] = &results[0];
  ++results[1].sources[0].gainCalibrationEpoch;
  REQUIRE_THROWS(selector.readout(inputs, {3, 0, 64}, selector.contractSha256()));
  --results[1].sources[0].gainCalibrationEpoch;
  auto& valid = results[0].noncoherent.banks[1].validCells;
  const auto savedValid = valid; valid.assign(9 * 33, 0);
  for (uint32_t count = 1; count <= 2; ++count) {
    valid[4 * 33 + 15 + count] = 1;
    REQUIRE_THROWS_WITH(selector.readout(inputs, {3, 0, 64}, selector.contractSha256()),
      "Selector normalization requires at least three valid cells");
  }
  valid = savedValid;
  std::fill(results[0].noncoherent.banks[1].detectorPower.begin(),
    results[0].noncoherent.banks[1].detectorPower.end(), 0);
  const auto zero = selector.readout(inputs, {3, 0, 64}, selector.contractSha256());
  REQUIRE_FALSE(zero.families[0].available); REQUIRE(zero.families[0].rowMedian == 0);
}

TEST_CASE("full search calibrates one window maximum across all declared cells", "[coherent-selector][full-search]") {
  auto c = selectorContract(); c.search = Selector::Search::fullDomain;
  c.delay.clear(); for (int column = 0; column < 17; ++column) c.delay.push_back(column);
  c.doppler = {-1, 0, 1}; c.row = 1; c.column = 8;
  Selector search(c);
  auto fixedContract = c; fixedContract.search = Selector::Search::prescribedCell;
  Selector fixed(fixedContract);
  REQUIRE(search.contractSha256() != fixed.contractSha256());
  REQUIRE(search.searchCells() == 51);
  REQUIRE(search.declaredTrials() == 51 * 837);
  REQUIRE(search.declaredNcTrials() == 51 * 81);
  std::array<Experiment::Result, 3> results;
  std::array<const Experiment::Result*, 3> inputs;
  for (uint32_t rate = 0; rate < 3; ++rate) {
    auto bound = c.experiment; bound.migrationRateIndex = rate;
    bound.migrationRateCount = 3; bound.migrationRate = c.rates[rate];
    Experiment engine(bound, true);
    Experiment::ComplexMap first(3, 17), second(3, 17), power(3, 17);
    for (auto* map : {&first, &second, &power}) { map->delay = c.delay; map->doppler = c.doppler; }
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 17; ++column) {
        first.data[row][column] = std::polar(1. / std::sqrt(2.),
          6.2831853071795864769 * c.doppler[row] * .1 * double(sequence - 1));
        second.data[row][column] = Complex{0, 1} * first.data[row][column];
        power.data[row][column] = 1;
      }
      // Frozen positive control is deliberately away from the old prescribed
      // readout; the full-domain selector must find it without label input.
      first.data[1][12] = 8; second.data[1][12] = Complex{0, 8}; power.data[1][12] = 128;
      results[rate] = engine.process({&first, &second}, {7, 2}, lineage(sequence),
        pilot(lineage(sequence), 0), power);
    }
    inputs[rate] = &results[rate];
  }
  const auto observed = search.readout(inputs, {3, 0, 64}, search.contractSha256());
  const auto prescribed = fixed.readout(inputs, {3, 0, 64}, fixed.contractSha256());
  for (uint32_t i = 0; i < 18; ++i) {
    const auto& f = observed.families[i];
    REQUIRE(f.available); REQUIRE(f.searchedCells == 51);
    REQUIRE(f.validCells > 0); REQUIRE(f.validCells <= f.searchedCells);
    REQUIRE(f.ratio >= prescribed.families[i].ratio);
    REQUIRE(f.row == 1); REQUIRE(f.column == 12);
    REQUIRE(f.raw.lineage.depth == (2u << (i % 3)));
    REQUIRE(f.raw.lineage.firstSamples[0] == 56);
    REQUIRE(f.raw.lineage.endSamples[0] == 64);
  }
  auto forged = observed; ++forged.families[0].searchedCells;
  REQUIRE_THROWS_AS(search.addFit(forged), std::invalid_argument);
  forged = observed; forged.families[0].column = 99;
  REQUIRE_THROWS_AS(search.addFit(forged), std::invalid_argument);
  REQUIRE_NOTHROW(search.addFit(observed));
  REQUIRE_THROWS_AS(search.addFit(observed), std::invalid_argument);
  REQUIRE_THROWS_AS(search.freezeFit(), std::invalid_argument);
  // An additional projection changes the search. It cannot be declared by a
  // trial count while submitting only this fixed spatial producer.
  c.experiment.declaredSpatialTrials = 2;
  REQUIRE_THROWS_AS(Selector(c), std::invalid_argument);
}

TEST_CASE("full search uses matched NC windows and refuses exposure relabeling", "[coherent-selector][full-search]") {
  auto c = selectorContract(); c.search = Selector::Search::fullDomain;
  Selector search(c);
  const auto observation = [&](uint32_t id, double score) {
    auto o = scoreObservation(search, id, constantScores(score));
    for (auto& f : o.families) f.searchedCells = f.validCells = search.searchCells();
    return o;
  };
  for (uint32_t i = 0; i < 128; ++i) search.addFit(observation(i, i + 1));
  search.freezeFit();
  for (uint32_t i = 0; i < 128; ++i) search.addJoint(observation(128 + i, i + 1));
  search.freezeJoint();
  auto o = observation(256, 1000);
  const auto d = search.evaluate(o);
  REQUIRE(d.candidateDetected); REQUIRE(d.noncoherentDetected);
  REQUIRE_FALSE(d.candidate.family.raw.coherent); // Conservative NC-first tie.
  REQUIRE(d.candidateP == d.noncoherentP);
  REQUIRE(d.declaredPerReadoutTrials == 5 * 837);
  REQUIRE(d.declaredNcTrials == 5 * 81);
  REQUIRE(d.availableBankTrialUpperBound == 5 * 837);
  REQUIRE_THROWS_AS(search.evaluate(o), std::invalid_argument);
  o = observation(257, 1000); o.families[0].validCells = 6;
  REQUIRE_THROWS_AS(search.evaluate(o), std::invalid_argument);
}

TEST_CASE("selector refuses impossible joint tails including the 128-fit top atom", "[coherent-selector]") {
  Selector selector(selectorContract());
  for (uint32_t i = 0; i < 128; ++i) selector.addFit(scoreObservation(selector, i, constantScores(i + 1)));
  selector.freezeFit();
  for (uint32_t i = 0; i < 128; ++i)
    selector.addJoint(scoreObservation(selector, 128 + i, constantScores(i < 17 ? 1000 : 1)));
  // A=128 and 18 independent families have 1-(128/129)^18 ~=13.1%
  // top-U atom in expectation. Here 17 B endpoints force p_min=18/129,
  // even though nominal B resolution 1/129 is below alpha=.05.
  REQUIRE(1 - std::pow(128.0 / 129, 18) == Catch::Approx(.1307).margin(.001));
  REQUIRE_THROWS_WITH(selector.freezeJoint(),
    "Selector requested alpha unattainable with frozen marginal/joint rank ties");
  REQUIRE_THROWS(selector.evaluate(scoreObservation(selector, 256, constantScores(10000))));
  auto rare = selectorContract(); rare.alpha = .001; Selector noResolution(rare);
  REQUIRE_THROWS(fitSimple(noResolution));
  Selector finiteEndpoint(selectorContract());
  for (uint32_t i = 0; i < 128; ++i)
    finiteEndpoint.addFit(scoreObservation(finiteEndpoint, i, constantScores(std::numeric_limits<double>::max())));
  finiteEndpoint.freezeFit();
  for (uint32_t i = 0; i < 128; ++i)
    finiteEndpoint.addJoint(scoreObservation(finiteEndpoint, 128 + i, constantScores(std::numeric_limits<double>::max())));
  REQUIRE_THROWS(finiteEndpoint.freezeJoint()); // No finite score can outrank this atom.
}

TEST_CASE("selector preserves exact argmax lineage with conservative deterministic ties", "[coherent-selector]") {
  Selector selector(selectorContract()); fitSimple(selector);
  auto o = scoreObservation(selector, 256, constantScores(1));
  auto& best = o.families[14]; best.raw.power = best.ratio = 200;
  best.raw.lineage.delayMotion = -1; best.raw.lineage.dopplerMotion = 1; best.phaseOffsetHz = 1.25;
  const auto d = selector.evaluate(o);
  REQUIRE(d.candidateDetected); REQUIRE_FALSE(d.noncoherentDetected);
  REQUIRE(d.candidate.family.raw.coherent); REQUIRE(d.candidate.family.rateIndex == 1);
  REQUIRE(d.candidate.family.bankIndex == 2); REQUIRE(d.candidate.family.raw.lineage.depth == 8);
  REQUIRE(d.candidate.family.raw.lineage.firstSamples == best.raw.lineage.firstSamples);
  REQUIRE(d.candidate.family.raw.lineage.endSamples == best.raw.lineage.endSamples);
  REQUIRE(d.candidate.family.raw.lineage.delayMotion == -1); REQUIRE(d.candidate.family.raw.lineage.dopplerMotion == 1);
  REQUIRE(d.candidate.family.phaseOffsetHz == 1.25); REQUIRE(d.candidate.family.delay == 2);
  REQUIRE(d.candidate.family.validCount == 5); REQUIRE(d.candidate.family.rowMedian == 1);
  REQUIRE(d.declaredPerReadoutTrials == 837); REQUIRE(d.declaredNcTrials == 81);
  REQUIRE(d.availableFamilies == 18); REQUIRE(d.availableBankTrialUpperBound == 837);
  REQUIRE(d.calibrationSha256.size() == 64); REQUIRE(selector.fitSha256().size() == 64);
  const auto tied = selector.evaluate(scoreObservation(selector, 257, constantScores(200)));
  REQUIRE_FALSE(tied.candidate.family.raw.coherent); REQUIRE(tied.candidate.family.rateIndex == 0);
  REQUIRE(tied.candidate.family.bankIndex == 0); REQUIRE(tied.candidateP == tied.noncoherentP);
  // Equal-to-A-maximum retains the >= tie, giving 2/(128+1), not 1/129.
  const auto equal = selector.evaluate(scoreObservation(selector, 258, constantScores(128)));
  REQUIRE(equal.candidate.marginalP == Catch::Approx(2.0 / 129));
  auto ncWins = scoreObservation(selector, 260, constantScores(1));
  ncWins.families[2].ratio = ncWins.families[2].raw.power = 120;
  ncWins.families[9].ratio = 100; ncWins.families[9].raw.power = 10000; ncWins.families[9].rowMedian = 100;
  const auto strongNc = selector.evaluate(ncWins);
  REQUIRE_FALSE(strongNc.candidate.family.raw.coherent);
  REQUIRE(strongNc.candidate.family.bankIndex == 2);
  REQUIRE_THROWS(selector.evaluate(o));
  auto changed = scoreObservation(selector, 259, constantScores(1)); changed.contractSha256[0] = 'x';
  REQUIRE_THROWS(selector.evaluate(changed));
  changed = scoreObservation(selector, 259, constantScores(1)); changed.families[0].available = false;
  REQUIRE_THROWS(selector.evaluate(changed)); // Unseen availability regime.
  changed = scoreObservation(selector, 259, constantScores(1)); changed.families[0].rowMedian = 0;
  REQUIRE_THROWS(selector.evaluate(changed));
}

TEST_CASE("selector freezes split identity and rejects repeated or undersized fit exposure", "[coherent-selector]") {
  auto c = selectorContract(); c.jointSplitSha256 = c.fitSplitSha256; REQUIRE_THROWS(Selector(c));
  c = selectorContract(); c.fitWindows = 31; REQUIRE_THROWS(Selector(c));
  c = selectorContract(); c.experiment.fallbackBeamCount = 6; REQUIRE_THROWS(Selector(c));
  c = selectorContract(); c.rates = {1, -4, 4}; REQUIRE_THROWS(Selector(c));
  c = selectorContract(); c.planSha256 = std::string(64, 'e'); REQUIRE_THROWS(Selector(c));
  Selector selector(selectorContract()); auto o = scoreObservation(selector, 0, constantScores(1));
  for (uint32_t count = 1; count <= 2; ++count) {
    o.families[0].validCount = count; REQUIRE_THROWS(selector.addFit(o));
  }
  o.families[0].validCount = 5;
  selector.addFit(o); REQUIRE_THROWS(selector.addFit(o)); REQUIRE_THROWS(selector.freezeFit());
  o = scoreObservation(selector, 1, constantScores(1)); o.families[0].ratio = std::numeric_limits<double>::quiet_NaN();
  REQUIRE_THROWS(selector.addFit(o));
  auto other = selectorContract(); other.experiment.minimumPilotCoherence = .5;
  REQUIRE(Selector(other).contractSha256() != selector.contractSha256());
  other = selectorContract(); other.delay[4] = 5; REQUIRE_THROWS(Selector(other));
}

TEST_CASE("selector handles declared missing families and identical or rescaled ranks", "[coherent-selector]") {
  Selector selector(selectorContract());
  const auto sample = [&](uint64_t id, double score, bool missing) {
    auto o = scoreObservation(selector, id, constantScores(score));
    if (missing) for (uint32_t i = 9; i < 18; ++i) o.families[i].available = false;
    return o;
  };
  for (uint32_t i = 0; i < 128; ++i) selector.addFit(sample(i, i + 1, i < 32));
  selector.freezeFit();
  for (uint32_t i = 0; i < 128; ++i) selector.addJoint(sample(128 + i, i + 1, i < 32));
  selector.freezeJoint();
  const auto missing = selector.evaluate(sample(256, 200, true));
  REQUIRE(missing.candidateDetected); REQUIRE(missing.noncoherentDetected);
  REQUIRE_FALSE(missing.candidate.family.raw.coherent);
  REQUIRE(missing.candidate.family.ratio == 200); REQUIRE(missing.candidate.family.rowMedian == 1);
  REQUIRE(missing.availableFamilies == 9); REQUIRE(missing.availableBankTrialUpperBound == 81);
  REQUIRE(missing.declaredPerReadoutTrials == 837);
  auto scaled = sample(257, 200, true);
  for (auto& f : scaled.families) { f.raw.power *= 8; f.rowMedian *= 8; }
  const auto invariant = selector.evaluate(scaled);
  REQUIRE(invariant.candidateP == missing.candidateP);
  REQUIRE(invariant.noncoherentP == missing.noncoherentP);
  Selector identical(selectorContract()); fitSimple(identical);
  uint32_t detections = 0;
  for (uint32_t i = 0; i < 256; ++i) {
    const auto d = identical.evaluate(scoreObservation(identical, 256 + i, constantScores(.5 + i / 2.0)));
    REQUIRE(d.candidateP == d.noncoherentP);
    REQUIRE(d.candidateDetected == d.noncoherentDetected);
    detections += d.candidateDetected;
  }
  std::cout << "selector-identical denominator=256 candidate=" << detections << " nc=" << detections << '\n';
}

TEST_CASE("selector calibrates correlated vectors and matched NC exposure with frozen draws", "[coherent-selector]") {
  // Algebra qualification only: not IQ, physical target Pd or radar PFA.
  // Independent windows; A/B/evaluation seeds fixed before execution. One
  // terminal cell, no max over cells or readouts. Amplitude arms share draws.
  const auto c = selectorContract(2048, 512, 256);
  Selector selector(c);
  const auto draw = [](std::mt19937_64& rng) {
    const auto uniform = [&]() { return double(rng() >> 11) * 0x1p-53; };
    std::array<double, 18> scores{}; const double shared = uniform();
    for (uint32_t i = 0; i < 18; ++i) scores[i] = 1 + .5 * shared + .5 * uniform();
    return scores;
  };
  std::mt19937_64 fitRng(0x248a), jointRng(0x248b), evaluationRng(0x248c);
  for (uint32_t i = 0; i < c.fitWindows; ++i) selector.addFit(scoreObservation(selector, i, draw(fitRng)));
  selector.freezeFit();
  for (uint32_t i = 0; i < c.jointWindows; ++i) selector.addJoint(scoreObservation(selector, 2048 + i, draw(jointRng)));
  selector.freezeJoint();
  std::array<Selector, 5> arms{selector, selector, selector, selector, selector};
  const std::array<double, 5> amplitudes{0, .25, .5, 1, 2};
  std::array<uint32_t, 5> nc{}, candidate{}, ncOnly{}, candidateOnly{};
  for (uint32_t i = 0; i < 256; ++i) {
    const auto noise = draw(evaluationRng);
    for (uint32_t a = 0; a < 5; ++a) {
      auto scores = noise; scores[17] += amplitudes[a];
      const auto d = arms[a].evaluate(scoreObservation(arms[a], 2560 + i, scores));
      nc[a] += d.noncoherentDetected; candidate[a] += d.candidateDetected;
      ncOnly[a] += d.noncoherentDetected && !d.candidateDetected;
      candidateOnly[a] += d.candidateDetected && !d.noncoherentDetected;
    }
  }
  // Predeclared broad development bound; empirical counts/uncertainty, not a
  // claim of exact conditional 5% size from a single fitted reference table.
  REQUIRE(candidate[0] <= 26); REQUIRE(nc[0] <= 26);
  for (uint32_t a = 0; a < 5; ++a) {
    REQUIRE(nc[a] == nc[0]);
    if (a) REQUIRE(candidate[a] >= candidate[a - 1]);
    std::cout << "selector-vector amplitude=" << amplitudes[a] << " denominator=256 candidate=" << candidate[a]
      << " nc=" << nc[a] << " candidate_only=" << candidateOnly[a] << " nc_only=" << ncOnly[a] << '\n';
  }
  REQUIRE(candidate[4] == 256);
}
