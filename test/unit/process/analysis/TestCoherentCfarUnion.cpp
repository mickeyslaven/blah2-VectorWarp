// Permanent offline fixed-hypothesis statistical/support/resource regression.
#include <cfenv>
#include "process/integration/DirectPathCoherentExperiment.h"
#include "process/detection/Centroid.h"
#include "process/detection/DetectorIntegration.h"
#include "process/tracker/Tracker.h"
#include "process/pipeline/RadarPipeline.h"
#include <iostream>
#include <numeric>
#include <random>

using Engine = blah2::integration::CoherentPathEvidence;
using Union = blah2::detection::CoherentCfarUnion;
using Complex = std::complex<double>;
using ComplexMap = Map<Complex>;
namespace blah2::integration {
// Seed immutable recorded-history equivalents without running an unrelated
// dense maximum reducer. All projections/CFAR/interpolation below are native.
struct CoherentReductionTestAccess {
  static void history(Engine& engine, const std::shared_ptr<ComplexMap>& input, uint32_t beams, uint32_t channels) {
    engine.rows_ = input->rows(); engine.columns_ = input->cols();
    engine.delay_ = input->delay; engine.doppler_ = input->doppler;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      Engine::Frame frame{}; frame.epoch = 91; frame.sequence = sequence;
      frame.firstSample = sequence * 10; frame.endSample = sequence * 10 + 10; frame.sampleRateHz = 100;
      frame.spatialChannels = channels; frame.spatialBeams = beams;
      frame.beams.assign(uint64_t(input->rows()) * input->cols(), 1);
      frame.spatialMaps.assign(channels, input);
      frame.spatialWeights.assign(uint64_t(beams) * channels, Complex{});
      for (uint32_t beam = 0; beam < beams; ++beam) frame.spatialWeights[uint64_t(beam) * channels] = {1, 0};
      engine.frames_.push_back(std::move(frame));
    }
    // Match canonical ingress's immutable-axis admission and exact hop lock;
    // directly seeding storage must not leave constructor refusal sentinels.
    engine.lockedHopSamples_ = 10;
    engine.validateFixedAxes();
  }
};
}
namespace {
void check(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }
template<class F> void rejects(F work) {
  bool refused = false; try { work(); } catch (const std::invalid_argument&) { refused = true; }
  check(refused, "Malformed fixed-hypothesis contract was accepted");
}
ComplexMap map(uint32_t rows = 1, uint32_t columns = 65) {
  ComplexMap result(rows, columns);
  for (uint32_t column = 0; column < columns; ++column) result.delay.push_back(int(column));
  for (uint32_t row = 0; row < rows; ++row) result.doppler.push_back(double(row) - double(rows / 2));
  return result;
}
Engine::Config config() {
  Engine::Config result; result.minimumCoherence = 0; result.refineDopplerPhase = true;
  result.delayMotionBins = result.dopplerMotionBins = 0; return result;
}
void preparedPhaseFamilyParity() {
  uint64_t compared = 0;
  for (bool fractional : {false, true}) for (bool spatial : {false, true})
    for (bool refine : {false, true}) for (int direction : {-1, 1}) {
    auto settings = config(); settings.delayMotionBins = settings.dopplerMotionBins = 1;
    settings.interpolateDelay = fractional; settings.delayDriftPerHz = fractional ? -.3 : 0;
    settings.heterodyneCenterHz = 17; settings.localDftPhaseOriginTwiceSamples = 37;
    settings.refineDopplerPhase = refine; settings.phaseDirection = direction;
    settings.beamCount = spatial ? 2 : 0; settings.sourceDomain = {true, 1, 0};
    Engine engine(settings); constexpr uint32_t rows = 17, columns = 65;
    std::vector<uint32_t> beams(rows * columns);
    for (size_t cell = 0; cell < beams.size(); ++cell) beams[cell] = 1 + cell % 2;
    blah2::integration::TemporalEvidence::Result guide;
    for (auto& bank : guide.banks) { bank.ready = true; bank.motion.resize(beams.size()); }
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto a = map(rows, columns), b = a;
      for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column) {
        a.data[row][column] = {std::sin(.17 * (sequence + row * columns + column)),
          std::cos(.31 * (sequence + row + column))};
        b.data[row][column] = {std::cos(.23 * (sequence + row + column)),
          std::sin(.13 * (sequence + row * columns + column))};
      }
      a.data[8][32] = {20, 0}; a.data[8][33] = {40, 0};
      Engine::SpatialInput input{{&a, &b}, {}, {std::polar(.8, .31 * sequence),
        std::polar(.6, -.27 * sequence), {.6, .2}, {-.3, .7}}, 2};
      engine.process(a, 91, sequence, sequence * 10, 100, spatial ? &beams : nullptr,
        sequence * 10 + 10, nullptr, nullptr, spatial ? &input : nullptr, spatial ? &guide : nullptr);
    }
    struct Task { uint64_t first, cell; uint32_t phases; };
    std::vector<Task> tasks;
    for (uint32_t depth : {2u, 4u, 8u}) for (int motion : {-1, 0, 1})
      for (uint64_t cell : {UINT64_C(0), UINT64_C(8) * columns + 32, UINT64_C(16) * columns + 64}) {
        const auto family = engine.fixedHypothesisFamily(depth, cell, {int8_t(motion), int8_t(motion)});
        tasks.push_back({family.first, cell, family.count});
      }
    // Exercise the small normalized scratch, the wide fallback and the
    // direct curvature/non-nearest paths against the scalar patch oracle.
    if (spatial && refine) {
      Engine::FixedFamilyKernelCache cache;
      for (uint32_t depth : {2u, 4u, 8u}) for (uint64_t endpoint :
          {uint64_t(0), uint64_t(8) * columns + 8, uint64_t(8) * columns + 32})
          for (uint32_t radius : {8u, 14u, 16u}) {
        const auto selected = engine.fixedHypothesisFamily(depth, endpoint, {0, 0});
        std::vector<Engine::FixedMap> owned;
        engine.forEachFixedPhasePatch(selected.first, endpoint, radius,
          [&](uint64_t, const Engine::FixedHypothesis&, Engine::FixedMap patch) {
            owned.push_back(std::move(patch));
          });
        const ComplexMap* firstMap = nullptr;
        uint32_t phase = 0;
        engine.forEachBorrowedFixedPhasePatch(selected.first, endpoint, radius,
          [&](uint64_t id, const Engine::FixedHypothesis& hypothesis, const Engine::FixedMap& patch) {
            const auto& reference = owned.at(phase);
            if (!firstMap) firstMap = patch.map.get();
            check(patch.map.get() == firstMap && id == selected.first + phase && hypothesis.phase == phase,
              "Borrowed fixed phase reordered visits or recreated the map");
            check(patch.valid == reference.valid && patch.map->delay == reference.map->delay &&
              patch.map->doppler == reference.map->doppler && patch.lineage.epoch == reference.lineage.epoch &&
              patch.lineage.depth == reference.lineage.depth && patch.lineage.newestSequence == reference.lineage.newestSequence &&
              patch.lineage.sequences == reference.lineage.sequences && patch.lineage.firstSamples == reference.lineage.firstSamples &&
              patch.lineage.endSamples == reference.lineage.endSamples, "Borrowed phase geometry or lineage changed");
            for (size_t row = 0; row < reference.map->data.size(); ++row)
              check(!std::memcmp(patch.map->data[row].data(), reference.map->data[row].data(),
                reference.map->cols() * sizeof(Complex)), "Borrowed phase changed complex bits");
            ++phase;
          }, nullptr, &cache);
        check(phase == selected.count && owned.size() == phase, "Borrowed phase count changed");
      }
    }
    if (fractional && spatial && refine) {
      const auto cell = uint64_t(8) * columns + 32;
      const auto family = engine.fixedHypothesisFamily(8, cell, {0, 0});
      const int previous = std::fegetround();
      for (int rounding : {FE_TONEAREST, FE_DOWNWARD}) {
        check(std::fesetround(rounding) == 0, "Cannot set rounding for fixed-phase oracle");
        for (uint32_t radius : {9u, 20u}) for (double rate : {0., .125}) {
          uint32_t evaluated = 0;
          engine.forEachFixedPhasePatch(family.first, cell, radius,
            [&](uint64_t id, const Engine::FixedHypothesis&, Engine::FixedMap actual) {
              auto expected = engine.fixedHypothesisCurvaturePatch(id, cell, radius, rate);
              check(actual.valid == expected.projection.valid, "Fixed phase support changed");
              for (size_t row = 0; row < actual.map->data.size(); ++row)
                check(!std::memcmp(actual.map->data[row].data(), expected.projection.map->data[row].data(),
                  actual.map->cols() * sizeof(Complex)), "Fixed phase fallback changed complex bits");
              ++evaluated;
            }, nullptr, rate);
          check(evaluated == family.count && evaluated == 16, "Fixed fallback phase count changed");
        }
      }
      check(std::fesetround(previous) == 0, "Cannot restore rounding after fixed-phase oracle");
    }
    const double pfa = .05 / engine.fixedHypothesisPlan().declaredTrials;
    const auto outcome = [&](Engine::FixedMap& fixed, uint64_t cell) {
      CfarDetector1D detector(pfa, 1, 6, 0, 0);
      const uint32_t row = cell / columns ? 1 : 0, column = std::min(uint32_t(cell % columns), 7u);
      const uint64_t cut = uint64_t(row) * fixed.map->cols() + column;
      CfarDetector1D::Training matched;
      std::vector<double> power(fixed.valid.size());
      for (size_t i = 0; i < power.size(); ++i) power[i] = std::norm(fixed.map->data[i / fixed.map->cols()][i % fixed.map->cols()]);
      for (uint32_t c = 0; c < fixed.map->cols(); ++c) if (std::abs(int(c) - int(column)) > 1 &&
          fixed.valid[uint64_t(row) * fixed.map->cols() + c]) {
        matched.sum += power[uint64_t(row) * fixed.map->cols() + c]; ++matched.count;
      }
      if (!fixed.valid[cut] || !matched.count) return std::vector<double>{power[cut], matched.sum, double(matched.count), -1};
      const double threshold = detector.matchedThreshold(matched);
      std::vector<double> result{power[cut], matched.sum, double(matched.count), threshold,
        threshold > 0 ? power[cut] / threshold : 0};
      std::vector<CfarDetector1D::Training> training(fixed.valid.size()); training[cut] = matched;
      std::vector<uint8_t> cuts(fixed.valid.size(), 0); cuts[cut] = 1;
      auto found = detector.process(fixed.map.get(), cuts, nullptr, nullptr, 2, nullptr, nullptr, &power, nullptr, &training);
      result.push_back(found->get_nDetections());
      Interpolate interpolate(true, true); const auto tracked = interpolate.process(found.get(), fixed.map.get());
      result.push_back(tracked->get_nDetections());
      for (const auto& values : {tracked->get_delay(), tracked->get_doppler(), tracked->get_snr()})
        result.insert(result.end(), values.begin(), values.end());
      return result;
    };
    for (uint32_t workers : {1u, 4u}) {
      blah2::utility::FixedExecutor executor(workers);
      executor.parallel_for(tasks.size(), [&](size_t index) {
        const auto& task = tasks[index]; uint32_t phases = 0;
        std::pair<double, uint64_t> actualWinner{-1, 0}, expectedWinner{-1, 0};
        engine.forEachFixedPhasePatch(task.first, task.cell, 7,
          [&](uint64_t id, const Engine::FixedHypothesis& hypothesis, Engine::FixedMap actual) {
          auto expected = engine.fixedHypothesisPatch(id, task.cell, 7);
          check(id == task.first + phases && hypothesis.phase == phases, "Prepared family reordered a declared phase");
          ++phases;
          check(actual.valid == expected.valid && actual.map->delay == expected.map->delay &&
            actual.map->doppler == expected.map->doppler && actual.lineage.sequences == expected.lineage.sequences &&
            actual.lineage.firstSamples == expected.lineage.firstSamples && actual.lineage.endSamples == expected.lineage.endSamples,
            "Prepared family changed support, axes or lineage");
          for (size_t row = 0; row < actual.map->data.size(); ++row)
            check(!std::memcmp(actual.map->data[row].data(), expected.map->data[row].data(), actual.map->cols() * sizeof(Complex)),
              "Prepared family changed complex FP64 bits or interpolation inputs");
          const auto a = outcome(actual, task.cell), b = outcome(expected, task.cell);
          check(a == b, "Prepared family changed ordered training, threshold, ratio, acceptance or interpolation fate");
          if (a.size() > 4 && a[4] > actualWinner.first) actualWinner = {a[4], id};
          if (b.size() > 4 && b[4] > expectedWinner.first) expectedWinner = {b[4], id};
        });
        check(phases == task.phases && actualWinner == expectedWinner, "Prepared family omitted a phase or changed its deterministic winner");
      });
      compared += tasks.size();
    }
    const auto visit = [](uint64_t, const Engine::FixedHypothesis&, Engine::FixedMap) {};
    rejects([&] { engine.forEachFixedPhasePatch(tasks[0].first, tasks[0].cell, 0, visit); });
    if (refine) rejects([&] { engine.forEachFixedPhasePatch(tasks[0].first + 1, tasks[0].cell, 7, visit); });
    blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
    bool refused = false; try { engine.forEachFixedPhasePatch(tasks[0].first, tasks[0].cell, 7, visit, &expired); }
    catch (const std::exception&) { refused = true; }
    check(refused, "Prepared family ignored its bounded deadline");
  }
  std::cout << "prepared_phase_family cases=" << compared << " exact_bits=1 training=1 ratio=1 interpolation=1 serial_parallel=1\n";
}
void preparedPhaseFamilyBenchmark() {
  auto settings = config(); settings.beamCount = 12;
  settings.delayMotionBins = 2; settings.dopplerMotionBins = 4;
  settings.interpolateDelay = true; settings.delayDriftPerHz = -.03; settings.heterodyneCenterHz = 17;
  Engine engine(settings); auto input = std::make_shared<ComplexMap>(map(601, 511));
  for (uint32_t row = 0; row < input->rows(); ++row) for (uint32_t column = 0; column < input->cols(); ++column)
    input->data[row][column] = {std::sin(.17 * (row * 511 + column)), std::cos(.31 * (row + column))};
  blah2::integration::CoherentReductionTestAccess::history(engine, input, 12, 5);
  for (uint32_t workers : {1u, 4u}) {
    blah2::utility::FixedExecutor executor(workers);
    for (uint32_t depth : {2u, 4u, 8u}) {
      std::array<std::vector<double>, 2> checksums;
      for (auto& route : checksums) route.resize(32);
      for (uint32_t iteration = 0; iteration < 3; ++iteration) {
        std::array<double, 2> elapsed{};
        for (uint32_t order = 0; order < 2; ++order) {
          const uint32_t route = order ^ (iteration & 1u);
          const auto started = std::chrono::steady_clock::now();
          executor.parallel_for(32, [&](size_t target) {
            const uint64_t cell = uint64_t(290 + target % 21) * 511 + 240 + target % 31;
            const auto family = engine.fixedHypothesisFamily(depth, cell,
              {int8_t(int(target % 5) - 2), int8_t(int(target % 9) - 4)});
            double checksum = 0;
            const auto consume = [&](uint64_t, const Engine::FixedHypothesis&, Engine::FixedMap fixed) {
              for (const auto& row : fixed.map->data) for (auto value : row) checksum += std::norm(value);
            };
            if (route) engine.forEachFixedPhasePatch(family.first, cell, 9, consume);
            else for (uint64_t id = family.first; id < family.first + family.count; ++id)
              consume(id, engine.fixedHypothesisAt(id), engine.fixedHypothesisPatch(id, cell, 9));
            checksums[route][target] = checksum;
          });
          elapsed[route] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        }
        check(checksums[0] == checksums[1], "Prepared family performance route changed exact phase powers");
        if (iteration) std::cout << "prepared_family_benchmark depth=" << depth << " families=32 channels=5 fractional=1 workers="
          << workers << " iteration=" << iteration << " uncached_ms=" << elapsed[0] << " prepared_ms=" << elapsed[1]
          << " exact_checksum=1\n";
      }
    }
  }
}
void trainingContract() {
  auto input = map(3, 65); std::vector<uint8_t> valid(195, 1);
  std::mt19937_64 random(183); std::normal_distribution<double> gaussian;
  for (auto& row : input.data) for (auto& value : row) value = {gaussian(random), gaussian(random)};
  for (uint32_t cell = 3; cell < valid.size(); cell += 7) valid[cell] = 0;
  input.set_metrics(valid); CfarDetector1D detector(.005, 1, 6, 0, 0);
  auto prepared = detector.fixedHypothesisTraining(input, valid, 4096);
  auto expected = detector.process(&input, valid, nullptr, nullptr, 4097, nullptr, nullptr, &prepared.power);
  auto actual = detector.process(&input, valid, nullptr, nullptr, 4097, nullptr, nullptr,
    &prepared.power, nullptr, &prepared.training);
  check(expected->get_delay() == actual->get_delay() && expected->get_doppler() == actual->get_doppler(),
    "Tree training changed canonical ordered CFAR decisions");
  std::vector<uint8_t> observed(195, 0); observed[32] = 1;
  CfarDetector1D::Trials routing; routing.maximumObservations = 8; routing.observationCells = &observed;
  const auto routed = detector.process(&input, valid, nullptr, nullptr, 4097, nullptr, &routing, &prepared.power);
  check(routed->get_delay() == expected->get_delay() && routed->get_doppler() == expected->get_doppler() &&
      routing.strongest.size() == 1 && routing.strongest[0].row == 0 && routing.strongest[0].column == 32,
    "Observation-only mask changed canonical CFAR acceptance or training");
  for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 65; ++column) {
    const uint32_t cell = row * 65 + column; if (!valid[cell]) continue;
    double sum = 0; uint32_t count = 0;
    for (int offset = -7; offset <= 7; ++offset) if (std::abs(offset) > 1) {
      const int neighbor = int(column) + offset;
      if (neighbor >= 0 && neighbor < 65 && valid[row * 65 + neighbor]) {
        sum += prepared.power[row * 65 + neighbor]; ++count;
      }
    }
    check(prepared.training[cell].count == count && std::abs(prepared.training[cell].sum - sum) < 1e-11,
      "Fixed training included a geometric hole or guard cell");
  }
  auto cancellation = map(); for (auto& value : cancellation.data[0]) value = {1, 0};
  cancellation.data[0][0] = {1e12, 0}; cancellation.data[0][32] = {4, 0};
  std::vector<uint8_t> all(65, 1);
  auto repaired = detector.fixedHypothesisTraining(cancellation, all, 4096);
  check(repaired.repairs > 0 && repaired.training[32].sum == 12,
    "Prefix cancellation did not repair the canonical training sum");
  rejects([&] { detector.fixedHypothesisTraining(cancellation, all, 0); });
  auto tie = map(1, 2); tie.data[0] = {{1, 0}, {1, 0}}; tie.set_metrics();
  CfarDetector1D half(.5, 0, 1, 0, 0);
  auto ties = half.fixedHypothesisTraining(tie, std::vector<uint8_t>(2, 1), 2);
  check(ties.repairs == 2 && half.process(&tie, std::vector<uint8_t>(2, 1), nullptr, nullptr, 5,
    nullptr, nullptr, &ties.power, nullptr, &ties.training)->get_nDetections() == 0,
    "Strict threshold tie changed during fixed-hypothesis repair");
  cancellation.data[0][2] = {NAN, 0};
  rejects([&] { detector.fixedHypothesisTraining(cancellation, all, 4096); });
  CfarDetector1D overflow(std::numeric_limits<double>::denorm_min(), 0, 1, 0, 0);
  rejects([&] { overflow.matchedThreshold({1, 1}); });
}
void correlatedClutterAndBounds() {
  Engine engine(config()); auto input = map();
  Union::Config options; options.pfa = .05; options.training = 6;
  CfarDetector1D detector(options.pfa / (4 * 28), 1, 6, 0, 0);
  const double alpha = detector.matchedThreshold({12, 12});
  for (auto& value : input.data[0]) value = {1, 0};
  input.data[0][32] = {std::sqrt(.5 * alpha), 0};
  std::array<Engine::Bank, 3> maxima;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    maxima = engine.process(input, 7, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
  Union processor(options); const auto result = processor.process(engine, maxima);
  check(result.available && result.declaredTrials == 28 && result.declaredSearchTrials == 28 * 65,
    "Full 2/4/8 phase charge changed under correlated clutter");
  check(result.familyPfa == options.pfa * .25 && result.hypothesisPfa == result.familyPfa / 28,
    "Fixed-hypothesis PFA allocation was not recorded");
  check(result.acceptedEvents == 0 && result.candidates.empty(),
    "Rank-one temporal clutter passed correctly matched CFAR");
  check(std::norm(maxima[2].map->data[0][32]) > alpha,
    "Correlated-null fixture no longer rejects the aperture-power substitution");
  std::cout << "correlated_clutter union_accepted_events=" << result.acceptedEvents
    << " aperture_substitution_false_accept=1 declared_trials=" << result.declaredTrials << '\n';
  options.maximumWork = 1; Union refused(options);
  const auto failure = refused.process(engine, maxima);
  check(!failure.available && failure.candidates.empty() && failure.declaredTrials == 28,
    "Work refusal published a partial union or reduced trial charge");
  check(failure.hypothesisPfa == result.hypothesisPfa && failure.familyPfa == result.familyPfa &&
      !failure.complete && failure.selectedSearchTrials == 0 &&
      failure.omittedSearchTrials == failure.declaredSearchTrials &&
      failure.reason == "fixed_selected_work_or_memory_capacity_exceeded",
    "Preselection refusal recycled reserved PFA or omitted search charge");
  auto invalidShare = options; invalidShare.familyPfaFraction = 0;
  rejects([&] { Union invalid(invalidShare); });
  invalidShare.familyPfaFraction = 1.01;
  rejects([&] { Union invalid(invalidShare); });
  options.maximumWork = uint64_t(1) << 27; options.maximumBytes = 1; Union noMemory(options);
  check(!noMemory.process(engine, maxima).available, "Memory refusal was ignored");
  blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
  options.maximumBytes = 64u << 20; Union deadline(options);
  check(!deadline.process(engine, maxima, &expired).available, "Expired union work was published");
  auto selected = config(); selected.beamCount = 2; Engine missing(selected);
  std::vector<uint32_t> beams(65, 1);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    maxima = missing.process(input, 7, sequence, sequence * 10, 100, &beams, sequence * 10 + 10);
  options.spatialTrials = 2; Union unavailable(options);
  const auto absent = unavailable.process(missing, maxima);
  check(!absent.available && absent.declaredTrials == 56 && absent.reason == "fixed_beam_channel_history_unavailable",
    "Selected-beam-only history invented fixed-beam training");
}
void phaseMotionAndGeometricSupport() {
  for (int direction : {-1, 1}) {
    auto policy = config(); policy.delayMotionBins = policy.dopplerMotionBins = 1;
    policy.phaseDirection = direction; policy.heterodyneCenterHz = 7; policy.sourceDomain = {true, 3, 1};
    Engine engine(policy);
    const auto sample = [](uint64_t sequence, uint32_t row, uint32_t column) {
      return Complex{std::sin(.17 * double(sequence + row + column)), std::cos(.31 * double(sequence + row * column))};
    };
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto input = map(17, 33);
      for (uint32_t row = 0; row < 17; ++row) for (uint32_t column = 0; column < 33; ++column)
        input.data[row][column] = sample(sequence, row, column);
      engine.process(input, 10, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      const auto admitted = engine.fixedHypothesisPlan();
      check(!admitted.refusal && admitted.declaredTrials == 252, "Warmup or geometry discounted declared trials");
      if (sequence == 2) check(admitted.readyTrials == 36, "Depth-two fixed bank readiness differs");
    }
    const auto admitted = engine.fixedHypothesisPlan();
    for (uint64_t index = 0; index < admitted.readyTrials; ++index) {
      const auto h = engine.fixedHypothesisAt(index); const auto fixed = engine.fixedHypothesisMap(index);
      const auto family = engine.fixedHypothesisFamily(h.depth, 8 * 33 + 16, h.motion);
      check(index >= family.first && index < family.first + family.count && family.count == 2 * h.depth,
        "NC guided family changed the fixed motion or residual phase enumeration");
      const int phaseIndex = !h.phase ? 0 : h.phase <= h.depth ? int(h.phase) - int(h.depth) - 1 : int(h.phase) - int(h.depth);
      for (uint32_t row = 0; row < 17; ++row) for (uint32_t column = 0; column < 33; ++column) {
        bool supported = true; Complex expected{};
        for (uint32_t age = 0; age < h.depth; ++age) {
          const int sourceRow = int(row) - int(h.motion.doppler) * int(age);
          const int shift = -int(h.motion.delay) * int(age), sourceColumn = int(column) + shift;
          if (sourceRow < 0 || sourceRow >= 17 || sourceColumn < 3 || sourceColumn >= 33 || std::abs(sourceRow - 8) < 1) {
            supported = false; break;
          }
          const double cycles = ((double(row) - 8) - .5 * h.motion.doppler * age) * age * .1;
          const double phase = 2 * std::acos(-1.) * (direction *
            (cycles + double(phaseIndex) * age / double(2 * h.depth)) - 7. * shift / 100);
          expected += sample(8 - age, uint32_t(sourceRow), uint32_t(sourceColumn)) * std::polar(1., phase);
        }
        check(bool(fixed.valid[row * 33 + column]) == supported, "Fixed hypothesis admitted a missing source-domain tap");
        if (supported) check(std::abs(fixed.map->data[row][column] - expected / std::sqrt(double(h.depth))) < 1e-10,
          "Fixed phase/motion/heterodyne projection differs from independent scalar oracle");
      }
    }
  }
}
void nonwinningBeamAndInterpolation() {
  auto temporal = config(); temporal.beamCount = 2; Engine engine(temporal);
  blah2::integration::TemporalEvidence power({8, 0, 0, 0, 2, 0});
  Union::Config options; options.pfa = .05; options.training = 6; options.spatialTrials = 2;
  CfarDetector1D detector(options.pfa / (4 * 56), 1, 6, 0, 0);
  const double alpha = detector.matchedThreshold({12, 12});
  std::vector<uint32_t> beams(65, 1); std::array<Engine::Bank, 3> maxima;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto first = map(), second = map(), fallback = map(); const double age = double(8 - sequence);
    for (uint32_t column = 0; column < 65; ++column) {
      first.data[0][column] = {age == 0 ? std::sqrt(8.) : 0, 0};
      second.data[0][column] = {age == 0 ? 1. : 0, 0};
    }
    first.data[0][32] = {std::sqrt(.8 * alpha / 8), 0};
    first.data[0][31] = {std::sqrt(1.6 * alpha / 8), 0}; // Wrong-map interpolation would discard CUT 32.
    second.data[0][32] = {std::sqrt(.13125 * alpha / 8), 0};
    for (uint32_t column = 0; column < 65; ++column) fallback.data[0][column] = {std::norm(first.data[0][column]), 0};
    auto guide = power.process(fallback, 9, sequence, nullptr, &beams,
      blah2::integration::TemporalEvidence::Input::realPower);
    Engine::SpatialInput spatial; spatial.channels = {&first, &second}; spatial.beams = 2;
    spatial.weights = {{1, 0}, {0, 0}, {0, 0}, {1, 0}};
    maxima = engine.process(first, 9, sequence, sequence * 10, 100, &beams, sequence * 10 + 10,
      nullptr, nullptr, &spatial, &guide);
  }
  const auto matched = engine.matchedPowerTraining(maxima[2], {32}, 1, 6);
  check(std::norm(maxima[2].map->data[0][32]) < detector.matchedThreshold({matched.cells[0].sum, matched.cells[0].count}),
    "Nonwinning-beam fixture's numerator winner already passes");
  Union serial(options); const auto result = serial.process(engine, maxima);
  check(result.available, result.reason.c_str());
  const auto recovered = std::find_if(result.candidates.begin(), result.candidates.end(), [](const auto& candidate) {
    return candidate.cell == 32 && candidate.fixed.depth == 8 && candidate.fixed.beam == 2;
  });
  check(recovered != result.candidates.end(), "Union lost the passing nonwinning beam during interpolation");
  const auto audit = serial.auditCells(engine, maxima, {32});
  check(audit.available && audit.complete && audit.cells.size() == 3 && audit.declaredTrials == 56 &&
      audit.hypothesisPfa == result.hypothesisPfa, "Complete fixed-cell audit changed the declared union");
  const auto& deepAudit = audit.cells[2];
  check(deepAudit.examined == 32 && deepAudit.supported == 32 &&
      deepAudit.maximumRatio.fixed.beam == 2 && deepAudit.maximumRatio.accepted &&
      deepAudit.maximumPower.fixed.beam == 1 && !deepAudit.guidedWinner.accepted &&
      deepAudit.guidedWinner.fixed.beam == 1 && deepAudit.maximumRatio.ratio >= recovered->ratio,
    "Complete audit did not separate the passing nonwinning beam from the guided numerator");
  const auto guided = engine.fixedHypothesisFamily(8, 32, {});
  check(guided.count == 16, "Guided spatial family omitted a residual phase");
  for (uint64_t id = guided.first; id < guided.first + guided.count; ++id) {
    check(engine.fixedHypothesisAt(id).beam == 1, "Guided family changed the canonical NC beam");
    const auto dense = engine.fixedHypothesisMap(id);
    const auto patch = engine.fixedHypothesisPatch(id, 32, 7);
    for (uint32_t column = 0; column < patch.map->cols(); ++column)
      check(patch.map->data[0][column] == dense.map->data[0][column + 25] &&
          patch.valid[column] == dense.valid[column + 25], "Guided spatial patch differs from dense fixed oracle");
  }
  auto accepted = engine.fixedHypothesisMap(recovered->hypothesis);
  accepted.map->noisePower = maxima[2].map->noisePower;
  Detection point(32, 0, 10 * std::log10(std::abs(accepted.map->data[0][32])) - accepted.map->noisePower);
  Interpolate interpolate(true, true);
  auto oracle = interpolate.process(&point, accepted.map.get());
  check(oracle->get_nDetections() == 1 && recovered->delay == oracle->get_delay()[0] &&
    recovered->snr == oracle->get_snr()[0] && result.windows[2].sequences[7] == 1,
    "Union interpolation or source lineage differs from the accepted fixed hypothesis");
  std::cout << "nonwinning_beam winner_matched_accept=0 union_accept=1 recovered_beam="
    << recovered->fixed.beam << " depth=" << recovered->fixed.depth << '\n';
  options.workers = 4; Union parallel(options); const auto compared = parallel.process(engine, maxima);
  check(compared.available && compared.acceptedCells == result.acceptedCells && compared.candidates.size() == result.candidates.size(),
    "Bounded parallel union changed acceptance");
  for (size_t index = 0; index < result.candidates.size(); ++index)
    check(compared.candidates[index].hypothesis == result.candidates[index].hypothesis &&
      compared.candidates[index].ratio == result.candidates[index].ratio &&
      compared.candidates[index].delay == result.candidates[index].delay, "Parallel union changed stable decisions");
  const auto plan = engine.fixedHypothesisPlan();
  options.maximumWork = plan.projectionWork + plan.readyTrials * 65 * 24 + options.maximumRepairs * 2 * options.training;
  Union noCandidateWork(options); const auto candidateRefusal = noCandidateWork.process(engine, maxima);
  check(!candidateRefusal.available && candidateRefusal.candidateCapacity == 0 && candidateRefusal.candidates.empty() &&
    candidateRefusal.declaredTrials == 56, "Interpolation work overflow published a truncated union");
  ++maxima[2].window.firstSamples[7];
  const auto stale = parallel.process(engine, maxima);
  check(!stale.available && stale.candidates.empty() && stale.declaredTrials == 56,
    "Union accepted a maximum map from a different raw aperture");
}
void fallbackAndIdentity() {
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  Experiment::Config baseline; baseline.temporal = config(); baseline.channelIds = {0}; baseline.spatialCoefficients = {{1, 0}};
  auto candidate = baseline; candidate.fixedHypothesisCfar.emplace(); candidate.fixedHypothesisCfar->maximumWork = 1;
  check(Experiment::configurationSha256(baseline) != Experiment::configurationSha256(candidate), "Union policy is absent from producer identity");
  auto changedShare = candidate; changedShare.fixedHypothesisCfar->familyPfaFraction = .5;
  check(Experiment::configurationSha256(candidate) != Experiment::configurationSha256(changedShare),
    "Union family PFA allocation is absent from producer identity");
  auto changedBreadth = candidate; changedBreadth.fixedHypothesisCfar->selectedCandidateLimit = 4096;
  check(Experiment::configurationSha256(candidate) != Experiment::configurationSha256(changedBreadth),
    "Offline efficacy breadth is absent from producer identity");
  Union::Config invalidBreadth; invalidBreadth.selectedCandidateLimit = 4097;
  rejects([&] { Union invalid(invalidBreadth); });
  invalidBreadth.selectedCandidateLimit = 256; invalidBreadth.maximumWork = uint64_t(1) << 31;
  rejects([&] { Union invalid(invalidBreadth); });
  Experiment nc(baseline, true), refused(candidate, true); auto input = map(), power = map();
  for (uint32_t column = 0; column < 65; ++column) { input.data[0][column] = {1 + .01 * column, .1}; power.data[0][column] = {std::norm(input.data[0][column]), 0}; }
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    Experiment::Frame frame{4, sequence, sequence * 10, sequence * 10 + 10, 100000000, 1, 100, true, true};
    Experiment::Pilot pilot{frame, 0, {1, 0}, 1};
    const auto expected = nc.process({&input}, {0}, frame, pilot, power);
    const auto actual = refused.process({&input}, {0}, frame, pilot, power);
    check(actual.fixedHypothesisCfar && !actual.fixedHypothesisCfar->available, "Refused union acquired an operational result");
    for (uint32_t bank = 1; bank < 4; ++bank)
      check(expected.noncoherent.banks[bank].detectorPower == actual.noncoherent.banks[bank].detectorPower &&
        expected.noncoherent.banks[bank].validCells == actual.noncoherent.banks[bank].validCells,
        "Coherent union refusal changed NC fallback");
  }
}
void canonicalSpatialAllocation() {
  using namespace blah2::detection;
  struct Case { uint32_t depth, beams, motion; double upstream; bool refine; };
  for (const auto fixture : {Case{4, 1, 0, 1, true}, {8, 4, 0, 2.5, true},
       {8, 4, 1, 4, true}, {8, 4, 1, 1, false}}) {
    CoherentIntegrationConfig policy; policy.enabled = true;
    policy.policy = CoherentResearchPolicy::fixedHypothesisPublicationV1;
    policy.upstreamSpatialTrials = fixture.upstream; policy.refineDopplerPhase = fixture.refine;
    DetectorIntegration integration(fixture.depth, fixture.motion, 0, fixture.beams, UINT32_MAX, policy);
    constexpr double nominal = .01;
    CfarDetector1D detector(nominal / fixture.upstream, 1, 3, 0, 0);
    const double powerPfa = detector.falseAlarmProbability();
    auto channel = std::make_shared<ComplexMap>(map(3, 33));
    for (auto& row : channel->data) for (auto& value : row) value = {1, .1};
    channel->data[1][16] = {10, 0}; channel->set_metrics();
    std::vector<std::shared_ptr<ComplexMap>> channels{channel};
    std::vector<Complex> weights(fixture.beams, {1, 0});
    std::vector<uint32_t> beams(99, 1);
    CoherentIntegrationInput input; input.complex = channel.get(); input.beams = &beams;
    input.pilot = Complex{1, 0}; input.captureSampleRateHz = 100;
    input.channelMaps = &channels; input.spatialWeights = &weights;
    input.spatialBeams = fixture.beams; input.spatialChannels = 1;
    const uint64_t paths = fixture.motion ? 9 : 1;
    const uint64_t phases = fixture.refine ? (fixture.depth == 8 ? 28 : 12) : (fixture.depth == 8 ? 3 : 2);
    const uint64_t declared = fixture.beams * paths * phases;
    for (uint64_t sequence = 1; sequence <= fixture.depth; ++sequence) {
      auto power = std::make_unique<ComplexMap>(*channel);
      auto metrics = integration.process(power, 41, sequence * 10, sequence * 10 + 10, true, &beams);
      integration.qualifyCoherent(metrics, &input, sequence * 10, *power, &detector);
      check(metrics.coherent && metrics.coherent->publication, "Canonical allocation fixture did not reach fixed union");
      const auto& result = *metrics.coherent->publication;
      check(result.selectedSearchTrials + result.omittedSearchTrials == result.declaredSearchTrials,
        "Warmup or selected execution lost declared search exposure");
      if (sequence == 1) check(!result.available && !result.complete && result.selectedSearchTrials == 0 &&
          result.omittedSearchTrials == result.declaredSearchTrials && !result.reason.empty(),
        "All-unready warmup published a complete search or omitted its charge");
      check(result.declaredTrials == declared && metrics.coherent->declaredCoherentTrials == paths * phases,
        "Beam, depth, motion or phase was charged twice or discounted during warmup");
      const double expected = nominal / (2 * declared);
      check(std::abs(result.hypothesisPfa - expected) <= expected * 1e-14 &&
          std::abs(result.familyPfa - nominal * .5) <= nominal * 1e-14,
        "Canonical union did not restore only the explicit upstream spatial divisor");
      CfarDetector1D fixed(result.hypothesisPfa, 1, 3, 0, 0);
      const double coefficient = fixed.matchedThreshold({12, 12});
      const double exactTail = std::pow(1 + coefficient / 12, -12);
      check(std::abs(exactTail * declared - nominal * .5) <= nominal * 1e-12,
        "Exact exponential tail does not exhaust the reserved coherent family once");
      check(detector.falseAlarmProbability() == powerPfa, "Coherent PFA restoration mutated the power detector");
      if (sequence == fixture.depth) {
        const auto json = annotateIntegration("{}", metrics);
        check(json.find("\"upstream_spatial_trials\":") != std::string::npos &&
            json.find("\"power_family_per_spatial_trial_pfa\":") != std::string::npos,
          "Published allocation omitted upstream provenance or power per-trial budget");
      }
    }
    input.pilot.reset();
    auto power = std::make_unique<ComplexMap>(*channel);
    auto metrics = integration.process(power, 41, (fixture.depth + 1) * 10, (fixture.depth + 2) * 10, true, &beams);
    integration.qualifyCoherent(metrics, &input, (fixture.depth + 1) * 10, *power, &detector);
    check(!metrics.coherent->publication && metrics.coherent->nominalPfa == powerPfa * fixture.upstream,
      "Pilot refusal changed the reserved nominal budget");
  }
  CoherentIntegrationConfig invalid; invalid.enabled = true;
  invalid.policy = CoherentResearchPolicy::fixedHypothesisPublicationV1;
  for (double factor : {0., .5, double(NAN), double(INFINITY), 361.}) {
    invalid.upstreamSpatialTrials = factor;
    rejects([&] { DetectorIntegration refused(8, 0, 0, 12, UINT32_MAX, invalid); });
  }
  invalid.upstreamSpatialTrials = 2;
  rejects([&] { DetectorIntegration refused(8, 0, 0, 1, UINT32_MAX, invalid); });
  std::cout << "canonical_pfa explicit_upstream_spatial_provenance=1 full_hypotheses_once=1 exact_tail=1 warmup_no_recycling=1 power_unchanged=1\n";
}
void boundedPerformance() {
  Engine engine(config()); std::array<Engine::Bank, 3> maxima;
  std::mt19937_64 random(1893); std::normal_distribution<double> gaussian;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto input = map(17, 1024);
    for (auto& row : input.data) for (auto& value : row) value = {gaussian(random), gaussian(random)};
    maxima = engine.process(input, 11, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
  }
  Union::Config options; options.training = 127; options.workers = 2;
  Union processor(options); const auto result = processor.process(engine, maxima);
  check(result.available, result.reason.c_str());
  check(result.evaluated == 28 * 17 * 1024 && result.byteBound <= (64u << 20) &&
    result.workBound <= (uint64_t(1) << 27) && result.milliseconds < 15000,
    "Bounded native-size union exceeded its work/memory/performance contract");
  std::cout << "union_performance_cells=17408 hypotheses=28 training=127 work_bound=" << result.workBound
    << " byte_bound=" << result.byteBound << " milliseconds=" << result.milliseconds << '\n';
}
void selectedProjectionParity() {
  Engine engine(config()); auto input = map(3, 65); std::array<Engine::Bank, 3> maxima;
  blah2::integration::TemporalEvidence temporal({8, 0, 0});
  blah2::integration::TemporalEvidence::Result power;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 65; ++column)
      input.data[row][column] = {1 + .03 * std::sin(double(sequence + row + column)), .01};
    input.data[1][32] = {40, 0}; input.data[1][31] = input.data[1][33] = {3, 0};
    maxima = engine.process(input, 17, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
    power = temporal.process(input, 17, sequence);
  }
  const auto plan = engine.fixedHypothesisPlan();
  for (uint64_t id = 0; id < plan.readyTrials; ++id) {
    const auto dense = engine.fixedHypothesisMap(id);
    for (uint64_t cell : {uint64_t(0), uint64_t(65 + 32), uint64_t(194)}) {
      const auto patch = engine.fixedHypothesisPatch(id, cell, 7);
      const uint32_t row = uint32_t(cell / 65), column = uint32_t(cell % 65);
      for (uint32_t r = 0; r < patch.map->rows(); ++r) for (uint32_t c = 0; c < patch.map->cols(); ++c) {
        const uint32_t nativeRow = uint32_t(patch.map->doppler[r] + 1), nativeColumn = uint32_t(patch.map->delay[c]);
        if (nativeRow != row && nativeColumn != column) continue;
        check(patch.valid[r * patch.map->cols() + c] == dense.valid[nativeRow * 65 + nativeColumn] &&
          patch.map->data[r][c] == dense.map->data[nativeRow][nativeColumn], "Compact fixed projection changed a native tap");
      }
    }
  }
  Union::Config options; options.training = 6; options.familyPfaFraction = .5;
  Union dense(options); const auto expected = dense.process(engine, maxima);
  options.maximumWork = plan.projectionWork + plan.readyTrials * 195 * 24 + options.maximumRepairs * 12 - 1;
  Union selected(options); const auto actual = selected.process(engine, maxima);
  check(expected.available && expected.complete && actual.available && !actual.complete && actual.evaluated > 0,
    "Selected fixed hypotheses did not evaluate under the bounded work contract");
  check(actual.hypothesisPfa == expected.hypothesisPfa && actual.declaredSearchTrials == expected.declaredSearchTrials &&
    actual.selectedSearchTrials + actual.omittedSearchTrials == actual.declaredSearchTrials && actual.omittedCells > 0,
    "Candidate selection discounted omitted trials or claimed completeness");
  CfarDetector1D nominal(options.pfa, 1, 6, 0, 0);
  check(actual.hypothesisPfa == nominal.forIntegration(1, 2.0 * plan.declaredTrials)->falseAlarmProbability(),
    "Coherent split differs from canonical per-CUT family PFA semantics");
  check(!actual.candidates.empty(), "Selected positive fixture produced no coherent detections");
  check(actual.selectedCuts.size() == actual.selectedCells, "Selected diagnostic transcript omitted a CUT");
  check(std::accumulate(actual.interpolatedEvents.begin(), actual.interpolatedEvents.end(), uint64_t(0)) +
      std::accumulate(actual.interpolationRejected.begin(), actual.interpolationRejected.end(), uint64_t(0)) == actual.acceptedEvents &&
      std::accumulate(actual.candidateBankCells.begin(), actual.candidateBankCells.end(), uint64_t(0)) == actual.candidates.size(),
    "Fixed CFAR-to-interpolation candidate accounting differs");
  for (const auto& candidate : actual.candidates) {
    const auto observed = std::find_if(actual.selectedCuts.begin(), actual.selectedCuts.end(), [&](const auto& cut) {
      return cut.cell == candidate.cell && cut.depth == candidate.fixed.depth;
    });
    check(observed != actual.selectedCuts.end() && observed->candidatePhase == candidate.fixed.phase &&
        observed->coherentRatio == candidate.ratio && observed->bestPhase == candidate.fixed.phase &&
        observed->evaluatedPhases == observed->phases && observed->beam == candidate.fixed.beam &&
        observed->phases == 2 * candidate.fixed.depth && observed->selectionRatio >= 0 && observed->trainingCells > 0 &&
        std::string(observed->fate) == "publication_candidate", "Selected per-CUT diagnostic differs from evaluated candidate");
    const auto found = std::find_if(expected.candidates.begin(), expected.candidates.end(), [&](const auto& value) {
      return value.cell == candidate.cell && value.fixed.depth == candidate.fixed.depth;
    });
    check(found != expected.candidates.end(),
      "Screened winner was not contained in the complete fixed-hypothesis oracle");
    if (found->ratio < candidate.ratio)
      std::cout << "certified_tree_ratio_roundoff=" << std::hexfloat << found->ratio << ',' << candidate.ratio << std::defaultfloat << '\n';
    auto projection = engine.fixedHypothesisMap(candidate.hypothesis);
    const auto bank = candidate.fixed.depth == 2 ? 0 : candidate.fixed.depth == 4 ? 1 : 2;
    projection.map->noisePower = maxima[bank].map->noisePower;
    CfarDetector1D fixed(actual.hypothesisPfa, 1, 6, 0, 0);
    CfarDetector1D::Training training;
    const auto row = candidate.cell / 65, column = candidate.cell % 65;
    for (int offset = -7; offset <= 7; ++offset) if (std::abs(offset) > 1) {
      const int neighbor = int(column) + offset;
      if (neighbor >= 0 && neighbor < 65 && projection.valid[row * 65 + neighbor]) {
        training.sum += std::norm(projection.map->data[row][neighbor]); ++training.count;
      }
    }
    check(observed->trainingSum == training.sum && observed->trainingCells == training.count &&
        candidate.ratio == std::norm(projection.map->data[row][column]) / fixed.matchedThreshold(training),
      "Selected exact training differs from the same dense hypothesis");
    auto raw = fixed.process(projection.map.get(), projection.valid);
    Interpolate interpolate(true, true); const auto refined = interpolate.process(raw.get(), projection.map.get());
    const auto delays = refined->get_delay(), dopplers = refined->get_doppler(), snrs = refined->get_snr();
    bool matched = false;
    for (size_t at = 0; at < delays.size(); ++at)
      matched |= delays[at] == candidate.delay && dopplers[at] == candidate.doppler && snrs[at] == candidate.snr;
    check(matched, "Selected patch interpolation differs from the same dense hypothesis");
  }
  options.workers = 4; Union parallel(options); const auto compared = parallel.process(engine, maxima);
  check(compared.available && compared.acceptedCells == actual.acceptedCells && compared.evaluated == actual.evaluated &&
    compared.candidates.size() == actual.candidates.size(), "Selected worker count changed outcomes");
  for (size_t i = 0; i < actual.candidates.size(); ++i)
    check(compared.candidates[i].hypothesis == actual.candidates[i].hypothesis &&
      compared.candidates[i].ratio == actual.candidates[i].ratio, "Selected ordered merge changed tie decisions");
  const auto before = input.data;
  blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
  const auto refused = selected.process(engine, maxima, &expired);
  check(!refused.available && refused.candidates.empty() && refused.hypothesisPfa == actual.hypothesisPfa && input.data == before,
    "Selected refusal modified the power fallback or its reserved allocation");
  // No family can use the masked first row, but the maximum axis still
  // applies to every selected family in this bank.
  const auto savedSupport = maxima[2].valid;
  std::fill_n(maxima[2].valid.begin(), maxima[2].map->cols(), uint8_t(0));
  const auto masked = selected.process(engine, maxima);
  check(masked.available && masked.selectedBankCells[2] > 0, "Masked-axis fixture lost every depth-eight family");
  const double originalDoppler = maxima[2].map->doppler.front();
  maxima[2].map->doppler.front() = std::numeric_limits<double>::quiet_NaN();
  const auto nonfiniteAxis = selected.process(engine, maxima);
  check(!nonfiniteAxis.available && nonfiniteAxis.candidates.empty(),
    "Selected family accepted a NaN elsewhere on the immutable maximum axis");
  maxima[2].map->doppler.front() = originalDoppler;
  maxima[2].valid = savedSupport;
  ++maxima[2].window.firstSamples[7];
  const auto stale = selected.process(engine, maxima);
  check(!stale.available && stale.candidates.empty(), "Selected route accepted stale aperture lineage");
}
void nonwinningPhaseSelection() {
  Engine engine(config()); std::array<Engine::Bank, 3> maxima;
  constexpr uint64_t cell = 32;
  const double pi = std::acos(-1.);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto input = map(); const double age = double(8 - sequence);
    for (uint32_t column = 0; column < 65; ++column) {
      auto& value = input.data[0][column]; value = {1, 0};
      // A strong stationary background and weaker broad phase noise make the
      // CUT-power winner differ from its matched-CFAR-ratio winner.
      for (uint32_t frequency = 1; frequency < 8; ++frequency)
        value += std::polar(.07, 2 * pi * frequency * (age + column) / 8);
    }
    input.data[0][32] = 2. + std::polar(.6, 2 * pi * age / 8);
    maxima = engine.process(input, 29, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
  }
  Union::Config options; options.pfa = .05; options.training = 6;
  Union full(options); const auto oracle = full.auditCells(engine, maxima, {cell});
  const auto& expected = oracle.cells.at(2);
  check(oracle.available && oracle.complete && !expected.guidedWinner.accepted &&
      expected.guidedMaximumRatio.accepted &&
      expected.guidedMaximumRatio.fixed.phase != expected.guidedWinner.fixed.phase &&
      expected.guidedMaximumRatio.power < expected.guidedWinner.power,
    "Phase fixture does not isolate a lower-power passing matched-CFAR phase");
  const auto plan = engine.fixedHypothesisPlan();
  options.maximumWork = plan.projectionWork + plan.readyTrials * 65 * 24 + options.maximumRepairs * 12 - 1;
  Union selected(options); const auto actual = selected.process(engine, maxima);
  const auto recovered = std::find_if(actual.candidates.begin(), actual.candidates.end(), [](const auto& candidate) {
    return candidate.cell == cell && candidate.fixed.depth == 8;
  });
  std::cout << "phase_fixture available=" << actual.available << " complete=" << actual.complete
    << " selected=" << actual.selectedCells << " expected_hypothesis=" << expected.guidedMaximumRatio.hypothesis
    << " expected_ratio=" << expected.guidedMaximumRatio.ratio
    << " recovered_hypothesis=" << (recovered == actual.candidates.end() ? UINT64_MAX : recovered->hypothesis)
    << " recovered_ratio=" << (recovered == actual.candidates.end() ? 0 : recovered->ratio)
    << " reason=" << actual.reason << '\n';
  check(actual.available && !actual.complete && recovered != actual.candidates.end() &&
      recovered->hypothesis == expected.guidedMaximumRatio.hypothesis &&
      recovered->ratio == expected.guidedMaximumRatio.ratio &&
      actual.hypothesisPfa == oracle.hypothesisPfa && actual.declaredTrials == oracle.declaredTrials,
    "Selected route discarded the passing residual phase or changed the full trial charge");
  const auto observed = std::find_if(actual.selectedCuts.begin(), actual.selectedCuts.end(), [](const auto& cut) {
    return cut.cell == cell && cut.depth == 8;
  });
  check(observed != actual.selectedCuts.end() && observed->phases == 16 && observed->evaluatedPhases == 16 &&
      observed->bestPhase == recovered->fixed.phase && observed->candidatePhase == recovered->fixed.phase &&
      observed->family.motion.delay == expected.guidedWinner.fixed.motion.delay &&
      observed->family.motion.doppler == expected.guidedWinner.fixed.motion.doppler &&
      observed->beam == expected.guidedWinner.fixed.beam,
    "Phase-family recovery changed beam/motion guidance or omitted phase evidence");
  std::cout << "nonwinning_phase numerator_winner_accept=0 matched_phase_accept=1 phases=16 full_charge_unchanged=1\n";
}
void acceptedNonpeakAndCompetition() {
  Engine engine(config()); auto input = map(3, 65);
  for (auto& row : input.data) for (auto& value : row) value = {1, 0};
  input.data[1][32] = {40, 0}; input.data[1][33] = {80, 0};
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    engine.process(input, 18, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
  auto dense = engine.fixedHypothesisMap(0);
  auto patch = engine.fixedHypothesisPatch(0, 65 + 32, 7);
  CfarDetector1D detector(.001 / 28, 1, 6, 0, 0); Interpolate interpolate(true, true);
  for (auto* fixed : {&dense, &patch}) {
    const uint32_t column = uint32_t(std::find(fixed->map->delay.begin(), fixed->map->delay.end(), 32) - fixed->map->delay.begin());
    const uint64_t cut = fixed->map->cols() + column;
    auto prepared = detector.fixedHypothesisTraining(*fixed->map, fixed->valid, 4096);
    auto cuts = fixed->valid; std::fill(cuts.begin(), cuts.end(), 0); cuts[cut] = 1;
    auto found = detector.process(fixed->map.get(), cuts, nullptr, nullptr, 2, nullptr, nullptr,
      &prepared.power, nullptr, &prepared.training);
    check(found->get_nDetections() == 1, "Nonpeak fixture no longer accepts the high guard-adjacent CFAR CUT");
    check(interpolate.process(found.get(), fixed->map.get())->get_nDetections() == 0,
      "Dense/patch canonical interpolation published a guard-adjacent nonpeak");
  }
  Detection competing({32, 32.25}, {0, 0}, {6, 30});
  competing.set_evidence({{18, 8, 1, 0, 0, 0, {8}}, {18, 8, 4, 6, 0, 0, {5, 6, 7, 8}}});
  Centroid centroid(2, 2, 1); std::vector<size_t> suppressed;
  const auto result = centroid.process(&competing, 5, &suppressed);
  check(result->get_nDetections() == 1 && result->get_evidence()[0].depth == 1 &&
      suppressed == std::vector<size_t>{SIZE_MAX, 0},
    "Canonical current-CPI preference failed to retain an already measured peak");
  std::cout << "fixed_fates dense_patch_accepted_nonpeak_rejected=1 canonical_current_peak_preferred=1\n";
}
void powerPriorityAndTrackerContinuity() {
  using namespace blah2::detection;
  auto input = map(7, 65);
  for (auto& row : input.data) for (auto& value : row) value = {1, 0};
  input.data[3][32] = {100, 0}; input.set_metrics();
  IntegrationMetrics metrics; metrics.cpis = 8; metrics.ready = true;
  metrics.evidence = std::make_shared<blah2::integration::TemporalEvidence::Result>();
  metrics.evidence->epoch = 25; metrics.evidence->sequence = 8;
  metrics.evidence->currentMap = std::make_unique<ComplexMap>(input);
  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->policy = CoherentResearchPolicy::fixedHypothesisPublicationV1;
  metrics.coherent->publication.emplace();
  auto& publication = *metrics.coherent->publication;
  publication.available = true;
  metrics.coherent->banks[0].map = std::make_unique<ComplexMap>(input);
  CfarDetector1D detector(.05, 1, 6, 0, 0);
  Centroid centroid(2, 2, 1); Interpolate interpolate(true, true);
  const auto run = [&] { return detectProducts(input, detector, centroid, interpolate, metrics); };
  const auto baseline = run();
  check(baseline->get_nDetections() == 1, "Power priority fixture needs one canonical power candidate");
  const double d = baseline->get_delay()[0], f = baseline->get_doppler()[0], snr = baseline->get_snr()[0];
  const auto nominate = [&](double delay, double doppler, double strength) {
    publication.candidates = {{uint64_t(3 * 65 + 32), 0, delay, doppler, strength, 2, {2, 0, 0, {}}}};
    publication.windows[0] = {25, metrics.evidence->sequence, 2, 0, 0,
      {metrics.evidence->sequence, metrics.evidence->sequence - 1}};
    publication.selectedCuts.resize(1); publication.selectedCuts[0].cell = 3 * 65 + 32;
    publication.selectedCuts[0].depth = 2; publication.selectedCuts[0].fate = "publication_candidate";
  };
  const auto unchanged = [&](Detection& expected, Detection& actual) {
    check(expected.get_delay() == actual.get_delay() && expected.get_doppler() == actual.get_doppler() &&
        expected.get_snr() == actual.get_snr() && actual.get_evidence().size() == 1 &&
        actual.get_evidence()[0].depth == 1 && actual.get_evidence()[0].bank == 0,
      "Coherent overlap relocated or suppressed the canonical power candidate");
  };
  for (double strength : {snr - 1, snr, snr + 100})
    for (const auto& offset : std::vector<std::pair<double, double>>{{0, 0}, {.25, 0},
        {std::nextafter(2., 0.), 0}, {0, std::nextafter(2., 0.)}, {-1.75, -1.75}}) {
      // Use nextafter on final coordinates to keep the boundary test exact.
      const double delay = offset.first > 1.99 ? std::nextafter(d + 2, d) : d + offset.first;
      nominate(delay, f + offset.second, strength); const auto actual = run(); unchanged(*baseline, *actual);
      check(metrics.coherent->publicationPowerOverlapRejected[0] == 1 &&
          std::string(publication.selectedCuts[0].fate) == "redundant_power_overlap",
        "Power overlap did not retain its exact rejection diagnostic");
    }
  for (const auto& offset : std::vector<std::pair<double, double>>{{2, 0}, {-2, 0}, {0, 2}, {0, -2}}) {
    nominate(d + offset.first, f + offset.second, snr + 100); const auto actual = run();
    check(actual->get_nDetections() == 2 && metrics.coherent->publicationPowerOverlapRejected[0] == 0 &&
        metrics.coherent->publishedDetections[0] == 1,
      "Exact open suppression boundary incorrectly rejected a separate coherent candidate");
  }
  Tracker expected(2, 3, 2, .5, 0, 100, 1), actual(2, 3, 2, .5, 0, 100, 1);
  for (uint64_t sequence = 8; sequence <= 19; ++sequence) {
    metrics.evidence->sequence = sequence;
    publication.candidates.clear(); publication.selectedCuts.clear(); const auto power = run();
    nominate(d + (sequence % 2 ? .75 : -.75), f + (sequence % 2 ? .75 : -.75), snr + 100);
    const auto combined = run(); unchanged(*power, *combined);
    const auto referenceTrack = expected.process(power.get(), sequence * 500);
    const auto observedTrack = actual.process(combined.get(), sequence * 500);
    check(referenceTrack->get_n() == observedTrack->get_n() && observedTrack->get_n() == 1,
      "Redundant coherent support changed tracker births or continuity");
    check(referenceTrack->get_current(0).get_delay() == observedTrack->get_current(0).get_delay() &&
        referenceTrack->get_current(0).get_doppler() == observedTrack->get_current(0).get_doppler() &&
        referenceTrack->get_state(0) == observedTrack->get_state(0) &&
        referenceTrack->get_nInactive(0) == observedTrack->get_nInactive(0) &&
        referenceTrack->get_current_source(0) == observedTrack->get_current_source(0),
      "Alternating coherent neighbors changed canonical measurement-backed tracking");
  }
  std::cout << "power_priority exact_boundary_ties=1 measurement_backed_tracker_parity=1\n";
}
struct DiscoveryTrace {
  uint64_t firstSequence = 0, lastCredit = 0, lastRawEnd = 0;
  uint32_t credits = 0, measuredActive = 0, firstConfirmedCredits = 0;
  bool bornCoherent = false, weak = false, strong = false;
};

// Synthetic complex CAFs at the public product-stage boundary. A zero-mean
// signed clutter term is anticorrelated across adjacent CPIs. The scatterer
// adds a phase-stable component in quadrature, independently of the detector.
// Its nonzero Doppler has an integer number of cycles per half-second hop.
// Range change across this short aperture is below one 1-km delay cell.
void unseededDiscovery() {
  using namespace blah2;
  constexpr uint32_t frames = 48, span = 100, weakRow = 2, strongRow = 6;
  constexpr uint32_t weakColumn = 20, strongColumn = 47;
  pipeline::ProductConfig ordinary;
  ordinary.minimumDelay = 5; ordinary.rangeResolution = 1000;
  ordinary.integrationCpis = 8; ordinary.trackerM = 4; ordinary.trackerN = 25;
  auto research = ordinary; research.coherentIntegration.enabled = true;
  research.coherentIntegration.policy = detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;

  for (unsigned signals : {0u, 1u, 2u}) {
    pipeline::ProductStages baseline{pipeline::RadarPlan(ordinary), true};
    pipeline::ProductStages candidate{pipeline::RadarPlan(research), true};
    std::array<std::map<std::string, DiscoveryTrace>, 2> traces;
    std::array<unsigned, 2> weakDetections{};
    std::mt19937 signs(0x13c0ffeeu);
    auto caf = map(9,65);
    for (uint32_t row = 0; row < caf.rows(); ++row) caf.doppler[row] = 12 + 2 * row;
    std::vector<double> pairSigns(caf.rows() * caf.cols());
    for (uint64_t sequence = 1; sequence <= frames; ++sequence) {
      if (sequence & 1) for (auto& sign : pairSigns) sign = signs() & 1 ? 1. : -1.;
      for (uint32_t row = 0; row < caf.rows(); ++row) {
        const double clutter = row == weakRow || row == strongRow ? 1. : .5;
        for (uint32_t col = 0; col < caf.cols(); ++col)
          caf.data[row][col] = {0., clutter * pairSigns[row*caf.cols()+col] * (sequence & 1 ? 1. : -.75)};
      }
      if (sequence >= 9 && signals) caf.data[weakRow][weakColumn] += 1.2;
      if (signals == 2) caf.data[strongRow][strongColumn] += 12.;
      caf.set_metrics();
      const pipeline::Position position{19, sequence * span, (sequence+1)*span, sequence*500, true};
      detection::CoherentIntegrationInput source;
      source.complex = &caf; source.pilot = Complex{1,0}; source.captureSampleRateHz = 200;
      for (unsigned arm = 0; arm < 2; ++arm) {
        auto& stages = arm ? candidate : baseline;
        auto input = std::make_unique<ComplexMap>(caf);
        auto output = stages.process(input, position, true, {}, nullptr, {}, nullptr, nullptr, &source);
        check(output.detections && output.tracks && output.integration, "Discovery product stages did not run");
        auto matches = [](double delay, double doppler, double column, double frequency) {
          return std::abs(delay-column) <= 1 && std::abs(doppler-frequency) <= 2;
        };
        const auto delays = output.detections->get_delay(), dopplers = output.detections->get_doppler();
        for (size_t index = 0; index < delays.size(); ++index)
          weakDetections[arm] += matches(delays[index], dopplers[index], weakColumn, caf.doppler[weakRow]);
        const auto coherent = output.integration->coherent;
        if (arm && sequence >= 8) {
          check(coherent && coherent->publication && coherent->publication->available,
            "Discovery fixed-hypothesis search did not execute");
          for (size_t index = 0; index < 3; ++index)
            check(coherent->banks[index].ready && coherent->publication->evaluatedCells[index],
              "Discovery fixture omitted a ready 2/4/8-CPI bank");
        }
        for (const auto& state : stages.tracker.qualificationState()) {
          auto& trace = traces[arm][state.id];
          const auto& evidence = state.measurementEvidence;
          const bool measured = state.source == uint32_t(Track::Source::detector);
          const bool isCoherent = evidence.bank >= 5 && evidence.bank <= 7;
          if (!trace.firstSequence) {
            check(measured && state.state == 0 && Detection::valid_evidence(evidence),
              "Discovery birth did not originate in a native tentative measurement");
            trace.firstSequence = sequence; trace.bornCoherent = isCoherent;
            trace.weak = matches(state.delay,state.doppler,weakColumn,caf.doppler[weakRow]);
            trace.strong = matches(state.delay,state.doppler,strongColumn,caf.doppler[strongRow]);
          }
          if (state.highWaterSequence > trace.lastCredit) {
            check(measured && Detection::valid_evidence(evidence) && evidence.newestSequence == sequence && state.highWaterSequence == sequence,
              "Discovery confirmation used unmeasured or stale support");
            const auto first = evidence.sequences[evidence.depth-1] * span;
            const auto end = (sequence+1) * span;
            check(first >= trace.lastRawEnd, "Discovery credited overlapping raw samples twice");
            if (isCoherent) {
              check(coherent && coherent->publication, "Coherent credit lacks a source publication");
              const auto& window = coherent->publication->windows[evidence.bank-5];
              check(window.epoch == evidence.epoch && window.sequences == evidence.sequences &&
                window.firstSamples[evidence.depth-1] == first && window.endSamples[0] == end,
                "Discovery coherent credit lost its exact measured raw support");
            }
            ++trace.credits; trace.lastCredit = sequence; trace.lastRawEnd = end;
          }
          if (measured && state.state == 2) {
            if (trace.weak && signals) check(matches(state.delay,state.doppler,weakColumn,caf.doppler[weakRow]),
              "Measured weak track left its truth gate");
            if (trace.strong && signals == 2) check(matches(state.delay,state.doppler,strongColumn,caf.doppler[strongRow]),
              "Measured strong track left its truth gate");
            if (!trace.measuredActive) trace.firstConfirmedCredits = trace.credits;
            ++trace.measuredActive;
          }
        }
      }
    }
    for (unsigned arm = 0; arm < 2; ++arm) {
      unsigned weak = 0, strong = 0, unknown = 0;
      for (const auto& [id,trace] : traces[arm]) {
        (void)id;
        if (!trace.measuredActive) continue;
        check(trace.measuredActive >= 2 && trace.firstConfirmedCredits >= ordinary.trackerM,
          "Discovery confirmation lacks independent credits and subsequent measurements");
        if (trace.weak && signals) {
          ++weak;
          check(arm && trace.bornCoherent, "Weak track did not start from an unseeded coherent measurement");
        } else if (trace.strong && signals == 2) ++strong;
        else ++unknown;
      }
      std::cout << "synthetic_discovery signals=" << signals << " arm=" << arm
        << " weak_detections=" << weakDetections[arm] << " confirmed_weak=" << weak
        << " confirmed_strong=" << strong << " confirmed_unmatched=" << unknown << '\n';
      check(!unknown && strong == unsigned(signals == 2), "Discovery controls changed a strong or unmatched track");
      check(weak == unsigned(arm && signals), "Weak unseeded track never reached measured confirmation");
      if (!arm) check(!weakDetections[arm], "Ordinary detector established the weak return");
    }
  }
}
void accumulatedPowerSelection() {
  Engine engine(config()); blah2::integration::TemporalEvidence temporal({8, 0, 0});
  auto input = map(3, 65); std::array<Engine::Bank, 3> maxima;
  blah2::integration::TemporalEvidence::Result power;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (auto& row : input.data) for (auto& value : row) value = {.1, 0};
    input.data[1][32] = {sequence == 8 ? 1. : 4., 0};
    input.data[1][50] = {sequence == 8 ? 6. : 1., 0};
    input.data[1][31] = input.data[1][33] = {.2, 0};
    input.data[1][49] = input.data[1][51] = {.2, 0};
    maxima = engine.process(input, 18, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
    power = temporal.process(input, 18, sequence);
  }
  // TemporalEvidence owns the accumulated banks. DetectorIntegration owns
  // currentMap; this owner-level fixture retains its newest input directly.
  check(std::norm(input.data[1][32]) < std::norm(input.data[1][50]) &&
    power.banks[2].detectorPower[65 + 32] > power.banks[2].detectorPower[65 + 50] &&
    power.banks[3].detectorPower[65 + 32] > power.banks[3].detectorPower[65 + 50],
    "Accumulated selection fixture no longer hides its target from the newest CPI peak");
  Union::Config options; options.training = 6; options.maximumWork = 100000;
  Union processor(options); const auto result = processor.process(engine, maxima);
  check(result.available, result.reason.c_str());
  check(result.candidateCapacity == 1 && result.selectedBankCells == std::array<uint64_t, 3>{1, 1, 1},
    "Coherent candidate admission lost independent depth coverage");
  for (uint32_t depth : {4u, 8u})
    check(std::any_of(result.candidates.begin(), result.candidates.end(), [&](const auto& candidate) {
      return candidate.cell == 65 + 32 && candidate.fixed.depth == depth;
    }), "Coherent evidence failed to nominate a target below the newest-CPI peak");
  std::cout << "coherent_depth_selection newest_peak=115 target=97 selected_bank_cells=1,1,1 recovered_depths=4,8\n";
}
void nativeSelectedGeometry(uint32_t workers = 2) {
  constexpr uint32_t rows = 601, columns = 511, beams = 12, channels = 5;
  auto policy = config(); policy.delayMotionBins = 2; policy.dopplerMotionBins = 4; policy.beamCount = beams;
  Engine engine(policy); auto input = std::make_shared<ComplexMap>(map(rows, columns));
  for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column)
    input->data[row][column] = {1 + .05 * std::sin(double(row * 13 + column * 7)), 0};
  input->data[300][255] = {100, 0}; input->data[300][254] = input->data[300][256] = {3, 0};
  blah2::integration::CoherentReductionTestAccess::history(engine, input, beams, channels);
  const auto plan = engine.fixedHypothesisPlan();
  check(!plan.refusal && plan.declaredTrials == 15120 && plan.projectionWork > (uint64_t(1) << 27),
    "Native fixed geometry retained the dense-only admission refusal");
  std::array<Engine::Bank, 3> maxima;
  blah2::integration::TemporalEvidence::Result power;
  for (uint64_t id = 0; id < plan.readyTrials; ++id) {
    const auto hypothesis = engine.fixedHypothesisAt(id);
    const uint32_t bank = hypothesis.depth == 2 ? 0 : hypothesis.depth == 4 ? 1 : 2;
    if (maxima[bank].ready) continue;
    auto fixed = engine.fixedHypothesisPatch(id, uint64_t(300) * columns + 255, 9);
    maxima[bank].ready = true; maxima[bank].depth = hypothesis.depth; maxima[bank].window = fixed.lineage;
    maxima[bank].map = std::make_unique<ComplexMap>(*input); maxima[bank].map->noisePower = 0;
    maxima[bank].valid.assign(uint64_t(rows) * columns, 1);
    maxima[bank].motion.resize(uint64_t(rows) * columns);
    maxima[bank].phaseTrial.assign(uint64_t(rows) * columns, 0);
    maxima[bank].phaseTrials = 2 * hypothesis.depth;
    auto& nc = power.banks[bank + 1]; nc.depth = hypothesis.depth; nc.ready = true; nc.window = fixed.lineage;
    nc.map = std::make_unique<ComplexMap>(*input); nc.detectorPower.resize(uint64_t(rows) * columns);
    nc.motion.resize(uint64_t(rows) * columns);
    for (uint64_t cell = 0; cell < nc.detectorPower.size(); ++cell)
      nc.detectorPower[cell] = std::norm(input->data[cell / columns][cell % columns]);
  }
  Union::Config options; options.spatialTrials = beams; options.training = 8; options.workers = workers;
  Union processor(options); const auto result = processor.process(engine, maxima);
  check(result.available, result.reason.c_str());
  check(!result.complete && result.selectedCells > 0 && result.omittedCells > 0 && result.evaluated > 0 &&
    result.selectedBankCells == std::array<uint64_t, 3>{256, 256, 256} && result.projectedHypotheses == 256 * 28 &&
    result.selectedCuts.size() == 768 &&
    std::all_of(result.selectedSubthresholdBankCells.begin(), result.selectedSubthresholdBankCells.end(),
      [](uint64_t count) { return count > 0; }) &&
    result.declaredSearchTrials == uint64_t(rows) * columns * 15120 &&
    result.selectedSearchTrials + result.omittedSearchTrials == result.declaredSearchTrials &&
    result.workBound <= options.maximumWork && result.byteBound <= options.maximumBytes && result.milliseconds < 15000,
    "Native selected geometry exceeded its complete trial charge or bounded execution contract");
  check(result.routingPeakDiagnosticsAvailable, "Native geometry lost bounded routing-peak audit");
  for (size_t bank = 0; bank < 3; ++bank) {
    const auto& peaks = result.routingPeaks[bank];
    check(peaks.size() == 4096 && result.routingPeakTotals[bank] >= peaks.size(),
      "Routing audit omitted a top-4096 nomination");
    for (size_t rank = 1; rank < peaks.size(); ++rank)
      check(peaks[rank - 1].ratio > peaks[rank].ratio ||
        (peaks[rank - 1].ratio == peaks[rank].ratio && peaks[rank - 1].cell < peaks[rank].cell),
        "Routing audit changed exact score/cell rank ordering");
    for (const auto& cut : result.selectedCuts) if (cut.depth == (2u << bank))
      check(std::any_of(peaks.begin(), peaks.begin() + 256, [&](const auto& peak) {
        return peak.cell == cut.cell && peak.ratio == cut.selectionRatio;
      }), "Diagnostic top-256 prefix differs from unchanged inference nominations");
  }
  const auto before = input->data;
  const auto beforePower = power.banks[3].detectorPower;
  auto wideOptions = options; wideOptions.selectedCandidateLimit = 4096; wideOptions.maximumWork = uint64_t(1) << 31;
  Union wideProcessor(wideOptions); const auto wide = wideProcessor.process(engine, maxima);
  check(wide.available && !wide.complete && wide.routingPeakDiagnosticsAvailable &&
    wide.selectedBankCells == std::array<uint64_t, 3>{4096, 4096, 4096} && wide.projectedHypotheses == 4096 * 28 &&
    wide.routingPeakTotals == result.routingPeakTotals &&
    wide.evaluated == 4096 * 28 && wide.selectedCuts.size() == 12288 &&
    wide.hypothesisPfa == result.hypothesisPfa && wide.declaredSearchTrials == result.declaredSearchTrials &&
    wide.selectedSearchTrials + wide.omittedSearchTrials == wide.declaredSearchTrials &&
    wide.workBound <= wideOptions.maximumWork && wide.byteBound <= wideOptions.maximumBytes && wide.milliseconds < 15000,
    "Offline K4096 efficacy admission or complete charge differs");
  std::map<std::pair<uint32_t, uint64_t>, const Union::SelectedCut*> byCell;
  for (const auto& cut : wide.selectedCuts) byCell.emplace(std::make_pair(cut.depth, cut.cell), &cut);
  for (const auto& cut : result.selectedCuts) {
    const auto& actual = *byCell.at({cut.depth, cut.cell});
    check(actual.beam == cut.beam && actual.bestPhase == cut.bestPhase && actual.candidatePhase == cut.candidatePhase &&
      actual.phases == cut.phases && actual.evaluatedPhases == cut.evaluatedPhases &&
      actual.family.motion.delay == cut.family.motion.delay && actual.family.motion.doppler == cut.family.motion.doppler &&
      actual.selectionRatio == cut.selectionRatio && actual.coherentRatio == cut.coherentRatio &&
      actual.coherentPower == cut.coherentPower && actual.trainingSum == cut.trainingSum && actual.trainingCells == cut.trainingCells &&
      std::string(actual.fate) == cut.fate, "K4096 changed an original K256 exact fixed-CFAR decision");
  }
  for (size_t bank = 0; bank < 3; ++bank) {
    check(wide.routingPeaks[bank].size() == 4096, "K4096 lost the exact nomination rank prefix");
    for (size_t rank = 0; rank < 4096; ++rank) {
      const auto& peak = wide.routingPeaks[bank][rank];
      check(peak.cell == result.routingPeaks[bank][rank].cell && peak.ratio == result.routingPeaks[bank][rank].ratio &&
        byCell.at({uint32_t(2u << bank), peak.cell})->selectionRatio == peak.ratio,
        "K4096 did not evaluate every retained coherent local peak");
    }
  }
  for (const auto& candidate : result.candidates) {
    const auto actual = std::find_if(wide.candidates.begin(), wide.candidates.end(), [&](const auto& value) {
      return value.cell == candidate.cell && value.fixed.depth == candidate.fixed.depth;
    });
    check(actual != wide.candidates.end() && actual->hypothesis == candidate.hypothesis && actual->ratio == candidate.ratio &&
      actual->delay == candidate.delay && actual->doppler == candidate.doppler && actual->snr == candidate.snr,
      "K4096 changed an original K256 interpolated candidate");
  }
  std::cout << "native_wide_selected workers=" << workers << " selected=" << wide.selectedCells << " evaluated=" << wide.evaluated
    << " milliseconds=" << wide.milliseconds << " work_bound=" << wide.workBound << " byte_bound=" << wide.byteBound
    << " first256_exact_parity=1\n";
  {
    // Wide-map (columns=1261 > 511) budget-capped admission must deduct
    // wideRankWork before computing candidateCapacity rather than overflowing
    // maximumWork and rejecting valid apertures (e.g., HomePortal 601x1261).
    Union::Config homePortal;
    homePortal.guard = 10; homePortal.training = 25; homePortal.workers = 4;
    homePortal.selectedCandidateLimit = 4096; homePortal.maximumWork = uint64_t(1) << 31;
    homePortal.spatialTrials = 1;
    Union hpUnion(homePortal);
    Union::Engine::FixedPlan hpPlan{};
    hpPlan.rows = 601; hpPlan.columns = 1261; hpPlan.beams = 1;
    hpPlan.delayMotionBins = 1; hpPlan.dopplerMotionBins = 1;
    hpPlan.readyTrials = 9ULL * (3 + 7 + 15);
    hpPlan.declaredTrials = hpPlan.readyTrials;
    hpPlan.projectionPointWork = 9ULL * (8 * 16);
    hpPlan.projectionRowWork = hpPlan.projectionPointWork * 1261;
    Union::Result hpRes{};
    hpRes.declaredTrials = hpPlan.declaredTrials;
    hpRes.declaredSearchTrials = hpPlan.declaredTrials * uint64_t(hpPlan.rows) * hpPlan.columns;
    check(hpUnion.requiresSelected(hpPlan, hpRes), "Wide 601x1261 geometry must require selected admission");
    const std::string hpMsg = "Wide 601x1261 budget-capped admission failed: " + hpRes.reason;
    check(hpUnion.admitSelected(hpPlan, 3, hpRes), hpMsg.c_str());
    check(hpRes.candidateCapacity > 0 && hpRes.candidateCapacity < 4096 &&
      hpRes.workBound <= homePortal.maximumWork && hpRes.byteBound <= homePortal.maximumBytes,
      "Wide 601x1261 budget-capped admission violated work or memory bounds");
  }
  options.maximumWork = 1; Union unavailable(options); const auto refused = unavailable.process(engine, maxima);
  check(!refused.available && refused.candidates.empty() && refused.hypothesisPfa == result.hypothesisPfa && input->data == before,
    "Native resource refusal changed fallback input or recycled PFA");
  check(power.banks[3].detectorPower == beforePower, "Native refusal mutated canonical NC detector powers");
  std::cout << "native_selected rows=" << rows << " columns=" << columns << " workers=" << workers << " declared_trials=" << result.declaredTrials
    << " selected=" << result.selectedCells << " omitted=" << result.omittedCells << " evaluated=" << result.evaluated
    << " projected_hypotheses=" << result.projectedHypotheses << " milliseconds=" << result.milliseconds
    << " selected_subthreshold=" << result.selectedSubthresholdBankCells[0] << ','
    << result.selectedSubthresholdBankCells[1] << ',' << result.selectedSubthresholdBankCells[2]
    << " work_bound=" << result.workBound << " byte_bound=" << result.byteBound << '\n';
}
void belowSingleCpiRatioSelection() {
  Engine engine(config()); blah2::integration::TemporalEvidence temporal({8, 0, 0});
  auto input = map(3, 65); std::array<Engine::Bank, 3> maxima;
  blah2::integration::TemporalEvidence::Result power;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 65; ++column)
      input.data[row][column] = std::polar(column >= 37 && column <= 53 ? 10. : 1., .87 * sequence + .03 * row);
    input.data[1][20] = {1.6, 0}; input.data[1][45] = {12, 0};
    maxima = engine.process(input, 19, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
    power = temporal.process(input, 19, sequence);
  }
  CfarDetector1D current(.05, 1, 6, 0, 0); const auto found = current.process(&input);
  const auto delays = found->get_delay();
  check(std::find(delays.begin(), delays.end(), 20.) == delays.end() &&
      power.banks[3].detectorPower[65 + 20] < power.banks[3].detectorPower[65 + 45],
    "Ratio fixture target is no longer below single-CPI threshold and raw-power top-1");
  Union::Config options; options.pfa = .05; options.training = 6;
  Union oracle(options); const auto expected = oracle.process(engine, maxima);
  options.maximumWork = 100000; Union guided(options);
  const auto actual = guided.process(engine, maxima);
  check(actual.available && !actual.complete, actual.reason.c_str());
  const auto candidate = std::find_if(actual.candidates.begin(), actual.candidates.end(), [](const auto& value) {
    return value.cell == 65 + 20 && value.fixed.depth == 8;
  });
  check(candidate != actual.candidates.end(), "Coherent maximum selector missed the below-single-CPI non-top-power target");
  const auto reference = std::find_if(expected.candidates.begin(), expected.candidates.end(), [](const auto& value) {
    return value.cell == 65 + 20 && value.fixed.depth == 8;
  });
  check(reference != expected.candidates.end() && reference->hypothesis == candidate->hypothesis &&
      reference->delay == candidate->delay && reference->doppler == candidate->doppler && reference->snr == candidate->snr,
    "Coherent maximum winner target differs from the complete dense oracle");
  std::cout << "coherent_max_selection below_single_cpi=1 below_raw_power_top1=1 dense_oracle_parity=1\n";
}
void completeFixedCellAudit() {
  const auto same = [](const Union::AuditProjection& a, const Union::AuditProjection& b) {
    return a.hypothesis == b.hypothesis && a.power == b.power && a.trainingSum == b.trainingSum &&
      a.trainingCells == b.trainingCells && a.threshold == b.threshold && a.ratio == b.ratio && a.accepted == b.accepted &&
      a.fixed.depth == b.fixed.depth && a.fixed.beam == b.fixed.beam && a.fixed.phase == b.fixed.phase &&
      a.fixed.motion.delay == b.fixed.motion.delay && a.fixed.motion.doppler == b.fixed.motion.doppler;
  };
  const auto sparseParity = [&](const Union::AuditResult& dense, const Union::AuditResult& sparse) {
    check(dense.available && sparse.available && dense.complete && sparse.complete &&
        dense.reason == sparse.reason && dense.declaredTrials == sparse.declaredTrials &&
        dense.readyTrials == sparse.readyTrials && dense.hypothesisPfa == sparse.hypothesisPfa &&
        dense.workBound == sparse.workBound && dense.byteBound == sparse.byteBound &&
        dense.cells.size() == sparse.cells.size(), "Sparse audit changed availability, budgets or full trial charge");
    for (size_t index = 0; index < dense.cells.size(); ++index) {
      const auto& a = dense.cells[index]; const auto& b = sparse.cells[index];
      check(a.cell == b.cell && a.depth == b.depth && a.examined == b.examined &&
          a.supported == b.supported && a.accepted == b.accepted &&
          a.window.epoch == b.window.epoch && a.window.newestSequence == b.window.newestSequence &&
          a.window.sequences == b.window.sequences && a.window.firstSamples == b.window.firstSamples &&
          a.window.endSamples == b.window.endSamples && same(a.maximumRatio, b.maximumRatio) &&
          same(a.maximumPower, b.maximumPower) && same(a.guidedWinner, b.guidedWinner) &&
          same(a.guidedMaximumRatio, b.guidedMaximumRatio),
        "Sparse audit changed native cell/lineage, ordered CFAR arithmetic or guided winners");
    }
  };
  for (bool refine : {false, true}) {
    auto policy = config(); policy.refineDopplerPhase = refine;
    policy.delayMotionBins = policy.dopplerMotionBins = 1;
    policy.sourceDomain = {true, 3, 1};
    Engine engine(policy), sparseEngine(policy); auto input = map(9, 33);
    Union::Config options; options.pfa = .05; options.training = 3; options.workers = 1;
    options.minimumDelay = 3; options.minimumAbsDopplerHz = 1;
    Union processor(options); std::array<Engine::Bank, 3> maxima, sparseMaxima;
    const std::vector<uint64_t> terminals{0, 33 + 3, 2 * 33 + 16, 4 * 33 + 16, 8 * 33 + 32};
    const auto emptyAudit = processor.auditCells(engine, maxima, terminals);
    check(!emptyAudit.available && !emptyAudit.complete && emptyAudit.cells.empty() &&
        emptyAudit.reason == "fixed_projection_geometry_exceeds_offline_capacity",
      "Audit masked an unavailable coherent owner with a zero-cell bounds failure");
    // Extra retained terminals prove that an audit subset uses each bank's
    // actual compact index, rather than the audit list index or native cell.
    const std::vector<uint64_t> retained{0, 1, 33 + 3, 2 * 33 + 16, 100, 4 * 33 + 16, 8 * 33 + 32};
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      for (uint32_t row = 0; row < 9; ++row) for (uint32_t column = 0; column < 33; ++column)
        input.data[row][column] = {std::sin(.17 * (sequence + row + column)),
          std::cos(.31 * (sequence + row * column))};
      maxima = engine.process(input, 17, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      sparseMaxima = sparseEngine.process(input, 17, sequence, sequence * 10, 100, nullptr,
        sequence * 10 + 10, nullptr, &retained);
      if (sequence == 2) {
        const auto warming = processor.auditCells(engine, maxima, terminals);
        check(warming.available && warming.complete && warming.cells.size() == terminals.size() &&
            warming.declaredTrials == (refine ? 252u : 27u) && warming.readyTrials == (refine ? 36u : 9u),
          "Audit warmup omitted a ready depth or discounted unready trials");
        sparseParity(warming, processor.auditCells(sparseEngine, sparseMaxima, terminals));
      }
    }
    const auto original = maxima[2].map->data;
    const auto audit = processor.auditCells(engine, maxima, terminals);
    check(audit.available && audit.complete && audit.cells.size() == 3 * terminals.size(), audit.reason.c_str());
    const auto sparseOriginal = sparseMaxima[2].map->data;
    sparseParity(audit, processor.auditCells(sparseEngine, sparseMaxima, terminals));
    std::vector<Union::AuditCell> expected = audit.cells;
    for (auto& cell : expected) {
      cell.examined = cell.supported = cell.accepted = 0;
      cell.maximumRatio = {}; cell.maximumPower = {};
    }
    CfarDetector1D detector(audit.hypothesisPfa, 1, 3, 3, 1);
    for (uint64_t id = 0; id < audit.readyTrials; ++id) {
      const auto hypothesis = engine.fixedHypothesisAt(id);
      const auto fixed = engine.fixedHypothesisMap(id);
      for (auto& cell : expected) {
        if (cell.depth != hypothesis.depth) continue;
        ++cell.examined;
        const uint32_t row = cell.cell / 33, column = cell.cell % 33;
        if (!fixed.valid[cell.cell] || fixed.map->delay[column] < 3 || std::abs(fixed.map->doppler[row]) < 1) continue;
        CfarDetector1D::Training training;
        for (int offset = -4; offset <= 4; ++offset) if (std::abs(offset) > 1) {
          const int source = int(column) + offset;
          if (source >= 0 && source < 33 && fixed.valid[row * 33 + source]) {
            training.sum += std::norm(fixed.map->data[row][source]); ++training.count;
          }
        }
        if (!training.count) continue;
        Union::AuditProjection value; value.hypothesis = id; value.fixed = hypothesis;
        value.power = std::norm(fixed.map->data[row][column]); value.trainingSum = training.sum;
        value.trainingCells = training.count; value.threshold = detector.matchedThreshold(training);
        value.ratio = value.threshold > 0 ? value.power / value.threshold : value.power > 0 ?
          std::numeric_limits<double>::max() : 0;
        value.accepted = value.power > value.threshold;
        ++cell.supported; cell.accepted += value.accepted;
        if (cell.maximumRatio.hypothesis == UINT64_MAX || value.ratio > cell.maximumRatio.ratio) cell.maximumRatio = value;
        if (cell.maximumPower.hypothesis == UINT64_MAX || value.power > cell.maximumPower.power) cell.maximumPower = value;
      }
    }
    for (size_t index = 0; index < expected.size(); ++index) {
      const auto& a = audit.cells[index]; const auto& e = expected[index];
      check(a.examined == e.examined && a.supported == e.supported && a.accepted == e.accepted &&
          same(a.maximumRatio, e.maximumRatio) && same(a.maximumPower, e.maximumPower),
        "Complete bounded audit differs from dense fixed-map ordered-training oracle");
      if (a.guidedWinner.hypothesis != UINT64_MAX)
        check(a.guidedMaximumRatio.ratio >= a.guidedWinner.ratio && a.maximumRatio.ratio >= a.guidedMaximumRatio.ratio,
          "Audit guide/phase/full-bank event containment differs");
    }
    options.workers = 4; Union parallel(options);
    const auto compared = parallel.auditCells(engine, maxima, terminals);
    check(compared.available && compared.cells.size() == audit.cells.size(), "Parallel complete audit refused");
    sparseParity(compared, parallel.auditCells(sparseEngine, sparseMaxima, terminals));
    for (size_t index = 0; index < audit.cells.size(); ++index) {
      const auto& a = audit.cells[index]; const auto& b = compared.cells[index];
      check(a.examined == b.examined && a.supported == b.supported && a.accepted == b.accepted &&
          same(a.maximumRatio, b.maximumRatio) && same(a.maximumPower, b.maximumPower) &&
          same(a.guidedWinner, b.guidedWinner) && same(a.guidedMaximumRatio, b.guidedMaximumRatio),
        "Parallel audit changed ordering, arithmetic or guide diagnostics");
    }
    check(maxima[2].map->data == original, "Read-only audit changed the radar product");
    check(sparseMaxima[2].map->data == sparseOriginal && sparseMaxima[2].terminalCells == retained,
      "Read-only sparse audit changed the radar product or terminal mapping");
    const auto sparseRefused = [&](const std::vector<uint64_t>& requested) {
      const auto bad = processor.auditCells(sparseEngine, sparseMaxima, requested);
      check(!bad.available && !bad.complete && bad.cells.empty() && bad.declaredTrials == audit.declaredTrials &&
          bad.hypothesisPfa == audit.hypothesisPfa, "Malformed sparse audit emitted evidence or discounted hypotheses");
    };
    sparseRefused({2}); // Native coordinate is valid but absent from compact maxima.
    sparseMaxima[0].terminalCells[1] = 0; sparseRefused(terminals); sparseMaxima[0].terminalCells = retained;
    std::swap(sparseMaxima[0].terminalCells[1], sparseMaxima[0].terminalCells[2]);
    sparseRefused(terminals); sparseMaxima[0].terminalCells = retained;
    sparseMaxima[0].terminalCells.back() = 297; sparseRefused(terminals); sparseMaxima[0].terminalCells = retained;
    sparseMaxima[0].phaseTrial.pop_back(); sparseRefused(terminals);
    sparseMaxima[0].phaseTrial.push_back(maxima[0].phaseTrial[retained.back()]);
    sparseMaxima[0].map->delay.push_back(0); sparseRefused(terminals); sparseMaxima[0].map->delay.clear();
    ++sparseMaxima[2].window.firstSamples[7]; sparseRefused(terminals); --sparseMaxima[2].window.firstSamples[7];
    rejects([&] { processor.auditCells(engine, maxima, {}); });
    rejects([&] { processor.auditCells(engine, maxima, {1, 1}); });
    rejects([&] { processor.auditCells(engine, maxima, {2, 1}); });
    rejects([&] { processor.auditCells(engine, maxima, {297}); });
    std::vector<uint64_t> tooMany(65); std::iota(tooMany.begin(), tooMany.end(), 0);
    rejects([&] { processor.auditCells(engine, maxima, tooMany); });
    options.maximumWork = 1; Union workRefusal(options);
    const auto refused = workRefusal.auditCells(engine, maxima, terminals);
    check(!refused.available && !refused.complete && refused.cells.empty() && refused.hypothesisPfa == audit.hypothesisPfa,
      "Audit work refusal emitted partial evidence or reduced trial charge");
    options.maximumWork = uint64_t(1) << 27; options.maximumBytes = 1; Union memoryRefusal(options);
    check(!memoryRefusal.auditCells(engine, maxima, terminals).available, "Audit ignored memory bound");
    blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
    check(!processor.auditCells(engine, maxima, terminals, &expired).available, "Audit ignored deadline");
    ++maxima[2].window.firstSamples[7];
    const auto stale = processor.auditCells(engine, maxima, terminals);
    check(!stale.available && !stale.complete && stale.cells.empty(), "Audit published mixed-aperture evidence");
  }
  std::cout << "complete_fixed_cell_audit dense_oracle_parity=1 sparse_dense_parity=1 serial_parallel_parity=1 no_product_mutation=1\n";
}
void curvatureSameCellAudit() {
  auto policy = config(); policy.refineDopplerPhase = false;
  Engine engine(policy); auto input = map(); std::array<Engine::Bank, 3> maxima;
  Union::Config options; options.pfa = .05; options.training = 6; options.workers = 1;
  Union processor(options); const std::vector<double> rates{0, -4, 4};
  const double pi = std::acos(-1.);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    for (auto& value : input.data[0]) value = {1, 0};
    const double tau = double(8 - sequence) * .1;
    input.data[0][32] = 2. * std::polar(1., pi * 4 * tau * tau);
    maxima = engine.process(input, 71, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
    if (sequence == 2) {
      const auto warming = processor.auditCells(engine, maxima, {32}, nullptr, rates);
      check(warming.available && warming.declaredTrials == 7 && warming.readyTrials == 1 &&
          warming.curvature.size() == 1 && warming.curvature[0].bestRate == 0,
        "Curvature warmup discounted unready rates or searched unidentifiable depth two");
    }
  }
  const auto original = maxima[2].map->data;
  const auto baseline = processor.auditCells(engine, maxima, {32});
  const auto zero = processor.auditCells(engine, maxima, {32}, nullptr, {0});
  const auto curved = processor.auditCells(engine, maxima, {32}, nullptr, rates);
  check(curved.available && curved.complete && curved.zeroRateDeclaredTrials == 3 &&
      curved.declaredTrials == 7 && curved.readyTrials == 7 && curved.evaluatedRateTrials == 7 &&
      curved.hypothesisPfa == .05 * .25 / 7 && curved.curvature.size() == 3,
    "Curvature audit lost full explicit rate charge");
  for (size_t bank = 0; bank < 3; ++bank) {
    const auto& before = baseline.cells[bank].maximumRatio;
    const auto& after = zero.cells[bank].maximumRatio;
    check(before.hypothesis == after.hypothesis && before.power == after.power &&
        before.trainingSum == after.trainingSum && before.threshold == after.threshold && before.ratio == after.ratio,
      "Explicit zero curvature changed canonical fixed projection or CFAR arithmetic");
  }
  const auto& paired = curved.curvature[2];
  check(paired.best.hypothesis == 2 && paired.zero.hypothesis == paired.best.hypothesis && paired.bestRate == 4 &&
      paired.best.power > paired.zero.power && paired.best.ratio > paired.zero.ratio &&
      paired.best.trainingCells == paired.zero.trainingCells && paired.best.trainingCells == 12,
    "Known quadratic phase did not improve a same-hypothesis matched projection");
  std::vector<uint64_t> expectedTraining;
  for (uint64_t at = 25; at <= 39; ++at) if (at < 31 || at > 33) expectedTraining.push_back(at);
  check(paired.trainingNativeCells == expectedTraining && std::abs(paired.apertureSeconds - .7) < 1e-15,
    "Curvature receipt changed native training coordinates or aperture");
  Complex raw{}, matchedTraining{};
  for (uint32_t age = 0; age < 8; ++age) {
    const double tau = age * .1;
    raw += std::polar(1., pi * 4 * tau * tau);
    matchedTraining += std::polar(1., -pi * 4 * tau * tau);
  }
  check(std::abs(paired.zero.power - .5 * std::norm(raw)) < 1e-11 &&
      std::abs(paired.best.power - 32.) < 1e-11 && std::abs(paired.zero.trainingSum - 96.) < 1e-11 &&
      std::abs(paired.best.trainingSum - 1.5 * std::norm(matchedTraining)) < 1e-11 &&
      std::abs(paired.zeroCoherence - std::norm(raw) / 64.) < 1e-13 &&
      std::abs(paired.bestCoherence - 1.) < 1e-13,
    "Curvature CUT, ordered training or coherence differs from independent complex-sum oracle");
  options.workers = 2; Union parallel(options);
  const auto compared = parallel.auditCells(engine, maxima, {32}, nullptr, rates);
  check(compared.available && compared.curvature[2].bestRate == paired.bestRate &&
      compared.curvature[2].best.ratio == paired.best.ratio &&
      compared.curvature[2].trainingNativeCells == paired.trainingNativeCells,
    "Curvature audit changed across worker counts");
  for (const auto& invalid : {std::vector<double>{1}, {0, 0}, {0, NAN}, {0, INFINITY},
       {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}})
    rejects([&] { processor.auditCells(engine, maxima, {32}, nullptr, invalid); });
  const auto excessive = processor.auditCells(engine, maxima, {32}, nullptr, {0, 8});
  check(!excessive.available && excessive.cells.empty() && excessive.curvature.empty() && excessive.declaredTrials == 5,
    "Out-of-capacity rate published partial curvature evidence or recycled its charge");
  options.maximumWork = baseline.workBound; Union workBound(options);
  check(!workBound.auditCells(engine, maxima, {32}, nullptr, rates).available,
    "Curvature audit did not charge additional projection work");
  blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
  check(!processor.auditCells(engine, maxima, {32}, &expired, rates).available,
    "Curvature audit ignored its deadline");
  check(maxima[2].map->data == original, "Curvature audit mutated the canonical radar product");
  std::cout << "curvature_same_cell_audit independent_complex_oracle=1 full_rate_charge=1 same_training=1 no_product_mutation=1\n";
}
}
int main(int argc, char** argv) try {
  if (argc > 1) {
    if (argc == 2 && std::string(argv[1]) == "--unseeded-discovery") { unseededDiscovery(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "--prepared-family-only") { preparedPhaseFamilyParity(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "--prepared-family-benchmark") { preparedPhaseFamilyParity(); preparedPhaseFamilyBenchmark(); return 0; }
    if (argc == 2 && std::string(argv[1]) == "--audit-only") {
      nonwinningBeamAndInterpolation(); nonwinningPhaseSelection(); completeFixedCellAudit(); curvatureSameCellAudit(); return 0;
    }
    check(argc == 2 && std::string(argv[1]) == "--native-workers=4", "Unknown fixed-union test mode");
    nativeSelectedGeometry(4); return 0;
  }
  preparedPhaseFamilyParity(); trainingContract(); correlatedClutterAndBounds(); phaseMotionAndGeometricSupport();
  nonwinningBeamAndInterpolation(); fallbackAndIdentity(); canonicalSpatialAllocation(); boundedPerformance();
  selectedProjectionParity(); nonwinningPhaseSelection(); acceptedNonpeakAndCompetition(); powerPriorityAndTrackerContinuity();
  unseededDiscovery(); accumulatedPowerSelection(); belowSingleCpiRatioSelection(); completeFixedCellAudit(); curvatureSameCellAudit(); nativeSelectedGeometry();
  std::cout << "PASS coherent fixed-hypothesis CFAR union CPU contract\n"; return 0;
} catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
