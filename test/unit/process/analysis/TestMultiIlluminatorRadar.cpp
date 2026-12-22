#include "process/analysis/MultiIlluminatorRadar.h"
#include "process/conditioning/FrontendPlan.h"
#include "process/pipeline/RawIqStages.h"
#include "process/analysis/MultiIlluminatorPipelineState.h"
#include "process/analysis/MultiIlluminatorStatus.h"
#include "process/analysis/StartupIq.h"
#include "process/conditioning/FmReferenceQualityFilter.h"
#include "process/detection/Centroid.h"
#include "process/detection/DopplerRidgeAdmission.h"
#include "process/detection/CoherentCfarScreening.h"
#include "process/utility/FftwThreads.h"
#include "process/utility/FixedExecutor.h"
#include "data/meta/Timing.h"
#include "capture/ProcessingTopology.h"
#include "capture/Recording.h"
#include "capture/RecordingAcquisitionJson.h"
#include "capture/Replay.h"
#include "data/IqData.h"
#include "process/ambiguity/GpuWidebandProcess.h"
#include "process/integration/DirectPathCoherentReplay.h"
#include "process/integration/DirectPathCoherentExperiment.h"
#include "process/integration/CoherentFamilySelector.h"
#include "process/analysis/NativeProductIdentity.h"
#include "process/ambiguity/ResidentLaneBudget.h"
#include "process/ambiguity/GpuDeviceSelection.h"
#include "process/ambiguity/GpuLaneLease.h"
#include "process/spectrum/SpectrumAnalyser.h"

#include <catch2/catch_test_macros.hpp>
#include "process/ambiguity/GpuWorkerLifetime.h"
#include <catch2/catch_message.hpp>
#include <catch2/catch_approx.hpp>
#include <rapidjson/document.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <utility>
#include <vector>
#include <thread>
#include <tuple>
#include <type_traits>

TEST_CASE("Product tracker replacement preserves offline birth receipts and inference", "[replay-birth-receipts]")
{
  using namespace blah2::pipeline;
  ProductConfig config;
  config.maximumAcceleration = 0;
  const RadarPlan plan(config);
  ProductStages observed(plan, true), quiet(plan, true);
  observed.tracker.setReplayBirthReceipts(true);

  // The native receipt uses C stderr. Restore it even if tracker processing throws.
  const auto capture = [](const auto& run) {
    struct CloseFile { void operator()(std::FILE* file) const noexcept { std::fclose(file); } };
    std::unique_ptr<std::FILE, CloseFile> output(std::tmpfile());
    REQUIRE(output);
    std::fflush(stderr);
    const int saved = dup(STDERR_FILENO);
    REQUIRE(saved >= 0);
    struct Restore {
      int descriptor;
      ~Restore() { std::fflush(stderr); dup2(descriptor, STDERR_FILENO); close(descriptor); }
    } restore{saved};
    REQUIRE(dup2(fileno(output.get()), STDERR_FILENO) >= 0);
    run();
    std::fflush(stderr);
    std::rewind(output.get());
    std::string text;
    char buffer[256];
    while (std::fgets(buffer, sizeof(buffer), output.get())) text += buffer;
    return text;
  };
  for (const bool startup : {true, false}) {
    for (auto* stages : {&observed, &quiet}) {
      if (startup) stages->reset("startup_qualification_complete");
      else stages->resetTracker();
    }
    auto first = Detection(100, 100, 10);
    auto second = first;
    std::unique_ptr<Track> control, actual;
    const auto quietText = capture([&] { control = quiet.tracker.process(&first, 1000); });
    const auto observedText = capture([&] { actual = observed.tracker.process(&second, 1000); });
    REQUIRE(quietText.find("VW_REPLAY_BIRTH ") == std::string::npos);
    REQUIRE(observed.tracker.frame_diagnostics().initiated == 1);
    const auto state = observed.tracker.qualificationState();
    REQUIRE(state.size() == 1);
    char row[256];
    const int length = std::snprintf(row, sizeof(row),
      "VW_REPLAY_BIRTH owner=%p id=%s index=0 epoch=0 seq=0 bank=-1 depth=0\n",
      static_cast<void*>(&observed.tracker), state.front().id.c_str());
    REQUIRE(length > 0);
    REQUIRE(size_t(length) < sizeof(row));
    REQUIRE(observedText == row);
    REQUIRE(control->get_n() == 1);
    REQUIRE(actual->get_n() == 1);
    REQUIRE(control->primary_sha256() == actual->primary_sha256());
    REQUIRE(control->to_json(1000) == actual->to_json(1000));
    for (const auto& field : trackerDiagnosticFields)
      REQUIRE((quiet.tracker.frame_diagnostics().*field.member) ==
              (observed.tracker.frame_diagnostics().*field.member));
  }
}

TEST_CASE("Coherent screening retains canonical CFAR decisions and the full trial ledger", "[coherent-screening]")
{
  using Screen = blah2::detection::CoherentCfarScreening;
  using Engine = blah2::integration::CoherentPathEvidence;
  using Power = blah2::integration::TemporalEvidence;
  constexpr uint32_t rows = 9, columns = 81;
  Engine::Config config; config.delayMotionBins = config.dopplerMotionBins = 1;
  config.minimumCoherence = 0; config.refineDopplerPhase = true;
  Engine engine(config); Power power({8, 1, 1});
  std::mt19937_64 random(0x248cfau); std::normal_distribution<double> noise(0, .7);
  std::array<Engine::Bank, 3> banks; Power::Result means;
  for (uint32_t sequence = 1; sequence <= 8; ++sequence) {
    Map<std::complex<double>> input(rows, columns);
    for (uint32_t column = 0; column < columns; ++column) input.delay.push_back(int(column));
    for (uint32_t row = 0; row < rows; ++row) {
      input.doppler.push_back((int(row) - 4) * 2.);
      for (auto& value : input.data[row]) value = {noise(random), noise(random)};
    }
    // A full coherent moving path and an isolated high-power interference CPI.
    input.data[3][24 + sequence] += std::polar(12., -4 * std::acos(-1.) * sequence * .1);
    if (sequence == 8) input.data[6][53] += 25.;
    means = power.process(input, 12, sequence);
    banks = engine.process(input, 12, sequence, sequence * 10, 100);
  }
  Screen::Contract contract; contract.familyPfa = .01;
  contract.guard = 2; contract.training = 6;
  contract.minimumDelay = 4; contract.minimumAbsDopplerHz = 1;
  contract.declaredCoherentTrials = 9 * (4 + 8 + 16);
  uint64_t totalScreened = 0, totalDetected = 0;
  for (size_t index = 0; index < banks.size(); ++index) {
    auto& bank = banks[index]; const auto& mean = means.banks[index + 1];
    REQUIRE(bank.ready); REQUIRE(mean.ready);
    std::vector<Screen::PowerBounds> bounds(rows * columns);
    for (uint64_t cell = 0; cell < bounds.size(); ++cell) {
      // This fixture has identical unwhitened integer paths and no beam gate.
      // Its explicit numerical allowance is checked against every actual
      // detector power below; it is not a backend-wide qualification claim.
      const double average = mean.detectorPower[cell];
      bounds[cell] = Screen::fullPhasePowerBounds(bank.depth, bank.phaseTrials, 0,
        {average, average}, 1e-10 * std::max(1., average));
      const auto value = bank.map->data[cell / columns][cell % columns];
      const double detectorPower = std::abs(value * value);
      REQUIRE(detectorPower >= bounds[cell].lower);
      REQUIRE(detectorPower <= bounds[cell].upper);
    }
    const auto plan = Screen::plan(bank.map->delay, bank.map->doppler, bounds, bank.valid, contract);
    REQUIRE(plan.declaredCoherentTrials == contract.declaredCoherentTrials);
    CfarDetector1D detector(contract.effectivePfa(), int8_t(contract.guard), int8_t(contract.training),
      contract.minimumDelay, contract.minimumAbsDopplerHz);
    CfarDetector1D::Trials fullTrials;
    const auto full = detector.process(bank.map.get(), bank.valid, nullptr, nullptr,
      std::numeric_limits<std::size_t>::max(), nullptr, &fullTrials);
    REQUIRE(plan.eligibleCuts == fullTrials.evaluated);
    totalDetected += fullTrials.accepted; totalScreened += plan.screenedCuts;
    auto sparse = *bank.map;
    for (uint64_t cell = 0; cell < bounds.size(); ++cell)
      if (!plan.requiredCells[cell]) sparse.data[cell / columns][cell % columns] = {};
    // Preserve the dense metric explicitly: recomputing it on sparse cells is
    // not authorized by this planner and would silently change track SNR.
    REQUIRE(sparse.noisePower == bank.map->noisePower);
    const auto supported = detector.process(&sparse, plan.requiredCells);
    std::vector<double> delay, doppler, snr;
    for (size_t candidate = 0; candidate < supported->get_nDetections(); ++candidate) {
      const auto row = std::find(sparse.doppler.begin(), sparse.doppler.end(), supported->get_doppler()[candidate]);
      const auto column = std::find(sparse.delay.begin(), sparse.delay.end(), supported->get_delay()[candidate]);
      REQUIRE(row != sparse.doppler.end()); REQUIRE(column != sparse.delay.end());
      const auto cell = uint64_t(row - sparse.doppler.begin()) * columns + (column - sparse.delay.begin());
      if (!plan.possibleCuts[cell]) continue;
      delay.push_back(supported->get_delay()[candidate]);
      doppler.push_back(supported->get_doppler()[candidate]); snr.push_back(supported->get_snr()[candidate]);
    }
    REQUIRE(delay == full->get_delay()); REQUIRE(doppler == full->get_doppler()); REQUIRE(snr == full->get_snr());
    if (plan.activeCells.size() < bounds.size()) {
      sparse.set_metrics();
      REQUIRE(sparse.noisePower != bank.map->noisePower);
    }
  }
  REQUIRE(totalDetected > 0); REQUIRE(totalScreened > 0);
}

TEST_CASE("Coherent screening keeps boundary training interpolation and strict thresholds", "[coherent-screening]")
{
  using Screen = blah2::detection::CoherentCfarScreening;
  const std::deque<int> delay{0, 1, 2, 3, 4, 5, 6, 7, 8};
  const std::deque<double> doppler{-2, 0, 2};
  std::vector<Screen::PowerBounds> bounds(27, {1, 1}); std::vector<uint8_t> valid(27, 1);
  Screen::Contract contract; contract.familyPfa = .01; contract.guard = 1; contract.training = 2;
  contract.minimumDelay = 2; contract.minimumAbsDopplerHz = 1; contract.declaredCoherentTrials = 28;
  valid[0] = 0; // Missing support changes nCells and alpha, not only the sum.
  const double pfa = contract.effectivePfa();
  // Only cells 4 and 5 train this CUT: alpha = 2 * (sqrt(5600) - 1).
  const double threshold = 2 * (std::pow(pfa, -.5) - 1);
  REQUIRE(threshold > 100);
  bounds[2] = {100, 100};
  REQUIRE(Screen::plan(delay, doppler, bounds, valid, contract).possibleCuts[2] == 0);
  bounds[2] = {threshold, std::nextafter(threshold, std::numeric_limits<double>::infinity())};
  const auto plan = Screen::plan(delay, doppler, bounds, valid, contract);
  REQUIRE(plan.possibleCuts[2] == 1);
  REQUIRE(plan.requiredCells[0] == 0);
  REQUIRE(plan.requiredCells[1] == 1); // Guard/interpolation neighbor below CUT minimum.
  REQUIRE(plan.requiredCells[3] == 1);
  REQUIRE(plan.requiredCells[4] == 1); REQUIRE(plan.requiredCells[5] == 1);
  REQUIRE(plan.requiredCells[11] == 1); // Interpolation row below Doppler minimum.
  bounds[2] = {threshold, threshold};
  const auto equal = Screen::plan(delay, doppler, bounds, valid, contract);
  REQUIRE(equal.possibleCuts[2] == 0); // CFAR uses strict >, so equality cannot detect.
  bounds[2] = {threshold, std::nextafter(threshold, std::numeric_limits<double>::infinity())};
  REQUIRE(Screen::plan(delay, doppler, bounds, valid, contract).possibleCuts[2] == 1);
  for (auto& interval : bounds) interval.lower = 0;
  const auto unknown = Screen::plan(delay, doppler, bounds, valid, contract);
  REQUIRE(unknown.screenedCuts == 0); // No assumed noise floor.
  REQUIRE_THROWS(Screen::plan(delay, doppler, bounds, {}, contract));
  contract.declaredCoherentTrials = 0;
  REQUIRE_THROWS(Screen::plan(delay, doppler, bounds, valid, contract));
  REQUIRE_THROWS(Screen::fullPhasePowerBounds(8, 1, 0, {1, 1}, 0));
  REQUIRE_THROWS(Screen::fullPhasePowerBounds(8, 16, .1, {1, 1}, 0));
}

TEST_CASE("Coherent screening bounds dense 601 by 1261 support without reducing declared trials", "[coherent-screening]")
{
  using Screen = blah2::detection::CoherentCfarScreening;
  constexpr uint32_t rows = 601, columns = 1261;
  std::deque<int> delay; std::deque<double> doppler;
  for (uint32_t column = 0; column < columns; ++column) delay.push_back(int(column));
  for (uint32_t row = 0; row < rows; ++row) doppler.push_back(int(row) - 300.);
  std::vector<Screen::PowerBounds> bounds(uint64_t(rows) * columns, {1, 8});
  std::vector<uint8_t> valid(bounds.size(), 1);
  Screen::Contract contract; contract.declaredCoherentTrials = 45 * (4 + 8 + 16);
  contract.guard = 4; contract.training = 16;
  for (uint32_t row = 30; row < rows; row += 60) bounds[uint64_t(row) * columns + 630] = {20, 160};
  const auto plan = Screen::plan(delay, doppler, bounds, valid, contract);
  REQUIRE(plan.declaredCoherentTrials == 1260);
  REQUIRE(plan.eligibleCuts == uint64_t(rows) * columns);
  REQUIRE(plan.eligibleCuts - plan.screenedCuts == 10);
  REQUIRE(plan.activeCells.size() == 10 * (1 + 32 + 4));
  REQUIRE(plan.activeCells.size() * 1000 < bounds.size());
  // A noise-only certified interval fixture can avoid every reduction; the
  // empty vector must never be passed as the backend's dense sentinel.
  std::fill(bounds.begin(), bounds.end(), Screen::PowerBounds{1, 8});
  const auto empty = Screen::plan(delay, doppler, bounds, valid, contract);
  REQUIRE(empty.activeCells.empty()); REQUIRE(empty.screenedCuts == empty.eligibleCuts);
  REQUIRE(empty.declaredCoherentTrials == plan.declaredCoherentTrials);
}

namespace
{
constexpr double pi = 3.141592653589793238462643383279502884;

blah2::multi_illuminator::RadarConfig smallLaneConfig() {
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.pfa = .001; config.guardCells = 1; config.trainingCells = 4;
  config.minimumDelay = 3; config.minimumDopplerHz = 5;
  config.centroidRadius = 2; config.laneWorkers = 1;
  config.reference.analysisSamples = 256;
  config.trackerM = 1; config.trackerN = 1; config.trackerDelete = 2;
  return config;
}

blah2::temporal_gpu::Config temporalBudgetConfig(uint32_t rows,uint32_t columns,uint32_t depth) {
  blah2::temporal_gpu::Config config;
  config.sampleRate=3072000;config.device="budget-fixture";
  config.delayAxis.resize(columns);config.dopplerAxis.resize(rows);
  for(uint32_t i=0;i<columns;++i)config.delayAxis[i]=int32_t(i);
  for(uint32_t i=0;i<rows;++i)config.dopplerAxis[i]=double(i);
  config.detector.enabled=true;config.detector.pfa=.001;config.detector.train=16;
  config.detector.centroidDopplerResolution=1;config.detector.integrationCpis=depth;
  return config;
}

TEST_CASE("Ridge birth and temporal beam admission reject unavailable products")
{
  using blah2::detection::validateDopplerRidgeAdmission;
  using blah2::detection::validateTemporalRouteAdmission;
  for (const bool resident : {false, true}) {
    REQUIRE_NOTHROW(validateDopplerRidgeAdmission(resident, false));
    if (resident)
      REQUIRE_THROWS_AS(validateDopplerRidgeAdmission(resident, true), std::invalid_argument);
    else REQUIRE_NOTHROW(validateDopplerRidgeAdmission(resident, true));
    for (const bool active : {false, true}) for (const bool tracking : {false, true}) {
      if (resident && active && tracking)
        REQUIRE_NOTHROW(validateTemporalRouteAdmission(resident, true, active, tracking));
      else
        REQUIRE_THROWS_AS(validateTemporalRouteAdmission(resident, true, active, tracking), std::invalid_argument);
    }
  }
}

TEST_CASE("temporal preflight budgets use complete native lane geometry")
{
  using blah2::detection::temporalIntegrationBudget;
  for (const bool fractional : {false, true}) {
    const auto motion = [&](uint32_t delay, uint32_t doppler) {
      return track_before_detect::encodeMotionBins(delay, doppler, fractional);
    };
    const auto narrow = temporalIntegrationBudget(601, 1261, 8, motion(1, 1));
    REQUIRE(narrow.workingBytes == 230389744);
    REQUIRE(narrow.pathSamples == 95490486);
    REQUIRE(temporalIntegrationBudget(601, 1261, 8, motion(2, 2)).pathSamples == 265251350);
    REQUIRE(temporalIntegrationBudget(601, 1261, 8, motion(2, 4)).pathSamples == 477452430);
    REQUIRE(temporalIntegrationBudget(601, 1261, 4, motion(2, 4)).pathSamples == 204622470);
    REQUIRE(temporalIntegrationBudget(601, 511, 8, motion(2, 4)).pathSamples == 193479930);
    REQUIRE(temporalIntegrationBudget(601, 511, 8, motion(2, 16)).pathSamples == 709426410);
    const auto wide = temporalIntegrationBudget(1201, 1261, 8, motion(1, 2));
    REQUIRE(wide.workingBytes == uint64_t(1201) * 1261 * 304);
    REQUIRE(wide.pathSamples == uint64_t(1201) * 1261 * 3 * 5 * 14);
    REQUIRE(temporalIntegrationBudget(2401, 1261, 8, motion(1, 2)).workingBytes ==
      uint64_t(2401) * 1261 * 304);
  }
  REQUIRE_THROWS_AS(temporalIntegrationBudget(0, 1, 8, 0), std::invalid_argument);
  REQUIRE_THROWS_AS(temporalIntegrationBudget(65536, 65536, 2, 0), std::invalid_argument);
  REQUIRE(temporalIntegrationBudget(1024, 1025, 2, 0).workingBytes == uint64_t(1024) * 1025 * 224);
  REQUIRE_NOTHROW(temporalIntegrationBudget(1, 883012, 8, 0));
}

TEST_CASE("immutable radar plans preserve physical intent across backends and temporal depths")
{
  using namespace blah2::pipeline;
  static_assert(!std::is_copy_assignable_v<RadarPlan>);
  static_assert(std::is_same_v<decltype(std::declval<RadarPlan>().products()), const ProductConfig&>);
  constexpr uint32_t rate = 20000, samples = 2000;
  auto shape = makeAmbiguity(-1, 10, -200, 200, rate, samples, true);
  std::map<uint32_t, std::string> identities;
  for (uint32_t depth : {1u, 2u, 4u, 8u}) for (const char* backend : {"cpu", "gpu", "gpu-resident", "auto"}) {
    RadarConfig intent;
    intent.accelerationMode = backend;
    intent.delayReferenceRateHz = 160000;
    intent.guardCells = 8; intent.trainingCells = 16;
    intent.minimumDelay = 8; intent.centroidRadius = 16;
    intent.centroidDopplerRadius = 7;
    intent.trackerN = 17; intent.trackerDelete = 10;
    intent.trackerNormalizedInnovationGate = false;
    intent.trackerRecovery = {true, 60, 12};
    intent.advanced.detectorIntegrationCpis = depth;
    intent.advanced.trackBeforeDetect = depth > 2;
    intent.advanced.detectorIntegrationMotionBins = depth > 2 ?
      track_before_detect::encodeMotionBins(1, 2, true) : depth == 2 ? 1 : 0;
    const auto lane = scaleRadarConfigForLane(intent, rate);
    const auto plan = resolveRadarPlan(lane, *shape, rate, 100000000, samples);
    auto replayLane = lane; replayLane.offlineReplay = true;
    REQUIRE(resolveRadarPlan(replayLane, *shape, rate, 100000000, samples).identity() == plan.identity());
    if (identities.count(depth)) REQUIRE(plan.identity() == identities.at(depth));
    else identities.emplace(depth, plan.identity());
    REQUIRE(ProductStages(plan).planIdentity() == plan.identity());
    const auto detector = plan.residentDetector();
    const auto tracker = plan.residentTracker(128);
    const auto& host = plan.products();
    REQUIRE(detector.guard == host.guard); REQUIRE(host.guard == 1);
    REQUIRE(detector.train == host.train); REQUIRE(host.train == 2);
    REQUIRE(detector.minDelay == host.minimumDelay); REQUIRE(host.minimumDelay == 1);
    REQUIRE(detector.centroidDelay == host.centroidDelay); REQUIRE(host.centroidDelay == 2);
    REQUIRE(detector.centroidDoppler == 7);
    REQUIRE(detector.pfa == intent.pfa);
    REQUIRE(detector.integrationCpis == depth);
    REQUIRE(detector.integrationMotionBins == intent.advanced.detectorIntegrationMotionBins);
    REQUIRE(tracker.m == host.trackerM); REQUIRE(tracker.n == host.trackerN);
    REQUIRE(tracker.nDelete == host.trackerDelete);
    REQUIRE(tracker.minInitiationSnrDb == host.minimumSnr);
    REQUIRE(tracker.rangeRes == 299792458.0 / rate);
    REQUIRE(tracker.lambda == 299792458.0 / 100000000);
    REQUIRE(tracker.cpi == shape->get_cpi());
    REQUIRE(host.localDftPhaseOriginTwiceSamples ==
      uint64_t(shape->get_n_doppler_bins() - 1) * shape->get_n_corr());
    REQUIRE_FALSE(tracker.normalizedInnovationGate);
    REQUIRE(tracker.stationaryPersistenceCpis == 60);
    REQUIRE(tracker.stationaryMaxDopplerHz == 12);
    intent.pfa = .1;
    REQUIRE(plan.products().pfa == 1e-5);
  }
}

TEST_CASE("canonical resident spectrum bandwidth and shape share one resolver")
{
  using namespace blah2::pipeline;
  constexpr uint32_t samples = 2000, rate = 20000;
  const auto narrow = resolveReferenceSpectrumBandwidth(2000.0, rate);
  REQUIRE(narrow == 2000.0);
  REQUIRE(resolveReferenceSpectrumBins(samples, rate, narrow) == 10);
  const auto full = resolveReferenceSpectrumBandwidth(std::nullopt, rate);
  REQUIRE(full == rate);
  REQUIRE(resolveReferenceSpectrumBins(samples, rate, full) == 1);
}

TEST_CASE("capture and canonical lanes share exact rounded CPI geometry")
{
  using blah2::pipeline::resolveCpiSamples;
  REQUIRE(resolveCpiSamples(2400000, 0.41) == 984000);
  REQUIRE(resolveCpiSamples(20000, 0.57) == 11400);
  REQUIRE(resolveCpiSamples(20000, 0.5) == 10000);
  REQUIRE_THROWS_AS(resolveCpiSamples(0, 0.5), std::invalid_argument);
  REQUIRE_THROWS_AS(resolveCpiSamples(20000, 0.0), std::invalid_argument);
}

TEST_CASE("resolved radar identity changes for every owned policy field")
{
  using namespace blah2::pipeline;
  ProductConfig original;
  // Disable tracking so independent stage/depth mutations remain admissible.
  original.stages.tracking = false;
  const auto identity = RadarPlan(original).identity();
#define MUTATE_FIELD(field, value) { auto changed = original; changed.field = value; \
  INFO(#field); REQUIRE(RadarPlan(changed).identity() != identity); }
  MUTATE_FIELD(stages.clutter, false); MUTATE_FIELD(stages.detection, false);
  MUTATE_FIELD(stages.tracking, true); MUTATE_FIELD(pfa, .01);
  MUTATE_FIELD(guard, 3); MUTATE_FIELD(train, 7); MUTATE_FIELD(minimumDelay, 2);
  MUTATE_FIELD(minimumDoppler, 16); MUTATE_FIELD(cpiSeconds, .25);
  MUTATE_FIELD(centroidDelay, 7); MUTATE_FIELD(centroidDoppler, 7);
  MUTATE_FIELD(integrationCpis, 2); MUTATE_FIELD(integrationMotion, 1);
  MUTATE_FIELD(beamCount, 12); MUTATE_FIELD(beamTolerance, 1); MUTATE_FIELD(fineBeamFactor, 4);
  MUTATE_FIELD(delayDriftPerHz, .01); MUTATE_FIELD(trackerM, 2); MUTATE_FIELD(trackerN, 7);
  MUTATE_FIELD(trackerDelete, 11); MUTATE_FIELD(maximumAcceleration, 11);
  MUTATE_FIELD(rangeResolution, 2); MUTATE_FIELD(wavelength, 2); MUTATE_FIELD(minimumSnr, 6);
  MUTATE_FIELD(adaptiveGate, false); MUTATE_FIELD(normalizedInnovation, false);
  MUTATE_FIELD(ridgeBirth.enabled, true); MUTATE_FIELD(ridgeBirth.persistenceCpis, 13);
  MUTATE_FIELD(ridgeBirth.toleranceHz, 4); MUTATE_FIELD(ridgeBirth.minimumDelaySeparationKm, .5);
  MUTATE_FIELD(recovery.stationaryClutter, true); MUTATE_FIELD(recovery.persistenceCpis, 61);
  MUTATE_FIELD(recovery.maximumDopplerHz, 1); MUTATE_FIELD(recovery.maximumStationaryCells, 65537);
#undef MUTATE_FIELD
  rapidjson::Document parsed; parsed.Parse(identity.c_str());
  REQUIRE_FALSE(parsed.HasParseError());
  REQUIRE(parsed.MemberCount() == 42); // schema, fixed policies and every configured field.
  REQUIRE(std::string(parsed["tracker_policy"].GetString())==tracker_policy::identity);
  REQUIRE(std::string(parsed["coherent_supported_motion_guide_policy"].GetString()) ==
    blah2::integration::CoherentPathEvidence::supportedGuidePolicy);
}

TEST_CASE("T06 resident stationary capacity refuses unsupported limits without retuning host intent")
{
  using namespace blah2::pipeline;
  for(uint32_t capacity:{1u,65535u,65536u,65537u}) {
    ProductConfig config;config.recovery.stationaryClutter=true;config.recovery.maximumStationaryCells=capacity;
    const RadarPlan plan(config);
    REQUIRE(plan.products().recovery.maximumStationaryCells==capacity);
    REQUIRE_NOTHROW(ProductStages(plan));
    if(capacity==tracker_policy::residentStationaryCapacity)REQUIRE_NOTHROW(plan.residentTracker(128));
    else REQUIRE_THROWS_AS(plan.residentTracker(128),std::invalid_argument);
    config.stages.tracking=false;
    REQUIRE_NOTHROW(RadarPlan(config).residentTracker(128));
  }
}

TEST_CASE("radar plan preserves zero centroid radius and refuses invalid stage intent")
{
  blah2::pipeline::ProductConfig intent;
  intent.centroidDelay = intent.centroidDoppler = 0;
  const auto detector = blah2::pipeline::RadarPlan(intent).residentDetector();
  REQUIRE(detector.centroidDelay == 0);
  REQUIRE(detector.centroidDoppler == 0);
  intent.stages.detection = false;
  REQUIRE_THROWS_AS(blah2::pipeline::RadarPlan(intent), std::invalid_argument);
  intent.stages.tracking = false;
  const auto disabled = blah2::pipeline::RadarPlan(intent);
  REQUIRE_FALSE(disabled.residentDetector().enabled);
  REQUIRE_FALSE(disabled.residentTracker(128).enabled);
  REQUIRE(blah2::pipeline::RadarPlan::detectorPfa(1e-5, 1, 1, 0) == 1e-5);
  REQUIRE(blah2::pipeline::RadarPlan::detectorPfa(1e-5, 12, 2, 1) == 1e-5 / 108);
  for (uint32_t depth : {4u, 8u})
    REQUIRE(blah2::pipeline::RadarPlan::detectorPfa(1e-5, 12, depth, 1) == 1e-5 / 12);
  auto shape = blah2::pipeline::makeAmbiguity(-1, 10, -200, 200, 20000, 2000, true);
  blah2::pipeline::RadarConfig spatial;
  spatial.trackerBeamTolerance = 1;
  spatial.coherentFusion = CoherentBeamBank::Config{};
  REQUIRE_THROWS_AS(blah2::pipeline::resolveRadarPlan(
    spatial, *shape, 20000, 100000000, 2000), std::invalid_argument);
  const auto qualified = blah2::pipeline::resolveRadarPlan(
    spatial, *shape, 20000, 100000000, 2000, true);
  REQUIRE(qualified.products().beamTolerance == 1);
  REQUIRE(qualified.residentDetector().integrationBeamTolerance == 1);
}

TEST_CASE("radar plan binds deep current preference to exact configured birth threshold")
{
  using namespace blah2::pipeline;
  for(uint32_t depth:{4u,8u})for(double minimum:{5.0,9.0,9.1}) {
    ProductConfig config;config.integrationCpis=depth;config.trackerM=2;
    config.trackerN=depth+1;config.trackerDelete=20;config.minimumSnr=minimum;
    const RadarPlan plan(config);
    REQUIRE(plan.residentDetector().currentCpiPreferenceSnr==std::max(7.0,minimum));
    REQUIRE(plan.residentTracker(128).minInitiationSnrDb==minimum);
    config.stages.tracking=false;const RadarPlan disabled(config);
    REQUIRE(disabled.residentDetector().currentCpiPreferenceSnr==0);
    REQUIRE(disabled.identity()!=plan.identity());
  }
}

TEST_CASE("lane delay geometry preserves physical units across sample rates")
{
  blah2::multi_illuminator::RadarConfig config;
  config.delayReferenceRateHz = 2400000;
  config.delayMin = -10;
  config.delayMax = 400;
  config.clutterDelayMin = -10;
  config.clutterDelayMax = 401;
  config.clutterFollowsAmbiguity = true;
  config.minimumDelay = 5;
  config.guardCells = 2;
  config.trainingCells = 6;
  config.centroidRadius = 6;

  const auto fm = blah2::multi_illuminator::scaleRadarConfigForLane(
    config, 300000);
  REQUIRE(fm.delayMin == -2);
  REQUIRE(fm.delayMax == 50);
  REQUIRE(fm.clutterDelayMin == -2);
  REQUIRE(fm.clutterDelayMax == 51);
  REQUIRE(fm.minimumDelay == 1);
  REQUIRE(fm.guardCells == 1);
  REQUIRE(fm.trainingCells == 1);
  REQUIRE(fm.centroidRadius == 1);
  REQUIRE(fm.centroidDopplerRadius == 6);

  const auto atsc = blah2::multi_illuminator::scaleRadarConfigForLane(
    config, 6144000);
  REQUIRE(atsc.delayMin == -26);
  REQUIRE(atsc.delayMax == 1024);
  REQUIRE(atsc.clutterDelayMin == -26);
  REQUIRE(atsc.clutterDelayMax == 1025);
  REQUIRE(atsc.minimumDelay == 13);
  REQUIRE(atsc.guardCells == 6);
  REQUIRE(atsc.trainingCells == 16);
  REQUIRE(atsc.centroidRadius == 16);
  REQUIRE(atsc.centroidDopplerRadius == 6);

  auto longRange = config;
  longRange.delayReferenceRateHz = 2000000;
  longRange.minimumDelay = 80;
  const auto projectedThreshold =
    blah2::multi_illuminator::scaleRadarConfigForLane(longRange, 6144000);
  REQUIRE(projectedThreshold.minimumDelay == 246);
}

TEST_CASE("centroid Doppler support is invariant to delay-rate projection")
{
  blah2::multi_illuminator::RadarConfig config;
  config.delayReferenceRateHz = 2400000;
  config.cpiSeconds = .5;
  for (const uint32_t rate : {300000u, 2400000u, 6144000u}) {
    const auto lane = blah2::multi_illuminator::scaleRadarConfigForLane(config, rate);
    REQUIRE(lane.centroidDopplerRadius == 6);
    REQUIRE(double(lane.centroidRadius) / rate >= 6.0 / 2400000);
    REQUIRE(double(lane.centroidRadius) / rate - 6.0 / 2400000 < 1.0 / rate);
    Centroid centroid(lane.centroidRadius, *lane.centroidDopplerRadius,
      1.0 / lane.cpiSeconds);
    Detection detections({100, 100, 100}, {0, 10, 13}, {20, 10, 10});
    const auto result = centroid.process(&detections);
    REQUIRE(result->get_doppler() == std::vector<double>{0, 13});
  }
  config.centroidDopplerRadius = 3;
  REQUIRE(blah2::multi_illuminator::scaleRadarConfigForLane(config, 300000)
    .centroidDopplerRadius == 3);
}

TEST_CASE("nondivisible CAF uses actual Doppler spacing without changing input cadence")
{
  constexpr uint32_t samples = 2003, rate = 20000;
  Ambiguity ambiguity(-2, 20, -100, 100, rate, samples, true);
  const double effective = double(ambiguity.get_n_corr()) *
    ambiguity.get_n_doppler_bins() / rate;
  REQUIRE(ambiguity.get_cpi() == effective);
  REQUIRE(effective < double(samples) / rate);
  const double actualSpacing = ambiguity.result()->doppler[1] - ambiguity.result()->doppler[0];
  REQUIRE(std::abs(actualSpacing - 1.0 / effective) < 1e-10);
  // Just inside the actual one-bin interval, but outside the nominal interval.
  const double candidate = (actualSpacing + double(rate) / samples) / 2;
  Detection detections({10, 10}, {0, candidate}, {20, 10});
  Centroid correct(1, 1, 1.0 / effective);
  Centroid nominal(1, 1, double(rate) / samples);
  REQUIRE(correct.process(&detections)->get_nDetections() == 1);
  REQUIRE(nominal.process(&detections)->get_nDetections() == 2);
}

blah2::channelizer::IlluminatorOutput signal(const std::string& id,
  uint64_t frequency, uint32_t rate, uint32_t decimation,
  std::size_t channels, std::size_t samples, uint32_t delay, double doppler,
  uint32_t seed)
{
  std::mt19937 generator(seed);
  std::normal_distribution<double> random;
  std::vector<std::complex<double>> direct(samples);
  for (auto& value : direct) value = {random(generator), random(generator)};
  blah2::channelizer::IlluminatorOutput result;
  result.id = id;
  result.frequencyHz = frequency;
  result.samples.channels.assign(channels,
    std::vector<std::complex<float>>(samples));
  result.samples.firstInputSample = 0;
  result.samples.hasFirstInputSample = true;
  result.samples.inputSamplesPerOutput = decimation;
  for (std::size_t channel = 0; channel < channels; ++channel)
    for (std::size_t sample = 0; sample < samples; ++sample)
    {
      const auto main = direct[sample] * std::polar(1.0, .19 * channel);
      std::complex<double> echo{};
      if (sample >= delay)
        echo = .55 * direct[sample - delay] *
          std::polar(1.0, .83 * channel + 2 * pi * doppler * sample / rate);
      result.samples.channels[channel][sample] =
        std::complex<float>(main + echo +
          std::complex<double>(random(generator), random(generator)) * .005);
    }
  return result;
}

TEST_CASE("ATSC pilot-aided lanes remain admitted through startup preparation")
{
  blah2::channelizer::IlluminatorDefinition definition;
  definition.id = "atsc";
  definition.frequencyHz = 518000000;
  definition.occupiedBandwidthHz = 6000000;
  definition.outputRateHz = 6144000;
  definition.standard = "ATSC-1.0";
  definition.atscReferenceMode = "pilot_aided";
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .005;
  config.delayMin = -2;
  config.delayMax = 8;
  config.clutterDelayMin = -2;
  config.clutterDelayMax = 9;
  config.dopplerMin = -100;
  config.dopplerMax = 100;
  config.accelerationMode = "cpu";
  blah2::multi_illuminator::MultiIlluminatorRadar radar(
    6144000, 2, {definition}, config);
  REQUIRE_NOTHROW(radar.prepareStartup());
}

TEST_CASE("ATSC automatic selection shares the causal pilot path live and in replay")
{
  using blah2::conditioning::resolveAtscReferenceMode;
  for (const std::string standard : {"ATSC", "ATSC-1.0", "ATSC-3.0"}) {
    REQUIRE(resolveAtscReferenceMode(standard, "automatic", false) ==
      (standard == "ATSC-3.0" ? "raw" : "pilot_aided"));
    REQUIRE(resolveAtscReferenceMode(standard, "raw", true) == "raw");
    if (standard == "ATSC-3.0")
      REQUIRE_THROWS_AS(resolveAtscReferenceMode(standard, "pilot_aided", false), std::invalid_argument);
    else
      REQUIRE(resolveAtscReferenceMode(standard, "pilot_aided", false) == "pilot_aided");
  }
  REQUIRE(resolveAtscReferenceMode("ATSC-3.0", "automatic", true) == "raw");
  REQUIRE_THROWS_AS(resolveAtscReferenceMode("ATSC-3.0", "pilot_aided", true), std::invalid_argument);
  REQUIRE(resolveAtscReferenceMode("ATSC-1.0", "automatic", true) == "pilot_aided");
  REQUIRE(resolveAtscReferenceMode("ATSC-1.0", "automatic", true, true) == "raw");
  REQUIRE_THROWS_AS(resolveAtscReferenceMode("ATSC-1.0", "pilot_aided", true, true), std::invalid_argument);
  REQUIRE_THROWS_AS(resolveAtscReferenceMode("FM", "automatic", true), std::invalid_argument);
}

TEST_CASE("host-conditioned AUTO lanes retain the portable GPU route")
{
  using blah2::pipeline::shouldAttemptResidentFrontend;
  REQUIRE(shouldAttemptResidentFrontend("auto", true, true));
  REQUIRE_FALSE(shouldAttemptResidentFrontend("auto", true, false));
  REQUIRE_FALSE(shouldAttemptResidentFrontend("gpu", true, true));
  REQUIRE(shouldAttemptResidentFrontend("gpu-resident", true, true));
  REQUIRE_FALSE(shouldAttemptResidentFrontend("gpu-resident", true, false));
}

TEST_CASE("AUTO selects required resident algorithms without rewriting requested mode")
{
  using namespace blah2::pipeline;
  AdvancedFeatureConfig features;
  REQUIRE_FALSE(requiresResidentProducts(features));
  REQUIRE_FALSE(selectRequiredResidentRoute("auto",false));
  REQUIRE(selectRequiredResidentRoute("gpu-resident",false));
  features.trackerGpuCapacityConfigured=true;
  features.stationaryClutter=true;
  REQUIRE_FALSE(requiresResidentProducts(features));
  for(unsigned feature=0;feature<3;++feature) {
    auto required=features;
    if(feature==0)required.surveillanceFusionMode="noise_whitened_beam_bank";
    if(feature==1)required.bearing=true;
    if(feature==2)required.trackerBeamToleranceConfigured=true;
    REQUIRE(requiresResidentProducts(required));
    const std::string requested="auto";
    REQUIRE(selectRequiredResidentRoute(requested,true));
    REQUIRE(requested=="auto");
    REQUIRE_THROWS_AS(selectRequiredResidentRoute("cpu",true),std::invalid_argument);
    REQUIRE_THROWS_AS(selectRequiredResidentRoute("gpu",true),std::invalid_argument);
    REQUIRE_FALSE(shouldAttemptResidentFrontend(requested,false,true));
    REQUIRE_FALSE(shouldAttemptResidentFrontend(requested,true,true,false));
    REQUIRE_FALSE(shouldAttemptPortableFrontend(requested,false,true));
  }
}

TEST_CASE("causal power and phase share canonical products without changing resident fusion", "[primary-parity]")
{
  using namespace blah2;
  pipeline::AdvancedFeatureConfig features;
  resident::Config frontend;
  frontend.fusion.mode = resident::FusionMode::noiseWhitenedRegularPolygon;
  frontend.fusion.beams = 12;
  frontend.detector.enabled = frontend.tracker.enabled = true;
  pipeline::configureResidentProductOwner(frontend, features);
  REQUIRE(frontend.detector.enabled); REQUIRE(frontend.tracker.enabled);
  features.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  for (bool phase : {false, true}) {
    CAPTURE(phase);
    features.coherentIntegration.enabled = phase;
    auto selected = frontend;
    pipeline::configureResidentProductOwner(selected, features);
    REQUIRE_FALSE(selected.detector.enabled); REQUIRE_FALSE(selected.tracker.enabled);
    REQUIRE(selected.fusion.mode == frontend.fusion.mode);
    REQUIRE(selected.fusion.beams == frontend.fusion.beams);
    features.bearing = true;
    REQUIRE_THROWS_AS(pipeline::configureResidentProductOwner(selected, features), std::invalid_argument);
    features.bearing = false; selected.bearing.enabled = true;
    REQUIRE_THROWS_AS(pipeline::configureResidentProductOwner(selected, features), std::invalid_argument);
  }
}

TEST_CASE("resident private products retain temporal acknowledgement but cannot hash placeholders", "[primary-parity]")
{
  using namespace blah2;
  for (bool hostDetections : {false, true}) {
    pipeline::RadarFrame frame;
    frame.detectorIntegration.emplace();
    frame.detectorIntegration->backend = "vulkan-resident";
    frame.detectorIntegration->availableCpis = 1;
    frame.detectorIntegration->cpis = 2;
    frame.detectorIntegration->ready = false;
    frame.detectorIntegration->window.epoch = 7;
    frame.detectorIntegration->window.newestSequence = 11;
    if (hostDetections) frame.detections = std::make_unique<Detection>(1., 2., 3.);
    auto products = pipeline::takeResidentHostProducts(frame);
    REQUIRE(bool(products.detections) == hostDetections);
    REQUIRE(products.integration);
    REQUIRE(products.integration->availableCpis == 1);
    REQUIRE_FALSE(products.integration->ready);
    REQUIRE(products.integration->window.newestSequence == 11);
    REQUIRE(std::string(products.integration->backend) == "vulkan-resident");
    if (hostDetections)
      REQUIRE_NOTHROW(analysis::require_native_primary_products(true, "gpu-resident", true, true, true));
    else
      REQUIRE_THROWS_AS(analysis::require_native_primary_products(true, "gpu-resident", true, true, false), std::runtime_error);
  }
  REQUIRE_THROWS_AS(analysis::require_native_primary_products(true, "gpu-resident", true, false, true), std::runtime_error);
  REQUIRE_THROWS_AS(analysis::require_native_primary_products(true, "gpu-resident", false, true, true), std::runtime_error);
}

TEST_CASE("AUTO retains portable eligibility after optional resident absence or failure")
{
  using blah2::pipeline::shouldAttemptResidentFrontend;
  using blah2::pipeline::shouldAttemptPortableFrontend;
  // FP64 enumeration is insufficient when the optional resident module was
  // disabled. Portable FP32 admission remains independent of that build choice.
  REQUIRE_FALSE(shouldAttemptResidentFrontend("auto", true, true, false));
  for (const char* reason : {"disabled module", "module unavailable", "initialization failed",
      "qualification failed", "runtime failed"}) {
    CAPTURE(reason);
    REQUIRE(shouldAttemptPortableFrontend("auto", false, false));
  }
  REQUIRE_FALSE(shouldAttemptPortableFrontend("auto", true, false));
  REQUIRE_FALSE(shouldAttemptPortableFrontend("auto", false, true));
  REQUIRE_FALSE(shouldAttemptPortableFrontend("gpu-resident", false, false));
  REQUIRE_FALSE(shouldAttemptPortableFrontend("cpu", false, false));
  REQUIRE(shouldAttemptPortableFrontend("gpu", false, false));
}

TEST_CASE("AUTO noncoherent temporal detection preserves the canonical host tracker")
{
  using namespace blah2::pipeline;
  for (uint32_t depth : {2u, 4u, 8u}) {
    ProductConfig intent;intent.integrationCpis=depth;
    intent.integrationMotion=depth==2?1:track_before_detect::encodeMotionBins(2,4,true);
    intent.delayDriftPerHz=depth>2?track_before_detect::delayDriftPerHz(1200000,509000000):0;
    intent.ridgeBirth={true,3,2,.25};intent.trackerN=32;intent.trackerDelete=16;
    const RadarPlan plan(intent);
    REQUIRE(shouldAttemptResidentFrontend("auto",true,true));
    blah2::resident::Config frontend;
    frontend.detector=plan.residentDetector();
    REQUIRE(frontend.fusion.mode==blah2::resident::FusionMode::noncoherent);
    REQUIRE(frontend.detector.enabled);
    REQUIRE(frontend.detector.integrationCpis==depth);
    REQUIRE(frontend.detector.integrationMotionBins==intent.integrationMotion);
    REQUIRE(frontend.detector.pfa==intent.pfa);
    REQUIRE_FALSE(frontend.tracker.enabled);
    ProductStages products(plan);
    REQUIRE(products.config().stages.tracking);
    REQUIRE(products.config().ridgeBirth.enabled);
    REQUIRE_FALSE(shouldAttemptResidentFrontend("auto",false,true));
    REQUIRE(shouldAttemptPortableFrontend("auto",false,false));
  }
}

TEST_CASE("AUTO avoids the portable clutter round trip and admits temporal acceleration")
{
  using namespace blah2::pipeline;
  auto config=smallLaneConfig();config.accelerationMode="auto";
  config.delayReferenceRateHz=2000000;config.delayMin=-10;config.delayMax=400;
  config.clutterFollowsAmbiguity=true;
  const auto lane=scaleRadarConfigForLane(config,6144000);
  REQUIRE(lane.clutterDelayMax-lane.clutterDelayMin>1024);
  REQUIRE_FALSE(shouldAttemptResidentFrontend("auto",true,false));
  REQUIRE(shouldAttemptPortableFrontend("auto",false,false));
  REQUIRE_FALSE(shouldOfferPortableGpuClutter("auto",true));
  REQUIRE_FALSE(shouldOfferPortableGpuClutter("cpu",true));
  REQUIRE_FALSE(shouldOfferPortableGpuClutter("gpu",false));
  REQUIRE(shouldOfferPortableGpuClutter("gpu",true));
  for(uint32_t depth:{2u,4u,8u}) {
    REQUIRE(shouldAttemptTemporalProducts("auto",true,false,true,depth));
    REQUIRE_FALSE(shouldAttemptTemporalProducts("auto",true,false,true,depth,true));
    REQUIRE_FALSE(shouldAttemptTemporalProducts("auto",false,false,true,depth));
    REQUIRE_FALSE(shouldAttemptTemporalProducts("cpu",true,false,true,depth));
    REQUIRE_FALSE(shouldAttemptTemporalProducts("auto",true,true,true,depth));
    REQUIRE_FALSE(shouldAttemptTemporalProducts("auto",true,false,false,depth));
    blah2::detection::CoherentIntegrationConfig phase; phase.enabled = true;
    for (const std::string mode : {"auto", "gpu", "gpu-resident"}) {
      REQUIRE_FALSE(shouldAttemptTemporalProducts(mode,true,false,true,depth,false,phase));
      phase.policy = blah2::detection::CoherentResearchPolicy::causalContinuationV2;
      REQUIRE(shouldAttemptTemporalProducts(mode,true,false,true,depth,false,phase));
      phase.dyadicExpiryObservation = true;
      REQUIRE_FALSE(shouldAttemptTemporalProducts(mode,true,false,true,depth,false,phase));
      phase.dyadicExpiryObservation = false;
      phase.policy = blah2::detection::CoherentResearchPolicy::integerObservationV4;
    }
  }
  blah2::resident::LaneBudget budget(3);
  REQUIRE(budget.additionalWorkerAvailable(2));
  REQUIRE_FALSE(blah2::resident::LaneBudget(3,3).additionalWorkerAvailable(0));
  const auto reservation=blah2::temporal_gpu::memoryReservation(temporalBudgetConfig(601,1261,8),4096);
  const uint64_t temporal=reservation.bytes(),mapping=reservation.mappingBytes;
  const uint64_t portableMapping=32u<<20;
  const auto portableLimit=budget.allocationLimit(2,portableMapping,temporal);
  const auto temporalLimit=budget.allocationLimit(2,mapping,budget.bytesPerSession-temporal);
  REQUIRE(3*(portableMapping+portableLimit+mapping+temporalLimit)<=budget.totalBytes);
  REQUIRE_THROWS(budget.allocationLimit(2,mapping,budget.bytesPerSession));
}

TEST_CASE("temporal memory reservation follows geometry without increasing aggregate capacity")
{
  using namespace blah2;
  const resident::LaneBudget budget(3);
  REQUIRE(budget.totalBytes==(64ULL<<30));
  REQUIRE(budget.bytesPerSession==(64ULL<<30)/3);
  const std::array<uint64_t,3> expectedWorking{121418004,266968756,297283468};
  const std::array<uint64_t,3> previousWorking{121417996,266958388,297273100};
  uint64_t previous=0;size_t index=0;
  for(uint32_t depth:{2u,4u,8u}) {
    auto config=temporalBudgetConfig(601,1261,depth);
    const auto reservation=temporal_gpu::memoryReservation(config,4096);
    REQUIRE(reservation.workingBytes==expectedWorking[index]);
    // Only the scalar prefix, per-column alpha and extra pass metadata grow;
    // the current family must not reserve another full-map candidate bank.
    REQUIRE(reservation.workingBytes-previousWorking[index++]==
      8+(depth>2?8*config.delayAxis.size()+16*(uint64_t(config.detector.train)+1):0));
    REQUIRE(reservation.workingBytes>previous);previous=reservation.workingBytes;
    REQUIRE(reservation.headroomBytes==(16ULL<<20));
    REQUIRE(reservation.bytes()<budget.bytesPerSession/2);
    const auto rawMapping=temporal_gpu::layout(601,1261).bytes;
    for(uint64_t page:{4096u,16384u,65536u}) {
      const auto paged=temporal_gpu::memoryReservation(config,page);
      REQUIRE(paged.mappingBytes>=rawMapping);
      REQUIRE(paged.mappingBytes-rawMapping<page);
      REQUIRE(paged.mappingBytes%page==0);
      REQUIRE(paged.workingBytes==reservation.workingBytes);
    }
    config.device="different-device";config.sampleRate=6144000;
    REQUIRE(temporal_gpu::memoryReservation(config,4096).bytes()==reservation.bytes());
    config.delayDriftPerHz=-.001;
    const auto fractional=temporal_gpu::memoryReservation(config,4096);
    REQUIRE(fractional.workingBytes-reservation.workingBytes==(depth>2?4ULL*601*33*depth:0));
  }
  const auto config=temporalBudgetConfig(601,1261,8);
  const auto reservation=temporal_gpu::memoryReservation(config,4096);
  const uint64_t portableMapping=gpuProcessMappingBytes({6400,601,1261,1,0,3072000,1261,0});
  const auto portableLimit=budget.allocationLimit(0,portableMapping,reservation.bytes());
  const auto oldLimit=budget.allocationLimit(0,portableMapping,budget.bytesPerSession/2);
  REQUIRE(portableLimit-oldLimit>(128ULL<<20));
  // Six native-twiddle plans must fit, not just the first failing LUT plan.
  // Measured final native allocation: used 542399280 + requested 24883200.
  auto fullMetadata=config;fullMetadata.detector.train=127;fullMetadata.delayDriftPerHz=-.001;
  const auto fullReservation=temporal_gpu::memoryReservation(fullMetadata,4096);
  const auto nativeLimit=budget.allocationLimit(0,portableMapping,fullReservation.bytes());
  REQUIRE(nativeLimit>=542399280ULL+24883200ULL+(1ULL<<20));
  // No repeated percentage allowance as map size grows: every buffer's full
  // payload is already counted and the number of allocations stays constant.
  REQUIRE(temporal_gpu::memoryReservation(temporalBudgetConfig(1024,1024,8),4096).headroomBytes==
    reservation.headroomBytes);
  const auto temporalLimit=budget.allocationLimit(0,reservation.mappingBytes,
    budget.bytesPerSession-reservation.bytes());
  REQUIRE(temporalLimit==reservation.workingBytes+reservation.headroomBytes);
  REQUIRE(3*(portableMapping+portableLimit+reservation.mappingBytes+temporalLimit)==3*budget.bytesPerSession);
  REQUIRE(3*budget.bytesPerSession<=budget.totalBytes);
  const resident::LaneBudget small(3,8,192ULL<<20);
  REQUIRE_THROWS(small.allocationLimit(0,portableMapping,reservation.bytes()));
  REQUIRE_THROWS(temporal_gpu::memoryReservation(config,0));
  REQUIRE_THROWS(temporal_gpu::memoryReservation(config,3));
  auto invalid=config;invalid.detector.integrationCpis=16;
  REQUIRE_THROWS(temporal_gpu::memoryReservation(invalid,4096));
  invalid=config;invalid.delayAxis.clear();
  REQUIRE_THROWS(temporal_gpu::memoryReservation(invalid,4096));
  REQUIRE(temporal_gpu::memoryReservation(temporalBudgetConfig(1,1,8),4096).bytes()<reservation.bytes());
  REQUIRE(temporal_gpu::memoryReservation(temporalBudgetConfig(1024,1024,8),4096).bytes()>reservation.bytes());
  REQUIRE(temporal_gpu::layout(1201,1261).count==1201u*1261u);
  REQUIRE_THROWS(temporal_gpu::layout(4096,4097));
  const std::string smallGpuJson = R"({"version":1,"available":true,"qualification":"not-run","devices":[{"id":"gpu0","name":"RTX4050m","deviceType":"discrete","shaderFloat64":true,"memoryBytes":6442450944}]})";
  const auto selSmall = selectResidentGpuDeviceInfo(smallGpuJson, "auto");
  REQUIRE(selSmall.id == "gpu0");
  REQUIRE(selSmall.memoryBytes == (6ULL << 30));
  REQUIRE(selSmall.memoryBytes - selSmall.memoryBytes / 4 == (9ULL << 29));
  REQUIRE(clampResidentAggregateBytes(64ULL << 30, 6ULL << 30) == (9ULL << 29));
  REQUIRE(clampResidentAggregateBytes(64ULL << 30, 8ULL << 30) == (6ULL << 30));
  REQUIRE(clampResidentAggregateBytes(64ULL << 30, 0) == (6ULL << 30));
  REQUIRE(clampResidentAggregateBytes(64ULL << 30, 128ULL << 30) == (64ULL << 30));
  REQUIRE(temporal_gpu::memoryReservation(temporalBudgetConfig(1201,1261,8),4096).bytes()>reservation.bytes());
  resident::QualificationHistory<uint8_t> wideStartup;
  std::vector<uint8_t> wideMap(1201u*1261u,1);
  REQUIRE_NOTHROW(wideStartup.retain(true,true,8,wideMap.data(),wideMap.size()));
  REQUIRE_THROWS_AS(wideStartup.retain(true,true,8,wideMap.data(),size_t(UINT32_MAX/62u)+1),std::invalid_argument);
}

namespace {
  using namespace blah2;
  // A numerical CPU double reuses the canonical detector. It tests scheduling,
  // lineage and failure ownership only; software Vulkan tests qualify kernels.
  class TemporalProductOracleSession final:public temporal_gpu::Session {
    temporal_gpu::Config config_;
    detection::DetectorIntegration integration_;
    CfarDetector1D detector_;
    Centroid centroid_;
    Interpolate interpolate_{true,true};
    uint64_t frame_=0;
    std::shared_ptr<bool> fail_;
    std::vector<std::complex<double>> input_;
    std::vector<double> display_;
    std::vector<temporal_gpu::Record> records_;
    std::vector<uint32_t> flags_,cells_;
    temporal_gpu::Output output_;
  public:
    TemporalProductOracleSession(const temporal_gpu::Config& c,std::shared_ptr<bool> fail)
      :config_(c),integration_(c.detector.integrationCpis,c.detector.integrationMotionBins,c.delayDriftPerHz),
       detector_(c.detector.pfa,c.detector.guard,c.detector.train,c.detector.minDelay,c.detector.minDoppler,c.detector.integrationCpis),
       centroid_(c.detector.centroidDelay,c.detector.centroidDoppler,c.detector.centroidDopplerResolution),fail_(std::move(fail)),
       input_(c.delayAxis.size()*c.dopplerAxis.size()),display_(input_.size()),records_(input_.size()),flags_(input_.size()),cells_(input_.size()){
      output_.display=display_.data();output_.records=records_.data();output_.flags=flags_.data();output_.cells=cells_.data();
    }
    std::complex<double>* input()override{return input_.data();}
    void reset()override{integration_.reset();frame_=0;}
    const temporal_gpu::Output& process(uint64_t)override{
      if(*fail_)throw std::runtime_error("injected map worker failure");
      for(const auto value:input_)
        if(!std::isfinite(value.real())||value.real()<0||value.imag()!=0)
          throw std::invalid_argument("Temporal product oracle requires real nonnegative amplitudes");
      auto map=std::make_unique<Map<std::complex<double>>>(config_.dopplerAxis.size(),config_.delayAxis.size());
      map->doppler.assign(config_.dopplerAxis.begin(),config_.dopplerAxis.end());map->delay.assign(config_.delayAxis.begin(),config_.delayAxis.end());
      size_t at=0;for(auto& row:map->data)for(auto& value:row)value=input_[at++];map->set_metrics();
      const auto integrated=integration_.process(map,1,frame_*1000,(frame_+1)*1000,true);++frame_;
      CfarDetector1D::Trials trials;
      const auto found=detection::detectProducts(*map,detector_,centroid_,interpolate_,integrated,
        nullptr,{},&trials,config_.detector.currentCpiPreferenceSnr);
      auto& mutableFound=*found;const auto delay=mutableFound.get_delay(),doppler=mutableFound.get_doppler(),snr=mutableFound.get_snr();
      output_.metrics.available=integrated.availableCpis;output_.metrics.count=found->get_nDetections();
      output_.metrics.evaluated=trials.evaluated;output_.metrics.cfar=trials.accepted;
      output_.metrics.noise=map->noisePower;output_.metrics.maximum=map->maxPower;
      at=0;for(const auto& row:map->data)for(const auto value:row)display_[at++]=value.real();
      for(size_t i=0;i<delay.size();++i){records_[i]={delay[i],doppler[i],snr[i],0};cells_[i]=i;
        const auto& e=found->get_evidence()[i];flags_[i]=4u|(e.bank?1u<<(e.bank+2):128u)|
          (uint32_t(e.delayMotion+2)<<17u)|(uint32_t(e.dopplerMotion+16)<<20u);}
      return output_;
    }
  };
}

TEST_CASE("Map temporal product lifecycle retains host tracker and exact CPU fallback")
{
  using namespace blah2;
  using namespace blah2::pipeline;
  for(uint32_t depth:{2u,4u,8u}) for(const std::string mode:{"cpu","gpu","auto"})
      for(bool clutter:{false,true}) for(bool failAdmission:{false,true}) {
    const bool attempt=shouldAttemptTemporalProducts(mode,true,false,true,depth,
      shouldOfferPortableGpuClutter(mode,clutter));
    if(failAdmission&&!attempt)continue;
    CAPTURE(depth,mode,clutter,failAdmission);
    ProductConfig intent;intent.integrationCpis=depth;intent.integrationMotion=depth==2?0:track_before_detect::encodeMotionBins(1,2,true);
    intent.stages.clutter=clutter;
    intent.delayDriftPerHz=depth==2?0:track_before_detect::delayDriftPerHz(3072000,551000000);
    intent.minimumDoppler=0;intent.minimumDelay=0;intent.centroidDelay=1;intent.centroidDoppler=1;
    intent.trackerN=32;intent.trackerDelete=16;intent.ridgeBirth={true,3,2,.25};
    ProductStages accelerated{RadarPlan(intent)},cpu{RadarPlan(intent)};
    temporal_gpu::Config config;config.sampleRate=6144000;config.device="cpu-control-double";
    for(int i=0;i<65;++i)config.delayAxis.push_back(i);
    for(int i=-8;i<=8;++i)config.dopplerAxis.push_back(i*2);
    auto fail=std::make_shared<bool>(failAdmission);
    const auto prepare=[&]{accelerated.prepareTemporal(config,{},[&](const auto& c,const auto&){return std::make_unique<TemporalProductOracleSession>(c,fail);});};
    if(attempt){if(failAdmission)REQUIRE_THROWS(prepare());else REQUIRE_NOTHROW(prepare());}
    *fail=false;
    REQUIRE(accelerated.temporalAccelerated()==(attempt&&!failAdmission));
    // Production performs the same final startup reset in every backend. No
    // extra CPU reset may conceal private GPU qualification consuming an epoch.
    cpu.reset("startup_qualification_complete");accelerated.reset("startup_qualification_complete");
    for(uint32_t frame=0;frame<depth+4;++frame){
      const bool gap=frame==depth;
      const bool failure=attempt&&!failAdmission&&frame==depth+2;
      if(failure){*fail=true;cpu.reset();}
      auto left=std::make_unique<Map<std::complex<double>>>(17,65);left->delay.assign(config.delayAxis.begin(),config.delayAxis.end());left->doppler.assign(config.dopplerAxis.begin(),config.dopplerAxis.end());
      for(uint32_t r=0;r<17;++r)for(uint32_t c=0;c<65;++c)left->data[r][c]={r==11&&c==24+frame%5?1000.0:1.0+((frame+r+c)%11)/16.0,0};
      left->set_metrics();auto right=std::make_unique<Map<std::complex<double>>>(*left);
      const uint64_t first=uint64_t(frame+(frame>=depth?1:0))*1000;
      const Position position{1,first,first+1000,uint64_t(frame+1)*500,true};
      const auto expected=cpu.process(left,position);
      const auto actual=accelerated.process(right,position,true,{},nullptr,{},nullptr,
        nullptr,nullptr);
      REQUIRE(expected.detections->to_json(0)==actual.detections->to_json(0));
      REQUIRE(expected.tracks->to_json(0)==actual.tracks->to_json(0));
      REQUIRE(expected.integration->window.sequences==actual.integration->window.sequences);
      REQUIRE(expected.integration->window.epoch==actual.integration->window.epoch);
      REQUIRE(expected.integration->historyReset==actual.integration->historyReset);
      if(gap)REQUIRE(actual.integration->availableCpis==1);
      if(failure)REQUIRE_FALSE(accelerated.temporalAccelerated());
    }
  }
}

TEST_CASE("FM reference quality filter omits only low-bandwidth blocks")
{
  constexpr uint32_t rate = 2000;
  constexpr std::size_t block = 10;
  IqData input(4 * block), output(4 * block);
  auto& values = input.resize_for_write(4 * block);
  double phase = 0;
  for (std::size_t sample = 0; sample < values.size(); ++sample)
  {
    const std::size_t section = sample / block;
    const double step = section == 0 ? .2 :
      .2 + .08 * std::sin(.7 * sample + section);
    phase += step;
    values[sample] = std::polar(1.0, phase);
  }
  blah2::conditioning::FmReferenceQualityFilter filter(rate, .75, .005);
  const auto metrics = filter.process(input, output);
  REQUIRE(metrics.blocks == 4);
  REQUIRE(metrics.retainedBlocks == 3);
  REQUIRE(metrics.applied);
  for (std::size_t sample = 0; sample < block; ++sample)
    REQUIRE(output.view_data()[sample] == std::complex<double>{});
  for (std::size_t sample = block; sample < values.size(); ++sample)
    REQUIRE(output.view_data()[sample] == values[sample]);
}

TEST_CASE("FM reference quality filter preserves equal-quality input")
{
  IqData input(40), output(40);
  auto& values = input.resize_for_write(40);
  for (std::size_t sample = 0; sample < values.size(); ++sample)
    values[sample] = std::polar(1.0, .2 * sample);
  blah2::conditioning::FmReferenceQualityFilter filter(2000, .75, .005);
  const auto metrics = filter.process(input, output);
  REQUIRE_FALSE(metrics.applied);
  REQUIRE(output.view_data() == values);
}

TEST_CASE("split publication retains prior CPI identity and queue telemetry")
{
  using blah2::multi_illuminator::PipelineState;
  PipelineState state;
  state.input_epoch_reset();
  std::vector<uint64_t> backlog{101, 102}, dropped{3, 4};
  blah2::EventTimeProvenance priorEvent;
  priorEvent.present = true;
  priorEvent.source = "prior-event";
  priorEvent.epoch = 7;
  blah2::AccelerationStatus priorStatus;
  priorStatus.active = "vulkan-wideband";
  priorStatus.state = "qualifying";
  auto prior = state.publication(1100, priorEvent, true, 7, 200, 300,
    backlog, dropped, 12.5, true, true, true, priorStatus, true);
  backlog[0] = 999;
  dropped[0] = 888;
  auto current = state.publication(2200, {}, true, 8, 300, 400,
    {201, 202}, {5, 6}, 9.5);

  REQUIRE(prior.timestampMs == 1100);
  REQUIRE(prior.eventTime.source == "prior-event");
  REQUIRE(prior.eventTime.epoch == 7);
  REQUIRE(prior.captureEpoch == 7);
  REQUIRE(prior.captureFirst == 200);
  REQUIRE(prior.captureEnd == 300);
  REQUIRE(prior.captureBacklogSamples == std::vector<uint64_t>{101, 102});
  REQUIRE(prior.captureDroppedSamples == std::vector<uint64_t>{3, 4});
  REQUIRE(prior.channelizerMs == 12.5);
  REQUIRE(prior.inputDiscontinuity);
  REQUIRE(prior.gpuQualificationFrame);
  REQUIRE(prior.widebandGpuExecuted);
  REQUIRE(prior.widebandCpuExecuted);
  REQUIRE(prior.acceleration.active == "vulkan-wideband");
  REQUIRE(prior.acceleration.state == "qualifying");
  REQUIRE(prior.publishFullMap);
  REQUIRE(current.timestampMs == 2200);
  REQUIRE(current.captureEpoch == 8);
  REQUIRE_FALSE(current.inputDiscontinuity);
  REQUIRE_FALSE(current.publishFullMap);
}

TEST_CASE("runtime CPU fallback resets adaptive state before same-block output")
{
  using blah2::multi_illuminator::PipelineState;
  PipelineState state;
  std::vector<std::string> order;
  state.runtime_fallback("worker reply invalid",
    [&] { order.push_back("channelizer-reset"); },
    [&] { order.push_back("radar-reset"); });
  order.push_back("cpu-same-block");
  auto frame = state.publication(3000, {}, true, 9, 400, 500,
    {12}, {1}, 4.0);
  const auto status = state.acceleration_status("auto", false, true);

  REQUIRE(order == std::vector<std::string>{"channelizer-reset",
    "radar-reset", "cpu-same-block"});
  REQUIRE(frame.inputDiscontinuity);
  REQUIRE(state.runtime_fallback_active());
  REQUIRE(state.fallback_reason() == "worker reply invalid");
  REQUIRE(status.active == "cpu");
  REQUIRE(status.state == "fallback");
  REQUIRE(status.reason == "worker reply invalid");

  // EOF/drain observes the same persistent fallback state and reason.
  const auto drainStatus = state.acceleration_status("auto", false, true);
  REQUIRE(drainStatus.state == "fallback");
  REQUIRE(drainStatus.reason == "worker reply invalid");

  state.gpu_requalified();
  const auto recovered = state.acceleration_status("auto", true, true);
  REQUIRE_FALSE(state.runtime_fallback_active());
  REQUIRE(state.fallback_reason().empty());
  REQUIRE(recovered.active == "vulkan-wideband");
  REQUIRE(recovered.state == "active");
}

TEST_CASE("qualification fallback preserves the advanced CPU oracle")
{
  using blah2::multi_illuminator::PipelineState;
  PipelineState state;
  bool radarReset = false;
  state.qualification_fallback("numerical qualification failed",
    [&] { radarReset = true; });
  auto frame = state.publication(4000, {}, false, 0, 0, 0, {}, {}, 7.0,
    true);
  const auto status = state.acceleration_status("auto", false, true,
    frame.gpuQualificationFrame);
  REQUIRE(radarReset);
  REQUIRE(frame.inputDiscontinuity);
  REQUIRE(status.state == "fallback");
  REQUIRE(status.reason == "numerical qualification failed");
}

TEST_CASE("qualification publication precedes active GPU status")
{
  blah2::multi_illuminator::PipelineState state;
  const auto qualifying = state.acceleration_status("auto", true, true,
    true);
  const auto active = state.acceleration_status("auto", true, true, false);
  REQUIRE(qualifying.active == "vulkan-wideband");
  REQUIRE(qualifying.state == "qualifying");
  REQUIRE(active.state == "active");
}

TEST_CASE("drained publication timing carries identity and defined stages")
{
  Timing timing(1000);
  timing.update(1200, {11, 22, 33, 44, 0, 110},
    {"multi_channelizer_wall", "multi_illuminator_radar", "multi_serialize",
     "multi_output", "multi_pipeline_advance", "cpi"});
  timing.set_capture_queues({51, 52}, {7, 8});
  timing.observe_capture_peak({60, 70});
  timing.set_capture_storage_contract(8, 80);
  timing.set_capture_discard_accounting({1, 2}, {3, 4});
  timing.set_capture_terminal(true);
  timing.set_capture_sample_position(true, 4, 100, 200);
  timing.set_input_discontinuity(true);
  blah2::AccelerationStatus status;
  status.requested = "auto";
  status.active = "cpu";
  status.state = "fallback";
  status.reason = "worker reply invalid";
  timing.set_acceleration(status);
  timing.set_clutter_acceleration(status, false, true);

  rapidjson::Document document;
  document.Parse(timing.to_json().c_str());
  REQUIRE_FALSE(document.HasParseError());
  REQUIRE(document["timestamp"].GetUint64() == 1200);
  REQUIRE(document["inputDiscontinuity"].GetBool());
  REQUIRE(document["captureEpoch"].GetUint64() == 4);
  REQUIRE(document["captureFirstEpochSample"].GetUint64() == 100);
  REQUIRE(document["captureEndEpochSample"].GetUint64() == 200);
  REQUIRE(document["captureBacklogSamples"][0].GetUint64() == 51);
  REQUIRE(document["captureDroppedSamples"][1].GetUint64() == 8);
  REQUIRE(document["capturePeakBacklogSamples"][0].GetUint64() == 60);
  REQUIRE(document["capturePeakBytes"].GetUint64() == 1040);
  REQUIRE(document["captureBoundaryDiscardedSamples"][1].GetUint64() == 2);
  REQUIRE(document["captureStopDiscardedSamples"][0].GetUint64() == 3);
  REQUIRE(document["captureStorageBytesPerSample"].GetUint() == 8);
  REQUIRE(document["captureConfiguredSamplesPerChannel"].GetUint64() == 80);
  REQUIRE(document["captureTerminal"].GetBool());
  REQUIRE(document["multi_channelizer_wall"].GetDouble() == 11);
  REQUIRE(document["multi_pipeline_advance"].GetDouble() == 0);
  REQUIRE(std::string(document["acceleration"]["state"].GetString()) ==
    "fallback");
  REQUIRE(std::string(document["acceleration"]["reason"].GetString()) ==
    "worker reply invalid");
}

TEST_CASE("terminal capture accounting is defined before the first CPI")
{
  Timing timing(5000);
  timing.set_capture_terminal(true);
  timing.set_capture_queues({3, 3}, {1, 1});
  rapidjson::Document document;
  document.Parse(timing.to_json().c_str());
  REQUIRE_FALSE(document.HasParseError());
  REQUIRE(document["timestamp"].GetUint64() == 5000);
  REQUIRE(document["nCpi"].GetUint64() == 0);
  REQUIRE(document["uptime_s"].GetDouble() == 0.0);
  REQUIRE(document["captureTerminal"].GetBool());
}

TEST_CASE("fallback preserves pending then CPU then EOF publication order")
{
  using Context = blah2::multi_illuminator::PublicationContext;
  blah2::multi_illuminator::PendingPublication<std::string> pending;
  std::vector<std::string> published;

  // A split GPU failure has already recomputed this CPI on CPU.
  pending.store("fallback-cpi", Context{.timestampMs = 100});
  auto prior = pending.take();
  published.push_back(std::move(prior.first));
  REQUIRE(prior.second.timestampMs == 100);

  // While publishing it, the next CPU CPI remains in the one-frame pipeline.
  pending.store("next-cpu-cpi", Context{.timestampMs = 200});
  REQUIRE_THROWS_AS(pending.store("overwrite", Context{}), std::logic_error);

  // Finite EOF drains exactly the remaining current CPI, in order.
  auto eof = pending.take();
  published.push_back(std::move(eof.first));
  REQUIRE(eof.second.timestampMs == 200);
  REQUIRE(published == std::vector<std::string>{"fallback-cpi",
    "next-cpu-cpi"});
  REQUIRE_FALSE(pending.has_value());
  REQUIRE_THROWS_AS(pending.take(), std::logic_error);
}

TEST_CASE("optional wideband qualification failure continues explicit GPU lanes")
{
  blah2::multi_illuminator::PendingPublication<std::string> pending;
  blah2::multi_illuminator::PipelineState state;
  unsigned firResets=0,radarResets=0;
  state.runtime_fallback("wideband deadline",[&]{++firResets;},
    [&]{++radarResets;});
  const auto status=state.acceleration_status("gpu",false,true);
  REQUIRE(status.requested=="gpu"); // Downstream lane policy is unchanged.
  REQUIRE(status.active=="cpu");REQUIRE(status.state=="fallback");
  REQUIRE(firResets==1);REQUIRE(radarResets==1);
  pending.store("failed-capture-cpu",state.publication(310,{},true,7,
    100,200,{}, {},1.0,true,false,true,status));
  auto failed = pending.take();
  REQUIRE(failed.first == "failed-capture-cpu");
  REQUIRE(failed.second.timestampMs == 310);
  REQUIRE(failed.second.captureFirst==100);
  REQUIRE(failed.second.inputDiscontinuity);
  REQUIRE(failed.second.widebandCpuExecuted);
  REQUIRE_FALSE(failed.second.widebandGpuExecuted);
  pending.store("next-capture-cpu",state.publication(320,{},true,7,
    200,300,{}, {},1.0,false,false,true,status));
  auto next=pending.take();
  REQUIRE(next.first=="next-capture-cpu");
  REQUIRE(next.second.captureFirst==200);
  REQUIRE_FALSE(next.second.inputDiscontinuity);
  REQUIRE_FALSE(pending.has_value());
}

blah2::channelizer::IlluminatorOutput dedicated_signal(std::size_t samples)
{
  constexpr uint32_t rate = 20000, delay = 8;
  constexpr double doppler = 30;
  std::mt19937 generator(71);
  std::normal_distribution<double> random;
  std::vector<std::complex<double>> direct(samples);
  for (auto& value : direct) value = {random(generator), random(generator)};
  blah2::channelizer::IlluminatorOutput result;
  result.id = "only";
  result.frequencyHz = 100000000;
  result.samples.channels.assign(2,
    std::vector<std::complex<float>>(samples));
  result.samples.hasFirstInputSample = true;
  result.samples.inputSamplesPerOutput = 2;
  for (std::size_t sample = 0; sample < samples; ++sample)
  {
    result.samples.channels[0][sample] = std::complex<float>(direct[sample]);
    auto surveillance = direct[sample];
    if (sample >= delay)
      surveillance += .55 * direct[sample - delay] *
        std::polar(1.0, 2 * pi * doppler * sample / rate);
    result.samples.channels[1][sample] = std::complex<float>(surveillance);
  }
  return result;
}

TEST_CASE("canonical bank consumes a decimal CPI with the shared rounded geometry")
{
  using namespace blah2;
  constexpr uint32_t rate=20000,samples=11400;
  auto config=smallLaneConfig();config.cpiSeconds=0.57;
  config.accelerationMode="cpu";
  pipeline::RadarBank radar(2*rate,2,{{"only",100000000,rate,rate,16}},config);
  auto input=dedicated_signal(samples);input.samples.firstInputSample=0;
  REQUIRE(radar.processPipelined({std::move(input)},
    pipeline::LiveTemporalIdentity{1,9,true,{11,12},1}).empty());
  auto frames=radar.drain();REQUIRE(frames.size()==1);
  REQUIRE(frames.front().firstInputSample==0);
  REQUIRE(frames.front().endInputSample==2*(samples-1));
  REQUIRE(frames.front().publicationSequence==1);
}

std::pair<double, double> strongest(const Map<std::complex<double>>& map)
{
  double power = -1, delay = 0, doppler = 0;
  for (std::size_t row = 0; row < map.data.size(); ++row)
    for (std::size_t column = 0; column < map.data[row].size(); ++column)
      if (std::norm(map.data[row][column]) > power)
      {
        power = std::norm(map.data[row][column]);
        delay = map.delay[column];
        doppler = map.doppler[row];
      }
  return {delay, doppler};
}
}

TEST_CASE("multi-illuminator advanced settings fail closed instead of degrading")
{
  using blah2::multi_illuminator::AdvancedFeatureConfig;
  using blah2::multi_illuminator::validateAdvancedFeatures;
  AdvancedFeatureConfig config;
  REQUIRE(config.trackerAccelerationModel == "adaptive_gate");
  REQUIRE_NOTHROW(validateAdvancedFeatures(config));

  const auto rejected = [&](auto mutate) {
    auto value = config;
    mutate(value);
    REQUIRE_THROWS_AS(validateAdvancedFeatures(value), std::invalid_argument);
  };
  for (const auto* mode : {"coherent_beam_bank", "noise_whitened_beam_bank"}) {
    auto coherent = config; coherent.surveillanceFusionMode = mode;
    REQUIRE_NOTHROW(validateAdvancedFeatures(coherent));
  }
  for (const uint32_t motion : {0u, 1u}) {
    auto integrated = config;
    integrated.detectorIntegrationCpis = 2;
    integrated.detectorIntegrationMotionBins = motion;
    REQUIRE_NOTHROW(validateAdvancedFeatures(integrated));
  }
  rejected([](auto& value) { value.detectorIntegrationCpis = 0; });
  rejected([](auto& value) { value.detectorIntegrationCpis = 4; });
  rejected([](auto& value) { value.detectorIntegrationMotionBins = 1; });
  rejected([](auto& value) {
    value.detectorIntegrationCpis = 2; value.detectorIntegrationMotionBins = 2;
  });
  rejected([](auto& value) { value.trackBeforeDetect = true; });
  for (const uint32_t depth : {4u, 8u}) {
    auto tbd = config;
    tbd.trackBeforeDetect = true;
    tbd.detectorIntegrationCpis = depth;
    tbd.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(1, 4, true);
    tbd.stationaryClutter = true;
    REQUIRE_NOTHROW(validateAdvancedFeatures(tbd));
  }
  auto beam = config; beam.trackerBeamToleranceConfigured = true;
  REQUIRE_NOTHROW(validateAdvancedFeatures(beam));
  auto inheritedGpuCapacity = config;
  inheritedGpuCapacity.trackerGpuCapacityConfigured = true;
  REQUIRE_NOTHROW(validateAdvancedFeatures(inheritedGpuCapacity));
  auto adaptiveTracker = config;
  adaptiveTracker.trackerAccelerationModel = "adaptive_gate";
  REQUIRE_NOTHROW(validateAdvancedFeatures(adaptiveTracker));
  auto stationary = config;
  stationary.stationaryClutter = true;
  REQUIRE_NOTHROW(validateAdvancedFeatures(stationary));
  auto bearing = config; bearing.bearing = true;
  REQUIRE_NOTHROW(validateAdvancedFeatures(bearing));
  rejected([](auto& value) { value.bearingManifoldRecorder = true; });
}

TEST_CASE("coherent lanes bind explicit transmitter geometry without receiver gates")
{
  using namespace blah2::multi_illuminator;
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  std::vector<blah2::channelizer::IlluminatorDefinition> lanes{
    {"east", 100000000, 10000, 20000, 16},
    {"north", 101000000, 10000, 20000, 16}};
  RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.arrayReference = true;
  config.referenceChannels = config.surveillanceChannels = {0, 1, 2};
  config.reference.analysisSamples = 512;
  config.reference.analysisInterval = 1;
  config.reference.covarianceSmoothing = 0;
  config.laneWorkers = 1;
  config.advanced.surveillanceFusionMode = "coherent_beam_bank";
  config.coherentFusion = CoherentBeamBank::Config{100000000, 12,
    {{{.2, 0, 0}}, {{-.1, .1732050808, 0}}, {{-.1, -.1732050808, 0}}}, 0, 0, {}, {}};
  config.manifoldIdentity.receiverLocation = {40, -75, 100};
  config.manifoldIdentity.xAxisBearingDeg = 15;
  REQUIRE_THROWS_AS(MultiIlluminatorRadar(40000, 3, lanes, config), std::invalid_argument);
  lanes[0].transmitterLocation = std::array<double, 3>{40, -74.9, 150};
  lanes[1].transmitterLocation = std::array<double, 3>{40.1, -75, 180};
  MultiIlluminatorRadar radar(40000, 3, lanes, config);
  auto frames = radar.process({signal("east", 100000000, 20000, 2, 3, 2000, 8, 30, 41),
    signal("north", 101000000, 20000, 2, 3, 2000, 8, 30, 41)});
  REQUIRE(frames.size() == 2);
  REQUIRE(frames[0].transmitterLocation == lanes[0].transmitterLocation);
  REQUIRE(frames[1].transmitterLocation == lanes[1].transmitterLocation);
  REQUIRE(std::abs(*frames[0].directPathAzimuthRad - *frames[1].directPathAzimuthRad) > 1);
  REQUIRE_FALSE(frames[0].residentProducts);
  config.advanced.surveillanceFusionMode = "noise_whitened_beam_bank";
  REQUIRE_THROWS_AS(MultiIlluminatorRadar(40000, 3, lanes, config), std::invalid_argument);
}

TEST_CASE("CPU coherent fusion preserves primary products independently of temporal phase", "[coherent-cpu-spatial][reinforcement]")
{
  using namespace blah2;
  REQUIRE(fftw_init_threads()); set_fftw_planner_threads(1);
  constexpr uint32_t rate = 20000, samples = 2000;
  constexpr uint64_t frequency = 100000000;
  std::array<std::string, 2> plans;
  std::vector<uint32_t> firstBeams;
  std::vector<std::string> primaryDetections, primaryTracks;
  std::vector<std::string> detectionHashes, trackHashes, parityHashes;
  std::vector<std::vector<std::vector<std::complex<double>>>> exactMaps;
  std::vector<Track> exactTracks;
  // Execution-contract double only. Physical arithmetic remains covered by
  // the Vulkan fixture; empty observer scores cannot change primary outputs.
  struct Observer : integration::CoherentReduction::Backend {
    bool exactFloat64Available() const noexcept override { return true; }
    std::vector<integration::CoherentReduction::Result> executeBatch(
        const integration::CoherentReduction::Batch& requests) override {
      std::vector<integration::CoherentReduction::Result> result(requests.size());
      for (size_t i = 0; i < requests.size(); ++i) result[i].status = execute(*requests[i], result[i].cells);
      return result;
    }
    integration::CoherentReduction::Status execute(const integration::CoherentReduction::Request& r,
        std::vector<integration::CoherentReduction::Cell>& cells) override {
      r.validate(); cells.assign(r.outputCellsCount(), {});
      return integration::CoherentReduction::Status::completed;
    }
  };
  const auto primaryJson = [](const std::string& json) {
    rapidjson::Document value; value.Parse(json.c_str()); REQUIRE_FALSE(value.HasParseError());
    const auto strip = [](auto&& self, rapidjson::Value& node) -> void {
      if (node.IsObject()) {
        node.RemoveMember("coherent_reinforcement");
        for (auto& member : node.GetObject()) self(self, member.value);
      } else if (node.IsArray()) for (auto& child : node.GetArray()) self(self, child);
    };
    strip(strip, value);
    rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    value.Accept(writer); return std::string(buffer.GetString(), buffer.GetSize());
  };
  for (const bool replay : {false, true}) for (const bool phase : {false, true})
      for (const auto policy : {detection::CoherentResearchPolicy::integerObservationV4,
          detection::CoherentResearchPolicy::fractionalObservationV1}) for (const bool gpu : {false, true}) {
    if (!phase && policy != detection::CoherentResearchPolicy::integerObservationV4) continue;
    if (gpu && (!replay || !phase)) continue;
    CAPTURE(replay, phase, gpu);
    auto config = smallLaneConfig(); config.offlineReplay = replay;
    config.replayPrimaryParity = replay;
    config.accelerationMode = "cpu"; config.arrayReference = true;
    config.referenceChannels = config.surveillanceChannels = {0, 1, 2};
    config.reference.analysisInterval = 100; config.reference.covarianceSmoothing = 0;
    config.advanced.surveillanceFusionMode = "coherent_beam_bank";
    config.advanced.trackBeforeDetect = true; config.advanced.detectorIntegrationCpis = 8;
    config.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(1, 1);
    config.advanced.coherentIntegration.enabled = phase;
    config.advanced.coherentIntegration.policy = policy;
    if (gpu) {
      auto& observer = config.advanced.coherentIntegration;
      observer.requireGpuReduction = true; observer.gpuDevice = "fixture";
      observer.gpuProcessorSha256 = observer.gpuWorkerSha256 = observer.gpuModuleSha256 =
        observer.gpuDriverSha256 = std::string(64, 'a');
      observer.gpuSearchPolicy = "spatial-fixed-beam-supported-nc-motion-guide-v2";
      observer.gpuDeadlineMs = 30000;
      config.coherentReductionBackend = std::make_shared<Observer>();
    }
    config.trackerM = 1; config.trackerN = 8; config.trackerDelete = 8;
    config.trackerMinimumSnrDb = 0;
    config.coherentFusion = CoherentBeamBank::Config{double(frequency), 12,
      {{{.2, 0, 0}}, {{-.1, .1732050808, 0}}, {{-.1, -.1732050808, 0}}}, 0, 0, {}, {}};
    config.manifoldIdentity.receiverLocation = {40, -75, 100};
    config.manifoldIdentity.xAxisBearingDeg = 15;
    iq::SignalDefinition lane{"spatial", frequency, rate, rate, 16};
    lane.transmitterLocation = std::array<double, 3>{40, -74.9, 150};
    lane.frontendPlan = std::make_shared<const iq::FrontendPlan>(frequency, rate, 3,
      lane, false, config.referenceChannels, config.surveillanceChannels);
    if (phase && !replay) {
      REQUIRE_THROWS_AS(pipeline::RadarBank(rate, 3, {lane}, config), std::invalid_argument);
      continue;
    }
    pipeline::RadarBank radar(rate, 3, {lane}, config);
    uint64_t detections = 0, tracks = 0; bool phaseReady = false;
    for (uint32_t frame = 0; frame < 9; ++frame) {
      auto input = signal(lane.id, frequency, rate, 1, 3, samples, 8, 30, 971);
      input.frontendPlan = lane.frontendPlan;
      input.samples.firstInputSample = uint64_t(frame) * samples;
      auto output = radar.process({std::move(input)});
      REQUIRE(output.size() == 1); const auto& result = output.front();
      rapidjson::Document plan; plan.Parse(result.resolvedProductPlan.c_str());
      REQUIRE_FALSE(plan.HasParseError()); REQUIRE(plan["beamCount"].GetUint() == 12);
      REQUIRE(plan["beamTolerance"].GetUint() == UINT32_MAX);
      REQUIRE(plan["fineBeamFactor"].GetUint() == 4);
      if (!frame) {
        if (!replay) plans[phase] = result.resolvedProductPlan;
        else if (!phase) REQUIRE(result.resolvedProductPlan == plans[phase]);
        if (!replay && !phase) firstBeams = result.detections->get_spatial();
        else REQUIRE(result.detections->get_spatial() == firstBeams);
      }
      REQUIRE(result.detections->get_spatial().size() == result.detections->get_nDetections());
      for (const auto beam : result.detections->get_spatial()) REQUIRE((beam >= 1 && beam <= 12));
      detections += result.detections->get_nDetections(); tracks += result.tracks->get_n();
      const auto detectionJson = primaryJson(result.detections->to_calibration_evidence_json(frame));
      const auto trackJson = primaryJson(result.tracks->to_json(frame));
      if (!replay && !phase) {
        primaryDetections.push_back(detectionJson); primaryTracks.push_back(trackJson);
        detectionHashes.push_back(result.detections->primary_sha256());
        trackHashes.push_back(result.tracks->primary_sha256()); exactMaps.push_back(result.map->data);
        exactTracks.push_back(*result.tracks);
      } else {
        REQUIRE(result.map->data == exactMaps.at(frame));
        REQUIRE(result.detections->primary_sha256() == detectionHashes.at(frame));
        REQUIRE(result.tracks->primary_sha256() == trackHashes.at(frame));
        REQUIRE(detectionJson == primaryDetections.at(frame));
        REQUIRE(trackJson == primaryTracks.at(frame));
        REQUIRE(result.tracks->get_n() == exactTracks.at(frame).get_n());
        for (size_t track = 0; track < result.tracks->get_n(); ++track) {
          auto actual = result.tracks->get_current(track), expected = exactTracks.at(frame).get_current(track);
          REQUIRE(actual.get_delay() == expected.get_delay());
          REQUIRE(actual.get_doppler() == expected.get_doppler());
          REQUIRE(actual.get_snr() == expected.get_snr());
        }
      }
      if (replay) {
        REQUIRE_FALSE(result.primaryParityJson.empty());
        if (!phase) parityHashes.push_back(result.primaryParityJson);
        else REQUIRE(result.primaryParityJson == parityHashes.at(frame));
      }
      REQUIRE(result.detectorIntegration); REQUIRE(result.detectorIntegration->cpis == 8);
      if (phase) {
        REQUIRE(result.detectorIntegration->coherent);
        REQUIRE(result.detectorIntegration->coherent->policy == policy);
        REQUIRE(result.resolvedProductPlan.find(detection::coherentResearchPolicyName(policy)) != std::string::npos);
        REQUIRE(detection::annotateIntegration("{}", result.detectorIntegration).find(
          detection::coherentResearchPolicyName(policy)) != std::string::npos);
        phaseReady |= result.detectorIntegration->coherent->banks[0].ready;
        if (gpu) for (const auto& bank : result.detectorIntegration->coherent->banks)
          if (bank.ready) { REQUIRE(bank.gpuReductionExecuted); REQUIRE_FALSE(bank.spatialCpuExecuted); }
        for (auto published : result.detectorIntegration->coherent->publishedDetections) REQUIRE(published == 0);
      } else REQUIRE_FALSE(result.detectorIntegration->coherent);
    }
    REQUIRE(detections > 0); REQUIRE(tracks > 0);
    if (phase) REQUIRE(phaseReady);
  }
}

blah2::pipeline::RadarConfig selectedResidentReplayConfig()
{
  auto config = smallLaneConfig(); config.offlineReplay = true;
  config.accelerationMode = "gpu-resident"; config.stages.detection = config.stages.tracking = false;
  config.arrayReference = true; config.referenceChannels = config.surveillanceChannels = {0, 1, 2, 3, 4};
  config.reference.analysisInterval = 1; config.reference.covarianceSmoothing = 0;
  config.advanced.surveillanceFusionMode = "noise_whitened_beam_bank";
  config.advanced.trackBeforeDetect = true; config.advanced.detectorIntegrationCpis = 8;
  config.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(2, 4, false);
  config.manifoldIdentity.receiverLocation = {40, -75, 100}; config.manifoldIdentity.xAxisBearingDeg = 15;
  CoherentBeamBank::Config geometry; geometry.frequencyHz = 100000000; geometry.beams = 12;
  for (uint32_t channel = 0; channel < 5; ++channel) {
    const double angle = -.4 * pi * channel;
    geometry.positionsM.push_back({.2 * std::cos(angle), .2 * std::sin(angle), 0});
  }
  config.coherentFusion = geometry; config.residentProductTemplate.emplace();
  config.residentProductTemplate->fusion = blah2::pipeline::resolveResidentFusion(geometry,
    blah2::resident::FusionMode::noiseWhitenedRegularPolygon);
  return config;
}

TEST_CASE("selected resident replay template preserves geometry and disabled stages", "[coherent-selector]")
{
  using namespace blah2;
  auto config = selectedResidentReplayConfig(); const auto& spatial = config.residentProductTemplate->fusion;
  REQUIRE(spatial.mode == resident::FusionMode::noiseWhitenedRegularPolygon);
  REQUIRE(spatial.beams == 12); REQUIRE(spatial.radiusM == Catch::Approx(.2).epsilon(1e-15));
  REQUIRE(spatial.elementStepRad == Catch::Approx(-.4 * pi).epsilon(1e-15));
  auto shape = pipeline::makeAmbiguity(config.delayMin, config.delayMax,
    config.dopplerMin, config.dopplerMax, 20000, 2000, true);
  const auto plan = pipeline::resolveRadarPlan(config, *shape, 20000, 100000000, 2000, true);
  REQUIRE(plan.products().integrationCpis == 8);
  REQUIRE(plan.products().integrationMotion == track_before_detect::encodeMotionBins(2, 4, false));
  const auto detector = plan.residentDetector();
  REQUIRE_FALSE(detector.enabled); REQUIRE(detector.integrationCpis == 1); REQUIRE(detector.integrationMotionBins == 0);
  REQUIRE_FALSE(plan.residentTracker(0).enabled);
  REQUIRE(plan.residentTracker(128).capacity == 0);
  auto invalid = *config.coherentFusion; invalid.positionsM[1][0] += .001;
  REQUIRE_THROWS_AS(pipeline::resolveResidentFusion(invalid, spatial.mode), std::invalid_argument);
  invalid = *config.coherentFusion; std::swap(invalid.positionsM[1], invalid.positionsM[2]);
  REQUIRE_THROWS_AS(pipeline::resolveResidentFusion(invalid, spatial.mode), std::invalid_argument);
  invalid = *config.coherentFusion; invalid.positionsM[0][0] = NAN;
  REQUIRE_THROWS_AS(pipeline::resolveResidentFusion(invalid, spatial.mode), std::invalid_argument);
  std::vector<iq::SignalDefinition> definitions{{"selected", 100000000, 20000, 20000, 16}};
  definitions.front().transmitterLocation = std::array<double, 3>{40, -74.9, 150};
  config.accelerationMode = "cpu";
  REQUIRE_THROWS_AS(pipeline::RadarBank(20000, 5, definitions, config), std::invalid_argument);
}

// Explicit physical acceptance only; never part of default CPU CTest. The
// caller chooses a qualified device and applies the host resource gate.
TEST_CASE("qualified selected projection receives prepared frames after private startup",
    "[.physical][coherent-selected-resident-physical]")
{
  using namespace blah2;
  namespace cr = integration::coherent_replay;
  using Experiment = integration::DirectPathCoherentExperiment;
  const char* device = std::getenv("VECTORWARP_TEST_RESIDENT_DEVICE");
  REQUIRE(device); REQUIRE(std::string(device).size() > 0);
  auto config = selectedResidentReplayConfig(); config.accelerationDevice = device;
  config.nativeCafSelectedProjectionOnly = true;
  std::vector<iq::SignalDefinition> definitions{{"selected", 100000000, 20000, 20000, 16}};
  definitions.front().transmitterLocation = std::array<double, 3>{40, -74.9, 150};
  definitions.front().frontendPlan = std::make_shared<const iq::FrontendPlan>(100000000, 20000, 5,
    definitions.front(), false, config.referenceChannels, config.surveillanceChannels);
  // Missing backend must refuse before any observer or host substitute runs.
  auto missing = config; missing.accelerationDevice = "invalid-resident-device-for-negative-test";
  REQUIRE_THROWS(pipeline::RadarBank(20000, 5, definitions, missing));
  const auto reapDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!gpu_worker_lifetime::replacementAvailable() && std::chrono::steady_clock::now() < reapDeadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  REQUIRE(gpu_worker_lifetime::replacementAvailable());
  // Exercise the recording-backed ingress used by the physical benchmark,
  // not just the observer: selected-only output intentionally has no maps.
  char directory[] = "/tmp/vectorwarp-selected-resident-XXXXXX"; REQUIRE(mkdtemp(directory));
  const auto path = std::filesystem::path(directory) / "capture.blah2iq";
  RecordingBlockMetadata metadata;
  metadata.receiverDetailsJson = "{\"identity\":\"selected-resident-fixture\"}";
  metadata.perChannelGainDb.assign(5, 10); metadata.gainProvenance = "sample-aligned-readback";
  metadata.context.referenceMode = "array_eigenbeam";
  metadata.context.referenceChannels = metadata.context.surveillanceChannels = {0, 1, 2, 3, 4};
  metadata.context.coherent = true;
  metadata.context.configurationSha256 = std::string(64, 'a'); metadata.context.codeSha256 = std::string(64, 'b');
  const auto acquisitionJson = acquisition::serialize(&metadata, "Kraken", 5, 20000, 100000000,
    17, 0, 4000, true, {{1, 0, 2000, 0, 2000}, {2, 2000, 2000, 0, 2000}});
  { RecordingWriter writer(path, {5, 20000, 100000000, 0, "blah2", acquisitionJson});
    for (uint32_t cpi = 0; cpi < 2; ++cpi) {
      const auto input = signal("selected", 100000000, 20000, 1, 5, 2000, 8, 30, 971 + cpi);
      writer.append(input.samples.channels);
    }
    writer.close(); }
  std::ifstream file(path, std::ios::binary); const std::string bytes(std::istreambuf_iterator<char>(file), {});
  Sha256 rawHash; rawHash.update(bytes.data(), bytes.size()); const auto sourceHash = rawHash.finishBytes();
  Sha256 rfHash; rfHash.update(acquisitionJson.data(), acquisitionJson.size()); const auto acquisitionHash = rfHash.finishBytes();
  ReplayOptions options; options.channels = 5; options.sampleRate = 20000; options.frequency = 100000000;
  options.expectedRecordingSha256 = acquisition::digest(bytes);
  RecordingReader recording(path, options); const auto& recorded = recording.provenance();
  REQUIRE(recorded.acquisitionIntegrityValid); REQUIRE(recorded.acquisitionHashTrusted);
  Experiment::Config request; request.channelIds = {0, 1, 2, 3, 4}; request.anchorChannelId = 0;
  request.selectedBeamProjection = true; request.declaredSpatialTrials = 12;
  request.temporal.beamCount = request.fallbackBeamCount = 12; request.fallbackBeamTolerance = 0;
  request.temporal.maximumCpis = 8; request.temporal.minimumCoherence = 0;
  request.temporal.delayMotionBins = 2; request.temporal.dopplerMotionBins = 4;
  request.temporal.refineDopplerPhase = true; request.temporal.cpiHopSeconds = .1;
  request.temporal.sourceDomain = {true, 3, 5};
  cr::ExperimentReader experiment(request);
  IqBlock pilotSource;
  pipeline::RadarBank bank(20000, 5, definitions, config); uint32_t calls = 0;
  bank.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
    ++calls;
    REQUIRE(view.processingBackendIdentity.rfind("canonical-caf-v1:vulkan-resident:", 0) == 0);
    REQUIRE(view.selectedProjectionOnly); REQUIRE(view.maps.empty());
    REQUIRE(view.publicationSequence == calls);
    REQUIRE(view.referenceWeights.size() == 5); REQUIRE(view.directPathPilot);
    // Independent post-Prepared reconstruction proves moving the original
    // pilot before Prepared did not consume a mutable/stale worker reference.
    std::vector<std::complex<double>> pilotReference(2000), pilotAnchor(2000);
    for (size_t sample = 0; sample < 2000; ++sample) {
      pilotAnchor[sample] = pilotSource[0][sample];
      for (size_t channel = 0; channel < 5; ++channel)
        pilotReference[sample] += std::conj(view.referenceWeights[channel]) *
          std::complex<double>(pilotSource[channel][sample]);
    }
    const auto expectedPilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
      IqSampleView{pilotReference.data(), pilotReference.size()}, IqSampleView{pilotAnchor.data(), pilotAnchor.size()});
    REQUIRE(expectedPilot); REQUIRE(std::abs(*expectedPilot - *view.directPathPilot) < 1e-12);
    REQUIRE(CoherentBeamBank::selectedReferenceGauge(view.referenceWeights, 0));
    REQUIRE(view.beamCount == 12); REQUIRE(view.selectedComplex); REQUIRE(view.fused);
    REQUIRE(view.integrationMotionBins == track_before_detect::encodeMotionBins(2, 4, false));
    REQUIRE(view.beamIds.size() == size_t(view.fused->rows()) * view.fused->cols());
    for (uint32_t row = 0; row < view.fused->rows(); ++row) for (uint32_t col = 0; col < view.fused->cols(); ++col) {
      const auto beam = view.beamIds[size_t(row) * view.fused->cols() + col];
      REQUIRE(beam >= 1); REQUIRE(beam <= 12);
      REQUIRE(std::norm(view.selectedComplex->data[row][col]) ==
        Catch::Approx(std::norm(view.fused->data[row][col])).epsilon(1e-12).margin(1e-24));
    }
    cr::Sidecar source; source.captureEpoch = source.gainCalibrationEpoch = recorded.epoch;
    source.firstSample = view.captureFirstSample; source.endSample = view.captureEndSample;
    source.sampleRateHz = 20000; source.tuningHz = 100000000; source.actualGainDb = recorded.perChannelGainDb;
    source.sourceHash = sourceHash; source.rfHash = acquisitionHash;
    source.identity.logicalFrame = source.identity.generation = source.identity.consumedSequence = calls;
    const auto rates = experiment.appendAll(view, source, recorded);
    REQUIRE(rates.size() == 1); INFO(rates.front().admission.coherentUnavailable);
    REQUIRE(rates.front().admission.coherent); REQUIRE(rates.front().measuredPilot);
    REQUIRE(rates.front().result.banks.front().ready == (calls >= 2));
    REQUIRE(rates.front().canonicalSource->referenceGaugeIdentity == view.referenceGaugeIdentity);
    REQUIRE(rates.front().source.firstSample == uint64_t(calls - 1) * 2000);
    REQUIRE(rates.front().source.endSample == uint64_t(calls) * 2000);
  });
  bank.prepareStartup(); REQUIRE(calls == 0);
  for (uint32_t cpi = 0; cpi < 2; ++cpi) {
    IqBlock raw; REQUIRE(recording.read(raw));
    pilotSource = raw;
    iq::SignalBlock input{"selected", 100000000, {std::move(raw), uint64_t(cpi) * 2000, true, 1, 0},
      definitions.front().frontendPlan};
    const auto output = bank.process({std::move(input)}, pipeline::LiveTemporalIdentity{
      0, 17, true, recorded.perChannelGainDb, cpi + 1u, 0,
      std::array<uint64_t, 2>{uint64_t(cpi) * 2000, uint64_t(cpi + 1) * 2000}});
    REQUIRE(output.size() == 1); REQUIRE(output.front().clutterGpuExecuted); REQUIRE(output.front().ambiguityGpuExecuted);
    const auto& timing = output.front().inputProcessing;
    REQUIRE(timing.resident.available); REQUIRE(timing.resident.workerEnvelopeMs > 0);
    REQUIRE(timing.resident.batchCount > 0); REQUIRE(timing.resident.batchCapacity > 0);
    REQUIRE(timing.resident.mapImportBytes == 0); REQUIRE(timing.resident.mapImportMs == 0);
    REQUIRE(timing.resident.pilotMs > 0); REQUIRE(timing.nativeObserverMs > 0);
    REQUIRE(timing.pilotAnchorMs == timing.resident.pilotMs);
    for (const auto ms : timing.resident.workerHostMs) { REQUIRE(std::isfinite(ms)); REQUIRE(ms >= 0); }
    for (const auto ms : timing.resident.productGpuMs) { REQUIRE(std::isfinite(ms)); REQUIRE(ms >= 0); }
    REQUIRE(output.front().detections->get_nDetections() == 0); REQUIRE(output.front().tracks->get_n() == 0);
  }
  REQUIRE(calls == 2);
  std::filesystem::remove_all(directory);
}

TEST_CASE("independent illuminators produce independent radar products")
{
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  constexpr uint32_t captureRate = 40000, outputRate = 20000;
  constexpr std::size_t channels = 5, samples = 2000;
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"lower", 100000000, 10000, outputRate, 16},
    {"upper", 101000000, 10000, outputRate, 16}};
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.pfa = .001; config.guardCells = 1; config.trainingCells = 4;
  config.minimumDelay = 3; config.minimumDopplerHz = 5;
  config.centroidRadius = 2;
  config.trackerM = 1; config.trackerN = 1; config.trackerDelete = 2;
  config.trackerMinimumSnrDb = -100;
  config.laneWorkers = 1;
  config.arrayReference = true;
  config.referenceChannels = {0, 1, 2, 3, 4};
  config.surveillanceChannels = {0, 1, 2, 3, 4};
  config.reference.analysisSamples = 512;
  config.reference.analysisInterval = 1;
  config.reference.covarianceSmoothing = 0;
  blah2::multi_illuminator::MultiIlluminatorRadar radar(
    captureRate, channels, definitions, config);

  std::vector<blah2::channelizer::IlluminatorOutput> input;
  input.push_back(signal("lower", 100000000, outputRate, 2,
    channels, samples, 8, 30, 41));
  input.push_back(signal("upper", 101000000, outputRate, 2,
    channels, samples, 13, -40, 99));
  auto frames = radar.process(std::move(input));
  REQUIRE(frames.size() == 2);
  REQUIRE(frames[0].illuminatorId == "lower");
  REQUIRE(frames[1].illuminatorId == "upper");
  REQUIRE(frames[0].sampleRateHz == outputRate);
  REQUIRE(frames[0].endInputSample == (samples - 1) * 2);

  const auto lower = strongest(*frames[0].map);
  const auto upper = strongest(*frames[1].map);
  REQUIRE(std::abs(lower.first - 8) <= 1);
  REQUIRE(std::abs(lower.second - 30) <= 10);
  REQUIRE(std::abs(upper.first - 13) <= 1);
  REQUIRE(std::abs(upper.second + 40) <= 10);
  REQUIRE(frames[0].detections->get_nDetections() > 0);
  REQUIRE(frames[1].detections->get_nDetections() > 0);
  REQUIRE(frames[0].tracks->get_n() > 0);
  REQUIRE(frames[1].tracks->get_n() > 0);
  for (const auto& frame : frames) {
    const auto& diagnostics = frame.trackerDiagnostics;
    REQUIRE_FALSE(diagnostics.noOp);
    REQUIRE(diagnostics.detections == frame.detections->get_nDetections());
    REQUIRE(diagnostics.tracksBefore == 0);
    REQUIRE(diagnostics.tracksAfter == frame.tracks->get_n());
    REQUIRE(diagnostics.initiated == frame.tracks->get_n());
    REQUIRE(diagnostics.birthCandidates == diagnostics.detections);
  }
}

TEST_CASE("startup preparation leaves first real lane products and epochs unchanged")
{
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"lower", 99000000, 10000, 20000, 16},
    {"middle", 100000000, 10000, 20000, 16},
    {"upper", 101000000, 10000, 20000, 16}};
  for (bool arrayReference : {false, true}) {
    blah2::multi_illuminator::RadarConfig config;
    config.cpiSeconds = .1;
    config.delayMin = -2; config.delayMax = 20;
    config.dopplerMin = -100; config.dopplerMax = 100;
    config.clutterDelayMin = -2; config.clutterDelayMax = 4;
    config.guardCells = 1; config.trainingCells = 4;
    config.centroidRadius = 2;
    config.laneWorkers = 1;
    config.arrayReference = arrayReference;
    config.referenceChannel = 0;
    config.referenceChannels = {0, 1, 2};
    config.surveillanceChannels = arrayReference ?
      std::vector<uint32_t>{0, 1, 2} : std::vector<uint32_t>{1};
    config.reference.analysisSamples = 256;
    config.reference.covarianceSmoothing = .8;
    blah2::multi_illuminator::MultiIlluminatorRadar clean(40000, 3, definitions, config);
    blah2::multi_illuminator::MultiIlluminatorRadar warmed(40000, 3, definitions, config);
    warmed.prepareStartup();
    warmed.prepareStartup(); // No input/state is admitted by a repeated call.
    std::vector<blah2::channelizer::IlluminatorOutput> input;
    for (std::size_t lane = 0; lane < definitions.size(); ++lane)
      input.push_back(signal(definitions[lane].id, definitions[lane].frequencyHz,
        20000, 2, 3, 2000, 8, 30, 41 + lane));
    const auto expected = clean.process(input);
    const auto actual = warmed.process(std::move(input));
    REQUIRE(actual.size() == expected.size());
    for (std::size_t lane = 0; lane < actual.size(); ++lane) {
      REQUIRE(actual[lane].map->data == expected[lane].map->data);
      REQUIRE(actual[lane].firstInputSample == expected[lane].firstInputSample);
      REQUIRE(actual[lane].endInputSample == expected[lane].endInputSample);
      REQUIRE(actual[lane].detections->to_json(1234) == expected[lane].detections->to_json(1234));
      REQUIRE(actual[lane].tracks->to_json(1234) == expected[lane].tracks->to_json(1234));
    }
    REQUIRE_THROWS_AS(warmed.prepareStartup(), std::logic_error);
  }
}

TEST_CASE("canonical temporal products refuse an unintegrated alternate route")
{
  for(const uint32_t depth:{2u,4u,8u}){
    blah2::pipeline::ProductConfig config;
    config.stages.tracking=false;config.integrationCpis=depth;
    blah2::pipeline::ProductStages products{blah2::pipeline::RadarPlan(config)};
    auto map=std::make_unique<Map<std::complex<double>>>(3,16);
    REQUIRE_THROWS_AS(products.process(map,{1,0,2000,100,true},false),std::logic_error);
  }
}

TEST_CASE("single CPI detector identity shares exact continuity and reset clock")
{
  blah2::detection::DetectorEvidenceClock clock;
  bool changed=false;
  REQUIRE(clock.observe(11,100,200,true,changed));
  REQUIRE_FALSE(changed);
  const auto first=clock.current();
  REQUIRE(Detection::valid_evidence(first));
  REQUIRE(first.depth==1);
  REQUIRE(first.newestSequence==1);
  REQUIRE(clock.observe(11,200,300,true,changed));
  REQUIRE(clock.current().newestSequence==2);
  REQUIRE(clock.current().epoch==first.epoch);
  REQUIRE(clock.observe(11,200,300,true,changed,true));
  REQUIRE_FALSE(changed);
  REQUIRE(clock.current().newestSequence==2);
  REQUIRE(clock.observe(11,400,500,true,changed));
  REQUIRE(changed);
  REQUIRE(clock.current().newestSequence==1);
  REQUIRE(clock.current().epoch==first.epoch+1);
  REQUIRE_FALSE(clock.observe(11,500,600,false,changed));
  REQUIRE_FALSE(Detection::valid_evidence(clock.current()));
  REQUIRE(clock.observe(12,0,100,true,changed));
  REQUIRE(clock.current().newestSequence==1);
  REQUIRE(clock.current().epoch==first.epoch+2);
  blah2::pipeline::ProductConfig config;config.stages={false,true,false};
  config.guard=1;config.train=2;config.minimumDoppler=0;
  blah2::pipeline::ProductStages products{blah2::pipeline::RadarPlan(config)};
  auto map=std::make_unique<Map<std::complex<double>>>(1,16);
  map->doppler.push_back(0);
  for(int column=0;column<16;++column){map->delay.push_back(column);map->data[0][column]={1,0};}
  map->set_metrics();
  auto known=products.process(map,{1,0,100,100,true});
  REQUIRE(known.detections->get_nDetections()==0);
  rapidjson::Document identity;identity.Parse(known.detections->to_json(100).c_str());
  REQUIRE(identity.HasMember("evidence_identity"));
  REQUIRE(std::string(identity["evidence_identity"]["newest_sequence_exact"].GetString())=="1");
  auto duplicate=products.process(map,{1,0,100,100,true});
  REQUIRE(duplicate.detections->to_json(100)==known.detections->to_json(100));
  auto unavailable=products.process(map,{1,100,200,200,false});
  identity.Parse(unavailable.detections->to_json(200).c_str());
  REQUIRE_FALSE(identity.HasMember("evidence_identity"));
  REQUIRE(unavailable.detections->get_evidence().empty());
}

TEST_CASE("detector raw support admission resets every overlapping or gapped CPI")
{
  for(const uint64_t hop:{1u,50u,99u,100u,101u}) {
    blah2::detection::DetectorEvidenceClock clock;
    bool changed=false;
    for(uint64_t frame=0;frame<10;++frame) {
      REQUIRE(clock.observe(7,frame*hop,frame*hop+100,true,changed));
      CHECK(changed==(frame!=0&&hop!=100));
      CHECK(clock.current().newestSequence==(hop==100?frame+1:1));
      CHECK(std::string(clock.resetReason())==(frame==0||hop==100?"none":
        hop<100?"raw_cpi_overlap":"raw_cpi_gap"));
    }
  }
  // The product owner, not just the helper, must propagate resets to all
  // configured power depths before tracker confirmation can consume evidence.
  for(const uint32_t depth:{1u,2u,4u,8u}) {
    blah2::pipeline::ProductConfig config;config.stages={false,true,false};
    config.integrationCpis=depth;config.guard=1;config.train=2;config.minimumDoppler=0;
    blah2::pipeline::ProductStages products{blah2::pipeline::RadarPlan(config)};
    auto map=std::make_unique<Map<std::complex<double>>>(1,16);map->doppler.push_back(0);
    for(int column=0;column<16;++column){map->delay.push_back(column);map->data[0][column]={1,0};}
    map->set_metrics();
    for(uint64_t frame=0;frame<10;++frame) {
      const auto result=products.process(map,{7,frame*50,frame*50+100,100+frame,true});
      if(depth==1){CHECK(products.singleCpiEvidence().newestSequence==1);continue;}
      REQUIRE(result.integration);CHECK(result.integration->window.newestSequence==1);
      CHECK(result.integration->availableCpis==1);
      CHECK(std::string(result.integration->rawSupportResetReason)==(frame?"raw_cpi_overlap":"none"));
    }
  }
}

TEST_CASE("direct and channelized ingress share canonical products and disabled stages")
{
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  using namespace blah2;
  constexpr uint32_t captureRate = 40000, rate = 20000, samples = 2000;
  constexpr uint64_t frequency = 100000000;
  std::vector<iq::SignalDefinition> definitions{
    {"canonical", frequency, 10000, rate, 16}};
  definitions.front().frontendPlan = std::make_shared<const iq::FrontendPlan>(
    frequency, captureRate, 2, definitions.front(), true, std::vector<uint32_t>{0}, std::vector<uint32_t>{1});
  const std::vector<pipeline::Stages> selections{
    {true, true, true}, {false, true, true},
    {true, true, false}, {false, false, false}};
  for (const auto selected : selections) for (const auto depth : {1u, 2u, 4u, 8u})
      for (const bool doubleInput : {false, true}) for (const bool privateControls : {false,true}) {
    if(privateControls&&(!selected.clutter||!selected.detection||!selected.tracking||doubleInput))continue;
    CAPTURE(selected.clutter, selected.detection, selected.tracking, depth, doubleInput, privateControls);
    auto config = smallLaneConfig();
    config.stages = selected;
    config.offlineReplay = true;
    config.borrowedClutter = false;
    config.accelerationMode = "cpu";
    config.trackerMinimumSnrDb = -100;
    if(privateControls)config.pfa=1e-6;
    // Preserve the same initiation threshold while admitting the requested
    // disjoint temporal support's minimum deletion horizon.
    config.trackerDelete = std::max(config.trackerDelete, depth - 1);
    config.advanced.detectorIntegrationCpis = depth;
    config.advanced.trackBeforeDetect = depth > 2;
    config.advanced.detectorIntegrationMotionBins = depth > 2 ?
      track_before_detect::encodeMotionBins(1, 1, false) : 0;
    pipeline::RadarBank bank(captureRate, 2, definitions, config);
    auto liveConfig = config; liveConfig.offlineReplay = false;
    pipeline::RadarBank liveBank(captureRate, 2, definitions, liveConfig);
    channelizer::IlluminatorChannelizerBank ingress(frequency, captureRate, 2, definitions);
    IqData reference(samples), surveillance(samples);
    std::vector<IqData*> channels{&surveillance};
    auto ambiguity = pipeline::makeAmbiguity(config.delayMin, config.delayMax,
      config.dopplerMin, config.dopplerMax, rate, samples, true);
    std::vector<Ambiguity*> processors{ambiguity.get()};
    pipeline::RawIqStages frontend({config.clutterDelayMin, config.clutterDelayMax,
      samples, 1, 1, false, config.reference});
    pipeline::ProductStages products(pipeline::resolveRadarPlan(
      config, *ambiguity, rate, frequency, samples));
    char observerDirectory[] = "/tmp/vectorwarp-plan-parity-XXXXXX";
    REQUIRE(mkdtemp(observerDirectory));
    qualification_observer::Config observed;
    observed.directory = observerDirectory; observed.summaryOnly = true;
    observed.maxMapCells = 4194304;
    bank.setQualificationObserver(std::make_shared<qualification_observer::Observer>(observed, true, true));
    Noncoherent fusion;
    uint64_t epoch = 1;
    const uint64_t cycle = privateControls?2*depth:std::max(2u, depth);
    for (uint64_t frame = 0; frame < 2 * cycle; ++frame) {
      // Reach every requested bank, then skip three CPIs and repeat warm-up.
      const uint64_t phase = frame % cycle;
      const uint64_t first = (frame + (frame >= cycle ? 3 : 0)) * samples * 2;
      if (frame == cycle) {
        frontend.resetReference(); products.reset("input_discontinuity"); ++epoch;
      }
      auto wideband = signal("canonical", frequency, captureRate, 1, 2,
        samples * 2, 16, 30, 170 + uint32_t(frame));
      if(privateControls){
        IqData a(samples*2),b(samples*2);
        const double trials=depth>2?2*track_before_detect::trialCount(depth,
          config.advanced.detectorIntegrationMotionBins):(depth==2?2:1);
        const double alpha=detection::integrated_cfar::alpha(config.pfa/trials,
          2*config.trainingCells,depth);
        const startup::Target target{32,30,double(captureRate),16*std::sqrt(alpha),{{0,0},{1,0}}};
        startup::fillTargetIq({&a,&b},samples*2,uint32_t(phase),target,phase>=depth);
        for(size_t channel=0;channel<2;++channel){
          const auto& values=(channel?b:a).view_data();
          for(size_t sample=0;sample<values.size();++sample)
            wideband.samples.channels[channel][sample]=std::complex<float>(values[sample]);
        }
      }
      auto blocks = ingress.process(wideband.samples.channels, first);
      REQUIRE(blocks.size() == 1);
      auto& block = blocks.front().samples;
      REQUIRE(block.channels.front().size() == samples);
      if (doubleInput) {
        using Storage = std::vector<std::vector<std::complex<double>>>;
        Storage precise(block.channels.size());
        for (size_t channel = 0; channel < precise.size(); ++channel)
          for (const auto value : block.channels[channel])
            precise[channel].emplace_back(std::nextafter(double(value.real()), INFINITY),
              std::nextafter(double(value.imag()), -INFINITY));
        auto storage = std::make_shared<const Storage>(std::move(precise));
        iq::BorrowedSamples::DoubleChannels views;
        for (const auto& channel : *storage) views.emplace_back(channel.data(), channel.size());
        block.borrowed = iq::BorrowedSamples{storage, std::move(views)};
        block.channels.clear();
      }
      // The one-lane path consumes the identical normalized samples, without
      // inheriting any channelizer/receiver identity or a different DSP graph.
      auto assignNormalized = [](IqData& target, const auto& input) {
        auto& output = target.resize_for_write(samples);
        for (uint32_t index = 0; index < samples; ++index) output[index] = input[index];
      };
      block.visitChannel(0, [&](const auto& view) { assignNormalized(reference, view); });
      block.visitChannel(1, [&](const auto& view) { assignNormalized(surveillance, view); });
      REQUIRE(pipeline::processFrontend(frontend, nullptr, reference, channels,
        processors, selected.clutter, false));
      std::unique_ptr<Map<std::complex<double>>> directMap;
      pipeline::fuseMaps({ambiguity->result()}, fusion, nullptr, directMap);
      const uint64_t end = block.firstInputSample + uint64_t(samples) * 2;
      const auto timestamp = detection::signalTimeMilliseconds(end, captureRate);
      auto direct = products.process(directMap,
        {epoch, block.firstInputSample, end, timestamp, true});
      const auto actual = bank.process(blocks, pipeline::LiveTemporalIdentity{timestamp, epoch, true, {}});
      const auto live = liveBank.process(blocks, pipeline::LiveTemporalIdentity{timestamp, epoch, true, {}});
      REQUIRE(actual.size() == 1);
      REQUIRE(live.size() == 1);
      const auto& lane = actual.front();
      REQUIRE(lane.trackerDiagnostics.noOp==products.tracker.frame_diagnostics().noOp);
      for(const auto& field:trackerDiagnosticFields) {
        CAPTURE(field.name);
        REQUIRE(lane.trackerDiagnostics.*field.member==products.tracker.frame_diagnostics().*field.member);
        REQUIRE(lane.trackerDiagnostics.*field.member==live.front().trackerDiagnostics.*field.member);
      }
      REQUIRE(lane.map->data == live.front().map->data);
      REQUIRE(lane.firstInputSample == live.front().firstInputSample);
      REQUIRE(lane.endInputSample == live.front().endInputSample);
      REQUIRE(bool(lane.detectorIntegration) == bool(live.front().detectorIntegration));
      if (lane.detectorIntegration) {
        REQUIRE(lane.detectorIntegration->ready == live.front().detectorIntegration->ready);
        REQUIRE(lane.detectorIntegration->window.supportSequences() ==
          live.front().detectorIntegration->window.supportSequences());
      }
      if (selected.detection)
        REQUIRE(lane.detections->to_json(timestamp) == live.front().detections->to_json(timestamp));
      if (selected.tracking)
        REQUIRE(lane.tracks->to_json(timestamp) == live.front().tracks->to_json(timestamp));
      REQUIRE(lane.inputProcessing.widenedSamples == (doubleInput ? 0 : 2 * samples));
      REQUIRE(lane.inputProcessing.copiedSamples == (doubleInput ? 2 * samples : 0));
      REQUIRE(lane.map->data == directMap->data);
      REQUIRE(lane.resolvedProductPlan == products.planIdentity());
      REQUIRE(lane.resolvedProductPlan == live.front().resolvedProductPlan);
      REQUIRE(lane.resolvedFrontendPlan == definitions.front().frontendPlan->identity());
      REQUIRE(lane.resolvedFrontendPlan == live.front().resolvedFrontendPlan);
      REQUIRE(lane.map->delay == directMap->delay);
      REQUIRE(lane.map->doppler == directMap->doppler);
      REQUIRE(lane.detectionEnabled == selected.detection);
      REQUIRE(lane.trackingEnabled == selected.tracking);
      REQUIRE(lane.clutterCpuExecuted == selected.clutter);
      REQUIRE(lane.ambiguityCpuExecuted);
      REQUIRE_FALSE(lane.clutterGpuExecuted);
      REQUIRE_FALSE(lane.ambiguityGpuExecuted);
      REQUIRE_FALSE(lane.residentProducts);
      REQUIRE(bool(lane.detectorIntegration) == (selected.detection && depth > 1));
      REQUIRE(bool(lane.detectorIntegration) == bool(direct.integration));
      if (direct.integration) {
        REQUIRE(lane.detectorIntegration->cpis == depth);
        REQUIRE(std::string(lane.detectorIntegration->backend) == "cpu");
        REQUIRE(lane.detectorIntegration->availableCpis == std::min<uint64_t>(phase + 1,depth));
        REQUIRE(lane.detectorIntegration->ready == direct.integration->ready);
        REQUIRE(lane.detectorIntegration->availableCpis == direct.integration->availableCpis);
        REQUIRE(lane.detectorIntegration->window.epoch == direct.integration->window.epoch);
        REQUIRE(lane.detectorIntegration->window.newestSequence == phase + 1);
        REQUIRE(lane.detectorIntegration->window.supportSequences() ==
          direct.integration->window.supportSequences());
        REQUIRE(lane.detectorIntegration->ready == (depth > 2 || phase >= 1));
        REQUIRE(lane.detectorIntegration->firstInputSample == direct.integration->firstInputSample);
        REQUIRE(lane.detectorIntegration->endInputSample == end);
        if (depth > 2) {
          REQUIRE(lane.detectorIntegration->evidence);
          REQUIRE(direct.integration->evidence);
          REQUIRE(lane.detectorIntegration->evidence->currentMap->data ==
            direct.integration->evidence->currentMap->data);
          for (size_t index = 0; index < 4; ++index) {
            const auto& actualBank = lane.detectorIntegration->evidence->banks[index];
            const auto& directBank = direct.integration->evidence->banks[index];
            const uint32_t bankDepth = index < 2 ? 2 : 1u << index;
            REQUIRE(actualBank.depth == bankDepth);
            REQUIRE(actualBank.ready == (bankDepth <= depth && bankDepth <= phase + 1));
            REQUIRE(actualBank.ready == directBank.ready);
            if (!actualBank.ready) continue;
            REQUIRE(actualBank.window.epoch == directBank.window.epoch);
            REQUIRE(actualBank.window.newestSequence == phase + 1);
            REQUIRE(actualBank.window.supportSequences() == directBank.window.supportSequences());
            REQUIRE(actualBank.map->data == directBank.map->data);
            REQUIRE(actualBank.validCells == directBank.validCells);
            for (uint32_t age = 0; age < bankDepth; ++age)
              REQUIRE(actualBank.window.sequences[age] == phase + 1 - age);
          }
        }
      }
      if (selected.detection)
      {
        REQUIRE(lane.detections->to_json(1) == direct.detections->to_json(1));
        rapidjson::Document identity;identity.Parse(lane.detections->to_json(1).c_str());
        REQUIRE(identity.HasMember("evidence_identity"));
        REQUIRE(std::string(identity["evidence_identity"]["newest_sequence_exact"].GetString())==std::to_string(phase+1));
        for(const auto& evidence:lane.detections->get_evidence())REQUIRE(Detection::valid_evidence(evidence));
        if(depth==1)for(const auto& evidence:lane.detections->get_evidence())REQUIRE(evidence.depth==1);
      }
      else REQUIRE(lane.detections->get_nDetections() == 0);
      if (selected.tracking)
        REQUIRE(lane.tracks->to_json(1) == direct.tracks->to_json(1));
      else REQUIRE(lane.tracks->get_n() == 0);
      if(privateControls){
        if(phase<depth){REQUIRE(lane.detections->get_nDetections()==0);REQUIRE(lane.tracks->get_n()==0);}
        if(phase+1==cycle){REQUIRE(lane.detections->get_nDetections()>0);REQUIRE(lane.tracks->get_n()>0);}
      }
    }
    std::ifstream observations(std::filesystem::path(observerDirectory) / "coherent-observer.jsonl");
    std::string row; uint64_t observedFrames = 0;
    while (std::getline(observations, row)) {
      rapidjson::Document value; value.Parse(row.c_str());
      REQUIRE_FALSE(value.HasParseError());
      REQUIRE(std::string(value["resolved_product_plan"].GetString()) == products.planIdentity());
      if (std::string(value["stage"].GetString()) == "products") ++observedFrames;
    }
    REQUIRE(observedFrames == 2 * cycle);
    std::filesystem::remove_all(observerDirectory);
  }
}

TEST_CASE("private qualification stimulus is deterministic bounded and separate from noise control")
{
  using namespace blah2;
  IqData reference(256),surveillance(256),controlReference(256),controlSurveillance(256);
  startup::Target target{16,30,20000,32,{{0,0},{1,0}}};
  startup::fillTargetIq({&reference,&surveillance},256,0,target,true);
  startup::fillTargetIq({&controlReference,&controlSurveillance},256,0,target,false);
  REQUIRE(reference.view_data()==controlReference.view_data());
  REQUIRE(surveillance.view_data()!=controlSurveillance.view_data());
  const auto saved=surveillance.get_data();
  startup::fillTargetIq({&reference,&surveillance},256,0,target,true);
  REQUIRE(surveillance.view_data()==saved);
  for(const auto value:saved){REQUIRE(std::isfinite(value.real()));REQUIRE(value.real()==double(float(value.real())));}
  target.amplitude=4097;
  REQUIRE_THROWS_AS(startup::fillTargetIq({&reference,&surveillance},256,0,target,true),std::invalid_argument);
  target.amplitude=32;target.delay=64;
  REQUIRE_THROWS_AS(startup::fillTargetIq({&reference,&surveillance},256,0,target,true),std::invalid_argument);
}

TEST_CASE("canonical capture topology resolves recorded roles independently of receiver")
{
  using namespace blah2::capture_topology;
  for (const auto* type : {"Kraken", "Usrp", "RspDuo", "HackRF"}) {
    REQUIRE(adapter(type).coherent == (std::string(type) != "HackRF"));
    Request request;
    request.channelCount = 5;
    request.referenceChannels = std::vector<uint32_t>{3};
    auto dedicated = resolve(request);
    REQUIRE(dedicated.referenceChannel == 3);
    REQUIRE(dedicated.surveillanceChannels == std::vector<uint32_t>{0, 1, 2, 4});
    request.referenceChannel = 0;
    REQUIRE_THROWS_AS(resolve(request), std::invalid_argument);
    request.referenceMode = "array_eigenbeam";
    request.referenceChannels = std::vector<uint32_t>{4, 1, 3, 0, 2};
    request.coherent = true; // recording's declared topology, not live adapter
    const auto array = resolve(request);
    REQUIRE(array.referenceChannels == std::vector<uint32_t>{0, 1, 2, 3, 4});
    REQUIRE(array.surveillanceChannels == array.referenceChannels);
    request.coherent = adapter(type).coherent;
    if (std::string(type) == "HackRF") REQUIRE_THROWS_AS(resolve(request), std::invalid_argument);
    else REQUIRE_NOTHROW(resolve(request));
    request.coherent = true;
    request.referenceChannels = std::vector<uint32_t>{0, 0};
    REQUIRE_THROWS_AS(resolve(request), std::invalid_argument);
  }
}

TEST_CASE("canonical coherent observation and publication require replay and bind their exact policy")
{
  using namespace blah2::pipeline;
  ProductConfig config;
  REQUIRE_FALSE(config.coherentIntegration.enabled);
  config.integrationCpis = 8;
  config.integrationMotion = track_before_detect::encodeMotionBins(0, 0);
  config.stages.tracking = false;
  const RadarPlan power(config);
  REQUIRE_THROWS_AS(blah2::detection::parseCoherentResearchPolicy("automatic"), std::invalid_argument);
  config.coherentIntegration.enabled = true;
  const RadarPlan coherent(config);
  REQUIRE(power.identity() != coherent.identity());
  REQUIRE_THROWS_AS(ProductStages(coherent), std::invalid_argument);
  REQUIRE_NOTHROW(ProductStages(coherent, true));
  ProductStages products(coherent, true);
  bool workerCreated = false;
  REQUIRE_THROWS_AS(products.prepareTemporal({}, {},
    [&](const auto&, const auto&) -> std::unique_ptr<blah2::temporal_gpu::Session> {
      workerCreated = true; return {};
    }), std::invalid_argument);
  REQUIRE_FALSE(workerCreated);
  REQUIRE_FALSE(products.temporalAccelerated());
  REQUIRE(products.planIdentity() == coherent.identity());
  auto channelized = config; channelized.delaySampleRateHz = 20000;
  REQUIRE(RadarPlan(channelized).identity() != coherent.identity());
  channelized.heterodyneCenterHz = 137;
  REQUIRE(RadarPlan(channelized).identity() != RadarPlan(config).identity());
  auto phaseOrigin = config; phaseOrigin.localDftPhaseOriginTwiceSamples = 1234;
  REQUIRE(RadarPlan(phaseOrigin).identity() != RadarPlan(config).identity());
  config.coherentIntegration.minimumCoherence = .8;
  REQUIRE(RadarPlan(config).identity() != coherent.identity());
  auto spatialPfa = config; spatialPfa.beamCount = 12;
  spatialPfa.coherentIntegration.upstreamSpatialTrials = 12;
  REQUIRE(RadarPlan(spatialPfa).identity() != RadarPlan(config).identity());
  auto differentSpatialPfa = spatialPfa; differentSpatialPfa.coherentIntegration.upstreamSpatialTrials = 6;
  REQUIRE(RadarPlan(differentSpatialPfa).identity() != RadarPlan(spatialPfa).identity());
  REQUIRE(ProductStages(RadarPlan(spatialPfa), true).config().coherentIntegration.upstreamSpatialTrials == 12);
  config.integrationCpis = 1;
  REQUIRE_THROWS_AS(RadarPlan(config), std::invalid_argument);
  config.integrationCpis = 8;
  config.integrationMotion = track_before_detect::encodeMotionBins(0, 0, true);
  config.delayDriftPerHz = track_before_detect::delayDriftPerHz(1200000, 509000000);
  // This is the CAF baseband center, not the RF carrier used to derive drift.
  config.heterodyneCenterHz = 0;
  config.delaySampleRateHz = 1200000;
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config), true));
  const auto integerPolicy = RadarPlan(config).identity();
  config.coherentIntegration.policy = blah2::detection::CoherentResearchPolicy::fractionalObservationV1;
  REQUIRE(RadarPlan(config).identity() != integerPolicy);
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config)), std::invalid_argument);
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config), true));
  // NC fractional alignment cannot implicitly select the coherent policy.
  config.integrationMotion = track_before_detect::encodeMotionBins(0, 0, false);
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config), true));
  config.delayDriftPerHz = 0;
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config), true), std::invalid_argument);
  config.coherentIntegration.policy = blah2::detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;
  config.coherentIntegration.minimumCoherence = 0;
  REQUIRE(blah2::detection::parseCoherentResearchPolicy(
    "coherent_fixed_hypothesis_publication_research_v1") == config.coherentIntegration.policy);
  REQUIRE(RadarPlan(config).identity() != integerPolicy);
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config)), std::invalid_argument);
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config), true));
  config.coherentIntegration.minimumCoherence = .1;
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config), true), std::invalid_argument);
  config.coherentIntegration.minimumCoherence = 0;
  config.coherentIntegration.requireGpuReduction = true;
  config.coherentIntegration.gpuDevice = "fixture";
  config.coherentIntegration.gpuProcessorSha256 = std::string(64, '1');
  config.coherentIntegration.gpuWorkerSha256 = std::string(64, '2');
  config.coherentIntegration.gpuModuleSha256 = std::string(64, '3');
  config.coherentIntegration.gpuDriverSha256 = std::string(64, '4');
  config.coherentIntegration.gpuSearchPolicy = "direct-full-motion-bank-v1";
  config.coherentIntegration.gpuDeadlineMs = 30000;
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config), true));
}

namespace {
std::string causalReceiptForParity(const blah2::detection::IntegrationMetrics& metrics) {
  rapidjson::StringBuffer encoded; rapidjson::Writer<rapidjson::StringBuffer> writer(encoded);
  blah2::detection::writeIntegration(writer, metrics);
  rapidjson::Document receipt; receipt.Parse(encoded.GetString());
  REQUIRE_FALSE(receipt.HasParseError());
  rapidjson::StringBuffer causal; rapidjson::Writer<rapidjson::StringBuffer> causalWriter(causal);
  receipt["coherent_qualification"]["causal_continuation"].Accept(causalWriter);
  return causal.GetString();
}
// Wrap the actual qualified Session only to inject the same fail-closed
// transition as the CPU double; every successful dispatch remains device work.
class FailingTemporalSession final : public blah2::temporal_gpu::Session {
  std::unique_ptr<blah2::temporal_gpu::Session> session_;
  std::shared_ptr<bool> fail_;
public:
  FailingTemporalSession(std::unique_ptr<blah2::temporal_gpu::Session> session,
      std::shared_ptr<bool> fail) : session_(std::move(session)), fail_(std::move(fail)) {}
  std::complex<double>* input() override { return session_->input(); }
  void reset() override { session_->reset(); }
  const blah2::temporal_gpu::Output& process(uint64_t sequence) override {
    if (*fail_) throw std::runtime_error("injected map worker failure");
    return session_->process(sequence);
  }
};

void causalGpuPriorParity(const std::string& device = {}, const blah2::GpuProcessOptions& options = {}) {
  using namespace blah2;
  using namespace pipeline;
  // The eight-CPI family contains independent 2/4/8 support windows. Include
  // real drift on nonzero Doppler rows, not just a stationary (0,0) bank.
  for (uint32_t recoveryDepth : {2u, 4u, 8u}) for (uint32_t motion : {0u, 1u, 2u}) {
    CAPTURE(recoveryDepth, motion, device);
    ProductConfig config;
    config.integrationCpis = 8;
    config.integrationMotion = track_before_detect::encodeMotionBins(motion ? 1 : 0, motion ? 1 : 0, motion == 2);
    config.delayDriftPerHz = motion == 2 ? -.075 : 0;
    config.minimumDoppler = 0; config.minimumDelay = 0; config.pfa = .01;
    config.guard = 1; config.train = 4; config.centroidDelay = config.centroidDoppler = 1;
    config.cpiSeconds = .1; config.rangeResolution = 10000; config.wavelength = 1;
    config.maximumAcceleration = 0; config.minimumSnr = 0;
    config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
    config.coherentIntegration.enabled = true;
    config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    ProductStages cpu{RadarPlan(config)}, accelerated{RadarPlan(config)};
    temporal_gpu::Config temporal; temporal.sampleRate = 100;
    temporal.device = device.empty() ? "cpu-control-double" : device;
    for (int column = 0; column < 33; ++column) temporal.delayAxis.push_back(column);
    temporal.dopplerAxis = {-10, 0, 10};
    const auto fail = std::make_shared<bool>(false);
    accelerated.prepareTemporal(temporal, options,
      [&](const auto& c, const auto& o) -> std::unique_ptr<temporal_gpu::Session> {
      if (device.empty()) return std::make_unique<TemporalProductOracleSession>(c, fail);
      return std::make_unique<FailingTemporalSession>(temporal_gpu::createProcess(c, o), fail);
    });
    REQUIRE(accelerated.temporalAccelerated());
    cpu.reset(); accelerated.reset();
    uint64_t consumed = 0;
    std::array<uint64_t, 3> nonzeroMotion{}, driftedPaths{};
    for (uint32_t sequence = 1; sequence <= 23; ++sequence) {
      CAPTURE(sequence);
      auto phase = std::make_shared<Map<std::complex<double>>>(3, 33);
      phase->delay.assign(temporal.delayAxis.begin(), temporal.delayAxis.end());
      phase->doppler.assign(temporal.dopplerAxis.begin(), temporal.dopplerAxis.end());
      const auto background = std::complex<double>{.1, 0} +
        std::polar(1., 2 * std::acos(-1.) * sequence / recoveryDepth);
      for (auto& row : phase->data) for (auto& value : row) value = background;
      phase->data[1][16] = {sequence <= 8 ? 30. : .55, 0};
      phase->set_metrics();
      // Phase is a separate coherent input. The post-fusion power seam accepts
      // real, nonnegative amplitudes, including when the CAF background rotates.
      auto expectedMap = std::make_unique<Map<std::complex<double>>>(*phase);
      for (auto& row : expectedMap->data) for (auto& value : row) value = {std::abs(value), 0};
      expectedMap->set_metrics();
      auto actualMap = std::make_unique<Map<std::complex<double>>>(*expectedMap);
      const uint64_t first = (sequence - 1 + uint64_t(sequence >= 20)) * 10;
      const Position position{7, first, first + 10, sequence * 100u, sequence != 17};
      detection::CoherentIntegrationInput input{phase.get(), nullptr, std::complex<double>{1, 0}, 100};
      input.complexOwner = phase;
      input.referenceConditioningIdentity = sequence < 19 ? "gpu-causal-prior-v1" : "gpu-causal-prior-v2";
      if (sequence == 21) input.pilot = std::complex<double>{0, 0};
      if (sequence == 22) { *fail = true; cpu.reset(); }
      const auto expected = cpu.process(expectedMap, position, true, {}, nullptr, {}, nullptr, nullptr, &input);
      const auto actual = accelerated.process(actualMap, position, true, {}, nullptr, {}, nullptr, nullptr, &input);
      if (device.empty()) {
        REQUIRE(actual.detections->to_json(0) == expected.detections->to_json(0));
        REQUIRE(actual.tracks->to_json(0) == expected.tracks->to_json(0));
      } else {
        gpu_result_json::compareOracleJson(expected.detections->to_json(0), actual.detections->to_json(0),
          "Physical causal temporal detector");
        gpu_result_json::compareOracleJson(expected.tracks->to_json(0), actual.tracks->to_json(0),
          "Physical causal temporal tracker");
      }
      REQUIRE(causalReceiptForParity(*actual.integration) == causalReceiptForParity(*expected.integration));
      if (sequence == 17) {
        const auto& reset = *actual.integration->coherent;
        REQUIRE(reset.causalCancelled > 0);
        CHECK(reset.causalCancelled == reset.causalCancelledTokens.size());
        CHECK(reset.causalDue == 0); CHECK(reset.causalEvaluated == 0);
        CHECK(reset.causalIssuances.empty()); CHECK(reset.dueDispositionComplete());
        for (const auto& token : reset.causalCancelledTokens)
          CHECK(std::string(token.reason) == "causal_history_reset");
      }
      if (sequence == 18) CHECK(actual.integration->availableCpis == 1);
      REQUIRE(actual.integration->window.sequences == expected.integration->window.sequences);
      REQUIRE(actual.integration->window.epoch == expected.integration->window.epoch);
      REQUIRE(actual.integration->powerDetectorPasses == expected.integration->powerDetectorPasses);
      REQUIRE(actual.integration->powerDetectorObserved == expected.integration->powerDetectorObserved);
      REQUIRE(actual.integration->powerEvaluatedCells == expected.integration->powerEvaluatedCells);
      REQUIRE(actual.integration->powerAcceptedCells == expected.integration->powerAcceptedCells);
      if (sequence < 22) {
        REQUIRE(accelerated.temporalAccelerated());
        REQUIRE_FALSE(actual.integration->evidence); // No dense CPU power banks.
        REQUIRE(bool(actual.integration->powerPrior) == position.available);
        REQUIRE(std::string(actual.integration->backend) == "vulkan-temporal");
        if (position.available) {
          REQUIRE(expected.integration->evidence);
          for (uint32_t row = 0; row < expectedMap->rows(); ++row)
            for (uint32_t column = 0; column < expectedMap->cols(); ++column) {
              const auto expectedAmplitude = expectedMap->data[row][column].real();
              const auto actualAmplitude = actualMap->data[row][column];
              REQUIRE(actualAmplitude.imag() == 0);
              REQUIRE(std::abs(actualAmplitude.real() - expectedAmplitude) <=
                1e-12 * std::max(1., expectedAmplitude));
            }
          const auto& prior = *actual.integration->powerPrior;
          REQUIRE(prior.delay == phase->delay); REQUIRE(prior.doppler == phase->doppler);
          REQUIRE(prior.availableCpis == expected.integration->availableCpis);
          for (size_t index = 0; index < prior.windows.size(); ++index) {
            const auto& bank = expected.integration->evidence->banks[index + 1];
            REQUIRE(bool(prior.windows[index].depth) == bank.ready);
            if (!bank.ready) continue;
            REQUIRE(prior.windows[index].epoch == bank.window.epoch);
            REQUIRE(prior.windows[index].sequences == bank.window.sequences);
            for (uint64_t cell = 0; cell < bank.motion.size(); ++cell) {
              if (!bank.lineageAt(cell).depth) continue;
              const auto selected = bank.motion[cell];
              nonzeroMotion[index] += selected.delay != 0 || selected.doppler != 0;
              const int row = int(cell / prior.columns), column = int(cell % prior.columns);
              for (uint32_t age = 1; age < bank.depth; ++age) {
                const int olderRow = row - selected.doppler * int(age);
                driftedPaths[index] += track_before_detect::delayPathColumn(column, selected.delay, age,
                  config.delayDriftPerHz, prior.doppler[row], prior.doppler[olderRow]) !=
                  column - selected.delay * int(age);
              }
            }
          }
        }
      } else REQUIRE_FALSE(accelerated.temporalAccelerated());
      consumed += actual.integration->coherent->causalConsumed.size();
      if (sequence == 8) {
        // Motion-family candidates one bin from the central peak can create
        // additional ordinary-power tracks with this strict centroid radius.
        // Each confirmed identity reserves all six slots; unsupported deeper
        // projections require explicit refusals, not an assumed single seed.
        using Cohort = integration::CausalContinuationCohort;
        const auto& metrics = *actual.integration->coherent;
        REQUIRE(metrics.causalFrozenCohort);
        const auto& cohort = *metrics.causalFrozenCohort;
        REQUIRE(cohort.valid());
        std::vector<std::string> planned;
        for (const auto& seed : accelerated.tracker.continuationSeeds()) {
          REQUIRE(seed.evidence.epoch == actual.integration->window.epoch);
          REQUIRE(seed.evidence.newestSequence == sequence);
          REQUIRE(seed.evidence.bank < 5);
          planned.push_back(seed.id);
        }
        REQUIRE_FALSE(planned.empty());
        REQUIRE(cohort.plannedTrackIds == planned);
        REQUIRE(cohort.reservedTrials == planned.size() * Cohort::depths.size() * Cohort::endpointModels);
        using IdentityDepth = std::pair<std::string, uint32_t>;
        std::map<IdentityDepth, uint32_t> issued;
        std::set<IdentityDepth> refused;
        std::set<std::tuple<std::string, uint32_t, uint32_t>> slots;
        std::set<std::tuple<std::string, uint32_t, uint64_t, uint64_t, double, double>> operators;
        for (const auto& token : metrics.causalIssuances) {
          CAPTURE(token.trackId, token.prior.depth, token.endpointModel);
          REQUIRE(token.cohort == metrics.causalFrozenCohort);
          REQUIRE(cohort.permitsToken(token.trackId, token.prior.epoch, token.prior.newestSequence,
            token.dueSequence, token.prior.depth, token.endpointModel, metrics.nominalPfa / 4.));
          REQUIRE(slots.emplace(token.trackId, token.prior.depth, token.endpointModel).second);
          REQUIRE(std::isfinite(token.doppler)); REQUIRE(std::isfinite(token.residualDopplerRate));
          REQUIRE(operators.emplace(token.trackId, token.prior.depth, token.hypothesis,
            token.futureCell, token.doppler, token.residualDopplerRate).second);
          ++issued[{token.trackId, token.prior.depth}];
        }
        for (const auto& refusal : metrics.causalPriorRefusals) {
          CAPTURE(refusal.trackId, refusal.depth, refusal.reason, refusal.detail);
          REQUIRE(std::find(planned.begin(), planned.end(), refusal.trackId) != planned.end());
          REQUIRE(std::find(Cohort::depths.begin(), Cohort::depths.end(), refusal.depth) != Cohort::depths.end());
          REQUIRE_FALSE(refusal.reason.empty());
          REQUIRE(refused.emplace(refusal.trackId, refusal.depth).second);
        }
        std::array<uint32_t, 3> byDepth{}, identitiesByDepth{};
        for (const auto& id : planned) for (size_t index = 0; index < Cohort::depths.size(); ++index) {
          const auto depth = Cohort::depths[index];
          const IdentityDepth key{id, depth};
          const auto count = issued[key];
          CAPTURE(id, depth, count);
          REQUIRE(count <= Cohort::endpointModels);
          REQUIRE(uint32_t(count != 0) + refused.count(key) == 1);
          byDepth[index] += count; identitiesByDepth[index] += count != 0;
        }
        REQUIRE(metrics.causalIssuedByDepth == byDepth);
        REQUIRE(metrics.causalIssuedIdentitiesByDepth == identitiesByDepth);
        for (const auto count : byDepth) REQUIRE(count > 0);
        if (!motion) {
          REQUIRE(planned.size() == 1);
          REQUIRE((byDepth == std::array<uint32_t, 3>{1, 1, 1}));
        }
      }
      if (sequence == 18 || sequence == 20) REQUIRE(actual.integration->availableCpis == 1);
    }
    REQUIRE(consumed > 0);
    for (size_t index = 0; index < nonzeroMotion.size(); ++index) {
      CAPTURE(index);
      if (motion) REQUIRE(nonzeroMotion[index] > 0);
      if (motion == 2) REQUIRE(driftedPaths[index] > 0);
    }
    // Spatial history remains outside this GPU seam; admission must refuse
    // before a factory can silently discard the beam gate.
    auto beamConfig = config; beamConfig.beamCount = 4; beamConfig.beamTolerance = 0;
    ProductStages beamed{RadarPlan(beamConfig)};
    bool created = false;
    REQUIRE_THROWS_AS(beamed.prepareTemporal(temporal, {},
      [&](const auto&, const auto&) -> std::unique_ptr<temporal_gpu::Session> {
        created = true; return {};
      }), std::invalid_argument);
    REQUIRE_FALSE(created);
    config.coherentIntegration.dyadicExpiryObservation = true;
    ProductStages dyadic{RadarPlan(config)};
    REQUIRE_THROWS_AS(dyadic.prepareTemporal(temporal, {},
      [&](const auto&, const auto&) -> std::unique_ptr<temporal_gpu::Session> {
        created = true; return {};
      }), std::invalid_argument);
    REQUIRE_FALSE(created);
  }
}
}

TEST_CASE("GPU power products preserve sparse causal continuation and fallback", "[causal-continuation][causal-gpu-prior]")
{
  causalGpuPriorParity();
}

// Opt-in physical Session acceptance: the production device selector excludes
// software Vulkan. Use the matching built worker/module cohort after applying
// the host resource gate; this hidden test never runs in default CPU CTest.
TEST_CASE("qualified temporal Session preserves causal power priors and fractional motion",
    "[.physical][causal-gpu-prior-physical]")
{
  const char* device = std::getenv("VECTORWARP_TEST_RESIDENT_DEVICE");
  REQUIRE(device); REQUIRE(std::string(device).size() > 0);
  blah2::GpuProcessOptions options;
  const char* worker = std::getenv("VECTORWARP_TEST_RESIDENT_WORKER");
  if (worker) options.executable = worker;
  causalGpuPriorParity(device, options);
}

TEST_CASE("canonical dyadic observation admits only bounded eight-CPI history", "[dyadic-live]")
{
  using namespace blah2;
  using namespace pipeline;
  ProductConfig config; config.integrationCpis = 8;
  config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
  config.coherentIntegration.enabled = true;
  config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  const auto baseline = RadarPlan(config).identity();
  REQUIRE(baseline.find("dyadic") == std::string::npos);
  config.coherentIntegration.dyadicExpiryObservation = true;
  REQUIRE_THROWS_AS(detection::parseCoherentResearchPolicy("coherent_dyadic_expiry_observation_research_v1"),
    std::invalid_argument);
  const RadarPlan plan(config);
  REQUIRE(plan.identity() != baseline);
  REQUIRE(plan.identity().find("dyadic_adaptive_policy") != std::string::npos);
  REQUIRE(plan.identity().find("dyadic_trials_per_cut") != std::string::npos);
  const auto planHash = [](const RadarPlan& value) {
    Sha256 hash; hash.update(value.identity().data(), value.identity().size()); return hash.finish();
  };
  rapidjson::Document encodedPlan; encodedPlan.Parse(plan.identity().c_str());
  REQUIRE_FALSE(encodedPlan.HasParseError());
  REQUIRE(std::string(encodedPlan["dyadic_capacity_policy"].GetString()) ==
    integration::CoherentPathEvidence::adaptiveCapacityPolicy);
  REQUIRE(std::string(encodedPlan["dyadic_worker_tier"].GetString()) == "capacity-1to3");
  REQUIRE(encodedPlan["dyadic_readout_deadline_ms"].GetUint() == 80);
  for (const uint32_t capacity : {1u, 3u}) {
    config.coherentIntegration.dyadicExecutorCapacity = capacity;
    REQUIRE(RadarPlan(config).identity() == plan.identity());
    REQUIRE(planHash(RadarPlan(config)) == planHash(plan));
  }
  config.coherentIntegration.dyadicExecutorCapacity = 4;
  const RadarPlan highCapacity(config);
  REQUIRE(highCapacity.identity() != plan.identity());
  REQUIRE(planHash(highCapacity) != planHash(plan));
  encodedPlan.Parse(highCapacity.identity().c_str());
  REQUIRE(std::string(encodedPlan["dyadic_worker_tier"].GetString()) == "capacity-4plus");
  REQUIRE(encodedPlan["dyadic_readout_deadline_ms"].GetUint() == 40);
  for (const uint32_t capacity : {5u, 8u, 257u}) {
    config.coherentIntegration.dyadicExecutorCapacity = capacity;
    REQUIRE(RadarPlan(config).identity() == highCapacity.identity());
    REQUIRE(planHash(RadarPlan(config)) == planHash(highCapacity));
  }
  config.coherentIntegration.dyadicExecutorCapacity = 0;
  REQUIRE_THROWS_AS(RadarPlan(config), std::invalid_argument);
  config.coherentIntegration.dyadicExecutorCapacity = 2;
  ProductStages live(plan), replay(plan, true);
  REQUIRE(live.planIdentity() == replay.planIdentity());
  REQUIRE_NOTHROW(live.preflightCoherent(3, 81));
  REQUIRE_NOTHROW(live.preflightCoherent(3, 81, 2));
  REQUIRE_NOTHROW(live.preflightCoherent(1201, 1261));
  REQUIRE_THROWS_AS(live.preflightCoherent(65535, 2048, 1), std::invalid_argument);
  REQUIRE_THROWS_AS(live.preflightCoherent(3, 65536), std::invalid_argument);
  REQUIRE_FALSE(shouldAttemptCoherentReduction("gpu", config.coherentIntegration));
  config.coherentIntegration.requireGpuReduction = true;
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config), true), std::invalid_argument);
  config.coherentIntegration.requireGpuReduction = false;
  config.coherentIntegration.minimumCoherence = .1;
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config)), std::invalid_argument);
  config.coherentIntegration.minimumCoherence = 0;
  config.coherentIntegration.enabled = false;
  REQUIRE_THROWS_AS(RadarPlan(config), std::invalid_argument);
  config.coherentIntegration.enabled = true;
  config.coherentIntegration.policy = detection::CoherentResearchPolicy::integerObservationV4;
  REQUIRE_THROWS_AS(RadarPlan(config), std::invalid_argument);
  config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  config.integrationCpis = 4;
  REQUIRE_THROWS_AS(RadarPlan(config), std::invalid_argument);
  config.integrationCpis = 8;
  config.stages.tracking = false;
  REQUIRE_THROWS_AS(RadarPlan(config), std::invalid_argument);
  config.stages.tracking = true;
  config.coherentIntegration.dyadicExpiryObservation = false;
  REQUIRE(RadarPlan(config).identity() == baseline);
}

TEST_CASE("canonical dyadic live and replay share scores without changing power decisions", "[dyadic-live]")
{
  using namespace blah2;
  using namespace pipeline;
  using Metrics = detection::CoherentIntegrationMetrics;
  utility::FixedExecutor workers(2);
  for (const bool fractional : {false, true})
  for (const uint32_t channels : {0u, 2u}) for (const uint32_t pattern : {0u, 1u, 2u}) {
    ProductConfig config; config.integrationCpis = 8; config.integrationMotion = 0;
    config.integrationMotion = track_before_detect::encodeMotionBins(0, 0, fractional);
    config.delayDriftPerHz = fractional ? -.125 : 0;
    // Complete three-row producer DFT, spacing 1 Hz; capture lineage keeps
    // its independent 100-Hz rate and exact one-second hop.
    config.delaySampleRateHz = 3; config.localDftPhaseOriginTwiceSamples = 2;
    config.minimumDelay = 0; config.minimumDoppler = 0; config.cpiSeconds = 1;
    config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
    config.centroidDelay = config.centroidDoppler = 1; config.beamCount = channels;
    config.coherentIntegration.enabled = true;
    config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    ProductStages baseline{RadarPlan(config)};
    config.coherentIntegration.dyadicExpiryObservation = true;
    ProductStages live{RadarPlan(config)}, replay{RadarPlan(config), true};
    std::vector<uint32_t> beams(3 * 81, 1);
    // CanonicalRadar supplies both the temporal beam grid and per-detection
    // spatial lookup; beam-aware tracking requires the latter independently.
    std::function<uint32_t(uint32_t, uint32_t)> spatialAt;
    if (channels) spatialAt = [&](uint32_t row, uint32_t column) { return beams.at(row * 81 + column); };
    const std::vector<std::complex<double>> weights{.5, .5, .5, -.5};
    uint64_t observedPasses = 0;
    double maximumProcessingMs = 0;
    for (uint32_t sequence = 1; sequence <= 17; ++sequence) {
      auto phase = std::make_shared<Map<std::complex<double>>>(3, 81);
      for (uint32_t column = 0; column < 81; ++column) phase->delay.push_back(int(column));
      phase->doppler = {-1, 0, 1};
      const auto pilot = std::polar(1., .17 * sequence);
      for (auto& row : phase->data) for (auto& value : row) value = pilot;
      const bool negative = pattern == 1 ? sequence > 4 : pattern == 2 && sequence % 2;
      phase->data[1][40] = (negative ? -10. : 10.) * pilot;
      auto reference = std::make_unique<Map<std::complex<double>>>(*phase);
      auto current = std::make_unique<Map<std::complex<double>>>(*phase);
      auto recorded = std::make_unique<Map<std::complex<double>>>(*phase);
      const Position position{9, (sequence - 1) * 100u, sequence * 100u, sequence * 1000u, true};
      detection::CoherentIntegrationInput input{phase.get(), channels ? &beams : nullptr, pilot, 100};
      input.complexOwner = phase;
      input.referenceConditioningIdentity = "dyadic-canonical-gauge-v1";
      std::vector<std::shared_ptr<Map<std::complex<double>>>> elements;
      if (channels) {
        elements = {phase, phase}; input.channelMaps = &elements; input.spatialWeights = &weights;
        input.spatialBeams = input.spatialChannels = channels;
      }
      if (sequence == 9) input.pilot.reset(); // Reset only the complex history.
      CfarDetector1D::Trials expectedTrials, actualTrials;
      const auto expected = baseline.process(reference, position, true, {}, channels ? &beams : nullptr,
        spatialAt, &expectedTrials, &workers, &input);
      auto actual = live.process(current, position, true, {}, channels ? &beams : nullptr,
        spatialAt, &actualTrials, &workers, &input);
      const auto offline = replay.process(recorded, position, true, {}, channels ? &beams : nullptr,
        spatialAt, nullptr, nullptr, &input);
      REQUIRE(actual.detections->primary_sha256() == expected.detections->primary_sha256());
      REQUIRE(offline.detections->primary_sha256() == expected.detections->primary_sha256());
      REQUIRE(actual.detections->to_json(position.timestampMs) == expected.detections->to_json(position.timestampMs));
      REQUIRE(offline.detections->to_json(position.timestampMs) == expected.detections->to_json(position.timestampMs));
      REQUIRE(actual.detections->get_spatial() == expected.detections->get_spatial());
      REQUIRE(offline.detections->get_spatial() == expected.detections->get_spatial());
      REQUIRE(actual.tracks->get_n() == expected.tracks->get_n());
      REQUIRE(offline.tracks->get_n() == expected.tracks->get_n());
      for (uint64_t track = 0; track < expected.tracks->get_n(); ++track) {
        const auto measured = expected.tracks->get_current(track).primary_sha256();
        REQUIRE(actual.tracks->get_current(track).primary_sha256() == measured);
        REQUIRE(offline.tracks->get_current(track).primary_sha256() == measured);
        REQUIRE(actual.tracks->get_nAssociated(track) == expected.tracks->get_nAssociated(track));
        REQUIRE(offline.tracks->get_nAssociated(track) == expected.tracks->get_nAssociated(track));
        REQUIRE(actual.tracks->get_state(track) == expected.tracks->get_state(track));
      }
      REQUIRE(actualTrials.evaluated == expectedTrials.evaluated);
      REQUIRE(actualTrials.accepted == expectedTrials.accepted);
      observedPasses += actualTrials.evaluated;
      const auto& metrics = *actual.integration->coherent;
      const auto& replayMetrics = *offline.integration->coherent;
      const auto causalReceipt = causalReceiptForParity(*expected.integration);
      REQUIRE(causalReceiptForParity(*actual.integration) == causalReceipt);
      REQUIRE(causalReceiptForParity(*offline.integration) == causalReceipt);
      REQUIRE_FALSE(detection::coherentFamilyAvailable(&metrics));
      REQUIRE_FALSE(metrics.publication);
      REQUIRE(std::string(metrics.reason) == expected.integration->coherent->reason);
      for (const auto& bank : metrics.banks) REQUIRE_FALSE(bank.map);
      REQUIRE(metrics.dyadic.size() <= Metrics::dyadicMaximumReadouts);
      REQUIRE(metrics.dyadicHistoryBytes <= (256u << 20));
      REQUIRE(metrics.dyadicProjectionWorkBound <= integration::CoherentPathEvidence::adaptiveMaximumWork);
      REQUIRE(metrics.dyadicObservationMask.size() <= 3 * 81);
      REQUIRE(metrics.dyadicSupportWorkBound <= 3 * 81 + 3 * 8);
      maximumProcessingMs = std::max(maximumProcessingMs, metrics.dyadicProcessingMs);
      rapidjson::StringBuffer liveBuffer, replayBuffer;
      rapidjson::Writer<rapidjson::StringBuffer> liveWriter(liveBuffer), replayWriter(replayBuffer);
      detection::writeDyadicObservation(liveWriter, metrics);
      detection::writeDyadicObservation(replayWriter, replayMetrics);
      const auto numericalReceipt = [](const char* json) {
        rapidjson::Document value; value.Parse(json);
        REQUIRE_FALSE(value.HasParseError());
        REQUIRE(value["elapsed_ms"].GetDouble() >= 0);
        value.RemoveMember("elapsed_ms"); value.RemoveMember("production40_met");
        rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        value.Accept(writer); return std::string(buffer.GetString());
      };
      REQUIRE(numericalReceipt(liveBuffer.GetString()) == numericalReceipt(replayBuffer.GetString()));
      REQUIRE(liveBuffer.GetSize() < (512u << 10));
      rapidjson::Document encoded; encoded.Parse(liveBuffer.GetString());
      REQUIRE(std::string(encoded["schema"].GetString()) == "vectorwarp-canonical-dyadic-observation-v3");
      REQUIRE(encoded["trials_per_cut"].GetUint() == 48);
      REQUIRE(encoded["support_executor_workers"].GetUint() == workers.size());
      REQUIRE(encoded["readout_executor_workers"].GetUint() == workers.size());
      REQUIRE(std::string(encoded["executor_worker_scope"].GetString()) ==
        "pool-capacity-not-admitted-concurrency");
      REQUIRE(std::string(encoded["capacity_policy"].GetString()) == integration::CoherentPathEvidence::adaptiveCapacityPolicy);
      REQUIRE(std::string(encoded["worker_tier"].GetString()) == "capacity-1to3");
      REQUIRE(encoded["readout_deadline_ms"].GetUint() == 80);
      REQUIRE(encoded["elapsed_ms"].GetDouble() == metrics.dyadicProcessingMs);
      REQUIRE(encoded["production40_met"].GetBool() == (metrics.dyadicReadoutComplete && metrics.dyadicProcessingMs <= 40));
      REQUIRE(encoded["evaluated_trials"].GetUint64() + encoded["unevaluated_trials"].GetUint64() ==
        encoded["declared_trials"].GetUint64());
      REQUIRE(encoded["valid_trials"].GetUint64() + encoded["refused_trials"].GetUint64() ==
        encoded["declared_trials"].GetUint64());
      for (rapidjson::SizeType index = 0; index < encoded["readouts"].Size(); ++index) {
        const auto& selected = metrics.dyadic[index].selected;
        const auto depth = metrics.dyadic[index].selectedDepth;
        const auto& support = encoded["readouts"][index]["sampling_support"];
        if (!depth) { REQUIRE_FALSE(support.HasMember("source_rows")); continue; }
        for (const char* name : {"source_rows", "source_columns", "first_source_columns", "last_source_columns"})
          REQUIRE(support[name].Size() == depth);
        for (uint32_t age = 0; age < depth; ++age) {
          REQUIRE(support["source_rows"][age].GetDouble() == selected.sourceRows[age]);
          REQUIRE(support["source_columns"][age].GetDouble() == selected.sourceColumns[age]);
          REQUIRE(support["first_source_columns"][age].GetInt() == selected.firstColumns[age]);
          REQUIRE(support["last_source_columns"][age].GetInt() == selected.lastColumns[age]);
        }
        for (uint32_t age = depth; age < 8; ++age) {
          REQUIRE(selected.correctedSamples[age] == std::complex<double>{});
          REQUIRE(selected.samplePower[age] == 0); REQUIRE(selected.sourceRows[age] == 0);
          REQUIRE(selected.sourceColumns[age] == 0); REQUIRE(selected.firstColumns[age] == 0);
          REQUIRE(selected.lastColumns[age] == 0); REQUIRE(selected.lineage.sequences[age] == 0);
          REQUIRE(selected.lineage.firstSamples[age] == 0); REQUIRE(selected.lineage.endSamples[age] == 0);
        }
      }
      REQUIRE_FALSE(encoded["null_calibrated"].GetBool());
      REQUIRE_FALSE(encoded["changes_decisions"].GetBool());
      if (sequence < 8) REQUIRE(metrics.dyadic.empty());
      if (sequence >= 9 && sequence < 17)
        REQUIRE(std::none_of(metrics.dyadic.begin(), metrics.dyadic.end(), [](const auto& score) { return score.valid; }));
      if (sequence == 8 || sequence == 17) {
        REQUIRE(metrics.dyadicSupportComplete);
        REQUIRE(metrics.dyadicSupportEligibleCells > 0);
        REQUIRE(metrics.dyadicEligibleCfarCells <= metrics.dyadicEvaluatedCells);
        REQUIRE(metrics.dyadicEligibleCfarCells >= Metrics::dyadicMaximumReadouts);
        if (fractional) REQUIRE(metrics.dyadicSupportEligibleCells < 3 * 81);
        REQUIRE(metrics.dyadicSupportProcessingMs < 1000);
        REQUIRE(metrics.dyadic.size() == Metrics::dyadicMaximumReadouts);
        for (const auto& scored : metrics.dyadic) {
          REQUIRE(scored.valid);
          REQUIRE(metrics.dyadicObservationMask[scored.cell] == 1);
        }
        const auto target = std::find_if(metrics.dyadic.begin(), metrics.dyadic.end(),
          [](const auto& result) { return result.cell == 121; });
        REQUIRE(target != metrics.dyadic.end()); REQUIRE(target->valid);
        REQUIRE(target->lineage.sequences[0] == sequence);
        REQUIRE(target->lineage.firstSamples[7] == (sequence - 8) * 100);
        REQUIRE(target->lineage.endSamples[0] == sequence * 100);
        REQUIRE(target->selectedDepth >= 2);
        REQUIRE(target->selected.coherence >= .8);
        REQUIRE(target->score == Catch::Approx(std::norm(target->selected.amplitude)));
        if (!pattern) REQUIRE(target->score == Catch::Approx(800));
        REQUIRE(target->evaluatedTrials == 48);
        REQUIRE(target->validTrials <= 48);
        REQUIRE(target->canonicalNoncoherentPower == Catch::Approx(100));
        REQUIRE(target->hypothesis.phase == 0);
        REQUIRE(target->selected.lineage.depth == target->selectedDepth);
      }
      if (!channels && !pattern && sequence == 17) {
        std::promise<void> release; const auto released = release.get_future().share();
        std::array<std::promise<void>, 2> entered;
        std::array<std::future<void>, 2> started{entered[0].get_future(), entered[1].get_future()}, jobs;
        for (size_t worker = 0; worker < jobs.size(); ++worker)
          jobs[worker] = workers.submit([&, worker] { entered[worker].set_value(); released.wait(); });
        bool occupied = true;
        for (auto& began : started)
          occupied = (began.wait_for(std::chrono::seconds(5)) == std::future_status::ready) && occupied;
        const auto began = std::chrono::steady_clock::now();
        if (occupied) live.integration->observeDyadic(*actual.integration, &input, &workers);
        const auto elapsed = std::chrono::steady_clock::now() - began;
        release.set_value(); for (auto& job : jobs) job.get();
        REQUIRE(occupied);
        REQUIRE(actual.integration->coherent->dyadic.size() == Metrics::dyadicMaximumReadouts);
        REQUIRE(std::none_of(actual.integration->coherent->dyadic.begin(), actual.integration->coherent->dyadic.end(),
          [](const auto& result) { return result.valid; }));
        REQUIRE(std::string(actual.integration->coherent->dyadicReason) == "dyadic_deadline_or_execution_refused");
        REQUIRE(std::string(actual.integration->coherent->reason) == expected.integration->coherent->reason);
        REQUIRE(elapsed < std::chrono::seconds(1));
        REQUIRE(actual.detections->primary_sha256() == expected.detections->primary_sha256());
        REQUIRE(causalReceiptForParity(*actual.integration) == causalReceipt);
        rapidjson::StringBuffer refused; rapidjson::Writer<rapidjson::StringBuffer> refusedWriter(refused);
        detection::writeDyadicObservation(refusedWriter, *actual.integration->coherent);
        rapidjson::Document receipt; receipt.Parse(refused.GetString());
        REQUIRE(receipt["selected_cuts"].GetUint64() == Metrics::dyadicMaximumReadouts);
        REQUIRE(receipt["measured_cuts"].GetUint64() == 0);
        REQUIRE(receipt["refused_cuts"].GetUint64() == Metrics::dyadicMaximumReadouts);
        REQUIRE(receipt["readout_executor_workers"].GetUint() == workers.size());
        REQUIRE(receipt["readout_deadline_ms"].GetUint() == 80);
        REQUIRE_FALSE(receipt["readout_complete"].GetBool());
        REQUIRE_FALSE(receipt["production40_met"].GetBool());
        REQUIRE(receipt["readouts"].Size() == Metrics::dyadicMaximumReadouts);
        for (rapidjson::SizeType at = 0; at < receipt["readouts"].Size(); ++at) {
          const auto& cut = receipt["readouts"][at];
          REQUIRE(cut["row"].GetUint() == actual.integration->coherent->dyadicCuts[at].row);
          REQUIRE(cut["column"].GetUint() == actual.integration->coherent->dyadicCuts[at].column);
          REQUIRE(std::string(cut["status"].GetString()) == "deadline_or_execution_refused");
          REQUIRE(cut["score"].IsNull());
          REQUIRE(cut["cell"].GetUint64() == uint64_t(cut["row"].GetUint()) * 81 + cut["column"].GetUint());
          REQUIRE(cut["beam"].GetUint() == 0);
          REQUIRE(cut["support_sequences_exact"].Size() == 8);
          REQUIRE(std::string(cut["support_sequences_exact"][0].GetString()) == "17");
          REQUIRE(cut["source_intervals_available"].GetBool());
          REQUIRE(std::string(cut["sampling_support"]["status"].GetString()) == "not_selected");
          REQUIRE(cut["declared_trials"].GetUint() == 48);
          REQUIRE(cut["evaluated_trials"].GetUint() == 0);
          REQUIRE(cut["trials"].Size() == 48);
          REQUIRE(cut["fallback_power"].GetDouble() == actual.integration->coherent->dyadicCuts[at].power);
        }
        // Report the actual supplied executor, not the separate two-worker
        // continuation fallback. Changing execution width changes no decision.
        utility::FixedExecutor receiptWorkers(3);
        live.integration->observeDyadic(*actual.integration, &input, &receiptWorkers);
        rapidjson::StringBuffer capacity;
        rapidjson::Writer<rapidjson::StringBuffer> capacityWriter(capacity);
        detection::writeDyadicObservation(capacityWriter, *actual.integration->coherent);
        rapidjson::Document capacityReceipt; capacityReceipt.Parse(capacity.GetString());
        REQUIRE(capacityReceipt["readout_executor_workers"].GetUint() == 3);
        REQUIRE(capacityReceipt["support_executor_workers"].GetUint() == workers.size());
        REQUIRE(capacityReceipt["readout_deadline_ms"].GetUint() == 80);
        REQUIRE(capacityReceipt["readout_complete"].GetBool());
        REQUIRE(live.planIdentity() == replay.planIdentity());
        // A supplied pool from another tier requires a new immutable plan;
        // neither a larger pool nor idle-worker availability rewrites it.
        utility::FixedExecutor staleWorkers(4);
        live.integration->observeDyadic(*actual.integration, &input, &staleWorkers);
        const auto& stale = *actual.integration->coherent;
        REQUIRE(stale.dyadicReadoutExecutorWorkers == 4);
        REQUIRE(stale.dyadicReadoutDeadlineMs == 80);
        REQUIRE_FALSE(stale.dyadicReadoutComplete);
        REQUIRE(std::string(stale.dyadicReason) == "dyadic_executor_plan_refused");
        REQUIRE(stale.dyadicProjectionWorkBound > 0);
        for (const auto& score : stale.dyadic) {
          REQUIRE_FALSE(score.valid); REQUIRE(score.evaluatedTrials == 0);
          REQUIRE(score.selectedDepth == 0); REQUIRE(score.score == score.canonicalNoncoherentPower);
          REQUIRE(score.projectionWorkBound > 0);
          for (const auto& trial : score.trials) REQUIRE(std::string(trial.status) == "executor_plan_refused");
        }
        actual.integration->coherent->dyadicCuts.clear();
        live.integration->observeDyadic(*actual.integration, &input, &staleWorkers);
        REQUIRE(actual.integration->coherent->dyadic.empty());
        REQUIRE_FALSE(actual.integration->coherent->dyadicReadoutComplete);
        REQUIRE(std::string(actual.integration->coherent->dyadicReason) == "dyadic_executor_plan_refused");
        rapidjson::StringBuffer emptyBuffer; rapidjson::Writer<rapidjson::StringBuffer> emptyWriter(emptyBuffer);
        detection::writeDyadicObservation(emptyWriter, *actual.integration->coherent);
        rapidjson::Document emptyReceipt; emptyReceipt.Parse(emptyBuffer.GetString());
        REQUIRE_FALSE(emptyReceipt["production40_met"].GetBool());
        REQUIRE(emptyReceipt["declared_trials"].GetUint64() == 0);
        REQUIRE(emptyReceipt["readout_executor_workers"].GetUint() == 4);
        REQUIRE(emptyReceipt["readout_deadline_ms"].GetUint() == 80);
        REQUIRE(actual.detections->primary_sha256() == expected.detections->primary_sha256());
        REQUIRE(causalReceiptForParity(*actual.integration) == causalReceipt);
        // Invalidating the diagnostic mask must preserve the complete CFAR
        // output and population; it cannot fall back to an unmasked top-K.
        actual.integration->coherent->dyadicSupportComplete = false;
        CfarDetector1D::Trials refusedTrials;
        const auto decisions = detection::detectProducts(*current, live.detector, live.centroid,
          live.interpolate, actual.integration, nullptr, {}, &refusedTrials);
        // This direct helper call precedes RadarPipeline's publication-only
        // evidence-identity annotation; compare the immutable decisions.
        REQUIRE(decisions->get_delay() == expected.detections->get_delay());
        REQUIRE(decisions->get_doppler() == expected.detections->get_doppler());
        REQUIRE(decisions->get_snr() == expected.detections->get_snr());
        REQUIRE(refusedTrials.evaluated == expectedTrials.evaluated);
        REQUIRE(refusedTrials.accepted == expectedTrials.accepted);
        REQUIRE(actual.integration->coherent->dyadicCuts.empty());
      }
    }
    REQUIRE(observedPasses > 0);
    // Small bounded readouts must stay below one fixture CPI, including retained
    // history validation. This is a regression tripwire, not live qualification.
    INFO("maximum dyadic history/readout milliseconds=" << maximumProcessingMs);
    REQUIRE(maximumProcessingMs < 1000);
  }
}

TEST_CASE("dyadic native spatial fractional support preserves refused trajectories", "[dyadic-live][dyadic-expiry]")
{
  using namespace blah2;
  using Evidence = integration::CoherentPathEvidence;
  constexpr uint32_t rows = 601, columns = 511;
  constexpr double drift = -.002357563850687623;
  Evidence::Config config;
  config.minimumCoherence = 0; config.dyadicMinimumCoherence = .8;
  config.interpolateDelay = true; config.delayDriftPerHz = drift;
  config.sourceDomain = {true, 5, 15}; config.beamCount = 12;
  config.localDftPhaseOriginTwiceSamples = 1197600;
  auto map = std::make_shared<Map<std::complex<double>>>(rows, columns);
  for (uint32_t column = 0; column < columns; ++column) map->delay.push_back(int(column) - 10);
  const double spacing = 2400000. / (1996. * rows);
  for (uint32_t row = 0; row < rows; ++row) {
    map->doppler.push_back((int(row) - 300) * spacing);
    std::fill(map->data[row].begin(), map->data[row].end(), std::complex<double>{1, 0});
  }
  Evidence engine(config);
  std::vector<uint32_t> beams(rows * columns, 12);
  Evidence::SpatialInput spatial;
  spatial.channels = {map.get(), map.get()}; spatial.owners = {map, map}; spatial.beams = 12;
  spatial.weights.assign(24, .5);
  integration::TemporalEvidence::Result guide;
  const Evidence::SourcePilot pilot{"native-support-fixture", {1, 0}};
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    engine.process(*map, 3, sequence, (sequence - 1) * 1200000, 2400000, &beams,
      sequence * 1200000, nullptr, nullptr, &spatial, &guide, &pilot, true);
  struct Cut { uint32_t row, column; int8_t delay, doppler; };
  for (const auto cut : {Cut{370, 97, 0, 0}, Cut{274, 15, 0, 0}, Cut{266, 25, 2, 0},
      Cut{308, 24, 0, 4}, Cut{599, 100, 0, -4}, Cut{370, 510, -2, 0}}) {
    CAPTURE(cut.row, cut.column, int(cut.delay), int(cut.doppler));
    const auto result = engine.dyadicCoherenceExpiry({8, 12, 0, {cut.delay, cut.doppler}},
      uint64_t(cut.row) * columns + cut.column);
    // Independent coordinate oracle: use explicit axis values and the
    // mathematical Lanczos-8 stencil, never the sampler's support helper.
    int refusedAge = -1; std::string refusal = "supported";
    for (uint32_t age = 0; age < 8; ++age) {
      const int sourceRow = int(cut.row) - int(cut.doppler) * int(age);
      std::string status;
      if (sourceRow < 0 || sourceRow >= int(rows)) status = "source_doppler_outside_map";
      else if (std::abs(map->doppler[sourceRow]) < 15) status = "source_doppler_domain_excluded";
      else {
        const double physical = -drift * (map->doppler[cut.row] + map->doppler[sourceRow]) * .5 * age;
        const int whole = int(std::floor(physical));
        const double fraction = physical - whole;
        const int base = int(cut.column) - int(cut.delay) * int(age) + whole;
        const bool fractional = physical != std::round(physical);
        const int kernelFloor = fractional ? int(std::floor(fraction)) : 0;
        const int first = base + (fractional ? kernelFloor - 7 : 0);
        const int last = base + (fractional ? kernelFloor + 8 : 0);
        REQUIRE(result.support.rows[age] == sourceRow);
        REQUIRE(result.support.firstColumns[age] == first);
        REQUIRE(result.support.lastColumns[age] == last);
        REQUIRE(result.support.columns[age] == Catch::Approx(cut.column - int(cut.delay) * int(age) + physical));
        if (first < 0 || last >= int(columns)) status = "source_range_outside_map";
        else if (first < 15) status = "source_delay_domain_excluded";
        if (!fractional && status.empty()) REQUIRE(result.sourceCells[age] == uint64_t(sourceRow) * columns + base);
      }
      if (!status.empty() && refusedAge < 0) { refusedAge = int(age); refusal = status; }
      if (status == "source_doppler_outside_map" || status == "source_doppler_domain_excluded") break;
    }
    REQUIRE(result.support.refusedAge == refusedAge);
    REQUIRE(std::string(result.support.status) == refusal);
    REQUIRE(result.valid == (refusedAge < 0));
    const auto domain = engine.dyadicColumnDomain(cut.row, {cut.delay, cut.doppler});
    REQUIRE((int(cut.column) >= domain.first && int(cut.column) < domain.second) == result.valid);
    REQUIRE(result.sourceIntervalsAvailable);
    REQUIRE(result.lineage.sequences == std::array<uint64_t, 8>{8, 7, 6, 5, 4, 3, 2, 1});
    REQUIRE(result.hypothesis.beam == 12);
    REQUIRE(result.support.minimumColumn == 15);
    if (result.valid) {
      REQUIRE(result.sourceCells[0] == uint64_t(cut.row) * columns + cut.column);
      REQUIRE(result.sourceCells[1] == UINT64_MAX);
    } else REQUIRE(result.segmentCount == 0);
  }
  // A tiny negative physical walk can subtract to exactly 1.0 after the
  // integer part is removed. Geometry-only admission must use the same
  // shifted [-6,+9] kernel support as the actual sampler.
  Evidence::Config edgeConfig;
  edgeConfig.minimumCoherence = 0; edgeConfig.dyadicMinimumCoherence = .8;
  edgeConfig.interpolateDelay = true; edgeConfig.delayDriftPerHz = -1e-18;
  edgeConfig.sourceDomain = {true, 0, 0};
  Evidence edge(edgeConfig);
  Map<std::complex<double>> edgeMap(3, columns);
  for (uint32_t column = 0; column < columns; ++column) edgeMap.delay.push_back(int(column));
  edgeMap.doppler = {-10, 0, 10};
  for (auto& row : edgeMap.data) std::fill(row.begin(), row.end(), std::complex<double>{1, 0});
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    edge.process(edgeMap, 4, sequence, (sequence - 1) * 100, 100, nullptr,
      sequence * 100, nullptr, nullptr, nullptr, nullptr, nullptr, true);
  const auto edgeDomain = edge.dyadicColumnDomain(0, {0, 0});
  REQUIRE(edgeDomain.second == 503);
  REQUIRE(edge.dyadicCoherenceExpiry({8, 0, 0, {0, 0}}, 502).valid);
  const auto edgeRefused = edge.dyadicCoherenceExpiry({8, 0, 0, {0, 0}}, 503);
  REQUIRE_FALSE(edgeRefused.valid);
  REQUIRE(std::string(edgeRefused.support.status) == "source_range_outside_map");
  REQUIRE(edgeRefused.support.lastColumns[1] == 511);
}

TEST_CASE("canonical live admission restricts non-observation policies to causal continuation", "[causal-continuation][causal-live-admission]")
{
  using namespace blah2;
  using namespace pipeline;
  ProductConfig config;
  config.integrationCpis = 8;
  config.integrationMotion = track_before_detect::encodeMotionBins(0, 0);
  config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
  config.coherentIntegration.enabled = true;
  config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config)));
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config), true));
  config.stages.tracking = false;
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config)), std::invalid_argument);
  REQUIRE_NOTHROW(ProductStages(RadarPlan(config), true));
  config.stages.tracking = true;
  config.coherentIntegration.minimumCoherence = .1;
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config)), std::invalid_argument);
  config.coherentIntegration.minimumCoherence = 0;
  config.coherentIntegration.requireGpuReduction = true;
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config)), std::invalid_argument);
  config.coherentIntegration.requireGpuReduction = false;
  for (auto policy : {detection::CoherentResearchPolicy::integerObservationV4,
      detection::CoherentResearchPolicy::fractionalObservationV1,
      detection::CoherentResearchPolicy::fixedHypothesisPublicationV1}) {
    config.coherentIntegration.policy = policy;
    REQUIRE_THROWS_AS(ProductStages(RadarPlan(config)), std::invalid_argument);
    config.coherentIntegration.enabled = false;
    REQUIRE_NOTHROW(ProductStages(RadarPlan(config)));
    config.coherentIntegration.enabled = true;
  }
}

TEST_CASE("causal continuation keeps frontend acceleration without an unused dense worker", "[causal-continuation][canonical-backend]")
{
  using namespace blah2;
  using namespace pipeline;
  detection::CoherentIntegrationConfig config;
  config.enabled = true;
  for (const auto* mode : {"cpu", "auto", "gpu", "gpu-resident"}) {
    CAPTURE(mode);
    config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    CHECK_FALSE(shouldAttemptCoherentReduction(mode, config));
    CHECK(shouldAttemptResidentFrontend(mode, true, true) ==
      (std::string(mode) == "auto" || std::string(mode) == "gpu-resident"));
    CHECK(shouldAttemptPortableFrontend(mode, false, false) ==
      (std::string(mode) == "auto" || std::string(mode) == "gpu"));
    config.policy = detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;
    CHECK(shouldAttemptCoherentReduction(mode, config) == (std::string(mode) != "cpu"));
    config.enabled = false;
    CHECK_FALSE(shouldAttemptCoherentReduction(mode, config));
    config.enabled = true;
  }
  config.requireGpuReduction = true;
  CHECK(shouldAttemptCoherentReduction("cpu", config));
}

TEST_CASE("canonical coherent qualification admits native geometry against its execution capability")
{
  using namespace blah2;
  using namespace pipeline;
  struct Capability : integration::CoherentReduction::Backend {
    bool available = false;
    bool exactFloat64Available() const noexcept override { return available; }
    integration::CoherentReduction::Status execute(const integration::CoherentReduction::Request&,
        std::vector<integration::CoherentReduction::Cell>&) override {
      throw std::logic_error("Admission must not execute or allocate a frame");
    }
  };
  ProductConfig config;
  config.stages.tracking = false; config.integrationCpis = 8;
  config.integrationMotion = track_before_detect::encodeMotionBins(2, 4);
  config.coherentIntegration.enabled = true;
  const RadarPlan plan(config);
  ProductStages cpu(plan, true);
  REQUIRE_NOTHROW(cpu.preflightCoherent(3, 17));
  REQUIRE_NOTHROW(cpu.preflightCoherent(3, 17, 5));
  REQUIRE_THROWS_AS(cpu.preflightCoherent(3, 17, 9), std::invalid_argument);
  REQUIRE_THROWS_AS(cpu.preflightCoherent(601, 511, 5), std::invalid_argument);
  REQUIRE_THROWS_AS(cpu.preflightCoherent(1024, 1024, 5), std::invalid_argument);
  REQUIRE_THROWS_AS(cpu.preflightCoherent(601, 511), std::invalid_argument);
  auto capability = std::make_shared<Capability>();
  ProductStages accelerated(plan, true, capability);
  REQUIRE_THROWS_AS(accelerated.preflightCoherent(601, 511), std::invalid_argument);
  capability->available = true;
  REQUIRE_NOTHROW(accelerated.preflightCoherent(601, 511));
  REQUIRE_NOTHROW(accelerated.preflightCoherent(601, 511, 5));
  REQUIRE_THROWS_AS(accelerated.preflightCoherent(1024, 1024, 5), std::invalid_argument);
  REQUIRE(accelerated.planIdentity() == cpu.planIdentity());
  auto& observer = config.coherentIntegration;
  observer.requireGpuReduction = true; observer.gpuDevice = "fixture";
  observer.gpuProcessorSha256 = observer.gpuWorkerSha256 = observer.gpuModuleSha256 =
    observer.gpuDriverSha256 = std::string(64, 'a');
  observer.gpuSearchPolicy = "direct-full-motion-bank-v1"; observer.gpuDeadlineMs = 500;
  const auto pinned = RadarPlan(config).identity();
  REQUIRE(pinned != plan.identity());
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config), false, capability), std::invalid_argument);
  capability->available = false;
  ProductStages required(RadarPlan(config), true, capability);
  REQUIRE_THROWS_AS(required.preflightCoherent(601, 511, 5), std::runtime_error);
  capability->available = true;
  REQUIRE_NOTHROW(required.preflightCoherent(601, 511, 5));
  observer.gpuWorkerSha256[0] = 'b'; REQUIRE(RadarPlan(config).identity() != pinned);
  observer.gpuDevice = "auto";
  REQUIRE_THROWS_AS(ProductStages(RadarPlan(config), true, capability), std::invalid_argument);
}

TEST_CASE("selected beam IQ remains coherent across adaptive eigenvector gauges and pilot failures", "[coherent-gauge]")
{
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  using Complex = std::complex<double>;
  constexpr uint32_t samples = 576, rate = 576, columns = 25, echoDelay = 12;
  constexpr double tau = 6.283185307179586476925286766559;
  CoherentBeamBank::Config geometry{539000000, 12, {{0, 0, 0}, {.31, 0, 0}, {0, .41, 0}}};
  geometry.directPathNullDb = 6;
  std::vector<std::unique_ptr<IqData>> raw;
  std::vector<IqData*> rawPointers;
  for (uint32_t channel = 0; channel < 3; ++channel) {
    raw.push_back(std::make_unique<IqData>(samples));
    const auto direct = std::polar(1. + .2 * channel, .4 + .7 * channel);
    const auto& position = geometry.positionsM[channel];
    const double relativePhase = tau * geometry.frequencyHz / 299792458. * (-position[0] + position[1]);
    const auto target = .1 * direct * std::polar(1., -relativePhase);
    for (uint32_t n = 0; n < samples; ++n)
      raw.back()->push_back((n % 64 == 8 ? direct : Complex{}) +
        (n % 64 == 8 + echoDelay ? target * std::polar(1., tau * n / rate) : Complex{}));
    rawPointers.push_back(raw.back().get());
  }
  ArrayReferenceSynthesizer::Config referenceConfig;
  referenceConfig.analysisSamples = samples; referenceConfig.analysisInterval = 1;
  referenceConfig.covarianceSmoothing = 0;
  ArrayReferenceSynthesizer reference(referenceConfig); IqData learnedReference(samples);
  reference.process_into(rawPointers, learnedReference);
  const auto learned = reference.get_metrics();
  REQUIRE_FALSE(learned.fallback); REQUIRE(learned.weights.size() == 3);
  REQUIRE(CoherentBeamBank::selectedReferenceGauge(learned.directPathWeights, 0));
  REQUIRE_FALSE(CoherentBeamBank::selectedReferenceGauge({{0, 0}, {1, 0}}, 0));
  REQUIRE_FALSE(CoherentBeamBank::selectedReferenceGauge({{NAN, 0}}, 0));
  REQUIRE_FALSE(CoherentBeamBank::selectedReferenceGauge(learned.directPathWeights, 3));
  for (const bool refine : {false, true}) {
    CAPTURE(refine);
    Experiment::Config config; config.channelIds = {7, 2, 11}; config.anchorChannelId = 7;
    config.selectedBeamProjection = true; config.declaredSpatialTrials = geometry.beams;
    config.fallbackBeamCount = config.temporal.beamCount = geometry.beams; config.fallbackBeamTolerance = 0;
    config.temporal.delayMotionBins = config.temporal.dopplerMotionBins = 0;
    config.temporal.minimumCoherence = .99; config.temporal.refineDopplerPhase = refine;
    Experiment baseline(config, true), rotated(config, true);
    Complex firstCorrected{};
    for (uint32_t cpi = 0; cpi < 12; ++cpi) {
      CAPTURE(cpi);
      std::array<Experiment::Result, 2> result;
      std::array<Complex, 2> corrected{};
      std::array<double, 2> power{};
      std::array<uint32_t, 2> beam{};
      for (uint32_t variant = 0; variant < 2; ++variant) {
        // Re-synthesize the same physical IQ with a different eigenvector
        // representative each CPI. Conditioning also changes reference phase
        // midway through the aperture; the pilot sees the actual CAF input.
        const auto gauge = std::polar(1., variant ? -.43 * cpi + .21 * cpi * cpi : 0.);
        auto weights = learned.weights, directWeights = learned.directPathWeights;
        for (auto& weight : weights) weight *= gauge;
        for (auto& weight : directWeights) weight *= gauge;
        IqData conditioned(samples);
        for (uint32_t n = 0; n < samples; ++n) {
          Complex value{};
          for (uint32_t channel = 0; channel < 3; ++channel)
            value += std::conj(weights[channel]) * raw[channel]->sample_view()[n];
          value *= std::polar(1., cpi >= 4 ? .49 : 0.);
          if (cpi == 8) value = .01 * value + (n % 64 == 40 ? std::conj(gauge) : Complex{});
          if (cpi == 9) value = {};
          conditioned.push_back(value);
        }
        const auto pilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
          conditioned.sample_view(), raw.front()->sample_view());
        std::vector<Experiment::ComplexMap> maps; maps.reserve(3);
        for (uint32_t channel = 0; channel < 3; ++channel) {
          Ambiguity ambiguity(0, columns - 1, -4, 4, rate, samples, true);
          maps.push_back(*ambiguity.process(conditioned.sample_view(), raw[channel].get(), true));
        }
        std::vector<Experiment::ComplexMap*> mapPointers;
        for (auto& map : maps) mapPointers.push_back(&map);
        CoherentBeamBank fusion(geometry); fusion.calibrate(directWeights);
        Experiment::ComplexMap amplitude(9, columns), selected(9, columns);
        std::vector<uint32_t> beams;
        fusion.process_into(mapPointers, amplitude, &beams, &selected);
        const auto phase = CoherentBeamBank::selectedReferenceGauge(directWeights, 0);
        REQUIRE(phase);
        for (auto& row : selected.data) for (auto& value : row) value *= *phase;
        const uint64_t cell = uint64_t(5) * columns + echoDelay; // +1 Hz target row.
        power[variant] = std::norm(amplitude.data[5][echoDelay]); beam[variant] = beams[cell];
        if (pilot) corrected[variant] = selected.data[5][echoDelay] * std::conj(*pilot) / std::abs(*pilot);
        for (auto& row : amplitude.data) for (auto& value : row) value = {std::norm(value), 0};
        const uint64_t first = 9007199254741000ULL + uint64_t(cpi) * samples;
        const Experiment::Frame frame{7, cpi + 1u, first, first + samples, 539000000, 3, rate, true, true};
        std::optional<Experiment::Pilot> measured;
        if (pilot) measured = Experiment::Pilot{frame, 7, *pilot, std::min(1., std::norm(*pilot))};
        result[variant] = (variant ? rotated : baseline).process(mapPointers, config.channelIds,
          frame, measured, amplitude, &beams, nullptr, nullptr, &selected);
      }
      REQUIRE(power[1] == Catch::Approx(power[0]).epsilon(1e-11).margin(1e-24));
      REQUIRE(beam[1] == beam[0]);
      const uint64_t cell = uint64_t(5) * columns + echoDelay;
      if (cpi != 8 && cpi != 9) {
        REQUIRE(std::abs(corrected[1] - corrected[0]) < 1e-11);
        if (cpi == 0) firstCorrected = corrected[0];
        REQUIRE(std::abs(corrected[0] - firstCorrected) < 1e-11);
      }
      for (uint32_t index = 0; index < 3; ++index) {
        const auto a = result[0].coherentAt(index, cell), b = result[1].coherentAt(index, cell);
        REQUIRE(a.valid == b.valid);
        if (a.valid) {
          REQUIRE(std::abs(a.amplitude - b.amplitude) < 1e-10);
          REQUIRE(std::abs(a.amplitude - std::sqrt(double(2u << index)) * firstCorrected) < 1e-10);
          REQUIRE(result[0].banks[index].dopplerOffsetHz[cell] == result[1].banks[index].dopplerOffsetHz[cell]);
          REQUIRE(a.lineage.supportSequences() == b.lineage.supportSequences());
        }
        const auto na = result[0].noncoherentAt(index, cell), nb = result[1].noncoherentAt(index, cell);
        REQUIRE(na.valid == nb.valid);
        if (na.valid) REQUIRE(na.power == Catch::Approx(nb.power).epsilon(1e-11).margin(1e-24));
      }
      if (cpi == 7) for (uint32_t index = 0; index < 3; ++index) REQUIRE(result[1].coherentAt(index, cell).valid);
      if (cpi == 8 || cpi == 9) {
        REQUIRE(result[1].reason == (cpi == 8 ? "pilot_quality" : "pilot_identity_unavailable"));
        REQUIRE_FALSE(result[1].coherentAt(0, cell).valid);
        REQUIRE(result[1].noncoherent.banks[1].ready);
        if (cpi == 8) REQUIRE(result[1].noncoherentAt(0, cell).valid);
      }
      if (cpi == 10) REQUIRE_FALSE(result[1].banks[0].ready);
      if (cpi == 11) { REQUIRE(result[1].banks[0].ready); REQUIRE_FALSE(result[1].banks[1].ready); }
  }
  }
}

TEST_CASE("canonical coherent banks correct pilot phase and preserve detector fallback and lineage")
{
  using namespace blah2;
  using namespace pipeline;
  ProductConfig config;
  config.integrationCpis = 8;
  config.integrationMotion = track_before_detect::encodeMotionBins(0, 0);
  config.stages.tracking = false;
  config.minimumDoppler = 0; config.minimumDelay = 0;
  config.guard = 1; config.train = 2;
  struct Declining : integration::CoherentReduction::Backend {
    uint64_t calls = 0;
    bool exactFloat64Available() const noexcept override { return true; }
    std::vector<integration::CoherentReduction::Result> executeBatch(const integration::CoherentReduction::Batch& requests) override {
      std::vector<integration::CoherentReduction::Result> results(requests.size());
      for (size_t i = 0; i < requests.size(); ++i) results[i].status = execute(*requests[i], results[i].cells);
      return results;
    }
    integration::CoherentReduction::Status execute(const integration::CoherentReduction::Request& request,
        std::vector<integration::CoherentReduction::Cell>&) override {
      ++calls; request.validate(); return integration::CoherentReduction::Status::numericalRejection;
    }
  };
  for (const uint32_t beamCount : {0u, 2u}) {
    config.beamCount = beamCount;
    config.coherentIntegration.enabled = false;
    ProductStages baseline{RadarPlan(config)};
    config.coherentIntegration.enabled = true;
    ProductStages cpuPhase{RadarPlan(config), true};
    auto backend = std::make_shared<Declining>();
    ProductStages candidate{RadarPlan(config), true, backend};
    const auto amplitude = [] {
      auto map = std::make_unique<Map<std::complex<double>>>(3, 17);
      for (int column = 0; column < 17; ++column) map->delay.push_back(column);
      map->doppler = {-2, 0, 2};
      for (auto& row : map->data) for (auto& value : row) value = {1, 0};
      map->data[1][8] = {2, 0};
      return map;
    };
    std::vector<uint32_t> beams(51, 1);
    std::optional<detection::IntegrationMetrics> latest;
    for (uint32_t frame = 0; frame < 8; ++frame) {
      auto map = amplitude(), expectedMap = amplitude(), phaseMap = amplitude(), cpuMap = amplitude();
      const auto pilot = std::polar(1.0, .37 * frame);
      for (auto& row : phaseMap->data) for (auto& value : row) value *= pilot;
      const Position position{7, uint64_t(frame) * 1000, uint64_t(frame + 1) * 1000,
        uint64_t(frame + 1) * 500, true};
      const detection::CoherentIntegrationInput phase{phaseMap.get(), beamCount ? &beams : nullptr, pilot, 2000};
      auto expected = baseline.process(expectedMap, position);
      auto actual = candidate.process(map, position, true, {}, nullptr, {}, nullptr, nullptr, &phase);
      auto cpu = cpuPhase.process(cpuMap, position, true, {}, nullptr, {}, nullptr, nullptr, &phase);
      REQUIRE(actual.detections->to_json(position.timestampMs) == cpu.detections->to_json(position.timestampMs));
      if (!actual.integration->coherent->banks[0].ready)
        REQUIRE(actual.detections->to_json(position.timestampMs) == expected.detections->to_json(position.timestampMs));
      REQUIRE(actual.integration->coherent);
      for (uint32_t index = 0; index < 3; ++index) {
        const auto& bank = actual.integration->coherent->banks[index];
        const auto& oracle = cpu.integration->coherent->banks[index];
        REQUIRE(bank.ready == oracle.ready);
        if (bank.ready) {
          REQUIRE(bank.map->data == oracle.map->data);
          REQUIRE(bank.valid == oracle.valid);
          REQUIRE(bank.firstSamples == oracle.firstSamples);
        }
      }
      latest = std::move(actual.integration);
    }
    REQUIRE(backend->calls > 0);
    const auto& result = *latest->coherent;
    REQUIRE(result.declaredCoherentTrials == 28);
    REQUIRE(result.declaredNoncoherentTrials == 3);
    for (const auto& bank : result.banks) {
      REQUIRE(bank.ready);
      REQUIRE(bank.valid[25] == 1);
      REQUIRE(std::norm(bank.map->data[1][8]) == Catch::Approx(4 * bank.depth));
      REQUIRE(bank.coherence[25] == Catch::Approx(1));
      REQUIRE(bank.window.newestSequence == 8);
      REQUIRE(bank.firstSamples[0] == 7000);
      REQUIRE(bank.firstSamples[bank.depth - 1] == (8 - bank.depth) * 1000);
    }
    auto map = amplitude(), expectedMap = amplitude();
    const Position missing{7, 8000, 9000, 4500, true};
    auto expected = baseline.process(expectedMap, missing);
    auto actual = candidate.process(map, missing);
    REQUIRE(actual.detections->to_json(missing.timestampMs) == expected.detections->to_json(missing.timestampMs));
    REQUIRE(std::string(actual.integration->coherent->reason) == "phase_or_lineage_unavailable");
    map = amplitude(); auto phaseMap = amplitude();
    detection::CoherentIntegrationInput phase{phaseMap.get(), beamCount ? &beams : nullptr,
      std::complex<double>{1, 0}, 2000};
    actual = candidate.process(map, Position{7, 9000, 10000, 5000, true},
      true, {}, nullptr, {}, nullptr, nullptr, &phase);
    REQUIRE_FALSE(actual.integration->coherent->banks[0].ready);
    REQUIRE(actual.integration->availableCpis == 8);
    if (beamCount) beams[25] = 2;
    map = amplitude();
    actual = candidate.process(map, Position{7, 10000, 11000, 5500, true},
      true, {}, nullptr, {}, nullptr, nullptr, &phase);
    REQUIRE(actual.integration->coherent->banks[0].ready);
    REQUIRE(bool(actual.integration->coherent->banks[0].valid[25]) == !bool(beamCount));
    phaseMap->doppler[1] = .1;
    map = amplitude();
    actual = candidate.process(map, Position{7, 11000, 12000, 6000, true},
      true, {}, nullptr, {}, nullptr, nullptr, &phase);
    REQUIRE(std::string(actual.integration->coherent->reason) == "phase_power_geometry_mismatch");
    REQUIRE(actual.integration->availableCpis == 8);
    phaseMap->doppler[1] = 0;
    for (uint32_t step = 0; step < 5; ++step) {
      // Identities include conditioning and the physical-anchor gauge version.
      // A transition CPI remains a valid first sample of the next aperture.
      phase.referenceConditioningIdentity = step < 2 || step == 4 ? "raw:anchor-v2" : "projected:anchor-v2";
      const uint64_t frame = 12 + step;
      map = amplitude();
      actual = candidate.process(map, Position{7, frame * 1000, (frame + 1) * 1000, (frame + 1) * 500, true},
        true, {}, nullptr, {}, nullptr, nullptr, &phase);
      REQUIRE(actual.integration->availableCpis == 8);
      REQUIRE(actual.integration->coherent->banks[0].ready == bool(step % 2));
      if (step % 2) {
        const auto& bank = actual.integration->coherent->banks[0];
        REQUIRE(bank.valid[25]); REQUIRE(bank.firstSamples[1] == (frame - 1) * 1000);
        REQUIRE(bank.coherence[25] == Catch::Approx(1));
      }
      REQUIRE(phase.pilot); REQUIRE(*phase.pilot == std::complex<double>(1, 0));
    }
  }
}

TEST_CASE("causal sparse history admits bounded array geometry without dense phase work", "[causal-continuation][causal-sparse]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  Engine::Config config; config.minimumCoherence = 0; config.beamCount = 18;
  config.refineDopplerPhase = config.interpolateDelay = true;
  config.delayDriftPerHz = -.002;
  Engine engine(config);
  REQUIRE_THROWS_AS(engine.executionAdmission(601, 511, 0, 5, 4), std::invalid_argument);
  const auto admitted = engine.historyAdmission(601, 511, 5);
  CHECK(admitted.cpu); CHECK_FALSE(admitted.gpu); CHECK(admitted.cpuWork == 0);
  CHECK(admitted.cpuBytes > 200000000);
  const auto wideHistory = engine.historyAdmission(1201, 1261, 1);
  CHECK(wideHistory.cpu); CHECK(wideHistory.cpuBytes > 200000000);
  const auto veryWideHistory = engine.historyAdmission(2401, 1261, 1);
  CHECK(veryWideHistory.cpu); CHECK(veryWideHistory.cpuBytes > (uint64_t(256) << 20));
  CHECK_THROWS_AS(engine.historyAdmission(65536, 511, 1), std::invalid_argument);
  CHECK_THROWS_AS(engine.historyAdmission(601, 511, 9), std::invalid_argument);
  blah2::detection::CoherentIntegrationConfig causal;
  causal.enabled = true; causal.policy = blah2::detection::CoherentResearchPolicy::causalContinuationV2;
  blah2::detection::DetectorIntegration canonical(8,
    track_before_detect::encodeMotionBins(2, 4), 0, 18, UINT32_MAX, causal);
  CHECK_NOTHROW(canonical.preflightCoherent(601, 511, 5));
  config.requireGpuReduction = true;
  CHECK_THROWS_AS(Engine(config).historyAdmission(601, 511, 5), std::invalid_argument);
}

TEST_CASE("causal sparse history shares exact fractional beam motion and phase projections", "[causal-continuation][causal-sparse]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  using Power = blah2::integration::TemporalEvidence;
  using Complex = std::complex<double>;
  Engine::Config config; config.minimumCoherence = 0; config.beamCount = 2;
  config.delayMotionBins = config.dopplerMotionBins = 1;
  config.refineDopplerPhase = config.interpolateDelay = true;
  config.delayDriftPerHz = -.125; config.heterodyneCenterHz = 7;
  config.localDftPhaseOriginTwiceSamples = 10;
  Engine sparse(config), dense(config); Power power({8, 1, 1, -.125, 2});
  std::vector<uint32_t> beams(17 * 65, 2);
  std::array<Engine::Bank, 3> retained;
  const auto feed = [&](uint64_t sequence) {
    Map<Complex> first(17, 65), second(17, 65);
    for (int column = 0; column < 65; ++column) first.delay.push_back(column);
    for (int row = 0; row < 17; ++row) first.doppler.push_back((row - 8) * .1);
    second.delay = first.delay; second.doppler = first.doppler;
    for (uint32_t row = 0; row < 17; ++row) for (uint32_t column = 0; column < 65; ++column) {
      first.data[row][column] = std::polar(1. + .02 * column, .13 * sequence + .07 * row * column);
      second.data[row][column] = std::polar(.5 + .01 * row, -.17 * sequence + .09 * column);
    }
    const auto guide = power.process(first, 7, sequence, nullptr, &beams);
    Engine::SpatialInput spatial; spatial.channels = {&first, &second}; spatial.beams = 2;
    spatial.weights = {{1, 0}, {0, 0}, {.6, .1}, {.2, -.5}};
    const Engine::SourcePilot pilot{"sparse-fractional-parity-v1", {1, 0}};
    dense.process(first, 7, sequence, sequence * 10, 100, &beams, sequence * 10 + 10,
      nullptr, nullptr, &spatial, &guide, &pilot);
    retained = sparse.process(first, 7, sequence, sequence * 10, 100, &beams, sequence * 10 + 10,
      nullptr, nullptr, &spatial, &guide, &pilot, true);
    for (const auto& bank : retained) {
      CHECK_FALSE(bank.map); CHECK(bank.valid.empty()); CHECK(bank.motion.empty());
      CHECK(bank.phaseTrial.empty()); CHECK(bank.reductionRequestSamples == 0);
      CHECK_FALSE(bank.gpuReductionExecuted); CHECK_FALSE(bank.spatialCpuExecuted);
    }
  };
  const uint64_t cell = 8 * 65 + 32;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) feed(sequence);
  std::array<std::optional<Engine::FrozenHypothesis>, 3> frozenSparse, frozenDense;
  for (size_t at = 0; at < 3; ++at) {
    const uint32_t depth = 2u << at;
    REQUIRE(retained[at].ready);
    const auto first = sparse.fixedHypothesisIndex({depth, 2, 0, {1, 1}});
    CHECK_THROWS_AS(sparse.fixedHypothesisPatch(first, cell, 0), std::invalid_argument);
    uint32_t phases = 0;
    sparse.forEachFixedPhasePatch(first, cell, 1, [&](uint64_t index, const auto&, const auto& patch) {
      const auto expected = dense.fixedHypothesisPatch(index, cell, 1);
      REQUIRE(patch.valid == expected.valid);
      for (uint32_t row = 0; row < patch.map->rows(); ++row)
        for (uint32_t column = 0; column < patch.map->cols(); ++column)
          CHECK(std::abs(patch.map->data[row][column] - expected.map->data[row][column]) < 1e-12);
      CHECK(patch.lineage.sequences == expected.lineage.sequences);
      ++phases;
    });
    CHECK(phases == 2 * depth);
    frozenSparse[at] = sparse.freezeFixedHypothesis(first, cell);
    frozenDense[at] = dense.freezeFixedHypothesis(first, cell);
  }
  for (uint64_t sequence = 9; sequence <= 16; ++sequence) {
    feed(sequence);
    for (size_t at = 0; at < 3; ++at) if (sequence == frozenSparse[at]->dueSequence()) {
      const auto actual = sparse.causalHypothesisPatch(*frozenSparse[at], 2);
      const auto expected = dense.causalHypothesisPatch(*frozenDense[at], 2);
      REQUIRE(actual.valid == expected.valid); REQUIRE(actual.map->data == expected.map->data);
      CHECK(actual.lineage.sequences == expected.lineage.sequences);
      CHECK(actual.lineage.firstSamples[actual.lineage.depth - 1] >= frozenSparse[at]->frozenEndSample());
    }
  }
}

TEST_CASE("fractional coherent source domain constrains migrated centers and retains bounded raw halo", "[causal-continuation][causal-sparse]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  for (int minimumDelay : {-10, 5}) {
    Engine::Config config; config.minimumCoherence = 0;
    config.delayMotionBins = 1; config.dopplerMotionBins = 0;
    config.interpolateDelay = true; config.delayDriftPerHz = -.005;
    config.sourceDomain = {true, minimumDelay, 0};
    Engine engine(config);
    Map<std::complex<double>> map(5, 65);
    for (int column = 0; column < 65; ++column) map.delay.push_back(column - 10);
    map.doppler = {-100, -50, 0, 50, 100};
    for (auto& row : map.data) for (auto& value : row) value = {1, 0};
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      engine.process(map, 7, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10,
        nullptr, nullptr, nullptr, nullptr, nullptr, true);
    uint64_t admittedRawHalo = 0, refusedCenter = 0, refusedRawHalo = 0;
    const int firstSource = minimumDelay + 10;
    for (uint32_t depth : {2u, 4u, 8u}) for (int motion : {-1, 0, 1})
      for (uint32_t row = 0; row < 5; ++row)
        for (int column : {0, 6, 7, 8, 14, 15, 16, 17, 21, 55, 56, 57, 58, 63, 64}) {
          bool supported = true, rawHaloBelowDomain = false;
          for (uint32_t age = 0; age < depth; ++age) {
            // Independent continuous-coordinate oracle: the domain applies
            // to every migrated center; Lanczos taps only require raw storage.
            const double coordinate = column - motion * int(age) - config.delayDriftPerHz * map.doppler[row] * age;
            if (coordinate < firstSource) { supported = false; ++refusedCenter; break; }
            if (coordinate == std::round(coordinate)) {
              if (coordinate >= 65) { supported = false; ++refusedRawHalo; break; }
            } else {
              const int first = int(std::floor(coordinate)) - 7;
              if (first < 0 || first + 15 >= 65) { supported = false; ++refusedRawHalo; break; }
              rawHaloBelowDomain |= first < firstSource;
            }
          }
          const auto index = engine.fixedHypothesisIndex({depth, 0, 0, {int8_t(motion), 0}});
          const auto actual = engine.fixedHypothesisPatch(index, uint64_t(row) * 65 + column, 1);
          const auto localRow = row ? 1 : 0, localColumn = column ? 1 : 0;
          CHECK(engine.fixedMotionSupportsCell(depth, uint64_t(row) * 65 + column,
            {int8_t(motion), 0}) == supported);
          REQUIRE(bool(actual.valid[uint64_t(localRow) * actual.map->cols() + localColumn]) == supported);
          if (supported) {
            CHECK(std::abs(actual.map->data[localRow][localColumn] - std::complex<double>{std::sqrt(double(depth)), 0}) < 1e-9);
            admittedRawHalo += rawHaloBelowDomain;
          }
        }
    CHECK(refusedCenter > 0); CHECK(refusedRawHalo > 0);
    if (minimumDelay == 5) CHECK(admittedRawHalo > 0);
  }
}

TEST_CASE("near-domain confirmed prior issues supported depths and reports unsupported centers", "[causal-continuation][causal-sparse]")
{
  using namespace blah2;
  using namespace pipeline;
  ProductConfig config;
  config.integrationCpis = 8; config.integrationMotion = track_before_detect::encodeMotionBins(0, 0, true);
  config.delayDriftPerHz = -.0025; config.minimumDelay = 5; config.minimumDoppler = 15;
  config.pfa = .01; config.guard = 1; config.train = 4;
  config.centroidDelay = config.centroidDoppler = 1;
  config.cpiSeconds = .1; config.rangeResolution = 10000; config.wavelength = 1;
  config.maximumAcceleration = config.minimumSnr = 0;
  config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
  config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  ProductStages baseline{RadarPlan(config)};
  config.coherentIntegration.enabled = true;
  ProductStages candidate{RadarPlan(config), true};
  for (uint32_t sequence = 1; sequence <= 8; ++sequence) {
    Map<std::complex<double>> phase(3, 65);
    for (int column = 0; column < 65; ++column) phase.delay.push_back(column - 10);
    phase.doppler = {-102, -100, -98};
    for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
    phase.data[1][16] = {30, 0}; // Delay6: supported depth2/4, depth8 center crosses minimum5.
    auto power = std::make_unique<Map<std::complex<double>>>(phase);
    auto oracle = std::make_unique<Map<std::complex<double>>>(phase);
    const Position position{7, (sequence - 1) * 10u, sequence * 10u, sequence * 100u, true};
    detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
    input.referenceConditioningIdentity = "near-domain-causal-v1";
    const auto expected = baseline.process(oracle, position, true);
    const auto actual = candidate.process(power, position, true, {}, nullptr, {}, nullptr, nullptr, &input);
    REQUIRE(actual.detections->primary_sha256() == expected.detections->primary_sha256());
    REQUIRE(actual.integration->powerDetectorPasses == expected.integration->powerDetectorPasses);
    REQUIRE(actual.tracks->get_n() == 1);
    const auto& metrics = *actual.integration->coherent;
    CHECK(metrics.causalPriorRefusals.size() <= 96);
    CHECK(metrics.causalPriorEvaluatedPhases <= metrics.causalPriorPhaseTrials);
    if (sequence == 8) {
      CHECK((metrics.causalIssuedByDepth == std::array<uint32_t, 3>{1, 1, 0}));
      REQUIRE(metrics.causalFrozenCohort);
      CHECK(metrics.causalFrozenCohort->reservedTrials == 6); // Unsupported depth8 is not refunded.
      for (const auto& issued : metrics.causalIssuances)
        CHECK(issued.cohort == metrics.causalFrozenCohort);
      REQUIRE(metrics.causalPriorRefusals.size() == 1);
      const auto& refused = metrics.causalPriorRefusals.front();
      CHECK(refused.reason == "prior_cut_lacks_geometric_support"); CHECK(refused.detail.empty());
      CHECK(refused.depth == 8); CHECK(refused.evaluatedPhases == 16); CHECK(refused.validPhaseCuts == 0);
      CHECK(metrics.causalPriorEvaluatedPhases == 28); CHECK(metrics.causalPriorValidPhaseCuts == 12);
      rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
      detection::writeIntegration(writer, *actual.integration);
      rapidjson::Document receipt; receipt.Parse(serialized.GetString());
      const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
      CHECK(causal["prior_refused_jobs"].GetUint64() == 1);
      CHECK(std::string(causal["prior_refusals"][0]["reason"].GetString()) == refused.reason);
      CHECK(causal["prior_valid_phase_cuts"].GetUint64() == 12);
    }
  }
}

TEST_CASE("causal prior replaces an infeasible NC winner with the first best feasible motion", "[causal-continuation][causal-sparse]")
{
  using namespace blah2;
  using namespace pipeline;
  ProductConfig config;
  config.integrationCpis = 8; config.integrationMotion = track_before_detect::encodeMotionBins(2, 0);
  config.minimumDelay = 5; config.minimumDoppler = 0;
  config.pfa = .01; config.guard = 1; config.train = 4;
  config.centroidDelay = config.centroidDoppler = 1;
  config.cpiSeconds = .1; config.rangeResolution = 10000; config.wavelength = 1;
  config.maximumAcceleration = config.minimumSnr = 0;
  config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
  config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  ProductStages baseline{RadarPlan(config)};
  config.coherentIntegration.enabled = true;
  ProductStages candidate{RadarPlan(config), true};
  for (uint32_t sequence = 1; sequence <= 8; ++sequence) {
    Map<std::complex<double>> phase(3, 65);
    for (int column = 0; column < 65; ++column) phase.delay.push_back(column - 10);
    phase.doppler = {-10, 0, 10};
    for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
    phase.data[1][16] = {30, 0};
    if (sequence == 7) {
      phase.data[1][14] = {300, 0}; // Forbidden delay4 wins the unconstrained depth2 dc=2 path.
      phase.data[1][17] = {30, 0}; // Prior dc=-1 and dc=0 tie; only dc=0 has a supported future.
    }
    auto power = std::make_unique<Map<std::complex<double>>>(phase);
    auto oracle = std::make_unique<Map<std::complex<double>>>(phase);
    const Position position{7, (sequence - 1) * 10u, sequence * 10u, sequence * 100u, true};
    detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
    input.referenceConditioningIdentity = "feasible-prior-motion-v1";
    const auto expected = baseline.process(oracle, position, true);
    const auto actual = candidate.process(power, position, true, {}, nullptr, {}, nullptr, nullptr, &input);
    REQUIRE(actual.detections->primary_sha256() == expected.detections->primary_sha256());
    REQUIRE(actual.integration->powerDetectorPasses == expected.integration->powerDetectorPasses);
    const auto& metrics = *actual.integration->coherent;
    for (size_t bank = 0; bank < actual.integration->evidence->banks.size(); ++bank) {
      const auto& a = actual.integration->evidence->banks[bank];
      const auto& b = expected.integration->evidence->banks[bank];
      REQUIRE(a.detectorPower == b.detectorPower);
      if (a.map) REQUIRE(a.map->data == b.map->data);
    }
    CHECK(metrics.causalPriorEvaluatedMotions <= metrics.causalPriorMotionTrials);
    CHECK(metrics.causalPriorSupportedMotions <= metrics.causalPriorEvaluatedMotions);
    CHECK(metrics.causalPriorWorkBound <= (uint64_t(1) << 23));
    if (sequence == 8) {
      constexpr uint64_t source = 65 + 16;
      const auto& ordinary = actual.integration->evidence->banks[1];
      REQUIRE(ordinary.motion[source].delay == 2);
      const auto& audit = candidate.integration->diagnosticEvidence();
      REQUIRE(audit.auditPath(source, 2, 0, -1, false).mean ==
        audit.auditPath(source, 2, 0, 0, false).mean);
      const auto issued = std::find_if(metrics.causalIssuances.begin(), metrics.causalIssuances.end(),
        [&](const auto& value) { return value.sourceCell == source && value.prior.depth == 2; });
      REQUIRE(issued != metrics.causalIssuances.end());
      CHECK(issued->prior.delayMotion == 0); CHECK(issued->prior.dopplerMotion == 0);
      CHECK(issued->futureCell == source); // dc=-1 would transport delay6 to forbidden delay4.
      CHECK(metrics.causalPriorReselectedMotions > 0);
      rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
      detection::writeIntegration(writer, *actual.integration);
      rapidjson::Document receipt; receipt.Parse(serialized.GetString());
      const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
      CHECK(causal["prior_reselected_motions"].GetUint64() == metrics.causalPriorReselectedMotions);
      CHECK(causal["endpoint_trial_capacity"].GetUint() == 192);
    }
  }
}

TEST_CASE("fixed beam causal priors do not inherit NC winning beam holes", "[causal-continuation][causal-sparse]")
{
  using namespace blah2;
  for (const bool nonfinite : {false, true}) {
    CAPTURE(nonfinite);
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8, 0, 0, 2, 0, config);
    Tracker tracker(1, 17, 16, .1, 0, 10000, 1, 0, false);
    tracker.configureSpatialAssociation(2, 1, 0);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    for (uint64_t sequence = 1; sequence <= 16; ++sequence) {
      Map<std::complex<double>> phase(3, 65);
      for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
      phase.doppler = {-10, 0, 10};
      for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
      phase.data[1][32] = {30, 0};
      std::vector<uint32_t> beams(3 * 65, sequence <= 4 ? 2u : 1u);
      auto map = std::make_unique<Map<std::complex<double>>>(phase);
      auto metrics = integration.process(map, 7, (sequence - 1) * 10, sequence * 10, true, &beams);
      std::vector<std::shared_ptr<Map<std::complex<double>>>> channels{
        std::make_shared<Map<std::complex<double>>>(phase), std::make_shared<Map<std::complex<double>>>(phase)};
      if (nonfinite && sequence == 8) channels[0]->data[1][32] = {NAN, 0};
      const std::vector<std::complex<double>> weights{{1, 0}, {0, 0}, {0, 0}, {1, 0}};
      detection::CoherentIntegrationInput input{&phase, &beams, std::complex<double>{1, 0}, 100};
      input.referenceConditioningIdentity = "fixed-beam-nc-hole-v1";
      input.channelMaps = &channels; input.spatialWeights = &weights;
      input.spatialBeams = input.spatialChannels = 2;
      integration.qualifyCoherent(metrics, &input, (sequence - 1) * 10, phase, &detector);
      if (sequence == 8) {
        constexpr uint64_t source = 65 + 32;
        REQUIRE(metrics.evidence->banks[1].lineageAt(source).depth == 2);
        REQUIRE(metrics.evidence->banks[2].lineageAt(source).depth == 4);
        REQUIRE(metrics.evidence->banks[3].ready);
        REQUIRE(metrics.evidence->banks[3].lineageAt(source).depth == 0);
        const auto power = metrics.evidence->banks[3].detectorPower;
        Detection ordinary(32, 0, 20); ordinary.set_spatial({1});
        ordinary.set_evidence({Detection::Evidence{metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}}});
        REQUIRE(tracker.process(&ordinary, sequence * 100)->get_nState("ACTIVE") == 1);
        integration.freezeContinuations(tracker, metrics);
        const auto& result = *metrics.coherent;
        REQUIRE(result.causalFrozenCohort); CHECK(result.causalFrozenCohort->reservedTrials == 6);
        CHECK(result.causalPriorCells == 3); CHECK(result.causalPriorRefusals.size() == (nonfinite ? 3 : 0));
        CHECK((result.causalIssuedByDepth == (nonfinite ? std::array<uint32_t, 3>{0, 0, 0} :
          std::array<uint32_t, 3>{1, 1, 1})));
        CHECK(metrics.evidence->banks[3].detectorPower == power);
        if (nonfinite) for (const auto& refusal : result.causalPriorRefusals)
          CHECK(refusal.detail == "Fixed coherent projection sample is nonfinite");
      }
      if (!nonfinite && (sequence == 10 || sequence == 12 || sequence == 16)) {
        const auto& result = *metrics.coherent;
        REQUIRE(result.causalObservations.size() == 1);
        CHECK(result.causalObservations.front().support.depth == sequence - 8);
        CHECK(result.causalAccepted == 1); CHECK(result.causalChargedTrials == 6);
      }
    }
  }
}

TEST_CASE("causal prior depth omissions are explicit without refunding the cohort", "[causal-continuation][causal-sparse]")
{
  using namespace blah2;
  detection::CoherentIntegrationConfig config;
  config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  detection::DetectorIntegration integration(8, 0, 0, 0, UINT32_MAX, config);
  Tracker tracker(1, 17, 16, .1, 0, 10000, 1, 0, false);
  CfarDetector1D detector(.01, 1, 4, 0, 0);
  detection::IntegrationMetrics metrics;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    Map<std::complex<double>> phase(3, 65);
    for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
    phase.doppler = {-10, 0, 10};
    for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
    phase.data[1][32] = {30, 0};
    auto map = std::make_unique<Map<std::complex<double>>>(phase);
    metrics = integration.process(map, 7, (sequence - 1) * 10, sequence * 10, true);
    detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
    input.referenceConditioningIdentity = "causal-explicit-depth-refusal-v1";
    integration.qualifyCoherent(metrics, &input, (sequence - 1) * 10, phase, &detector);
  }
  const char* reason = nullptr;
  uint32_t refusedDepths = 1;
  SECTION("power readiness") {
    metrics.powerPrior->windows[2] = {}; reason = "power_prior_depth_unavailable";
  }
  SECTION("coherent readiness") {
    metrics.coherent->banks[2].ready = false; reason = "coherent_prior_depth_unavailable";
  }
  SECTION("native depth") {
    metrics.powerPrior->windows[2].depth = 4; reason = "prior_native_history_contract_invalid";
  }
  SECTION("exact native support") {
    ++metrics.powerPrior->windows[2].sequences[7]; reason = "prior_native_history_contract_invalid";
  }
  SECTION("native axis shape") {
    metrics.powerPrior->doppler.pop_back(); reason = "prior_native_history_contract_invalid"; refusedDepths = 3;
  }
  SECTION("native axis values") {
    metrics.powerPrior->delay[16] += 1; reason = "prior_native_history_contract_invalid"; refusedDepths = 3;
  }
  SECTION("exact history lineage") {
    ++metrics.coherent->banks[2].window.epoch; reason = "prior_native_history_contract_invalid";
  }
  REQUIRE(reason);
  Detection ordinary(32, 0, 20);
  ordinary.set_evidence({Detection::Evidence{metrics.window.epoch, 8, 1, 0, 0, 0, {8}, {}}});
  REQUIRE(tracker.process(&ordinary, 800)->get_nState("ACTIVE") == 1);
  integration.freezeContinuations(tracker, metrics);
  const auto& result = *metrics.coherent;
  const auto issued = refusedDepths == 1 ? std::array<uint32_t, 3>{1, 1, 0} : std::array<uint32_t, 3>{};
  CHECK(result.causalIssuedByDepth == issued);
  REQUIRE(result.causalPriorRefusals.size() == refusedDepths);
  CHECK(result.causalPriorRefusals.front().depth == (refusedDepths == 1 ? 8 : 2));
  CHECK(result.causalPriorRefusals.front().reason == reason);
  CHECK(result.causalPriorRefusals.front().evaluatedPhases == 0);
  CHECK(result.causalFrozenCohort->reservedTrials == 6);
  rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
  detection::writeIntegration(writer, metrics);
  rapidjson::Document receipt; receipt.Parse(serialized.GetString());
  const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
  CHECK(causal["prior_refused_jobs"].GetUint64() == refusedDepths);
  CHECK(std::string(causal["prior_refusals"][0]["reason"].GetString()) == reason);
}

TEST_CASE("causal range endpoints extend signed residual motion through every future depth", "[causal-continuation][causal-endpoints]")
{
  using namespace blah2;
  for (int motion : {-2, 2}) {
    CAPTURE(motion);
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8, track_before_detect::encodeMotionBins(2, 0),
      0, 0, UINT32_MAX, config);
    Tracker tracker(1, 17, 16, .1, 0, 10000, 1, 0, false);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    for (uint64_t sequence = 1; sequence <= 16; ++sequence) {
      Map<std::complex<double>> phase(3, 65);
      for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
      phase.doppler = {-10, 0, 10};
      for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
      phase.data[1][32 + motion * (int(sequence) - 8)] = {30, 0};
      auto map = std::make_unique<Map<std::complex<double>>>(phase);
      auto metrics = integration.process(map, 7, (sequence - 1) * 10, sequence * 10, true);
      detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
      input.referenceConditioningIdentity = "signed-residual-range-forecast-v1";
      integration.qualifyCoherent(metrics, &input, (sequence - 1) * 10, phase, &detector);
      if (sequence == 8) {
        Detection ordinary(32, 0, 20);
        ordinary.set_evidence({Detection::Evidence{metrics.window.epoch, 8, 1, 0, 0, 0, {8}, {}}});
        REQUIRE(tracker.process(&ordinary, 800)->get_nState("ACTIVE") == 1);
        integration.freezeContinuations(tracker, metrics);
        REQUIRE(metrics.coherent->causalIssuances.size() == 3);
        for (const auto& issued : metrics.coherent->causalIssuances) {
          CHECK(issued.prior.delayMotion == motion); CHECK(issued.phase == 0);
          CHECK(issued.futureCell == uint64_t(65 + 32 + motion * int(issued.prior.depth)));
          CHECK(issued.cohort->reservedTrials == 6);
        }
      }
      if (sequence == 10 || sequence == 12 || sequence == 16) {
        const auto& result = *metrics.coherent;
        REQUIRE(result.causalObservations.size() == 1);
        const auto& observed = result.causalObservations.front();
        CHECK(observed.cell == uint64_t(65 + 32 + motion * int(sequence - 8)));
        CHECK(observed.power == Catch::Approx(900 * (sequence - 8)));
        CHECK(observed.localPeak.delayOffset == 0); CHECK(result.causalAccepted == 1);
      }
    }
  }
}

TEST_CASE("causal neighbor diagnostics inspect only finite supported cross samples", "[causal-continuation][causal-neighbor-diagnostics]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  Engine::FixedMap fixed;
  fixed.map = std::make_unique<Map<std::complex<double>>>(3, 9);
  fixed.valid.assign(27, 1);
  for (auto& row : fixed.map->data) for (auto& value : row) value = {2, 0};
  fixed.map->data[0][0] = {10000, 0}; // Corners are outside the computed cross.
  fixed.map->data[1][0] = {20, 0};
  fixed.map->data[0][4] = {10, 0};
  fixed.map->data[1][5] = {9, 0};
  fixed.map->data[1][2] = {1000, 0}; fixed.valid[11] = 0;
  fixed.map->data[1][3] = {std::numeric_limits<double>::infinity(), 0};
  blah2::detection::CoherentIntegrationMetrics::CausalObservation observed;
  observed.power = 4; observed.inspectPatch(fixed, 1, 4);
  CHECK(observed.patchPeak.samples == 9); CHECK(observed.localPeak.samples == 5);
  CHECK(observed.patchPeak.power == 400); CHECK(observed.patchPeak.delayOffset == -4);
  CHECK(observed.patchPeak.dopplerOffset == 0);
  CHECK(observed.localPeak.power == 100); CHECK(observed.localPeak.delayOffset == 0);
  CHECK(observed.localPeak.dopplerOffset == -1);
  for (auto& row : fixed.map->data) for (auto& value : row) value = {2, 0};
  observed.inspectPatch(fixed, 1, 4);
  CHECK(observed.patchPeak.power == 4); CHECK(observed.localPeak.power == 4);
  CHECK(observed.patchPeak.delayOffset == 0); CHECK(observed.patchPeak.dopplerOffset == 0);
  CHECK(observed.localPeak.delayOffset == 0); CHECK(observed.localPeak.dopplerOffset == 0);
}

TEST_CASE("coherent prior ranking replaces a supported stronger NC motion before future samples", "[causal-continuation][causal-prior-ranking]")
{
  using namespace blah2;
  using Issuance = detection::CoherentIntegrationMetrics::CausalIssuance;
  std::optional<Issuance> baseline;
  for (int futureOffset : {-1, 0, 1}) {
    CAPTURE(futureOffset);
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8, track_before_detect::encodeMotionBins(2, 0),
      0, 0, UINT32_MAX, config);
    Tracker tracker(1, 17, 16, .1, 0, 10000, 1, 0, false);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    for (uint64_t sequence = 1; sequence <= 12; ++sequence) {
      Map<std::complex<double>> phase(3, 65);
      for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
      phase.doppler = {-10, 0, 10};
      for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
      if (sequence >= 5 && sequence <= 8) {
        // dc=0 has greater NC power and valid geometry, but its phase cannot
        // align across the four-CPI aperture. The dimmer dc=-1 path is coherent.
        phase.data[1][32] = sequence == 8 ? std::complex<double>{30, 0} :
          (sequence == 5 ? std::complex<double>{31, 0} : std::complex<double>{0, 31});
        phase.data[1][32 + 8 - sequence] = {30, 0};
      }
      // Continue the same dc=-1 trajectory through the freeze boundary.
      if (sequence > 8 && futureOffset >= 0) phase.data[1][32 + 8 - sequence + futureOffset] = {30, 0};
      auto map = std::make_unique<Map<std::complex<double>>>(phase);
      const uint64_t first = (sequence - 1) * 10;
      auto metrics = integration.process(map, 7, first, first + 10, true);
      detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
      input.referenceConditioningIdentity = "coherent-prior-motion-ranking-v1";
      integration.qualifyCoherent(metrics, &input, first, phase, &detector);
      if (sequence == 8) {
        Detection ordinary(32, 0, 20);
        ordinary.set_evidence({Detection::Evidence{metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}}});
        REQUIRE(tracker.process(&ordinary, sequence * 100)->get_nState("ACTIVE") == 1);
        integration.freezeContinuations(tracker, metrics);
        const auto& result = *metrics.coherent;
        constexpr uint64_t source = 65 + 32;
        REQUIRE(metrics.evidence->banks[2].motion[source].delay == 0);
        const auto& audit = integration.diagnosticEvidence();
        REQUIRE(audit.auditPath(source, 4, 0, 0, false).mean > audit.auditPath(source, 4, 0, -1, false).mean);
        const auto issued = std::find_if(result.causalIssuances.begin(), result.causalIssuances.end(),
          [](const auto& value) { return value.prior.depth == 4; });
        REQUIRE(issued != result.causalIssuances.end());
        CHECK(issued->prior.delayMotion == -1); CHECK(issued->prior.dopplerMotion == 0);
        CHECK(issued->phase == 0); CHECK(issued->endpointModel == 0);
        CHECK(issued->futureCell == source - 4); CHECK(issued->dueSequence == 12);
        CHECK(result.causalPriorReselectedMotions > 0);
        CHECK(result.causalPriorEvaluatedMotions == result.causalPriorMotionTrials);
        CHECK(result.causalPriorEvaluatedPhases == result.causalPriorPhaseTrials);
        REQUIRE(issued->cohort); CHECK(issued->cohort->reservedTrials == 6);
        CHECK(issued->cohort->testPfa == Catch::Approx(.01 / 24));
        if (futureOffset < 0) baseline = *issued;
        else {
          REQUIRE(baseline); CHECK(issued->hypothesis == baseline->hypothesis);
          CHECK(issued->futureCell == baseline->futureCell);
          CHECK(issued->residualDopplerRate == baseline->residualDopplerRate);
          CHECK(issued->residualFrequencyShift == baseline->residualFrequencyShift);
        }
      }
      if (sequence == 12) {
        const auto& result = *metrics.coherent;
        REQUIRE(result.causalObservations.size() == 1);
        CHECK(result.causalObservations.front().support.delayMotion == -1);
        CHECK(result.causalAccepted == uint64_t(futureOffset == 0));
        CHECK(result.causalChargedTrials == 6);
        const auto& observed = result.causalObservations.front();
        CHECK(observed.patchPeak.samples <= uint32_t(2 * (detector.guardCells() + detector.trainingCells()) + 3));
        CHECK(observed.localPeak.samples <= 7);
        if (futureOffset == 1) {
          CHECK(observed.localPeak.delayOffset == 1); CHECK(observed.localPeak.dopplerOffset == 0);
          CHECK(observed.localPeak.power == Catch::Approx(3600));
          CHECK(observed.localPeak.power > observed.frozenTestThreshold);
          CHECK(observed.power < observed.frozenTestThreshold);
          CHECK(result.causalMeasurements.empty()); // A bright neighbor is diagnostic only.
        }
      }
    }
  }
}

TEST_CASE("recorded 601 row freeze previews admit all depths with full work and cohort charges", "[causal-continuation][causal-preview]")
{
  using namespace blah2;
  detection::CoherentIntegrationConfig config;
  config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  detection::DetectorIntegration integration(8, track_before_detect::encodeMotionBins(1, 1, true),
    -.01, 0, UINT32_MAX, config, {}, {}, 0, 2400000, 600 * 1996);
  // Match the established rolling-cohort fixture: four independent ordinary
  // measurements must be confirmed seeds before preview admission is tested.
  Tracker tracker(1, 17, 16, .1, 0, 10000, 1e-6, 0, false, {}, false);
  CfarDetector1D detector(.01, 1, 4, 0, 0);
  Map<std::complex<double>> phase(601, 65);
  for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
  for (int row = 0; row < 601; ++row) phase.doppler.push_back((row - 300) * 2400000. / (601 * 1996));
  for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
  const std::array<uint32_t, 4> trackRows{240, 280, 320, 360};
  // Capacity is the contract here; leave room for the signed future range
  // forecast and its interpolation halo. Boundary refusal has its own fixture.
  const std::array<uint32_t, 4> trackColumns{24, 20, 32, 44};
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    constexpr uint64_t span = 601 * 1996;
    const uint64_t first = (sequence - 1) * span;
    const double time = double(first) / 2400000;
    const double origin = double(600 * 1996) / (2 * 2400000);
    for (size_t at = 0; at < trackRows.size(); ++at) {
      const double frequency = phase.doppler[trackRows[at]];
      phase.data[trackRows[at]][trackColumns[at]] = std::polar(20.,
        2 * std::acos(-1.) * frequency * (time - origin));
    }
    auto map = std::make_unique<Map<std::complex<double>>>(phase);
    auto metrics = integration.process(map, 7, first, first + span, true);
    detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 2400000};
    input.referenceConditioningIdentity = "recorded-native-freeze-capacity-v1";
    integration.qualifyCoherent(metrics, &input, first, phase, &detector);
    std::vector<double> delay, doppler;
    for (size_t at = 0; at < trackRows.size(); ++at) {
      delay.push_back(trackColumns[at]);
      doppler.push_back(phase.doppler[trackRows[at]]);
    }
    Detection ordinary(delay, doppler, std::vector<double>(trackRows.size(), 20));
    ordinary.set_evidence(std::vector<Detection::Evidence>(trackRows.size(),
      Detection::Evidence{metrics.window.epoch, metrics.window.newestSequence,
        1, 0, 0, 0, {metrics.window.newestSequence}, {}}));
    tracker.process(&ordinary, sequence * 500);
    if (sequence == 8) REQUIRE(tracker.continuationSeeds().size() == 4);
    integration.freezeContinuations(tracker, metrics);
    if (sequence != 8) continue;
    const auto& result = *metrics.coherent;
    CAPTURE(result.reason, result.causalPriorWorkBound, result.causalPriorCells);
    for (const auto& refusal : result.causalPriorRefusals) {
      UNSCOPED_INFO("refusal track=" << refusal.trackId << " depth=" << refusal.depth <<
        " reason=" << refusal.reason << " detail=" << refusal.detail <<
        " source=" << refusal.sourceCell << " future=" << refusal.futureCell);
    }
    REQUIRE(result.causalFrozenCohort);
    CHECK(result.causalFrozenCohort->reservedTrials == 24);
    CHECK(result.causalFrozenCohort->testPfa == Catch::Approx(.01 / (4 * 24)));
    CHECK(result.causalPriorCells == 12);
    CHECK(result.causalIssuedByDepth[0] == 4);
    CHECK(result.causalIssuedByDepth[1] == 4);
    CHECK(result.causalIssuedByDepth[2] >= 1);
    CHECK(result.causalPriorMotionTrials == 4 * 9 * 3);
    CHECK(result.causalPriorPhaseTrials == 4 * 9 * (4 + 8 + 16));
    constexpr uint64_t geometry = 112 + 8 * 16, preview = 128 + 8 * 16;
    constexpr uint64_t priorFit = 19 + 128, perPhase = 5 * 19 + 3 * 64;
    constexpr uint64_t expected = 32 * 601 + 4 * 65 + 4 * 9 *
      (2 * (geometry + preview + priorFit + 4 * perPhase) +
       4 * (geometry + preview + priorFit + 8 * perPhase) +
       8 * (geometry + preview + priorFit + 16 * perPhase));
    CHECK(result.causalPriorWorkBound == expected);
    CHECK(result.causalPriorWorkBound <= (uint64_t(1) << 23));
    CHECK(expected + 4 * 9 * 14 * (40 * 601 + 128 - preview) > (uint64_t(1) << 23));
  }
}

TEST_CASE("causal endpoint models share prior scores but retain separate feasibility and full charges", "[causal-continuation][causal-prior-reuse]")
{
  using namespace blah2;
  constexpr uint32_t rows = 65, channels = 5, motions = 45;
  constexpr uint64_t geometry = 112 + 8 * 16, preview = 128 + 8 * 16;
  constexpr uint64_t point = channels + 4 + channels * 15, fit = point + 128;
  constexpr uint64_t phase = 5 * point + 3 * 64;
  constexpr uint64_t shared = motions * (14 * (geometry + fit + 2 * preview) + 168 * phase);
  constexpr uint64_t duplicated = 2 * motions * (14 * (geometry + fit + preview) + 168 * phase);
  constexpr uint64_t priorCap5ch = detection::CoherentIntegrationMetrics::causalPriorWorkCapacityForChannels(channels);
  STATIC_REQUIRE(32 * rows + 4 * 97 + duplicated > (uint64_t(1) << 23));
  STATIC_REQUIRE(32 * rows + 4 * 97 + shared < (uint64_t(1) << 23));
  STATIC_REQUIRE(32 * rows + 4 * 97 + 2 * shared <= priorCap5ch);
  STATIC_REQUIRE(32 * rows + 4 * 385 + 5 * shared > priorCap5ch);
  for (uint32_t identities : {1u, 5u}) {
    CAPTURE(identities);
    const uint32_t columns = identities == 1u ? 97u : 385u;
    const uint64_t axes = 32 * rows + 4 * columns;
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8, track_before_detect::encodeMotionBins(2, 4, true),
      -.01, 1, UINT32_MAX, config, {}, {}, 0, 6500, 640);
    Tracker tracker(1, 17, 16, .1, 100, 1, 1, 0, true, {}, false);
    tracker.configureSpatialAssociation(1, 1, UINT32_MAX);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    const std::vector<uint32_t> beams(rows * columns, 1);
    const std::vector<std::complex<double>> weights{{1, 0}, {}, {}, {}, {}};
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto source = std::make_shared<Map<std::complex<double>>>(rows, columns);
      for (uint32_t column = 0; column < columns; ++column) source->delay.push_back(int(column));
      for (uint32_t row = 0; row < rows; ++row) source->doppler.push_back((int(row) - 32) * 10.);
      for (auto& row : source->data) for (auto& value : row) value = {1, 0};
      constexpr std::array<uint32_t, 5> seedCols{64, 140, 200, 260, 290};
      constexpr std::array<uint32_t, 5> seedRows{32, 36, 28, 40, 24};
      for (uint32_t at = 0; at < identities; ++at) {
        const uint32_t column = seedCols[at], r = seedRows[at];
        source->data[r][column] = {10, 0};
        source->data[r][column - 2 * (8 - sequence)] = {30, 0};
      }
      std::vector<std::shared_ptr<Map<std::complex<double>>>> maps;
      for (uint32_t channel = 0; channel < channels; ++channel)
        maps.push_back(std::make_shared<Map<std::complex<double>>>(*source));
      auto power = std::make_unique<Map<std::complex<double>>>(*source);
      const uint64_t first = (sequence - 1) * 650;
      auto metrics = integration.process(power, 7, first, first + 650, true, &beams);
      detection::CoherentIntegrationInput input{source.get(), &beams, std::complex<double>{1, 0}, 6500};
      input.referenceConditioningIdentity = "shared-prior-distinct-endpoint-v1";
      input.channelMaps = &maps; input.spatialWeights = &weights;
      input.spatialBeams = 1; input.spatialChannels = channels;
      integration.qualifyCoherent(metrics, &input, first, *source, &detector);
      if (sequence >= 7) {
        std::vector<double> delays, dopplers;
        for (uint32_t at = 0; at < identities; ++at) {
          const double d8 = (int(seedRows[at]) - 32) * 10.;
          const double d7 = d8 + 6.25;
          const double r7 = at == 0 ? double(seedCols[at]) : double(seedCols[at]) + 0.5 * (d7 + d8) * 0.1;
          delays.push_back(sequence == 7 ? r7 : double(seedCols[at]));
          dopplers.push_back(sequence == 7 ? d7 : d8);
        }
        Detection ordinary(delays, dopplers, std::vector<double>(identities, 20));
        ordinary.set_spatial(std::vector<uint32_t>(identities, 1));
        ordinary.set_evidence(std::vector<Detection::Evidence>(identities,
          Detection::Evidence{metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}}));
        tracker.process(&ordinary, sequence * 100);
      }
      if (sequence != 8) continue;
      REQUIRE(tracker.continuationSeeds().size() == identities);
      for (const auto& seed : tracker.continuationSeeds()) CHECK(seed.acceleration == Catch::Approx(-62.5));
      integration.freezeContinuations(tracker, metrics);
      const auto& result = *metrics.coherent;
      CAPTURE(result.reason, result.causalPriorWorkBound);
      REQUIRE(result.causalFrozenCohort);
      CHECK(result.causalFrozenCohort->reservedTrials == identities * 6);
      CHECK(result.causalFrozenCohort->testPfa == Catch::Approx(.01 / (24 * identities)));
      CHECK(result.causalPriorWorkBound == axes + identities * shared);
      CHECK(result.causalPriorMotionTrials == identities * 3 * motions);
      CHECK(result.causalPriorPhaseTrials == identities * 28 * motions);
      CHECK(result.causalPriorEndpointPreviewTrials == identities * 6 * motions);
      if (identities == 5) {
        CHECK(std::string(result.reason) == "causal_prior_work_capacity_exceeded");
        CHECK(result.causalIssuances.empty()); CHECK(result.causalPriorEvaluatedMotions == 0);
        CHECK(result.causalPriorEvaluatedEndpointPreviews == 0);
        continue; // Real excess still refuses the complete cohort without refund.
      }
      CHECK(result.causalPriorEvaluatedMotions == 3 * motions);
      CHECK(result.causalPriorEvaluatedPhases == 28 * motions);
      CHECK(result.causalPriorEvaluatedEndpointPreviews == 6 * motions);
      REQUIRE(result.causalIssuances.size() == 6);
      for (const auto& issued : result.causalIssuances) {
        const auto depth = issued.prior.depth;
        // Independent constructed oracle: dc=+2 has eight phase-aligned
        // samples of amplitude30. The depth8 accelerated anchor84 becomes
        // endpoint100 after its +16-bin residual forecast, outside97 columns;
        // that model alone chooses the supported constant-column path.
        CHECK(issued.prior.delayMotion == (depth == 8 && issued.endpointModel == 1 ? 0 : 2));
        CHECK(issued.prior.dopplerMotion == 0); CHECK(issued.phase == 0);
        CHECK(issued.futureCell / columns == 32);
        const uint64_t expectedColumn = 64u +
          uint64_t(issued.endpointModel ? (depth == 2 ? 1 : depth == 4 ? 5 : 20) : 0) +
          uint64_t(issued.prior.delayMotion ? 2 * depth : 0);
        CHECK(issued.futureCell % columns == expectedColumn);
        CHECK(issued.residualDopplerRate == 0); CHECK(issued.residualFrequencyShift == 0);
        CHECK(issued.cohort == result.causalFrozenCohort);
      }
      rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
      detection::writeIntegration(writer, metrics);
      rapidjson::Document receipt; receipt.Parse(serialized.GetString());
      const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
      CHECK(causal["prior_endpoint_preview_trials"].GetUint64() == 6 * motions);
      CHECK(causal["prior_evaluated_endpoint_previews"].GetUint64() == 6 * motions);
      CHECK(std::string(causal["prior_score_reuse"].GetString()) == "shared_identity_depth_motion_before_endpoint_preview_v1");
      CHECK_FALSE(causal["deduplicated_trials_refunded"].GetBool());
    }
  }
}

TEST_CASE("depth eight motion feasibility is checked at the frozen future endpoint", "[causal-continuation][causal-endpoints]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  Engine::Config config; config.minimumCoherence = 0;
  config.delayMotionBins = 0; config.dopplerMotionBins = 1;
  Engine engine(config);
  Map<std::complex<double>> map(21, 65);
  for (int column = 0; column < 65; ++column) map.delay.push_back(column);
  for (int row = 0; row < 21; ++row) map.doppler.push_back(-100 + 10 * row);
  for (auto& row : map.data) for (auto& value : row) value = {1, 0};
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    engine.process(map, 7, sequence, (sequence - 1) * 10, 100, nullptr, sequence * 10,
      nullptr, nullptr, nullptr, nullptr, nullptr, true);
  constexpr uint64_t source = 10 * 65 + 32, future = 5 * 65 + 32;
  // The source dr=+1 path visits rows10..3, but its future visits rows5..-2.
  CHECK(engine.fixedMotionSupportsCell(8, source, {0, 1}));
  CHECK_FALSE(engine.fixedMotionSupportsCell(8, future, {0, 1}));
  CHECK(engine.fixedMotionSupportsCell(8, source, {0, 0}));
  CHECK(engine.fixedMotionSupportsCell(8, future, {0, 0}));
}

TEST_CASE("causal depth eight retains a supported physical endpoint despite an infeasible tracker row", "[causal-continuation][causal-endpoints]")
{
  using namespace blah2;
  using Issuance = detection::CoherentIntegrationMetrics::CausalIssuance;
  constexpr uint64_t source = 10 * 65 + 32;
  constexpr uint32_t sampleRate = 16800, hopSamples = 1680;
  constexpr double origin = 800. / sampleRate;
  for (bool tiedFallback : {false, true}) {
    std::array<std::optional<Issuance>, 2> baseline;
    for (uint32_t futureArm : {0u, 1u}) {
      CAPTURE(tiedFallback, futureArm);
      detection::CoherentIntegrationConfig config;
      config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
      detection::DetectorIntegration integration(8, track_before_detect::encodeMotionBins(0, 1),
        0, 0, UINT32_MAX, config, {}, {}, 0, sampleRate, 1600);
      Tracker tracker(1, 17, 16, .1, 100, 10000, 1, 0, true);
      CfarDetector1D detector(.01, 1, 4, 0, 0);
      std::array<std::optional<Issuance>, 2> frozen;
      for (uint64_t sequence = 1; sequence <= 16; ++sequence) {
        Map<std::complex<double>> phase(21, 65);
        for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
        for (int row = 0; row < 21; ++row) phase.doppler.push_back(-100 + 10 * row);
        for (uint32_t row = 0; row < phase.rows(); ++row)
          for (uint32_t column = 0; column < phase.cols(); ++column)
            phase.data[row][column] = sequence <= 8 ? std::complex<double>{1, 0} :
              std::polar(1 + .01 * column + .02 * row + .03 * sequence,
                .07 * sequence * sequence + .11 * row * sequence + futureArm * .31 * column);
        if (sequence <= 8) {
          phase.data[10][32] = {10, 0};
          if (tiedFallback) for (uint32_t row = 11; row <= 17; ++row)
            phase.data[row][32] = {10, 0};
          phase.data[sequence + 2][32] = {30, 0}; // Unique NC dr=+1 winner at sourceRow10.
          // Physical centre phase for f(t)=-70+100t, in the producer's
          // uncentred native-DFT gauge. Amplitudes remain a ranking fixture;
          // the independent native-IQ test owns signal acceptance.
          const double time = .1 * double(sequence - 1);
          for (uint32_t row = 0; row < phase.rows(); ++row)
            for (auto& value : phase.data[row]) value *= std::polar(1., 2 * std::acos(-1.) *
              (-70 * time + 50 * time * time - phase.doppler[row] * origin));
        } else if (futureArm) {
          // Change only unseen samples, favoring a different feasible motion
          // from the prior coherent choice. Frozen choices must not move.
          phase.data[tiedFallback ? 5 : 5 + 16 - sequence][32] = {100, 0};
        }
        auto map = std::make_unique<Map<std::complex<double>>>(phase);
        auto metrics = integration.process(map, 7, (sequence - 1) * hopSamples, sequence * hopSamples, true);
        detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, sampleRate};
        input.referenceConditioningIdentity = "prior-only-future-feasible-motion-v1";
        integration.qualifyCoherent(metrics, &input, (sequence - 1) * hopSamples, phase, &detector);
        Detection ordinary(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
        if (sequence == 7 || sequence == 8) {
          // Two ordinary measured hits establish -62.5Hz/s without tracker
          // state mutation, truth input or a wider association gate.
          ordinary = Detection(32, sequence == 7 ? 6.25 : 0., 20);
          ordinary.set_evidence({Detection::Evidence{metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}}});
        }
        const auto tracks = tracker.process(&ordinary, sequence * 100);
        integration.freezeContinuations(tracker, metrics);
        const auto& result = *metrics.coherent;
        CHECK(result.causalPriorEvaluatedMotions <= result.causalPriorMotionTrials);
        CHECK(result.causalPriorEvaluatedPhases <= result.causalPriorPhaseTrials);
        CHECK(result.causalPriorWorkBound <= (uint64_t(1) << 23));
        CHECK(result.causalWorkBound <= detection::CoherentIntegrationMetrics::causalProjectionWorkCapacity);
        CHECK(result.causalFrozen <= 192);
        if (sequence == 8) {
          REQUIRE(tracks->get_n() == 1);
          REQUIRE(tracker.continuationSeeds().size() == 1);
          CHECK(tracker.continuationSeeds().front().acceleration == Catch::Approx(-62.5));
          auto proposed = detection::DetectorIntegration::continuationPredictions(
            tracker, tracker.continuationSeeds().front(), .8);
          CHECK(proposed[1].get_doppler().front() == Catch::Approx(-50.));
          const int proposedRow = int(std::llround((proposed[1].get_doppler().front() + 100) / 10));
          CHECK(proposedRow - 7 < 0); // The obsolete dr=+1 row walk would refuse depth8.
          REQUIRE(result.causalFrozenCohort);
          CHECK(result.causalFrozenCohort->reservedTrials == 6);
          CHECK(result.causalFrozenCohort->testPfa == Catch::Approx(.01 / (4 * 6)));
          CHECK(result.causalIssuedByDepth[2] == 1);
          CHECK(result.causalIssuedIdentitiesByDepth[2] == 1);
          CHECK(result.causalPriorReselectedMotions == 0);
          REQUIRE(metrics.evidence->banks[3].motion[source].doppler == 1);
          const auto& evidence = integration.diagnosticEvidence();
          const double constantMean = evidence.auditPath(source, 8, 0, 0, false).mean;
          const double negativeMean = evidence.auditPath(source, 8, -1, 0, false).mean;
          if (tiedFallback) REQUIRE(constantMean == Catch::Approx(negativeMean));
          else REQUIRE(constantMean > negativeMean);
          for (const auto& issued : result.causalIssuances) if (issued.prior.depth == 8) {
            REQUIRE(issued.endpointModel < frozen.size());
            REQUIRE_FALSE(frozen[issued.endpointModel]);
            frozen[issued.endpointModel] = issued;
            CHECK(issued.sourceCell == source);
            CHECK(issued.futureCell == 18 * 65 + 32);
            CHECK(issued.doppler == Catch::Approx(80.));
            CHECK(int(issued.futureCell / 65) - 7 >= 0);
            CHECK(issued.prior.delayMotion == 0);
            CHECK(issued.prior.dopplerMotion == 1);
            CHECK(issued.dueSequence == 16);
            CHECK(issued.cohort == result.causalFrozenCohort);
            if (!futureArm) baseline[issued.endpointModel] = issued;
            else {
              REQUIRE(baseline[issued.endpointModel]);
              const auto& previous = *baseline[issued.endpointModel];
              CHECK(issued.hypothesis == previous.hypothesis);
              CHECK(issued.futureCell == previous.futureCell);
              CHECK(issued.prior.sequences == previous.prior.sequences);
              CHECK(issued.residualDopplerRate == previous.residualDopplerRate);
              CHECK(issued.residualFrequencyShift == previous.residualFrequencyShift);
            }
          }
          REQUIRE(frozen[0]); REQUIRE_FALSE(frozen[1]);
        }
        if (sequence == 16) {
          // The exact physical geometry evaluates despite opposite fresh
          // power. Model deduplication does not refund the six reserved tests.
          REQUIRE(result.causalObservations.size() == 1);
          CHECK(result.causalEvaluated == 1); CHECK(result.causalRefused == 0);
          CHECK(result.causalChargedTrials == 6);
          for (const auto& observed : result.causalObservations) {
            REQUIRE(observed.endpointModel < frozen.size());
            REQUIRE(frozen[observed.endpointModel]);
            const auto& issued = *frozen[observed.endpointModel];
            CHECK(observed.support.depth == 8);
            CHECK(observed.support.dopplerMotion == issued.prior.dopplerMotion);
            CHECK(observed.cell == issued.futureCell);
            CHECK(observed.cohort == issued.cohort);
            CHECK(observed.residualDopplerRate == issued.residualDopplerRate);
            CHECK(observed.residualFrequencyShift == issued.residualFrequencyShift);
          }
          CHECK(tracker.frame_diagnostics().initiated == 0);
          CHECK(tracker.frame_diagnostics().promotions == 0);
          CHECK(tracker.frame_diagnostics().independentCredits == 0);
        }
      }
    }
  }
}

TEST_CASE("causal cohorts reserve all depths and models before availability", "[causal-continuation][causal-cohort]")
{
  using Cohort = blah2::integration::CausalContinuationCohort;
  for (uint32_t count : {0u, 1u, 32u}) {
    Cohort cohort;
    cohort.epoch = 7; cohort.frozenSequence = 20; cohort.familyPfa = .01 / 4;
    cohort.spanSamples = 15; cohort.hopSamples = 10;
    for (uint32_t index = 0; index < count; ++index) cohort.plannedTrackIds.push_back(std::to_string(index));
    cohort.reserve();
    REQUIRE(cohort.valid());
    CHECK(cohort.reservedTrials == 6 * count);
    CHECK((cohort.dueSequences == std::array<uint64_t, 3>{23, 25, 29}));
    if (!count) {
      CHECK(cohort.testPfa == 0);
      CHECK_FALSE(cohort.permitsToken("0", 7, 20, 23, 2, 0, cohort.familyPfa));
      continue;
    }
    CHECK(cohort.testPfa == cohort.familyPfa / (6 * count));
    for (uint32_t depth : {2u, 4u, 8u}) for (uint32_t model : {0u, 1u})
      CHECK(cohort.permitsToken("0", 7, 20, 21 + depth, depth, model, cohort.familyPfa));
    CHECK_FALSE(cohort.permitsToken("unplanned", 7, 20, 23, 2, 0, cohort.familyPfa));
    CHECK_FALSE(cohort.permitsToken("0", 8, 20, 23, 2, 0, cohort.familyPfa));
    CHECK_FALSE(cohort.permitsToken("0", 7, 21, 23, 2, 0, cohort.familyPfa));
    CHECK_FALSE(cohort.permitsToken("0", 7, 20, 24, 2, 0, cohort.familyPfa));
    CHECK_FALSE(cohort.permitsToken("0", 7, 20, 23, 2, 2, cohort.familyPfa));
    CHECK_FALSE(cohort.permitsToken("0", 7, 20, 23, 3, 0, cohort.familyPfa));
    CHECK_FALSE(cohort.permitsToken("0", 7, 20, 23, 2, 0, 2 * cohort.familyPfa));
    for (uint32_t fault = 0; fault < 8; ++fault) {
      auto malformed = cohort;
      if (fault == 0) --malformed.reservedTrials;
      if (fault == 1) malformed.testPfa *= 2;
      if (fault == 2) malformed.plannedTrackIds.push_back("0");
      if (fault == 3) malformed.hopSamples = 0;
      if (fault == 4) ++malformed.dueSequences[0];
      if (fault == 5) malformed.familyPfa = std::numeric_limits<double>::quiet_NaN();
      if (fault == 6) { malformed.frozenSequence = UINT64_MAX - 1; malformed.reserve(); }
      if (fault == 7) { malformed.plannedTrackIds.resize(33, "extra"); malformed.reserve(); }
      CHECK_FALSE(malformed.valid());
      CHECK_FALSE(malformed.permitsToken("0", 7, 20, 23, 2, 0, cohort.familyPfa));
    }
    // Missing geometry retains the full reservation but authorizes no token.
    cohort.spanSamples = cohort.hopSamples = 0; cohort.reserve();
    REQUIRE(cohort.valid()); CHECK(cohort.reservedTrials == 6 * count);
    CHECK_FALSE(cohort.permitsToken("0", 7, 20, 23, 2, 0, cohort.familyPfa));
  }
  // Different prior cohorts co-mature at one endpoint without sharing a
  // mutable scalar charge. Each depth reserves at most one third of alpha.
  double endpointPfa = 0;
  std::array<Cohort,3> endpointCohorts;
  std::array<const Cohort*,3> due{};
  const std::array<uint32_t, 3> counts{1, 2, 32};
  for (size_t index = 0; index < counts.size(); ++index) {
    auto& cohort=endpointCohorts[index];cohort.epoch = 7; cohort.frozenSequence = 100 - Cohort::depths[index];
    cohort.spanSamples = cohort.hopSamples = 10; cohort.familyPfa = .01 / 4;
    for (uint32_t id = 0; id < counts[index]; ++id) cohort.plannedTrackIds.push_back(std::to_string(id));
    cohort.reserve(); REQUIRE(cohort.valid()); CHECK(cohort.dueSequences[index] == 100);
    CHECK(cohort.reservedTrials == 6 * counts[index]);
    endpointPfa += counts[index] * Cohort::endpointModels * cohort.testPfa;
    due[index]=&cohort;
  }
  CHECK(endpointPfa == Catch::Approx(.01 / 4));
  for(uint32_t mask=0;mask<8;++mask) {
    auto selected=due;uint64_t expectedTrials=0;unsigned depths=0;
    for(size_t index=0;index<3;++index)if(mask&(1u<<index)) {
      expectedTrials+=2*counts[index];++depths;
    } else selected[index]=nullptr;
    double charged=0;uint64_t trials=0;
    REQUIRE(Cohort::endpointCharge(selected,7,100,.01/4,charged,trials));
    CHECK(trials==expectedTrials);CHECK(charged==Catch::Approx((.01/4)*depths/3));
    CHECK(charged<=.01/4);CHECK(Cohort::ordinaryFraction==.75); // No omission refund.
  }
  for(unsigned fault=0;fault<6;++fault) {
    auto malformed=endpointCohorts;auto selected=due;
    for(size_t index=0;index<3;++index)selected[index]=&malformed[index];
    if(fault==0)++malformed[0].epoch;
    if(fault==1)++malformed[0].dueSequences[0];
    if(fault==2)malformed[0].testPfa*=2;
    if(fault==3){malformed[0].familyPfa*=2;malformed[0].reserve();}
    if(fault==4)selected[1]=selected[0];
    if(fault==5){malformed[0].plannedTrackIds.clear();malformed[0].reserve();}
    double charged=0;uint64_t trials=0;
    CHECK_FALSE(Cohort::endpointCharge(selected,7,100,.01/4,charged,trials));
  }
}

TEST_CASE("hybrid allocation scales every ordinary family once and never refunds unavailable phase", "[causal-continuation][causal-cohort]")
{
  using namespace blah2;
  using namespace pipeline;
  using Cohort=integration::CausalContinuationCohort;
  REQUIRE_THROWS_AS(detection::parseCoherentResearchPolicy(
    "coherent_causal_confirmed_continuation_research_v1"),std::invalid_argument);
  for(const uint32_t depth:{4u,8u})for(const uint32_t motion:{0u,1u})for(const double spatial:{1.,4.}) {
    ProductConfig config;config.integrationCpis=depth;
    config.integrationMotion=track_before_detect::encodeMotionBins(motion,motion);
    config.coherentIntegration.policy=detection::CoherentResearchPolicy::causalContinuationV2;
    config.coherentIntegration.upstreamSpatialTrials=spatial;
    config.beamCount=uint32_t(spatial);config.beamTolerance=0;
    config.pfa=.01/spatial;config.guard=1;config.train=4;
    config.minimumDoppler=0;config.minimumDelay=0;config.minimumSnr=100;
    config.trackerM=1;config.trackerN=17;config.trackerDelete=16;
    ProductStages fullPower{RadarPlan(config)};
    auto matched=config;matched.pfa*=Cohort::ordinaryFraction;
    ProductStages matchedPower{RadarPlan(matched)};
    config.coherentIntegration.enabled=true;
    const RadarPlan plan(config);ProductStages hybrid{plan};
    CHECK(plan.identity()!=fullPower.planIdentity());
    CHECK(plan.identity().find(Cohort::jointPolicy)!=std::string::npos);
    CHECK(hybrid.detector.falseAlarmProbability()==config.pfa); // Nominal alpha is not scaled twice.
    CHECK(plan.residentDetector().pfa==config.pfa*Cohort::ordinaryFraction);
    for(uint32_t pass=0;pass<track_before_detect::detectorPassCount(depth);++pass) {
      const auto trials=track_before_detect::passTrials(depth,motion,motion,pass);
      const auto cpu=hybrid.detector.forIntegration(track_before_detect::passDepth(depth,pass),
        trials/Cohort::ordinaryFraction);
      CHECK(cpu->falseAlarmProbability()==Catch::Approx(plan.residentDetector().pfa/trials));
    }
    const double fullThreshold=8*std::expm1(-std::log(config.pfa/2)/8);
    const double hybridThreshold=8*std::expm1(-std::log(config.pfa*Cohort::ordinaryFraction/2)/8);
    auto map=std::make_unique<Map<std::complex<double>>>(3,33);
    map->doppler={-10,0,10};for(int col=0;col<33;++col)map->delay.push_back(col);
    for(auto& row:map->data)for(auto& value:row)value={1,0};
    map->data[1][16]={std::sqrt((fullThreshold+hybridThreshold)/2),0};map->set_metrics();
    auto fullMap=std::make_unique<Map<std::complex<double>>>(*map);
    auto matchedMap=std::make_unique<Map<std::complex<double>>>(*map);
    const Position position{7,0,10,100,true};
    const std::vector<uint32_t> beams(3*33,1);
    const auto spatialAt=[&](uint32_t row,uint32_t column){return beams.at(row*33+column);};
    const auto baseline=fullPower.process(fullMap,position,true,{},&beams,spatialAt);
    const auto control=matchedPower.process(matchedMap,position,true,{},&beams,spatialAt);
    const auto candidate=hybrid.process(map,position,true,{},&beams,spatialAt); // Deliberately absent phase.
    REQUIRE(candidate.integration);REQUIRE(candidate.integration->coherent);
    CHECK(candidate.integration->ordinaryPfaFraction==.75);
    CHECK(candidate.integration->coherent->nominalPfa==Catch::Approx(.01));
    CHECK(candidate.integration->coherent->causalEvaluated==0);
    CHECK(candidate.detections->primary_sha256()==control.detections->primary_sha256());
    CHECK(candidate.detections->get_nDetections()==0);
    CHECK(baseline.detections->get_nDetections()==1); // Ordinary loss is explicit, never hidden as parity.
    hybrid.reset();const auto reset=hybrid.process(map,{8,0,10,200,true},true,{},&beams,spatialAt);
    CHECK(reset.integration->ordinaryPfaFraction==.75);
  }
}

TEST_CASE("rolling causal pending capacity is exact and overflow cannot refund a cohort", "[causal-continuation][causal-cohort]")
{
  using Metrics = blah2::detection::CoherentIntegrationMetrics;
  CHECK(Metrics::causalEndpointCapacity == 192);
  CHECK(Metrics::causalPendingCapacity(10, 10) == 896);
  CHECK(Metrics::causalPendingCapacity(15, 10) == 1088);
  CHECK(Metrics::causalPendingCapacity(20, 10) == 1088);
  CHECK(Metrics::causalPendingCapacity(0, 10) == 0);
  CHECK(Metrics::causalPendingCapacity(10, 0) == 0);
  const uint64_t largest = (UINT64_MAX / 64 - 11) / 3;
  CHECK(Metrics::causalPendingCapacity(largest, 1) == 64 * (3 * largest + 11));
  CHECK(Metrics::causalPendingCapacity(largest + 1, 1) == 0);
  Metrics::CausalCohort cohort; cohort.epoch = 7; cohort.frozenSequence = 1;
  cohort.plannedTrackIds = {"track"}; cohort.spanSamples = largest + 1; cohort.hopSamples = 1;
  cohort.familyPfa = .01 / 4; cohort.reserve();
  REQUIRE(cohort.valid()); CHECK(cohort.reservedTrials == 6);
  CHECK(cohort.testPfa == Catch::Approx(.01 / (4 * 6)));
  CHECK(Metrics::causalPendingCapacity(cohort.spanSamples, cohort.hopSamples) == 0);
}

TEST_CASE("causal terminal dispositions preserve exact identity and bounded accounting", "[causal-continuation][causal-dispositions]")
{
  using namespace blah2::detection;
  IntegrationMetrics integration;
  integration.coherent=std::make_shared<CoherentIntegrationMetrics>();
  auto& result=*integration.coherent;
  result.policy=CoherentResearchPolicy::causalContinuationV2;
  result.nominalPfa=.01;
  constexpr uint64_t exact=9007199254740993ULL;
  CoherentIntegrationMetrics::CausalExclusion token{"identity",exact,exact+1,exact+9,49,8,1,
    "causal_work_capacity_exceeded",false};
  result.causalDue=2;result.causalEvaluated=1;
  result.excludeDue(token);
  token.trackId="identity-second";token.attempted=true;token.reason="causal_training_unavailable";
  result.excludeDue(token);
  token.attempted=false;token.dueSequence+=2;token.reason="pilot_quality";
  result.cancelToken(token);
  CHECK(result.dueDispositionComplete());
  result.causalObservations.emplace_back();++result.causalDue;++result.causalEvaluated;
  CHECK(result.dueDispositionComplete());
  --result.causalEvaluated;CHECK_FALSE(result.dueDispositionComplete());
  result.causalObservations.clear();--result.causalDue;
  rapidjson::Document receipt;receipt.Parse(causalReceiptForParity(integration).c_str());
  REQUIRE_FALSE(receipt.HasParseError());
  CHECK(std::string(receipt["disposition_schema"].GetString())=="causal-due-dispositions-v1");
  CHECK(receipt["due_disposition_complete"].GetBool());
  CHECK(receipt["due_frozen_candidates"].GetUint64()==2);
  CHECK(receipt["tested_frozen_candidates"].GetUint64()==0);
  CHECK(receipt["evaluated_frozen_candidates"].GetUint64()==1);
  CHECK(receipt["refused_frozen_candidates"].GetUint64()==2);
  REQUIRE(receipt["due_exclusions"].Size()==2);
  const auto& excluded=receipt["due_exclusions"][0];
  CHECK(std::string(excluded["epoch_exact"].GetString())==std::to_string(exact));
  CHECK(std::string(excluded["frozen_sequence_exact"].GetString())==std::to_string(exact+1));
  CHECK(std::string(excluded["due_sequence_exact"].GetString())==std::to_string(exact+9));
  CHECK(excluded["depth"].GetUint()==8);CHECK(excluded["cell"].GetUint64()==49);
  CHECK(excluded["endpoint_model"].GetUint()==1);CHECK_FALSE(excluded["attempted"].GetBool());
  CHECK(receipt["due_exclusions"][1]["attempted"].GetBool());
  REQUIRE(receipt["cancelled_tokens"].Size()==1);
  CHECK(std::string(receipt["cancelled_tokens"][0]["due_sequence_exact"].GetString())==std::to_string(exact+11));
  CoherentIntegrationMetrics bounded;
  for(uint32_t i=0;i<=CoherentIntegrationMetrics::causalEndpointCapacity;++i) {
    ++bounded.causalDue;bounded.excludeDue(token);
  }
  for(uint32_t i=0;i<=CoherentIntegrationMetrics::causalCancellationCapacity;++i)bounded.cancelToken(token);
  CHECK(bounded.causalDueExclusions.size()==192);CHECK(bounded.causalDueExclusionsOmitted==1);
  CHECK(bounded.causalCancelledTokens.size()==896);CHECK(bounded.causalCancelledOmitted==1);
  CHECK_FALSE(bounded.dueDispositionComplete());
  bounded={};CHECK(bounded.dueDispositionComplete());
  CHECK(bounded.causalDueExclusions.empty());CHECK(bounded.causalCancelledTokens.empty());
}

TEST_CASE("causal qualification loss dispositions current due and future cancelled tokens", "[causal-continuation][causal-dispositions]")
{
  using namespace blah2;
  using Metrics=detection::CoherentIntegrationMetrics;
  using Key=std::tuple<std::string,uint64_t,uint64_t,uint64_t,uint32_t,uint64_t,uint32_t>;
  for(uint32_t fault=0;fault<7;++fault) {
    CAPTURE(fault);
    detection::CoherentIntegrationConfig config;
    config.enabled=true;config.policy=detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8,0,0,0,UINT32_MAX,config);
    Tracker tracker(1,17,16,.1,0,10000,1e-6,0,false,{},false);
    CfarDetector1D detector(.01,1,4,0,0);
    std::set<Key> pending;
    std::shared_ptr<const Metrics::CausalCohort> changed;
    bool injected=false,excluded=false;
    const uint64_t stop=fault==6?3:16; // At three, the first issued token is future-only.
    for(uint64_t sequence=1;sequence<=stop;++sequence) {
      Map<std::complex<double>> phase(3,33);
      for(int column=0;column<33;++column)phase.delay.push_back(column);
      phase.doppler={-10,0,10};
      for(auto& row:phase.data)for(auto& value:row)value={1,0};
      phase.data[1][16]={30,0};
      auto map=std::make_unique<Map<std::complex<double>>>(phase);
      auto metrics=integration.process(map,7,(sequence-1)*10,sequence*10,true);
      detection::CoherentIntegrationInput input{&phase,nullptr,std::complex<double>{1,0},100};
      input.referenceConditioningIdentity="terminal-disposition-fixture-v1";
      const auto powerGeometry=phase;
      const char* failure=nullptr;
      if(sequence==stop&&(fault<4||fault==6)) {
        if(fault==0)failure="phase_or_lineage_unavailable";
        if(fault==1||fault==6){input.pilot=std::complex<double>{0,0};failure="pilot_quality";}
        if(fault==2){input.referenceConditioningIdentity="changed";failure="causal_conditioning_identity_changed";}
        if(fault==3){phase.delay[0]-=1;failure="phase_power_geometry_mismatch";}
      }
      integration.qualifyCoherent(metrics,failure&&fault==0?nullptr:&input,(sequence-1)*10,powerGeometry,&detector);
      auto& result=*metrics.coherent;
      CAPTURE(sequence,result.reason);
      REQUIRE(result.dueDispositionComplete());
      for(const auto& observed:result.causalObservations)
        REQUIRE(pending.erase({observed.trackId,observed.support.epoch,observed.frozenSequence,
          observed.support.newestSequence,observed.support.depth,observed.cell,observed.endpointModel})==1);
      const auto terminal=[&](const auto& tokens,bool cancelled) {
        for(const auto& token:tokens) {
          CHECK(token.epoch==metrics.window.epoch);
          CHECK((cancelled ? token.dueSequence > sequence : token.dueSequence == sequence));
          REQUIRE(pending.erase({token.trackId,token.epoch,token.frozenSequence,
            token.dueSequence,token.depth,token.cell,token.endpointModel})==1);
          if(failure){CHECK(std::string(token.reason)==failure);CHECK_FALSE(token.attempted);}
          if((fault==4||fault==5)&&sequence==10&&token.frozenSequence==8&&token.depth==2) {
            excluded=true;CHECK(token.attempted==(fault==5));
            CHECK(std::string(token.reason)==(fault==4?"causal_endpoint_family_budget_exceeded":
              "causal_token_cohort_or_geometry_invalid"));
          }
        }
      };
      terminal(result.causalDueExclusions,false);terminal(result.causalCancelledTokens,true);
      if(failure) {
        REQUIRE(result.causalCancelled>0);
        if(fault==6) {
          CHECK(result.causalDue==0);CHECK(result.causalEndpointPlannedTrials==0);
          CHECK(result.causalEndpointPlannedPfa==0);
        } else {
          REQUIRE(result.causalDue>0);
          // All three co-maturing depths retain both planned endpoint slots,
          // including deduplicated models; future cancellations add nothing.
          CHECK(result.causalEndpointPlannedTrials==6);
          CHECK(result.causalEndpointPlannedPfa==Catch::Approx(.01/4));
        }
        CHECK(result.causalEvaluated==0);CHECK(result.causalObservations.empty());CHECK(pending.empty());
      }
      for(const auto& token:pending)CHECK(std::get<3>(token)>sequence);
      Detection ordinary(std::vector<double>{16.},std::vector<double>{0.},std::vector<double>{20.});
      ordinary.set_evidence({{metrics.window.epoch,sequence,1,0,0,0,{sequence},{}}});
      tracker.process(&ordinary,sequence*100);integration.freezeContinuations(tracker,metrics);
      for(const auto& token:result.causalIssuances) {
        REQUIRE(token.cohort);
        REQUIRE(pending.emplace(token.trackId,token.prior.epoch,token.cohort->frozenSequence,
          token.dueSequence,token.prior.depth,token.futureCell,token.endpointModel).second);
      }
      if(sequence==8&&(fault==4||fault==5)) {
        changed=result.causalFrozenCohort;REQUIRE(changed);REQUIRE_FALSE(result.causalIssuances.empty());
        // Controlled corruption of the originally mutable allocation exercises
        // refusal accounting; production shares it only as immutable data.
        auto mutableCohort=std::const_pointer_cast<Metrics::CausalCohort>(changed);
        if(fault==4)mutableCohort->testPfa*=2;
        else {mutableCohort->spanSamples=9;REQUIRE(mutableCohort->valid());}
        injected=true;
      }
    }
    if(fault==4||fault==5){CHECK(injected);CHECK(excluded);}
  }
}

TEST_CASE("rolling causal depths co-mature after ordinary refreshes and clear on reset", "[causal-continuation][causal-cohort]")
{
  using namespace blah2;
  for (uint32_t identities : {1u, 32u}) {
    CAPTURE(identities);
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8, 0, 0, 0, UINT32_MAX, config);
    Tracker tracker(1, 17, 16, .1, 0, 10000, 1e-6, 0, false, {}, false);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    std::shared_ptr<const detection::CoherentIntegrationMetrics::CausalCohort> depthEightCohort;
    for (uint64_t sequence = 1; sequence <= 18; ++sequence) {
      if (sequence == 18) { integration.reset(); tracker.reset(); }
      Map<std::complex<double>> phase(36, 65);
      for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
      for (int row = 0; row < 36; ++row) phase.doppler.push_back(-700 + 40 * row);
      for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
      auto map = std::make_unique<Map<std::complex<double>>>(phase);
      auto metrics = integration.process(map, sequence == 18 ? 8 : 7,
        (sequence - 1) * 10, sequence * 10, true);
      detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
      input.referenceConditioningIdentity = "rolling-cohort-single-miss-v1";
      integration.qualifyCoherent(metrics, &input, (sequence - 1) * 10, phase, &detector);
      std::vector<double> delay, doppler, snr;
      std::vector<Detection::Evidence> evidence;
      if (sequence <= 16) for (uint32_t index = 0; index < identities; ++index) {
        delay.push_back(8 + 1.5 * index); doppler.push_back(-680. + 40. * index); snr.push_back(20);
        evidence.push_back({metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}});
      }
      if (sequence <= 16) REQUIRE(doppler.front() == -680.); // No unsigned wrap outside the map.
      Detection ordinary(delay, doppler, snr); ordinary.set_evidence(evidence);
      tracker.process(&ordinary, sequence * 100);
      integration.freezeContinuations(tracker, metrics);
      const auto& result = *metrics.coherent;
      CAPTURE(sequence, result.reason, result.causalPriorCells, result.causalPriorRefusals.size());
      REQUIRE(result.causalFrozenCohort);
      CHECK(result.causalFrozenCohort->reservedTrials == (sequence <= 16 ? 6 * identities : 0));
      CHECK(result.causalFrozen <= result.causalPendingTrialCapacity);
      CHECK(result.causalEvaluated <= 192);
      if (sequence == 8) {
        REQUIRE(result.causalPriorRefusals.empty());
        REQUIRE(result.causalIssuedByDepth[2] == identities);
      }
      if (sequence == 9) depthEightCohort = result.causalFrozenCohort;
      if (sequence == 16) CHECK(result.causalFrozen == 14 * identities); // Dedup retains half the reserved slots.
      if (sequence == 17) {
        REQUIRE(depthEightCohort);
        CHECK(result.causalPendingTrialCapacity == 896);
        CHECK(result.causalEvaluated == 3 * identities);
        REQUIRE(result.causalObservations.size() == 3 * identities);
        CHECK(result.causalChargedTrials == 18 * identities);
        std::array<uint32_t, 3> observedByDepth{};
        double endpointAlpha = 0;
        for (const auto& observed : result.causalObservations) {
          const auto depth = observed.support.depth;
          ++observedByDepth[depth == 2 ? 0 : depth == 4 ? 1 : 2];
          REQUIRE(observed.cohort);
          CHECK(observed.frozenSequence == uint64_t{17} - depth);
          CHECK(observed.cohort->reservedTrials == 6 * identities);
          endpointAlpha += observed.cohort->testPfa;
          if (depth == 8) CHECK(observed.cohort == depthEightCohort);
        }
        CHECK((observedByDepth == std::array<uint32_t, 3>{identities, identities, identities}));
        CHECK(endpointAlpha <= .01 / 4);
        CHECK(result.causalAccepted == 0);
      }
      if (sequence == 18) {
        CHECK(result.causalFrozen == 0); CHECK(result.causalEvaluated == 0);
        CHECK(result.causalObservations.empty()); CHECK(result.causalIssuances.empty());
      }
    }
  }
}

TEST_CASE("co-maturing fractional causal tokens share a bounded executor and physical endpoints", "[causal-continuation][causal-fractional]")
{
  using namespace blah2;
  constexpr uint32_t rate = 2112, rows = 33, columns = 65;
  detection::CoherentIntegrationConfig config;
  config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  config.refineDopplerPhase = true;
  detection::DetectorIntegration integration(8, 0, 0, 0, UINT32_MAX, config, {}, {}, 0, rate, 2048);
  Tracker tracker(1, 17, 16, 1, 0, 10000, 1e-6, 0, false, {}, false);
  CfarDetector1D detector(.01, 1, 4, 0, 0);
  for (uint64_t sequence = 1; sequence <= 17; ++sequence) {
    Map<std::complex<double>> phase(rows, columns);
    for (uint32_t column = 0; column < columns; ++column) phase.delay.push_back(int(column));
    for (uint32_t row = 0; row < rows; ++row) phase.doppler.push_back(int(row) - 16);
    // This analytic CAF fixture tests scheduling/metadata only. Acceptance of
    // the complex finite-DFT operator is owned by the physical-IQ oracle.
    const auto value = std::polar(1., 2 * std::acos(-1.) * .25 * sequence);
    for (auto& row : phase.data) for (auto& cell : row) cell = value;
    phase.data[13][16] = phase.data[19][32] = 30. * value;
    auto map = std::make_unique<Map<std::complex<double>>>(phase);
    auto metrics = integration.process(map, 7, (sequence - 1) * rate, sequence * rate, true);
    detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, rate};
    input.referenceConditioningIdentity = "co-maturing-off-grid-executor-v1";
    integration.qualifyCoherent(metrics, &input, (sequence - 1) * rate, phase, &detector);
    Detection ordinary(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    if (sequence <= 16) {
      ordinary = Detection({16, 32}, {-3, 3}, {20, 20});
      ordinary.set_evidence({
        Detection::Evidence{metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}},
        Detection::Evidence{metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}}});
    }
    tracker.process(&ordinary, sequence * 1000);
    integration.freezeContinuations(tracker, metrics);
    const auto& result = *metrics.coherent;
    CAPTURE(sequence, result.reason);
    REQUIRE(result.causalRefused == 0);
    const uint32_t warmingDepths = sequence < 2 ? 3 : sequence < 4 ? 2 : sequence < 8 ? 1 : 0;
    REQUIRE(result.causalPriorRefusals.size() == 2 * warmingDepths);
    for (const auto& refusal : result.causalPriorRefusals) {
      CHECK(refusal.depth > sequence);
      CHECK(refusal.reason == (sequence == 1 ? "causal_sampling_contract_unavailable" :
        "power_prior_depth_unavailable"));
      CHECK(refusal.evaluatedPhases == 0); CHECK(refusal.validPhaseCuts == 0);
    }
    CHECK(result.causalWorkBound <= detection::CoherentIntegrationMetrics::causalProjectionWorkCapacity);
    for (const auto& issued : result.causalIssuances)
      CHECK(issued.doppler == Catch::Approx(phase.doppler[issued.futureCell / columns] + .25));
    if (sequence == 17) {
      REQUIRE(result.causalObservations.size() == 6);
      CHECK(result.causalChargedTrials == 36);
      std::array<uint32_t, 3> depths{};
      for (const auto& observed : result.causalObservations)
        ++depths[observed.support.depth == 2 ? 0 : observed.support.depth == 4 ? 1 : 2];
      CHECK((depths == std::array<uint32_t, 3>{2, 2, 2}));
      REQUIRE_FALSE(result.causalMeasurements.empty());
      for (const auto& measured : result.causalMeasurements)
        CHECK(measured.doppler == Catch::Approx(phase.doppler[measured.cell / columns] + .25));
    }
  }
}

TEST_CASE("native 601 row due projections admit bounded depth eight batches and refuse excess work", "[causal-continuation][causal-projection-capacity]")
{
  using namespace blah2;
  using Metrics = detection::CoherentIntegrationMetrics;
  constexpr uint32_t rows = 601, columns = 65, rate = rows * 1996;
  // Full finite-DFT coefficients, raw strips, range taps, and preparation;
  // numerical reuse or a shared executor must never discount this charge.
  constexpr uint64_t perDepthWork = (13 + 3 * 15) * rows * 2 + 13 * 25 + 3 * rows * 40 + 3 * 128;
  STATIC_REQUIRE(8 * perDepthWork > (uint64_t(1) << 20));
  STATIC_REQUIRE(3 * 8 * perDepthWork <= Metrics::causalProjectionWorkCapacity);
  STATIC_REQUIRE(8 * 8 * perDepthWork > Metrics::causalProjectionWorkCapacity);
  constexpr std::array<uint32_t, 8> trackColumns{18, 21, 25, 30, 34, 39, 43, 47};
  for (uint32_t identities : {1u, 3u, 8u}) {
    CAPTURE(identities);
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8, track_before_detect::encodeMotionBins(0, 0, true),
      -.01, 0, UINT32_MAX, config, {}, {}, 0, rate, (rows - 1) * 1996);
    Tracker tracker(1, 17, 16, 1, 0, 10000, 1e-6, 0, false, {}, false);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    std::shared_ptr<const Metrics::CausalCohort> cohort;
    for (uint64_t sequence = 1; sequence <= 16; ++sequence) {
      Map<std::complex<double>> phase(rows, columns);
      for (uint32_t column = 0; column < columns; ++column) phase.delay.push_back(int(column));
      for (uint32_t row = 0; row < rows; ++row) phase.doppler.push_back(int(row) - 300);
      constexpr double origin = double((rows - 1) * 1996) / (2 * rate);
      const double time = sequence - 1;
      for (uint32_t row = 0; row < rows; ++row) {
        const double frequency = phase.doppler[row];
        const auto value = std::polar(1., 2 * std::acos(-1.) *
          ((frequency + .25) * time - frequency * origin));
        for (auto& cell : phase.data[row]) cell = value;
      }
      for (uint32_t at = 0; at < identities; ++at) {
        const double frequency = -35. + 10 * at;
        phase.data[265 + 10 * at][trackColumns[at]] = std::polar(30.,
          2 * std::acos(-1.) * ((frequency + .25) * time - frequency * origin));
      }
      auto map = std::make_unique<Map<std::complex<double>>>(phase);
      const uint64_t first = (sequence - 1) * rate;
      auto metrics = integration.process(map, 7, first, first + rate, true);
      detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, rate};
      input.referenceConditioningIdentity = "native-due-projection-capacity-v1";
      integration.qualifyCoherent(metrics, &input, first, phase, &detector);
      if (sequence <= 8) {
        std::vector<double> delay, doppler;
        for (uint32_t at = 0; at < identities; ++at) {
          delay.push_back(trackColumns[at]); doppler.push_back(-35. + 10 * at);
        }
        Detection ordinary(delay, doppler, std::vector<double>(identities, 20));
        ordinary.set_evidence(std::vector<Detection::Evidence>(identities,
          Detection::Evidence{metrics.window.epoch, metrics.window.newestSequence,
            1, 0, 0, 0, {metrics.window.newestSequence}, {}}));
        tracker.process(&ordinary, sequence * 1000);
      }
      if (sequence == 8) {
        REQUIRE(tracker.continuationSeeds().size() == identities);
        integration.freezeContinuations(tracker, metrics);
        for (const auto& refusal : metrics.coherent->causalPriorRefusals) {
          UNSCOPED_INFO("refusal track=" << refusal.trackId << " depth=" << refusal.depth <<
            " reason=" << refusal.reason << " detail=" << refusal.detail <<
            " source=" << refusal.sourceCell << " future=" << refusal.futureCell);
        }
        REQUIRE(metrics.coherent->causalPriorRefusals.empty());
        CHECK((metrics.coherent->causalIssuedByDepth == std::array<uint32_t, 3>{identities, identities, identities}));
        cohort = metrics.coherent->causalFrozenCohort;
        REQUIRE(cohort); CHECK(cohort->reservedTrials == 6 * identities);
      }
      if (sequence != 10 && sequence != 12 && sequence != 16) continue;
      const auto& result = *metrics.coherent;
      CAPTURE(sequence, result.reason, result.causalWorkBound);
      const uint32_t depth = uint32_t(sequence - 8);
      REQUIRE(result.causalWorkBound == identities * depth * perDepthWork);
      const bool admitted = result.causalWorkBound <= Metrics::causalProjectionWorkCapacity;
      CHECK(result.causalEvaluated == (admitted ? identities : 0));
      CHECK(result.causalRefused == (admitted ? 0 : identities));
      CHECK(result.causalDue==identities);CHECK(result.dueDispositionComplete());
      CHECK(result.causalEndpointPlannedTrials==2*identities);
      CHECK(result.causalEndpointPlannedPfa==Catch::Approx(.01/12));
      CHECK(result.causalDueExclusions.size()==(admitted?0:identities));
      for(const auto& token:result.causalDueExclusions) {
        CHECK_FALSE(token.attempted);CHECK(std::string(token.reason)=="causal_work_capacity_exceeded");
        CHECK(token.dueSequence==sequence);CHECK(token.depth==depth);
      }
      REQUIRE(result.causalObservations.size() == (admitted ? identities : 0));
      if (admitted) {
        CHECK(result.causalChargedTrials == cohort->reservedTrials);
        for (const auto& observed : result.causalObservations) {
          CHECK(observed.support.depth == depth); CHECK(observed.cohort == cohort);
          CHECK(observed.cohort->testPfa == Catch::Approx(.01 / (4 * 6 * identities)));
        }
      } else {
        CHECK(std::string(result.reason) == "causal_work_capacity_exceeded");
        CHECK(result.causalMeasurements.empty());
      }
      CHECK(cohort->reservedTrials == 6 * identities); // Refusal never refunds the frozen cohort.
      rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
      detection::writeIntegration(writer, metrics);
      rapidjson::Document receipt; receipt.Parse(serialized.GetString());
      const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
      CHECK(causal["work_bound"].GetUint64() == result.causalWorkBound);
      CHECK(causal["work_capacity"].GetUint64() == Metrics::causalProjectionWorkCapacity);
      CHECK(causal["projection_workers"].GetUint() == 2);
      CHECK_FALSE(causal["refused_trials_refunded"].GetBool());
    }
  }
}

TEST_CASE("causal projection and prior work capacity scale linearly with spatial channel count", "[causal-continuation][causal-capacity-multichannel]")
{
  using namespace blah2;
  using Metrics = detection::CoherentIntegrationMetrics;
  STATIC_REQUIRE(Metrics::causalProjectionWorkCapacityForChannels(0) == Metrics::causalProjectionWorkCapacity);
  STATIC_REQUIRE(Metrics::causalProjectionWorkCapacityForChannels(1) == Metrics::causalProjectionWorkCapacity);
  STATIC_REQUIRE(Metrics::causalProjectionWorkCapacityForChannels(5) == 3 * Metrics::causalProjectionWorkCapacity);
  STATIC_REQUIRE(Metrics::causalProjectionWorkCapacityForChannels(8) == (Metrics::causalProjectionWorkCapacity * 9) / 2);
  STATIC_REQUIRE(Metrics::causalProjectionWorkCapacityForChannels(16) == Metrics::causalProjectionWorkCapacityForChannels(8));
  STATIC_REQUIRE(Metrics::causalPriorWorkCapacityForChannels(0) == Metrics::causalPriorWorkCapacity);
  STATIC_REQUIRE(Metrics::causalPriorWorkCapacityForChannels(1) == Metrics::causalPriorWorkCapacity);
  STATIC_REQUIRE(Metrics::causalPriorWorkCapacityForChannels(5) == 3 * Metrics::causalPriorWorkCapacity);
  STATIC_REQUIRE(Metrics::causalPriorWorkCapacityForChannels(8) == (Metrics::causalPriorWorkCapacity * 9) / 2);
  STATIC_REQUIRE(Metrics::causalPriorWorkCapacityForChannels(16) == Metrics::causalPriorWorkCapacityForChannels(8));

  // Verify live 5-channel array admits co-maturing depth-8 hypotheses that exceed
  // the 1-channel baseline (8,388,608) while remaining within the 5-channel ceiling (25,165,824).
  constexpr uint32_t rows = 601, columns = 65, channels = 5, beams = 2, rate = rows * 1996;
  constexpr uint64_t perDepthWork5ch = (13 + 3 * 15) * rows * (channels + 1) + 13 * (16 + channels + 8) + 3 * rows * 40 + 3 * 128;
  // 5 identities at depth 8: exceeds 1-ch cap (>8.39M) yet fits cleanly inside 5-ch cap (<=25.17M).
  STATIC_REQUIRE(5 * 8 * perDepthWork5ch > Metrics::causalProjectionWorkCapacity);
  STATIC_REQUIRE(5 * 8 * perDepthWork5ch <= Metrics::causalProjectionWorkCapacityForChannels(channels));
  constexpr std::array<uint32_t, 5> trackColumns{18, 24, 30, 36, 42};
  detection::CoherentIntegrationConfig config;
  config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  detection::DetectorIntegration integration(8, track_before_detect::encodeMotionBins(0, 0, true),
    -.01, beams, UINT32_MAX, config, {}, {}, 0, rate, (rows - 1) * 1996);
  Tracker tracker(1, 17, 16, 1, 0, 10000, 1e-6, 0, false, {}, false);
  tracker.configureSpatialAssociation(beams, 1, 0);
  CfarDetector1D detector(.01, 1, 4, 0, 0);
  std::vector<std::complex<double>> spatialWeights(beams * channels, std::complex<double>(1.0 / std::sqrt(double(channels)), 0.0));
  for (uint64_t sequence = 1; sequence <= 16; ++sequence) {
    Map<std::complex<double>> phase(rows, columns);
    for (uint32_t column = 0; column < columns; ++column) phase.delay.push_back(int(column));
    for (uint32_t row = 0; row < rows; ++row) phase.doppler.push_back(int(row) - 300);
    constexpr double origin = double((rows - 1) * 1996) / (2 * rate);
    const double time = sequence - 1;
    for (uint32_t row = 0; row < rows; ++row) {
      const double frequency = phase.doppler[row];
      const auto value = std::polar(1., 2 * std::acos(-1.) * ((frequency + .25) * time - frequency * origin));
      for (auto& cell : phase.data[row]) cell = value;
    }
    for (uint32_t at = 0; at < 5; ++at) {
      const double frequency = -30. + 15 * at;
      phase.data[270 + 15 * at][trackColumns[at]] = std::polar(30.,
        2 * std::acos(-1.) * ((frequency + .25) * time - frequency * origin));
    }
    auto map = std::make_unique<Map<std::complex<double>>>(phase);
    std::vector<uint32_t> observedBeams(size_t(rows) * columns, 1u);
    const uint64_t first = (sequence - 1) * rate;
    auto metrics = integration.process(map, 7, first, first + rate, true, &observedBeams);
    std::vector<std::shared_ptr<Map<std::complex<double>>>> chanMaps;
    auto sharedChan = std::make_shared<Map<std::complex<double>>>(phase);
    for (uint32_t c = 0; c < channels; ++c) chanMaps.push_back(sharedChan);
    detection::CoherentIntegrationInput input{&phase, &observedBeams, std::complex<double>{1, 0}, rate};
    input.referenceConditioningIdentity = "native-5ch-capacity-v1";
    input.channelMaps = &chanMaps;
    input.spatialWeights = &spatialWeights;
    input.spatialBeams = beams;
    input.spatialChannels = channels;
    integration.qualifyCoherent(metrics, &input, first, phase, &detector);
    REQUIRE(metrics.coherent != nullptr);
    CHECK(metrics.coherent->causalWorkCapacity == Metrics::causalProjectionWorkCapacityForChannels(channels));
    CHECK(metrics.coherent->causalPriorSelectionWorkCapacity == Metrics::causalPriorWorkCapacityForChannels(channels));
    if (sequence <= 8) {
      std::vector<double> delay, doppler;
      for (uint32_t at = 0; at < 5; ++at) {
        delay.push_back(trackColumns[at]); doppler.push_back(-30. + 15 * at);
      }
      Detection ordinary(delay, doppler, std::vector<double>(5, 20));
      ordinary.set_spatial(std::vector<uint32_t>(5, 1u));
      ordinary.set_evidence(std::vector<Detection::Evidence>(5,
        Detection::Evidence{metrics.window.epoch, metrics.window.newestSequence,
          1, 0, 0, 0, {metrics.window.newestSequence}, {}}));
      tracker.process(&ordinary, sequence * 1000);
    }
    if (sequence == 8) {
      REQUIRE(tracker.continuationSeeds().size() == 5);
      integration.freezeContinuations(tracker, metrics);
      for (const auto& refusal : metrics.coherent->causalPriorRefusals) {
        UNSCOPED_INFO("refusal track=" << refusal.trackId << " depth=" << refusal.depth <<
          " reason=" << refusal.reason << " detail=" << refusal.detail);
      }
      REQUIRE(metrics.coherent->causalPriorRefusals.empty());
      CHECK(metrics.coherent->causalPriorSelectionWorkCapacity == Metrics::causalPriorWorkCapacityForChannels(channels));
    }
    if (sequence == 16) {
      const auto& result = *metrics.coherent;
      CHECK(result.causalWorkBound == 5 * 8 * perDepthWork5ch);
      CHECK(result.causalWorkBound > Metrics::causalProjectionWorkCapacity);
      CHECK(result.causalWorkCapacity == Metrics::causalProjectionWorkCapacityForChannels(channels));
      CHECK(result.causalEvaluated == 5);
      CHECK(result.causalRefused == 0);
      CHECK(result.causalObservations.size() == 5);
      rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
      detection::writeIntegration(writer, metrics);
      rapidjson::Document receipt; receipt.Parse(serialized.GetString());
      const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
      CHECK(causal["work_capacity"].GetUint64() == Metrics::causalProjectionWorkCapacityForChannels(channels));
      CHECK(causal["prior_selection_work_capacity"].GetUint64() == Metrics::causalPriorWorkCapacityForChannels(channels));
    }
  }
}

TEST_CASE("native cohort membership precedes phase depth bounds and endpoint deduplication", "[causal-continuation][causal-cohort]")
{
  using namespace blah2;
  for (uint32_t detections : {0u, 1u, 35u}) {
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    detection::DetectorIntegration integration(8, 0, 0, 0, UINT32_MAX, config);
    // This fixture tests immutable cohort charging, not the normalized
    // kinematic association gate. Use the legacy one-cell association oracle
    // so the deliberately wide synthetic Doppler population remains stable.
    Tracker tracker(1, 17, 16, .1, 0, 10000, 1e-6, 0, false, {}, false);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    for (uint64_t sequence = 1; sequence <= 3; ++sequence) {
      Map<std::complex<double>> phase(36, 65);
      for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
      for (int row = 0; row < 36; ++row) phase.doppler.push_back(-700 + 40 * row);
      for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
      auto map = std::make_unique<Map<std::complex<double>>>(phase);
      auto metrics = integration.process(map, 7, (sequence - 1) * 10, sequence * 10, true);
      detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
      input.referenceConditioningIdentity = "cohort-membership-before-availability-v1";
      integration.qualifyCoherent(metrics, sequence == 3 ? nullptr : &input,
        (sequence - 1) * 10, phase, &detector);
      std::vector<double> delay, doppler, snr;
      std::vector<Detection::Evidence> evidence;
      for (uint32_t index = 0; index < detections; ++index) {
        // Separate both coordinates so the production range/Doppler-comb
        // rejection policy sees independent aircraft rather than a clutter
        // ridge. Doppler rows differ by four cells at this 0.1 s CPI.
        delay.push_back(1.5 + 1.75 * index); doppler.push_back(-680 + 40 * index); snr.push_back(20);
        evidence.push_back({metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}});
      }
      Detection ordinary(delay, doppler, snr); ordinary.set_evidence(evidence);
      tracker.process(&ordinary, sequence * 100);
      integration.freezeContinuations(tracker, metrics);
      const auto& result = *metrics.coherent;
      REQUIRE(result.causalFrozenCohort);
      const auto& cohort = *result.causalFrozenCohort;
      REQUIRE(cohort.valid());
      CHECK(cohort.plannedTrackIds.size() == std::min(detections, 32u));
      CHECK(cohort.reservedTrials == 6 * std::min(detections, 32u));
      if (sequence != 2) { CHECK(result.causalIssuances.empty()); CHECK(cohort.dueSequences[0] == 0); }
      else {
        CHECK((cohort.dueSequences == std::array<uint64_t, 3>{4, 6, 10}));
        CHECK(result.causalIssuedByDepth[1] == 0); CHECK(result.causalIssuedByDepth[2] == 0);
        // Feasible jobs are allowed to be fewer than reserved identities:
        // unavailable lineage/geometry remains charged and is never refunded.
        CHECK(result.causalIssuances.size() <= std::min(detections, 32u));
        if (detections == 35) CHECK_FALSE(result.causalIssuances.empty());
        for (const auto& issued : result.causalIssuances) {
          CHECK(issued.endpointModel == 0); // Deduplicated model1 still charged.
          CHECK(issued.cohort == result.causalFrozenCohort);
        }
      }
      rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
      detection::writeIntegration(writer, metrics);
      rapidjson::Document receipt; receipt.Parse(serialized.GetString());
      const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
      CHECK_FALSE(causal["charged_trials_authoritative"].GetBool());
      CHECK(causal["endpoint_trial_capacity"].GetUint() == 192);
      CHECK(causal["frozen_cohort"]["reserved_trials"].GetUint() == cohort.reservedTrials);
      CHECK(causal["frozen_cohort"]["planned_identity_count"].GetUint() == cohort.plannedTrackIds.size());
      CHECK(causal["frozen_cohort"]["due_sequences_exact"].Size() == (sequence == 2 ? 3 : 0));
    }
  }
}

TEST_CASE("different native cohort sizes retain their charges when depths co-mature", "[causal-continuation][causal-cohort]")
{
  using namespace blah2;
  detection::CoherentIntegrationConfig config;
  config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  detection::DetectorIntegration integration(8, 0, 0, 0, UINT32_MAX, config);
  Tracker tracker(1, 17, 16, .1, 0, 10000, 1e-6, 0, false, {}, false);
  CfarDetector1D detector(.01, 1, 4, 0, 0);
  for (uint64_t sequence = 1; sequence <= 16; ++sequence) {
    Map<std::complex<double>> phase(13, 65);
    for (int column = 0; column < 65; ++column) phase.delay.push_back(column);
    for (int row = 0; row < 13; ++row) phase.doppler.push_back(-240 + 40 * row);
    for (auto& row : phase.data) for (auto& value : row) value = {1, 0};
    auto map = std::make_unique<Map<std::complex<double>>>(phase);
    auto metrics = integration.process(map, 7, (sequence - 1) * 10, sequence * 10, true);
    detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
    input.referenceConditioningIdentity = "mixed-cohort-depths-v1";
    integration.qualifyCoherent(metrics, &input, (sequence - 1) * 10, phase, &detector);
    std::vector<double> delay, doppler, snr;
    std::vector<Detection::Evidence> evidence;
    for (uint32_t index = 0; index < 3; ++index) if (sequence <= std::array<uint32_t, 3>{8, 12, 14}[index]) {
      delay.push_back(8 + 16 * index); doppler.push_back(std::array<double, 3>{-200, 0, 200}[index]); snr.push_back(20);
      evidence.push_back({metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}});
    }
    Detection ordinary(delay, doppler, snr); ordinary.set_evidence(evidence);
    const auto tracks = tracker.process(&ordinary, sequence * 100, [&](const std::string& id) {
      return integration.continuationsFor(id, sequence * 100, metrics);
    });
    integration.freezeContinuations(tracker, metrics);
    REQUIRE(tracks->get_n() == 3);
    if (sequence == 16) {
      const auto& result = *metrics.coherent;
      REQUIRE(result.causalObservations.size() == 6);
      CHECK(result.causalChargedTrials == 18 + 12 + 6); // Diagnostic sum, not any token's charge.
      CHECK(result.causalFrozenCohort->reservedTrials == 0);
      CHECK(result.causalAccepted == 0); CHECK(tracker.consumedContinuations().empty());
      std::set<uint32_t> depths;
      for (const auto& observed : result.causalObservations) {
        REQUIRE(observed.cohort);
        const auto depth = observed.support.depth; depths.insert(depth);
        const uint32_t count = depth == 8 ? 3 : depth == 4 ? 2 : 1;
        CHECK(observed.cohort->plannedTrackIds.size() == count);
        CHECK(observed.cohort->reservedTrials == 6 * count);
        CHECK(observed.cohort->testPfa == .01 / (4 * 6 * count));
        CHECK(observed.frozenSequence == uint64_t(16 - depth));
        CHECK(observed.power <= observed.frozenTestThreshold);
      }
      CHECK((depths == std::set<uint32_t>{2, 4, 8}));
      CHECK(tracker.frame_diagnostics().initiated == 0);
      CHECK(tracker.frame_diagnostics().promotions == 0);
      CHECK(tracker.frame_diagnostics().independentCredits == 0);
    }
  }
}

TEST_CASE("causal endpoints publish the transported prior tangent under uncertain measured acceleration", "[causal-continuation][causal-endpoints]")
{
  using namespace blah2;
  using Integration = detection::DetectorIntegration;
  constexpr double wavelength = .5889832180746561, rangeResolution = 124.91352416666666;
  Tracker predictor(1, 17, 16, .4998316666666667, 10, rangeResolution, wavelength, 0, true);
  Tracker::ContinuationSeed seed; seed.delay = 7.91; seed.doppler = -33.92; seed.acceleration = 8.21;
  // Recorded radar-only failure: acceleration predicts an eight-Hz jump,
  // while the later measured return remains near -33.94 Hz. No truth input.
  auto endpoints = Integration::continuationPredictions(predictor, seed, 2 * .4998316666666667);
  CHECK(endpoints[0].get_doppler().front() == -33.92);
  CHECK(std::abs(endpoints[0].get_doppler().front() - (-33.94)) < .03);
  CHECK(std::abs(endpoints[1].get_doppler().front() - (-33.94)) > 8.);
  CHECK(std::round(endpoints[0].get_delay().front()) == 8.);
  CHECK(std::round(endpoints[1].get_delay().front()) == 8.);

  // Null, prior-tangent-only and obsolete tracker-endpoint-only returns. The
  // physical-IQ oracle independently verifies tangent transport and published
  // frequency; an alternative tracker label cannot move this frozen tangent.
  for (uint32_t signalModel : {0u, 1u, 2u}) {
    const bool signalPresent = signalModel != 0;
    const bool frozenSignalPresent = signalModel == 1;
    const uint32_t signalRow = signalModel == 2 ? 17 : 13;
    detection::CoherentIntegrationConfig config;
    config.enabled = true; config.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    Integration integration(8, track_before_detect::encodeMotionBins(0, 0), 0, 0, UINT32_MAX, config);
    Tracker tracker(1, 17, 16, .5, 16, rangeResolution, wavelength, 0, true);
    CfarDetector1D detector(.01, 1, 4, 0, 0);
    for (uint64_t sequence = 1; sequence <= 10; ++sequence) {
      Map<std::complex<double>> phase(31, 33);
      for (int column = 0; column < 33; ++column) phase.delay.push_back(column);
      for (int row = 0; row < 31; ++row) phase.doppler.push_back(-60 + 2 * row);
      for (auto& row : phase.data) for (auto& value : row)
        value = sequence <= 8 ? std::complex<double>{1, 0} :
          std::complex<double>{.1 + (sequence % 2 ? -1. : 1.), 0};
      if (sequence <= 8 || signalPresent) phase.data[sequence <= 8 ? 13 : signalRow][8] = {sequence <= 8 ? 30. : .55, 0};
      auto map = std::make_unique<Map<std::complex<double>>>(phase);
      auto metrics = integration.process(map, 7, (sequence - 1) * 50, sequence * 50, true);
      detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
      input.referenceConditioningIdentity = "robust-endpoint-positive-null-v1";
      integration.qualifyCoherent(metrics, &input, (sequence - 1) * 50, phase, &detector);
      Detection ordinary(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
      // A missed association then a noisy measured Doppler creates the exact
      // wrong acceleration without modifying tracker state or its gates.
      if (sequence <= 6 || sequence == 8) {
        ordinary = Detection(sequence == 8 ? 7.91 : 7., sequence == 8 ? -33.92 : -42.13, 20);
        ordinary.set_evidence({Detection::Evidence{metrics.window.epoch, sequence, 1, 0, 0, 0, {sequence}, {}}});
      }
      const auto tracks = tracker.process(&ordinary, sequence * 500, [&](const std::string& id) {
        return integration.continuationsFor(id, sequence * 500, metrics);
      });
      integration.freezeContinuations(tracker, metrics);
      REQUIRE(tracks->get_n() == 1);
      if (sequence == 8) {
        REQUIRE(tracker.continuationSeeds().size() == 1);
        CHECK(tracker.continuationSeeds().front().acceleration == Catch::Approx(8.21));
        const auto& issued = metrics.coherent->causalIssuances;
        const auto constant = std::find_if(issued.begin(), issued.end(), [](const auto& value) {
          return value.prior.depth == 2 && value.endpointModel == 0;
        });
        const auto accelerated = std::find_if(issued.begin(), issued.end(), [](const auto& value) {
          return value.prior.depth == 2 && value.endpointModel == 1;
        });
        REQUIRE(constant != issued.end()); CHECK(accelerated == issued.end());
        CHECK(constant->futureCell == 13 * 33 + 8); CHECK(constant->doppler == -34.);
        CHECK(constant->dueSequence == 10);
        // Identical physical operators are reused, never an alpha refund.
        CHECK(metrics.coherent->causalFrozenCohort->reservedTrials == 6);
        auto longEndpoints = Integration::continuationPredictions(
          tracker, tracker.continuationSeeds().front(), 4.);
        CHECK(std::round(longEndpoints[0].get_delay().front()) == 9.);
        CHECK(std::round(longEndpoints[1].get_delay().front()) == 8.);
        // Depth8 retains two physically distinct range anchors even though
        // their transported Doppler tangent is identical.
        CHECK((metrics.coherent->causalIssuedByDepth == std::array<uint32_t, 3>{1, 1, 2}));
        CHECK((metrics.coherent->causalIssuedIdentitiesByDepth == std::array<uint32_t, 3>{1, 1, 1}));
      }
      if (sequence == 10) {
        const auto& result = *metrics.coherent;
        REQUIRE(result.causalObservations.size() == 2);
        CHECK(result.causalChargedTrials == 12);
        CHECK(result.causalAccepted == uint64_t(frozenSignalPresent));
        for (const auto& observed : result.causalObservations) {
          REQUIRE(observed.cohort);
          CHECK(observed.cohort->reservedTrials == 6);
          CHECK(observed.cohort->testPfa == Catch::Approx(.01 / (4 * 6)));
          CHECK((observed.power > observed.frozenTestThreshold) ==
            (frozenSignalPresent && observed.frozenSequence == 8 && observed.endpointModel == 0));
        }
        CHECK(tracker.consumedContinuations().size() == size_t(frozenSignalPresent));
        if (frozenSignalPresent) {
          CHECK(tracker.consumedContinuations().front().cell == signalRow * 33 + 8);
          CHECK(tracker.consumedContinuations().front().endpointModel == signalModel - 1);
          REQUIRE(result.causalMeasurements.size() == 1);
          CHECK(result.causalMeasurements.front().doppler == -34.);
          CHECK(tracks->get_current_source(0) == Track::Source::detector);
        } else CHECK(tracks->get_current_source(0) == Track::Source::prediction);
        CHECK(tracker.frame_diagnostics().initiated == 0);
        CHECK(tracker.frame_diagnostics().promotions == 0);
        CHECK(tracker.frame_diagnostics().independentCredits == uint64_t(frozenSignalPresent));
      }
    }
  }
}

TEST_CASE("rolling coherent 2 4 8 CPI measurements recover a miss against matched-budget power", "[causal-continuation][causal-live-admission][dyadic-live]")
{
  using namespace blah2;
  using namespace pipeline;
  for (bool offline : {false, true}) for (uint32_t recoveryDepth : {2u, 4u, 8u}) {
    CAPTURE(offline, recoveryDepth);
    ProductConfig config;
    config.integrationCpis = 8; config.integrationMotion = track_before_detect::encodeMotionBins(0, 0);
    config.minimumDoppler = 0; config.minimumDelay = 0; config.pfa = .01;
    config.guard = 1; config.train = 4; config.centroidDelay = config.centroidDoppler = 1;
    config.cpiSeconds = .1; config.rangeResolution = 10000; config.wavelength = 1;
    config.maximumAcceleration = 0; config.minimumSnr = 0;
    config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
    config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    auto matchedBudget=config;matchedBudget.pfa*=integration::CausalContinuationCohort::ordinaryFraction;
    ProductStages baseline{RadarPlan(matchedBudget)};
    config.coherentIntegration.enabled = true;
    ProductStages candidate{RadarPlan(config), offline};
    config.coherentIntegration.dyadicExpiryObservation = true;
    ProductStages observed{RadarPlan(config), offline};
    uint64_t lastPowerSequence = 0, recovered = 0;
    for (uint32_t sequence = 1; sequence <= 16; ++sequence) {
      auto phase = std::make_unique<Map<std::complex<double>>>(3, 33);
      for (int column = 0; column < 33; ++column) phase->delay.push_back(column);
      phase->doppler = {-10, 0, 10};
      const auto background = std::complex<double>{.1, 0} +
        std::polar(1., 2 * std::acos(-1.) * sequence / recoveryDepth);
      for (auto& row : phase->data) for (auto& value : row) value = background;
      // Fixed phase target becomes invisible to power CFAR. The deterministic
      // background cancels at the requested aperture and its multiples.
      // This proves mechanism, not an independently calibrated colored null.
      phase->data[1][16] = {sequence <= 8 ? 30. : .55, 0};
      auto power = std::make_unique<Map<std::complex<double>>>(*phase);
      auto oracle = std::make_unique<Map<std::complex<double>>>(*phase);
      auto observedMap = std::make_unique<Map<std::complex<double>>>(*phase);
      const Position position{7, (sequence - 1) * 10u, sequence * 10u, sequence * 100u, true};
      detection::CoherentIntegrationInput input{phase.get(), nullptr, std::complex<double>{1, 0}, 100};
      // An observer-only receipt bound must not reset the shared causal
      // history or lose a valid continuation from a longer source identity.
      input.referenceConditioningIdentity = recoveryDepth == 4 ? std::string(513, 'x') :
        "frozen-causal-regression-v1";
      CfarDetector1D::Trials expectedTrials, actualTrials;
      const auto expected = baseline.process(oracle, position, true, {}, nullptr, {}, &expectedTrials);
      const auto actual = candidate.process(power, position, true, {}, nullptr, {}, &actualTrials, nullptr, &input);
      const auto observation = observed.process(observedMap, position, true, {}, nullptr, {}, nullptr, nullptr, &input);
      REQUIRE(observation.detections->to_json(position.timestampMs) == actual.detections->to_json(position.timestampMs));
      REQUIRE(observation.tracks->to_json(position.timestampMs) == actual.tracks->to_json(position.timestampMs));
      REQUIRE(causalReceiptForParity(*observation.integration) == causalReceiptForParity(*actual.integration));
      REQUIRE(std::string(observation.integration->coherent->reason) == actual.integration->coherent->reason);
      if (recoveryDepth == 4) {
        REQUIRE(std::string(observation.integration->coherent->dyadicReason) == "dyadic_conditioning_identity_too_long");
        REQUIRE(observation.integration->coherent->dyadic.empty());
      }
      REQUIRE(actual.detections->primary_sha256() == expected.detections->primary_sha256());
      REQUIRE(actualTrials.evaluated == expectedTrials.evaluated);
      REQUIRE(actualTrials.accepted == expectedTrials.accepted);
      REQUIRE(actual.integration->powerDetectorObserved);
      REQUIRE(expected.integration->powerDetectorObserved);
      REQUIRE(actual.integration->powerDetectorPasses == expected.integration->powerDetectorPasses);
      REQUIRE(actual.integration->powerEvaluatedCells == expected.integration->powerEvaluatedCells);
      REQUIRE(actual.integration->powerAcceptedCells == expected.integration->powerAcceptedCells);
      REQUIRE(actual.tracks->get_n() == expected.tracks->get_n());
      REQUIRE(actual.tracks->get_n() == 1);
      const auto& metrics = *actual.integration->coherent;
      CHECK(metrics.offlineReplay == offline);
      REQUIRE(metrics.causalSeedDiagnostics.available);
      CHECK(metrics.causalSeedDiagnostics.samples.size()<=32);
      CHECK(metrics.causalSeedDiagnostics.tracks==actual.tracks->get_n());
      if(metrics.causalReady && !metrics.causalDue && !metrics.causalAccepted)
        CHECK(std::string(metrics.reason)=="causal_continuation_waiting_no_due_hypotheses");
      CHECK((metrics.publishedDetections == std::array<uint64_t, 3>{}));
      CHECK(metrics.causalFrozen <= metrics.causalPendingTrialCapacity); CHECK(metrics.causalEvaluated <= 192);
      CHECK(metrics.causalConsumed.size() <= metrics.causalAccepted);
      CHECK(metrics.causalConsumed.size() + metrics.causalOrdinaryPreferred +
        metrics.causalAlternateNotSelected + metrics.causalTrackerGateRejected +
        metrics.causalTrackUnavailable == metrics.causalAccepted);
      for (const auto issued : metrics.causalIssuedByDepth) CHECK(issued <= 64);
      for (const auto issued : metrics.causalIssuedIdentitiesByDepth) CHECK(issued <= 32);
      CHECK(metrics.causalWorkBound <= detection::CoherentIntegrationMetrics::causalProjectionWorkCapacity);
      CHECK(metrics.causalPriorCells <= 96);
      CHECK(metrics.causalPriorWorkBound <= (uint64_t(1) << 23));
      CHECK(metrics.causalHistoryBytes <= (uint64_t(256) << 20));
      for (const auto& bank : metrics.banks) { CHECK_FALSE(bank.map); CHECK(bank.phaseTrial.empty()); }
      for (const auto& issued : metrics.causalIssuances) {
        CHECK(issued.trackId == actual.tracks->get_id(0));
        CHECK(issued.prior.newestSequence == sequence);
        CHECK(issued.prior.endSamples[0] == position.end);
        CHECK(issued.dueSequence == sequence + issued.prior.depth);
        CHECK(issued.sourceCell == 49); CHECK(issued.futureCell == 49);
        CHECK(issued.beam == 0); CHECK(issued.phase < 2 * issued.prior.depth);
      }
      CHECK(metrics.causalChargedTrials == 6 * metrics.causalEvaluated);
      CHECK(metrics.causalFullFamilyAuditTrials == 28 * metrics.causalEvaluated);
      CHECK((candidate.tracker.frame_diagnostics().promotions == 0 || sequence == 1));
      if (actual.detections->get_nDetections()) {
        lastPowerSequence = sequence;
        CHECK(actual.tracks->get_current(0).get_evidence()[0].bank < 5);
        if (sequence >= 8) CHECK(metrics.causalFrozen == 6 + std::min(8u, sequence - 7));
        if (sequence >= 8) {
          CHECK(metrics.causalPriorCells == 3);
          CHECK(metrics.causalPriorPhaseTrials == 28);
          CHECK(metrics.causalIssuances.size() == 3);
        }
      } else if (actual.tracks->get_current_source(0) == Track::Source::detector) {
        ++recovered;
        REQUIRE(sequence == lastPowerSequence + 1);
        const auto consumedDepth = actual.tracks->get_current(0).get_evidence()[0].depth;
        REQUIRE(consumedDepth >= recoveryDepth);
        REQUIRE(expected.tracks->get_current_source(0) == Track::Source::prediction);
        REQUIRE(actual.tracks->get_nAssociated(0) == expected.tracks->get_nAssociated(0) + 1);
        // V2 grants canonical credit for this fresh disjoint support, unlike
        // the historical continuation-only policy's forced false vote.
        CHECK(candidate.tracker.frame_diagnostics().independentCredits == 1);
        CHECK(candidate.tracker.frame_diagnostics().creditedCpis == consumedDepth);
        CHECK(candidate.tracker.frame_diagnostics().initiated == 0);
        REQUIRE(metrics.causalObservations.size() == 3);
        const auto requested = std::find_if(metrics.causalObservations.begin(), metrics.causalObservations.end(),
          [&](const auto& value) { return value.support.depth == recoveryDepth; });
        REQUIRE(requested != metrics.causalObservations.end());
        CHECK(requested->power > requested->frozenTestThreshold);
        REQUIRE(metrics.causalConsumed.size() == 1);
        CHECK(metrics.causalConsumed.front().independentCredit);
        CHECK(metrics.reason == std::string("causal_continuation_consumed"));
        CHECK(metrics.causalConsumed.front().id == actual.tracks->get_id(0));
        CHECK(metrics.causalConsumed.front().timestampMs == position.timestampMs);
        CHECK(metrics.causalConsumed.front().evidence.sequences == actual.tracks->get_current(0).get_evidence()[0].sequences);
        rapidjson::Document published; published.Parse(actual.tracks->to_json(position.timestampMs).c_str());
        const auto& publishedEvidence = published["data"][0]["measurement_evidence"];
        CHECK(publishedEvidence["bank"].GetUint() == (consumedDepth == 2 ? 5 : consumedDepth == 4 ? 6 : 7));
        rapidjson::StringBuffer serialized; rapidjson::Writer<rapidjson::StringBuffer> writer(serialized);
        detection::writeIntegration(writer, *actual.integration);
        rapidjson::Document receipt; receipt.Parse(serialized.GetString());
        const auto& qualification = receipt["coherent_qualification"];
        CHECK(std::string(qualification["mode"].GetString()) == (offline ?
          "offline_causal_measured_prior_hybrid" : "live_causal_measured_prior_hybrid"));
        CHECK(std::string(qualification["execution_scope"].GetString()) == (offline ? "offline_replay" : "live"));
        CHECK(qualification["live_admission_allowed"].GetBool());
        CHECK_FALSE(qualification["production_qualified"].GetBool());
        CHECK_FALSE(qualification["calibrated"].GetBool());
        const auto& causal = receipt["coherent_qualification"]["causal_continuation"];
        const auto& funnel=causal["seed_funnel"];
        CHECK(funnel["available"].GetBool());CHECK(funnel["sample_capacity"].GetUint()==32);
        CHECK_FALSE(funnel["samples_truncated"].GetBool());CHECK(funnel["samples"].Size()==1);
        CHECK(funnel["minimum_credits"].GetUint64()==1);
        CHECK(funnel["maximum_updates"].GetUint64()==17);
        CHECK(std::string(causal["continuation_budget_scope"].GetString())==
          "reserved_endpoint_family_union_with_each_ordinary_cut_not_map_or_lifetime_fwer");
        CHECK(std::string(receipt["sequence_exact"].GetString()) == std::to_string(sequence));
        CHECK(std::string(receipt["history_epoch_exact"].GetString()) == std::to_string(actual.integration->window.epoch));
        uint64_t labelledConsumed = 0, labelledAlternates = 0;
        for (const auto& accepted : causal["accepted_continuations"].GetArray()) {
          const std::string fate = accepted["fate"].GetString();
          labelledConsumed += fate == "consumed";
          labelledAlternates += fate == "alternate_not_selected";
          CHECK((fate == "consumed" || fate == "alternate_not_selected"));
        }
        CHECK(labelledConsumed == metrics.causalConsumed.size());
        CHECK(labelledAlternates == metrics.causalAlternateNotSelected);
        CHECK(causal["dense_reduction_cells"].GetUint64() == 0);
        CHECK(causal["selection_workers"].GetUint() == 2);
        CHECK(causal["prior_selection_work_bound"].GetUint64() <= (uint64_t(1) << 23));
        REQUIRE(causal["consumed_frozen_candidates"].GetUint64() == 1);
        CHECK(causal["consumed_frozen_candidates"].GetUint64() <= causal["accepted_frozen_candidates"].GetUint64());
        CHECK(causal["ordinary_measurement_preferred_candidates"].GetUint64() ==
          metrics.causalOrdinaryPreferred);
        CHECK(causal["alternate_endpoint_not_selected_candidates"].GetUint64() ==
          metrics.causalAlternateNotSelected);
        CHECK(causal["tracker_gate_rejected_candidates"].GetUint64() ==
          metrics.causalTrackerGateRejected);
        CHECK(causal["track_unavailable_candidates"].GetUint64() ==
          metrics.causalTrackUnavailable);
        const auto& consumed = causal["consumed_continuations"][0];
        CHECK(consumed["timestamp"].GetUint64() == position.timestampMs);
        CHECK(std::string(consumed["track_id"].GetString()) == actual.tracks->get_id(0));
        CHECK(consumed["measurement_evidence"] == publishedEvidence);
        CHECK(causal["accepted_continuations"][0]["measurement_evidence"] == publishedEvidence);
        const auto& observed = metrics.causalObservations.front();
        const auto& neighbors = causal["observations"][0]["neighbor_diagnostics"];
        CHECK(neighbors["diagnostic_only"].GetBool());
        CHECK(neighbors["local_peak"]["valid_samples"].GetUint() <= 7);
        CHECK(neighbors["patch_peak"]["power"].GetDouble() == observed.patchPeak.power);
        CHECK(observed.frozenSequence == sequence - consumedDepth);
        CHECK(observed.support.firstSamples[consumedDepth - 1] >= observed.frozenEndSample);
        CHECK(observed.power > observed.frozenTestThreshold);
        REQUIRE(observed.cohort);
        CHECK(observed.cohort->reservedTrials == 6);
        CHECK(observed.cohort->testPfa == Catch::Approx(config.pfa / (4. * 6)));
        CHECK(metrics.causalConsumed.front().cohort == observed.cohort);
        CHECK(consumed["cohort_id"] == causal["observations"][0]["cohort_id"]);
        CHECK(consumed["frozen_trial_charge"].GetUint() == 6);
        CHECK(consumed["frozen_test_pfa"].GetDouble() == observed.cohort->testPfa);
        CHECK(observed.endpointModel == 0); // Equal predictions deduplicate, without refunding either model.
        CHECK(consumed["cell"].GetUint64() == observed.cell);
        CHECK(consumed["endpoint_model"].GetUint() == observed.endpointModel);
        CHECK(consumed["measurement_delay_bins"].GetDouble() == actual.tracks->get_current(0).get_delay().front());
        CHECK(consumed["measurement_doppler_hz"].GetDouble() == actual.tracks->get_current(0).get_doppler().front());
      }
      if (sequence == 16) {
        REQUIRE(lastPowerSequence == 15);
        CHECK(actual.tracks->get_current_source(0) == Track::Source::detector);
        CHECK(metrics.causalFrozen == 11); // Earlier rolling apertures mature on the first ordinary miss.
        CHECK(metrics.causalEvaluated == 3);
      }
    }
    CHECK(recovered == 1);
    candidate.reset();
    CHECK(candidate.tracker.continuationSeeds().empty());
    auto quiet = std::make_unique<Map<std::complex<double>>>(3, 33);
    for (int column = 0; column < 33; ++column) quiet->delay.push_back(column);
    quiet->doppler = {-10, 0, 10};
    for (auto& row : quiet->data) for (auto& value : row) value = {1, 0};
    const auto phase = *quiet;
    detection::CoherentIntegrationInput input{&phase, nullptr, std::complex<double>{1, 0}, 100};
    const auto restarted = candidate.process(quiet, Position{8, 0, 10, 100, true}, true,
      {}, nullptr, {}, nullptr, nullptr, &input);
    CHECK(restarted.tracks->get_n() == 0);
    CHECK(restarted.integration->coherent->causalFrozen == 0);
    CHECK(restarted.integration->coherent->causalEvaluated == 0);
  }
}

TEST_CASE("ordinary refresh retains rolling causal tokens without refunding cohort charge", "[causal-continuation]")
{
  using namespace blah2;
  using namespace pipeline;
  ProductConfig config;
  config.integrationCpis = 8; config.integrationMotion = track_before_detect::encodeMotionBins(0, 0);
  config.minimumDoppler = config.minimumDelay = 0; config.pfa = .01;
  config.guard = 1; config.train = 4; config.centroidDelay = config.centroidDoppler = 1;
  config.cpiSeconds = .1; config.rangeResolution = 10000; config.wavelength = 1;
  config.maximumAcceleration = config.minimumSnr = 0;
  config.trackerM = 1; config.trackerN = 17; config.trackerDelete = 16;
  config.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  config.coherentIntegration.enabled = true;
  ProductStages uncancelled{RadarPlan(config), true}, cancelled{RadarPlan(config), true};
  std::array<double, 2> thresholds{};
  std::array<uint64_t, 2> evaluated{};
  for (uint32_t sequence = 1; sequence <= 17; ++sequence) {
    for (uint32_t arm = 0; arm < 2; ++arm) {
      auto phase = std::make_unique<Map<std::complex<double>>>(3, 65);
      for (int column = 0; column < 65; ++column) phase->delay.push_back(column);
      phase->doppler = {-10, 0, 10};
      for (auto& row : phase->data) for (auto& value : row)
        value = {.1 + (sequence % 2 ? -1. : 1.), 0};
      phase->data[1][16] = {sequence <= 8 ? 30. : .55, 0};
      phase->data[1][48] = {sequence <= 8 || (arm == 1 && sequence == 16) ? 30. : .55, 0};
      auto power = std::make_unique<Map<std::complex<double>>>(*phase);
      detection::CoherentIntegrationInput input{phase.get(), nullptr, std::complex<double>{1, 0}, 100};
      input.referenceConditioningIdentity = "fixed-capacity-cancellation-v1";
      auto& pipeline = arm ? cancelled : uncancelled;
      const auto result = pipeline.process(power,
        Position{7, (sequence - 1) * 10u, sequence * 10u, sequence * 100u, true},
        true, {}, nullptr, {}, nullptr, nullptr, &input);
      REQUIRE(result.tracks->get_n() == 2);
      const auto& metrics = *result.integration->coherent;
      for (const auto issued : metrics.causalIssuedByDepth) CHECK(issued <= 64);
      if (sequence == 17) {
        evaluated[arm] = metrics.causalEvaluated;
        CHECK(metrics.causalChargedTrials == 36);
        for (const auto& observed : metrics.causalObservations) if (observed.cell == 65 + 16 && observed.support.depth == 2) {
          CHECK(observed.frozenSequence == 15);
          REQUIRE(observed.cohort);
          CHECK(observed.cohort->reservedTrials == 12);
          CHECK(observed.cohort->testPfa == Catch::Approx(config.pfa / (4. * 12)));
          thresholds[arm] = observed.frozenTestThreshold;
        }
      }
    }
  }
  CHECK(evaluated[0] == 6);
  CHECK(evaluated[1] == 6); // An intervening ordinary hit retains all prior-frozen tokens.
  REQUIRE(thresholds[0] > 0);
  CHECK(thresholds[1] == thresholds[0]); // Surviving issued token receives no alpha refund.
}

TEST_CASE("causal fixed tokens refuse early stale reset foreign and raw-overlap apertures", "[causal-continuation]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
  config.delayMotionBins = config.dopplerMotionBins = 0;
  const Engine::SourcePilot fixedPilot{"synthetic-fixed-input-gauge-v1", {1, 0}};
  for (uint32_t span : {10u, 20u}) {
    Engine engine(config), foreign(config);
    Map<std::complex<double>> map(1, 9); map.doppler = {0};
    for (int column = 0; column < 9; ++column) map.delay.push_back(column);
    for (auto& value : map.data[0]) value = {1, 0};
    const auto feed = [&](Engine& owner, uint64_t sequence) {
      return owner.process(map, 7, sequence, sequence * 10, 100, nullptr, sequence * 10 + span,
        nullptr, nullptr, nullptr, nullptr, &fixedPilot);
    };
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) { feed(engine, sequence); feed(foreign, sequence); }
    for (uint64_t index = 0; index < engine.fixedHypothesisPlan().readyTrials; ++index)
      REQUIRE(engine.fixedHypothesisIndex(engine.fixedHypothesisAt(index)) == index);
    const auto frozen = engine.freezeFixedHypothesis(0, 4);
    CHECK(frozen.dueSequence() == (span == 10 ? 10 : 11));
    CHECK(engine.causalHorizonSeconds(2) == Catch::Approx(span == 10 ? .2 : .3));
    REQUIRE_THROWS_AS(engine.causalHypothesisPatch(frozen, 2), std::invalid_argument);
    for (uint64_t sequence = 9; sequence <= frozen.dueSequence(); ++sequence) {
      feed(engine, sequence); feed(foreign, sequence);
      if (sequence < frozen.dueSequence()) REQUIRE_THROWS_AS(engine.causalHypothesisPatch(frozen, 2), std::invalid_argument);
    }
    const auto projected = engine.causalHypothesisPatch(frozen, 2);
    CHECK(projected.lineage.firstSamples[1] >= frozen.frozenEndSample());
    REQUIRE_THROWS_AS(foreign.causalHypothesisPatch(frozen, 2), std::invalid_argument);
    feed(engine, frozen.dueSequence() + 1);
    REQUIRE_THROWS_AS(engine.causalHypothesisPatch(frozen, 2), std::invalid_argument);
    engine.reset();
    REQUIRE_THROWS_AS(engine.causalHypothesisPatch(frozen, 2), std::invalid_argument);
  }
  Map<std::complex<double>> map(1, 9); map.doppler = {0};
  for (int column = 0; column < 9; ++column) map.delay.push_back(column);
  for (auto& value : map.data[0]) value = {1, 0};
  Engine missing(config), changed(config), unbound(config);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    missing.process(map, 7, sequence, sequence * 10, 100);
    changed.process(map, 7, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10,
      nullptr, nullptr, nullptr, nullptr, &fixedPilot);
    unbound.process(map, 7, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
  }
  REQUIRE_THROWS_AS(missing.freezeFixedHypothesis(0, 4), std::invalid_argument);
  REQUIRE_THROWS_AS(unbound.freezeFixedHypothesis(0, 4), std::invalid_argument);
  const auto frozen = changed.freezeFixedHypothesis(0, 4);
  for (uint64_t sequence = 9; sequence <= 10; ++sequence)
    changed.process(map, 7, sequence, sequence * 10, 100, nullptr, sequence * 10 + 20,
      nullptr, nullptr, nullptr, nullptr, &fixedPilot);
  REQUIRE_THROWS_AS(changed.causalHypothesisPatch(frozen, 2), std::invalid_argument);
}

TEST_CASE("causal tokens freeze numeric spatial weights while binding source pilot correction",
    "[causal-continuation][coherent-nuisance]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  using Power = blah2::integration::TemporalEvidence;
  using Complex = std::complex<double>;
  for (uint32_t depth : {2u, 4u, 8u}) {
    Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = false;
    config.delayMotionBins = config.dopplerMotionBins = 0; config.beamCount = 1;
    Engine engine(config); Power power({8, 0, 0, 0, 1});
    std::vector<uint32_t> beams(27, 1);
    const auto feed = [&](uint64_t sequence, const std::string& identity) {
      Map<Complex> first(3, 9), second(3, 9);
      for (int column = 0; column < 9; ++column) first.delay.push_back(column);
      first.doppler = {-10, 0, 10}; second.delay = first.delay; second.doppler = first.doppler;
      const auto gauge = std::polar(1., .37 * sequence);
      for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 9; ++column) {
        first.data[row][column] = double(column + 1) * gauge;
        second.data[row][column] = Complex{0, 50. + double(column)} * gauge;
      }
      const Engine::SourcePilot pilot{identity, std::conj(gauge)};
      // Future calibration changes both channel allocation and phase. It may
      // change ordinary searches, but cannot change an already-issued test.
      const std::vector<Complex> physical = sequence <= 8 ?
        std::vector<Complex>{{1, 0}, {0, 0}} : std::vector<Complex>{{0, 0}, {0, 20}};
      Engine::SpatialInput spatial; spatial.channels = {&first, &second}; spatial.beams = 1;
      for (const auto weight : physical) spatial.weights.push_back(weight * pilot.correction);
      const auto guide = power.process(first, 7, sequence, nullptr, &beams);
      engine.process(first, 7, sequence, sequence * 10, 100, &beams, sequence * 10 + 10,
        nullptr, nullptr, &spatial, &guide, &pilot);
    };
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) feed(sequence, "anchor0:conditioning-v1");
    const auto index = engine.fixedHypothesisIndex({depth, 1, 0, {0, 0}});
    const auto frozen = engine.freezeFixedHypothesis(index, 13);
    for (uint64_t sequence = 9; sequence <= frozen.dueSequence(); ++sequence)
      feed(sequence, "anchor0:conditioning-v1");
    const auto actual = engine.causalHypothesisPatch(frozen, 2);
    const auto adaptive = engine.fixedHypothesisPatch(index, 13, 2);
    for (uint32_t row = 0; row < actual.map->rows(); ++row)
      for (uint32_t column = 0; column < actual.map->cols(); ++column)
        if (actual.valid[uint64_t(row) * actual.map->cols() + column]) {
          CHECK(std::abs(actual.map->data[row][column] -
            Complex{std::sqrt(double(depth)) * (actual.map->delay[column] + 1), 0}) < 1e-11);
          CHECK(std::abs(actual.map->data[row][column] - adaptive.map->data[row][column]) > 100);
        }
    CHECK(actual.lineage.firstSamples[depth - 1] >= frozen.frozenEndSample());
  }
}

TEST_CASE("causal source pilot contract refuses missing changed or nonunit nuisance",
    "[causal-continuation][coherent-nuisance]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  Engine::Config config; config.minimumCoherence = 0;
  config.delayMotionBins = config.dopplerMotionBins = 0;
  Map<std::complex<double>> map(1, 9); map.doppler = {0};
  for (int column = 0; column < 9; ++column) map.delay.push_back(column);
  for (auto& value : map.data[0]) value = {1, 0};
  const Engine::SourcePilot prior{"anchor0:conditioning-v1", {1, 0}};
  for (const std::string identity : {"anchor1:conditioning-v1", "anchor0:conditioning-v2", ""}) {
    Engine engine(config);
    const auto feed = [&](uint64_t sequence, const Engine::SourcePilot* pilot) {
      engine.process(map, 7, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10,
        nullptr, nullptr, nullptr, nullptr, pilot);
    };
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) feed(sequence, &prior);
    const auto frozen = engine.freezeFixedHypothesis(0, 4);
    const Engine::SourcePilot changed{identity, {1, 0}};
    feed(9, identity.empty() ? nullptr : &changed); feed(10, &prior);
    REQUIRE_THROWS_AS(engine.causalHypothesisPatch(frozen, 2), std::invalid_argument);
  }
  for (const auto correction : {std::complex<double>{2, 0},
      std::complex<double>{std::numeric_limits<double>::quiet_NaN(), 0}}) {
    Engine engine(config);
    const Engine::SourcePilot invalid{prior.identity, correction};
    REQUIRE_THROWS_AS(engine.process(map, 7, 1, 10, 100, nullptr, 20,
      nullptr, nullptr, nullptr, nullptr, &invalid), std::invalid_argument);
  }
}

TEST_CASE("shared production integration binds contiguous capture windows and resets tracker")
{
  using namespace blah2::detection;
  REQUIRE(signalTimeMilliseconds(1001, 1000) == 1001);
  REQUIRE(signalTimeMilliseconds((uint64_t(1) << 53) + 1, 1000) == (uint64_t(1) << 53) + 1);
  REQUIRE_THROWS_AS(signalTimeMilliseconds(1, 0), std::invalid_argument);
  REQUIRE_THROWS_AS(signalTimeMilliseconds(UINT64_MAX, 1), std::invalid_argument);
  DetectorIntegration integration(0);
  const auto makeMap = [] {
    auto value = std::make_unique<Map<std::complex<double>>>(5, 5);
    value->delay = {0, 1, 2, 3, 4};
    value->doppler = {-2, -1, 0, 1, 2};
    for (auto& row : value->data) for (auto& cell : row) cell = {2, 0};
    return value;
  };
  auto map = makeMap();
  auto first = integration.process(map, 3, 100, 200, true);
  REQUIRE_FALSE(first.ready);
  map = makeMap();
  auto second = integration.process(map, 3, 200, 300, true);
  REQUIRE(second.ready);
  REQUIRE(second.firstInputSample == 100);
  REQUIRE(second.endInputSample == 300);
  REQUIRE(std::norm(map->data[2][2]) == Catch::Approx(4));
  for (const bool positioned : {true, false}) {
    map = makeMap();
    auto gap = integration.process(map, 3, 400, 500, positioned);
    REQUIRE_FALSE(gap.ready);
    REQUIRE(gap.historyReset);
    Tracker tracker(1, 1, 2, .1, 0, 1, 1, -100, true);
    Detection candidate(10, 20, 30);
    REQUIRE(tracker.process(&candidate, 1000)->get_n() > 0);
    Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    REQUIRE(empty.get_nDetections() == 0);
    REQUIRE(trackProducts(empty, tracker, 1100, gap)->get_n() == 0);
    integration.reset();
    map = makeMap();
    REQUIRE_FALSE(integration.process(map, 3, 100, 200, true).ready);
  }
}

TEST_CASE("tracker sample progress survives missing metadata and source epoch resets")
{
  using blah2::detection::SignalProgressClock;
  SignalProgressClock progress;
  Tracker tracker(4, 6, 3, .5, 10, 1, 1, -100, true);
  Detection candidate(10, 0, 30);
  for (uint64_t frame = 1; frame <= 9; ++frame) {
    const bool positioned = frame < 3 || frame > 5;
    const uint64_t epoch = frame < 8 ? 41 : 42;
    const uint64_t end = frame < 8 ? 9600000000ULL + frame * 1200000 :
      (frame - 7) * 1200000;
    const auto stamp = progress.advance(1200000, 2400000, positioned, epoch, end);
    REQUIRE(stamp == frame * 500);
    auto tracks = tracker.process(&candidate, stamp);
    REQUIRE(tracks->get_n() == 1);
    REQUIRE(tracks->get_nAssociated(0) == frame);
    if (frame >= 4) REQUIRE(tracks->get_state(0) == "ACTIVE");
  }
  const auto duplicate = progress.advance(1200000, 2400000, true, 42, 2400000);
  REQUIRE(duplicate == 4500);
  REQUIRE(tracker.process(&candidate, duplicate)->get_nAssociated(0) == 9);
  // Real skipped source samples retain elapsed motion; the missing metadata
  // frames already accounted above must not be charged a second time.
  REQUIRE(progress.advance(1200000, 2400000, true, 42, 6000000) == 6000);
  REQUIRE(progress.advance(1200000, 2400000, false) == 6500);
  REQUIRE(progress.advance(1200000, 2400000, true, 42, 10800000) == 8000);
  REQUIRE_THROWS_AS(progress.advance(0, 2400000), std::invalid_argument);
  REQUIRE_THROWS_AS(progress.advance(1, 0), std::invalid_argument);
  SignalProgressClock overflow;
  REQUIRE_THROWS_AS(overflow.advance(UINT64_MAX, 1), std::invalid_argument);
  REQUIRE(overflow.advance(1200000, 2400000) == 500);
}

TEST_CASE("stage execution receipts are exact frame bound and never carried into another frame")
{
  Timing timing(0);
  timing.update(100, {}, {});
  const uint64_t first = (uint64_t(1) << 53) + 1;
  timing.set_capture_sample_position(true, 8, first, first + 100);
  blah2::AccelerationStatus status;
  status.active = "vulkan"; status.device = "test-device";
  timing.set_acceleration(status, true, false);
  timing.set_clutter_acceleration(status, true, true);
  timing.set_wideband_acceleration(status, false, true);
  rapidjson::Document json;
  json.Parse(timing.to_json().c_str());
  for (const auto* key : {"acceleration", "clutterAcceleration", "widebandAcceleration"}) {
    const auto& receipt = json[key]["execution"];
    REQUIRE(receipt["known"].GetBool());
    REQUIRE(receipt["frameBound"].GetBool());
    REQUIRE(std::string(receipt["firstInputSampleExact"].GetString()) == std::to_string(first));
  }
  timing.update(200, {}, {});
  json.Parse(timing.to_json().c_str());
  REQUIRE_FALSE(json["acceleration"]["execution"]["known"].GetBool());
  REQUIRE_FALSE(json["clutterAcceleration"]["execution"]["gpuExecuted"].GetBool());
  timing.set_wideband_acceleration(status, true, false);
  timing.set_capture_terminal(true);
  json.Parse(timing.to_json().c_str());
  REQUIRE_FALSE(json["widebandAcceleration"]["execution"]["known"].GetBool());
  blah2::analysis::NativeProductIdentity identity;
  identity.captureSamplePositionAvailable = true; identity.captureEpoch = 8;
  identity.firstInputSample = first; identity.endInputSample = first + 98;
  identity.inputSamplesPerOutput = 2;
  json.Parse(blah2::analysis::annotate_native_product("{}", identity).c_str());
  REQUIRE(json["end_input_sample"].GetUint64() == first + 98);
  REQUIRE(std::string(json["input_lineage"]["endInputSampleExact"].GetString()) == std::to_string(first + 100));
}

TEST_CASE("resident fusion receipts do not relabel canonical host products as GPU", "[primary-parity]")
{
  blah2::analysis::NativeProductIdentity identity;
  identity.productBackend = "cpu";
  identity.fusionBackend = "vulkan-resident"; identity.fusionDevice = "qualified-device";
  identity.captureSamplePositionAvailable = true; identity.captureEpoch = 8;
  identity.firstInputSample = 100; identity.endInputSample = 199;
  identity.temporalExecuted = identity.detectorExecuted = identity.trackerExecuted = true;
  rapidjson::Document json;
  json.Parse(blah2::analysis::annotate_native_product("{}", identity).c_str());
  REQUIRE_FALSE(json.HasParseError());
  const auto& stages = json["product_stage_execution"];
  REQUIRE(std::string(stages["fusion"]["backend"].GetString()) == "vulkan-resident");
  REQUIRE(std::string(stages["fusion"]["device"].GetString()) == "qualified-device");
  REQUIRE(stages["fusion"]["execution"]["gpuExecuted"].GetBool());
  REQUIRE_FALSE(stages["fusion"]["execution"]["cpuExecuted"].GetBool());
  for (const auto* name : {"temporal", "detector", "tracker"}) {
    REQUIRE(std::string(stages[name]["backend"].GetString()) == "cpu");
    REQUIRE(std::string(stages[name]["device"].GetString()).empty());
    REQUIRE(stages[name]["execution"]["cpuExecuted"].GetBool());
    REQUIRE_FALSE(stages[name]["execution"]["gpuExecuted"].GetBool());
    REQUIRE(stages[name]["execution"]["frameBound"].GetBool());
  }
  REQUIRE_FALSE(stages["bearing"]["execution"]["gpuExecuted"].GetBool());
  REQUIRE_FALSE(stages["bearing"]["execution"]["cpuExecuted"].GetBool());
}

TEST_CASE("canonical input timing is bounded and survives native publication", "[input-timing]")
{
  blah2::pipeline::RadarFrame::InputProcessingMetrics metrics;
  metrics.path = "resident_borrowed_double";
  metrics.pilotAnchorMs = 3.5;
  metrics.referenceClutter = {100, 30, 2, 28, true, true};
  metrics.nativeStagingMs = 7.25; metrics.resident.available = true;
  metrics.nativeMetricRefreshCells = 307111;
  metrics.productQueueMs = 1.25; metrics.productTaskMs = 87.5; metrics.productJoinMs = 11.75;
  metrics.productStagesMs = 73.25;
  metrics.resident.mapImportBytes = 5 * 307111ULL * sizeof(std::complex<double>);
  metrics.resident.workerHostMs[23] = 41.5; metrics.resident.productGpuMs[0] = 12.5;
  metrics.resident.batchCount = metrics.resident.batchCapacity = 5;
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  metrics.writeJson(writer);
  REQUIRE(buffer.GetSize() < 16384);
  blah2::analysis::NativeProductIdentity identity;
  identity.inputProcessingJson.assign(buffer.GetString(), buffer.GetSize());
  const auto product = blah2::analysis::annotate_native_product("{\"native\":1.234567890123456e-18}", identity);
  REQUIRE(product.find("1.234567890123456e-18") != std::string::npos);
  rapidjson::Document json; json.Parse(product.c_str()); REQUIRE_FALSE(json.HasParseError());
  const auto& timing = json["input_processing"];
  REQUIRE(timing["resident_available"].GetBool());
  REQUIRE(timing["map_import_bytes"].GetUint64() == metrics.resident.mapImportBytes);
  REQUIRE(timing["native_staging_ms"].GetDouble() == 7.25);
  REQUIRE(timing["native_metric_refresh_cells"].GetUint64() == 307111);
  REQUIRE(timing["pilot_anchor_ms"].GetDouble() == 3.5);
  REQUIRE(timing["reference_clutter_available"].GetBool());
  REQUIRE(timing["reference_clutter_concurrent"].GetBool());
  REQUIRE(timing["cpu_clutter_ms"].GetDouble() == 100);
  REQUIRE(timing["reference_preparation_ms"].GetDouble() == 30);
  REQUIRE(timing["reference_clutter_join_wait_ms"].GetDouble() == 2);
  REQUIRE(timing["reference_clutter_overlap_ms"].GetDouble() == 28);
  REQUIRE(timing["product_queue_ms"].GetDouble() == 1.25);
  REQUIRE(timing["product_task_ms"].GetDouble() == 87.5);
  REQUIRE(timing["product_stages_ms"].GetDouble() == 73.25);
  REQUIRE(timing["product_join_ms"].GetDouble() == 11.75);
  REQUIRE(timing["worker_inclusive_host_ms"]["vkWaitForFences"].GetDouble() == 41.5);
  REQUIRE(timing["product_gpu_ms"]["ambiguity"].GetDouble() == 12.5);
  REQUIRE(timing["worker_inclusive_host_ms"].MemberCount() == 25);
  REQUIRE(timing["product_gpu_ms"].MemberCount() == 14);
  metrics = {};
  buffer.Clear(); writer.Reset(buffer); metrics.writeJson(writer);
  json.Parse(buffer.GetString()); REQUIRE_FALSE(json["resident_available"].GetBool());
  REQUIRE(json["pilot_anchor_ms"].GetDouble() == 0);
  REQUIRE(json["native_metric_refresh_cells"].GetUint64() == 0);
  REQUIRE_FALSE(json["reference_clutter_available"].GetBool());
  REQUIRE_FALSE(json["reference_clutter_concurrent"].GetBool());
  REQUIRE(json["reference_clutter_overlap_ms"].GetDouble() == 0);
  REQUIRE(json["product_queue_ms"].GetDouble() == 0);
  REQUIRE(json["product_task_ms"].GetDouble() == 0);
  REQUIRE(json["product_stages_ms"].GetDouble() == 0);
  REQUIRE(json["product_join_ms"].GetDouble() == 0);
  REQUIRE(json["worker_inclusive_host_ms"]["vkWaitForFences"].GetDouble() == 0);
}

TEST_CASE("canonical timing serialization remains submillisecond per CPI", "[.performance][input-timing-performance]")
{
  blah2::pipeline::RadarFrame::InputProcessingMetrics metrics;
  metrics.resident.available = true; metrics.path = "resident_borrowed_double";
  // Scalar diagnostics must not acquire a raster-sized traversal or payload.
  metrics.resident.mapImportBytes = 8 * (1ULL << 20) * sizeof(std::complex<double>);
  constexpr uint32_t repetitions = 1000;
  uint64_t bytes = 0;
  const auto start = std::chrono::steady_clock::now();
  for (uint32_t iteration = 0; iteration < repetitions; ++iteration) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    metrics.writeJson(writer); bytes += buffer.GetSize();
  }
  const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  INFO("timing serialization mean ms=" << ms / repetitions);
  REQUIRE(bytes / repetitions < 16384);
  REQUIRE(ms / repetitions < .25);
}

TEST_CASE("consumer cycle timing includes omitted phases and retains explicit completed identity")
{
  using Clock = std::chrono::steady_clock;
  const auto at = [](int milliseconds) {
    return Clock::time_point{} + std::chrono::milliseconds(milliseconds);
  };
  Timing timing(0);
  rapidjson::Document json;
  timing.complete_processing_cycle(at(0)); // An empty polling iteration.
  timing.update(100, {250}, {"cpi"});
  timing.record_processing_cycle(at(0), at(10), at(260), at(300));
  json.Parse(timing.to_json().c_str());
  REQUIRE_FALSE(json.HasMember("processingCycle"));
  timing.complete_processing_cycle(at(400));
  timing.complete_processing_cycle(at(900)); // Never count the same CPI twice.
  timing.update(200, {350}, {"cpi"});
  json.Parse(timing.to_json().c_str());
  const auto& first = json["processingCycle"];
  REQUIRE(json["nCpi"].GetUint64() == 2);
  REQUIRE(json["cpi"].GetDouble() == 350);
  REQUIRE(first["lastCompletedNCpi"].GetUint64() == 1);
  REQUIRE(first["lastCompletedTimestamp"].GetUint64() == 100);
  REQUIRE(first["processing"]["samples"].GetUint64() == 1);
  REQUIRE(first["processing"]["latestMs"].GetDouble() == 400);
  REQUIRE(first["capture_prepare"]["latestMs"].GetDouble() == 10);
  REQUIRE(first["pipeline"]["latestMs"].GetDouble() == 250);
  REQUIRE(first["publication"]["latestMs"].GetDouble() == 40);
  REQUIRE(first["post_publication"]["latestMs"].GetDouble() == 100);
  REQUIRE(first["completion_interval"]["samples"].GetUint64() == 0);

  timing.record_processing_cycle(at(1000), at(1020), at(1370), at(1400));
  timing.complete_processing_cycle(at(1500));
  REQUIRE(timing.completed_processing_cycles() == 2);
  json.Parse(timing.to_json().c_str());
  const auto& second = json["processingCycle"];
  REQUIRE(second["lastCompletedNCpi"].GetUint64() == 2);
  REQUIRE(second["processing"]["samples"].GetUint64() == 2);
  REQUIRE(second["processing"]["totalMs"].GetDouble() == 900);
  REQUIRE(second["processing"]["meanMs"].GetDouble() == 450);
  REQUIRE(second["processing"]["maximumMs"].GetDouble() == 500);
  REQUIRE(second["processingOver500Ms"].GetUint64() == 0);
  REQUIRE(second["pipeline"]["totalMs"].GetDouble() == 600);
  REQUIRE(second["completion_interval"]["samples"].GetUint64() == 1);
  REQUIRE(second["completion_interval"]["latestMs"].GetDouble() == 1100);

  timing.update(300, {120}, {"cpi"});
  timing.record_drained_processing_cycle(at(2000), at(2010), at(2130), at(2150));
  timing.complete_drained_processing_cycle(at(2200));
  REQUIRE(timing.completed_processing_cycles() == 3);
  json.Parse(timing.to_json(true).c_str());
  REQUIRE(json["cycleEvidenceOnly"].GetBool());
  REQUIRE(json.HasMember("processingCycle"));
  REQUIRE(json["processingCycle"]["lastCompletedNCpi"].GetUint64() == 3);
  REQUIRE(json["processingCycle"]["processing"]["samples"].GetUint64() == 3);
  REQUIRE(json["processingCycle"]["processing"]["latestMs"].GetDouble() == 200);
  int start = 3000;
  for (int duration : {800, 501, 400}) {
    timing.update(start, {300}, {"cpi"});
    timing.record_processing_cycle(at(start), at(start+10), at(start+300), at(start+310));
    timing.complete_processing_cycle(at(start+duration));
    timing.complete_processing_cycle(at(start+duration));
    start += 1000;
  }
  json.Parse(timing.to_json().c_str());
  REQUIRE(json["processingCycle"]["processing"]["maximumMs"].GetDouble() == 800);
  REQUIRE(json["processingCycle"]["processing"]["latestMs"].GetDouble() == 400);
  REQUIRE(json["processingCycle"]["processingOver500Ms"].GetUint64() == 2);
}

TEST_CASE("cycle evidence retains consecutive outcomes and lossless capture counters")
{
  using Clock = std::chrono::steady_clock;
  Timing timing(1000);
  const auto start = Clock::now();
  Timing::CaptureEvidence capture;
  capture.available = true; capture.epoch = 7; capture.lanes = 2;
  capture.accepted[0] = capture.accepted[1] = (uint64_t{1} << 53) + 1;
  const char* outcomes[]{"completed", "warmup", "rejected", "drain", "final"};
  for (unsigned index = 0; index < 10; ++index) {
    const auto begin = start + std::chrono::microseconds(index * 10);
    timing.begin_processing_evidence(begin, capture);
    timing.processing_evidence_outcome(outcomes[index % 5]);
    if (index % 5 == 3) timing.processing_evidence_drain();
    ++capture.accepted[0]; ++capture.accepted[1];
    timing.complete_processing_evidence(begin + std::chrono::microseconds(5), capture);
    timing.complete_processing_evidence(begin + std::chrono::microseconds(6), capture);
  }
  rapidjson::Document json;
  json.Parse(timing.to_json().c_str());
  const auto& evidence = json["cycleEvidence"];
  REQUIRE(std::string(evidence["fault"].GetString()).empty());
  REQUIRE(evidence["anchorUtcNs"].IsString());
  REQUIRE(evidence["records"].Size() == 8);
  for (unsigned index = 0; index < 8; ++index) {
    const auto& record = evidence["records"][index];
    REQUIRE(std::string(record["sequence"].GetString()) == std::to_string(index + 3));
    REQUIRE(std::string(record["outcome"].GetString()) == outcomes[(index + 2) % 5]);
    REQUIRE(record["captureAfter"]["available"].GetBool());
    REQUIRE(std::string(record["captureBefore"]["lanes"][0]["acceptedSamples"].GetString()) ==
      std::to_string((uint64_t{1} << 53) + index + 3));
  }
  REQUIRE(std::string(evidence["records"][1]["drainBatches"].GetString()) == "1");
}

TEST_CASE("cycle evidence clock and lifecycle faults are sticky without changing radar metrics")
{
  using Clock = std::chrono::steady_clock;
  Timing timing(1000);
  Timing::CaptureEvidence capture;
  capture.available = true; capture.lanes = 1;
  const auto start = Clock::now();
  timing.begin_processing_evidence(start, capture);
  timing.complete_processing_evidence(start - std::chrono::nanoseconds(1), capture);
  timing.update(1500, {400}, {"cpi"});
  rapidjson::Document json;
  json.Parse(timing.to_json().c_str());
  REQUIRE(std::string(json["cycleEvidence"]["fault"].GetString()) == "monotonic-clock-fault");
  REQUIRE(json["cpi"].GetDouble() == 400);
  REQUIRE(json["nCpi"].GetUint64() == 1);
  timing.fail_processing_evidence("later-fault");
  json.Parse(timing.to_json().c_str());
  REQUIRE(std::string(json["cycleEvidence"]["fault"].GetString()) == "monotonic-clock-fault");
  Timing overlap(1000);
  overlap.begin_processing_evidence(start, capture);
  overlap.begin_processing_evidence(start, capture);
  json.Parse(overlap.to_json().c_str());
  REQUIRE(std::string(json["cycleEvidence"]["fault"].GetString()) == "overlapping-cycle");
}

TEST_CASE("terminal evidence retains post-quiescence FIFO losses independently of processing retirement")
{
  using Clock = std::chrono::steady_clock;
  Timing timing(0);
  Timing::CaptureEvidence capture;
  capture.available = true; capture.lanes = 1; capture.epoch = 7;
  capture.accepted[0] = (uint64_t{1} << 53) + 1;
  const auto start = Clock::now();
  timing.begin_processing_evidence(start, capture);
  timing.processing_evidence_outcome("final");
  // The producer can deliver a tail and increment overflow after stop was
  // requested. The final snapshot must use these reconciled values.
  capture.accepted[0] += 13;
  capture.dropped[0] = 3;
  const uint64_t fifo = 13, consumer = 7, claimed = 5, previousStop = 2;
  const auto backlog = timing.capture_sample_sum({fifo, consumer, claimed});
  capture.discarded[0] = timing.capture_sample_sum({previousStop, backlog});
  timing.complete_processing_evidence(start + std::chrono::microseconds(1), capture);
  rapidjson::Document json;
  json.Parse(timing.to_json(true).c_str());
  const auto& final = json["cycleEvidence"]["records"][0]["captureAfter"];
  REQUIRE(std::string(final["lanes"][0]["acceptedSamples"].GetString()) ==
    std::to_string((uint64_t{1} << 53) + 14));
  REQUIRE(std::string(final["lanes"][0]["discardedSamples"].GetString()) == "27");
  REQUIRE(std::string(final["lanes"][0]["droppedSamples"].GetString()) == "3");
  REQUIRE(std::string(final["retiredSamples"].GetString()) == "0");
  REQUIRE(timing.capture_sample_sum({UINT64_MAX - 2, 2}) == UINT64_MAX);
  REQUIRE_THROWS_AS(timing.capture_sample_sum({UINT64_MAX, 1}), std::overflow_error);
  json.Parse(timing.to_json(true).c_str());
  REQUIRE(std::string(json["cycleEvidence"]["fault"].GetString()) == "capture-counter-overflow");
}

TEST_CASE("resident lane reservations cap all sessions before worker allocation")
{
  blah2::resident::LaneBudget budget(3, 2, 128ULL << 20);
  REQUIRE(budget.sessions == 2);
  REQUIRE(budget.bytesPerSession == (64ULL << 20));
  REQUIRE(budget.allocationLimit(0, 8ULL << 20) == (56ULL << 20));
  REQUIRE(budget.allocationLimit(1, 8ULL << 20) * 2 + (16ULL << 20) == budget.totalBytes);
  REQUIRE_THROWS_AS(budget.allocationLimit(2, 1), std::runtime_error);
  REQUIRE_THROWS_AS(budget.allocationLimit(0, 64ULL << 20), std::runtime_error);
  REQUIRE_THROWS_AS(blah2::resident::LaneBudget(0), std::invalid_argument);
}

TEST_CASE("single resident lane respects the universal Vulkan worker ceiling")
{
  const blah2::resident::LaneBudget budget(1);
  REQUIRE(budget.bytesPerSession == (64ULL << 30));
  REQUIRE(budget.allocationLimit(0, 16ULL << 20) ==
    (64ULL << 30) - (16ULL << 20));
}

TEST_CASE("portable lane lease holds only device calls and preserves optional interfaces")
{
  using namespace blah2;
  auto budget = std::make_shared<resident::LaneBudget>(1);
  struct Backend final : GpuBackend, GpuFrameBackend, GpuClutterFrameBackend {
    std::shared_ptr<resident::LaneBudget> budget;
    unsigned calls = 0;
    explicit Backend(std::shared_ptr<resident::LaneBudget> value) : budget(std::move(value)) {}
    void deviceCall() {
      bool acquired = false;
      std::thread observer([&] {
        acquired = budget->execution.try_lock();
        if (acquired) budget->execution.unlock();
      });
      observer.join();
      REQUIRE(acquired); ++calls;
    }
    GpuDevice device() const override { return {"fake:0", "fake", 0}; }
    void process(const std::vector<std::complex<float>>&, const std::vector<std::complex<float>>&,
        std::vector<std::complex<float>>&) override { deviceCall(); }
    GpuFrameBuffers frameBuffers() override { return {}; }
    void processFrame() override { deviceCall(); }
    bool clutterAvailable() const override { return true; }
    GpuClutterBuffers clutterBuffers() override { return {}; }
    bool processClutterFrame() override { deviceCall(); return true; }
  };
  auto owned = std::make_unique<Backend>(budget); auto* observed = owned.get();
  auto wrapped = leaseGpuLane(std::move(owned), budget);
  std::vector<std::complex<float>> values;
  wrapped->process(values, values, values);
  dynamic_cast<GpuFrameBackend&>(*wrapped).processFrame();
  REQUIRE(dynamic_cast<GpuClutterFrameBackend&>(*wrapped).processClutterFrame());
  REQUIRE(observed->calls == 3);
  // Independent portable workers own separate queues/fences and must not
  // serialize their host FP64 refinement through the aggregate budget lock.
  REQUIRE(budget->execution.try_lock()); budget->execution.unlock();
}

TEST_CASE("host temporal banks keep FP64 fractional paths exact and accept source epoch zero")
{
  constexpr uint32_t rows = 9, columns = 17;
  const auto makeMap = [=](uint32_t sequence) {
    auto map = std::make_unique<Map<std::complex<double>>>(rows, columns);
    for (uint32_t column = 0; column < columns; ++column) map->delay.push_back(column);
    for (uint32_t row = 0; row < rows; ++row) {
      map->doppler.push_back(double(row) - 4);
      for (uint32_t column = 0; column < columns; ++column)
        map->data[row][column] = {std::sqrt(1.0 + sequence * .125 + row * .01 + column * .001), 0};
    }
    return map;
  };
  const auto motion = track_before_detect::encodeMotionBins(1, 1, true);
  blah2::detection::DetectorIntegration integrated(4, motion, -.25);
  std::vector<std::vector<double>> history;
  blah2::detection::IntegrationMetrics metrics;
  for (uint32_t sequence = 1; sequence <= 4; ++sequence) {
    auto map = makeMap(sequence);
    std::vector<double> power;
    for (const auto& row : map->data) for (const auto cell : row) power.push_back(std::norm(cell));
    history.insert(history.begin(), std::move(power));
    metrics = integrated.process(map, 0, (sequence - 1) * 100, sequence * 100, true);
    REQUIRE(metrics.captureEpoch == 0);
    REQUIRE(metrics.ready);
  }
  REQUIRE(metrics.evidence->banks[2].ready);
  REQUIRE_FALSE(metrics.evidence->banks[3].ready);
  const auto& bank = *metrics.evidence->banks[2].map;
  const std::vector<double> doppler(bank.doppler.begin(), bank.doppler.end());
  for (uint32_t row = 0; row < rows; ++row)
    for (uint32_t column = 0; column < columns; ++column) {
      double expected = 0;
      for (int dr = -1; dr <= 1; ++dr) for (int dc = -1; dc <= 1; ++dc)
        expected = std::max(expected, track_before_detect::pathMean(history,
          columns, doppler, row, column, 4, dr, dc, -.25));
      REQUIRE(std::norm(bank.data[row][column]) == Catch::Approx(expected).epsilon(1e-14));
    }
  auto map = makeMap(5);
  const auto gap = integrated.process(map, 0, 500, 600, true);
  REQUIRE(gap.historyReset);
  REQUIRE(gap.ready);
}

TEST_CASE("temporal family PFA is preregistered and interpolation retains its originating statistic")
{
  for (const uint32_t maximum : {4u, 8u}) {
    const double pfa = 1e-4;
    double allocated = track_before_detect::passPfa(pfa, maximum, 1, 4, 0);
    for (uint32_t pass = 1; pass + 1 < track_before_detect::detectorPassCount(maximum); ++pass)
      allocated += 27 * track_before_detect::passPfa(pfa, maximum, 1, 4, pass);
    allocated += track_before_detect::passPfa(pfa, maximum, 1, 4,
      track_before_detect::detectorPassCount(maximum) - 1);
    REQUIRE(allocated == Catch::Approx(pfa).epsilon(1e-14));
  }
  blah2::detection::IntegrationMetrics metrics;
  metrics.cpis = 4; metrics.ready = true;
  metrics.evidence = std::make_shared<blah2::integration::TemporalEvidence::Result>();
  auto& bank = metrics.evidence->banks[0];
  bank.ready = true; bank.depth = 2;
  bank.window.epoch = 1; bank.window.newestSequence = 2;
  bank.window.depth = 2; bank.window.sequences = {2, 1};
  bank.map = std::make_unique<Map<std::complex<double>>>(9, 21);
  bank.motion.resize(9 * 21);
  bank.detectorPower.assign(9 * 21, 1);
  for (int column = 0; column < 21; ++column) bank.map->delay.push_back(column);
  for (int row = 0; row < 9; ++row) {
    bank.map->doppler.push_back(row - 4);
    for (auto& cell : bank.map->data[row]) cell = {1, 0};
  }
  bank.map->data[6][10] = {30, 0};
  bank.map->data[6][9] = {3, 0}; bank.map->data[6][11] = {5, 0};
  bank.detectorPower[6 * 21 + 10] = 900;
  bank.detectorPower[6 * 21 + 9] = 9;
  bank.detectorPower[6 * 21 + 11] = 25;
  bank.map->set_metrics();
  metrics.evidence->currentMap = std::make_unique<Map<std::complex<double>>>(*bank.map);
  for (auto& row : metrics.evidence->currentMap->data) for (auto& value : row) value = {1, 0};
  metrics.evidence->currentMap->set_metrics();
  auto display = *bank.map;
  CfarDetector1D detector(.01, 1, 3, 0, 0);
  Centroid centroid(2, 2, 1); Interpolate interpolate(true, true);
  auto first = blah2::detection::detectProducts(display, detector, centroid, interpolate, metrics);
  REQUIRE(first->get_nDetections() == 1);
  // A different family dominates neighboring display cells. Neither position,
  // SNR nor the original two-CPI evidence may migrate to that statistic.
  display.data[6][9] = {1000, 0}; display.data[6][11] = {2000, 0};
  display.set_metrics();
  auto second = blah2::detection::detectProducts(display, detector, centroid, interpolate, metrics);
  REQUIRE(second->get_delay() == first->get_delay());
  REQUIRE(second->get_doppler() == first->get_doppler());
  REQUIRE(second->get_snr() == first->get_snr());
  REQUIRE(second->get_evidence().front().depth == 2);
  REQUIRE(second->get_evidence().front().sequences[1] == 1);
}

TEST_CASE("lane two-CPI integration drives production detection and resets exact lineage")
{
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  using namespace blah2::multi_illuminator;
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"lane", 100000000, 10000, 20000, 16}};
  for (const uint32_t motion : {0u, 1u}) {
    auto config = smallLaneConfig();
    config.trackerMinimumSnrDb = -100;
    // RadarConfig carries the common contract's effective pass PFA.
    config.pfa /= motion ? 9.0 : 1.0;
    auto integratedConfig = config;
    integratedConfig.advanced.detectorIntegrationCpis = 2;
    integratedConfig.advanced.detectorIntegrationMotionBins = motion;
    MultiIlluminatorRadar raw(40000, 2, definitions, config);
    MultiIlluminatorRadar integrated(40000, 2, definitions, integratedConfig);
    blah2::integration::TemporalEvidence expected({2, motion, motion});
    const auto input = [](uint64_t first, uint32_t seed = 71) {
      auto value = signal("lane", 100000000, 20000, 2, 2, 2000, 8, 30, seed);
      value.samples.firstInputSample = first;
      return value;
    };
    uint64_t priorEpoch = 0;
    for (uint64_t cpi = 0; cpi < 3; ++cpi) {
      auto source = input(cpi * 4000, uint32_t(71 + cpi));
      auto single = raw.process({source});
      auto frames = integrated.process({source}, LiveTemporalIdentity{0, 7, true});
      REQUIRE(frames.size() == 1);
      auto& frame = frames.front();
      REQUIRE(frame.detectorIntegration);
      const auto& metrics = *frame.detectorIntegration;
      REQUIRE(metrics.captureEpoch == 7);
      REQUIRE(metrics.availableCpis == std::min<uint64_t>(cpi + 1, 2));
      REQUIRE(metrics.window.newestSequence == cpi + 1);
      auto evidence = expected.process(*single.front().map, metrics.window.epoch, cpi + 1);
      priorEpoch = metrics.window.epoch;
      if (!cpi) {
        REQUIRE_FALSE(metrics.ready);
        REQUIRE(single.front().detections->get_nDetections() > 0);
        REQUIRE(frame.detections->get_nDetections() == 0);
        REQUIRE(frame.tracks->get_n() == 0);
        REQUIRE(frame.map->data == single.front().map->data);
        continue;
      }
      REQUIRE(metrics.ready);
      REQUIRE(metrics.window.supportSequences() == std::vector<uint64_t>{cpi + 1, cpi});
      auto& bank = evidence.banks[motion ? 1 : 0];
      REQUIRE(frame.map->data == bank.map->data);
      const double spacing = frame.map->doppler[1] - frame.map->doppler[0];
      CfarDetector1D detector(config.pfa, config.guardCells, config.trainingCells,
        config.minimumDelay, config.minimumDopplerHz, 2);
      Centroid centroid(config.centroidRadius, config.centroidRadius, spacing);
      Interpolate interpolate(true, true);
      auto detected = detector.process(bank.map.get());
      auto centered = centroid.process(detected.get());
      auto interpolated = interpolate.process(centered.get(), bank.map.get());
      REQUIRE(frame.detections->get_delay() == interpolated->get_delay());
      REQUIRE(frame.detections->get_doppler() == interpolated->get_doppler());
      REQUIRE(frame.detections->get_snr() == interpolated->get_snr());
      REQUIRE(frame.detections->get_evidence().size() == frame.detections->get_nDetections());
      for (const auto& lineage : frame.detections->get_evidence()) {
        REQUIRE(lineage.epoch == metrics.window.epoch);
        REQUIRE(lineage.newestSequence == cpi + 1);
        REQUIRE(lineage.depth == 2);
        REQUIRE(lineage.bank == (motion ? 2 : 1));
        REQUIRE(lineage.delayMotion == metrics.window.delayMotion);
        REQUIRE(lineage.dopplerMotion == metrics.window.dopplerMotion);
        REQUIRE(lineage.sequences == metrics.window.sequences);
      }
      REQUIRE(frame.detections->get_nDetections() > 0);
      REQUIRE(frame.tracks->get_n() > 0);
    }
    auto frames = integrated.process({input(16000)}, LiveTemporalIdentity{0, 7, true});
    REQUIRE_FALSE(frames.front().detectorIntegration->ready);
    REQUIRE(frames.front().detectorIntegration->window.epoch > priorEpoch);
    REQUIRE(frames.front().detectorIntegration->window.newestSequence == 1);
    REQUIRE(frames.front().tracks->get_n() == 0);
    frames = integrated.process({input(20000)}, LiveTemporalIdentity{0, 7, true});
    REQUIRE(frames.front().detectorIntegration->ready);
    priorEpoch = frames.front().detectorIntegration->window.epoch;
    // Even adjacent sample numbers cannot bridge a capture epoch change.
    frames = integrated.process({input(24000)}, LiveTemporalIdentity{0, 8, true});
    REQUIRE_FALSE(frames.front().detectorIntegration->ready);
    REQUIRE(frames.front().detectorIntegration->window.epoch > priorEpoch);
    REQUIRE(frames.front().tracks->get_n() == 0);
    for (const uint64_t first : {28000u, 32000u}) {
      frames = integrated.process({input(first)}, LiveTemporalIdentity{0, 8, false});
      REQUIRE_FALSE(frames.front().detectorIntegration->ready);
      REQUIRE(frames.front().detectorIntegration->availableCpis == 0);
      REQUIRE(frames.front().detections->get_nDetections() == 0);
      REQUIRE(frames.front().tracks->get_n() == 0);
    }
    frames = integrated.process({input(36000)}, LiveTemporalIdentity{0, 8, true});
    REQUIRE_FALSE(frames.front().detectorIntegration->ready);
    frames = integrated.process({input(40000)}, LiveTemporalIdentity{0, 8, true});
    REQUIRE(frames.front().detectorIntegration->ready);
    // A replayed CPI and an explicit reset both require fresh history.
    frames = integrated.process({input(40000)}, LiveTemporalIdentity{0, 8, true});
    REQUIRE_FALSE(frames.front().detectorIntegration->ready);
    integrated.reset();
    frames = integrated.process({input(44000)}, LiveTemporalIdentity{0, 8, true});
    REQUIRE_FALSE(frames.front().detectorIntegration->ready);
    REQUIRE(frames.front().detectorIntegration->window.newestSequence == 1);
  }
}

TEST_CASE("per-illuminator birth thresholds preserve detector products and other lanes")
{
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"lower", 100000000, 10000, 20000, 16},
    {"upper", 101000000, 10000, 20000, 16}};
  auto baseline = smallLaneConfig(); baseline.trackerMinimumSnrDb = 100;
  auto calibrated = baseline;
  calibrated.trackerMinimumSnrDbByIlluminator["upper"] = -100;
  blah2::multi_illuminator::MultiIlluminatorRadar control(40000, 2, definitions, baseline);
  blah2::multi_illuminator::MultiIlluminatorRadar candidate(40000, 2, definitions, calibrated);
  for (uint64_t sequence = 0; sequence < 2; ++sequence) {
    if (sequence) { control.reset(); candidate.reset(); }
    std::vector<blah2::channelizer::IlluminatorOutput> input;
    for (const auto& lane : definitions) {
      auto value = signal(lane.id, lane.frequencyHz, 20000, 2, 2, 2000, 8, 30, 71);
      value.samples.firstInputSample = sequence * 4000;
      input.push_back(std::move(value));
    }
    const auto expected = control.process(input), actual = candidate.process(input);
    REQUIRE(actual.size() == 2); REQUIRE(expected.size() == 2);
    for (std::size_t lane = 0; lane < actual.size(); ++lane) {
      REQUIRE(actual[lane].map->data == expected[lane].map->data);
      REQUIRE(actual[lane].detections->to_json(1234) == expected[lane].detections->to_json(1234));
      REQUIRE(actual[lane].detections->get_nDetections() > 0);
      REQUIRE(expected[lane].tracks->get_n() == 0);
    }
    REQUIRE(actual[0].tracks->get_n() == 0);
    REQUIRE(actual[0].trackerMinimumSnrDb == 100);
    REQUIRE_FALSE(actual[0].trackerMinimumSnrOverridden);
    REQUIRE(actual[1].tracks->get_n() > 0);
    REQUIRE(actual[1].trackerMinimumSnrDb == -100);
    REQUIRE(actual[1].trackerMinimumSnrOverridden);
  }
  for (const double invalid : {std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(), -101.0, 101.0}) {
    calibrated.trackerMinimumSnrDbByIlluminator["upper"] = invalid;
    REQUIRE_THROWS_AS(blah2::multi_illuminator::MultiIlluminatorRadar(
      40000, 2, definitions, calibrated), std::invalid_argument);
  }
  calibrated.trackerMinimumSnrDbByIlluminator = {{"missing", 5}};
  REQUIRE_THROWS_AS(blah2::multi_illuminator::MultiIlluminatorRadar(
    40000, 2, definitions, calibrated), std::invalid_argument);
}

TEST_CASE("multi-illuminator radar buffers partial CPIs and rejects identity changes")
{
  constexpr uint32_t captureRate = 40000, outputRate = 20000;
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, outputRate, 16}};
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.reference.analysisSamples = 256;
  blah2::multi_illuminator::MultiIlluminatorRadar radar(
    captureRate, 2, definitions, config);
  auto half = signal("only", 100000000, outputRate, 2, 2, 1000, 8, 30, 4);
  REQUIRE(radar.process({half}).empty());
  half.samples.firstInputSample = 2000;
  auto frames = radar.process({half});
  REQUIRE(frames.size() == 1);
  auto changed = half;
  changed.id = "different";
  changed.samples.firstInputSample = 4000;
  REQUIRE_THROWS(radar.process({changed}));
  radar.reset();
  auto complete = signal("only", 100000000, outputRate, 2, 2, 2000, 8, 30, 8);
  complete.samples.firstInputSample = 0;
  REQUIRE(radar.process({complete}).size() == 1);
  complete = signal("only", 100000000, outputRate, 2, 2, 4000, 8, 30, 9);
  complete.samples.firstInputSample = 4000;
  REQUIRE(radar.process({complete}).size() == 2);
}

TEST_CASE("canonical ingress refuses missing stale or mismatched frontend plans before products")
{
  using namespace blah2;
  for (const bool replay : {false, true}) for (const bool channelized : {false, true}) {
    const uint32_t rate = 20000, captureRate = channelized ? 40000 : rate;
    iq::SignalDefinition lane{"only", 100000000, 10000, rate, 16};
    lane.frontendPlan = std::make_shared<const iq::FrontendPlan>(
      lane.frequencyHz, captureRate, 2, lane, channelized, std::vector<uint32_t>{0}, std::vector<uint32_t>{1});
    auto config = smallLaneConfig(); config.offlineReplay = replay;
    auto wrongRoles = config; wrongRoles.referenceChannel = 1; wrongRoles.surveillanceChannels = {0};
    REQUIRE_THROWS_AS(pipeline::RadarBank(captureRate, 2, {lane}, wrongRoles), std::invalid_argument);
    pipeline::RadarBank radar(captureRate, 2, {lane}, config);
    auto input = signal(lane.id, lane.frequencyHz, rate, captureRate / rate, 2, 2000, 8, 30, 4);
    input.frontendPlan = lane.frontendPlan;
    input.samples.groupDelayInputSamples = channelized ? 16 : 0;
    auto absent = input; absent.frontendPlan.reset();
    REQUIRE_THROWS_AS(radar.process({absent}), std::invalid_argument);
    auto changed = input; changed.samples.groupDelayInputSamples++;
    REQUIRE_THROWS_AS(radar.process({changed}), std::invalid_argument);
    auto other = lane; other.tapsPerPhase = 24;
    if (!channelized) other.frequencyHz++;
    changed = input;
    changed.frontendPlan = std::make_shared<const iq::FrontendPlan>(
      other.frequencyHz, captureRate, 2, other, channelized, std::vector<uint32_t>{0}, std::vector<uint32_t>{1});
    REQUIRE_THROWS_AS(radar.process({changed}), std::invalid_argument);
    const auto frames = radar.process({input});
    REQUIRE(frames.size() == 1);
    REQUIRE(frames.front().resolvedFrontendPlan == lane.frontendPlan->identity());
  }
}

TEST_CASE("multi-illuminator radar discards adaptive state across a sample gap")
{
  constexpr uint32_t captureRate = 40000, outputRate = 20000;
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, outputRate, 16}};
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.reference.analysisSamples = 256;
  blah2::multi_illuminator::MultiIlluminatorRadar radar(
    captureRate, 2, definitions, config);
  auto partial = signal("only", 100000000, outputRate, 2,
    2, 1000, 8, 30, 4);
  REQUIRE(radar.process({partial}).empty());
  auto afterGap = signal("only", 100000000, outputRate, 2,
    2, 2000, 8, 30, 8);
  afterGap.samples.firstInputSample = 8000;
  const auto frames = radar.process({afterGap});
  REQUIRE(frames.size() == 1);
  REQUIRE(frames.front().firstInputSample == 8000);
}

TEST_CASE("multi-illuminator fused maps reuse storage only after release")
{
  constexpr uint32_t captureRate = 40000, outputRate = 20000;
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, outputRate, 16}};
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.reference.analysisSamples = 256;
  blah2::multi_illuminator::MultiIlluminatorRadar radar(
    captureRate, 2, definitions, config);

  auto first = radar.process({dedicated_signal(2000)});
  REQUIRE(first.size() == 1);
  auto* firstMap = first.front().map.get();
  const auto heldValue = firstMap->data.front().front();
  auto secondInput = dedicated_signal(2000);
  secondInput.samples.firstInputSample = 4000;
  auto second = radar.process({secondInput});
  REQUIRE(second.size() == 1);
  REQUIRE(second.front().map.get() != firstMap);
  REQUIRE(firstMap->data.front().front() == heldValue);

  auto* reusable = second.front().map.get();
  first.clear();
  second.clear();
  auto thirdInput = dedicated_signal(2000);
  thirdInput.samples.firstInputSample = 8000;
  auto third = radar.process({thirdInput});
  REQUIRE(third.size() == 1);
  REQUIRE(third.front().map.get() == reusable);
}

TEST_CASE("multi-illuminator radar enforces receiver channel roles")
{
  constexpr uint32_t captureRate = 40000, outputRate = 20000;
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, outputRate, 16}};
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.reference.analysisSamples = 256;

  config.referenceChannel = 0;
  config.surveillanceChannels = {0};
  REQUIRE_THROWS_AS(blah2::multi_illuminator::MultiIlluminatorRadar(
    captureRate, 2, definitions, config), std::invalid_argument);

  config.surveillanceChannels = {1};
  blah2::multi_illuminator::MultiIlluminatorRadar dedicatedRadar(
    captureRate, 2, definitions, config);
  auto dedicatedFrames = dedicatedRadar.process({dedicated_signal(2000)});
  REQUIRE(dedicatedFrames.size() == 1);
  const auto dedicatedPeak = strongest(*dedicatedFrames.front().map);
  REQUIRE(std::abs(dedicatedPeak.first - 8) <= 1);
  REQUIRE(std::abs(dedicatedPeak.second - 30) <= 10);

  config.arrayReference = true;
  config.referenceChannels = {0};
  config.surveillanceChannels = {1};
  REQUIRE_THROWS_AS(blah2::multi_illuminator::MultiIlluminatorRadar(
    captureRate, 2, definitions, config), std::invalid_argument);

  config.referenceChannels = {0, 1};
  config.surveillanceChannels = {2};
  config.reference.protectionRelativeSteering = {{1, 0}, {0, 1}};
  blah2::multi_illuminator::MultiIlluminatorRadar arrayRadar(
    captureRate, 3, definitions, config);
  auto input = signal("only", 100000000, outputRate, 2, 3, 2000,
    8, 30, 17);
  // A two-element steering vector succeeds only if synthesis receives the two
  // configured reference channels, rather than every capture/surveillance path.
  REQUIRE(arrayRadar.process({input}).size() == 1);
}

TEST_CASE("dedicated borrowed clutter preserves shared-workspace products and ownership")
{
  constexpr uint32_t captureRate = 40000, outputRate = 20000;
  const std::vector<blah2::channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, outputRate, 16}};
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.pfa = .001; config.guardCells = 1; config.trainingCells = 4;
  config.minimumDelay = 3; config.minimumDopplerHz = 5;
  config.centroidRadius = 2;
  config.trackerM = 1; config.trackerN = 1; config.trackerDelete = 2;
  config.trackerMinimumSnrDb = -100;
  config.referenceChannel = 0;
  config.surveillanceChannels = {1};
  auto borrowedConfig = config;
  borrowedConfig.borrowedClutter = true;
  auto sharedConfig = config;
  sharedConfig.borrowedClutter = false;
  blah2::multi_illuminator::MultiIlluminatorRadar borrowed(
    captureRate, 2, definitions, borrowedConfig);
  blah2::multi_illuminator::MultiIlluminatorRadar shared(
    captureRate, 2, definitions, sharedConfig);

  auto borrowedFrames = borrowed.process({dedicated_signal(2000)});
  auto sharedFrames = shared.process({dedicated_signal(2000)});
  REQUIRE(borrowedFrames.size() == 1);
  REQUIRE(sharedFrames.size() == 1);
  const auto& borrowedFrame = borrowedFrames.front();
  const auto& sharedFrame = sharedFrames.front();
  REQUIRE(borrowedFrame.firstInputSample == sharedFrame.firstInputSample);
  REQUIRE(borrowedFrame.endInputSample == sharedFrame.endInputSample);
  REQUIRE(borrowedFrame.map->delay == sharedFrame.map->delay);
  REQUIRE(borrowedFrame.map->doppler == sharedFrame.map->doppler);
  REQUIRE(borrowedFrame.map->data.size() == sharedFrame.map->data.size());
  for (std::size_t row = 0; row < borrowedFrame.map->data.size(); ++row)
  {
    REQUIRE(borrowedFrame.map->data[row].size() ==
      sharedFrame.map->data[row].size());
    for (std::size_t column = 0;
         column < borrowedFrame.map->data[row].size(); ++column)
    {
      const auto expected = sharedFrame.map->data[row][column];
      REQUIRE(std::abs(borrowedFrame.map->data[row][column] - expected) <
        1e-8 * (1 + std::abs(expected)));
    }
  }
  REQUIRE(borrowedFrame.detections->get_delay() ==
    sharedFrame.detections->get_delay());
  REQUIRE(borrowedFrame.detections->get_doppler() ==
    sharedFrame.detections->get_doppler());
  REQUIRE(borrowedFrame.detections->get_snr() ==
    sharedFrame.detections->get_snr());
  REQUIRE(borrowedFrame.tracks->to_json(1234) ==
    sharedFrame.tracks->to_json(1234));

  const auto* borrowedHeld = borrowedFrame.map.get();
  const auto heldValue = borrowedHeld->data.front().front();
  auto next = dedicated_signal(2000);
  next.samples.firstInputSample = 4000;
  const auto nextFrames = borrowed.process({std::move(next)});
  REQUIRE(nextFrames.front().map.get() != borrowedHeld);
  REQUIRE(borrowedHeld->data.front().front() == heldValue);
}

namespace {
// A CPU numerical double for the existing worker interfaces: no device/module
// discovery. It deliberately rounds at the same FP32 IPC boundaries as GPU.
struct LaneGpuState {
  blah2::GpuGeometry geometry{};
  std::string fault;
  unsigned clutterCalls = 0, ambiguityCalls = 0;
};
class LaneGpuDouble final : public blah2::GpuBackend,
    public blah2::GpuClutterFrameBackend {
  std::shared_ptr<LaneGpuState> state_;
  std::vector<std::complex<float>> reference_, surveillance_, estimate_;
  WienerHopf clutter_;
  Ambiguity ambiguity_;
public:
  LaneGpuDouble(blah2::GpuGeometry geometry, std::shared_ptr<LaneGpuState> state)
    : state_(std::move(state)), reference_(geometry.clutterSamples),
      surveillance_(size_t(geometry.clutterSamples) * geometry.channels),
      estimate_(surveillance_.size()),
      clutter_(0, int32_t(std::max(1u, geometry.clutterBins)),
        geometry.clutterSamples ? geometry.clutterSamples : 2000),
      ambiguity_(geometry.delayMin, geometry.delayMin + geometry.delays - 1,
        -100, 100, 20000, geometry.clutterSamples ? geometry.clutterSamples : 2000, true) {
    state_->geometry = geometry;
    if (geometry.range != ambiguity_.get_nfft() ||
        geometry.doppler != ambiguity_.get_n_doppler_bins())
      throw std::invalid_argument("Lane GPU fixture geometry differs");
  }
  blah2::GpuDevice device() const override { return {"test", "CPU numerical double", 0}; }
  bool clutterAvailable() const override { return state_->fault != "unavailable"; }
  blah2::GpuClutterBuffers clutterBuffers() override {
    return {reference_.data(), reference_.size(), surveillance_.data(),
      surveillance_.size(), estimate_.data(), estimate_.size()};
  }
  bool processClutterFrame() override {
    ++state_->clutterCalls;
    if (state_->fault == "throw") throw std::runtime_error("Injected lane device loss");
    if (state_->fault == "reject") return false;
    const auto& g = state_->geometry;
    IqData reference(g.clutterSamples), input(g.clutterSamples);
    auto& r = reference.resize_for_write(g.clutterSamples);
    std::copy(reference_.begin(), reference_.end(), r.begin());
    for (uint32_t channel = 0; channel < g.channels; ++channel) {
      auto& y = input.resize_for_write(g.clutterSamples);
      const auto first = surveillance_.begin() + size_t(channel) * g.clutterSamples;
      std::copy_n(first, g.clutterSamples, y.begin());
      if (!clutter_.process(&reference, &input)) return false;
      const auto& filtered = input.view_data();
      for (uint32_t i = 0; i < g.clutterSamples; ++i)
        estimate_[size_t(channel) * g.clutterSamples + i] =
          std::complex<float>(std::complex<double>(first[i]) - filtered[i]);
    }
    if (state_->fault == "wrong") estimate_[0] += std::complex<float>(100, 0);
    return true;
  }
  void process(const std::vector<std::complex<float>>& reference,
      const std::vector<std::complex<float>>& surveillance,
      std::vector<std::complex<float>>& output) override {
    ++state_->ambiguityCalls;
    const auto& g = state_->geometry;
    const uint32_t correlation = ambiguity_.get_n_corr();
    const uint32_t samples = g.clutterSamples ? g.clutterSamples : 2000;
    std::deque<std::complex<double>> unpacked(samples);
    for (uint32_t row = 0; row < g.doppler; ++row)
      std::copy_n(reference.begin() + size_t(row) * g.range, correlation,
        unpacked.begin() + size_t(row) * correlation);
    output.resize(size_t(g.channels) * g.delays * g.doppler);
    for (uint32_t channel = 0; channel < g.channels; ++channel) {
      IqData input(samples);
      auto& y = input.resize_for_write(samples);
      for (uint32_t row = 0; row < g.doppler; ++row)
        std::copy_n(surveillance.begin() +
            (size_t(channel) * g.doppler + row) * g.range, correlation,
          y.begin() + size_t(row) * correlation);
      ambiguity_.process(unpacked, &input);
      for (uint32_t row = 0; row < g.doppler; ++row)
        for (uint32_t col = 0; col < g.delays; ++col)
          output[(size_t(channel) * g.delays + col) * g.doppler +
            (row + g.doppler / 2 + 1) % g.doppler] =
            ambiguity_.result()->data[row][col];
    }
  }
};
blah2::multi_illuminator::RadarConfig laneGpuConfig() {
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = .1;
  config.delayMin = -2; config.delayMax = 20;
  config.dopplerMin = -100; config.dopplerMax = 100;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.guardCells = 1; config.trainingCells = 4;
  config.minimumDelay = 3; config.minimumDopplerHz = 5;
  config.centroidRadius = 2;
  config.workers = 1; config.laneWorkers = 1;
  config.accelerationMode = "gpu";
  return config;
}
void compareLaneMaps(const blah2::multi_illuminator::RadarFrame& actual,
    const blah2::multi_illuminator::RadarFrame& expected) {
  REQUIRE(actual.map->delay == expected.map->delay);
  REQUIRE(actual.map->doppler == expected.map->doppler);
  REQUIRE(actual.firstInputSample == expected.firstInputSample);
  REQUIRE(actual.endInputSample == expected.endInputSample);
  double error = 0, power = 0;
  for (size_t r = 0; r < expected.map->data.size(); ++r)
    for (size_t c = 0; c < expected.map->data[r].size(); ++c) {
      error += std::norm(actual.map->data[r][c] - expected.map->data[r][c]);
      power += std::norm(expected.map->data[r][c]);
    }
  REQUIRE(error <= std::max(1e-20, power * 1e-8));
}
using SharedSignalStorage=std::vector<std::vector<std::complex<float>>>;
std::shared_ptr<SharedSignalStorage> borrowSignal(
    blah2::channelizer::IlluminatorOutput& signal) {
  auto storage=std::make_shared<SharedSignalStorage>(std::move(signal.samples.channels));
  signal.samples.channels.clear();
  blah2::iq::BorrowedSamples borrowed;borrowed.owner=storage;
  for(const auto& channel:*storage)
    std::get<blah2::iq::BorrowedSamples::FloatChannels>(borrowed.channels).push_back({channel.data(),channel.size()});
  signal.samples.borrowed=std::move(borrowed);
  return storage;
}
}

TEST_CASE("automatic role binding processes the first CPI with its physical frontend plan")
{
  using namespace blah2;
  constexpr uint32_t rate = 20000, captureRate = 2 * rate;
  iq::SignalDefinition configured{"only", 100000000, 10000, rate, 16};
  configured.automaticInputRoles = true;
  configured.frontendPlan = std::make_shared<const iq::FrontendPlan>(
    configured.frequencyHz, captureRate, 2, configured, true,
    std::vector<uint32_t>{0}, std::vector<uint32_t>{1});
  auto selected = configured;
  selected.hasInputRoles = true;
  selected.referenceChannel = 1;
  selected.surveillanceChannels = {0};
  selected.frontendPlan = std::make_shared<const iq::FrontendPlan>(
    selected.frequencyHz, captureRate, 2, selected, true,
    std::vector<uint32_t>{1}, std::vector<uint32_t>{0});
  const auto config = smallLaneConfig();
  pipeline::RadarBank rebound(captureRate, 2, {configured}, config);
  pipeline::RadarBank pinned(captureRate, 2, {selected}, config);
  rebound.prepareStartup();
  pinned.prepareStartup();
  auto retuned = selected;
  retuned.frontendPlan = std::make_shared<const iq::FrontendPlan>(
    selected.frequencyHz + 1000, captureRate, 2, selected, true,
    std::vector<uint32_t>{1}, std::vector<uint32_t>{0});
  REQUIRE_THROWS_AS(rebound.tryBindAutomaticInputRoles({retuned}), std::invalid_argument);
  auto changedMode = selected;
  changedMode.atscReferenceMode = "remod";
  REQUIRE_THROWS_AS(rebound.tryBindAutomaticInputRoles({changedMode}), std::invalid_argument);
  channelizer::IlluminatorChannelizerBank host(configured.frequencyHz, captureRate, 2, {configured});
  REQUIRE_THROWS_AS(host.bindAutomaticInputRoles({retuned}), std::invalid_argument);
  host.bindAutomaticInputRoles({selected});
  std::vector<std::vector<std::complex<float>>> raw(2, std::vector<std::complex<float>>(4000));
  auto outputs = host.process(raw, 0);
  REQUIRE(outputs.front().frontendPlan->identity() == selected.frontendPlan->identity());
  host.reset();
  REQUIRE_THROWS_AS(host.bindAutomaticInputRoles({selected}), std::logic_error);
  REQUIRE(rebound.tryBindAutomaticInputRoles({selected}));
  auto input = signal(selected.id, selected.frequencyHz, rate, 2, 2, 2000, 8, 30, 4);
  input.frontendPlan = selected.frontendPlan;
  input.samples.groupDelayInputSamples = 16;
  const auto actual = rebound.process({input});
  const auto expected = pinned.process({input});
  REQUIRE(actual.size() == 1);
  REQUIRE(expected.size() == 1);
  REQUIRE(actual.front().resolvedFrontendPlan == selected.frontendPlan->identity());
  REQUIRE(actual.front().referenceChannelIds == std::vector<uint32_t>{1});
  REQUIRE(actual.front().channelIds == std::vector<uint32_t>{0});
  compareLaneMaps(actual.front(), expected.front());
  REQUIRE_THROWS_AS(rebound.tryBindAutomaticInputRoles({selected}), std::logic_error);
}

TEST_CASE("canonical shared signal views reject ambiguous invalid or unpaired storage")
{
  using namespace blah2;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only",100000000,10000,20000,16}};
  auto config=laneGpuConfig();config.accelerationMode="cpu";
  multi_illuminator::MultiIlluminatorRadar radar(40000,2,definitions,config);
  for(const std::string fault:{"owner","mixed","null","unpaired"}){
    CAPTURE(fault);
    auto input=dedicated_signal(2000);
    auto storage=borrowSignal(input);
    if(fault=="owner")input.samples.borrowed->owner.reset();
    if(fault=="mixed")input.samples.channels.resize(2);
    auto& views=std::get<iq::BorrowedSamples::FloatChannels>(input.samples.borrowed->channels);
    if(fault=="null")views[0].values=nullptr;
    if(fault=="unpaired")--views[0].count;
    REQUIRE_THROWS_AS(radar.process({input}),std::invalid_argument);
  }
  auto valid=dedicated_signal(2000);borrowSignal(valid);
  REQUIRE(valid.samples.channels.empty());
  REQUIRE(valid.samples.channelCount()==2);
  REQUIRE_THROWS_AS(valid.samples.channel(0).at(2000),std::out_of_range);
  REQUIRE(radar.process({valid}).size()==1);
}

TEST_CASE("canonical leased ingestion preserves products across partial gap and multi CPI blocks")
{
  using namespace blah2;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only",100000000,10000,20000,16}};
  for(const bool directFloat:{false,true}){
    CAPTURE(directFloat);
    auto config=laneGpuConfig();config.accelerationMode="cpu";
    config.borrowedClutter=directFloat;
    config.pfa=.001;config.trackerM=1;config.trackerN=1;
    config.trackerDelete=2;config.trackerMinimumSnrDb=-100;
    multi_illuminator::MultiIlluminatorRadar owned(40000,2,definitions,config),
      leased(40000,2,definitions,config);
    const auto compare=[&](channelizer::IlluminatorOutput input,size_t frames){
      const auto expected=owned.process({input});
      auto storage=borrowSignal(input);
      std::weak_ptr<const void> lifetime=storage;
      std::vector<channelizer::IlluminatorOutput> block;
      block.push_back(std::move(input));
      const auto actual=leased.process(std::move(block));
      // Partial-CPI retention must have copied, and complete-CPI observers must
      // have finished. Deliberately overwrite/release the former lease now.
      for(auto& channel:*storage)
        std::fill(channel.begin(),channel.end(),std::complex<float>{123,-456});
      storage.reset();REQUIRE(lifetime.expired());
      REQUIRE(actual.size()==frames);REQUIRE(expected.size()==frames);
      for(size_t frame=0;frame<frames;++frame){
        compareLaneMaps(actual[frame],expected[frame]);
        REQUIRE(actual[frame].map->data==expected[frame].map->data);
        REQUIRE(actual[frame].inputProcessing.dequeMaterializations == 0);
        REQUIRE(actual[frame].inputProcessing.materializedSamples == 0);
        REQUIRE(actual[frame].inputProcessing.copiedSamples == 0);
        REQUIRE(actual[frame].inputProcessing.contiguousAllocations == 0);
        REQUIRE(actual[frame].inputProcessing.contiguousSamples ==
          actual[frame].inputProcessing.widenedSamples);
        REQUIRE(std::isfinite(actual[frame].inputProcessing.ingestionMs));
        REQUIRE(actual[frame].detections->to_json_km(1234,20000)==
          expected[frame].detections->to_json_km(1234,20000));
        REQUIRE(actual[frame].tracks->to_json(1234)==expected[frame].tracks->to_json(1234));
      }
    };
    compare(dedicated_signal(2000),1);
    auto half=dedicated_signal(1000);half.samples.firstInputSample=4000;
    compare(half,0);
    half.samples.firstInputSample=6000;compare(half,1);
    half.samples.firstInputSample=8000;compare(half,0);
    auto gap=dedicated_signal(2000);gap.samples.firstInputSample=16000;
    compare(gap,1); // Discards the old half, with identical adaptive reset.
    auto multiple=dedicated_signal(4000);multiple.samples.firstInputSample=20000;
    compare(multiple,2);
    owned.reset();leased.reset();compare(dedicated_signal(2000),1);
  }
}

TEST_CASE("FP64 bank ingestion preserves products through partial CPIs rejection gaps and reset")
{
  using namespace blah2;
  const std::vector<iq::SignalDefinition> definitions{{"only",100000000,10000,20000,16}};
  using Storage = std::vector<std::vector<std::complex<double>>>;
  const auto raw = dedicated_signal(4000);
  Storage values(2);
  for (size_t channel = 0; channel < 2; ++channel)
    for (const auto sample : raw.samples.channels[channel])
      values[channel].emplace_back(std::nextafter(double(sample.real()), INFINITY),
        std::nextafter(double(sample.imag()), -INFINITY));
  auto storage = std::make_shared<const Storage>(std::move(values));
  const auto input = [&](size_t offset, size_t count, uint64_t first, bool zeros = false) {
    auto owner = zeros ? std::make_shared<const Storage>(2,
      std::vector<std::complex<double>>(4000)) : storage;
    iq::SignalBlock block;
    block.id = "only"; block.frequencyHz = 100000000;
    block.samples.firstInputSample = first; block.samples.hasFirstInputSample = true;
    block.samples.inputSamplesPerOutput = 2;
    iq::BorrowedSamples::DoubleChannels views;
    for (const auto& channel : *owner) views.emplace_back(channel.data() + offset, count);
    block.samples.borrowed = iq::BorrowedSamples{owner, std::move(views)};
    return block;
  };
  for (const bool borrowed : {false, true}) {
    CAPTURE(borrowed);
    auto config = smallLaneConfig(); config.borrowedClutter = borrowed;
    config.trackerMinimumSnrDb = -100; config.advanced.detectorIntegrationCpis = 2;
    pipeline::RadarBank whole(40000, 2, definitions, config),
      split(40000, 2, definitions, config);
    const auto compare = [&](uint64_t first) {
      auto expected = whole.process({input(0, 4000, first)});
      REQUIRE(split.process({input(0, 700, first)}).empty());
      auto actual = split.process({input(700, 3300, first + 1400)});
      REQUIRE(expected.size() == 2); REQUIRE(actual.size() == expected.size());
      for (size_t frame = 0; frame < actual.size(); ++frame) {
        compareLaneMaps(actual[frame], expected[frame]);
        REQUIRE(actual[frame].map->data == expected[frame].map->data);
        REQUIRE(actual[frame].inputProcessing.widenedSamples == 0);
        REQUIRE(actual[frame].inputProcessing.copiedSamples == 4000);
        REQUIRE(actual[frame].detections->to_json(1) == expected[frame].detections->to_json(1));
        REQUIRE(actual[frame].tracks->to_json(1) == expected[frame].tracks->to_json(1));
        REQUIRE(actual[frame].detectorIntegration->ready == expected[frame].detectorIntegration->ready);
        REQUIRE(actual[frame].detectorIntegration->window.epoch == expected[frame].detectorIntegration->window.epoch);
        REQUIRE(actual[frame].detectorIntegration->window.supportSequences() ==
          expected[frame].detectorIntegration->window.supportSequences());
      }
      REQUIRE(actual.back().detections->get_nDetections() > 0);
      REQUIRE(actual.back().tracks->get_n() > 0);
    };
    compare(0);
    REQUIRE(whole.process({input(0, 700, 8000)}).empty());
    REQUIRE(split.process({input(0, 700, 8000)}).empty());
    compare(16000); // Both discard the same partial CPI at a sample gap.
    REQUIRE(whole.process({input(0, 2000, 24000, true)}).empty());
    REQUIRE(split.process({input(0, 2000, 24000, true)}).empty());
    compare(28000); // Rejected reference cannot retain temporal/tracker history.
    whole.reset(); split.reset(); compare(0);
    REQUIRE_THROWS_AS(whole.process({input(0, 2000, UINT64_MAX - 10)}), std::overflow_error);
  }
  // FP64 stays host-owned; the existing qualified stage boundary may pack CAF
  // work for portable GPU without rejecting the whole input representation.
  for (const std::string mode : {"gpu", "auto"}) {
    auto config = laneGpuConfig(); config.accelerationMode = mode;
    auto state = std::make_shared<LaneGpuState>();
    pipeline::RadarBank radar(40000, 2, definitions, config,
      [state](const GpuGeometry& geometry, const std::string&) {
        return std::make_unique<LaneGpuDouble>(geometry, state);
      });
    auto cpuConfig = config; cpuConfig.accelerationMode = "cpu";
    pipeline::RadarBank cpu(40000, 2, definitions, cpuConfig);
    radar.prepareStartup(); cpu.prepareStartup();
    auto expected = cpu.process({input(0, 2000, 0)});
    auto actual = radar.process({input(0, 2000, 0)});
    REQUIRE(actual.size() == 1); REQUIRE(expected.size() == 1);
    compareLaneMaps(actual.front(), expected.front());
    REQUIRE(actual.front().inputProcessing.widenedSamples == 0);
    REQUIRE(state->ambiguityCalls > 0);
    REQUIRE(state->clutterCalls ==
      (mode == "auto" ? 0 : Acceleration::TotalQualificationFrames + 1));
  }
}

TEST_CASE("primary FP64 live and replay adapters preserve direct products spectrum and cutout pilot")
{
  using namespace blah2;
  constexpr uint32_t samples = 2000, rate = 20000;
  constexpr uint64_t frequency = 100000000;
  for (const std::string mode : {"cpu", "gpu", "auto"}) for (const bool replay : {false, true}) {
    CAPTURE(mode, replay);
    auto config = smallLaneConfig(); config.accelerationMode = mode;
    config.offlineReplay = replay; config.borrowedClutter = false;
    config.trackerMinimumSnrDb = -100;
    config.referenceSpectrumBandwidthHz = 2000;
    auto bankState = std::make_shared<LaneGpuState>();
    auto directState = std::make_shared<LaneGpuState>();
    const auto factory = [](std::shared_ptr<LaneGpuState> state) {
      return [state](const GpuGeometry& geometry, const std::string&) {
        return std::make_unique<LaneGpuDouble>(geometry, state);
      };
    };
    pipeline::RadarBank bank(rate, 2, {{"primary", frequency, rate, rate, 16}},
      config, factory(bankState));
    IqData reference(samples), surveillance(samples);
    std::vector<IqData*> channels{&surveillance};
    auto ambiguity = pipeline::makeAmbiguity(config.delayMin, config.delayMax,
      config.dopplerMin, config.dopplerMax, rate, samples, true);
    std::vector<Ambiguity*> processors{ambiguity.get()};
    pipeline::RawIqStages frontend({config.clutterDelayMin, config.clutterDelayMax,
      samples, 1, 1, false, config.reference});
    const bool gpuClutter = pipeline::shouldOfferPortableGpuClutter(mode, true);
    Acceleration directAcceleration(mode,
      {ambiguity->get_nfft(), ambiguity->get_n_doppler_bins(), ambiguity->get_n_delay_bins(),
        1, config.delayMin, gpuClutter ? samples : 0u,
        gpuClutter ? uint32_t(config.clutterDelayMax - config.clutterDelayMin) : 0u,
        config.clutterDelayMin}, ambiguity->get_n_corr(), rate,
      ambiguity->get_doppler_middle(), "auto", factory(directState));
    pipeline::ProductStages products(pipeline::resolveRadarPlan(config,
      *ambiguity, rate, frequency, samples));
    SpectrumAnalyser spectrum(samples, 2000, frequency, rate);
    Noncoherent fusion;
    bank.prepareStartup();
    directAcceleration.prepareStartup([&](unsigned frame) {
      startup::fillIq({&reference, &surveillance}, samples, frame);
      REQUIRE(pipeline::processFrontend(frontend, &directAcceleration, reference,
        channels, processors, true, false));
    });
    std::vector<std::optional<std::complex<double>>> pilots;
    bank.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
      REQUIRE(view.illuminatorId == "primary");
      REQUIRE(view.pilotAnchorChannel == std::optional<uint32_t>(0));
      pilots.push_back(view.directPathPilot);
    });
    std::vector<std::string> expectedMaps, expectedDetections, expectedTracks, expectedSpectrum;
    std::vector<pipeline::RadarFrame> actual;
    for (uint64_t cpi = 0; cpi < 4; ++cpi) {
      auto input = dedicated_signal(samples);
      using Storage = std::vector<std::vector<std::complex<double>>>;
      auto owner = std::make_shared<Storage>(2);
      for (size_t channel = 0; channel < 2; ++channel)
        for (auto value : input.samples.channels[channel])
          (*owner)[channel].emplace_back(std::nextafter(double(value.real()), INFINITY),
            std::nextafter(double(value.imag()), -INFINITY));
      auto& ref = reference.resize_contiguous_for_write(samples);
      auto& surv = surveillance.resize_contiguous_for_write(samples);
      std::copy((*owner)[0].begin(), (*owner)[0].end(), ref.begin());
      std::copy((*owner)[1].begin(), (*owner)[1].end(), surv.begin());
      const auto pilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
        reference.sample_view(), reference.sample_view());
      const uint64_t publicationTime = 1000000 + 100 * cpi, progressTime = 100 + 100 * cpi;
      spectrum.process(&reference); expectedSpectrum.push_back(reference.to_json(publicationTime));
      REQUIRE(pipeline::processFrontend(frontend, &directAcceleration, reference,
        channels, processors, true, false, {}, {}, nullptr, {}));
      std::unique_ptr<Map<std::complex<double>>> map;
      pipeline::fuseMaps({ambiguity->result()}, fusion, nullptr, map);
      const uint64_t first = 400000 + cpi * samples;
      auto processed = products.process(map, {17, first, first + samples, progressTime, true});
      expectedMaps.push_back(map->to_json_km(publicationTime, rate));
      expectedDetections.push_back(processed.detections->to_json_km(publicationTime, rate));
      expectedTracks.push_back(processed.tracks->to_json(publicationTime));
      iq::BorrowedSamples::DoubleChannels views;
      for (const auto& channel : *owner) views.emplace_back(channel.data(), channel.size());
      input.id = "primary"; input.samples.channels.clear();
      input.samples.firstInputSample = first;
      input.samples.inputSamplesPerOutput = 1;
      input.samples.borrowed = iq::BorrowedSamples{owner, std::move(views)};
      auto output = bank.processPipelined({std::move(input)},
        pipeline::LiveTemporalIdentity{publicationTime, 17, true, {}, cpi + 1, progressTime});
      REQUIRE(pilots.back() == pilot);
      for (auto& frame : output) actual.push_back(std::move(frame));
    }
    auto drained = bank.drain();
    for (auto& frame : drained) actual.push_back(std::move(frame));
    REQUIRE(actual.size() == 4);
    for (size_t index = 0; index < actual.size(); ++index) {
      const auto timestamp = 1000000 + 100 * index;
      REQUIRE(actual[index].referenceSpectrum == expectedSpectrum[index]);
      REQUIRE(actual[index].inputProcessing.pilotAnchorMs > 0);
      REQUIRE(actual[index].map->to_json_km(timestamp, rate) == expectedMaps[index]);
      REQUIRE(actual[index].detections->to_json_km(timestamp, rate) == expectedDetections[index]);
      REQUIRE(actual[index].tracks->to_json(timestamp) == expectedTracks[index]);
      REQUIRE(actual[index].detections->get_nDetections() > 0);
      REQUIRE(actual[index].tracks->get_n() > 0);
      bool measurementAssociated = false;
      for (size_t track = 0; track < actual[index].tracks->get_n(); ++track)
        measurementAssociated |= actual[index].tracks->get_nAssociated(track) > 0;
      REQUIRE(measurementAssociated);
      REQUIRE(actual[index].publicationSequence == index + 1);
    }
    if (mode != "cpu") REQUIRE(bankState->ambiguityCalls > 0);
  }
}

TEST_CASE("canonical pending publication pins shared data through EOF drain and reset")
{
  using namespace blah2;
  multi_illuminator::PendingPublication<std::vector<channelizer::IlluminatorOutput>> pending;
  auto input=dedicated_signal(2000);
  auto owner=borrowSignal(input);std::weak_ptr<const void> lifetime=owner;
  const auto expected=(*owner)[0][7];owner.reset();
  multi_illuminator::PublicationContext context;
  context.captureEpoch=23;context.captureFirst=8000;context.captureEnd=12000;
  input.samples.firstInputSample=context.captureFirst;
  std::vector<channelizer::IlluminatorOutput> block;block.push_back(std::move(input));
  pending.store(std::move(block),context);
  REQUIRE_FALSE(lifetime.expired());
  {
    auto drained=pending.take(); // The same take path is used by EOF draining.
    REQUIRE_FALSE(pending.has_value());REQUIRE_FALSE(lifetime.expired());
    REQUIRE(drained.second.captureEpoch==23);
    REQUIRE(drained.second.captureFirst==drained.first[0].samples.firstInputSample);
    REQUIRE(drained.first[0].samples.channel(0)[7]==expected);
    pending.store(std::move(drained.first),std::move(drained.second));
  }
  REQUIRE_FALSE(lifetime.expired());pending.reset();REQUIRE(lifetime.expired());
}

TEST_CASE("canonical resident publication owns diagnostics after device storage is released")
{
  using namespace blah2;
  auto config = std::make_shared<const resident::Config>();
  std::vector<uint32_t> trace{1, 17, 23, 29};
  std::array<uint8_t, 256> proof{};
  for (size_t index = 0; index < 32; ++index) proof[160 + index] = uint8_t(index + 1);
  resident::OutputViews prepared;
  prepared.causalTrace = {trace.data(), trace.size()};
  prepared.preparedEvidence = {proof.data(), proof.size()};
  pipeline::RadarFrame frame;
  frame.residentDiagnostics.emplace(config, 11, 12, prepared);
  frame.residentDiagnostics->snapshot = {3, 5, 7};
  const auto expected = frame.residentDiagnostics->causalTrace;
  // A settled device can immediately overwrite every prepared allocation for
  // the next CPI; a delayed publication must still own the earlier bytes.
  std::fill(trace.begin(), trace.end(), 99); proof.fill(0);
  auto moved = std::move(frame);
  REQUIRE(moved.residentDiagnostics->causalTrace == expected);
  REQUIRE(moved.residentDiagnostics->logical == 11);
  REQUIRE(moved.residentDiagnostics->consumed == 12);
  REQUIRE(moved.residentDiagnostics->config == config);
  REQUIRE(moved.residentDiagnostics->snapshot == std::vector<uint8_t>{3, 5, 7});
  for (size_t index = 0; index < 32; ++index)
    REQUIRE(moved.residentDiagnostics->moduleHash[index] == index + 1);
}

TEST_CASE("canonical cross-CPI products preserve serial maps evidence and tracker order",
    "[native-metric-traversal]")
{
  using namespace blah2;
  const std::vector<iq::SignalDefinition> definitions{{"only",100000000,10000,20000,16}};
  for (const bool borrowed : {false,true}) for (const uint32_t depth : {1u,2u,8u})
      for (const bool phase : {false,true}) {
    if (phase && depth < 4) continue;
    CAPTURE(borrowed,depth,phase);
    auto config=smallLaneConfig();config.borrowedClutter=borrowed;
    config.trackerMinimumSnrDb=-100;config.trackerDelete=std::max(2u,depth-1);
    config.advanced.detectorIntegrationCpis=depth;
    config.advanced.trackBeforeDetect=depth>2;
    config.advanced.coherentIntegration.enabled=phase;
    config.advanced.coherentIntegration.policy=detection::CoherentResearchPolicy::causalContinuationV2;
    pipeline::RadarBank serial(40000,2,definitions,config),overlap(40000,2,definitions,config);
    std::vector<std::vector<uint64_t>> preceding;
    overlap.setNativeCafObserver([&](const pipeline::NativeCafView&) {
      preceding.push_back(overlap.pendingPublicationSequences());
    });
    std::vector<pipeline::RadarFrame> expected,actual;
    for (uint64_t cpi=0;cpi<depth+2;++cpi) {
      auto input=dedicated_signal(2000);input.samples.firstInputSample=cpi*4000;
      const pipeline::LiveTemporalIdentity identity{100+cpi,31,true,{12,13},cpi+1};
      auto baseline=serial.process({input},identity);
      REQUIRE(baseline.size()==1);expected.push_back(std::move(baseline.front()));
      auto owner=borrowSignal(input);std::weak_ptr<const void> lifetime=owner;owner.reset();
      auto output=overlap.processPipelined({std::move(input)},identity);
      REQUIRE(lifetime.expired()); // No borrowed frontend samples escape staging.
      REQUIRE(output.size()==(cpi?1:0));
      REQUIRE(overlap.pendingPublicationSequences()==std::vector<uint64_t>{cpi+1});
      for (auto& frame:output) actual.push_back(std::move(frame));
    }
    auto final=overlap.drain();REQUIRE(final.size()==1);
    actual.push_back(std::move(final.front()));
    REQUIRE(overlap.drain().empty());REQUIRE(overlap.pendingPublicationSequences().empty());
    REQUIRE(actual.size()==expected.size());REQUIRE(preceding.front().empty());
    for (size_t cpi=0;cpi<actual.size();++cpi) {
      if(cpi) REQUIRE(preceding[cpi]==std::vector<uint64_t>{cpi});
      const auto& a=actual[cpi];const auto& b=expected[cpi];
      REQUIRE(a.publicationSequence==cpi+1);
      REQUIRE(a.firstInputSample==b.firstInputSample);REQUIRE(a.endInputSample==b.endInputSample);
      REQUIRE(a.map->data==b.map->data);REQUIRE(a.resolvedProductPlan==b.resolvedProductPlan);
      REQUIRE(a.map->noisePower==b.map->noisePower);REQUIRE(a.map->maxPower==b.map->maxPower);
      // The observed path retains its post-observer refresh. Ordinary host
      // fusion must not traverse the same unchanged raster a second time.
      REQUIRE(a.inputProcessing.nativeMetricRefreshCells == uint64_t(a.map->rows()) * a.map->cols());
      REQUIRE(b.inputProcessing.nativeMetricRefreshCells == 0);
      REQUIRE(a.detections->to_json(1)==b.detections->to_json(1));
      REQUIRE(a.tracks->to_json(1)==b.tracks->to_json(1));
      REQUIRE(a.acceleration.active==b.acceleration.active);
      REQUIRE(a.clutterCpuExecuted==b.clutterCpuExecuted);
      REQUIRE(a.inputProcessing.path==b.inputProcessing.path);
      REQUIRE(a.inputProcessing.widenedSamples==b.inputProcessing.widenedSamples);
      for (const auto* frame : {&a, &b}) {
        const auto& timing = frame->inputProcessing;
        REQUIRE(std::isfinite(timing.productQueueMs)); REQUIRE(timing.productQueueMs >= 0);
        REQUIRE(std::isfinite(timing.productTaskMs)); REQUIRE(timing.productTaskMs > 0);
        REQUIRE(std::isfinite(timing.productStagesMs)); REQUIRE(timing.productStagesMs > 0);
        REQUIRE(timing.productTaskMs >= timing.productStagesMs);
        REQUIRE(std::isfinite(timing.productJoinMs)); REQUIRE(timing.productJoinMs >= 0);
        if (frame->detectorIntegration)
          REQUIRE(timing.productStagesMs >= frame->detectorIntegration->processingMs);
      }
      if(depth>1) {
        REQUIRE(a.detectorIntegration->captureEpoch==31);
        REQUIRE(a.detectorIntegration->window.supportSequences()==
          b.detectorIntegration->window.supportSequences());
      }
    }
  }
}

TEST_CASE("canonical frontend progresses while preceding products remain active",
    "[host-stage-scheduling][performance]")
{
  using namespace blah2;
  using Reduction = integration::CoherentReduction;
  // Hold an actual ordered product task at its existing execution boundary.
  // Declining afterward preserves the canonical CPU numerical result.
  struct HeldReduction : Reduction::Backend {
    std::mutex mutex;
    std::condition_variable changed;
    std::chrono::steady_clock::time_point deadline;
    unsigned calls = 0, active = 0, peak = 0;
    bool release = false, timedOut = false, overlapped = false;
    bool exactFloat64Available() const noexcept override { return true; }
    Reduction::Status execute(const Reduction::Request&,
        std::vector<Reduction::Cell>&) override { return Reduction::Status::unsupported; }
    std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
      std::unique_lock lock(mutex);
      ++calls; peak = std::max(peak, ++active); changed.notify_all();
      if (calls == 1 && !changed.wait_until(lock, deadline, [&] { return release; }))
        timedOut = true;
      --active;
      return std::vector<Reduction::Result>(requests.size());
    }
  };
  auto held = std::make_shared<HeldReduction>();
  auto config = smallLaneConfig(); config.offlineReplay = true;
  config.borrowedClutter = true; config.advanced.detectorIntegrationCpis = 4;
  config.advanced.trackBeforeDetect = true;
  config.trackerDelete = 4;
  config.advanced.coherentIntegration.enabled = true;
  config.coherentReductionBackend = held;
  pipeline::RadarBank radar(40000, 2, {{"only",100000000,10000,20000,16}}, config);
  std::vector<uint64_t> frontends, pendingAtOverlap;
  radar.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
    frontends.push_back(view.firstInputSample);
    if (view.firstInputSample == 8000) {
      std::lock_guard lock(held->mutex);
      held->overlapped = held->active == 1 && held->calls == 1;
      pendingAtOverlap = radar.pendingPublicationSequences();
      held->release = true; held->changed.notify_all();
    }
  });
  const auto process = [&](uint64_t sequence) {
    auto input = dedicated_signal(2000);
    input.samples.firstInputSample = (sequence - 1) * 4000;
    return radar.processPipelined({std::move(input)},
      pipeline::LiveTemporalIdentity{100 + sequence, 23, true, {12,13}, sequence});
  };
  held->deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  REQUIRE(process(1).empty());
  auto first = process(2);
  bool productStarted;
  {
    std::unique_lock lock(held->mutex);
    productStarted = held->changed.wait_until(lock, held->deadline, [&] { return held->active == 1; });
  }
  // The frontend itself releases CPI 2. Serializing frontend 3 behind products
  // 2 must hit the bounded deadline and fail, independent of machine speed.
  auto second = process(3);
  auto third = radar.drain();
  REQUIRE(productStarted); REQUIRE(held->overlapped); REQUIRE_FALSE(held->timedOut);
  REQUIRE(held->calls == 2); REQUIRE(held->peak == 1);
  REQUIRE(frontends == std::vector<uint64_t>{0,4000,8000});
  REQUIRE(pendingAtOverlap == std::vector<uint64_t>{2});
  REQUIRE(radar.pendingPublicationSequences().empty());
  uint64_t sequence = 0;
  for (const auto* output : {&first, &second, &third}) {
    ++sequence; REQUIRE(output->size() == 1);
    const auto& frame = output->front();
    REQUIRE(frame.publicationSequence == sequence);
    REQUIRE(frame.firstInputSample == (sequence - 1) * 4000);
    REQUIRE(frame.detectorIntegration);
    REQUIRE(frame.detectorIntegration->captureEpoch == 23);
    const std::vector<uint64_t> support = sequence == 1 ?
      std::vector<uint64_t>{1} : std::vector<uint64_t>{sequence, sequence - 1};
    REQUIRE(frame.detectorIntegration->window.supportSequences() == support);
  }
}

TEST_CASE("host scheduling preserves multilane products publication and partial CPI ownership",
    "[host-stage-scheduling]")
{
  using namespace blah2;
  const std::vector<iq::SignalDefinition> definitions{
    {"a",100000000,10000,20000,16}, {"b",100000000,10000,20000,16},
    {"c",100000000,10000,20000,16}};
  for (const size_t workers : {1u, 3u}) for (const bool coherent : {false, true}) {
    CAPTURE(workers, coherent);
    auto config = smallLaneConfig(); config.laneWorkers = workers;
    config.borrowedClutter = true; config.trackerMinimumSnrDb = -100;
    config.advanced.detectorIntegrationCpis = coherent ? 8 : 2;
    config.trackerDelete = coherent ? 7 : 2;
    config.advanced.trackBeforeDetect = coherent;
    config.advanced.coherentIntegration.enabled = coherent;
    config.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    pipeline::RadarBank serial(40000,2,definitions,config), scheduled(40000,2,definitions,config);
    std::vector<pipeline::RadarFrame> expected, actual;
    const auto append = [](auto& destination, auto frames) {
      for (auto& frame : frames) destination.push_back(std::move(frame));
    };
    uint64_t first = 0;
    // Exercise both an incomplete CPI and multiple CPIs in one consume();
    // the final complete block remains drain-owned.
    for (uint64_t sequence = 1; sequence <= 10; ++sequence) {
      const auto count = sequence == 1 || sequence == 2 ? 1000u : sequence == 3 ? 4000u : 2000u;
      std::vector<iq::SignalBlock> input;
      for (const auto& lane : definitions) {
        auto block = dedicated_signal(count); block.id = lane.id;
        block.samples.firstInputSample = first;
        input.push_back(std::move(block));
      }
      const pipeline::LiveTemporalIdentity identity{100+sequence,23,true,{12,13},sequence};
      append(expected, serial.process(input, identity));
      append(actual, scheduled.processPipelined(std::move(input), identity));
      first += count * 2;
    }
    append(actual, scheduled.drain());
    REQUIRE(scheduled.pendingPublicationSequences().empty());
    const auto order = [](const auto& left, const auto& right) {
      return std::tie(left.illuminatorId,left.firstInputSample) <
        std::tie(right.illuminatorId,right.firstInputSample);
    };
    std::sort(expected.begin(),expected.end(),order); std::sort(actual.begin(),actual.end(),order);
    REQUIRE(actual.size() == expected.size()); REQUIRE(actual.size() == 30);
    for (size_t i = 0; i < actual.size(); ++i) {
      const auto& a = actual[i]; const auto& b = expected[i];
      REQUIRE(a.map->data == b.map->data);
      REQUIRE(a.detections->to_json(1) == b.detections->to_json(1));
      REQUIRE(a.tracks->to_json(1) == b.tracks->to_json(1));
      REQUIRE(a.publicationSequence == b.publicationSequence);
      REQUIRE(a.firstInputSample == b.firstInputSample); REQUIRE(a.endInputSample == b.endInputSample);
      REQUIRE(a.resolvedProductPlan == b.resolvedProductPlan);
      REQUIRE(a.resolvedFrontendPlan == b.resolvedFrontendPlan);
      REQUIRE(a.detectorIntegration->window.supportSequences() ==
        b.detectorIntegration->window.supportSequences());
      REQUIRE(a.detectorIntegration->captureEpoch == b.detectorIntegration->captureEpoch);
      REQUIRE(a.clutterCpuExecuted == b.clutterCpuExecuted);
    }
  }
}

TEST_CASE("canonical cross-CPI reset rejection and invalid input join pending products")
{
  using namespace blah2;
  const std::vector<iq::SignalDefinition> definitions{{"only",100000000,10000,20000,16}};
  auto config=smallLaneConfig();config.advanced.detectorIntegrationCpis=2;
  pipeline::RadarBank radar(40000,2,definitions,config);
  const auto input=[](uint64_t first) {auto value=dedicated_signal(2000);
    value.samples.firstInputSample=first;return value;};
  REQUIRE(radar.processPipelined({input(0)},{pipeline::LiveTemporalIdentity{1,7,true,{},1}}).empty());
  auto rejected=input(4000);
  std::fill(rejected.samples.channels[0].begin(),rejected.samples.channels[0].end(),std::complex<float>{});
  auto prior=radar.processPipelined({rejected},{pipeline::LiveTemporalIdentity{2,7,true,{},2}});
  REQUIRE(prior.size()==1);REQUIRE(prior.front().publicationSequence==1);
  REQUIRE(radar.pendingPublicationSequences().empty());
  REQUIRE_FALSE(radar.laneHealth().front().lastAccepted);
  REQUIRE(radar.laneHealth().front().rejectedCpis==1);
  REQUIRE(radar.processPipelined({input(8000)},{pipeline::LiveTemporalIdentity{3,7,true,{},3}}).empty());
  auto epoch=radar.processPipelined({input(12000)},{pipeline::LiveTemporalIdentity{4,8,true,{},4}});
  REQUIRE(epoch.size()==1);REQUIRE(epoch.front().publicationSequence==3);
  REQUIRE(epoch.front().detectorIntegration->captureEpoch==7);
  auto final=radar.drain();REQUIRE(final.size()==1);
  REQUIRE(final.front().detectorIntegration->captureEpoch==8);
  REQUIRE(final.front().detectorIntegration->availableCpis==1);
  REQUIRE(radar.processPipelined({input(16000)}).empty());
  radar.reset();REQUIRE(radar.drain().empty());
  REQUIRE(radar.processPipelined({input(0)}).empty());
  REQUIRE_THROWS_AS(radar.processPipelined({}),std::invalid_argument);
  REQUIRE(radar.pendingPublicationSequences().empty());REQUIRE(radar.drain().empty());
}

TEST_CASE("canonical cross-CPI qualification retains each input identity through completion")
{
  using namespace blah2;
  char directory[]="/tmp/vectorwarp-overlap-observer-XXXXXX";REQUIRE(mkdtemp(directory));
  {
    auto config=smallLaneConfig();config.offlineReplay=true;
    config.advanced.detectorIntegrationCpis=2;
    pipeline::RadarBank radar(40000,2,{{"only",100000000,10000,20000,16}},config);
    qualification_observer::Config observation;observation.directory=directory;observation.clutter=true;
    radar.setQualificationObserver(std::make_shared<qualification_observer::Observer>(observation,true,true));
    for(uint64_t cpi=0;cpi<3;++cpi) {
      auto input=dedicated_signal(2000);input.samples.firstInputSample=cpi*4000;
      (void)radar.processPipelined({input},pipeline::LiveTemporalIdentity{cpi,17,true,{11,12},cpi+1});
    }
    REQUIRE(radar.drain().size()==1);
  }
  std::ifstream artifact(std::string(directory)+"/coherent-observer.jsonl");
  std::map<std::pair<uint64_t,std::string>,unsigned> counts;
  std::string line;
  while(std::getline(artifact,line)) {
    rapidjson::Document value;value.Parse(line.c_str());REQUIRE_FALSE(value.HasParseError());
    const auto sequence=value["sequence"].GetUint64();
    REQUIRE(sequence>=1);REQUIRE(sequence<=3);
    REQUIRE(value["captureEpoch"].GetUint64()==17);
    REQUIRE(value["captureFirst"].GetUint64()==(sequence-1)*4000);
    REQUIRE(value["captureEnd"].GetUint64()==sequence*4000);
    REQUIRE(value["actual_gain_db"][0].GetDouble()==11);
    ++counts[{sequence,value["stage"].GetString()}];
  }
  for(uint64_t sequence=1;sequence<=3;++sequence)
    for(const char* stage:{"input","clutter","products","detector","temporal_scores"})
      REQUIRE(counts[std::make_pair(sequence,std::string(stage))]==1);
  artifact.close();std::filesystem::remove_all(directory);
}

TEST_CASE("exact recording capture intervals survive nonaligned decimation and CPI overlap")
{
  using namespace blah2;
  constexpr uint32_t rate=20000,samples=2000;
  constexpr uint64_t frequency=100000000;
  for(uint32_t decimation:{1u,2u,4u}) for(uint32_t phase=0;phase<decimation;++phase) {
    CAPTURE(decimation,phase);
    char directory[]="/tmp/vectorwarp-capture-grid-observer-XXXXXX";REQUIRE(mkdtemp(directory));
    const uint64_t origin=4000+phase,width=uint64_t(samples)*decimation;
    const uint64_t gridOrigin=origin+(decimation-origin%decimation)%decimation;
    {
      auto config=smallLaneConfig();config.offlineReplay=true;config.accelerationMode="cpu";
      config.borrowedClutter=false;config.advanced.detectorIntegrationCpis=2;
      std::vector<iq::SignalDefinition> definitions{{"only",frequency,10000,rate,16}};
      pipeline::RadarBank radar(rate*decimation,2,definitions,config);
      channelizer::IlluminatorChannelizerBank ingress(frequency,rate*decimation,2,definitions);
      qualification_observer::Config observation;observation.directory=directory;observation.clutter=true;
      radar.setQualificationObserver(std::make_shared<qualification_observer::Observer>(observation,true,true));
      for(uint64_t cpi=0;cpi<3;++cpi) {
        const uint64_t first=origin+cpi*width;
        auto wideband=signal("only",frequency,rate*decimation,1,2,width,16,30,71+uint32_t(cpi));
        auto input=ingress.process(wideband.samples.channels,first);
        REQUIRE(input.front().samples.firstInputSample==gridOrigin+cpi*width);
        auto completed=radar.processPipelined(std::move(input),pipeline::LiveTemporalIdentity{
          cpi,0,true,{11,12},cpi+1,std::nullopt,std::array<uint64_t,2>{first,first+width}});
        for(const auto& frame:completed) {
          REQUIRE(frame.firstInputSample==gridOrigin+(frame.publicationSequence-1)*width);
          REQUIRE(frame.detectorIntegration->endInputSample==gridOrigin+frame.publicationSequence*width);
        }
      }
      REQUIRE(radar.drain().size()==1);
    }
    std::ifstream artifact(std::string(directory)+"/coherent-observer.jsonl");
    std::map<std::pair<uint64_t,std::string>,unsigned> counts;std::string line;
    while(std::getline(artifact,line)) {
      rapidjson::Document value;value.Parse(line.c_str());REQUIRE_FALSE(value.HasParseError());
      const auto sequence=value["sequence"].GetUint64();REQUIRE(sequence>=1);REQUIRE(sequence<=3);
      REQUIRE(value["captureEpoch"].GetUint64()==0);
      REQUIRE(value["captureFirst"].GetUint64()==origin+(sequence-1)*width);
      REQUIRE(value["captureEnd"].GetUint64()==origin+sequence*width);
      REQUIRE(std::string(value["input_lineage"]["firstInputSampleExact"].GetString())==
        std::to_string(gridOrigin+(sequence-1)*width));
      REQUIRE(std::string(value["input_lineage"]["endInputSampleExact"].GetString())==
        std::to_string(gridOrigin+sequence*width));
      ++counts[{sequence,value["stage"].GetString()}];
    }
    for(uint64_t sequence=1;sequence<=3;++sequence)
      for(const char* stage:{"input","clutter","products","detector","temporal_scores"})
        REQUIRE(counts[std::make_pair(sequence,std::string(stage))]==1);
    artifact.close();std::filesystem::remove_all(directory);
  }
}

TEST_CASE("canonical qualification retires consecutive rejected CPIs before valid overlap")
{
  using namespace blah2;
  char directory[]="/tmp/vectorwarp-rejected-observer-XXXXXX";REQUIRE(mkdtemp(directory));
  {
    auto config=smallLaneConfig();config.offlineReplay=true;
    pipeline::RadarBank radar(40000,2,{{"only",100000000,10000,20000,16}},config);
    qualification_observer::Config observation;observation.directory=directory;
    observation.clutter=true;
    radar.setQualificationObserver(std::make_shared<qualification_observer::Observer>(observation,true,true));
    const auto input=[](uint64_t first,bool reject) {auto value=dedicated_signal(2000);
      value.samples.firstInputSample=first;
      if(reject)std::fill(value.samples.channels[0].begin(),value.samples.channels[0].end(),
        std::complex<float>{});
      return value;};
    const auto process=[&](uint64_t sequence,bool reject){
      return radar.processPipelined({input((sequence-1)*4000,reject)},
        pipeline::LiveTemporalIdentity{sequence,17,true,{11,12},sequence});};
    REQUIRE(process(1,true).empty());
    REQUIRE(process(2,true).empty());
    REQUIRE(process(3,false).empty());
    auto beforeReject=process(4,true);REQUIRE(beforeReject.size()==1);
    REQUIRE(beforeReject.front().publicationSequence==3);
    REQUIRE(process(5,false).empty());
    auto next=process(6,false);REQUIRE(next.size()==1);
    REQUIRE(next.front().publicationSequence==5);
    REQUIRE(radar.drain().size()==1);
  }
  std::ifstream artifact(std::string(directory)+"/coherent-observer.jsonl");
  std::map<std::pair<uint64_t,std::string>,unsigned> counts;
  std::string line;
  while(std::getline(artifact,line)){
    rapidjson::Document value;value.Parse(line.c_str());REQUIRE_FALSE(value.HasParseError());
    ++counts[{value["sequence"].GetUint64(),value["stage"].GetString()}];
  }
  for(uint64_t sequence:{1u,2u,4u}){
    REQUIRE(counts[{sequence,"input"}]==1);REQUIRE(counts[{sequence,"rejected"}]==1);
    REQUIRE(counts[{sequence,"detector"}]==0);REQUIRE(counts[{sequence,"temporal_scores"}]==0);
  }
  for(uint64_t sequence:{3u,5u,6u}){
    REQUIRE(counts[{sequence,"input"}]==1);REQUIRE(counts[{sequence,"rejected"}]==0);
    REQUIRE(counts[{sequence,"detector"}]==1);REQUIRE(counts[{sequence,"temporal_scores"}]==1);
  }
  artifact.close();std::filesystem::remove_all(directory);
}

TEST_CASE("CPI publication FIFO binds delayed lanes and bounds reset ownership")
{
  using namespace blah2::multi_illuminator;
  PublicationFifo fifo(3);
  PublicationContext first;first.timestampMs=11;first.captureEpoch=7;
  first.captureFirst=4000;first.captureEnd=8000;first.publishFullMap=true;first.inputGainDb={1,2};
  auto second=first;second.timestampMs=22;second.captureEpoch=8;second.captureFirst=0;
  second.captureEnd=4000;second.publishFullMap=false;second.inputGainDb={3,4};
  const auto a=fifo.append(first),b=fifo.append(second);
  REQUIRE(fifo.at(a).timestampMs==11);REQUIRE(fifo.at(a).captureEpoch==7);
  REQUIRE(fifo.at(a).publishFullMap);REQUIRE(fifo.at(b).inputGainDb==second.inputGainDb);
  fifo.retain({a,b});REQUIRE(fifo.size()==2);
  fifo.retain({b});REQUIRE(fifo.size()==1);REQUIRE_THROWS_AS(fifo.at(a),std::logic_error);
  const auto c=fifo.append(first),d=fifo.append(second);
  REQUIRE_THROWS_AS(fifo.append(first),std::logic_error);
  fifo.retain({c,d});REQUIRE(fifo.size()==2);
  fifo.reset();REQUIRE(fifo.size()==0);REQUIRE_THROWS_AS(fifo.at(c),std::logic_error);
  REQUIRE(fifo.append(first)>d); // Reset never aliases an earlier result token.
}

TEST_CASE("split submission overlaps prior work and joins owned input before unwind",
    "[split-submission][performance]")
{
  using namespace blah2;
  utility::FixedExecutor consumer(1), submitter(1);
  SECTION("scope exit blocks until the submitted operation completes") {
    std::mutex mutex;
    std::condition_variable changed;
    bool submitted = false, leavingScope = false;
    std::promise<void> release;
    const auto released = release.get_future().share();
    auto destruction = consumer.submit([&] {
      multi_illuminator::PendingSubmission submission(submitter.submit([&] {
        {
          std::lock_guard lock(mutex);
          submitted = true;
          changed.notify_all();
        }
        released.wait();
      }));
      std::lock_guard lock(mutex);
      leavingScope = true;
      changed.notify_all();
    });
    bool observed = false;
    {
      std::unique_lock lock(mutex);
      observed = changed.wait_for(lock, std::chrono::seconds(10), [&] {
        return submitted && leavingScope;
      });
    }
    const bool blocked = observed &&
      destruction.wait_for(std::chrono::milliseconds(250)) ==
        std::future_status::timeout;
    release.set_value();
    destruction.get();
    REQUIRE(observed);
    REQUIRE(blocked);
  }
  for (const bool failPrior : {false, true}) for (const bool failSubmission : {false, true}) {
    CAPTURE(failPrior, failSubmission);
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false, priorReady = false, unwinding = false,
      release = false, timedOut = false;
    bool inputPreserved = false, published = false, caught = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    auto iteration = consumer.submit([&] {
      try {
        const auto input = std::make_shared<const std::vector<float>>(
          std::initializer_list<float>{1, -2, 3});
        const std::weak_ptr<const std::vector<float>> borrowed = input;
        multi_illuminator::PendingSubmission submission(submitter.submit([&, borrowed] {
          std::unique_lock lock(mutex);
          entered = true; changed.notify_all();
          if (!changed.wait_until(lock, deadline, [&] { return release; })) timedOut = true;
          const auto pinned = borrowed.lock();
          inputPreserved = pinned && *pinned == std::vector<float>{1, -2, 3};
          if (failSubmission) throw std::runtime_error("injected submission failure");
        }));
        struct UnwindSignal {
          std::mutex& mutex;
          std::condition_variable& changed;
          bool& unwinding;
          ~UnwindSignal() {
            std::lock_guard lock(mutex);
            unwinding = true;
            changed.notify_all();
          }
        } unwindSignal{mutex, changed, unwinding};
        {
          std::lock_guard lock(mutex);
          priorReady = true; changed.notify_all();
        }
        if (failPrior) throw std::runtime_error("injected prior-frame failure");
        multi_illuminator::publish_then_advance(
          [&] { published = true; }, [&] { submission.get(); });
      } catch (const std::runtime_error&) { caught = true; }
    });
    bool overlapped = false, joined = false;
    {
      std::unique_lock lock(mutex);
      overlapped = changed.wait_until(lock, deadline, [&] {
        return entered && priorReady && (!failPrior || unwinding);
      });
      joined = iteration.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
      release = true; changed.notify_all();
    }
    iteration.get();
    REQUIRE(overlapped); REQUIRE(joined); REQUIRE_FALSE(timedOut);
    REQUIRE(inputPreserved); REQUIRE(published == !failPrior);
    REQUIRE(caught == (failPrior || failSubmission));
  }
}

TEST_CASE("completed publication precedes a failing advance drain")
{
  using blah2::multi_illuminator::publish_then_advance;
  std::vector<uint64_t> emitted;
  const uint64_t completed = 41, drainedByFallback = 42;
  publish_then_advance(
    [&] { emitted.push_back(completed); },
    [&] { emitted.push_back(drainedByFallback); });
  REQUIRE(emitted == std::vector<uint64_t>{completed, drainedByFallback});

  emitted.clear();
  publish_then_advance([&] { emitted.push_back(completed); }, [] {});
  REQUIRE(emitted == std::vector<uint64_t>{completed});
}

TEST_CASE("publication timing snapshots bind adversarial two-token batches through drain reset")
{
  using namespace blah2::multi_illuminator;
  PublicationFifo fifo(2);
  PublicationContext prior;
  prior.timestampMs=1100; prior.samplePositionAvailable=true;
  prior.captureEpoch=7; prior.captureFirst=4000; prior.captureEnd=8000;
  prior.captureBacklogSamples={51,52}; prior.captureDroppedSamples={7,8};
  prior.capturePrepareMs=3; prior.channelizerMs=11; prior.inputDiscontinuity=true;
  prior.acceleration.active="cpu"; prior.acceleration.state="fallback";
  prior.widebandCpuExecuted=true;
  prior.eventTime=blah2::rspduo_cpi_sample_epoch(7,4000,8000,40000);
  auto current=prior;
  current.timestampMs=2200; current.captureEpoch=8;
  current.captureFirst=0; current.captureEnd=4000;
  current.captureBacklogSamples={5,6}; current.captureDroppedSamples={0,0};
  current.capturePrepareMs=4; current.channelizerMs=22; current.inputDiscontinuity=false;
  current.acceleration.active="vulkan-wideband"; current.acceleration.state="active";
  current.widebandGpuExecuted=true; current.widebandCpuExecuted=false;
  current.eventTime=blah2::rspduo_cpi_sample_epoch(8,0,4000,40000);
  const auto a=fifo.append(prior), b=fifo.append(current);

  std::vector<RadarFrame> frames(3);
  // Lane completion order need not be token order; duplicate tokens must not
  // duplicate timing, and the first frame must not label the whole batch.
  for (std::size_t index=0;index<frames.size();++index) {
    auto& frame=frames[index]; const bool old=index==1;
    frame.publicationSequence=old?a:b;
    frame.illuminatorId=std::to_string(index);
    frame.acceleration.active=old?"cpu":"vulkan";
    frame.acceleration.state=old?"fallback":"ready";
    frame.clutterAcceleration=frame.acceleration;
    frame.ambiguityGpuExecuted=frame.clutterGpuExecuted=!old;
    frame.ambiguityCpuExecuted=frame.clutterCpuExecuted=old;
  }
  REQUIRE(fifo.snapshotsFor(std::vector<RadarFrame>{}).empty());
  std::vector<RadarFrame> onlyPrior(1); onlyPrior[0].publicationSequence=a;
  const auto delayed=fifo.snapshotsFor(onlyPrior);
  REQUIRE(delayed.size()==1); REQUIRE(delayed[0].second.timestampMs==prior.timestampMs);
  onlyPrior[0].publicationSequence=b+1;
  REQUIRE_THROWS_AS(fifo.snapshotsFor(onlyPrior),std::logic_error);
  const auto publications=fifo.snapshotsFor(frames);
  REQUIRE(publications.size()==2);
  REQUIRE(publications[0].first==a); REQUIRE(publications[1].first==b);
  fifo.reset(); // finishCurrent/fallback can retire the source before emission.

  Timing timing(1000);
  std::vector<uint64_t> emitted;
  for (const auto& [sequence,context] : publications) {
    const auto& expected=sequence==a?prior:current;
    const auto aggregate=aggregate_status(frames,sequence);
    REQUIRE(aggregate.ambiguity.members.size()==(sequence==a?1u:2u));
    REQUIRE(aggregate.clutter.members.size()==(sequence==a?1u:2u));
    REQUIRE(aggregate.ambiguityGpuExecuted==(sequence==b));
    REQUIRE(aggregate.ambiguityCpuExecuted==(sequence==a));
    timing.update(context.timestampMs,{context.capturePrepareMs,context.channelizerMs},
      {"multi_capture_prepare","multi_channelizer_wall"});
    timing.set_capture_queues(context.captureBacklogSamples,context.captureDroppedSamples);
    timing.set_capture_sample_position(context.samplePositionAvailable,context.captureEpoch,
      context.captureFirst,context.captureEnd);
    timing.set_input_discontinuity(context.inputDiscontinuity);
    timing.set_wideband_acceleration(context.acceleration,context.widebandGpuExecuted,
      context.widebandCpuExecuted);
    timing.set_acceleration(aggregate.ambiguity,aggregate.ambiguityGpuExecuted,
      aggregate.ambiguityCpuExecuted);
    timing.set_clutter_acceleration(aggregate.clutter,aggregate.clutterGpuExecuted,
      aggregate.clutterCpuExecuted);
    rapidjson::Document document;
    document.Parse(blah2::annotate_event_time(timing.to_json(),context.eventTime).c_str());
    REQUIRE_FALSE(document.HasParseError());
    REQUIRE(document["timestamp"].GetUint64()==expected.timestampMs);
    REQUIRE(document["captureEpoch"].GetUint64()==expected.captureEpoch);
    REQUIRE(document["captureFirstEpochSample"].GetUint64()==expected.captureFirst);
    REQUIRE(document["captureEndEpochSample"].GetUint64()==expected.captureEnd);
    REQUIRE(document["captureBacklogSamples"][0].GetUint64()==expected.captureBacklogSamples[0]);
    REQUIRE(document["captureDroppedSamples"][1].GetUint64()==expected.captureDroppedSamples[1]);
    REQUIRE(document["inputDiscontinuity"].GetBool()==expected.inputDiscontinuity);
    REQUIRE(document["multi_capture_prepare"].GetDouble()==expected.capturePrepareMs);
    REQUIRE(document["multi_channelizer_wall"].GetDouble()==expected.channelizerMs);
    REQUIRE(std::string(document["eventTime"]["epoch"].GetString())==std::to_string(expected.captureEpoch));
    REQUIRE(std::string(document["eventTime"]["firstSample"].GetString())==std::to_string(expected.captureFirst));
    REQUIRE(std::string(document["eventTime"]["endSample"].GetString())==std::to_string(expected.captureEnd));
    REQUIRE(document["widebandAcceleration"]["gpuExecuted"].GetBool()==expected.widebandGpuExecuted);
    REQUIRE(document["acceleration"]["members"].Size()==(sequence==a?1u:2u));
    emitted.push_back(document["timestamp"].GetUint64());
  }
  REQUIRE(emitted==std::vector<uint64_t>{1100,2200});
  REQUIRE(aggregate_status(frames,b+1).ambiguity.members.empty());
}

TEST_CASE("portable cohorts cap workers before construction and retain capacity after a failed slot")
{
  using namespace blah2;
  for (const std::string mode : {"auto", "gpu"}) {
    auto config = laneGpuConfig(); config.accelerationMode = mode;
    std::vector<channelizer::IlluminatorDefinition> definitions;
    for (unsigned lane = 0; lane < 9; ++lane)
      definitions.push_back({"lane-" + std::to_string(lane), 100000000 + 100000 * lane,
        10000, 20000, 16});
    unsigned attempts = 0;
    const auto factory = [&](const GpuGeometry& geometry, const std::string&) -> std::unique_ptr<GpuBackend> {
      if (++attempts == 2) throw std::runtime_error("injected allocation failure");
      return std::make_unique<LaneGpuDouble>(geometry, std::make_shared<LaneGpuState>());
    };
    multi_illuminator::MultiIlluminatorRadar radar(40000, 2, definitions, config, factory);
    REQUIRE(attempts == 8); // slot nine never reaches even an injected factory
    std::vector<channelizer::IlluminatorOutput> input;
    for (const auto& lane : definitions)
      input.push_back(signal(lane.id, lane.frequencyHz, 20000, 2, 2, 2000, 8, 30, 17));
    auto frames = radar.process(std::move(input));
    REQUIRE(frames.size() == 9);
    REQUIRE(frames[1].acceleration.state == "fallback");
    REQUIRE(frames[1].acceleration.reason.find("allocation failure") != std::string::npos);
    REQUIRE(frames[8].acceleration.active == "cpu");
    REQUIRE(frames[8].acceleration.reason.find("aggregate-gpu-capacity-exhausted") != std::string::npos);
    REQUIRE_FALSE(frames[8].ambiguityGpuExecuted);
    REQUIRE(frames[8].ambiguityCpuExecuted);
  }
}

TEST_CASE("portable replacement cannot double a retired resident GPU reservation")
{
  using namespace blah2;
  auto config = laneGpuConfig(); config.accelerationMode = "auto";
  config.accelerationDevice = "auto";
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"first", 100000000, 10000, 20000, 16}};
  unsigned attempts = 0;
  const auto factory = [&](const GpuGeometry& geometry, const std::string& device) {
    REQUIRE(device == "auto"); // The resident candidate must not pin portable selection.
    ++attempts;
    return std::make_unique<LaneGpuDouble>(geometry, std::make_shared<LaneGpuState>());
  };
  {
    struct Pending {
      Pending(){++gpu_worker_lifetime::pendingReaps();}
      ~Pending(){--gpu_worker_lifetime::pendingReaps();}
    } pending;
    multi_illuminator::MultiIlluminatorRadar blocked(40000, 2, definitions, config, factory);
    REQUIRE(attempts == 0);
  }
  multi_illuminator::MultiIlluminatorRadar available(40000, 2, definitions, config, factory);
  REQUIRE(attempts == 1);
}

TEST_CASE("explicit GPU qualifies clutter while AUTO avoids its round trip")
{
  using namespace blah2;
  for (const std::string mode : {"gpu", "auto"}) for (const int first : {-2, 2}) {
    auto config = laneGpuConfig();
    config.accelerationMode = mode;
    config.clutterDelayMin = first; config.clutterDelayMax = first + 6;
    const std::vector<channelizer::IlluminatorDefinition> definitions{
      {"first", 100000000, 10000, 20000, 16},
      {"second", 100100000, 10000, 20000, 16}};
    std::vector<std::shared_ptr<LaneGpuState>> states;
    const auto factory = [&](const GpuGeometry& geometry, const std::string&) {
      auto state = std::make_shared<LaneGpuState>(); states.push_back(state);
      return std::make_unique<LaneGpuDouble>(geometry, state);
    };
    multi_illuminator::MultiIlluminatorRadar accelerated(40000, 2, definitions, config, factory);
    auto cpuConfig = config; cpuConfig.accelerationMode = "cpu";
    multi_illuminator::MultiIlluminatorRadar cpu(40000, 2, definitions, cpuConfig);
    accelerated.prepareStartup(); accelerated.prepareStartup();
    REQUIRE(states.size() == definitions.size());
    for (const auto& state : states) {
      if (mode == "gpu") {
        REQUIRE(state->geometry.clutterSamples == 2000);
        REQUIRE(state->geometry.clutterBins == 6);
        REQUIRE(state->geometry.clutterDelayMin == first);
        REQUIRE(state->clutterCalls == Acceleration::TotalQualificationFrames);
      } else {
        REQUIRE(state->geometry.clutterSamples == 0);
        REQUIRE(state->geometry.clutterBins == 0);
        REQUIRE(state->clutterCalls == 0);
      }
    }
    std::vector<channelizer::IlluminatorOutput> input;
    for (const auto& definition : definitions)
      input.push_back(signal(definition.id, definition.frequencyHz, 20000, 2, 2, 2000, 8, 30, 17));
    const auto baseline = cpu.process(input), frames = accelerated.process(input);
    REQUIRE(frames.size() == 2);
    for (size_t lane = 0; lane < frames.size(); ++lane) {
      compareLaneMaps(frames[lane], baseline[lane]);
      REQUIRE(frames[lane].inputProcessing.dequeMaterializations == 0);
      REQUIRE(frames[lane].inputProcessing.materializedSamples == 0);
      REQUIRE(frames[lane].inputProcessing.contiguousSamples ==
        (mode == "gpu" ? 4000 : 0));
      REQUIRE(frames[lane].clutterAcceleration.requested == mode);
      if (mode == "gpu") {
        REQUIRE(frames[lane].clutterAcceleration.active == "vulkan");
        REQUIRE(frames[lane].clutterAcceleration.state == "ready");
        REQUIRE(frames[lane].clutterAcceleration.reason.find("AUTO selected") ==
          std::string::npos);
        REQUIRE(frames[lane].clutterGpuExecuted);
        REQUIRE_FALSE(frames[lane].clutterCpuExecuted);
      } else {
        REQUIRE(frames[lane].clutterAcceleration.active == "cpu");
        REQUIRE(frames[lane].clutterAcceleration.state == "selected");
        REQUIRE(frames[lane].clutterAcceleration.reason ==
          "AUTO selected CPU clutter to avoid the portable GPU filtered-IQ round trip");
        REQUIRE(frames[lane].clutterCpuExecuted);
        REQUIRE_FALSE(frames[lane].clutterGpuExecuted);
      }
    }
  }
}

TEST_CASE("exact primary hashes retain qualified GPU warmup and refuse live or automatic evidence", "[primary-parity]")
{
  using namespace blah2;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  for (const std::string mode : {"cpu", "gpu", "auto"}) for (const bool offline : {false, true}) {
    CAPTURE(mode, offline);
    auto config = laneGpuConfig(); config.accelerationMode = mode;
    config.offlineReplay = offline; config.replayPrimaryParity = true;
    config.advanced.detectorIntegrationCpis = 2;
    const auto state = std::make_shared<LaneGpuState>();
    const auto factory = [state](const GpuGeometry& geometry, const std::string&) {
      return std::make_unique<LaneGpuDouble>(geometry, state);
    };
    multi_illuminator::MultiIlluminatorRadar radar(40000, 2, definitions, config, factory);
    radar.prepareStartup();
    if (offline && mode != "auto") {
      const auto actual = radar.process({dedicated_signal(2000)});
      REQUIRE(actual.size() == 1);
      REQUIRE(actual.front().detectorIntegration);
      REQUIRE(actual.front().detectorIntegration->availableCpis == 1);
      REQUIRE_FALSE(actual.front().detectorIntegration->ready);
      if (mode == "gpu") {
        REQUIRE(actual.front().ambiguityGpuExecuted);
        REQUIRE_FALSE(actual.front().ambiguityCpuExecuted);
        REQUIRE(actual.front().acceleration.state == "ready");
      }
      rapidjson::Document receipt; receipt.Parse(actual.front().primaryParityJson.c_str());
      REQUIRE_FALSE(receipt.HasParseError());
      REQUIRE(std::string(receipt["map"].GetString()) == analysis::native_map_sha256(*actual.front().map));
      REQUIRE(std::string(receipt["detection"].GetString()) == actual.front().detections->primary_sha256());
      REQUIRE(std::string(receipt["track"].GetString()) == actual.front().tracks->primary_sha256());
    } else {
      REQUIRE_THROWS_AS(radar.process({dedicated_signal(2000)}), std::runtime_error);
    }
  }
}

TEST_CASE("lane clutter rejection retains exact CPU fallback and independently qualified ambiguity")
{
  using namespace blah2;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  for (const std::string fault : {"unavailable", "reject", "wrong", "throw"})
    for (const bool runtime : {false, true}) {
      if (runtime && fault == "wrong") continue;
      auto config = laneGpuConfig();
      auto state = std::make_shared<LaneGpuState>();
      if (!runtime) state->fault = fault;
      CAPTURE(fault, runtime);
      const auto factory = [state](const GpuGeometry& geometry, const std::string&) {
        return std::make_unique<LaneGpuDouble>(geometry, state);
      };
      multi_illuminator::MultiIlluminatorRadar accelerated(40000, 2, definitions, config, factory);
      config.accelerationMode = "cpu";
      multi_illuminator::MultiIlluminatorRadar cpu(40000, 2, definitions, config);
      accelerated.prepareStartup();
      if (runtime) state->fault = fault;
      for (uint64_t frame = 0; frame < 3; ++frame) {
        CAPTURE(frame);
        auto input = dedicated_signal(2000);
        input.samples.firstInputSample = frame * 4000;
        const auto baseline = cpu.process({input});
        const unsigned before = state->clutterCalls;
        const auto actual = accelerated.process({input});
        REQUIRE(actual.size() == 1);
        compareLaneMaps(actual.front(), baseline.front());
        REQUIRE(actual.front().inputProcessing.dequeMaterializations == 0);
        REQUIRE(actual.front().clutterAcceleration.active == "cpu");
        REQUIRE(actual.front().clutterAcceleration.state == "fallback");
        REQUIRE_FALSE(actual.front().clutterAcceleration.reason.empty());
        REQUIRE(actual.front().clutterCpuExecuted);
        REQUIRE(actual.front().clutterGpuExecuted ==
          (!frame && (fault == "reject" || (!runtime && fault == "wrong"))));
        REQUIRE(state->clutterCalls == before +
          uint32_t(!frame && fault != "unavailable" &&
            (runtime || fault == "reject" || fault == "wrong")));
        if (fault != "throw") {
          REQUIRE(actual.front().acceleration.active == "vulkan");
          REQUIRE(actual.front().ambiguityGpuExecuted);
        }
      }
    }
}

TEST_CASE("zero-reference CPI is dropped and later valid input recovers without observation")
{
  using namespace blah2;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  for (const std::string mode : {"cpu", "gpu", "auto"})
    for (const bool split : {false, true}) {
      CAPTURE(mode, split);
      auto config = laneGpuConfig(); config.accelerationMode = mode;
      auto state = std::make_shared<LaneGpuState>();
      const auto factory = [state](const GpuGeometry& geometry, const std::string&) {
        return std::make_unique<LaneGpuDouble>(geometry, state);
      };
      multi_illuminator::MultiIlluminatorRadar radar(40000, 2, definitions, config, factory);
      std::vector<uint64_t> observed;
      radar.setNativeCafObserver([&](const multi_illuminator::NativeCafView& view) {
        observed.push_back(view.firstInputSample);
      });
      radar.prepareStartup();
      REQUIRE(observed.empty());
      REQUIRE(radar.process({dedicated_signal(2000)}).size() == 1);
      REQUIRE(radar.laneHealth().front().acceptedCpis == 1);
      auto rejected = dedicated_signal(2000);
      std::fill(rejected.samples.channels[0].begin(), rejected.samples.channels[0].end(),
        std::complex<float>{});
      rejected.samples.firstInputSample = 4000;
      if (split) {
        auto tail = rejected;
        for (auto& channel : rejected.samples.channels) channel.resize(1000);
        for (auto& channel : tail.samples.channels) channel.erase(channel.begin(), channel.begin() + 1000);
        tail.samples.firstInputSample = 6000;
        REQUIRE(radar.process({rejected}).empty());
        REQUIRE(radar.process({tail}).empty());
      } else {
        REQUIRE(radar.process({rejected}).empty());
      }
      REQUIRE(observed == std::vector<uint64_t>{0});
      const auto rejectedHealth = radar.laneHealth().front();
      REQUIRE(rejectedHealth.rejectedCpis == 1);
      REQUIRE_FALSE(rejectedHealth.lastAccepted);
      REQUIRE(rejectedHealth.lastFirstInputSample == 4000);
      REQUIRE(rejectedHealth.lastReason == "clutter_reference_rejected");
      auto recovered = dedicated_signal(2000);
      recovered.samples.firstInputSample = 8000;
      const auto actual = radar.process({recovered});
      REQUIRE(actual.size() == 1);
      REQUIRE(observed == std::vector<uint64_t>{0, 8000});
      const auto recoveredHealth = radar.laneHealth().front();
      REQUIRE(recoveredHealth.acceptedCpis == 2);
      REQUIRE(recoveredHealth.rejectedCpis == 1);
      REQUIRE(recoveredHealth.lastAccepted);
      REQUIRE(recoveredHealth.lastReason.empty());
      REQUIRE(actual.front().trackerDiagnostics.tracksBefore == 0);
      config.accelerationMode = "cpu";
      multi_illuminator::MultiIlluminatorRadar fresh(40000, 2, definitions, config);
      const auto expected = fresh.process({recovered});
      REQUIRE(expected.size() == 1);
      compareLaneMaps(actual.front(), expected.front());
    }
}

TEST_CASE("a rejected CPI inside a larger input does not skip the following CPI")
{
  using namespace blah2;
  auto config = laneGpuConfig(); config.accelerationMode = "cpu";
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  multi_illuminator::MultiIlluminatorRadar radar(40000, 2, definitions, config);
  auto input = dedicated_signal(2000), valid = input;
  std::fill(input.samples.channels[0].begin(), input.samples.channels[0].end(),
    std::complex<float>{});
  for (size_t channel = 0; channel < input.samples.channels.size(); ++channel)
    input.samples.channels[channel].insert(input.samples.channels[channel].end(),
      valid.samples.channels[channel].begin(), valid.samples.channels[channel].end());
  const auto result = radar.process({input});
  REQUIRE(result.size() == 1);
  REQUIRE(result.front().firstInputSample == 4000);
  REQUIRE(result.front().endInputSample == 7998);
}

TEST_CASE("nondivisible lane CPI retains sample cadence and actual CAF axes")
{
  using namespace blah2;
  auto config = laneGpuConfig(); config.accelerationMode = "cpu";
  config.cpiSeconds = 2003.0 / 20000;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  multi_illuminator::MultiIlluminatorRadar radar(40000, 2, definitions, config);
  Ambiguity oracle(config.delayMin, config.delayMax, config.dopplerMin,
    config.dopplerMax, 20000, 2003, true);
  for (uint64_t cpi = 0; cpi < 2; ++cpi) {
    auto input = dedicated_signal(2003);
    input.samples.firstInputSample = cpi * 4006;
    const auto frames = radar.process({input});
    REQUIRE(frames.size() == 1);
    REQUIRE(frames.front().firstInputSample == cpi * 4006);
    REQUIRE(frames.front().endInputSample == cpi * 4006 + 4004);
    REQUIRE(frames.front().map->doppler == oracle.result()->doppler);
  }
}

TEST_CASE("FM waveform label never silently changes the default reference")
{
  using namespace blah2;
  auto config = laneGpuConfig(); config.accelerationMode = "cpu";
  std::vector<channelizer::IlluminatorDefinition> rawDefinitions{
    {"only", 100000000, 10000, 20000, 16}};
  auto fmDefinitions = rawDefinitions; fmDefinitions.front().standard = "FM";
  multi_illuminator::MultiIlluminatorRadar raw(40000, 2, rawDefinitions, config);
  multi_illuminator::MultiIlluminatorRadar fm(40000, 2, fmDefinitions, config);
  const auto input = dedicated_signal(2000);
  const auto baseline = raw.process({input}), actual = fm.process({input});
  REQUIRE(baseline.size() == 1); REQUIRE(actual.size() == 1);
  compareLaneMaps(actual.front(), baseline.front());
  REQUIRE(actual.front().map->data == baseline.front().map->data);
  config.experimentalFmReferenceQualityFilter = true;
  REQUIRE_THROWS_AS(multi_illuminator::MultiIlluminatorRadar(40000, 2, rawDefinitions, config), std::invalid_argument);
  multi_illuminator::MultiIlluminatorRadar liveExperimental(40000, 2, fmDefinitions, config);
  config.offlineReplay = true;
  REQUIRE_THROWS_AS(multi_illuminator::MultiIlluminatorRadar(40000, 2, rawDefinitions, config), std::invalid_argument);
  multi_illuminator::MultiIlluminatorRadar experimental(40000, 2, fmDefinitions, config);
  // dedicated_signal already supplies a 20 kHz lane; the 40 kHz capture
  // rate only defines sample lineage here, not another channelizer pass.
  IqData pilotReference(2000), conditionedPilot(2000);
  for (const auto sample : input.samples.channels[0]) pilotReference.push_back(sample);
  conditioning::FmReferenceQualityFilter pilotFilter(20000);
  REQUIRE(pilotFilter.process(pilotReference, conditionedPilot).applied);
  const auto expectedPilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
    conditionedPilot.sample_view(), pilotReference.sample_view());
  REQUIRE(expectedPilot);
  const auto selfPilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
    conditionedPilot.sample_view(), conditionedPilot.sample_view());
  REQUIRE(selfPilot); REQUIRE(std::abs(*selfPilot - 1.) < 1e-12);
  REQUIRE(std::abs(*expectedPilot - *selfPilot) > .05);
  unsigned observedPilots = 0;
  experimental.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
    REQUIRE(view.directPathPilot); ++observedPilots;
    REQUIRE(std::abs(*view.directPathPilot - *expectedPilot) < 1e-12);
  });
  for (uint64_t cpi = 0; cpi < 3; ++cpi) {
    // This CPI-local quality filter has no retained sample/filter state;
    // repeated lane IQ must retain the same conditioned-versus-raw gauge.
    auto next = input; next.samples.firstInputSample = cpi * 4000;
    const auto masked = experimental.process({next}), live = liveExperimental.process({next});
    REQUIRE(masked.size() == 1); REQUIRE(live.size() == 1);
    compareLaneMaps(masked.front(), live.front());
    REQUIRE(masked.front().map->data == live.front().map->data);
    REQUIRE(masked.front().detections->to_json(1) == live.front().detections->to_json(1));
    REQUIRE(masked.front().tracks->to_json(1) == live.front().tracks->to_json(1));
    REQUIRE(masked.front().inputProcessing.dequeMaterializations == 0);
    if (!cpi) REQUIRE(masked.front().map->data != baseline.front().map->data);
  }
  REQUIRE(observedPilots == 3);
}

TEST_CASE("CPU clutter workspace switches preserve learned reference state")
{
  using namespace blah2;
  pipeline::RawIqStages::Config config;
  config.clutterDelayMin = -2; config.clutterDelayMax = 4;
  config.samples = 2000; config.paths = 1; config.eagerPlanning = true;
  config.reference.analysisSamples = 128; config.reference.analysisInterval = 1;
  pipeline::RawIqStages stages(config);
  IqData first(2000), second(2000), reference(2000);
  startup::fillIq({&first, &second}, 2000, 0);
  stages.reference().process_into({&first, &second}, reference);
  auto metrics = stages.reference().get_metrics();
  REQUIRE(metrics.updates > 0);
  stages.setBorrowed(true);
  REQUIRE(stages.reference().get_metrics().updates == metrics.updates);
  REQUIRE(stages.reference().get_metrics().weights == metrics.weights);
  stages.reference().process_into({&first, &second}, reference);
  metrics = stages.reference().get_metrics();
  stages.setBorrowed(false);
  REQUIRE(stages.reference().get_metrics().updates == metrics.updates);
  REQUIRE(stages.reference().get_metrics().weights == metrics.weights);
}

TEST_CASE("native CAF observer preserves channels and does not change radar products")
{
  using namespace blah2;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  auto config = laneGpuConfig(); config.accelerationMode = "cpu";
  config.surveillanceChannels = {2, 1};
  multi_illuminator::MultiIlluminatorRadar observed(40000, 3, definitions, config),
    baseline(40000, 3, definitions, config);
  unsigned calls = 0;
  bool sawComplexPhase = false;
  observed.setNativeCafObserver([&](const multi_illuminator::NativeCafView& view) {
    ++calls;
    REQUIRE(view.illuminatorId == "only");
    REQUIRE(view.channelIds == std::vector<uint32_t>{2, 1});
    REQUIRE(view.referenceChannelIds == std::vector<uint32_t>{0});
    REQUIRE(view.maps.size() == 2);
    REQUIRE(view.firstInputSample == 0);
    REQUIRE(view.endInputSample == 3998);
    REQUIRE(view.sampleRateHz == 20000);
    REQUIRE_FALSE(view.resolvedProductPlan.empty());
    REQUIRE_FALSE(view.referenceConditioningIdentity.empty());
    REQUIRE_FALSE(view.referenceGaugeIdentity.empty());
    REQUIRE(view.samples == 2000);
    REQUIRE(view.correlationSamples > 0);
    REQUIRE(view.fused != nullptr);
    for (const auto* map : view.maps)
      for (const auto& row : map->data)
        for (const auto value : row) sawComplexPhase |= std::abs(value.imag()) > 1e-12;
  });
  observed.prepareStartup(); baseline.prepareStartup();
  REQUIRE(calls == 0);
  const auto input = signal("only", 100000000, 20000, 2, 3, 2000, 8, 30, 71);
  const auto expected = baseline.process({input}), actual = observed.process({input});
  REQUIRE(actual.size() == 1); REQUIRE(expected.size() == 1);
  REQUIRE(calls == 1); REQUIRE(sawComplexPhase);
  compareLaneMaps(actual.front(), expected.front());
  REQUIRE(actual.front().detections->to_json_km(1, 20000) ==
    expected.front().detections->to_json_km(1, 20000));
  REQUIRE(actual.front().tracks->to_json(1) == expected.front().tracks->to_json(1));
  REQUIRE_THROWS_AS(observed.setNativeCafObserver({}), std::logic_error);
}

TEST_CASE("offline sparse coherent acceptance preserves canonical radar detections and tracks", "[sparse-coherent]")
{
  using namespace blah2;
  using Experiment = integration::DirectPathCoherentExperiment;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  auto config = laneGpuConfig(); config.accelerationMode = "cpu"; config.offlineReplay = true;
  config.surveillanceChannels = {2, 1};
  multi_illuminator::MultiIlluminatorRadar observed(40000, 3, definitions, config),
    baseline(40000, 3, definitions, config);
  Experiment::Config evidence; evidence.channelIds = {2, 1}; evidence.spatialCoefficients = {1, 0};
  evidence.anchorChannelId = 2; auto& t = evidence.temporal;
  t.delayMotionBins = t.dopplerMotionBins = 1; t.minimumCoherence = 0;
  t.refineDopplerPhase = t.interpolateDelay = true; t.sourceDomain = {true, 3, 5};
  Experiment dense(evidence, true), sparse(evidence, true);
  std::array<uint64_t, 3> available{}; uint64_t calls = 0;
  observed.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
    ++calls; REQUIRE(view.publicationSequence == calls); REQUIRE(view.directPathPilot);
    const auto& selected = *view.maps.front(); auto power = selected;
    for (auto& row : power.data) for (auto& value : row) value = {std::norm(value), 0};
    const auto cells = Experiment::selectTerminals(selected, t.sourceDomain, 4);
    REQUIRE(cells.size() == 4);
    // This synthetic fixture owns exact canonical coordinates; no recording
    // authentication is invented, and no selector calibration is applied.
    Experiment::Frame frame{7, calls, view.firstInputSample / view.inputSamplesPerOutput,
      view.firstInputSample / view.inputSamplesPerOutput + view.samples, view.frequencyHz, 1,
      view.sampleRateHz, true, true};
    Experiment::Pilot pilot{frame, 2, *view.directPathPilot, std::min(1., std::norm(*view.directPathPilot))};
    const auto a = dense.processReadOnly(view.maps, view.channelIds, frame, pilot, power);
    const auto b = sparse.processReadOnly(view.maps, view.channelIds, frame, pilot, power, nullptr, nullptr, &cells);
    REQUIRE_FALSE(b.nullCalibrated); REQUIRE(b.declaredPerCellTrials == 252);
    for (uint32_t bank = 0; bank < 3; ++bank) for (auto cell : cells) {
      const auto coherent = b.coherentAt(bank, cell), nc = b.noncoherentAt(bank, cell);
      REQUIRE(coherent.valid == a.coherentAt(bank, cell).valid);
      REQUIRE(nc.valid == a.noncoherentAt(bank, cell).valid);
      if (coherent.valid) { REQUIRE(coherent.power == a.coherentAt(bank, cell).power); ++available[bank]; }
      if (nc.valid) REQUIRE(nc.power == a.noncoherentAt(bank, cell).power);
    }
  });
  observed.prepareStartup(); baseline.prepareStartup();
  for (uint64_t cpi = 0; cpi < 8; ++cpi) {
    auto input = signal("only", 100000000, 20000, 2, 3, 2000, 8, 30, uint32_t(71 + cpi));
    input.samples.firstInputSample = cpi * 4000;
    pipeline::LiveTemporalIdentity identity{1000 + cpi * 100, 7, true, {}, cpi + 1, 1000 + cpi * 100,
      std::array<uint64_t, 2>{cpi * 4000, (cpi + 1) * 4000}};
    const auto expected = baseline.process({input}, identity), actual = observed.process({input}, identity);
    REQUIRE(actual.size() == 1); REQUIRE(expected.size() == 1);
    compareLaneMaps(actual.front(), expected.front());
    REQUIRE(actual.front().detections->to_json(1) == expected.front().detections->to_json(1));
    REQUIRE(actual.front().tracks->to_json(1) == expected.front().tracks->to_json(1));
  }
  REQUIRE(calls == 8); for (auto count : available) REQUIRE(count > 0);
}

TEST_CASE("canonical retained CAF lineage survives the real recording reader across topologies")
{
  using namespace blah2;
  namespace cr = integration::coherent_replay;
  constexpr uint32_t rate = 20000, samples = 2000, channels = 3;
  constexpr uint64_t frequency = 100000000, origin = 1001, epoch = 7;
  for (const auto ratio : {1u, 2u}) for (const bool array : {false, true}) {
    CAPTURE(ratio, array);
    char directory[] = "/tmp/vectorwarp-retained-reader-XXXXXX"; REQUIRE(mkdtemp(directory));
    const auto path = std::filesystem::path(directory) / "capture.blah2iq";
    const uint64_t width = uint64_t(samples) * ratio;
    RecordingBlockMetadata metadata;
    metadata.receiverDetailsJson = "{\"identity\":\"reader-contract-fixture\"}";
    metadata.perChannelGainDb = {10.25, 20.5, 30.75}; metadata.gainProvenance = "sample-aligned-readback";
    auto& context = metadata.context;
    context.referenceMode = array ? "array_eigenbeam" : "dedicated";
    context.referenceChannels = array ? std::vector<uint32_t>{0, 1, 2} : std::vector<uint32_t>{0};
    context.surveillanceChannels = array ? std::vector<uint32_t>{2, 0, 1} : std::vector<uint32_t>{2, 1};
    context.coherent = array; // Declaration is never spatial calibration.
    context.configurationSha256 = std::string(64, 'a'); context.codeSha256 = std::string(64, 'b');
    const auto acquisitionJson = acquisition::serialize(&metadata, "Kraken", channels,
      rate * ratio, frequency, epoch, origin, origin + width, true, {{1, origin, width, 0, width}});
    auto raw = signal("retained", frequency, rate * ratio, 1, channels, width, 8 * ratio, 30, 971);
    { RecordingWriter writer(path, {channels, rate * ratio, frequency, 0, "blah2", acquisitionJson});
      writer.append(raw.samples.channels); writer.close(); }
    std::ifstream file(path, std::ios::binary);
    const std::string bytes(std::istreambuf_iterator<char>(file), {}); file.close();
    ReplayOptions options; options.channels = channels; options.sampleRate = rate * ratio; options.frequency = frequency;
    options.expectedRecordingSha256 = acquisition::digest(bytes);
    RecordingReader reader(path, options);
    const auto& recorded = reader.provenance();
    REQUIRE(recorded.acquisitionIntegrityValid); REQUIRE(recorded.acquisitionHashTrusted);
    REQUIRE(recorded.perChannelGainDb == metadata.perChannelGainDb);
    IqBlock read; REQUIRE(reader.read(read)); REQUIRE(read == raw.samples.channels); REQUIRE_FALSE(reader.read(raw.samples.channels));
    auto config = smallLaneConfig(); config.arrayReference = array;
    config.referenceChannels = context.referenceChannels; config.surveillanceChannels = context.surveillanceChannels;
    config.offlineReplay = true;
    std::vector<iq::SignalDefinition> definitions{{"retained", frequency, ratio == 1 ? rate : 10000, rate, 16}};
    definitions.front().frontendPlan = std::make_shared<const iq::FrontendPlan>(frequency, rate * ratio,
      channels, definitions.front(), ratio != 1, context.referenceChannels, context.surveillanceChannels);
    pipeline::RadarBank bank(rate * ratio, channels, definitions, config);
    unsigned calls = 0;
    bank.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
      ++calls;
      auto lineage = cr::canonicalRetainedLineage(view, recorded, cr::RetainedLineage::Representation::complexFloat64);
      REQUIRE(lineage.synchronizedChannels);
      REQUIRE_FALSE(lineage.phaseCalibrated); REQUIRE(lineage.spatialCalibrationEpoch == 0);
      REQUIRE(lineage.canonicalFirstSample == view.firstInputSample / ratio);
      REQUIRE(lineage.canonicalEndSample - lineage.canonicalFirstSample == samples);
      REQUIRE(view.endInputSample - view.firstInputSample == uint64_t(samples - 1) * ratio);
      REQUIRE(lineage.channelIds == context.surveillanceChannels);
      REQUIRE(lineage.referenceChannelIds == context.referenceChannels);
      REQUIRE(lineage.gainChannelIds == std::vector<uint32_t>{0, 1, 2});
      REQUIRE(lineage.actualGainDb == recorded.perChannelGainDb);
      REQUIRE(lineage.radarPlanHash != lineage.frontendPlanHash);
      REQUIRE_FALSE(view.processingBackendIdentity.empty());
      REQUIRE(view.publicationSequence == 1);
      // Live origin has its own Capture-owned session/reset and actual
      // metadata; no file/raw hash is invented to reuse recording admission.
      auto live = static_cast<pipeline::NativeCafIdentity>(view);
      auto ingress = std::make_shared<LiveAcquisitionIdentity>(LiveAcquisitionIdentity{3, 0, epoch, origin,
        origin + width, frequency, rate * ratio, std::make_shared<const RecordingBlockMetadata>(metadata)});
      live.liveAcquisition = ingress;
      const auto liveLineage = cr::canonicalRetainedLineage(live,
        cr::RetainedLineage::Representation::complexFloat64);
      REQUIRE(cr::retainedLineageHash(liveLineage) == cr::retainedLineageHash(lineage));
      auto torn = live; auto tornIngress = std::make_shared<LiveAcquisitionIdentity>(*ingress);
      ++tornIngress->endSample; torn.liveAcquisition = tornIngress;
      REQUIRE_FALSE(cr::canonicalRetainedLineage(torn,
        cr::RetainedLineage::Representation::complexFloat64).synchronizedChannels);
      auto requested = std::make_shared<RecordingBlockMetadata>(metadata);
      requested->gainProvenance = "requested-settings-only"; ingress->metadata = requested;
      REQUIRE_FALSE(cr::canonicalRetainedLineage(live,
        cr::RetainedLineage::Representation::complexFloat64).synchronizedChannels);
      requested->gainProvenance = "sample-aligned-readback";
      requested->context.codeSha256.clear();
      REQUIRE_FALSE(cr::canonicalRetainedLineage(live,
        cr::RetainedLineage::Representation::complexFloat64).synchronizedChannels);
      auto dropped = static_cast<pipeline::NativeCafIdentity>(view); dropped.directPathPilot.reset();
      REQUIRE(cr::sameRetainedLineage(lineage, cr::canonicalRetainedLineage(dropped, recorded,
        cr::RetainedLineage::Representation::complexFloat64)));
      auto untrusted = recorded; untrusted.acquisitionHashTrusted = false;
      auto missing = cr::canonicalRetainedLineage(view, untrusted, cr::RetainedLineage::Representation::complexFloat64);
      REQUIRE_FALSE(missing.synchronizedChannels); REQUIRE(missing.actualGainDb.empty());
      auto shifted = static_cast<pipeline::NativeCafIdentity>(view); ++shifted.captureEndSample;
      REQUIRE_FALSE(cr::canonicalRetainedLineage(shifted, recorded,
        cr::RetainedLineage::Representation::complexFloat64).synchronizedChannels);
      cr::Sidecar source;
      source.identity = {1, 1, 1, 1, 1000, 0};
      source.identity.configHash = lineage.conditioningHash; source.identity.moduleHash = lineage.radarPlanHash;
      source.identity.rawIqHash = lineage.frontendPlanHash; source.identity.deviceHash = lineage.referenceGaugeHash;
      source.sourceHash = lineage.frontendPlanHash; source.rfHash = lineage.conditioningHash;
      source.captureEpoch = epoch; source.firstSample = origin; source.endSample = origin + width;
      source.tuningHz = frequency; source.gainCalibrationEpoch = recorded.epoch; source.sampleRateHz = rate * ratio;
      source.actualGainDb = recorded.perChannelGainDb; source.retainedLineage = lineage;
      // This checks the existing sealed sidecar envelope, not a fabricated
      // resident snapshot or backend identity admitted to numerical replay.
      std::vector<uint8_t> binding(resident_replay::headerBytes, 0);
      const auto encoded = cr::encodeSidecar(source, binding.data(), binding.size());
      const auto decoded = cr::decodeSidecar(encoded.data(), encoded.size(), binding.data(), binding.size());
      REQUIRE(cr::retainedLineageHash(*decoded.retainedLineage) == cr::retainedLineageHash(lineage));
      REQUIRE(cr::admitRetained(decoded, cr::RetainedLineage::Representation::complexFloat64,
        view.channelIds).coherent);
      REQUIRE_FALSE(cr::admitRetained(decoded, cr::RetainedLineage::Representation::complexFloat64,
        view.channelIds).spatial);
    });
    std::vector<iq::SignalBlock> input;
    if (ratio == 1) input.push_back({"retained", frequency, {std::move(read), origin, true, 1, 0}, definitions.front().frontendPlan});
    else { channelizer::IlluminatorChannelizerBank ingress(frequency, rate * ratio, channels, definitions);
      input = ingress.process(read, origin); }
    const auto output = bank.process(std::move(input), pipeline::LiveTemporalIdentity{
      1000, epoch, true, recorded.perChannelGainDb, 1, 1000, std::array<uint64_t, 2>{origin, origin + width}});
    REQUIRE(calls == 1); REQUIRE(output.size() == 1);
    std::filesystem::remove_all(directory);
  }
}

TEST_CASE("full-search coherent evidence uses real recording ingress without a tracker fork", "[coherent-selector][recording]")
{
  using namespace blah2;
  namespace cr = integration::coherent_replay;
  using Selector = integration::CoherentFamilySelector;
  constexpr uint32_t rate = 20000, samples = 2000, channels = 3;
  constexpr uint64_t frequency = 100000000, origin = 1000, epoch = 17;
  for (const uint32_t ratio : {1u, 2u}) for (bool selectedBeam : {false, true}) {
    CAPTURE(ratio, selectedBeam);
    char directory[] = "/tmp/vectorwarp-full-search-reader-XXXXXX"; REQUIRE(mkdtemp(directory));
    const auto path = std::filesystem::path(directory) / "capture.blah2iq";
    const uint64_t width = uint64_t(samples) * ratio;
    RecordingBlockMetadata metadata;
    metadata.receiverDetailsJson = "{\"identity\":\"full-search-reader-fixture\"}";
    metadata.perChannelGainDb = {10, 20, 30}; metadata.gainProvenance = "sample-aligned-readback";
    auto& context = metadata.context;
    context.referenceMode = "array_eigenbeam"; context.referenceChannels = context.surveillanceChannels = {0, 1, 2};
    context.coherent = true; context.configurationSha256 = std::string(64, 'a'); context.codeSha256 = std::string(64, 'b');
    std::vector<RecordingFrameLineage> lineage;
    for (uint32_t i = 0; i < 9; ++i) lineage.push_back({i + 1u, origin + i * width, width, 0, width});
    const auto acquisitionJson = acquisition::serialize(&metadata, "Kraken", channels, rate * ratio,
      frequency, epoch, origin, origin + 9 * width, true, lineage);
    { RecordingWriter writer(path, {channels, rate * ratio, frequency, 0, "blah2", acquisitionJson});
      for (uint32_t i = 0; i < 9; ++i) {
        const auto raw = signal("retained", frequency, rate * ratio, 1, channels, width, 8 * ratio, 30, 971 + (selectedBeam ? 0 : i));
        writer.append(raw.samples.channels);
      }
      writer.close(); }
    std::ifstream file(path, std::ios::binary); const std::string bytes(std::istreambuf_iterator<char>(file), {});
    Sha256 rawHash; rawHash.update(bytes.data(), bytes.size()); const auto sourceHash = rawHash.finishBytes();
    Sha256 rfHash; rfHash.update(acquisitionJson.data(), acquisitionJson.size()); const auto acquisitionHash = rfHash.finishBytes();
    ReplayOptions options; options.channels = channels; options.sampleRate = rate * ratio; options.frequency = frequency;
    options.expectedRecordingSha256 = acquisition::digest(bytes);
    RecordingReader recording(path, options); const auto& recorded = recording.provenance();
    REQUIRE(recorded.acquisitionIntegrityValid); REQUIRE(recorded.acquisitionHashTrusted);
    auto config = smallLaneConfig(); config.delayMax = 36; config.offlineReplay = true; config.arrayReference = true;
    config.stages.detection = config.stages.tracking = false;
    config.referenceChannels = context.referenceChannels; config.surveillanceChannels = context.surveillanceChannels;
    std::vector<iq::SignalDefinition> definitions{{"retained", frequency, ratio == 1 ? rate : 10000, rate, 16}};
    if (selectedBeam) {
      config.advanced.surveillanceFusionMode = "coherent_beam_bank";
      config.advanced.trackBeforeDetect = true; config.advanced.detectorIntegrationCpis = 8;
      config.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(2, 4, false);
      config.coherentFusion = CoherentBeamBank::Config{double(frequency), 12,
        {{{.2, 0, 0}}, {{-.1, .1732050808, 0}}, {{-.1, -.1732050808, 0}}}, 0, 0, {}, {}};
      config.manifoldIdentity.receiverLocation = {40, -75, 100}; config.manifoldIdentity.xAxisBearingDeg = 15;
      definitions.front().transmitterLocation = std::array<double, 3>{40, -74.9, 150};
    }
    definitions.front().frontendPlan = std::make_shared<const iq::FrontendPlan>(frequency, rate * ratio,
      channels, definitions.front(), ratio != 1, context.referenceChannels, context.surveillanceChannels);
    pipeline::RadarBank bank(rate * ratio, channels, definitions, config);
    std::unique_ptr<channelizer::IlluminatorChannelizerBank> channelizer;
    if (ratio != 1) channelizer = std::make_unique<channelizer::IlluminatorChannelizerBank>(frequency, rate * ratio, channels, definitions);
    Selector::Contract contract; contract.search = Selector::Search::fullDomain; contract.rates = {0, -1, 1};
    contract.sampleRateHz = rate; contract.cpiSamples = contract.hopSamples = samples;
    contract.generatorSha256 = std::string(64, 'c'); contract.fitSplitSha256 = std::string(64, 'd'); contract.jointSplitSha256 = std::string(64, 'e');
    auto& request = contract.experiment; request.channelIds = {0, 1, 2}; request.anchorChannelId = 0;
    request.spatialCoefficients = {{1, 0}, {0, 0}, {0, 0}};
    if (selectedBeam) {
      request.selectedBeamProjection = true; request.spatialCoefficients.clear(); request.declaredSpatialTrials = 12;
      request.temporal.beamCount = request.fallbackBeamCount = 12; request.fallbackBeamTolerance = 0;
      contract.rates = {0, 0, 0};
      auto invalid = request; invalid.migrationRates = {0, -1, 1};
      REQUIRE_THROWS(cr::ExperimentReader(invalid));
    }
    request.temporal.minimumCoherence = 0; request.temporal.maximumCpis = 8;
    request.temporal.delayMotionBins = request.temporal.dopplerMotionBins = 1;
    if (selectedBeam) { request.temporal.delayMotionBins = 2; request.temporal.dopplerMotionBins = 4; }
    request.temporal.refineDopplerPhase = true; request.temporal.cpiHopSeconds = .1;
    request.temporal.sourceDomain = {true, 6, 0};
    std::unique_ptr<cr::ExperimentReader> experiment;
    std::vector<cr::ExperimentReader::RateResult> results; uint32_t calls = 0; uint64_t first = 0, end = 0;
    bank.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
      ++calls; const auto retained = cr::canonicalRetainedLineage(view, recorded, cr::RetainedLineage::Representation::complexFloat64);
      REQUIRE(retained.synchronizedChannels); REQUIRE_FALSE(retained.phaseCalibrated);
      if (selectedBeam) {
        REQUIRE(view.selectedComplex); REQUIRE(view.beamIds.size() == view.fused->rows() * view.fused->cols());
        for (uint32_t row = 0; row < view.fused->rows(); ++row) for (uint32_t col = 0; col < view.fused->cols(); ++col)
          REQUIRE(std::norm(view.selectedComplex->data[row][col]) ==
            Catch::Approx(std::norm(view.fused->data[row][col])).epsilon(1e-12));
      } else REQUIRE_FALSE(view.selectedComplex);
      if (!experiment) {
        // The offline selector compares the exact bound producer identity.
        // Bind the canonical processed-rate and local-DFT origin observed at
        // ingress before hashing the request, just as ExperimentReader does.
        request.temporal.delaySampleRateHz = view.sampleRateHz;
        request.temporal.localDftPhaseOriginTwiceSamples =
          view.localDftPhaseOriginTwiceSamples;
        contract.planSha256 = request.upstreamPlanSha256 = integration::DirectPathCoherentExperiment::planSha256(retained.radarPlanHash);
        auto bound = request;
        if (!selectedBeam) bound.migrationRates.assign(contract.rates.begin(), contract.rates.end());
        experiment = std::make_unique<cr::ExperimentReader>(bound);
      }
      cr::Sidecar source; source.captureEpoch = source.gainCalibrationEpoch = epoch;
      source.firstSample = view.captureFirstSample; source.endSample = view.captureEndSample;
      source.sampleRateHz = rate * ratio; source.tuningHz = frequency; source.actualGainDb = recorded.perChannelGainDb;
      source.sourceHash = sourceHash; source.rfHash = acquisitionHash;
      source.identity.logicalFrame = source.identity.generation = source.identity.consumedSequence = calls;
      results = experiment->appendAll(view, source, recorded);
      if (calls == 2) first = retained.canonicalFirstSample;
      end = retained.canonicalEndSample;
    });
    for (uint32_t i = 0; i < 9; ++i) {
      IqBlock raw; REQUIRE(recording.read(raw)); std::vector<iq::SignalBlock> input;
      const uint64_t firstRaw = origin + i * width;
      if (channelizer) input = channelizer->process(raw, firstRaw);
      else input.push_back({"retained", frequency, {std::move(raw), firstRaw, true, 1, 0}, definitions.front().frontendPlan});
      const auto output = bank.process(std::move(input), pipeline::LiveTemporalIdentity{
        0, epoch, true, recorded.perChannelGainDb, i + 1u, 0, std::array<uint64_t, 2>{firstRaw, firstRaw + width}});
      REQUIRE(output.size() == 1);
      REQUIRE(output.front().detections->get_nDetections() == 0); REQUIRE(output.front().tracks->get_n() == 0);
    }
    REQUIRE(calls == 9); REQUIRE(results.size() == (selectedBeam ? 1u : 3u));
    contract.delay = results.front().result.banks.front().map->delay;
    contract.doppler = results.front().result.banks.front().map->doppler;
    contract.row = uint32_t(contract.doppler.size() / 2);
    contract.column = uint32_t(std::find_if(contract.delay.begin(), contract.delay.end(),
      [&](int delay) { return delay >= request.temporal.sourceDomain.minimumDelay; }) - contract.delay.begin());
    Selector selector(contract);
    const auto observation = selector.readout({&results[0].result, selectedBeam ? nullptr : &results[1].result,
        selectedBeam ? nullptr : &results[2].result},
      {epoch, first, end}, selector.contractSha256());
    REQUIRE(selector.motionTrials() == (selectedBeam ? 45u : 9u));
    REQUIRE(selector.declaredTrials() == selector.searchCells() * (selectedBeam ? 16740u : 837u));
    REQUIRE(selector.declaredNcTrials() == selector.searchCells() * (selectedBeam ? 1620u : 81u));
    for (size_t index = 0; index < observation.families.size(); ++index) {
      const auto& family = observation.families[index];
      if (selectedBeam && (index % 9) / 3 != 0) { REQUIRE_FALSE(family.available); continue; }
      if (!selectedBeam || index < 9) REQUIRE(family.available);
      if (!family.available) continue;
      REQUIRE(family.validCells > 0);
      REQUIRE(family.raw.lineage.depth == (2u << family.bankIndex));
      REQUIRE(family.raw.lineage.supportSequences().size() == family.raw.lineage.depth);
    }
    REQUIRE_THROWS(selector.evaluate(observation)); // No implicit calibration from frame flow.
    std::filesystem::remove_all(directory);
  }
}

TEST_CASE("B210 dedicated single-CAF coherent replay keeps canonical 2/4/8 evidence", "[coherent-b210]")
{
  using namespace blah2;
  namespace cr = integration::coherent_replay;
  using Experiment = integration::DirectPathCoherentExperiment;
  constexpr uint32_t rate = 20000, samples = 2000, channels = 2;
  constexpr uint64_t frequency = 100000000, origin = 1000, epoch = 29;
  char directory[] = "/tmp/vectorwarp-b210-coherent-XXXXXX"; REQUIRE(mkdtemp(directory));
  const auto path = std::filesystem::path(directory) / "capture.blah2iq";
  RecordingBlockMetadata metadata;
  metadata.receiverDetailsJson = "{\"device\":\"B210-fixture\"}";
  metadata.perChannelGainDb = {10.25, 20.5}; metadata.gainProvenance = "sample-aligned-readback";
  auto& context = metadata.context;
  context.referenceMode = "dedicated"; context.referenceChannels = {0}; context.surveillanceChannels = {1};
  context.configurationSha256 = std::string(64, 'a'); context.codeSha256 = std::string(64, 'b');
  std::vector<RecordingFrameLineage> lineage;
  for (uint32_t i = 0; i < 9; ++i) lineage.push_back({i + 1u, origin + uint64_t(i) * samples * 2,
    uint64_t(samples) * 2, 0, uint64_t(samples) * 2});
  const auto acquisitionJson = acquisition::serialize(&metadata, "Usrp", channels, rate * 2,
    frequency, epoch, origin, origin + 18 * samples, true, lineage);
  { RecordingWriter writer(path, {channels, rate * 2, frequency, 0, "blah2", acquisitionJson});
    for (uint32_t i = 0; i < 9; ++i) {
      const auto raw = signal("only", frequency, rate * 2, 1, channels, samples * 2, 16, 30, 971 + i);
      writer.append(raw.samples.channels);
    }
    writer.close(); }
  std::ifstream sourceFile(path, std::ios::binary);
  const std::string sourceBytes(std::istreambuf_iterator<char>(sourceFile), {});
  Sha256 sourceDigest; sourceDigest.update(sourceBytes.data(), sourceBytes.size());
  Sha256 acquisitionDigest; acquisitionDigest.update(acquisitionJson.data(), acquisitionJson.size());
  const auto sourceHash = sourceDigest.finishBytes(), rfHash = acquisitionDigest.finishBytes();
  ReplayOptions options; options.channels = channels; options.sampleRate = rate * 2; options.frequency = frequency;
  options.expectedRecordingSha256 = acquisition::digest(sourceBytes);
  RecordingReader recording(path, options); const auto& recorded = recording.provenance();
  REQUIRE(recorded.acquisitionIntegrityValid); REQUIRE(recorded.acquisitionHashTrusted);

  auto config = smallLaneConfig(); config.offlineReplay = true; config.accelerationMode = "cpu";
  config.arrayReference = false; config.referenceChannel = 0; config.surveillanceChannels = {1};
  config.stages.detection = true; config.stages.tracking = false;
  config.advanced.coherentIntegration.enabled = true;
  config.advanced.trackBeforeDetect = true;
  config.advanced.detectorIntegrationCpis = 8;
  config.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(1, 1);
  // The 40 kHz raw B210 capture is channelized to a 20 kHz canonical lane;
  // occupied bandwidth must leave this extraction's transition band explicit.
  std::vector<iq::SignalDefinition> definitions{{"only", frequency, rate / 2, rate, 16}};
  definitions.front().frontendPlan = std::make_shared<const iq::FrontendPlan>(frequency, rate * 2,
    channels, definitions.front(), true, context.referenceChannels, context.surveillanceChannels);
  pipeline::RadarBank bank(rate * 2, channels, definitions, config);
  channelizer::IlluminatorChannelizerBank ingress(frequency, rate * 2, channels, definitions);

  Experiment::Config request;
  request.channelIds = {1}; request.anchorChannelId = 0; request.spatialCoefficients = {{1, 0}};
  request.temporal.maximumCpis = 8; request.temporal.delayMotionBins = request.temporal.dopplerMotionBins = 1;
  request.temporal.minimumCoherence = 0; request.temporal.refineDopplerPhase = true;
  request.temporal.cpiHopSeconds = .1; request.temporal.sourceDomain = {true, 3, 0};
  std::unique_ptr<cr::ExperimentReader> reader, planReader, gainReader, intervalReader, wrongGaugeReader;
  std::unique_ptr<Experiment> direct;
  uint32_t calls = 0;
  bank.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
    ++calls;
    REQUIRE(view.channelIds == std::vector<uint32_t>{1});
    REQUIRE(view.referenceChannelIds == std::vector<uint32_t>{0});
    REQUIRE(view.pilotAnchorChannel == std::optional<uint32_t>{0});
    REQUIRE(view.directPathPilot);
    REQUIRE(view.maps.size() == 1); REQUIRE(view.selectedComplex);
    REQUIRE(view.selectedComplex->delay == view.maps.front()->delay);
    REQUIRE(view.selectedComplex->doppler == view.maps.front()->doppler);
    REQUIRE(view.selectedComplex->data == view.maps.front()->data);
    const auto retained = cr::canonicalRetainedLineage(view, recorded,
      cr::RetainedLineage::Representation::complexFloat64);
    REQUIRE(retained.synchronizedChannels); REQUIRE_FALSE(retained.spatialCalibrationEpoch);
    REQUIRE(retained.referenceGaugeChannelId == 0);
    if (!reader) {
      request.upstreamPlanSha256 = Experiment::planSha256(retained.radarPlanHash);
      reader = std::make_unique<cr::ExperimentReader>(request);
      auto directRequest = request;
      directRequest.temporal.delaySampleRateHz = view.sampleRateHz;
      directRequest.temporal.localDftPhaseOriginTwiceSamples =
        uint64_t(view.maps.front()->rows() - 1) * view.correlationSamples;
      direct = std::make_unique<Experiment>(directRequest, true);
      planReader = std::make_unique<cr::ExperimentReader>(request);
      gainReader = std::make_unique<cr::ExperimentReader>(request);
      intervalReader = std::make_unique<cr::ExperimentReader>(request);
      auto wrongGauge = request; wrongGauge.anchorChannelId = 1;
      wrongGaugeReader = std::make_unique<cr::ExperimentReader>(wrongGauge);
    }
    cr::Sidecar source; source.captureEpoch = source.gainCalibrationEpoch = epoch;
    source.firstSample = view.captureFirstSample; source.endSample = view.captureEndSample;
    source.sampleRateHz = rate * 2; source.tuningHz = frequency; source.actualGainDb = recorded.perChannelGainDb;
    source.sourceHash = sourceHash; source.rfHash = rfHash;
    source.identity.logicalFrame = source.identity.generation = source.identity.consumedSequence = calls;
    const auto results = reader->appendAll(view, source, recorded); REQUIRE(results.size() == 1);
    const auto& result = results.front();
    INFO("CPI " << calls << ": " << result.result.reason);
    REQUIRE(result.admission.coherent);
    REQUIRE_FALSE(result.admission.spatial);
    const auto refused = wrongGaugeReader->appendAll(view, source, recorded);
    REQUIRE(refused.size() == 1);
    REQUIRE_FALSE(refused.front().admission.coherent);
    REQUIRE(refused.front().admission.coherentUnavailable == "reference_gauge_channel_mismatched");
    auto fallback = *view.fused;
    for (auto& row : fallback.data) for (auto& value : row) value = {std::norm(value), 0};
    const Experiment::Frame frame{epoch, calls, retained.canonicalFirstSample, retained.canonicalEndSample,
      frequency, epoch, rate, true, true};
    std::optional<Experiment::Pilot> pilot;
    if (view.directPathPilot)
      pilot = Experiment::Pilot{frame, *view.pilotAnchorChannel, *view.directPathPilot,
        std::min(1., std::norm(*view.directPathPilot))};
    auto oracleMap = *view.maps.front();
    const std::vector<Map<std::complex<double>>*> oracleMaps{&oracleMap};
    const auto expected = direct->process(oracleMaps, {1}, frame, pilot, fallback);
    REQUIRE(result.fallback->data == fallback.data);
    for (size_t bankIndex = 0; bankIndex < result.result.banks.size(); ++bankIndex) {
      const auto& actual = result.result.banks[bankIndex]; const auto& oracle = expected.banks[bankIndex];
      REQUIRE(actual.ready == oracle.ready);
      REQUIRE(actual.ready == (calls >= (2u << bankIndex)));
      REQUIRE_FALSE(refused.front().result.banks[bankIndex].ready);
      const auto& actualFallback = result.result.noncoherent.banks[bankIndex + 1];
      const auto& oracleFallback = expected.noncoherent.banks[bankIndex + 1];
      const auto& refusedFallback = refused.front().result.noncoherent.banks[bankIndex + 1];
      REQUIRE(actualFallback.ready == oracleFallback.ready);
      REQUIRE(refusedFallback.ready == actualFallback.ready);
      REQUIRE(actualFallback.detectorPower == oracleFallback.detectorPower);
      REQUIRE(refusedFallback.detectorPower == actualFallback.detectorPower);
      if (actual.ready) {
        REQUIRE(actual.map); REQUIRE(oracle.map);
        REQUIRE(actual.valid == oracle.valid); REQUIRE(actual.map->data == oracle.map->data);
        REQUIRE(actual.firstSamples == oracle.firstSamples);
      }
    }
    if (calls == 1) {
      REQUIRE_NOTHROW(planReader->appendAll(view, source, recorded));
      REQUIRE_NOTHROW(gainReader->appendAll(view, source, recorded));
      REQUIRE_NOTHROW(intervalReader->appendAll(view, source, recorded));
    } else if (calls == 2) {
      auto changedPlan = view; changedPlan.resolvedProductPlan += ":changed";
      REQUIRE_THROWS(planReader->appendAll(changedPlan, source, recorded));
      auto changedGain = source; changedGain.actualGainDb.at(1) += 1;
      REQUIRE_THROWS(gainReader->appendAll(view, changedGain, recorded));
      auto changedInterval = source; ++changedInterval.endSample;
      REQUIRE_THROWS(intervalReader->appendAll(view, changedInterval, recorded));
    }
  });
  for (uint32_t i = 0; i < 9; ++i) {
    IqBlock raw; REQUIRE(recording.read(raw));
    const uint64_t first = origin + uint64_t(i) * samples * 2;
    const auto output = bank.process(ingress.process(raw, first), pipeline::LiveTemporalIdentity{
        0, epoch, true, recorded.perChannelGainDb, i + 1u, 0,
        std::array<uint64_t, 2>{first, first + uint64_t(samples) * 2}});
    REQUIRE(output.size() == 1);
    REQUIRE(output.front().detectorIntegration);
    // Produce metrics in the compiled canonical owner, then serialize them
    // from this consumer translation unit, including the first warmup CPI.
    // A mixed-header incremental build previously read the reason pointer at
    // a different struct offset and crashed before publishing its first frame.
    const auto json = detection::annotateIntegration("{}", output.front().detectorIntegration);
    REQUIRE(output.front().inputProcessing.pilotAnchorMs > 0);
    rapidjson::Document published; published.Parse(json.c_str());
    REQUIRE_FALSE(published.HasParseError());
    const auto& phase = published["detector_integration"]["coherent_qualification"];
    REQUIRE(phase["reason"].IsString());
    if (i == 0) REQUIRE(std::string(phase["reason"].GetString()) == "warmup");
    REQUIRE(phase["banks"].Size() == 3);
    for (const auto& temporal : phase["banks"].GetArray()) {
      REQUIRE(temporal["maximum_cut_to_threshold"].IsNumber());
      REQUIRE(temporal["published_detections"].IsUint64());
      REQUIRE(temporal["training_statistic"].IsString());
    }
  }
  REQUIRE(calls == 9);
  std::filesystem::remove_all(directory);
}

TEST_CASE("native CAF observer is absent on rejected input and fails closed on exception")
{
  using namespace blah2;
  const std::vector<channelizer::IlluminatorDefinition> definitions{
    {"only", 100000000, 10000, 20000, 16}};
  auto config = laneGpuConfig(); config.accelerationMode = "cpu";
  multi_illuminator::MultiIlluminatorRadar radar(40000, 2, definitions, config);
  unsigned calls = 0;
  radar.setNativeCafObserver([&](const multi_illuminator::NativeCafView&) {
    ++calls; throw std::runtime_error("observer write failed");
  });
  auto rejected = dedicated_signal(2000);
  std::fill(rejected.samples.channels[0].begin(), rejected.samples.channels[0].end(),
    std::complex<float>{});
  REQUIRE(radar.process({rejected}).empty()); REQUIRE(calls == 0);
  radar.reset();
  REQUIRE_THROWS_AS(radar.process({dedicated_signal(2000)}), std::runtime_error);
  REQUIRE(calls == 1);
  radar.reset();
  REQUIRE_THROWS_AS(radar.process({dedicated_signal(2000)}), std::logic_error);
  REQUIRE(calls == 1);
}

TEST_CASE("global lane status cannot hide heterogeneous fallback or executed stages")
{
  using namespace blah2::multi_illuminator;
  std::vector<RadarFrame> frames(2);
  for (size_t i = 0; i < frames.size(); ++i) {
    frames[i].illuminatorId = i ? "fallback-lane" : "gpu-lane";
    frames[i].acceleration.requested = "auto";
    frames[i].acceleration.active = "vulkan";
    frames[i].acceleration.state = "ready";
    frames[i].clutterAcceleration = frames[i].acceleration;
    frames[i].firstInputSample = 1000;
    frames[i].endInputSample = 1998;
    frames[i].inputSamplesPerOutput = 2;
  }
  REQUIRE(aggregate_status(frames).ambiguity.state == "ready");
  frames[0].ambiguityGpuExecuted = frames[0].clutterGpuExecuted = true;
  frames[0].ambiguityCpuExecuted = frames[0].clutterCpuExecuted = false;
  frames[1].acceleration.active = "cpu"; frames[1].acceleration.state = "fallback";
  frames[1].acceleration.reason = "qualification unavailable";
  frames[1].clutterAcceleration = frames[1].acceleration;
  frames[1].ambiguityCpuExecuted = frames[1].clutterCpuExecuted = true;
  const auto summary = aggregate_status(frames);
  REQUIRE(summary.ambiguity.active == "mixed");
  REQUIRE(summary.ambiguity.state == "fallback");
  REQUIRE(summary.ambiguity.reason.find("fallback-lane: qualification unavailable") != std::string::npos);
  REQUIRE(summary.clutter.state == "fallback");
  REQUIRE(summary.ambiguityGpuExecuted); REQUIRE(summary.ambiguityCpuExecuted);
  REQUIRE(summary.clutterGpuExecuted); REQUIRE(summary.clutterCpuExecuted);
  REQUIRE(summary.ambiguity.members.size() == 2);
  REQUIRE(summary.ambiguity.members[0].backend == "vulkan");
  REQUIRE(summary.ambiguity.members[0].gpuExecuted);
  REQUIRE_FALSE(summary.ambiguity.members[0].cpuExecuted);
  REQUIRE(summary.ambiguity.members[0].firstInputSample == 1000);
  REQUIRE(summary.ambiguity.members[0].endInputSample == 2000);
  REQUIRE(summary.ambiguity.members[1].backend == "cpu");
  REQUIRE(summary.ambiguity.members[1].cpuExecuted);
  REQUIRE_FALSE(summary.ambiguity.members[1].gpuExecuted);
  Timing timing(0); timing.set_acceleration(summary.ambiguity,
    summary.ambiguityGpuExecuted, summary.ambiguityCpuExecuted);
  timing.set_wideband_acceleration(summary.ambiguity, true, false);
  timing.set_multi_lane_health({{"gpu-lane", 100000000, 4, 1, true, false,
    1000, 1999, "clutter_reference_rejected"}});
  rapidjson::Document document; document.Parse(timing.to_json().c_str());
  REQUIRE(document["acceleration"]["gpuExecuted"].GetBool());
  REQUIRE(document["acceleration"]["cpuExecuted"].GetBool());
  REQUIRE(document["widebandAcceleration"]["gpuExecuted"].GetBool());
  REQUIRE_FALSE(document["widebandAcceleration"]["cpuExecuted"].GetBool());
  REQUIRE(document["multiIlluminatorLaneHealth"].Size() == 1);
  REQUIRE(document["multiIlluminatorLaneHealth"][0]["rejectedCpis"].GetUint64() == 1);
  PipelineState pipeline;
  pipeline.startup_fallback("Optional GPU channelizer unavailable");
  const auto wideband = pipeline.acceleration_status("gpu", false, true);
  REQUIRE(wideband.requested == "gpu"); REQUIRE(wideband.active == "cpu");
  REQUIRE(wideband.state == "fallback"); REQUIRE_FALSE(wideband.reason.empty());
}

TEST_CASE("ATSC pilot float ingestion matches split double ingestion without staging copies")
{
  using namespace blah2;
  constexpr uint32_t rate = 6144000, samples = 61440;
  channelizer::IlluminatorDefinition definition;
  definition.id = "atsc"; definition.frequencyHz = 518000000;
  definition.occupiedBandwidthHz = 6000000; definition.outputRateHz = rate;
  definition.standard = "ATSC-1.0"; definition.atscReferenceMode = "pilot_aided";
  auto config = laneGpuConfig(); config.accelerationMode = "cpu";
  config.offlineReplay = true;
  config.cpiSeconds = .01; config.borrowedClutter = true;
  multi_illuminator::MultiIlluminatorRadar direct(rate, 2, {definition}, config),
    split(rate, 2, {definition}, config), leased(rate, 2, {definition}, config);
  direct.prepareStartup(); split.prepareStartup(); leased.prepareStartup();
  auto input = signal("atsc", definition.frequencyHz, rate, 1, 2,
    samples, 8, 30, 71);
  const double pilotHz = -4.5e6 * 684.0 / 286.0 / 4 + 150;
  for (uint32_t i = 0; i < samples; ++i) {
    const auto pilot = std::complex<float>(std::polar(.35, 2 * pi * pilotHz * i / rate));
    input.samples.channels[0][i] += pilot;
    input.samples.channels[1][i] += pilot;
  }
  conditioning::AtscPilotProjector::Config projectionConfig;
  projectionConfig.sampleRateHz = rate;
  conditioning::AtscPilotProjector legacyProjection(projectionConfig), contiguousProjection(projectionConfig);
  const std::deque<std::complex<double>> legacyInput(input.samples.channels[0].begin(),
    input.samples.channels[0].end());
  const std::vector<std::complex<double>> contiguousInput(legacyInput.begin(), legacyInput.end());
  std::deque<std::complex<double>> legacyProjected;
  std::vector<std::complex<double>> contiguousProjected;
  bool exactProjectionApplied = false;
  for (unsigned frame = 0; frame < 4; ++frame) {
    const auto legacy = legacyProjection.process(legacyInput, legacyProjected, 150, true);
    const auto contiguous = contiguousProjection.process(
      IqSampleView(contiguousInput.data(), contiguousInput.size()), contiguousProjected, 150, true);
    REQUIRE(contiguous.applied == legacy.applied);
    REQUIRE(contiguous.reason == legacy.reason);
    REQUIRE(contiguous.cfoHz == legacy.cfoHz);
    REQUIRE(contiguous.heldoutSuppressionDb == legacy.heldoutSuppressionDb);
    REQUIRE(contiguous.removedPowerFraction == legacy.removedPowerFraction);
    REQUIRE(contiguousProjected.size() == legacyProjected.size());
    REQUIRE(std::equal(contiguousProjected.begin(), contiguousProjected.end(), legacyProjected.begin()));
    exactProjectionApplied |= contiguous.applied;
  }
  REQUIRE(exactProjectionApplied);
  bool applied = false;
  for (uint64_t frame = 0; frame < 4; ++frame) {
    input.samples.firstInputSample = frame * samples;
    const auto actual = direct.process({input});
    auto borrowedInput=input;borrowSignal(borrowedInput);
    const auto borrowedFrames=leased.process({std::move(borrowedInput)});
    REQUIRE(borrowedFrames.size()==1);
    compareLaneMaps(borrowedFrames.front(),actual.front());
    REQUIRE(borrowedFrames.front().map->data==actual.front().map->data);
    REQUIRE(borrowedFrames.front().atscPilot->observedSamples==
      actual.front().atscPilot->observedSamples);
    REQUIRE(borrowedFrames.front().atscPilot->firstInputSample==
      actual.front().atscPilot->firstInputSample);
    REQUIRE(borrowedFrames.front().atscPilot->endInputSample==
      actual.front().atscPilot->endInputSample);
    REQUIRE(borrowedFrames.front().atscPilotProjection->applied==
      actual.front().atscPilotProjection->applied);
    REQUIRE(borrowedFrames.front().detections->to_json_km(1,rate)==
      actual.front().detections->to_json_km(1,rate));
    REQUIRE(borrowedFrames.front().tracks->to_json(1)==actual.front().tracks->to_json(1));
    auto first = input, second = input;
    for (auto& channel : first.samples.channels) channel.resize(samples / 2);
    for (auto& channel : second.samples.channels)
      channel.erase(channel.begin(), channel.begin() + samples / 2);
    second.samples.firstInputSample += samples / 2;
    REQUIRE(split.process({first}).empty());
    const auto expected = split.process({second});
    REQUIRE(actual.size() == 1); REQUIRE(expected.size() == 1);
    compareLaneMaps(actual.front(), expected.front());
    REQUIRE(actual.front().map->data == expected.front().map->data);
    const auto& a = actual.front(); const auto& b = expected.front();
    REQUIRE(a.firstInputSample == b.firstInputSample);
    REQUIRE(a.endInputSample == b.endInputSample);
    REQUIRE(a.atscReferenceEffective == b.atscReferenceEffective);
    REQUIRE(a.atscReferenceReason == b.atscReferenceReason);
    REQUIRE(a.atscPilot->observedSamples == b.atscPilot->observedSamples);
    REQUIRE(a.atscPilot->firstInputSample == b.atscPilot->firstInputSample);
    REQUIRE(a.atscPilot->endInputSample == b.atscPilot->endInputSample);
    REQUIRE(a.atscPilotProjection->applied == b.atscPilotProjection->applied);
    applied |= a.atscPilotProjection->applied;
    REQUIRE(a.inputProcessing.path == "native_float_borrowed");
    REQUIRE(a.inputProcessing.widenedSamples == 0);
    REQUIRE(a.inputProcessing.copiedSamples == 0);
    REQUIRE(b.inputProcessing.path == "partial_contiguous_double");
    REQUIRE(b.inputProcessing.widenedSamples == 2 * samples);
    REQUIRE(b.inputProcessing.copiedSamples == 0);
    REQUIRE(b.inputProcessing.contiguousSamples == 2 * samples);
    REQUIRE(b.inputProcessing.dequeMaterializations == 0);
    REQUIRE(b.inputProcessing.materializedSamples == 0);
    REQUIRE(std::isfinite(a.inputProcessing.pilotQualityMs));
    REQUIRE(std::isfinite(a.inputProcessing.pilotProjectionMs));
    REQUIRE(a.inputProcessing.referenceClutter.available);
    REQUIRE(a.inputProcessing.referenceClutter.referenceMs > 0);
    REQUIRE(a.inputProcessing.referenceClutter.clutterMs > 0);
    REQUIRE(a.detections->to_json_km(1, rate) == b.detections->to_json_km(1, rate));
    REQUIRE(a.tracks->to_json(1) == b.tracks->to_json(1));
  }
  REQUIRE(applied);
}

TEST_CASE("interactive offline file replay enables full-GPU resident canonical pipeline and presentation heatmaps")
{
  using namespace blah2::pipeline;
  RadarConfig config = smallLaneConfig();
  config.accelerationMode = "gpu-resident";
  config.stages.clutter = config.stages.detection = config.stages.tracking = true;
  config.advanced.detectorIntegrationCpis = 8;
  config.advanced.coherentIntegration.enabled = true;
  config.advanced.coherentIntegration.policy = blah2::detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;
  config.residentProductTemplate.emplace();
  config.liveCanonicalResidentEligible = true;

  // Live run uses full-GPU canonical pipeline and publishes presentation heatmaps
  // when coherent integration is disabled or explicitly fixedHypothesisPublicationV1.
  config.offlineReplay = false;
  config.fixedPublicationSourceEpoch.reset();
  REQUIRE_NOTHROW(validateResidentCanonicalCoherentPolicy(config));
  REQUIRE(usesFullResidentCanonicalPipeline(config));
  REQUIRE_FALSE(config.fixedPublicationSourceEpoch.has_value());
  REQUIRE_NOTHROW(blah2::detection::validateCoherentResearchAdmission(
    config.advanced.coherentIntegration, false, usesFullResidentCanonicalPipeline(config)));

  auto powerOnly = config;
  powerOnly.advanced.coherentIntegration.enabled = false;
  REQUIRE_NOTHROW(validateResidentCanonicalCoherentPolicy(powerOnly));
  REQUIRE(usesFullResidentCanonicalPipeline(powerOnly));

  // Normal interactive UI file replay (offlineReplay=true, no fixedPublicationSourceEpoch)
  // uses the same full-GPU canonical pipeline (including ATSC pilot/remod compatibility)
  // and keeps publishPresentationMap enabled.
  config.offlineReplay = true;
  REQUIRE_NOTHROW(validateResidentCanonicalCoherentPolicy(config));
  REQUIRE(usesFullResidentCanonicalPipeline(config));
  REQUIRE_FALSE(config.fixedPublicationSourceEpoch.has_value());

  // Requesting causalContinuationV2 on explicit gpu-resident canonical shape must NOT
  // silently substitute fixedHypothesisPublicationV1; it fails closed explicitly.
  auto mismatched = config;
  mismatched.advanced.coherentIntegration.policy = blah2::detection::CoherentResearchPolicy::causalContinuationV2;
  for (bool replay : {false, true}) {
    mismatched.offlineReplay = replay;
    REQUIRE_FALSE(usesFullResidentCanonicalPipeline(mismatched));
    REQUIRE_THROWS_AS(validateResidentCanonicalCoherentPolicy(mismatched), std::invalid_argument);
  }
  auto autoCausal = mismatched;
  autoCausal.accelerationMode = "auto";
  autoCausal.offlineReplay = false;
  REQUIRE_NOTHROW(validateResidentCanonicalCoherentPolicy(autoCausal));
  REQUIRE_FALSE(usesFullResidentCanonicalPipeline(autoCausal));

  // auto + noise_whitened_beam_bank admits both:
  // - fixedHypothesisPublicationV1 on full-GPU canonical (stages=510), and
  // - causalContinuationV2 on resident whitened GPU frontend + canonical host products.
  // Explicit gpu-resident or bearing+causalContinuationV2 must still fail closed.
  auto autoWhitenedCausal = autoCausal;
  autoWhitenedCausal.advanced.surveillanceFusionMode = "noise_whitened_beam_bank";
  REQUIRE(residentCausalHybridEligible(autoWhitenedCausal));
  REQUIRE_NOTHROW(validateResidentCanonicalCoherentPolicy(autoWhitenedCausal));
  REQUIRE_FALSE(usesFullResidentCanonicalPipeline(autoWhitenedCausal));
  auto gpuResidentWhitenedCausal = autoWhitenedCausal;
  gpuResidentWhitenedCausal.accelerationMode = "gpu-resident";
  REQUIRE_FALSE(residentCausalHybridEligible(gpuResidentWhitenedCausal));
  REQUIRE_THROWS_AS(validateResidentCanonicalCoherentPolicy(gpuResidentWhitenedCausal), std::invalid_argument);
  auto autoWhitenedBearingCausal = autoWhitenedCausal;
  autoWhitenedBearingCausal.advanced.bearing = true;
  REQUIRE_FALSE(residentCausalHybridEligible(autoWhitenedBearingCausal));
  auto autoWhitenedFixed = config;
  autoWhitenedFixed.accelerationMode = "auto";
  autoWhitenedFixed.offlineReplay = false;
  autoWhitenedFixed.advanced.surveillanceFusionMode = "noise_whitened_beam_bank";
  REQUIRE_NOTHROW(validateResidentCanonicalCoherentPolicy(autoWhitenedFixed));
  REQUIRE(usesFullResidentCanonicalPipeline(autoWhitenedFixed));
  {
    Ambiguity shape(0, 4, -8, 8, 20000, 10000);
    RadarConfig liveFixed = autoWhitenedFixed;
    liveFixed.advanced.trackBeforeDetect = true;
    liveFixed.advanced.trackerEnabled = true;
    liveFixed.advanced.trackerGpuCapacityConfigured = true;
    liveFixed.trackerM = 3;
    liveFixed.trackerN = 17;
    liveFixed.trackerDelete = 7;
    const auto plan = resolveRadarPlan(liveFixed, shape, 20000, 100000000, 10000, true);
    REQUIRE_NOTHROW(ProductStages(plan, true));
    REQUIRE_THROWS_AS(ProductStages(plan, false), std::invalid_argument);
  }

  // Pre-template resolveRadarPlan() (called by blah2.cpp before residentProductTemplate is built)
  // must accept live gpu-resident fixedHypothesisPublicationV1 when trackerGpuCapacityConfigured is set,
  // and reject it when trackerGpuCapacityConfigured is false or depth != 8.
  {
    Ambiguity shape(0, 4, -8, 8, 20000, 10000);
    RadarConfig preTemplate = config;
    preTemplate.offlineReplay = false;
    preTemplate.residentProductTemplate.reset();
    preTemplate.advanced.trackBeforeDetect = true;
    preTemplate.advanced.trackerEnabled = true;
    preTemplate.advanced.trackerGpuCapacityConfigured = true;
    preTemplate.trackerM = 3;
    preTemplate.trackerN = 17;
    preTemplate.trackerDelete = 7;
    REQUIRE(canUseFullResidentCanonicalPipeline(preTemplate));
    REQUIRE_NOTHROW(resolveRadarPlan(preTemplate, shape, 20000, 100000000, 10000, false));

    auto noCap = preTemplate;
    noCap.advanced.trackerGpuCapacityConfigured = false;
    REQUIRE_FALSE(canUseFullResidentCanonicalPipeline(noCap));
    REQUIRE_THROWS_AS(resolveRadarPlan(noCap, shape, 20000, 100000000, 10000, false), std::invalid_argument);

    auto depth4 = preTemplate;
    depth4.advanced.detectorIntegrationCpis = 4;
    REQUIRE_FALSE(canUseFullResidentCanonicalPipeline(depth4));
    REQUIRE_THROWS_AS(resolveRadarPlan(depth4, shape, 20000, 100000000, 10000, false), std::invalid_argument);
  }

  // Non-canonical live gpu-resident (e.g., 4-CPI) cannot admit fixedHypothesisPublicationV1.
  auto nonCanonicalLiveFixed = config;
  nonCanonicalLiveFixed.offlineReplay = false;
  nonCanonicalLiveFixed.advanced.detectorIntegrationCpis = 4;
  REQUIRE_FALSE(usesFullResidentCanonicalPipeline(nonCanonicalLiveFixed));
  REQUIRE_THROWS_AS(blah2::detection::validateCoherentResearchAdmission(
    nonCanonicalLiveFixed.advanced.coherentIntegration, false,
    usesFullResidentCanonicalPipeline(nonCanonicalLiveFixed)), std::invalid_argument);

  // Strict offline qualification / observer runs stay excluded from live/UI canonical mode.
  auto qual = config;
  qual.liveCanonicalResidentEligible = false;
  REQUIRE_FALSE(usesFullResidentCanonicalPipeline(qual));

  auto observer = config;
  observer.advanced.coherentIntegration.requireGpuReduction = true;
  REQUIRE_FALSE(usesFullResidentCanonicalPipeline(observer));

  // Strict offline fixed-publication research runs use full-GPU canonical mode
  // with fixedPublicationSourceEpoch set (which keeps publishPresentationMap=false / final_products_only).
  auto fixed = config;
  fixed.fixedPublicationSourceEpoch = 0;
  fixed.advanced.coherentIntegration.policy = blah2::detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;
  REQUIRE(usesFullResidentCanonicalPipeline(fixed));
  REQUIRE(fixed.fixedPublicationSourceEpoch.has_value());
}

TEST_CASE("coherent integration telemetry surfaces requested/executed policy and CPU causal capacity exhaustion")
{
  using namespace blah2::detection;
  IntegrationMetrics metrics;
  metrics.cpis = 8;
  metrics.ready = true;
  metrics.window.epoch = 11;
  metrics.window.newestSequence = 42;
  metrics.window.depth = 8;
  metrics.window.sequences = {35, 36, 37, 38, 39, 40, 41, 42};
  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->policy = CoherentResearchPolicy::causalContinuationV2;
  metrics.coherent->causalReady = false;
  metrics.coherent->reason = "causal_work_capacity_exceeded";
  metrics.coherent->causalWorkBound = CoherentIntegrationMetrics::causalProjectionWorkCapacity + 1;
  metrics.coherent->causalCapacityExhausted = true;
  metrics.coherent->causalWorkCapacityExceededFrames = 169;
  metrics.coherent->causalPriorWorkCapacityExceededFrames = 5;

  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
  writeIntegration(writer, metrics);
  rapidjson::Document doc;
  doc.Parse(buf.GetString());
  REQUIRE_FALSE(doc.HasParseError());
  const auto& cq = doc["coherent_qualification"];
  CHECK(std::string(cq["research_policy"].GetString()) == "coherent_causal_measured_prior_hybrid_research_v2");
  CHECK(std::string(cq["requested_policy"].GetString()) == "coherent_causal_measured_prior_hybrid_research_v2");
  CHECK(std::string(cq["executed_policy"].GetString()) == "coherent_causal_measured_prior_hybrid_research_v2");
  CHECK(cq["capacity_exhausted"].GetBool() == true);
  const auto& cc = cq["causal_continuation"];
  CHECK(cc["work_capacity"].GetUint64() == (UINT64_C(1) << 23));
  CHECK(cc["work_bound"].GetUint64() == (UINT64_C(1) << 23) + 1);
  CHECK(cc["work_capacity_exceeded_frames"].GetUint64() == 169);
  CHECK(cc["prior_work_capacity_exceeded_frames"].GetUint64() == 5);

  // Verify non-exhausted frame reports capacity_exhausted=false while keeping policy fields aligned.
  metrics.coherent->causalReady = true;
  metrics.coherent->reason = "ready";
  metrics.coherent->causalCapacityExhausted = false;
  metrics.coherent->causalWorkBound = 1024;
  rapidjson::StringBuffer buf2;
  rapidjson::Writer<rapidjson::StringBuffer> writer2(buf2);
  writeIntegration(writer2, metrics);
  rapidjson::Document doc2;
  doc2.Parse(buf2.GetString());
  REQUIRE_FALSE(doc2.HasParseError());
  CHECK(doc2["coherent_qualification"]["capacity_exhausted"].GetBool() == false);
  CHECK(std::string(doc2["coherent_qualification"]["requested_policy"].GetString()) ==
        std::string(doc2["coherent_qualification"]["executed_policy"].GetString()));
}

TEST_CASE("stale phase_coherent_policy and beam_tolerance cause no side effects when inactive")
{
  using namespace blah2;
  pipeline::AdvancedFeatureConfig features;
  features.coherentIntegration.enabled = false;
  features.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  features.coherentIntegration.dyadicExpiryObservation = false;
  features.trackBeforeDetect = false;
  features.trackerEnabled = false;
  features.trackerBeamToleranceConfigured = true;
  REQUIRE_FALSE(pipeline::requiresResidentProducts(features));

  features.trackerEnabled = true;
  REQUIRE(pipeline::requiresResidentProducts(features));
  features.trackerEnabled = false;

  resident::Config frontend;
  frontend.detector.enabled = true;
  frontend.tracker.enabled = false;
  frontend.fusion.mode = resident::FusionMode::noiseWhitenedRegularPolygon;
  frontend.fusion.beams = 12;
  pipeline::RadarConfig config = smallLaneConfig();
  config.accelerationMode = "auto";
  config.stages.clutter = config.stages.detection = true;
  config.stages.tracking = false;
  config.arrayReference = false;
  config.referenceChannel = 0;
  config.surveillanceChannels = {1};
  config.advanced = features;
  // Construction with stale causal policy and stale beam tolerance while TBD/phase_coherent/tracker are disabled
  // must stay on CPU/auto without promoting gpu-resident or disabling resident detection.
  constexpr uint32_t rate = 20000;
  blah2::iq::SignalDefinition def{"only", 100000000, rate / 2, rate, 16};
  def.frontendPlan = std::make_shared<const blah2::iq::FrontendPlan>(
    def.frequencyHz, 2 * rate, 2, def, true,
    std::vector<uint32_t>{0}, std::vector<uint32_t>{1});
  REQUIRE_NOTHROW(blah2::pipeline::RadarBank(2 * rate, 2, {def}, config));
}

TEST_CASE("ordinary replay and live SDR share resident product route admission symmetrically")
{
  using namespace blah2;
  constexpr uint32_t rate = 20000;
  blah2::iq::SignalDefinition def{"only", 100000000, rate / 2, rate, 16};
  def.frontendPlan = std::make_shared<const blah2::iq::FrontendPlan>(
    def.frequencyHz, 2 * rate, 2, def, true,
    std::vector<uint32_t>{0}, std::vector<uint32_t>{1});

  // Explicit gpu-resident single-CPI preset with residentProductTemplate present:
  // both live (offlineReplay=false) and ordinary replay (offlineReplay=true)
  // must resolve residentProductRoute=true symmetrically (proven via
  // validateDopplerRidgeAdmission(residentProductRoute && !fullResidentCanonical)).
  for (const bool offline : {false, true}) {
    CAPTURE(offline);
    auto cfg = smallLaneConfig();
    cfg.offlineReplay = offline;
    cfg.accelerationMode = "gpu-resident";
    cfg.stages.clutter = cfg.stages.detection = true;
    cfg.stages.tracking = false;
    cfg.residentProductTemplate.emplace();
    cfg.trackerDopplerRidge.enabled = true;
    REQUIRE_THROWS_AS(
      pipeline::RadarBank(2 * rate, 2, {def}, cfg),
      std::invalid_argument);
  }

  // Without residentProductTemplate (e.g. save.map or qualification), both live
  // and ordinary replay must resolve residentProductRoute=false symmetrically
  // without spuriously throwing the coherent residentRequired error.
  for (const bool offline : {false, true}) {
    CAPTURE(offline);
    auto cfg = smallLaneConfig();
    cfg.offlineReplay = offline;
    cfg.accelerationMode = "gpu-resident";
    cfg.stages.clutter = cfg.stages.detection = true;
    cfg.stages.tracking = false;
    cfg.residentProductTemplate.reset();
    cfg.trackerDopplerRidge.enabled = false;
    // Both must pass route admission (may only fail later if no physical GPU exists,
    // never with the coherent residentRequired invalid_argument).
    try {
      pipeline::RadarBank bank(2 * rate, 2, {def}, cfg);
    } catch (const std::invalid_argument& e) {
      FAIL("Unexpected route admission rejection: " << e.what());
    } catch (const std::runtime_error&) {
      // Expected on CPU-only hosts where no physical resident Vulkan device exists.
    }
  }
}

TEST_CASE("same-IQ SDR feed and ordinary replay match on physical GPU-resident single-CPI route",
    "[.physical][live-replay-resident-parity]")
{
  using namespace blah2;
  const char* device = std::getenv("VECTORWARP_TEST_RESIDENT_DEVICE");
  REQUIRE(device);
  REQUIRE(std::string(device).size() > 0);
  constexpr uint32_t rate = 20000, captureRate = 40000, samples = 2000;
  blah2::iq::SignalDefinition def{"rf27-parity", 100000000, rate / 2, rate, 16};
  def.frontendPlan = std::make_shared<const blah2::iq::FrontendPlan>(
    def.frequencyHz, captureRate, 2, def, true,
    std::vector<uint32_t>{0}, std::vector<uint32_t>{1});

  auto runRoute = [&](bool offline) {
    auto cfg = smallLaneConfig();
    cfg.offlineReplay = offline;
    cfg.accelerationMode = "gpu-resident";
    cfg.accelerationDevice = device;
    cfg.stages.clutter = cfg.stages.detection = true;
    cfg.stages.tracking = false;
    cfg.residentProductTemplate.emplace();

    pipeline::RadarBank bank(captureRate, 2, {def}, cfg);
    bank.prepareStartup();
    channelizer::IlluminatorChannelizerBank ingress(def.frequencyHz, captureRate, 2, {def});

    std::vector<std::vector<std::complex<float>>> ch(2, std::vector<std::complex<float>>(samples * 2));
    uint32_t state = 0x12345678u;
    for (uint32_t i = 0; i < samples * 2; ++i) {
      state = 1664525u * state + 1013904223u;
      const float r = float(int32_t(state)) / 2147483648.0f;
      state = 1664525u * state + 1013904223u;
      const float im = float(int32_t(state)) / 2147483648.0f;
      ch[0][i] = {r, im};
      ch[1][i] = ch[0][i] * 0.25f + (i >= 8 ? ch[0][i - 8] * 0.08f : std::complex<float>{});
    }
    struct Output {
      std::string plan, active, reason, detJson, trackJson;
      bool gpuExecuted = false, trackerOnHost = true;
      uint64_t firstSample = 0, endSample = 0;
    };
    std::vector<Output> outs;
    for (uint64_t cpi = 0; cpi < 2; ++cpi) {
      const uint64_t first = 191854599696ULL + cpi * (samples * 2);
      auto blocks = ingress.process(ch, first);
      REQUIRE(blocks.size() == 1);
      const uint64_t ts = 1000000ULL + cpi * 100ULL;
      const auto res = bank.process(std::move(blocks), pipeline::LiveTemporalIdentity{ts, 0, true, {}});
      REQUIRE(res.size() == 1);
      const auto& r = res.front();
      REQUIRE(r.residentProducts.has_value());
      Output o;
      o.plan = r.resolvedProductPlan;
      o.active = r.acceleration.active;
      o.reason = r.acceleration.reason;
      o.gpuExecuted = r.ambiguityGpuExecuted && r.clutterGpuExecuted;
      o.trackerOnHost = r.residentProducts->trackerOnHost;
      o.detJson = r.residentProducts->detections;
      o.trackJson = r.residentProducts->tracks;
      o.firstSample = r.firstInputSample;
      o.endSample = r.endInputSample;
      outs.push_back(std::move(o));
    }
    return outs;
  };

  const auto liveOuts = runRoute(false);
  const auto replayOuts = runRoute(true);
  REQUIRE(liveOuts.size() == replayOuts.size());
  for (size_t i = 0; i < liveOuts.size(); ++i) {
    CAPTURE(i);
    REQUIRE(replayOuts[i].plan == liveOuts[i].plan);
    REQUIRE(liveOuts[i].active == "vulkan-resident");
    REQUIRE(replayOuts[i].active == liveOuts[i].active);
    REQUIRE(replayOuts[i].reason == liveOuts[i].reason);
    REQUIRE(liveOuts[i].gpuExecuted);
    REQUIRE(replayOuts[i].gpuExecuted);
    REQUIRE_FALSE(liveOuts[i].trackerOnHost);
    REQUIRE(replayOuts[i].trackerOnHost == liveOuts[i].trackerOnHost);
    REQUIRE(replayOuts[i].detJson == liveOuts[i].detJson);
    REQUIRE(replayOuts[i].trackJson == liveOuts[i].trackJson);
    REQUIRE(replayOuts[i].firstSample == liveOuts[i].firstSample);
    REQUIRE(replayOuts[i].endSample == liveOuts[i].endSample);
  }
}

namespace {
struct CaptureFifoCpiRecord {
  std::string plan, active, reason, widebandDevice;
  std::string detJson, trackJson;
  bool hasResidentProducts = false, trackerOnHost = true;
  bool widebandGpuExecuted = false, clutterGpuExecuted = false, ambiguityGpuExecuted = false;
  uint64_t firstSample = 0, endSample = 0;
  std::size_t hostDetectionCount = 0, hostTrackCount = 0;
  double mapEnergy = 0.0;
};

struct CaptureFifoRouteSummary {
  std::vector<CaptureFifoCpiRecord> cpis;
  uint64_t totalSamplesPushed = 0;
  uint64_t trailingSamples = 0;
  uint64_t droppedSamples = 0;
  std::string replayState;
};

CaptureFifoRouteSummary runCaptureFifoParityRoute(
    bool offlineReplay, const std::string& accelMode,
    const std::string& accelDevice, bool useWidebandGpu) {
  using namespace blah2;
  constexpr uint32_t laneRate = 20000, captureRate = 40000;
  constexpr uint32_t cpiSamples = 4000; // 100 ms per CPI at 40 kHz
  constexpr uint32_t numCpis = 3;
  constexpr uint32_t trailingTail = 137;
  constexpr uint32_t totalSamples = numCpis * cpiSamples + trailingTail;
  constexpr uint32_t chunkSize = 512;
  constexpr uint64_t sourceFirstSample = 191854599696ULL;
  constexpr uint64_t freqHz = 100000000ULL;

  // Deterministic wideband 2-channel IQ stream shared identically across feeds.
  std::vector<std::vector<std::complex<float>>> sourceIq(
    2, std::vector<std::complex<float>>(totalSamples));
  uint32_t rng = 0x12345678u;
  for (uint32_t i = 0; i < totalSamples; ++i) {
    rng = 1664525u * rng + 1013904223u;
    const float r = float(int32_t(rng)) / 2147483648.0f;
    rng = 1664525u * rng + 1013904223u;
    const float im = float(int32_t(rng)) / 2147483648.0f;
    sourceIq[0][i] = {r, im};
    sourceIq[1][i] = sourceIq[0][i] * 0.25f +
      (i >= 16 ? sourceIq[0][i - 16] * 0.08f : std::complex<float>{});
  }

  iq::SignalDefinition def{"rf27-fifo-parity", freqHz, laneRate / 2, laneRate, 16};
  def.frontendPlan = std::make_shared<const iq::FrontendPlan>(
    def.frequencyHz, captureRate, 2, def, true,
    std::vector<uint32_t>{0}, std::vector<uint32_t>{1});

  auto cfg = smallLaneConfig();
  cfg.offlineReplay = offlineReplay;
  cfg.accelerationMode = accelMode;
  cfg.accelerationDevice = accelDevice;
  cfg.stages.clutter = cfg.stages.detection = true;
  cfg.stages.tracking = false;
  if (accelMode == "gpu-resident") cfg.residentProductTemplate.emplace();

  pipeline::RadarBank bank(captureRate, 2, {def}, cfg);
  bank.prepareStartup();

  std::unique_ptr<channelizer::IlluminatorChannelizerBank> cpuChannelizer;
  std::unique_ptr<wideband_gpu::Backend> gpuWideband;
  double gpuGroupDelay = 0.0;
  std::string widebandDevName = "cpu";
  if (useWidebandGpu) {
    wideband_gpu::Config wcfg;
    wcfg.inputRateHz = captureRate;
    wcfg.channels = 2;
    wcfg.maxInputSamples = cpiSamples;
    auto taps = wideband_gpu::designFilter(
      captureRate, def.outputRateHz, def.occupiedBandwidthHz, def.tapsPerPhase);
    gpuGroupDelay = double(taps.size() - 1) / 2.0;
    wcfg.lanes.push_back({def.frequencyHz, captureRate / def.outputRateHz, 0.0, std::move(taps)});
    GpuProcessOptions wopts;
    wopts.offlineTransportTrace = offlineReplay;
    wopts.startupMs = 15000;
    wopts.frameMs = 5000;
    gpuWideband = wideband_gpu::createLeasedProcess(wcfg, accelDevice, wopts);
    widebandDevName = gpuWideband->deviceName();
  } else {
    cpuChannelizer = std::make_unique<channelizer::IlluminatorChannelizerBank>(
      def.frequencyHz, captureRate, 2, std::vector<iq::SignalDefinition>{def});
  }

  // Production IqData capture FIFOs with native float capture enabled.
  IqData fifo0(4 * cpiSamples), fifo1(4 * cpiSamples);
  fifo0.enable_float_capture(cpiSamples, 2);
  fifo1.enable_float_capture(cpiSamples, 2);
  std::vector<IqData*> captureBuffers{&fifo0, &fifo1};

  std::atomic<uint64_t> queuedSamples{0};
  std::atomic<bool> producerDone{false};
  std::atomic<bool> processingBusy{false};
  std::atomic<bool> stopFlag{false};
  std::string producerError;

  char tmpDir[] = "/tmp/vectorwarp-fifo-parity-XXXXXX";
  REQUIRE(mkdtemp(tmpDir) != nullptr);
  const std::filesystem::path dirPath(tmpDir);
  const std::filesystem::path recPath = dirPath / "capture.blah2iq";
  ReplayProgress finalProgress;
  std::mutex progressMutex;

  std::thread producer;
  if (!offlineReplay) {
    // SDR-equivalent producer pushing sample-indexed chunks under FIFO lock.
    producer = std::thread([&] {
      try {
        uint32_t offset = 0;
        while (offset < totalSamples && !stopFlag.load()) {
          const uint32_t want = std::min(chunkSize, totalSamples - offset);
          fifo0.lock(); fifo1.lock();
          const uint32_t avail = std::min(
            fifo0.get_n() - fifo0.get_length(),
            fifo1.get_n() - fifo1.get_length());
          const uint32_t count = std::min(want, avail);
          if (count) {
            fifo0.push_back_batch(sourceIq[0].data() + offset, count);
            fifo1.push_back_batch(sourceIq[1].data() + offset, count);
            offset += count;
            queuedSamples.store(offset, std::memory_order_release);
          }
          fifo1.unlock(); fifo0.unlock();
          if (!count) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      } catch (const std::exception& e) { producerError = e.what(); }
      producerDone.store(true, std::memory_order_release);
    });
  } else {
    // Ordinary paced ReplayPlayer with verified preopened RecordingReader.
    {
      RecordingWriter writer(recPath.string(), {2, captureRate, freqHz, 0, "blah2"});
      for (uint32_t offset = 0; offset < totalSamples; offset += chunkSize) {
        const uint32_t count = std::min(chunkSize, totalSamples - offset);
        writer.append_slice(sourceIq, offset, count);
      }
      writer.close();
    }
    ReplayOptions ropts{"auto", "Usrp", 2, captureRate, freqHz, 0};
    ropts.expectedRecordingSha256 = acquisition::fileDigest(recPath.string());
    ropts.unpaced = false; // Ordinary paced replay!
    auto preopened = std::make_unique<RecordingReader>(recPath.string(), ropts);
    producer = std::thread([&, ropts, reader = std::move(preopened)]() mutable {
      try {
        ReplayPlayer player;
        player.run(
          recPath.string(), ropts, captureBuffers, cpiSamples, /*loop=*/false,
          stopFlag,
          [&](const ReplayProgress& p) {
            std::lock_guard<std::mutex> lock(progressMutex);
            finalProgress = p;
          },
          [&] { return processingBusy.load(std::memory_order_acquire); },
          [] { return ReplayCommand{}; },
          /*awaitControlsAtEof=*/false,
          [&](uint64_t pos) { queuedSamples.store(pos, std::memory_order_release); },
          std::move(reader));
      } catch (const std::exception& e) { producerError = e.what(); }
      producerDone.store(true, std::memory_order_release);
    });
  }

  // Consumer mirroring production src/blah2.cpp capture FIFO extraction & staging.
  CaptureFifoRouteSummary summary;
  std::vector<std::vector<std::complex<float>>> staging(
    2, std::vector<std::complex<float>>(cpiSamples));
  std::array<FloatCaptureBlockBatch, 2> pendingLive;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);

  while (std::chrono::steady_clock::now() < deadline) {
    bool ready = false;
    uint64_t firstSample = 0;
    std::array<FloatCaptureBlockBatch, 2> extractedLive;

    fifo0.lock(); fifo1.lock();
    const uint64_t qPos = queuedSamples.load(std::memory_order_acquire);
    if (!offlineReplay) {
      // Production live path: chunkLiveCapture + nativeFloatGpuCapture + directFloatCapture.
      const uint64_t backlog0 = pendingLive[0].size() + fifo0.get_length();
      const uint64_t backlog1 = pendingLive[1].size() + fifo1.get_length();
      const uint64_t minBacklog = std::min(backlog0, backlog1);
      if (minBacklog >= cpiSamples) {
        ready = true;
        firstSample = sourceFirstSample + (qPos - backlog0);
        for (size_t ch = 0; ch < 2; ++ch) {
          const uint64_t pend = pendingLive[ch].size();
          if (pend < cpiSamples)
            extractedLive[ch] = captureBuffers[ch]->take_float_blocks(cpiSamples - pend);
        }
      }
    } else {
      // Production replay path: drain_front_float_into while holding processingBusy.
      const uint64_t len0 = fifo0.get_length();
      const uint64_t len1 = fifo1.get_length();
      if (std::min(len0, len1) >= cpiSamples) {
        ready = true;
        processingBusy.store(true, std::memory_order_release);
        firstSample = sourceFirstSample + (qPos - len0);
        for (size_t ch = 0; ch < 2; ++ch)
          captureBuffers[ch]->drain_front_float_into(cpiSamples, staging[ch]);
      }
    }
    const bool done = producerDone.load(std::memory_order_acquire);
    fifo1.unlock(); fifo0.unlock();

    if (!ready) {
      if (done) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }

    if (!offlineReplay) {
      for (size_t ch = 0; ch < 2; ++ch) {
        if (!extractedLive[ch].empty()) pendingLive[ch].push(std::move(extractedLive[ch]));
        pendingLive[ch].take(cpiSamples, staging[ch]);
      }
    }

    std::vector<iq::SignalBlock> blocks;
    if (gpuWideband) {
      auto lanes = gpuWideband->process(staging, firstSample);
      REQUIRE(lanes.size() == 1);
      auto& lane = lanes.front();
      iq::SignalBlock blk{def.id, lane.frequencyHz,
        {std::move(lane.channels), lane.firstInputSample, lane.hasFirstInputSample,
         lane.inputSamplesPerOutput, gpuGroupDelay},
        def.frontendPlan};
      blocks.push_back(std::move(blk));
    } else {
      blocks = cpuChannelizer->process(staging, firstSample);
    }
    REQUIRE(blocks.size() == 1);

    const uint64_t ts = 1000000ULL + summary.cpis.size() * 100ULL;
    const auto frames = bank.process(std::move(blocks),
      pipeline::LiveTemporalIdentity{ts, 0, true, {},
        uint32_t(summary.cpis.size() + 1), 0,
        std::array<uint64_t, 2>{firstSample, firstSample + cpiSamples}});
    if (offlineReplay) processingBusy.store(false, std::memory_order_release);
    REQUIRE(frames.size() == 1);
    const auto& r = frames.front();
    CaptureFifoCpiRecord rec;
    rec.plan = r.resolvedProductPlan;
    rec.active = r.acceleration.active;
    rec.reason = r.acceleration.reason;
    rec.widebandDevice = widebandDevName;
    rec.widebandGpuExecuted = bool(gpuWideband);
    rec.clutterGpuExecuted = r.clutterGpuExecuted;
    rec.ambiguityGpuExecuted = r.ambiguityGpuExecuted;
    rec.firstSample = r.firstInputSample;
    rec.endSample = r.endInputSample;
    rec.hasResidentProducts = r.residentProducts.has_value();
    if (r.residentProducts) {
      rec.trackerOnHost = r.residentProducts->trackerOnHost;
      rec.detJson = r.residentProducts->detections;
      rec.trackJson = r.residentProducts->tracks;
    } else {
      rec.hostDetectionCount = r.detections ? r.detections->get_nDetections() : 0;
      rec.hostTrackCount = r.tracks ? r.tracks->get_n() : 0;
      if (r.map) {
        double sum = 0.0;
        for (const auto& row : r.map->data)
          for (const auto& cell : row) sum += std::norm(cell);
        rec.mapEnergy = sum;
      }
    }
    summary.cpis.push_back(std::move(rec));
  }

  producer.join();
  REQUIRE(producerError.empty());
  fifo0.lock(); fifo1.lock();
  summary.droppedSamples = fifo0.get_dropped_samples() + fifo1.get_dropped_samples();
  if (!offlineReplay) {
    summary.totalSamplesPushed = queuedSamples.load(std::memory_order_acquire);
    summary.trailingSamples = pendingLive[0].size() + fifo0.get_length();
    summary.replayState = "live-eof";
  } else {
    std::lock_guard<std::mutex> lock(progressMutex);
    summary.totalSamplesPushed = finalProgress.samples;
    summary.trailingSamples = finalProgress.trailingSamples;
    summary.replayState = finalProgress.state;
  }
  fifo1.unlock(); fifo0.unlock();
  std::filesystem::remove_all(dirPath);
  return summary;
}
} // namespace

TEST_CASE("same-IQ SDR capture FIFO and ordinary paced ReplayPlayer match end-to-end",
    "[live-replay-capture-fifo-cpu]")
{
  const auto live = runCaptureFifoParityRoute(false, "cpu", "cpu", false);
  const auto replay = runCaptureFifoParityRoute(true, "cpu", "cpu", false);

  REQUIRE(live.droppedSamples == 0);
  REQUIRE(replay.droppedSamples == 0);
  REQUIRE(live.totalSamplesPushed == 12137);
  REQUIRE(replay.totalSamplesPushed == 12137);
  REQUIRE(live.trailingSamples == 137);
  REQUIRE(replay.trailingSamples == 137);
  REQUIRE(replay.replayState == "complete");
  REQUIRE(live.cpis.size() == 3);
  REQUIRE(replay.cpis.size() == live.cpis.size());
  for (size_t i = 0; i < live.cpis.size(); ++i) {
    CAPTURE(i);
    REQUIRE(replay.cpis[i].plan == live.cpis[i].plan);
    REQUIRE(live.cpis[i].active == "cpu");
    REQUIRE(replay.cpis[i].active == live.cpis[i].active);
    REQUIRE(replay.cpis[i].reason == live.cpis[i].reason);
    REQUIRE(live.cpis[i].firstSample == 191854599696ULL + i * 4000ULL);
    REQUIRE(replay.cpis[i].firstSample == live.cpis[i].firstSample);
    REQUIRE(replay.cpis[i].endSample == live.cpis[i].endSample);
    REQUIRE(replay.cpis[i].hostDetectionCount == live.cpis[i].hostDetectionCount);
    REQUIRE(replay.cpis[i].hostTrackCount == live.cpis[i].hostTrackCount);
    REQUIRE(replay.cpis[i].mapEnergy == Catch::Approx(live.cpis[i].mapEnergy).epsilon(1e-12));
  }
}

TEST_CASE("same-IQ SDR capture FIFO and ordinary paced ReplayPlayer match on physical GPU-resident route",
    "[.physical][live-replay-capture-fifo-parity]")
{
  const char* device = std::getenv("VECTORWARP_TEST_RESIDENT_DEVICE");
  REQUIRE(device);
  REQUIRE(std::string(device).size() > 0);
  const auto live = runCaptureFifoParityRoute(false, "gpu-resident", device, true);
  const auto replay = runCaptureFifoParityRoute(true, "gpu-resident", device, true);

  REQUIRE(live.droppedSamples == 0);
  REQUIRE(replay.droppedSamples == 0);
  REQUIRE(live.totalSamplesPushed == 12137);
  REQUIRE(replay.totalSamplesPushed == 12137);
  REQUIRE(live.trailingSamples == 137);
  REQUIRE(replay.trailingSamples == 137);
  REQUIRE(replay.replayState == "complete");
  REQUIRE(live.cpis.size() == 3);
  REQUIRE(replay.cpis.size() == live.cpis.size());
  for (size_t i = 0; i < live.cpis.size(); ++i) {
    CAPTURE(i);
    REQUIRE(replay.cpis[i].plan == live.cpis[i].plan);
    REQUIRE(live.cpis[i].active == "vulkan-resident");
    REQUIRE(replay.cpis[i].active == live.cpis[i].active);
    REQUIRE(replay.cpis[i].reason == live.cpis[i].reason);
    REQUIRE(live.cpis[i].widebandGpuExecuted);
    REQUIRE(replay.cpis[i].widebandGpuExecuted);
    REQUIRE(replay.cpis[i].widebandDevice == live.cpis[i].widebandDevice);
    REQUIRE(live.cpis[i].clutterGpuExecuted);
    REQUIRE(live.cpis[i].ambiguityGpuExecuted);
    REQUIRE(replay.cpis[i].clutterGpuExecuted);
    REQUIRE(replay.cpis[i].ambiguityGpuExecuted);
    REQUIRE(live.cpis[i].hasResidentProducts);
    REQUIRE(replay.cpis[i].hasResidentProducts);
    REQUIRE_FALSE(live.cpis[i].trackerOnHost);
    REQUIRE(replay.cpis[i].trackerOnHost == live.cpis[i].trackerOnHost);
    REQUIRE(live.cpis[i].firstSample == 191854599696ULL + i * 4000ULL);
    REQUIRE(replay.cpis[i].firstSample == live.cpis[i].firstSample);
    REQUIRE(replay.cpis[i].endSample == live.cpis[i].endSample);
    REQUIRE(replay.cpis[i].detJson == live.cpis[i].detJson);
    REQUIRE(replay.cpis[i].trackJson == live.cpis[i].trackJson);
  }
}

TEST_CASE("scaleRadarConfigForLane scales sparseEcaCd lag bounds across lane sample rates",
    "[dsp-wiring][sparse-eca-cd]")
{
  using namespace blah2;
  auto cfg = smallLaneConfig();
  cfg.delayReferenceRateHz = 2000000u;
  cfg.sparseEcaCd.enabled = true;
  cfg.sparseEcaCd.minLag = 10;
  cfg.sparseEcaCd.maxLag = 200;

  const auto scaledUp = pipeline::scaleRadarConfigForLane(cfg, 6000000u);
  CHECK(scaledUp.sparseEcaCd.minLag == 30);
  CHECK(scaledUp.sparseEcaCd.maxLag == 600);

  const auto scaledDown = pipeline::scaleRadarConfigForLane(cfg, 500000u);
  CHECK(scaledDown.sparseEcaCd.minLag == 2);
  CHECK(scaledDown.sparseEcaCd.maxLag == 50);

  cfg.sparseEcaCd.enabled = false;
  cfg.sparseEcaCd.minLag = 9;
  cfg.sparseEcaCd.maxLag = 400;
  const auto disabled = pipeline::scaleRadarConfigForLane(cfg, 6000000u);
  CHECK(disabled.sparseEcaCd.minLag == 9);
  CHECK(disabled.sparseEcaCd.maxLag == 400);
}

TEST_CASE("RadarBank CPU Post-WH SparseEcaCd suppresses low-Doppler distant clutter ridge",
    "[dsp-wiring][sparse-eca-cd]")
{
  using namespace blah2;
  constexpr uint32_t fs = 40000u;
  constexpr uint32_t samples = 20000u; // 0.5 s CPI -> 2 Hz Doppler bins
  constexpr int32_t clutterLag = 18;
  constexpr int32_t targetLag = 24;
  constexpr double targetDopplerHz = 40.0;
  constexpr double twoPi = 6.283185307179586476925286766559;

  std::vector<std::complex<float>> ref(samples), surv(samples);
  uint64_t rng = 0x9e3779b97f4a7c15ULL;
  auto nextGauss = [&]() -> double {
    double s = 0.0;
    for (int k = 0; k < 6; ++k) {
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      s += double((rng >> 11) & 0x1fffffULL) / double(0x200000ULL) - 0.5;
    }
    return s;
  };
  for (uint32_t n = 0; n < samples; ++n) {
    ref[n] = {float(nextGauss()), float(nextGauss())};
  }
  for (uint32_t n = 0; n < samples; ++n) {
    const double t = double(n) / double(fs);
    std::complex<double> y = 2.0 * std::complex<double>(ref[n]); // strong direct path
    if (n >= uint32_t(clutterLag)) {
      // Broadened low-Doppler distant ridge at +2 Hz (survives static Wiener-Hopf).
      const double ridgeMod = 0.35 * std::cos(twoPi * 2.0 * t);
      y += ridgeMod * std::complex<double>(ref[n - uint32_t(clutterLag)]);
    }
    if (n >= uint32_t(targetLag)) {
      y += 0.08 * std::polar(1.0, twoPi * targetDopplerHz * t) * std::complex<double>(ref[n - uint32_t(targetLag)]);
    }
    y += std::complex<double>{1e-3 * nextGauss(), 1e-3 * nextGauss()};
    surv[n] = {float(y.real()), float(y.imag())};
  }

  auto runWithSparseEcaCd = [&](bool enableSparse) {
    iq::SignalDefinition def{"lane0", 500000000ULL, fs / 2, fs, 16};
    auto cfg = smallLaneConfig();
    cfg.cpiSeconds = 0.5;
    cfg.delayMin = -2;
    cfg.delayMax = 35;
    cfg.dopplerMin = -60;
    cfg.dopplerMax = 60;
    cfg.clutterDelayMin = -2;
    cfg.clutterDelayMax = 36;
    cfg.stages.clutter = true;
    cfg.stages.detection = false;
    cfg.stages.tracking = false;
    cfg.accelerationMode = "cpu";
    cfg.sparseEcaCd.enabled = enableSparse;
    cfg.sparseEcaCd.minLag = 10;
    cfg.sparseEcaCd.maxLag = 30;
    cfg.sparseEcaCd.maxLags = 4;
    cfg.sparseEcaCd.dopplerHalfSpanBins = 2;
    cfg.sparseEcaCd.minRidgeToMedianRatio = 2.0;

    pipeline::RadarBank bank(fs, 2, {def}, cfg);
    iq::SignalBlock blk;
    blk.id = def.id;
    blk.frequencyHz = def.frequencyHz;
    blk.samples.firstInputSample = 0;
    blk.samples.hasFirstInputSample = true;
    blk.samples.inputSamplesPerOutput = 1;
    blk.samples.channels = {ref, surv};
    auto frames = bank.process({std::move(blk)},
      pipeline::LiveTemporalIdentity{1000, 1, true, {0.0, 0.0}, 1});
    REQUIRE(frames.size() == 1);
    return std::move(frames.front());
  };

  const auto baseline = runWithSparseEcaCd(false);
  const auto filtered = runWithSparseEcaCd(true);

  const auto colOf = [](const Map<std::complex<double>>& m, int32_t lag) {
    const auto it = std::find(m.delay.begin(), m.delay.end(), lag);
    REQUIRE(it != m.delay.end());
    return uint32_t(it - m.delay.begin());
  };
  const auto rowOf = [](const Map<std::complex<double>>& m, double hz) {
    uint32_t best = 0;
    double bestDist = 1e9;
    for (uint32_t r = 0; r < m.rows(); ++r) {
      const double d = std::abs(m.doppler[r] - hz);
      if (d < bestDist) { bestDist = d; best = r; }
    }
    return best;
  };

  const uint32_t rRidge = rowOf(*baseline.map, 2.0);
  const uint32_t cRidge = colOf(*baseline.map, clutterLag);
  const uint32_t rTgt = rowOf(*baseline.map, targetDopplerHz);
  const uint32_t cTgt = colOf(*baseline.map, targetLag);

  const double baseRidgePow = std::norm(baseline.map->data[rRidge][cRidge]);
  const double filtRidgePow = std::norm(filtered.map->data[rRidge][cRidge]);
  const double ridgeSuppDb = 10.0 * std::log10(baseRidgePow / std::max(filtRidgePow, 1e-30));
  CHECK(ridgeSuppDb > 15.0);

  const double baseTgtPow = std::norm(baseline.map->data[rTgt][cTgt]);
  const double filtTgtPow = std::norm(filtered.map->data[rTgt][cTgt]);
  const double tgtDeltaDb = std::abs(10.0 * std::log10(filtTgtPow / std::max(baseTgtPow, 1e-30)));
  CHECK(tgtDeltaDb < 0.5);
  CHECK(filtered.clutterMetrics.ccrDb > baseline.clutterMetrics.ccrDb);
}

TEST_CASE("RadarBank CPU OfdmReferenceConditioner conditions CAF reference and stamps identity",
    "[dsp-wiring][ofdm-reference]")
{
  using namespace blah2;
  constexpr uint32_t fs = 40000u;
  constexpr uint32_t samples = 4096u;
  constexpr double twoPi = 6.283185307179586476925286766559;

  // Synthesize broadband reference with strong boosted periodic pilot tones.
  std::vector<std::complex<float>> ref(samples), surv(samples);
  uint64_t rng = 0x123456789abcdef0ULL;
  auto nextU = [&]() -> double {
    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return double((rng >> 11) & 0x1fffffULL) / double(0x200000ULL) - 0.5;
  };
  for (uint32_t n = 0; n < samples; ++n) {
    const double t = double(n) / double(fs);
    std::complex<double> pilots{0.0, 0.0};
    for (int k = 1; k <= 4; ++k)
      pilots += 2.0 * std::polar(1.0, twoPi * (double(k) * 2500.0) * t);
    const std::complex<double> r = std::complex<double>{nextU(), nextU()} + pilots;
    ref[n] = {float(r.real()), float(r.imag())};
    std::complex<double> y = 1.5 * r + std::complex<double>{0.01 * nextU(), 0.01 * nextU()};
    if (n >= 12) y += 0.05 * std::polar(1.0, twoPi * 40.0 * t) * std::complex<double>(ref[n - 12]);
    surv[n] = {float(y.real()), float(y.imag())};
  }

  auto runOfdm = [&](bool enableOfdm) {
    iq::SignalDefinition def{"ofdm0", 600000000ULL, 30000u, fs, 16};
    def.standard = "ATSC-3.0";
    def.atscReferenceMode = "raw";
    auto cfg = smallLaneConfig();
    cfg.cpiSeconds = double(samples) / double(fs);
    cfg.delayMin = -2;
    cfg.delayMax = 20;
    cfg.dopplerMin = -60;
    cfg.dopplerMax = 60;
    cfg.clutterDelayMin = -2;
    cfg.clutterDelayMax = 21;
    cfg.stages.clutter = true;
    cfg.stages.detection = false;
    cfg.stages.tracking = false;
    cfg.accelerationMode = "cpu";
    cfg.ofdmReference.enabled = enableOfdm;
    cfg.ofdmReference.occupiedBandwidthHz = 30000.0;
    cfg.ofdmReference.blockFftSize = 256u;
    cfg.ofdmReference.localMedianBandwidthHz = 2000.0;
    cfg.ofdmReference.equalizeReferenceForEca = false;

    pipeline::RadarBank bank(fs, 2, {def}, cfg);
    std::string refCondId;
    bank.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
      refCondId = view.referenceConditioningIdentity;
    });
    iq::SignalBlock blk;
    blk.id = def.id;
    blk.frequencyHz = def.frequencyHz;
    blk.samples.firstInputSample = 0;
    blk.samples.hasFirstInputSample = true;
    blk.samples.inputSamplesPerOutput = 1;
    blk.samples.channels = {ref, surv};
    auto frames = bank.process({std::move(blk)},
      pipeline::LiveTemporalIdentity{1000, 1, true, {0.0, 0.0}, 1});
    REQUIRE(frames.size() == 1);
    return std::make_pair(std::move(frames.front()), refCondId);
  };

  const auto [rawFrame, rawId] = runOfdm(false);
  const auto [condFrame, condId] = runOfdm(true);

  CHECK(rawId.find(":ofdm=1") == std::string::npos);
  CHECK(condId.find(":ofdm=1") != std::string::npos);
  // Raw passthrough for ECA keeps Wiener-Hopf CCR bit-for-bit identical!
  CHECK(condFrame.clutterMetrics.ccrDb == Catch::Approx(rawFrame.clutterMetrics.ccrDb).margin(1e-9));
  // Conditioned CAF reference must differ from raw CAF map.
  double maxMapDiff = 0.0;
  for (uint32_t r = 0; r < rawFrame.map->rows(); ++r)
    for (uint32_t c = 0; c < rawFrame.map->cols(); ++c)
      maxMapDiff = std::max(maxMapDiff, std::abs(condFrame.map->data[r][c] - rawFrame.map->data[r][c]));
  CHECK(maxMapDiff > 1e-4);
}

TEST_CASE("RadarBank ATSC mismatched CAF flags validate regularization and stamp identity",
    "[dsp-wiring][atsc-mismatched]")
{
  using namespace blah2;
  constexpr uint32_t fs = 20000u;
  iq::SignalDefinition def{"atsc0", 509000000ULL, fs / 2, fs, 16};
  def.standard = "ATSC-1.0";
  def.atscReferenceMode = "atsc_remodulation";

  {
    auto bad = smallLaneConfig();
    bad.atscRemodWhiten = true;
    bad.atscRemodWhiteningReg = 0.0;
    REQUIRE_THROWS_AS(pipeline::RadarBank(fs, 2, {def}, bad), std::invalid_argument);
  }

  auto cfg = smallLaneConfig();
  cfg.stages.detection = false;
  cfg.stages.tracking = false;
  cfg.atscRemodBlankSyncs = true;
  cfg.atscRemodWhiten = true;
  cfg.atscRemodWhiteningReg = 0.08;
  pipeline::RadarBank bank(fs, 2, {def}, cfg);
  std::string condId;
  bank.setNativeCafObserver([&](const pipeline::NativeCafView& view) {
    condId = view.referenceConditioningIdentity;
  });
  auto blk = dedicated_signal(2000);
  blk.id = def.id;
  blk.frequencyHz = def.frequencyHz;
  blk.samples.inputSamplesPerOutput = 1;
  auto frames = bank.process({std::move(blk)},
    pipeline::LiveTemporalIdentity{1000, 1, true, {0.0, 0.0}, 1});
  REQUIRE(frames.size() == 1);
  CHECK(condId.find(":blankSyncs=1:whiten=1:whitenReg=0.08") != std::string::npos);
}

TEST_CASE("RadarBank multi-channel coherent options disable full-resident bypass and accept mi_xcoh_4x2_chirp",
    "[dsp-wiring][multi-channel-coherent]")
{
  using namespace blah2;
  auto cfg = smallLaneConfig();
  cfg.accelerationMode = "gpu-resident";
  cfg.residentProductTemplate.emplace();
  cfg.stages.clutter = cfg.stages.detection = cfg.stages.tracking = true;
  cfg.advanced.detectorIntegrationCpis = 8;
  cfg.liveCanonicalResidentEligible = true;
  CHECK(pipeline::usesFullResidentCanonicalPipeline(cfg));

  cfg.multiChannelCoherent.enabled = true;
  CHECK_FALSE(pipeline::usesFullResidentCanonicalPipeline(cfg));

  // Verify RadarBank constructs and processes cleanly with mi_xcoh_4x2_chirp,
  // censorDegradedCpis, allowSparseGaps, and crossLanePhaseSteps.
  cfg.accelerationMode = "cpu";
  cfg.residentProductTemplate.reset();
  cfg.advanced.detectorIntegrationCpis = 1;
  cfg.stages.detection = true;
  cfg.stages.tracking = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  cfg.multiChannelCoherent.hybridSegmentMode = "mi_xcoh_4x2_chirp";
  cfg.multiChannelCoherent.crossLaneCoherent = true;
  cfg.multiChannelCoherent.crossLanePhaseSteps = 4;
  cfg.multiChannelCoherent.censorDegradedCpis = true;
  cfg.multiChannelCoherent.allowSparseGaps = true;

  std::vector<iq::SignalDefinition> defs{
    {"ch1", 509000000ULL, 10000u, 20000u, 16},
    {"ch2", 521000000ULL, 10000u, 20000u, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{-34.9, 138.6, 500.0};
  defs[1].transmitterLocation = std::array<double, 3>{-34.9, 138.6, 500.0};
  pipeline::RadarBank bank(40000u, 2, defs, cfg);
  std::vector<iq::SignalBlock> blks;
  for (const auto& d : defs) {
    auto b = dedicated_signal(2000);
    b.id = d.id;
    b.frequencyHz = d.frequencyHz;
    blks.push_back(std::move(b));
  }
  auto frames = bank.process(std::move(blks),
    pipeline::LiveTemporalIdentity{1000, 1, true, {0.0, 0.0}, 1});
  REQUIRE(frames.size() == 2);
  for (const auto& f : frames) {
    CHECK_FALSE(f.coherentInputSelectedBeamNotExactF);
  }
}

TEST_CASE("Multi-illuminator PFA share resolver keeps total declared budget <= 1.0 across all policy combinations",
    "[dsp-wiring][multi-channel-coherent][astra-14]")
{
  using namespace blah2::pipeline;
  for (const bool causalV2 : {false, true}) {
    for (const bool hybrid : {false, true}) {
      for (const bool coloc : {false, true}) {
        for (const bool cue3d : {false, true}) {
          for (const double raw3d : {0.0, 0.05, 0.15, 0.25}) {
            CAPTURE(causalV2, hybrid, coloc, cue3d, raw3d);
            const auto shares = resolveMultiIlluminatorPfaShares(
              causalV2, hybrid, coloc, cue3d, raw3d);
            CHECK(shares.totalDeclaredFraction() <= 1.0 + 1e-12);
            CHECK(shares.ordinary >= 0.05);
            CHECK(shares.crossTower3dCue <= 0.20 + 1e-12);
            const double effectiveOrd = shares.detectorPfaScale * (causalV2 ? 0.75 : 1.0);
            CHECK(effectiveOrd == Catch::Approx(shares.ordinary).margin(1e-12));
          }
        }
      }
    }
  }
  // Exact Astra #14 counterexample: causalV2 + hybrid + colocated + 3D (0.05) -> 1.00 (never 1.05).
  const auto combined = resolveMultiIlluminatorPfaShares(true, true, true, true, 0.05);
  CHECK(combined.ordinary == Catch::Approx(0.70).margin(1e-12));
  CHECK(combined.primaryContinuation == Catch::Approx(0.20).margin(1e-12));
  CHECK(combined.colocatedCue == Catch::Approx(0.05).margin(1e-12));
  CHECK(combined.crossTower3dCue == Catch::Approx(0.05).margin(1e-12));
  CHECK(combined.detectorPfaScale == Catch::Approx(0.70 / 0.75).margin(1e-12));
  CHECK(combined.totalDeclaredFraction() == Catch::Approx(1.00).margin(1e-12));
}

TEST_CASE("Continuation seed planner excludes COASTING and coherent-only tracks and requires age-0 contributing evidence",
    "[dsp-wiring][multi-channel-coherent][astra-3][astra-4]")
{
  using namespace blah2;
  using Cohort = integration::CausalContinuationCohort;

  // Astra #3: makeContributingEvidence refuses censored endpoints (hasAgeZeroSupport=false)
  // and preserves exact sparse interior-censored sequences without fabrication.
  {
    const std::array<uint64_t, 8> censoredSeqs{15, 14, 13, 12, 11, 10, 9, 0};
    CHECK_FALSE(pipeline::makeContributingEvidence(1, 16, 8, false, 7, censoredSeqs).has_value());
    CHECK_FALSE(pipeline::makeContributingEvidence(1, 16, 8, true, 7, censoredSeqs).has_value());
    CHECK_FALSE(pipeline::makeContributingEvidence(1, 16, 8, true, 0, censoredSeqs).has_value());

    const std::array<uint64_t, 8> sparseSeqs{16, 15, 14, 12, 11, 10, 9, 0};
    const auto ev = pipeline::makeContributingEvidence(1, 16, 8, true, 7, sparseSeqs);
    REQUIRE(ev.has_value());
    CHECK(ev->epoch == 1);
    CHECK(ev->newestSequence == 16);
    CHECK(ev->depth == 7);
    CHECK(ev->bank == 7);
    CHECK(ev->sequences[0] == 16);
    CHECK(ev->sequences[3] == 12);
    CHECK(ev->sequences[6] == 9);
  }

  // Astra #4: planCausalContinuationCohort uses Tracker::continuationSeeds(),
  // admitting only fresh ordinary-measured tracks and excluding COASTING & coherent-only tracks.
  Tracker tracker(1, 17, 16, 0.5, 0.0, 100.0, 1.0, 5.0, false, {}, false);
  const auto makeOrd = [](uint64_t seq, double delay) {
    Detection::Evidence ev{};
    ev.epoch = 1; ev.newestSequence = seq; ev.depth = 1; ev.bank = 0; ev.sequences[0] = seq;
    Detection d(delay, 20.0, 14.0);
    d.set_evidence({ev});
    return d;
  };
  // CPI 1: create three confirmed ACTIVE tracks at non-periodic delays & Dopplers.
  Detection cpi1({10.0, 27.0, 55.0}, {17.0, -23.0, 41.0}, {14.0, 14.0, 14.0});
  Detection::Evidence ev1{};
  ev1.epoch = 1; ev1.newestSequence = 1; ev1.depth = 1; ev1.bank = 0; ev1.sequences[0] = 1;
  cpi1.set_evidence({ev1, ev1, ev1});
  auto t1 = tracker.process(&cpi1, 1000);
  REQUIRE(t1->get_n() == 3);
  std::string idOrdinary, idCoasting, idCoherentOnly;
  for (uint64_t i = 0; i < t1->get_n(); ++i) {
    const double d = t1->get_current(i).get_delay().front();
    if (std::abs(d - 10.0) < 1.0) idOrdinary = t1->get_id(i);
    else if (std::abs(d - 27.0) < 1.0) idCoasting = t1->get_id(i);
    else if (std::abs(d - 55.0) < 1.0) idCoherentOnly = t1->get_id(i);
  }
  REQUIRE_FALSE(idOrdinary.empty());
  REQUIRE_FALSE(idCoasting.empty());
  REQUIRE_FALSE(idCoherentOnly.empty());

  // CPI 2: ordinary miss on all three (so coherent depth-2 frozen at seq 1 matures at seq 3).
  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
  tracker.process(&empty, 1500);

  // CPI 3:
  //   - idOrdinary gets a fresh ordinary measurement (bank=0) -> ELIGIBLE
  //   - idCoasting gets NO measurement -> COASTING -> EXCLUDED
  //   - idCoherentOnly gets ONLY a coherent continuation (bank=5) -> EXCLUDED
  auto makeOrdDop = [](uint64_t seq, double delay, double doppler) {
    Detection::Evidence ev{};
    ev.epoch = 1; ev.newestSequence = seq; ev.depth = 1; ev.bank = 0; ev.sequences[0] = seq;
    Detection d(delay, doppler, 14.0);
    d.set_evidence({ev});
    return d;
  };
  (void)makeOrd;
  auto cpi3Ord = makeOrdDop(3, 10.0 - 1.0 * 17.0 * 1.0 / 100.0, 17.0);
  auto t3 = tracker.process(&cpi3Ord, 2000, [&](const std::string& id) {
    std::vector<Tracker::Continuation> out;
    if (id == idCoherentOnly) {
      Detection meas(55.0 - 1.0 * 41.0 * 1.0 / 100.0, 41.0, 15.0);
      Detection::Evidence cohEv{};
      cohEv.epoch = 1; cohEv.newestSequence = 3; cohEv.depth = 2; cohEv.bank = 5;
      cohEv.sequences = {3, 2, 0, 0, 0, 0, 0, 0};
      meas.set_evidence({cohEv});
      auto cohort = std::make_shared<Cohort>();
      cohort->epoch = 1; cohort->frozenSequence = 1; cohort->plannedTrackIds = {idCoherentOnly};
      cohort->spanSamples = cohort->hopSamples = 1000; cohort->familyPfa = 0.001 * 0.25;
      cohort->reserve();
      out.push_back({std::move(meas), 1, 2000, 0, 0, 0, cohort});
    }
    return out;
  });
  REQUIRE(t3->get_n() == 3);
  REQUIRE(tracker.consumedContinuations().size() == 1);
  CHECK(tracker.consumedContinuations().front().id == idCoherentOnly);

  const auto plan = pipeline::planCausalContinuationCohort(
    tracker, 1, 3, 1000, 1000, 0.001 * 0.25);
  REQUIRE(plan.cohort != nullptr);
  REQUIRE(plan.cohort->plannedTrackIds.size() == 1);
  CHECK(plan.cohort->plannedTrackIds.front() == idOrdinary);
  CHECK(std::find(plan.cohort->plannedTrackIds.begin(), plan.cohort->plannedTrackIds.end(), idCoasting) ==
    plan.cohort->plannedTrackIds.end());
  CHECK(std::find(plan.cohort->plannedTrackIds.begin(), plan.cohort->plannedTrackIds.end(), idCoherentOnly) ==
    plan.cohort->plannedTrackIds.end());
}

TEST_CASE("ProductStages single-lane causal continuation reaches callback and feeds back measured chirp without moved-from loss",
    "[dsp-wiring][causal-continuation][astra-2][astra-5]")
{
  using namespace blah2;
  using namespace pipeline;

  ProductConfig cfg;
  cfg.stages = {false, true, true};
  cfg.cpiSeconds = 0.5;
  cfg.pfa = 1e-4;
  cfg.guard = 1;
  cfg.train = 12;
  cfg.minimumDelay = 0;
  cfg.minimumDoppler = 0.0;
  cfg.centroidDelay = 1;
  cfg.centroidDoppler = 1;
  cfg.integrationCpis = 8;
  cfg.integrationMotion = track_before_detect::encodeMotionBins(0, 1);
  cfg.coherentIntegration.enabled = true;
  cfg.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  cfg.trackerM = 3;
  cfg.trackerN = 17;
  cfg.trackerDelete = 16;
  cfg.maximumAcceleration = 20.0;
  cfg.rangeResolution = 100000.0;
  cfg.wavelength = 1.0;
  cfg.minimumSnr = 6.0;
  cfg.adaptiveGate = true;
  cfg.normalizedInnovation = false;

  ProductStages stages{RadarPlan(cfg)};
  constexpr uint32_t rows = 25, cols = 65;
  constexpr uint32_t sampleRate = 2000, hopSamples = 1000; // 0.5 s CPI
  constexpr double twoPi = 6.283185307179586476925286766559;

  bool consumedAtDue = false;
  double consumedAcceleration = 0.0;
  double targetPhaseCycles = 0.0;
  double prevTargetDopHz = 0.0;
  for (uint64_t seq = 1; seq <= 16; ++seq) {
    Map<std::complex<double>> phase(rows, cols);
    for (uint32_t c = 0; c < cols; ++c) phase.delay.push_back(int(c));
    for (uint32_t r = 0; r < rows; ++r) phase.doppler.push_back((int(r) - 12) * 2.0); // 2 Hz/bin -> +4 Hz/s for +1 bin/CPI
    // Non-coherent background across CPIs (NC power ~1.0, coherent-8 residual ~0.04).
    const std::complex<double> bg = std::polar(0.98, twoPi * (double(seq) * 0.375)) + 0.15;
    for (auto& row : phase.data) for (auto& v : row) v = bg;
    const uint32_t targetRow = uint32_t(2u + seq); // seq=1..16 -> row=3..18
    const double targetDopHz = (int(targetRow) - 12) * 2.0;
    if (seq > 1) targetPhaseCycles += 0.5 * (prevTargetDopHz + targetDopHz) * cfg.cpiSeconds;
    prevTargetDopHz = targetDopHz;
    // Strong on prior CPIs 1..8 so ordinary track confirms and freezes causal cohort at seq=8;
    // faded on CPIs 9..16 (amp=1.70 -> NC8 ratio ~2.9 << 1e-4 threshold, coherent-8 ratio >> 100)
    // so at seq=16 all ordinary passes miss and only the single-lane continuation callback recovers the track!
    const double amp = (seq <= 8) ? 14.0 : 1.70;
    phase.data[targetRow][32] = std::polar(amp, twoPi * targetPhaseCycles);
    phase.set_metrics();

    auto map = std::make_unique<Map<std::complex<double>>>(phase);
    const Position pos{7u, (seq - 1u) * hopSamples, seq * hopSamples, seq * 500u, true};
    detection::CoherentIntegrationInput cohIn{&phase, nullptr, std::complex<double>{1.0, 0.0}, sampleRate};
    cohIn.referenceConditioningIdentity = "single-lane-chirp-e2e-v1";

    auto out = stages.process(map, pos, true, {}, nullptr, {}, nullptr, nullptr, &cohIn, true);
    REQUIRE(out.tracks != nullptr);
    if (seq == 8) {
      REQUIRE(out.tracks->get_n() >= 1);
      bool haveActive = false;
      for (uint64_t ti = 0; ti < out.tracks->get_n(); ++ti)
        if (out.tracks->get_state(ti) == "ACTIVE") haveActive = true;
      REQUIRE(haveActive);
      REQUIRE(out.integration);
      REQUIRE(out.integration->coherent);
      CHECK(out.integration->coherent->causalFrozen > 0);
    }
    if (seq == 16) {
      REQUIRE(out.integration);
      REQUIRE(out.integration->coherent);
      REQUIRE(out.integration->coherent->causalAccepted >= 1);
      REQUIRE(out.integration->coherent->causalConsumed.size() >= 1);
      const std::string consumedId = out.integration->coherent->causalConsumed.front().id;
      bool sawConsumedMeas = false;
      for (const auto& cm : out.integration->coherent->causalMeasurements)
        if (std::string(cm.fate) == "consumed") sawConsumedMeas = true;
      CHECK(sawConsumedMeas);
      for (uint64_t ti = 0; ti < out.tracks->get_n(); ++ti) {
        if (out.tracks->get_id(ti) == consumedId) {
          CHECK(out.tracks->get_current_source(ti) == Track::Source::detector);
          consumedAtDue = true;
          consumedAcceleration = out.tracks->get_acceleration(ti);
          break;
        }
      }
    }
  }
  REQUIRE(consumedAtDue);
  // +1 Doppler bin (2 Hz) per 0.5 s CPI => +4.0 Hz/s measured coherent chirp rate.
  CHECK(consumedAcceleration == Catch::Approx(4.0).margin(1e-6));
}

TEST_CASE("RadarBank multi-channel coherent produces identical sequences, evidence, and tracks across 1-at-a-time, 2-at-a-time batched, and pipelined delivery",
    "[dsp-wiring][multi-channel-coherent][astra-1]")
{
  using namespace blah2;
  constexpr uint32_t fs = 20000u;
  constexpr uint32_t cpiSamples = 2000u; // 0.1 s CPI
  constexpr std::size_t totalCpis = 12;
  constexpr double twoPi = 6.283185307179586476925286766559;

  std::vector<iq::SignalDefinition> defs{
    {"co0", 509000000ULL, 10000u, fs, 16},
    {"co1", 521000000ULL, 10000u, fs, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{-34.9, 138.6, 500.0};
  defs[1].transmitterLocation = std::array<double, 3>{-34.9, 138.6, 500.0};

  // Pre-synthesize identical raw IQ for all CPIs on both lanes (deterministic PRNG).
  std::vector<std::vector<std::vector<std::complex<float>>>> laneRef(2,
    std::vector<std::vector<std::complex<float>>>(totalCpis, std::vector<std::complex<float>>(cpiSamples)));
  std::vector<std::vector<std::vector<std::complex<float>>>> laneSurv(2,
    std::vector<std::vector<std::complex<float>>>(totalCpis, std::vector<std::complex<float>>(cpiSamples)));
  uint64_t rng = 0x517cc1b727220a95ULL;
  auto nextGauss = [&]() -> double {
    double s = 0.0;
    for (int k = 0; k < 6; ++k) {
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      s += double((rng >> 11) & 0x1fffffULL) / double(0x200000ULL) - 0.5;
    }
    return s;
  };
  for (std::size_t li = 0; li < 2; ++li) {
    const double freqRatio = double(defs[li].frequencyHz) / double(defs[0].frequencyHz);
    const double targetDopHz = 30.0 * freqRatio;
    for (std::size_t c = 0; c < totalCpis; ++c) {
      // Strong target on CPIs 0..7 to build ordinary track & freeze continuations;
      // weakened on CPIs 8..11 to exercise continuation evaluation across schedules.
      const double targetAmp = (c < 8) ? 0.25 : 0.04;
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        const uint64_t globalSample = uint64_t(c) * cpiSamples + n;
        const double t = double(globalSample) / double(fs);
        const std::complex<double> r{nextGauss(), nextGauss()};
        laneRef[li][c][n] = {float(r.real()), float(r.imag())};
        std::complex<double> y = 2.0 * r + std::complex<double>{0.02 * nextGauss(), 0.02 * nextGauss()};
        if (n >= 8u) {
          y += targetAmp * std::polar(1.0, twoPi * targetDopHz * t) *
               std::complex<double>(laneRef[li][c][n - 8u]);
        }
        laneSurv[li][c][n] = {float(y.real()), float(y.imag())};
      }
    }
  }

  struct FrameDigest {
    std::string id;
    uint64_t firstSample = 0, endSample = 0;
    std::string detHash, trkHash;
    uint64_t associations = 0, initiated = 0, independentCredits = 0;
  };

  auto runSchedule = [&](int mode) {
    auto cfg = smallLaneConfig();
    cfg.accelerationMode = "cpu";
    cfg.stages.clutter = true;
    cfg.stages.detection = true;
    cfg.stages.tracking = true;
    cfg.advanced.detectorIntegrationCpis = 1;
    cfg.trackerM = 2;
    cfg.trackerN = 17;
    cfg.trackerDelete = 16;
    cfg.multiChannelCoherent.enabled = true;
    cfg.multiChannelCoherent.causalContinuationHybrid = true;
    cfg.multiChannelCoherent.hybridSegmentMode = "4x2_fsearch";
    cfg.multiChannelCoherent.colocatedCueing = true;
    cfg.multiChannelCoherent.priorDepth = 4;

    pipeline::RadarBank bank(fs, 2, defs, cfg);
    std::map<std::pair<std::string, uint64_t>, FrameDigest> digests;
    auto record = [&](const std::vector<pipeline::RadarFrame>& frames) {
      for (const auto& f : frames) {
        REQUIRE(f.detections != nullptr);
        REQUIRE(f.tracks != nullptr);
        FrameDigest d;
        d.id = f.illuminatorId;
        d.firstSample = f.firstInputSample;
        d.endSample = f.endInputSample;
        d.detHash = f.detections->primary_sha256();
        d.trkHash = f.tracks->primary_sha256();
        d.associations = f.trackerDiagnostics.associations;
        d.initiated = f.trackerDiagnostics.initiated;
        d.independentCredits = f.trackerDiagnostics.independentCredits;
        REQUIRE(digests.emplace(std::make_pair(d.id, d.firstSample), std::move(d)).second);
      }
    };

    auto makeBlocks = [&](std::size_t startCpi, std::size_t countCpis) {
      std::vector<iq::SignalBlock> blks;
      for (std::size_t li = 0; li < 2; ++li) {
        iq::SignalBlock b;
        b.id = defs[li].id;
        b.frequencyHz = defs[li].frequencyHz;
        b.samples.firstInputSample = uint64_t(startCpi) * cpiSamples;
        b.samples.hasFirstInputSample = true;
        b.samples.inputSamplesPerOutput = 1;
        std::vector<std::complex<float>> refCat, survCat;
        refCat.reserve(countCpis * cpiSamples);
        survCat.reserve(countCpis * cpiSamples);
        for (std::size_t c = startCpi; c < startCpi + countCpis; ++c) {
          refCat.insert(refCat.end(), laneRef[li][c].begin(), laneRef[li][c].end());
          survCat.insert(survCat.end(), laneSurv[li][c].begin(), laneSurv[li][c].end());
        }
        b.samples.channels = {std::move(refCat), std::move(survCat)};
        blks.push_back(std::move(b));
      }
      return blks;
    };

    if (mode == 0) {
      // (a) 1-at-a-time synchronous
      for (std::size_t c = 0; c < totalCpis; ++c)
        record(bank.process(makeBlocks(c, 1)));
    } else if (mode == 1) {
      // (b) 2-at-a-time batched
      for (std::size_t c = 0; c < totalCpis; c += 2)
        record(bank.process(makeBlocks(c, 2)));
    } else {
      // (c) pipelined + drain
      for (std::size_t c = 0; c < totalCpis; ++c)
        record(bank.processPipelined(makeBlocks(c, 1)));
      record(bank.drain());
    }
    return digests;
  };

  const auto sync1 = runSchedule(0);
  const auto batch2 = runSchedule(1);
  const auto pipe = runSchedule(2);

  REQUIRE(sync1.size() == totalCpis * 2);
  REQUIRE(batch2.size() == sync1.size());
  REQUIRE(pipe.size() == sync1.size());
  for (const auto& [key, ref] : sync1) {
    CAPTURE(key.first, key.second);
    REQUIRE(batch2.count(key) == 1);
    REQUIRE(pipe.count(key) == 1);
    const auto& b = batch2.at(key);
    const auto& p = pipe.at(key);
    CHECK(b.endSample == ref.endSample);
    CHECK(p.endSample == ref.endSample);
    CHECK(b.detHash == ref.detHash);
    CHECK(p.detHash == ref.detHash);
    CHECK(b.trkHash == ref.trkHash);
    CHECK(p.trkHash == ref.trkHash);
    CHECK(b.associations == ref.associations);
    CHECK(p.associations == ref.associations);
    CHECK(b.initiated == ref.initiated);
    CHECK(p.initiated == ref.initiated);
    CHECK(b.independentCredits == ref.independentCredits);
    CHECK(p.independentCredits == ref.independentCredits);
  }
}

TEST_CASE("coherentFusion without opt-in refuses uncalibrated per-cell selected beams in MultiChannelCoherentCombiner",
    "[dsp-wiring][multi-channel-coherent][recheck-6]")
{
  using namespace blah2;
  constexpr uint32_t fs = 40000u;
  constexpr uint32_t outRate = 20000u;
  constexpr uint32_t cpiSamples = 2000u;

  std::vector<iq::SignalDefinition> lanes{
    {"co0", 100000000ULL, 10000u, outRate, 16},
    {"co1", 101000000ULL, 10000u, outRate, 16}
  };
  lanes[0].transmitterLocation = std::array<double, 3>{40.0, -74.9, 150.0};
  lanes[1].transmitterLocation = std::array<double, 3>{40.0, -74.9, 150.0};

  auto makeCfg = [&](bool allowUncalibrated) {
    auto cfg = smallLaneConfig();
    cfg.accelerationMode = "cpu";
    cfg.dopplerMin = -100;
    cfg.dopplerMax = 100;
    cfg.clutterDelayMin = -2;
    cfg.clutterDelayMax = 4;
    cfg.arrayReference = true;
    cfg.referenceChannels = cfg.surveillanceChannels = {0, 1, 2};
    cfg.reference.analysisSamples = 512;
    cfg.reference.analysisInterval = 1;
    cfg.reference.covarianceSmoothing = 0;
    cfg.laneWorkers = 1;
    cfg.advanced.surveillanceFusionMode = "coherent_beam_bank";
    cfg.coherentFusion = CoherentBeamBank::Config{100000000, 12,
      {{{.2, 0, 0}}, {{-.1, .1732050808, 0}}, {{-.1, -.1732050808, 0}}}, 0, 0, {}, {}};
    cfg.manifoldIdentity.receiverLocation = {40.0, -75.0, 100.0};
    cfg.manifoldIdentity.xAxisBearingDeg = 15.0;
    cfg.multiChannelCoherent.enabled = true;
    cfg.multiChannelCoherent.integrationDepth = 2;
    cfg.multiChannelCoherent.allowUncalibratedSelectedBeam = allowUncalibrated;
    return cfg;
  };

  auto runWith = [&](bool allowUncalibrated) {
    pipeline::RadarBank bank(fs, 3, lanes, makeCfg(allowUncalibrated));
    std::vector<pipeline::RadarFrame> lastFrames;
    for (uint32_t cpi = 0; cpi < 3; ++cpi) {
      auto b0 = signal("co0", 100000000, outRate, 2, 3, cpiSamples, 8, 30, 41 + cpi);
      auto b1 = signal("co1", 101000000, outRate, 2, 3, cpiSamples, 8, 30, 81 + cpi);
      b0.samples.firstInputSample = uint64_t(cpi) * cpiSamples * 2u;
      b0.samples.hasFirstInputSample = true;
      b1.samples.firstInputSample = uint64_t(cpi) * cpiSamples * 2u;
      b1.samples.hasFirstInputSample = true;
      lastFrames = bank.process({std::move(b0), std::move(b1)},
        pipeline::LiveTemporalIdentity{1000u + cpi * 100u, 1u, true, {0.0, 0.0, 0.0}, cpi + 1u});
      REQUIRE(lastFrames.size() == 2);
      for (const auto& f : lastFrames) {
        CHECK(f.coherentInputSelectedBeamNotExactF);
      }
    }
    return std::make_pair(bank.combinerAvailableCpis(), std::move(lastFrames));
  };

  // Default (allowUncalibratedSelectedBeam == false): must refuse exact-F admission.
  auto [refusedCpis, refusedFrames] = runWith(false);
  REQUIRE(refusedCpis.size() == 1);
  CHECK(refusedCpis[0] == 0u);
  for (const auto& f : refusedFrames) {
    CHECK(f.coLocatedCoherentDetections.empty());
    CHECK(f.coherentSearchSpaceCells == 0u);
  }

  // Explicit opt-in (allowUncalibratedSelectedBeam == true): admits experimental selected-beam snapshots
  // (integrationDepth == 2 caps combiner history depth at 2 CPIs).
  auto [optInCpis, optInFrames] = runWith(true);
  REQUIRE(optInCpis.size() == 1);
  CHECK(optInCpis[0] == 2u);
  (void)optInFrames;
}

TEST_CASE("Duplicate cue injection leaves existing ordinary detection SNR and evidence unchanged",
    "[dsp-wiring][multi-channel-coherent][recheck-8]")
{
  using namespace blah2;
  pipeline::RadarFrame frame;
  auto map = std::make_shared<Map<std::complex<double>>>(5, 64);
  map->doppler = {-4.0, -2.0, 0.0, 2.0, 4.0};
  frame.map = map;

  Detection::Evidence ordEv{};
  ordEv.epoch = 3;
  ordEv.newestSequence = 12;
  ordEv.depth = 1;
  ordEv.bank = 0;
  ordEv.sequences[0] = 12;

  auto ordDet = std::make_unique<Detection>(
    std::vector<double>{20.0},
    std::vector<double>{40.0},
    std::vector<double>{8.0});
  ordDet->set_evidence({ordEv});
  ordDet->set_evidence_identity(3, 12);
  frame.detections = std::move(ordDet);

  Detection::Evidence sparseCueEv{};
  sparseCueEv.epoch = 3;
  sparseCueEv.newestSequence = 12;
  sparseCueEv.depth = 7;
  sparseCueEv.bank = 7;
  sparseCueEv.sequences = {12, 11, 9, 8, 7, 6, 5, 0};
  REQUIRE(Detection::valid_evidence(sparseCueEv));

  // Cue 0 coincides with ordinary detection (within delay/Doppler tolerance) with higher 14 dB SNR.
  // Cue 1 is well separated and must be appended additively.
  std::vector<std::tuple<double, double, double, Detection::Evidence>> cues{
    {20.5, 41.0, 14.0, sparseCueEv},
    {45.0, -35.0, 14.0, sparseCueEv}
  };
  pipeline::injectCueDetections(frame, 3, 12, cues);

  REQUIRE(frame.detections != nullptr);
  REQUIRE(frame.detections->get_nDetections() == 2);
  // Existing ordinary detection must stay completely unchanged (8 dB stays 8 dB, bank 0 stays bank 0).
  CHECK(frame.detections->get_delay()[0] == Catch::Approx(20.0));
  CHECK(frame.detections->get_doppler()[0] == Catch::Approx(40.0));
  CHECK(frame.detections->get_snr()[0] == Catch::Approx(8.0));
  REQUIRE(frame.detections->get_evidence().size() == 2);
  CHECK(frame.detections->get_evidence()[0].bank == 0u);
  CHECK(frame.detections->get_evidence()[0].depth == 1u);
  // Distinct cue appended with its sparse coherent evidence intact.
  CHECK(frame.detections->get_delay()[1] == Catch::Approx(45.0));
  CHECK(frame.detections->get_doppler()[1] == Catch::Approx(-35.0));
  CHECK(frame.detections->get_snr()[1] == Catch::Approx(14.0));
  CHECK(frame.detections->get_evidence()[1].bank == 7u);
  CHECK(frame.detections->get_evidence()[1].depth == 7u);
  REQUIRE_NOTHROW(frame.detections->to_calibration_evidence_json(12000));
}

TEST_CASE("Missing auxiliary snapshot in co-located group cannot emit duplicate 3D cue gate batch",
    "[dsp-wiring][multi-channel-coherent][recheck-7]")
{
  using namespace blah2;
  using CueTracker = integration::ConfirmedMultisiteCueTracker;
  using Combiner = integration::MultiChannelCoherentCombiner;

  constexpr uint32_t fs = 2000000u;
  constexpr double cpiSeconds = 0.1; // 100 ms CPI -> 200000 samples, 0.15 km/bin, 10 Hz/bin
  constexpr uint32_t cpiSamples = 200000u;
  constexpr double twoPi = 6.283185307179586476925286766559;

  const std::array<double, 3> rxLoc{-34.9, 138.6, 50.0};
  // 4 distinct towers: group 0 has 2 co-located lanes (t0a, t0b), groups 1..3 have 1 lane each.
  std::vector<iq::SignalDefinition> defs{
    {"t0a", 509000000ULL, 1000000u, fs, 16},
    {"t0b", 521000000ULL, 1000000u, fs, 16},
    {"t1",  533000000ULL, 1000000u, fs, 16},
    {"t2",  545000000ULL, 1000000u, fs, 16},
    {"t3",  557000000ULL, 1000000u, fs, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{-34.855, 138.600, 500.0};
  defs[1].transmitterLocation = std::array<double, 3>{-34.855, 138.600, 500.0};
  defs[2].transmitterLocation = std::array<double, 3>{-34.900, 138.655, 500.0};
  defs[3].transmitterLocation = std::array<double, 3>{-34.900, 138.545, 500.0};
  defs[4].transmitterLocation = std::array<double, 3>{-34.945, 138.600, 500.0};

  // Physical 3D target visible to towers 1, 2, 3 (absent on tower 0 so group 0 receives 3D cues).
  const std::array<double, 3> p0Enu{1.2, 1.5, 2.5};
  const std::array<double, 3> vEnu{0.08, -0.06, 0.0};

  auto cfg = smallLaneConfig();
  cfg.accelerationMode = "cpu";
  cfg.cpiSeconds = cpiSeconds;
  cfg.delayMin = -2;
  cfg.delayMax = 70;
  cfg.dopplerMin = -300;
  cfg.dopplerMax = 300;
  cfg.clutterDelayMin = -2;
  cfg.clutterDelayMax = 3;
  cfg.stages.clutter = true;
  cfg.stages.detection = true;
  cfg.stages.tracking = true;
  cfg.guardCells = 2;
  cfg.trainingCells = 8;
  cfg.minimumDelay = 2;
  cfg.minimumDopplerHz = 10.0;
  cfg.centroidRadius = 2;
  cfg.pfa = 1e-5;
  cfg.trackerM = 2;
  cfg.trackerN = 17;
  cfg.trackerDelete = 16;
  cfg.trackerMinimumSnrDb = 5.0;
  cfg.advanced.detectorIntegrationCpis = 1;
  cfg.manifoldIdentity.receiverLocation = rxLoc;
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  cfg.multiChannelCoherent.hybridSegmentMode = "4x2";
  cfg.multiChannelCoherent.colocatedCueing = true;
  cfg.multiChannelCoherent.crossTower3dCueing = true;
  cfg.multiChannelCoherent.crossTower3dCueingPfaFraction = 0.05;
  cfg.multiChannelCoherent.crossTower3dGateDelayKm = 2.0;
  cfg.multiChannelCoherent.crossTower3dGateDopplerHz = 20.0;
  cfg.multiChannelCoherent.priorDepth = 4;

  pipeline::RadarBank bank(fs, 2, defs, cfg);

  uint64_t rng = 0x243f6a8885a308d3ULL;
  auto nextGauss = [&]() -> double {
    double s = 0.0;
    for (int k = 0; k < 6; ++k) {
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      s += double((rng >> 11) & 0x1fffffULL) / double(0x200000ULL) - 0.5;
    }
    return s;
  };

  auto makeCpiBlocks = [&](uint32_t cpi, bool includeT0b) {
    const double tMid = (double(cpi) + 0.5) * cpiSeconds;
    const std::array<double, 3> pNow{
      p0Enu[0] + vEnu[0] * tMid,
      p0Enu[1] + vEnu[1] * tMid,
      p0Enu[2] + vEnu[2] * tMid};
    std::vector<iq::SignalBlock> blks;
    for (std::size_t li = 0; li < defs.size(); ++li) {
      iq::SignalBlock b;
      b.id = defs[li].id;
      b.frequencyHz = defs[li].frequencyHz;
      b.samples.firstInputSample = uint64_t(cpi) * cpiSamples;
      b.samples.hasFirstInputSample = true;
      b.samples.inputSamplesPerOutput = 1;
      std::vector<std::complex<float>> ref(cpiSamples), surv(cpiSamples);
      if (li == 1 && !includeT0b) {
        // Zero reference rejects clutter on auxiliary lane t0b -> missing auxiliary snapshot for group 0!
        b.samples.channels = {std::move(ref), std::move(surv)};
        blks.push_back(std::move(b));
        continue;
      }
      const bool hasTarget = (li >= 2);
      const auto txEnu = CueTracker::wgs84ToEnuKm(rxLoc, *defs[li].transmitterLocation);
      const auto hyp = CueTracker::projectState(pNow, vEnu, txEnu, 0.0);
      const double binKm = Combiner::kSpeedOfLightKmS / double(fs);
      const double kmSPerHz = Combiner::kSpeedOfLightKmS / double(defs[li].frequencyHz);
      const int delayBin = std::max(4, std::min(60, int(std::llround(hyp.excessKm / binKm))));
      const double dopHz = -hyp.rangeRateKmS / kmSPerHz;
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        const std::complex<double> r{nextGauss(), nextGauss()};
        ref[n] = {float(r.real()), float(r.imag())};
        std::complex<double> y = 2.0 * r + std::complex<double>{0.05 * nextGauss(), 0.05 * nextGauss()};
        if (hasTarget && n >= uint32_t(delayBin)) {
          const double t = double(uint64_t(cpi) * cpiSamples + n) / double(fs);
          y += 0.03 * std::polar(1.0, twoPi * dopHz * t) *
               std::complex<double>(ref[n - uint32_t(delayBin)]);
        }
        surv[n] = {float(y.real()), float(y.imag())};
      }
      b.samples.channels = {std::move(ref), std::move(surv)};
      blks.push_back(std::move(b));
    }
    return blks;
  };

  // Run initial CPIs with all 5 lanes so towers 1, 2, 3 confirm 3D track and cue group 0.
  std::size_t scheduledBeforeGap = 0;
  uint32_t cpi = 0;
  for (; cpi < 12; ++cpi) {
    auto frames = bank.process(makeCpiBlocks(cpi, true),
      pipeline::LiveTemporalIdentity{1000u + uint64_t(cpi) * 100u, 1u, true, {0.0, 0.0}, cpi + 1u});
    REQUIRE(frames.size() == 5);
    const auto counts = bank.pending3dCueCounts();
    REQUIRE(counts.size() == 4);
    if (counts[0] > 0) {
      scheduledBeforeGap = counts[0];
      ++cpi;
      break;
    }
  }
  REQUIRE(scheduledBeforeGap > 0);

  // Next CPI: zero-reference auxiliary lane t0b in group 0 so its clutter rejects!
  // Group 0 cannot push a cohort, so groupPushed[0] == false and last3dCueFrozen guard
  // MUST prevent a duplicate 3D batch even though towers 1..3 advance cleanly.
  auto gapFrames = bank.process(makeCpiBlocks(cpi, false),
    pipeline::LiveTemporalIdentity{1000u + uint64_t(cpi) * 100u, 1u, true, {0.0, 0.0}, cpi + 1u});
  REQUIRE(gapFrames.size() == 4);
  const auto countsDuringGap = bank.pending3dCueCounts();
  REQUIRE(countsDuringGap.size() == 4);
  CHECK(countsDuringGap[0] == scheduledBeforeGap);
}

TEST_CASE("coherentFusion with allowUncalibratedSelectedBeam=false preserves ordinary and single-lane causalV2 PFA budget",
    "[dsp-wiring][multi-channel-coherent][recheck-6]")
{
  using namespace blah2;
  constexpr uint32_t fs = 40000u;
  constexpr uint32_t outRate = 20000u;
  constexpr uint32_t cpiSamples = 2000u;

  std::vector<iq::SignalDefinition> lanes{
    {"co0", 100000000ULL, 10000u, outRate, 16},
    {"co1", 101000000ULL, 10000u, outRate, 16}
  };
  lanes[0].transmitterLocation = std::array<double, 3>{40.0, -74.9, 150.0};
  lanes[1].transmitterLocation = std::array<double, 3>{40.0, -74.9, 150.0};

  auto makeBaseCfg = [&](bool enableMccHybrid, bool enableCausalV2) {
    auto cfg = smallLaneConfig();
    cfg.accelerationMode = "cpu";
    cfg.pfa = 1e-4;
    cfg.dopplerMin = -100;
    cfg.dopplerMax = 100;
    cfg.clutterDelayMin = -2;
    cfg.clutterDelayMax = 4;
    cfg.stages.clutter = true;
    cfg.stages.detection = true;
    cfg.stages.tracking = true;
    cfg.arrayReference = true;
    cfg.referenceChannels = cfg.surveillanceChannels = {0, 1, 2};
    cfg.reference.analysisSamples = 512;
    cfg.reference.analysisInterval = 1;
    cfg.reference.covarianceSmoothing = 0;
    cfg.laneWorkers = 1;
    cfg.trackerM = 2;
    cfg.trackerN = 17;
    cfg.trackerDelete = 16;
    cfg.advanced.surveillanceFusionMode = "coherent_beam_bank";
    cfg.advanced.trackBeforeDetect = enableCausalV2;
    cfg.advanced.detectorIntegrationCpis = enableCausalV2 ? 8u : 1u;
    cfg.advanced.coherentIntegration.enabled = enableCausalV2;
    cfg.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
    cfg.coherentFusion = CoherentBeamBank::Config{100000000, 12,
      {{{.2, 0, 0}}, {{-.1, .1732050808, 0}}, {{-.1, -.1732050808, 0}}}, 0, 0, {}, {}};
    cfg.manifoldIdentity.receiverLocation = {40.0, -75.0, 100.0};
    cfg.manifoldIdentity.xAxisBearingDeg = 15.0;
    cfg.multiChannelCoherent.enabled = enableMccHybrid;
    cfg.multiChannelCoherent.causalContinuationHybrid = enableMccHybrid;
    cfg.multiChannelCoherent.colocatedCueing = enableMccHybrid;
    cfg.multiChannelCoherent.crossTower3dCueing = enableMccHybrid;
    cfg.multiChannelCoherent.allowUncalibratedSelectedBeam = false;
    return cfg;
  };

  // (1) With causalContinuationV2 + coherentFusion + multiChannelCoherent hybrid
  //     and allowUncalibratedSelectedBeam=false: combiner stays at 0 CPIs and
  //     single-lane causalContinuationV2 keeps its exact plan, PFA budget, and outputs.
  {
    pipeline::RadarBank baseline(fs, 3, lanes, makeBaseCfg(false, true));
    pipeline::RadarBank gated(fs, 3, lanes, makeBaseCfg(true, true));
    for (uint32_t cpi = 0; cpi < 9; ++cpi) {
      auto b0a = signal("co0", 100000000, outRate, 2, 3, cpiSamples, 8, 30, 41 + cpi);
      auto b1a = signal("co1", 101000000, outRate, 2, 3, cpiSamples, 8, 30, 81 + cpi);
      b0a.samples.firstInputSample = uint64_t(cpi) * cpiSamples * 2u;
      b0a.samples.hasFirstInputSample = true;
      b1a.samples.firstInputSample = uint64_t(cpi) * cpiSamples * 2u;
      b1a.samples.hasFirstInputSample = true;
      auto b0b = b0a;
      auto b1b = b1a;
      const pipeline::LiveTemporalIdentity id{1000u + cpi * 100u, 1u, true, {0.0, 0.0, 0.0}, cpi + 1u};
      auto baseFrames = baseline.process({std::move(b0a), std::move(b1a)}, id);
      auto gatedFrames = gated.process({std::move(b0b), std::move(b1b)}, id);
      REQUIRE(baseFrames.size() == 2);
      REQUIRE(gatedFrames.size() == 2);
      for (std::size_t i = 0; i < 2; ++i) {
        CHECK(gatedFrames[i].coherentInputSelectedBeamNotExactF);
        CHECK(gatedFrames[i].resolvedProductPlan == baseFrames[i].resolvedProductPlan);
        REQUIRE(baseFrames[i].detectorIntegration.has_value());
        REQUIRE(gatedFrames[i].detectorIntegration.has_value());
        REQUIRE(baseFrames[i].detectorIntegration->coherent != nullptr);
        REQUIRE(gatedFrames[i].detectorIntegration->coherent != nullptr);
        CHECK(gatedFrames[i].detectorIntegration->coherent->nominalPfa ==
          Catch::Approx(baseFrames[i].detectorIntegration->coherent->nominalPfa).margin(1e-12));
        CHECK(gatedFrames[i].detectorIntegration->coherent->causalFrozen ==
          baseFrames[i].detectorIntegration->coherent->causalFrozen);
        CHECK(gatedFrames[i].detections->primary_sha256() == baseFrames[i].detections->primary_sha256());
        CHECK(gatedFrames[i].tracks->primary_sha256() == baseFrames[i].tracks->primary_sha256());
      }
    }
    const auto avail = gated.combinerAvailableCpis();
    REQUIRE(avail.size() == 1);
    CHECK(avail[0] == 0u);
  }

  // (2) Even with causalContinuationV2 OFF, ordinary detector PFA must remain at
  //     100% of config.pfa (not scaled to 0.75x for an ineligible hybrid combiner).
  {
    pipeline::RadarBank baselineOrd(fs, 3, lanes, makeBaseCfg(false, false));
    pipeline::RadarBank gatedOrd(fs, 3, lanes, makeBaseCfg(true, false));
    auto b0a = signal("co0", 100000000, outRate, 2, 3, cpiSamples, 8, 30, 41);
    auto b1a = signal("co1", 101000000, outRate, 2, 3, cpiSamples, 8, 30, 81);
    b0a.samples.firstInputSample = 0;
    b0a.samples.hasFirstInputSample = true;
    b1a.samples.firstInputSample = 0;
    b1a.samples.hasFirstInputSample = true;
    auto b0b = b0a;
    auto b1b = b1a;
    const pipeline::LiveTemporalIdentity id{1000u, 1u, true, {0.0, 0.0, 0.0}, 1u};
    auto baseFrames = baselineOrd.process({std::move(b0a), std::move(b1a)}, id);
    auto gatedFrames = gatedOrd.process({std::move(b0b), std::move(b1b)}, id);
    REQUIRE(baseFrames.size() == 2);
    REQUIRE(gatedFrames.size() == 2);
    for (std::size_t i = 0; i < 2; ++i) {
      CHECK(gatedFrames[i].coherentInputSelectedBeamNotExactF);
      CHECK(gatedFrames[i].resolvedProductPlan == baseFrames[i].resolvedProductPlan);
    }
    const auto avail = gatedOrd.combinerAvailableCpis();
    REQUIRE(avail.size() == 1);
    CHECK(avail[0] == 0u);
  }
}

TEST_CASE("Prior 2x dropped-CPI gap before 3D cue scheduling does not double leadSec or dueSequence",
    "[dsp-wiring][multi-channel-coherent][recheck-7]")
{
  using namespace blah2;
  using CueTracker = integration::ConfirmedMultisiteCueTracker;
  using Combiner = integration::MultiChannelCoherentCombiner;

  // Unit check of resolveFuture3dCueSchedule across 1x nominal vs 2x / 3x dropped-CPI gaps.
  {
    constexpr uint32_t fs = 2000000u;
    constexpr double cpiSeconds = 0.1;
    constexpr uint64_t span = 200000u;
    constexpr uint32_t depth = 8u;
    const auto nominal = pipeline::resolveFuture3dCueSchedule(span, span, fs, cpiSeconds, depth);
    const auto gap2x = pipeline::resolveFuture3dCueSchedule(span, 2u * span, fs, cpiSeconds, depth);
    const auto gap3x = pipeline::resolveFuture3dCueSchedule(span, 3u * span, fs, cpiSeconds, depth);
    CHECK(nominal.nominalHopSamples == span);
    CHECK(nominal.freshCpis == 1u);
    CHECK(nominal.dueOffsetCpis == depth);
    CHECK(nominal.leadSec == Catch::Approx(0.8).margin(1e-12));
    CHECK(gap2x.nominalHopSamples == nominal.nominalHopSamples);
    CHECK(gap2x.freshCpis == 1u);
    CHECK(gap2x.dueOffsetCpis == depth);
    CHECK(gap2x.leadSec == Catch::Approx(nominal.leadSec).margin(1e-12));
    CHECK(gap3x.nominalHopSamples == nominal.nominalHopSamples);
    CHECK(gap3x.freshCpis == 1u);
    CHECK(gap3x.dueOffsetCpis == depth);
    CHECK(gap3x.leadSec == Catch::Approx(nominal.leadSec).margin(1e-12));
  }

  // End-to-end RadarBank verification: a 2x gap on group 0 right before 3D cue
  // scheduling must produce the exact same dueSequence and nominal leadSec projection.
  constexpr uint32_t fs = 2000000u;
  constexpr double cpiSeconds = 0.1;
  constexpr uint32_t cpiSamples = 200000u;
  constexpr double twoPi = 6.283185307179586476925286766559;

  const std::array<double, 3> rxLoc{-34.9, 138.6, 50.0};
  std::vector<iq::SignalDefinition> defs{
    {"t0a", 509000000ULL, 1000000u, fs, 16},
    {"t0b", 521000000ULL, 1000000u, fs, 16},
    {"t1",  533000000ULL, 1000000u, fs, 16},
    {"t2",  545000000ULL, 1000000u, fs, 16},
    {"t3",  557000000ULL, 1000000u, fs, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{-34.855, 138.600, 500.0};
  defs[1].transmitterLocation = std::array<double, 3>{-34.855, 138.600, 500.0};
  defs[2].transmitterLocation = std::array<double, 3>{-34.900, 138.655, 500.0};
  defs[3].transmitterLocation = std::array<double, 3>{-34.900, 138.545, 500.0};
  defs[4].transmitterLocation = std::array<double, 3>{-34.945, 138.600, 500.0};

  const std::array<double, 3> p0Enu{1.2, 1.5, 2.5};
  const std::array<double, 3> vEnu{0.12, -0.09, 0.0};

  auto makeCfg = [&]() {
    auto cfg = smallLaneConfig();
    cfg.accelerationMode = "cpu";
    cfg.cpiSeconds = cpiSeconds;
    cfg.delayMin = -2;
    cfg.delayMax = 70;
    cfg.dopplerMin = -300;
    cfg.dopplerMax = 300;
    cfg.clutterDelayMin = -2;
    cfg.clutterDelayMax = 3;
    cfg.stages.clutter = true;
    cfg.stages.detection = true;
    cfg.stages.tracking = true;
    cfg.guardCells = 2;
    cfg.trainingCells = 8;
    cfg.minimumDelay = 2;
    cfg.minimumDopplerHz = 10.0;
    cfg.centroidRadius = 2;
    cfg.pfa = 1e-5;
    cfg.trackerM = 2;
    cfg.trackerN = 17;
    cfg.trackerDelete = 16;
    cfg.trackerMinimumSnrDb = 5.0;
    cfg.advanced.detectorIntegrationCpis = 1;
    cfg.manifoldIdentity.receiverLocation = rxLoc;
    cfg.multiChannelCoherent.enabled = true;
    cfg.multiChannelCoherent.causalContinuationHybrid = true;
    cfg.multiChannelCoherent.hybridSegmentMode = "4x2";
    cfg.multiChannelCoherent.colocatedCueing = true;
    cfg.multiChannelCoherent.crossTower3dCueing = true;
    cfg.multiChannelCoherent.crossTower3dCueingPfaFraction = 0.05;
    cfg.multiChannelCoherent.crossTower3dGateDelayKm = 2.0;
    cfg.multiChannelCoherent.crossTower3dGateDopplerHz = 20.0;
    cfg.multiChannelCoherent.priorDepth = 4;
    return cfg;
  };

  auto buildCpi = [&](uint32_t cpi, bool includeT0b) {
    uint64_t rng = 0x9e3779b97f4a7c15ULL ^ (uint64_t(cpi + 1u) * 0xbf58476d1ce4e5b9ULL);
    auto nextGauss = [&]() -> double {
      double s = 0.0;
      for (int k = 0; k < 6; ++k) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        s += double((rng >> 11) & 0x1fffffULL) / double(0x200000ULL) - 0.5;
      }
      return s;
    };
    const double tMid = (double(cpi) + 0.5) * cpiSeconds;
    const std::array<double, 3> pNow{
      p0Enu[0] + vEnu[0] * tMid,
      p0Enu[1] + vEnu[1] * tMid,
      p0Enu[2] + vEnu[2] * tMid};
    std::vector<iq::SignalBlock> blks;
    for (std::size_t li = 0; li < defs.size(); ++li) {
      iq::SignalBlock b;
      b.id = defs[li].id;
      b.frequencyHz = defs[li].frequencyHz;
      b.samples.firstInputSample = uint64_t(cpi) * cpiSamples;
      b.samples.hasFirstInputSample = true;
      b.samples.inputSamplesPerOutput = 1;
      std::vector<std::complex<float>> ref(cpiSamples), surv(cpiSamples);
      if (li == 1 && !includeT0b) {
        b.samples.channels = {std::move(ref), std::move(surv)};
        blks.push_back(std::move(b));
        continue;
      }
      const bool hasTarget = (li >= 2);
      const auto txEnu = CueTracker::wgs84ToEnuKm(rxLoc, *defs[li].transmitterLocation);
      const auto hyp = CueTracker::projectState(pNow, vEnu, txEnu, 0.0);
      const double binKm = Combiner::kSpeedOfLightKmS / double(fs);
      const double kmSPerHz = Combiner::kSpeedOfLightKmS / double(defs[li].frequencyHz);
      const int delayBin = std::max(4, std::min(60, int(std::llround(hyp.excessKm / binKm))));
      const double dopHz = -hyp.rangeRateKmS / kmSPerHz;
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        const std::complex<double> r{nextGauss(), nextGauss()};
        ref[n] = {float(r.real()), float(r.imag())};
        std::complex<double> y = 2.0 * r + std::complex<double>{0.05 * nextGauss(), 0.05 * nextGauss()};
        if (hasTarget && n >= uint32_t(delayBin)) {
          const double t = double(uint64_t(cpi) * cpiSamples + n) / double(fs);
          y += 0.03 * std::polar(1.0, twoPi * dopHz * t) *
               std::complex<double>(ref[n - uint32_t(delayBin)]);
        }
        surv[n] = {float(y.real()), float(y.imag())};
      }
      b.samples.channels = {std::move(ref), std::move(surv)};
      blks.push_back(std::move(b));
    }
    return blks;
  };

  // First run without any gap to find the exact CPI where group 0 schedules its 3D cue.
  pipeline::RadarBank bankNoGap(fs, 2, defs, makeCfg());
  uint32_t confirmCpi = 0;
  std::vector<pipeline::RadarBank::Pending3dCueSummary> noGapCues;
  for (uint32_t cpi = 0; cpi < 12; ++cpi) {
    auto frames = bankNoGap.process(buildCpi(cpi, true),
      pipeline::LiveTemporalIdentity{1000u + uint64_t(cpi) * 100u, 1u, true, {0.0, 0.0}, cpi + 1u});
    REQUIRE(frames.size() == 5);
    const auto allCues = bankNoGap.pending3dCues();
    REQUIRE(allCues.size() == 4);
    if (!allCues[0].empty()) {
      confirmCpi = cpi;
      noGapCues = allCues[0];
      break;
    }
  }
  REQUIRE(confirmCpi >= 2u);
  REQUIRE_FALSE(noGapCues.empty());

  // Second run: drop group 0's auxiliary lane t0b at (confirmCpi - 1) so group 0
  // sees a 2x inter-CPI hop (latestHopSamples == 2 * spanSamples) right on confirmCpi!
  pipeline::RadarBank bankWithGap(fs, 2, defs, makeCfg());
  for (uint32_t cpi = 0; cpi <= confirmCpi; ++cpi) {
    const bool includeT0b = (cpi != confirmCpi - 1u);
    auto frames = bankWithGap.process(buildCpi(cpi, includeT0b),
      pipeline::LiveTemporalIdentity{1000u + uint64_t(cpi) * 100u, 1u, true, {0.0, 0.0}, cpi + 1u});
    REQUIRE(frames.size() == (includeT0b ? 5u : 4u));
  }
  const auto gapCuesAll = bankWithGap.pending3dCues();
  REQUIRE(gapCuesAll.size() == 4);
  REQUIRE(gapCuesAll[0].size() == noGapCues.size());

  const auto& refCue = noGapCues.front();
  const auto& gapCue = gapCuesAll[0].front();
  CHECK(gapCue.dueSequence == refCue.dueSequence);
  CHECK(gapCue.centerExcessKm == Catch::Approx(refCue.centerExcessKm).margin(1e-9));
  CHECK(gapCue.centerRangeRateKmS == Catch::Approx(refCue.centerRangeRateKmS).margin(1e-9));
  CHECK(gapCue.gateDelayHalfKm == Catch::Approx(refCue.gateDelayHalfKm).margin(1e-9));
  CHECK(gapCue.gateDopplerHalfHz == Catch::Approx(refCue.gateDopplerHalfHz).margin(1e-9));
}

TEST_CASE("Unified duplicate-cue merge tolerance helper matches injectCueDetections at exact boundaries",
    "[dsp-wiring][multi-channel-coherent][recheck-8]")
{
  using namespace blah2;
  // Direct helper checks across explicit dopStepHz and default fallback.
  CHECK(pipeline::isCueDuplicateOfDetection(20.0, 40.0, 22.0, 46.0, 2.0));
  CHECK_FALSE(pipeline::isCueDuplicateOfDetection(20.0, 40.0, 22.001, 40.0, 2.0));
  CHECK_FALSE(pipeline::isCueDuplicateOfDetection(20.0, 40.0, 20.0, 46.001, 2.0));
  CHECK(pipeline::isCueDuplicateOfDetection(20.0, 40.0, 22.0, 55.0, 5.0));
  CHECK_FALSE(pipeline::isCueDuplicateOfDetection(20.0, 40.0, 22.0, 55.001, 5.0));
  CHECK(pipeline::isCueDuplicateOfDetection(20.0, 40.0, 22.0, 46.0, 0.0));
  CHECK_FALSE(pipeline::isCueDuplicateOfDetection(20.0, 40.0, 22.0, 46.001, 0.0));

  Detection::Evidence ordEv{};
  ordEv.epoch = 1;
  ordEv.newestSequence = 10;
  ordEv.depth = 1;
  ordEv.bank = 0;
  ordEv.sequences[0] = 10;

  Detection::Evidence cueEv{};
  cueEv.epoch = 1;
  cueEv.newestSequence = 10;
  cueEv.depth = 2;
  cueEv.bank = 5;
  cueEv.sequences = {10, 9, 0, 0, 0, 0, 0, 0};

  auto checkBoundary = [&](double dopStepHz, double dDelay, double dDop, bool expectDup) {
    pipeline::RadarFrame frame;
    if (dopStepHz > 0.0) {
      auto map = std::make_shared<Map<std::complex<double>>>(3, 64);
      map->doppler = {-dopStepHz, 0.0, dopStepHz};
      frame.map = map;
    }
    auto ordDet = std::make_unique<Detection>(
      std::vector<double>{20.0}, std::vector<double>{40.0}, std::vector<double>{8.0});
    ordDet->set_evidence({ordEv});
    ordDet->set_evidence_identity(1, 10);
    frame.detections = std::move(ordDet);

    std::vector<std::tuple<double, double, double, Detection::Evidence>> cues{
      {20.0 + dDelay, 40.0 + dDop, 14.0, cueEv}
    };
    pipeline::injectCueDetections(frame, 1, 10, cues);
    REQUIRE(frame.detections != nullptr);
    const bool helperDup = pipeline::isCueDuplicateOfDetection(
      20.0, 40.0, 20.0 + dDelay, 40.0 + dDop, dopStepHz);
    CHECK(helperDup == expectDup);
    CHECK(frame.detections->get_nDetections() == (expectDup ? 1u : 2u));
  };

  checkBoundary(2.0, 2.0, 6.0, true);
  checkBoundary(2.0, 2.001, 0.0, false);
  checkBoundary(2.0, 0.0, 6.001, false);
  checkBoundary(5.0, 2.0, 15.0, true);
  checkBoundary(5.0, 2.0, 15.001, false);
  checkBoundary(0.0, 2.0, 6.0, true);
  checkBoundary(0.0, 2.0, 6.001, false);
}

TEST_CASE("CanonicalRadar populates pre-CAF external RFI flags without reading CAF CUT",
    "[dsp-wiring][multi-channel-coherent][recheck-7]")
{
  using namespace blah2;

  // (1) Unit check of PreCafExternalRfiMonitor (baseline warmup, 6x spike, recovery, ATSC dropout).
  {
    pipeline::PreCafExternalRfiMonitor mon;
    for (int i = 0; i < 3; ++i) {
      pipeline::PreCafExternalRfiMonitor::Telemetry t;
      t.hasPrePower = true;
      t.prePowerLinear = 1.0;
      const auto d = mon.observe(t);
      CHECK(d.hasExternalRfiFlag);
      CHECK_FALSE(d.externalRfiCensored);
    }
    // Single 10x burst censored; clean frame immediately un-censored.
    {
      pipeline::PreCafExternalRfiMonitor::Telemetry spike;
      spike.hasPrePower = true;
      spike.prePowerLinear = 10.0;
      const auto d = mon.observe(spike);
      CHECK(d.hasExternalRfiFlag);
      CHECK(d.externalRfiCensored);
    }
    {
      pipeline::PreCafExternalRfiMonitor::Telemetry clean;
      clean.hasPrePower = true;
      clean.prePowerLinear = 1.0;
      const auto d = mon.observe(clean);
      CHECK(d.hasExternalRfiFlag);
      CHECK_FALSE(d.externalRfiCensored);
    }
    // Sustained 10x step: censored for 3 CPIs, then admitted on 4th CPI.
    for (int s = 1; s <= 4; ++s) {
      pipeline::PreCafExternalRfiMonitor::Telemetry step;
      step.hasPrePower = true;
      step.prePowerLinear = 10.0;
      const auto d = mon.observe(step);
      CHECK(d.hasExternalRfiFlag);
      CHECK(d.externalRfiCensored == (s <= 3));
    }
    // ATSC remod dropout without pre-CAF surveillance power (e.g. legacy v1 cache):
    // non-dropout states do not assert complete power-RFI coverage (so fallback
    // censoring can still catch surveillance bursts), while a locked->unlocked
    // dropout explicitly flags externalRfiCensored.
    mon.reset();
    {
      pipeline::PreCafExternalRfiMonitor::Telemetry unlocked;
      unlocked.atscRemodRequested = true;
      unlocked.atscRemodObserved = true;
      unlocked.atscRemodApplied = false;
      unlocked.atscRemodLocked = false;
      const auto d = mon.observe(unlocked);
      CHECK_FALSE(d.hasExternalRfiFlag);
      CHECK_FALSE(d.externalRfiCensored);
    }
    {
      pipeline::PreCafExternalRfiMonitor::Telemetry locked;
      locked.atscRemodRequested = true;
      locked.atscRemodObserved = true;
      locked.atscRemodApplied = true;
      locked.atscRemodLocked = true;
      locked.atscRemodMerDb = 18.0;
      const auto d = mon.observe(locked);
      CHECK_FALSE(d.hasExternalRfiFlag);
      CHECK_FALSE(d.externalRfiCensored);
    }
    {
      pipeline::PreCafExternalRfiMonitor::Telemetry dropped;
      dropped.atscRemodRequested = true;
      dropped.atscRemodObserved = true;
      dropped.atscRemodApplied = false;
      dropped.atscRemodLocked = false;
      dropped.atscRemodMerDb = 6.0;
      const auto d = mon.observe(dropped);
      CHECK(d.hasExternalRfiFlag);
      CHECK(d.externalRfiCensored);
    }
  }

  // (2) End-to-end RadarBank check: pre-CAF surveillance power populates
  //     hasExternalRfiFlag=true and censors a transient time-domain RFI burst
  //     without censoring a strong CAF CUT target at normal pre-CAF power.
  constexpr uint32_t fs = 20000u;
  constexpr uint32_t cpiSamples = 2000u;
  constexpr double twoPi = 6.283185307179586476925286766559;

  std::vector<iq::SignalDefinition> defs{
    {"co0", 509000000ULL, 10000u, fs, 16},
    {"co1", 521000000ULL, 10000u, fs, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{-34.9, 138.6, 500.0};
  defs[1].transmitterLocation = std::array<double, 3>{-34.9, 138.6, 500.0};

  auto cfg = smallLaneConfig();
  cfg.accelerationMode = "cpu";
  cfg.stages.clutter = true;
  cfg.stages.detection = true;
  cfg.stages.tracking = true;
  cfg.advanced.detectorIntegrationCpis = 1;
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  cfg.multiChannelCoherent.censorDegradedCpis = true;
  cfg.multiChannelCoherent.priorDepth = 4;

  pipeline::RadarBank bank(fs, 2, defs, cfg);

  uint64_t rng = 0x123456789abcdef0ULL;
  auto nextGauss = [&]() -> double {
    double s = 0.0;
    for (int k = 0; k < 6; ++k) {
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      s += double((rng >> 11) & 0x1fffffULL) / double(0x200000ULL) - 0.5;
    }
    return s;
  };

  auto makeCpi = [&](uint32_t cpi, double rfiNoiseAmpLane0, double targetEchoAmp) {
    std::vector<iq::SignalBlock> blks;
    for (std::size_t li = 0; li < 2; ++li) {
      iq::SignalBlock b;
      b.id = defs[li].id;
      b.frequencyHz = defs[li].frequencyHz;
      b.samples.firstInputSample = uint64_t(cpi) * cpiSamples;
      b.samples.hasFirstInputSample = true;
      b.samples.inputSamplesPerOutput = 1;
      std::vector<std::complex<float>> ref(cpiSamples), surv(cpiSamples);
      const double extraRfi = (li == 0) ? rfiNoiseAmpLane0 : 0.0;
      for (uint32_t n = 0; n < cpiSamples; ++n) {
        const std::complex<double> r{nextGauss(), nextGauss()};
        ref[n] = {float(r.real()), float(r.imag())};
        std::complex<double> y = 2.0 * r +
          std::complex<double>{(0.05 + extraRfi) * nextGauss(), (0.05 + extraRfi) * nextGauss()};
        if (targetEchoAmp > 0.0 && n >= 10u) {
          const double t = double(uint64_t(cpi) * cpiSamples + n) / double(fs);
          y += targetEchoAmp * std::polar(1.0, twoPi * 30.0 * t) *
               std::complex<double>(ref[n - 10u]);
        }
        surv[n] = {float(y.real()), float(y.imag())};
      }
      b.samples.channels = {std::move(ref), std::move(surv)};
      blks.push_back(std::move(b));
    }
    return blks;
  };

  // CPIs 0..2: establish clean pre-CAF power baseline.
  for (uint32_t cpi = 0; cpi < 3; ++cpi) {
    auto frames = bank.process(makeCpi(cpi, 0.0, 0.0),
      pipeline::LiveTemporalIdentity{1000u + cpi * 100u, 1u, true, {0.0, 0.0}, cpi + 1u});
    REQUIRE(frames.size() == 2);
    for (const auto& f : frames) {
      CHECK(f.coherentExternalRfiFlagAvailable);
      CHECK_FALSE(f.coherentExternalRfiCensored);
    }
  }

  // CPI 3: strong pre-CAF RFI burst on lane 0 (~100x power jump) -> lane 0 censored, lane 1 clean.
  {
    auto frames = bank.process(makeCpi(3, 20.0, 0.0),
      pipeline::LiveTemporalIdentity{1300u, 1u, true, {0.0, 0.0}, 4u});
    REQUIRE(frames.size() == 2);
    CHECK(frames[0].coherentExternalRfiFlagAvailable);
    CHECK(frames[0].coherentExternalRfiCensored);
    CHECK(frames[1].coherentExternalRfiFlagAvailable);
    CHECK_FALSE(frames[1].coherentExternalRfiCensored);
  }

  // CPI 4: back to normal pre-CAF power + strong CAF CUT target -> NOT censored,
  // proving external RFI gate does not read or trigger on CAF CUT power!
  {
    auto frames = bank.process(makeCpi(4, 0.0, 0.50),
      pipeline::LiveTemporalIdentity{1400u, 1u, true, {0.0, 0.0}, 5u});
    REQUIRE(frames.size() == 2);
    for (const auto& f : frames) {
      CHECK(f.coherentExternalRfiFlagAvailable);
      CHECK_FALSE(f.coherentExternalRfiCensored);
    }
  }
  const auto avail = bank.combinerAvailableCpis();
  REQUIRE(avail.size() == 1);
  CHECK(avail[0] == 5u);
}

TEST_CASE("MCC shared-source routing admits online and portable replay while excluding diagnostic/fixed epochs and preserving non-MCC canonical",
    "[dsp-wiring][multi-channel-coherent][routing]")
{
  using namespace blah2;
  auto cfg = smallLaneConfig();
  cfg.accelerationMode = "gpu-resident";
  cfg.residentProductTemplate.emplace();
  cfg.advanced.trackerGpuCapacityConfigured = true;
  cfg.residentMemoryMaximumBytes = 512ULL * 1024ULL * 1024ULL;
  cfg.stages.clutter = cfg.stages.detection = cfg.stages.tracking = true;
  cfg.advanced.trackBeforeDetect = true;
  cfg.advanced.detectorIntegrationCpis = 8;
  cfg.liveCanonicalResidentEligible = true;
  cfg.advanced.coherentIntegration.enabled = true;
  cfg.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;

  // Non-MCC canonical shape remains untouched: refuses causalV2 and admits fixedHypothesisPublicationV1.
  CHECK(pipeline::residentCanonicalShapeEligible(cfg));
  CHECK_THROWS_AS(pipeline::validateResidentCanonicalCoherentPolicy(cfg), std::invalid_argument);
  {
    auto fixedCfg = cfg;
    fixedCfg.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;
    CHECK_NOTHROW(pipeline::validateResidentCanonicalCoherentPolicy(fixedCfg));
    CHECK(pipeline::usesFullResidentCanonicalPipeline(fixedCfg));
  }

  // Enabling MCC with explicit gpu_capacity + 8-CPI + causalV2 exits full-GPU canonical
  // and admits SharedSource BOTH online and on portable file replay.
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  CHECK_FALSE(pipeline::residentCanonicalShapeEligible(cfg));
  CHECK_FALSE(pipeline::usesFullResidentCanonicalPipeline(cfg));
  CHECK_NOTHROW(pipeline::validateResidentCanonicalCoherentPolicy(cfg));

  CHECK(pipeline::mccSharedSourceEligible(cfg, /*offlineReplay=*/false, /*replaySamplePositionAvailable=*/false,
    /*replayQualificationActive=*/false, /*saveMapRequested=*/false, /*complexCutoutRequested=*/false));
  CHECK(pipeline::mccSharedSourceEligible(cfg, /*offlineReplay=*/true, /*replaySamplePositionAvailable=*/true,
    /*replayQualificationActive=*/false, /*saveMapRequested=*/false, /*complexCutoutRequested=*/false));

  // Legacy replay without sample-position provenance must not enter SharedSource.
  CHECK_FALSE(pipeline::mccSharedSourceEligible(cfg, /*offlineReplay=*/true, /*replaySamplePositionAvailable=*/false,
    false, false, false));

  // Dedicated diagnostic, fixed-epoch, observer, export, zero-memory, and coherent-array modes are excluded.
  CHECK_FALSE(pipeline::mccSharedSourceEligible(cfg, true, true, /*replayQualificationActive=*/true, false, false));
  CHECK_FALSE(pipeline::mccSharedSourceEligible(cfg, true, true, false, /*saveMapRequested=*/true, false));
  CHECK_FALSE(pipeline::mccSharedSourceEligible(cfg, true, true, false, false, /*complexCutoutRequested=*/true));
  {
    auto fixedEpoch = cfg;
    fixedEpoch.fixedPublicationSourceEpoch = 1u;
    CHECK_FALSE(pipeline::mccSharedSourceEligible(fixedEpoch, true, true, false, false, false));
  }
  {
    auto parity = cfg;
    parity.replayPrimaryParity = true;
    CHECK_FALSE(pipeline::mccSharedSourceEligible(parity, true, true, false, false, false));
  }
  {
    auto diag = cfg;
    diag.advanced.residentDiagnostics = true;
    CHECK_FALSE(pipeline::mccSharedSourceEligible(diag, false, false, false, false, false));
  }
  {
    auto reqGpu = cfg;
    reqGpu.advanced.coherentIntegration.requireGpuReduction = true;
    CHECK_FALSE(pipeline::mccSharedSourceEligible(reqGpu, true, true, false, false, false));
  }
  {
    auto noMem = cfg;
    noMem.residentMemoryMaximumBytes = 0;
    CHECK_FALSE(pipeline::mccSharedSourceEligible(noMem, false, false, false, false, false));
  }
  {
    auto lcmv = cfg;
    lcmv.advanced.surveillanceFusionMode = "lcmv_beam_bank";
    CHECK_FALSE(pipeline::mccSharedSourceEligible(lcmv, false, false, false, false, false));
  }
}

TEST_CASE("Hybrid MCC supersedes single-lane causalV2 without double-spending or bypassing non-V2 coherent policies",
    "[dsp-wiring][multi-channel-coherent][routing]")
{
  using namespace blah2;
  auto cfg = smallLaneConfig();
  cfg.accelerationMode = "cpu";
  cfg.stages.clutter = cfg.stages.detection = cfg.stages.tracking = true;
  cfg.advanced.trackBeforeDetect = true;
  cfg.advanced.detectorIntegrationCpis = 8;
  cfg.advanced.trackerEnabled = true;
  cfg.trackerM = 2;
  cfg.trackerN = 9;
  cfg.trackerDelete = 7;
  cfg.advanced.coherentIntegration.enabled = true;
  cfg.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  cfg.multiChannelCoherent.hybridSegmentMode = "union_4x2_8x1";

  // Predicate checks: hybrid MCC supersedes causalV2, never non-V2 observation policies.
  CHECK(pipeline::mccHybridSupersedesSingleLaneCausalV2(cfg, true));
  CHECK_FALSE(pipeline::mccHybridSupersedesSingleLaneCausalV2(cfg, false));
  {
    auto obsCfg = cfg;
    obsCfg.offlineReplay = true;
    obsCfg.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::integerObservationV4;
    CHECK_FALSE(pipeline::mccHybridSupersedesSingleLaneCausalV2(obsCfg, true));
    // Unified gpuOrdinaryForMcc predicate must stay false while coherentIntegration.enabled is true.
    CHECK_FALSE(pipeline::usesGpuOrdinaryForMcc(obsCfg, false, false));
  }

  // Incompatible single-lane observers fail closed rather than being silently dropped.
  std::vector<iq::SignalDefinition> defs{
    {"ch1", 509000000ULL, 10000u, 20000u, 16},
    {"ch2", 521000000ULL, 10000u, 20000u, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  defs[1].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  {
    auto dyadic = cfg;
    dyadic.advanced.coherentIntegration.dyadicExpiryObservation = true;
    CHECK_THROWS_AS(pipeline::RadarBank(40000u, 2, defs, dyadic), std::invalid_argument);
  }
  {
    auto pinnedGpu = cfg;
    pinnedGpu.offlineReplay = true;
    pinnedGpu.advanced.coherentIntegration.requireGpuReduction = true;
    CHECK_THROWS_AS(pipeline::RadarBank(40000u, 2, defs, pinnedGpu), std::invalid_argument);
  }

  // RadarBank with causalV2 + hybrid MCC executes cleanly on CPU without single-lane
  // causalV2 double-spending (ordinaryPfaFraction==1.0 on pre-scaled 0.75*pfa lane,
  // and single-lane coherent metrics remain absent because MCC owns the 25% share).
  pipeline::RadarBank bank(40000u, 2, defs, cfg);
  std::vector<iq::SignalBlock> blks;
  for (const auto& d : defs) {
    auto b = dedicated_signal(2000);
    b.id = d.id;
    b.frequencyHz = d.frequencyHz;
    blks.push_back(std::move(b));
  }
  auto frames = bank.process(std::move(blks),
    pipeline::LiveTemporalIdentity{1000, 1, true, {0.0, 0.0}, 1});
  REQUIRE(frames.size() == 2);
  for (const auto& f : frames) {
    REQUIRE(f.detectorIntegration.has_value());
    CHECK(f.detectorIntegration->ordinaryPfaFraction == Catch::Approx(1.0).margin(1e-12));
    CHECK(f.detectorIntegration->coherent == nullptr);
  }
}

TEST_CASE("Overlapped prior finalize eligibility enforces every bank and lane safety invariant",
    "[dsp-wiring][multi-channel-coherent][stream-overlap]")
{
  using namespace blah2::pipeline;

  OverlapFinalizeBankState bank;
  bank.deferProducts = true;
  bank.multiChannelInputEligible = true;
  bank.hasCombinerGroups = true;
  bank.causalContinuationHybrid = true;
  bank.hasProductExecutor = true;
  bank.mccExecutorWorkers = 2u;
  bank.laneCount = 2u;

  OverlapFinalizeLaneState goodLane;
  goodLane.hasSharedDeviceSource = true;
  goodLane.fullResidentCanonical = false;
  goodLane.hasCoherentFusion = false;
  goodLane.hasNativeObserver = false;
  goodLane.hasQualificationObserver = false;
  goodLane.replayPrimaryParity = false;
  goodLane.residentDiagnostics = false;
  goodLane.bearingManifoldRecorder = false;
  goodLane.hasManifoldCalibration = false;
  goodLane.readyProductsEmpty = true;
  goodLane.pendingProductValid = true;
  goodLane.pendingProductReady = true;
  goodLane.completedProductPresent = true;
  goodLane.identityCompatible = true;
  goodLane.contiguousCompleteDeviceInterval = true;
  goodLane.previousEcaReadyIfRequired = true;

  std::vector<OverlapFinalizeLaneState> lanes{goodLane, goodLane};
  REQUIRE(canOverlapPriorFinalize(bank, lanes));

  // Every bank-level precondition is mandatory.
  { auto b = bank; b.deferProducts = false; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }
  { auto b = bank; b.multiChannelInputEligible = false; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }
  { auto b = bank; b.hasCombinerGroups = false; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }
  { auto b = bank; b.causalContinuationHybrid = false; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }
  { auto b = bank; b.hasProductExecutor = false; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }
  { auto b = bank; b.mccExecutorWorkers = 1u; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }
  { auto b = bank; b.mccExecutorWorkers = 0u; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }
  { auto b = bank; b.laneCount = 0u; CHECK_FALSE(canOverlapPriorFinalize(b, {})); }
  { auto b = bank; b.laneCount = 3u; CHECK_FALSE(canOverlapPriorFinalize(b, lanes)); }

  // Every lane-level precondition is mandatory on EVERY lane (test lane 1).
  auto checkLaneReject = [&](auto mutate) {
    auto copy = lanes;
    mutate(copy[1]);
    CHECK_FALSE(canOverlapPriorFinalize(bank, copy));
  };
  checkLaneReject([](auto& l) { l.hasSharedDeviceSource = false; });
  checkLaneReject([](auto& l) { l.fullResidentCanonical = true; });
  checkLaneReject([](auto& l) { l.hasCoherentFusion = true; });
  checkLaneReject([](auto& l) { l.hasNativeObserver = true; });
  checkLaneReject([](auto& l) { l.hasQualificationObserver = true; });
  checkLaneReject([](auto& l) { l.replayPrimaryParity = true; });
  checkLaneReject([](auto& l) { l.residentDiagnostics = true; });
  checkLaneReject([](auto& l) { l.bearingManifoldRecorder = true; });
  checkLaneReject([](auto& l) { l.hasManifoldCalibration = true; });
  checkLaneReject([](auto& l) { l.readyProductsEmpty = false; });
  checkLaneReject([](auto& l) { l.pendingProductValid = false; });
  checkLaneReject([](auto& l) { l.pendingProductReady = false; });
  // Ready pendingProduct whose task threw leaves completedProduct absent: must NOT overlap.
  checkLaneReject([](auto& l) { l.completedProductPresent = false; });
  checkLaneReject([](auto& l) { l.identityCompatible = false; });
  checkLaneReject([](auto& l) { l.contiguousCompleteDeviceInterval = false; });
  checkLaneReject([](auto& l) { l.previousEcaReadyIfRequired = false; });
}

TEST_CASE("Hybrid MCC processPipelined and drain preserve exact lag, chronology, diagnostics, and gap/reset parity vs process",
    "[dsp-wiring][multi-channel-coherent][stream-overlap]")
{
  using namespace blah2;
  auto cfg = smallLaneConfig();
  cfg.accelerationMode = "cpu";
  cfg.stages.clutter = true;
  cfg.stages.detection = true;
  cfg.stages.tracking = true;
  cfg.advanced.trackBeforeDetect = true;
  cfg.advanced.detectorIntegrationCpis = 8;
  cfg.advanced.trackerEnabled = true;
  cfg.trackerM = 2;
  cfg.trackerN = 9;
  cfg.trackerDelete = 7;
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  cfg.multiChannelCoherent.hybridSegmentMode = "union_4x2_8x1";
  cfg.multiChannelCoherent.colocatedCueing = true;
  cfg.pfa = 1e-4;

  // 2 co-located lanes (ref + partner) + 1 standalone lane.
  std::vector<iq::SignalDefinition> defs{
    {"coloc_ref", 509000000ULL, 10000u, 20000u, 16},
    {"coloc_partner", 521000000ULL, 10000u, 20000u, 16},
    {"standalone", 539000000ULL, 10000u, 20000u, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  defs[1].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  defs[2].transmitterLocation = std::array<double, 3>{40.440, -79.960, 360.0};

  constexpr uint32_t kSamples = 2000u;
  constexpr uint32_t kDecim = 2u;
  constexpr uint64_t kSpanRaw = uint64_t(kSamples) * kDecim;

  auto makeCpi = [&](uint64_t firstRaw, uint32_t seedBase) {
    std::vector<iq::SignalBlock> blks;
    blks.reserve(defs.size());
    for (std::size_t li = 0; li < defs.size(); ++li) {
      std::mt19937 rng(seedBase * 1009u + uint32_t(li + 1u) * 37u);
      std::normal_distribution<double> noise(0.0, 0.05);
      std::vector<std::complex<float>> ref(kSamples), surv(kSamples);
      for (uint32_t n = 0; n < kSamples; ++n) {
        const double phase = 0.13 * double(n) + 0.0007 * double(n) * double(n % 31);
        ref[n] = std::complex<float>(std::polar(1.0, phase));
      }
      const double dopHz = 42.0 * (double(defs[li].frequencyHz) / double(defs[0].frequencyHz));
      const double twoPi = 6.283185307179586476925286766559;
      for (uint32_t n = 0; n < kSamples; ++n) {
        std::complex<double> echo{0.0, 0.0};
        if (n >= 18u) {
          const double tSec = (double(firstRaw) / 40000.0) + double(n) / 20000.0;
          echo = 0.12 * std::complex<double>(ref[n - 18u]) * std::polar(1.0, twoPi * dopHz * tSec);
        }
        surv[n] = std::complex<float>(
          0.4 * std::complex<double>(ref[n]) + echo + std::complex<double>{noise(rng), noise(rng)});
      }
      iq::SignalBlock b;
      b.id = defs[li].id;
      b.frequencyHz = defs[li].frequencyHz;
      b.samples.firstInputSample = firstRaw;
      b.samples.hasFirstInputSample = true;
      b.samples.inputSamplesPerOutput = kDecim;
      b.samples.channels = {std::move(ref), std::move(surv)};
      blks.push_back(std::move(b));
    }
    return blks;
  };

  pipeline::RadarBank serialBank(40000u, 2, defs, cfg);
  pipeline::RadarBank pipeBank(40000u, 2, defs, cfg);

  std::vector<pipeline::RadarFrame> serialOut;
  std::vector<pipeline::RadarFrame> pipeOut;

  // CPIs 0..5 steady contiguous, CPI 6..7 after a sample gap, CPI 8..10 after epoch change.
  struct Step { uint64_t firstRaw; uint64_t epoch; uint64_t pubSeq; };
  std::vector<Step> steps;
  for (uint64_t i = 0; i < 6; ++i) steps.push_back({i * kSpanRaw, 1u, i + 1u});
  // Sample discontinuity gap of 2 CPIs:
  for (uint64_t i = 0; i < 2; ++i) steps.push_back({(8u + i) * kSpanRaw, 1u, 7u + i});
  // Capture epoch change:
  for (uint64_t i = 0; i < 3; ++i) steps.push_back({i * kSpanRaw, 2u, 9u + i});

  for (std::size_t si = 0; si < steps.size(); ++si) {
    const auto& s = steps[si];
    pipeline::LiveTemporalIdentity id{1000u + uint64_t(si) * 200u, s.epoch, true, {0.0, 0.0}, s.pubSeq};
    auto sf = serialBank.process(makeCpi(s.firstRaw, uint32_t(si + 1u)), id);
    auto pf = pipeBank.processPipelined(makeCpi(s.firstRaw, uint32_t(si + 1u)), id);
    if (si == 0) {
      CHECK(pf.empty()); // Exact 1-CPI publication lag on first pipelined step.
    } else {
      CHECK(pf.size() == defs.size());
    }
    for (auto& f : sf) serialOut.push_back(std::move(f));
    for (auto& f : pf) pipeOut.push_back(std::move(f));
  }
  {
    auto drained = pipeBank.drain();
    CHECK(drained.size() == defs.size());
    for (auto& f : drained) pipeOut.push_back(std::move(f));
  }

  REQUIRE(pipeOut.size() == serialOut.size());
  REQUIRE(pipeOut.size() == steps.size() * defs.size());
  for (std::size_t i = 0; i < serialOut.size(); ++i) {
    CAPTURE(i);
    CHECK(pipeOut[i].illuminatorId == serialOut[i].illuminatorId);
    CHECK(pipeOut[i].publicationSequence == serialOut[i].publicationSequence);
    CHECK(pipeOut[i].firstInputSample == serialOut[i].firstInputSample);
    CHECK(pipeOut[i].endInputSample == serialOut[i].endInputSample);
    REQUIRE(bool(pipeOut[i].detections) == bool(serialOut[i].detections));
    if (serialOut[i].detections) {
      CHECK(pipeOut[i].detections->get_delay() == serialOut[i].detections->get_delay());
      CHECK(pipeOut[i].detections->get_doppler() == serialOut[i].detections->get_doppler());
      CHECK(pipeOut[i].detections->get_snr() == serialOut[i].detections->get_snr());
    }
    REQUIRE(bool(pipeOut[i].tracks) == bool(serialOut[i].tracks));
    if (serialOut[i].tracks) {
      CHECK(pipeOut[i].tracks->get_n() == serialOut[i].tracks->get_n());
    }
    CHECK(pipeOut[i].trackerDiagnostics.detections == serialOut[i].trackerDiagnostics.detections);
    CHECK(pipeOut[i].trackerDiagnostics.tracksAfter == serialOut[i].trackerDiagnostics.tracksAfter);
    CHECK(pipeOut[i].trackerDiagnostics.initiated == serialOut[i].trackerDiagnostics.initiated);
    CHECK(pipeOut[i].trackerDiagnostics.promotions == serialOut[i].trackerDiagnostics.promotions);
    CHECK(pipeOut[i].trackerDiagnostics.inactivityDeleted == serialOut[i].trackerDiagnostics.inactivityDeleted);
    CHECK(pipeOut[i].trackerDiagnostics.associations == serialOut[i].trackerDiagnostics.associations);
    CHECK(pipeOut[i].trackerDiagnostics.creditedCpis == serialOut[i].trackerDiagnostics.creditedCpis);
  }
  CHECK(pipeBank.combinerAvailableCpis() == serialBank.combinerAvailableCpis());
  CHECK(pipeBank.pendingPublicationSequences().empty());

  // Reset must cleanly zero combiner and pending state on both banks.
  pipeBank.reset();
  serialBank.reset();
  CHECK(pipeBank.combinerAvailableCpis() == serialBank.combinerAvailableCpis());
  CHECK(pipeBank.pendingPublicationSequences().empty());
}

TEST_CASE("Overlapped prior-finalize barrier guarantees strict tracker exclusion, no deadlock at 1 or 5 workers, and safe exception cleanup",
    "[dsp-wiring][multi-channel-coherent][stream-overlap]")
{
  using namespace blah2::utility;

  for (const std::size_t productWorkers : {std::size_t(1u), std::size_t(5u)}) {
    CAPTURE(productWorkers);
    constexpr std::size_t kLanes = 5u;
    FixedExecutor frontendExec(kLanes);
    FixedExecutor productExec(productWorkers);
    FixedExecutor mccExec(2u);

    // 1. Steady-state overlap: prevFinalize runs concurrently with frontendExec,
    //    while every lane's nextComplete waits strictly behind priorBarrier
    //    so prevFinalize and nextComplete NEVER overlap on shared tracker state.
    {
      std::atomic<int> trackerOwners{0};
      std::atomic<bool> raceDetected{false};
      std::atomic<bool> prevFinalizeDone{false};
      std::atomic<bool> overlapObserved{false};
      std::atomic<bool> frontendRunning{false};
      std::vector<std::shared_future<void>> laneBarriers(kLanes);
      std::vector<std::future<void>> pendingProducts(kLanes);

      auto barrierPromise = std::make_shared<std::promise<void>>();
      std::shared_future<void> barrierFuture = barrierPromise->get_future().share();
      for (auto& b : laneBarriers) b = barrierFuture;

      std::future<void> prevFinalizeFuture = productExec.submit([&] {
        if (trackerOwners.fetch_add(1, std::memory_order_acq_rel) != 0)
          raceDetected.store(true, std::memory_order_release);
        // Simulate MCC work fanning out to mccExec (never touching frontendExec).
        mccExec.parallel_for(4u, [&](std::size_t) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          if (frontendRunning.load(std::memory_order_acquire))
            overlapObserved.store(true, std::memory_order_release);
        });
        prevFinalizeDone.store(true, std::memory_order_release);
        if (trackerOwners.fetch_sub(1, std::memory_order_acq_rel) != 1)
          raceDetected.store(true, std::memory_order_release);
        barrierPromise->set_value();
      });

      frontendExec.parallel_for(kLanes, [&](std::size_t lane) {
        frontendRunning.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        auto priorBarrier = laneBarriers[lane];
        pendingProducts[lane] = productExec.submit([&, priorBarrier] {
          if (priorBarrier.valid()) priorBarrier.wait();
          if (!prevFinalizeDone.load(std::memory_order_acquire))
            raceDetected.store(true, std::memory_order_release);
          // Safe concurrent access across distinct lanes' own trackers after prevFinalize.
          if (trackerOwners.load(std::memory_order_acquire) != 0)
            raceDetected.store(true, std::memory_order_release);
        });
      });

      prevFinalizeFuture.get();
      for (auto& b : laneBarriers) b = {};
      for (auto& f : pendingProducts) f.get();
      CHECK_FALSE(raceDetected.load());
      CHECK(prevFinalizeDone.load());
      CHECK(overlapObserved.load());
    }

    // 2. Exception in prevFinalize: barrierPromise still signals so queued
    //    nextComplete never deadlocks, and prevFinalizeError propagates cleanly.
    {
      std::exception_ptr prevError;
      std::vector<std::shared_future<void>> laneBarriers(kLanes);
      std::vector<std::future<void>> pendingProducts(kLanes);

      auto barrierPromise = std::make_shared<std::promise<void>>();
      std::shared_future<void> barrierFuture = barrierPromise->get_future().share();
      for (auto& b : laneBarriers) b = barrierFuture;

      std::future<void> prevFinalizeFuture = productExec.submit([&] {
        try {
          std::this_thread::sleep_for(std::chrono::milliseconds(4));
          throw std::runtime_error("injected_prev_finalize_failure");
        } catch (...) {
          prevError = std::current_exception();
        }
        barrierPromise->set_value();
      });

      frontendExec.parallel_for(kLanes, [&](std::size_t lane) {
        auto priorBarrier = laneBarriers[lane];
        pendingProducts[lane] = productExec.submit([priorBarrier] {
          if (priorBarrier.valid()) priorBarrier.wait();
        });
      });

      prevFinalizeFuture.get();
      for (auto& b : laneBarriers) b = {};
      for (auto& f : pendingProducts) f.get();
      REQUIRE(prevError != nullptr);
      try {
        std::rethrow_exception(prevError);
        FAIL("Expected prevFinalizeError to throw");
      } catch (const std::runtime_error& err) {
        CHECK(std::string(err.what()) == "injected_prev_finalize_failure");
      }
    }

    // 3. Exception in frontendExec: RAII join guard joins prevFinalize and
    //    clears every lane barrier BEFORE outer cleanup/reset runs.
    {
      std::atomic<bool> prevDone{false};
      std::atomic<bool> outerResetSawPrevDone{false};
      std::vector<std::shared_future<void>> laneBarriers(kLanes);
      bool caughtFrontendError = false;

      try {
        std::future<void> prevFinalizeFuture;
        auto joinGuardFn = [&]() noexcept {
          if (prevFinalizeFuture.valid()) {
            try { prevFinalizeFuture.get(); } catch (...) {}
          }
          for (auto& b : laneBarriers) b = {};
        };
        struct Guard {
          decltype(joinGuardFn)& fn;
          ~Guard() { fn(); }
        } guard{joinGuardFn};

        auto barrierPromise = std::make_shared<std::promise<void>>();
        std::shared_future<void> barrierFuture = barrierPromise->get_future().share();
        for (auto& b : laneBarriers) b = barrierFuture;

        prevFinalizeFuture = productExec.submit([&] {
          std::this_thread::sleep_for(std::chrono::milliseconds(6));
          prevDone.store(true, std::memory_order_release);
          barrierPromise->set_value();
        });

        frontendExec.parallel_for(kLanes, [&](std::size_t lane) {
          if (lane == 2u) throw std::runtime_error("injected_frontend_failure");
        });
      } catch (const std::runtime_error&) {
        caughtFrontendError = true;
        outerResetSawPrevDone.store(prevDone.load(std::memory_order_acquire), std::memory_order_release);
      }

      CHECK(caughtFrontendError);
      CHECK(outerResetSawPrevDone.load());
      for (const auto& b : laneBarriers) CHECK_FALSE(b.valid());
    }

    // 4. Uncaught exception escaping prevFinalizeFuture.get() must be captured
    //    into prevFinalizeError by joinPrevFinalize rather than vanishing.
    {
      std::exception_ptr prevError;
      std::future<void> prevFinalizeFuture = productExec.submit([] {
        throw std::runtime_error("uncaught_join_error");
      });
      auto joinGuardFn = [&]() noexcept {
        if (prevFinalizeFuture.valid()) {
          try {
            prevFinalizeFuture.get();
          } catch (...) {
            if (!prevError) prevError = std::current_exception();
          }
        }
      };
      joinGuardFn();
      REQUIRE(prevError != nullptr);
      try {
        std::rethrow_exception(prevError);
        FAIL("Expected join error to propagate");
      } catch (const std::runtime_error& err) {
        CHECK(std::string(err.what()) == "uncaught_join_error");
      }
    }
  }
}

TEST_CASE("Hybrid MCC explicit-drain epoch parity, sliding-ECA gap/epoch chronology, and partial-gap isolation",
    "[dsp-wiring][multi-channel-coherent][stream-overlap]")
{
  using namespace blah2;
  auto makeCfg = [](bool enableSlidingEca) {
    auto cfg = smallLaneConfig();
    cfg.accelerationMode = "cpu";
    cfg.stages.clutter = true;
    cfg.stages.detection = true;
    cfg.stages.tracking = true;
    cfg.advanced.trackBeforeDetect = true;
    cfg.advanced.detectorIntegrationCpis = 8;
    cfg.advanced.trackerEnabled = true;
    cfg.trackerM = 2;
    cfg.trackerN = 9;
    cfg.trackerDelete = 7;
    cfg.multiChannelCoherent.enabled = true;
    cfg.multiChannelCoherent.causalContinuationHybrid = true;
    cfg.multiChannelCoherent.hybridSegmentMode = "union_4x2_8x1";
    cfg.multiChannelCoherent.colocatedCueing = true;
    cfg.pfa = 1e-4;
    if (enableSlidingEca) {
      cfg.slidingEca.enabled = true;
      cfg.slidingEca.minLag = -2;
      cfg.slidingEca.maxLag = 2;
      cfg.slidingEca.windowMs = 25.0;
      cfg.slidingEca.stepMs = 2.5;
      cfg.slidingEca.diagonalLoading = 1e-3;
    }
    return cfg;
  };

  std::vector<iq::SignalDefinition> defs{
    {"coloc_ref", 509000000ULL, 10000u, 20000u, 16},
    {"coloc_partner", 521000000ULL, 10000u, 20000u, 16},
    {"standalone", 539000000ULL, 10000u, 20000u, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  defs[1].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  defs[2].transmitterLocation = std::array<double, 3>{40.440, -79.960, 360.0};

  constexpr uint32_t kSamples = 2000u;
  constexpr uint32_t kDecim = 2u;
  constexpr uint64_t kSpanRaw = uint64_t(kSamples) * kDecim;

  auto makeCpi = [&](const std::array<uint64_t, 3>& firstRaws, uint32_t seedBase) {
    std::vector<iq::SignalBlock> blks;
    blks.reserve(defs.size());
    for (std::size_t li = 0; li < defs.size(); ++li) {
      std::mt19937 rng(seedBase * 1009u + uint32_t(li + 1u) * 37u);
      std::normal_distribution<double> noise(0.0, 0.05);
      std::vector<std::complex<float>> ref(kSamples), surv(kSamples);
      for (uint32_t n = 0; n < kSamples; ++n) {
        const double phase = 0.13 * double(n) + 0.0007 * double(n) * double(n % 31);
        ref[n] = std::complex<float>(std::polar(1.0, phase));
      }
      const double dopHz = 42.0 * (double(defs[li].frequencyHz) / double(defs[0].frequencyHz));
      const double twoPi = 6.283185307179586476925286766559;
      for (uint32_t n = 0; n < kSamples; ++n) {
        std::complex<double> echo{0.0, 0.0};
        if (n >= 18u) {
          const double tSec = (double(firstRaws[li]) / 40000.0) + double(n) / 20000.0;
          echo = 0.12 * std::complex<double>(ref[n - 18u]) * std::polar(1.0, twoPi * dopHz * tSec);
        }
        surv[n] = std::complex<float>(
          0.4 * std::complex<double>(ref[n]) + echo + std::complex<double>{noise(rng), noise(rng)});
      }
      iq::SignalBlock b;
      b.id = defs[li].id;
      b.frequencyHz = defs[li].frequencyHz;
      b.samples.firstInputSample = firstRaws[li];
      b.samples.hasFirstInputSample = true;
      b.samples.inputSamplesPerOutput = kDecim;
      b.samples.channels = {std::move(ref), std::move(surv)};
      blks.push_back(std::move(b));
    }
    return blks;
  };

  auto checkExactFrameParity = [](const std::vector<pipeline::RadarFrame>& pipeOut,
                                  const std::vector<pipeline::RadarFrame>& serialOut) {
    REQUIRE(pipeOut.size() == serialOut.size());
    for (std::size_t i = 0; i < serialOut.size(); ++i) {
      CAPTURE(i);
      CHECK(pipeOut[i].illuminatorId == serialOut[i].illuminatorId);
      CHECK(pipeOut[i].publicationSequence == serialOut[i].publicationSequence);
      CHECK(pipeOut[i].firstInputSample == serialOut[i].firstInputSample);
      CHECK(pipeOut[i].endInputSample == serialOut[i].endInputSample);
      REQUIRE(bool(pipeOut[i].detections) == bool(serialOut[i].detections));
      if (serialOut[i].detections) {
        CHECK(pipeOut[i].detections->get_delay() == serialOut[i].detections->get_delay());
        CHECK(pipeOut[i].detections->get_doppler() == serialOut[i].detections->get_doppler());
        CHECK(pipeOut[i].detections->get_snr() == serialOut[i].detections->get_snr());
      }
      REQUIRE(bool(pipeOut[i].tracks) == bool(serialOut[i].tracks));
      if (serialOut[i].tracks) {
        CHECK(pipeOut[i].tracks->get_n() == serialOut[i].tracks->get_n());
      }
      CHECK(pipeOut[i].trackerDiagnostics.detections == serialOut[i].trackerDiagnostics.detections);
      CHECK(pipeOut[i].trackerDiagnostics.tracksAfter == serialOut[i].trackerDiagnostics.tracksAfter);
      CHECK(pipeOut[i].trackerDiagnostics.initiated == serialOut[i].trackerDiagnostics.initiated);
      CHECK(pipeOut[i].trackerDiagnostics.promotions == serialOut[i].trackerDiagnostics.promotions);
      CHECK(pipeOut[i].trackerDiagnostics.inactivityDeleted == serialOut[i].trackerDiagnostics.inactivityDeleted);
      CHECK(pipeOut[i].trackerDiagnostics.associations == serialOut[i].trackerDiagnostics.associations);
      CHECK(pipeOut[i].trackerDiagnostics.creditedCpis == serialOut[i].trackerDiagnostics.creditedCpis);
    }
  };

  // A. Explicit drain() before epoch boundary matches serial process() bit-for-bit.
  {
    const auto cfg = makeCfg(false);
    pipeline::RadarBank serialBank(40000u, 2, defs, cfg);
    pipeline::RadarBank pipeBank(40000u, 2, defs, cfg);
    std::vector<pipeline::RadarFrame> serialOut, pipeOut;
    for (uint64_t i = 0; i < 6; ++i) {
      pipeline::LiveTemporalIdentity id{1000u + i * 200u, 1u, true, {0.0, 0.0}, i + 1u};
      const std::array<uint64_t, 3> raw{i * kSpanRaw, i * kSpanRaw, i * kSpanRaw};
      for (auto& f : serialBank.process(makeCpi(raw, uint32_t(i + 1u)), id)) serialOut.push_back(std::move(f));
      auto pf = pipeBank.processPipelined(makeCpi(raw, uint32_t(i + 1u)), id);
      CHECK(pf.size() == (i == 0 ? 0u : defs.size()));
      for (auto& f : pf) pipeOut.push_back(std::move(f));
    }
    for (auto& f : pipeBank.drain()) pipeOut.push_back(std::move(f));
    for (uint64_t i = 0; i < 4; ++i) {
      pipeline::LiveTemporalIdentity id{3000u + i * 200u, 2u, true, {0.0, 0.0}, 7u + i};
      const std::array<uint64_t, 3> raw{i * kSpanRaw, i * kSpanRaw, i * kSpanRaw};
      for (auto& f : serialBank.process(makeCpi(raw, uint32_t(20u + i)), id)) serialOut.push_back(std::move(f));
      auto pf = pipeBank.processPipelined(makeCpi(raw, uint32_t(20u + i)), id);
      CHECK(pf.size() == (i == 0 ? 0u : defs.size()));
      for (auto& f : pf) pipeOut.push_back(std::move(f));
    }
    for (auto& f : pipeBank.drain()) pipeOut.push_back(std::move(f));
    checkExactFrameParity(pipeOut, serialOut);
    CHECK(pipeBank.combinerAvailableCpis() == serialBank.combinerAvailableCpis());
  }

  // B. Sliding-ECA + hybrid MCC processPipelined across gap + epoch change:
  //    pending sliding-ECA CPI is flushed with zero new IQ under previous state
  //    before reset, matching serial process() + drain() bit-for-bit.
  {
    const auto cfg = makeCfg(true);
    pipeline::RadarBank serialBank(40000u, 2, defs, cfg);
    pipeline::RadarBank pipeBank(40000u, 2, defs, cfg);
    std::vector<pipeline::RadarFrame> serialOut, pipeOut;
    struct Step { uint64_t firstRaw; uint64_t epoch; uint64_t pubSeq; };
    std::vector<Step> steps;
    for (uint64_t i = 0; i < 6; ++i) steps.push_back({i * kSpanRaw, 1u, i + 1u});
    for (uint64_t i = 0; i < 2; ++i) steps.push_back({(8u + i) * kSpanRaw, 1u, 7u + i});
    for (uint64_t i = 0; i < 3; ++i) steps.push_back({i * kSpanRaw, 2u, 9u + i});
    for (std::size_t si = 0; si < steps.size(); ++si) {
      const auto& s = steps[si];
      pipeline::LiveTemporalIdentity id{1000u + uint64_t(si) * 200u, s.epoch, true, {0.0, 0.0}, s.pubSeq};
      const std::array<uint64_t, 3> raw{s.firstRaw, s.firstRaw, s.firstRaw};
      for (auto& f : serialBank.process(makeCpi(raw, uint32_t(si + 1u)), id)) serialOut.push_back(std::move(f));
      for (auto& f : pipeBank.processPipelined(makeCpi(raw, uint32_t(si + 1u)), id)) pipeOut.push_back(std::move(f));
    }
    for (auto& f : serialBank.drain()) serialOut.push_back(std::move(f));
    for (auto& f : pipeBank.drain()) pipeOut.push_back(std::move(f));
    REQUIRE(serialOut.size() == steps.size() * defs.size());
    checkExactFrameParity(pipeOut, serialOut);
    CHECK(pipeBank.combinerAvailableCpis() == serialBank.combinerAvailableCpis());
    CHECK(pipeBank.pendingPublicationSequences().empty());
  }

  // C. Partial-lane gap (only lane 0 jumps) must NOT trigger bank-wide pre-reset
  //    flush of continuous sibling lanes; publication lag stays intact.
  {
    const auto cfg = makeCfg(false);
    pipeline::RadarBank pipeBank(40000u, 2, defs, cfg);
    for (uint64_t i = 0; i < 3; ++i) {
      pipeline::LiveTemporalIdentity id{1000u + i * 200u, 1u, true, {0.0, 0.0}, i + 1u};
      const std::array<uint64_t, 3> raw{i * kSpanRaw, i * kSpanRaw, i * kSpanRaw};
      auto pf = pipeBank.processPipelined(makeCpi(raw, uint32_t(i + 1u)), id);
      CHECK(pf.size() == (i == 0 ? 0u : defs.size()));
    }
    // Only lane 0 jumps; lanes 1 & 2 remain contiguous at 3 * kSpanRaw.
    pipeline::LiveTemporalIdentity id{1600u, 1u, true, {0.0, 0.0}, 4u};
    const std::array<uint64_t, 3> partialGapRaw{6u * kSpanRaw, 3u * kSpanRaw, 3u * kSpanRaw};
    auto pf = pipeBank.processPipelined(makeCpi(partialGapRaw, 4u), id);
    CHECK(pf.size() == defs.size());
    const auto pending = pipeBank.pendingPublicationSequences();
    REQUIRE(pending.size() == defs.size());
    for (const auto seq : pending) CHECK(seq == 4u);
    auto drained = pipeBank.drain();
    CHECK(drained.size() == defs.size());
    CHECK(pipeBank.pendingPublicationSequences().empty());
  }
}

TEST_CASE("Two-input MCC binds authorized receiver site for cross-tower 3D cueing and emits concise coordinate-free receipt",
    "[dsp-wiring][multi-channel-coherent][deploy-mcc-site]")
{
  using namespace blah2;
  const std::array<double, 3> authorizedRx{40.4418, -79.9901, 310.0};
  const std::array<double, 3> arrayRx{39.1234, -78.5678, 250.0};

  // 1. Unit contract of bindAuthorizedMccReceiverLocation:
  {
    // Non-MCC remains untouched even when authorizedRx is supplied.
    auto nonMcc = smallLaneConfig();
    nonMcc.multiChannelCoherent.enabled = false;
    pipeline::bindAuthorizedMccReceiverLocation(nonMcc, authorizedRx);
    CHECK(nonMcc.manifoldIdentity.receiverLocation == std::array<double, 3>{0.0, 0.0, 0.0});

    // Coherent array fusion retains its existing manifoldIdentity unchanged.
    auto arrayCfg = smallLaneConfig();
    arrayCfg.multiChannelCoherent.enabled = true;
    arrayCfg.coherentFusion = CoherentBeamBank::Config{509000000.0, 12u, {{0, 0, 0}, {0.3, 0, 0}, {0, 0.3, 0}}, 0.0, 0.0, {}, {}};
    arrayCfg.manifoldIdentity.receiverLocation = arrayRx;
    pipeline::bindAuthorizedMccReceiverLocation(arrayCfg, authorizedRx);
    CHECK(arrayCfg.manifoldIdentity.receiverLocation == arrayRx);

    // Unauthenticated replay (std::nullopt) keeps receiverLocation unset.
    auto unauthReplay = smallLaneConfig();
    unauthReplay.multiChannelCoherent.enabled = true;
    pipeline::bindAuthorizedMccReceiverLocation(unauthReplay, std::nullopt);
    CHECK(unauthReplay.manifoldIdentity.receiverLocation == std::array<double, 3>{0.0, 0.0, 0.0});

    // Two-input non-array MCC receives authorized geographicRx.
    auto usrpMcc = smallLaneConfig();
    usrpMcc.multiChannelCoherent.enabled = true;
    pipeline::bindAuthorizedMccReceiverLocation(usrpMcc, authorizedRx);
    CHECK(usrpMcc.manifoldIdentity.receiverLocation == authorizedRx);
  }

  // 2. Five-lane USRP-style bank (2 co-located pairs + 1 standalone = 3 geolocated groups).
  auto makeMccCfg = []() {
    auto cfg = smallLaneConfig();
    cfg.accelerationMode = "cpu";
    cfg.stages.clutter = true;
    cfg.stages.detection = true;
    cfg.stages.tracking = true;
    cfg.advanced.trackBeforeDetect = true;
    cfg.advanced.detectorIntegrationCpis = 8;
    cfg.advanced.trackerEnabled = true;
    cfg.trackerM = 2;
    cfg.trackerN = 9;
    cfg.trackerDelete = 7;
    cfg.multiChannelCoherent.enabled = true;
    cfg.multiChannelCoherent.causalContinuationHybrid = true;
    cfg.multiChannelCoherent.hybridSegmentMode = "union_4x2_8x1";
    cfg.multiChannelCoherent.priorDepth = 8u;
    cfg.multiChannelCoherent.crossLaneCoherent = true;
    cfg.multiChannelCoherent.crossLanePhaseSteps = 4u;
    cfg.multiChannelCoherent.colocatedCueing = true;
    cfg.multiChannelCoherent.crossTower3dCueing = true;
    cfg.multiChannelCoherent.crossTower3dCueingPfaFraction = 0.05;
    return cfg;
  };

  std::vector<iq::SignalDefinition> defs{
    {"txa", 509000000ULL, 10000u, 20000u, 16},
    {"txb", 515000000ULL, 10000u, 20000u, 16},
    {"txc", 527000000ULL, 10000u, 20000u, 16},
    {"txd", 533000000ULL, 10000u, 20000u, 16},
    {"txe", 551000000ULL, 10000u, 20000u, 16}
  };
  defs[0].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  defs[1].transmitterLocation = std::array<double, 3>{40.496, -80.003, 375.0};
  defs[2].transmitterLocation = std::array<double, 3>{40.445, -79.960, 360.0};
  defs[3].transmitterLocation = std::array<double, 3>{40.445, -79.960, 360.0};
  defs[4].transmitterLocation = std::array<double, 3>{40.279, -79.814, 385.0};

  // Without authorized rx (e.g. unauthenticated replay), cross-tower 3D remains inactive.
  {
    auto cfg = makeMccCfg();
    pipeline::bindAuthorizedMccReceiverLocation(cfg, std::nullopt);
    pipeline::RadarBank bank(40000u, 2, defs, cfg);
    CHECK_FALSE(bank.crossTower3dCueingActive());
    const std::string receipt = bank.mccConfigReceipt();
    CHECK(receipt.find("eligible=1") != std::string::npos);
    CHECK(receipt.find("groups=3[txa+txb,txc+txd,txe]") != std::string::npos);
    CHECK(receipt.find("cross_tower_3d=1/0") != std::string::npos);
    CHECK(receipt.find("pfa_split=ord:0.750,cont:0.200,coloc:0.050,cue3d:0.000") != std::string::npos);
    CHECK(receipt.find("40.44") == std::string::npos);
    CHECK(receipt.find("-79.99") == std::string::npos);
  }

  // With authorized rx bound, two-input non-array MCC activates cross-tower 3D cueing.
  {
    auto cfg = makeMccCfg();
    pipeline::bindAuthorizedMccReceiverLocation(cfg, authorizedRx);
    pipeline::RadarBank bank(40000u, 2, defs, cfg);
    CHECK(bank.crossTower3dCueingActive());
    const std::string receipt = bank.mccConfigReceipt();
    CHECK(receipt.find("eligible=1") != std::string::npos);
    CHECK(receipt.find("groups=3[txa+txb,txc+txd,txe]") != std::string::npos);
    CHECK(receipt.find("hybrid=1:union_4x2_8x1") != std::string::npos);
    CHECK(receipt.find("prior_depth=8") != std::string::npos);
    CHECK(receipt.find("xcoh_steps=4") != std::string::npos);
    CHECK(receipt.find("cross_tower_3d=1/1") != std::string::npos);
    CHECK(receipt.find("pfa_split=ord:0.700,cont:0.200,coloc:0.050,cue3d:0.050") != std::string::npos);
    // Receipt must never leak receiver or transmitter coordinates.
    CHECK(receipt.find("40.44") == std::string::npos);
    CHECK(receipt.find("-79.99") == std::string::npos);
    CHECK(receipt.find("40.49") == std::string::npos);
    CHECK(receipt.find("310") == std::string::npos);
  }

  // H7: Bearing calibration manifold must NEVER bypass the selected-beam non-exact-F MCC statistical
  // admission boundary; explicit allowUncalibratedSelectedBeam is still required for selected-beam MCC.
  {
    auto calCfg = makeMccCfg();
    calCfg.coherentFusion = CoherentBeamBank::Config{509000000.0, 12u, {{0, 0, 0}, {0.3, 0, 0}, {0, 0.3, 0}}, 0.0, 0.0, {}, {}};
    calCfg.manifoldIdentity.receiverLocation = authorizedRx;
    calCfg.bearingManifoldFile = "/etc/vw/kraken-manifold.json";
    calCfg.multiChannelCoherent.allowUncalibratedSelectedBeam = false;
    calCfg.multiChannelCoherent.crossTowerTwoTowerBearingCueing = true;
    pipeline::RadarBank refusedBank(40000u, 2, defs, calCfg);
    CHECK_FALSE(refusedBank.crossTower3dCueingActive());
    CHECK(refusedBank.mccConfigReceipt().find("eligible=0") != std::string::npos);

    auto optInCfg = calCfg;
    optInCfg.multiChannelCoherent.allowUncalibratedSelectedBeam = true;
    pipeline::RadarBank optInBank(40000u, 2, defs, optInCfg);
    CHECK(optInBank.crossTower3dCueingActive());
    CHECK(optInBank.mccConfigReceipt().find("eligible=1") != std::string::npos);
  }

  // Fewer than 3 geolocated groups must NOT activate cross-tower 3D even with authorized rx.
  {
    auto cfg = makeMccCfg();
    pipeline::bindAuthorizedMccReceiverLocation(cfg, authorizedRx);
    std::vector<iq::SignalDefinition> twoGroups(defs.begin(), defs.begin() + 4);
    pipeline::RadarBank bank(40000u, 2, twoGroups, cfg);
    CHECK_FALSE(bank.crossTower3dCueingActive());
    CHECK(bank.mccConfigReceipt().find("cross_tower_3d=1/0") != std::string::npos);
  }
}
