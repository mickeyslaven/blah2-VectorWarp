#include "process/pipeline/RawIqStages.h"
#include "process/pipeline/RadarPipeline.h"
#include "process/utility/FftwThreads.h"
#include "process/utility/ProcessingThreads.h"
#include "process/conditioning/AtscPilotProjector.h"
#include "process/conditioning/FmReferenceQualityFilter.h"
#include "process/ambiguity/GpuResidentInput.h"
#include "process/ambiguity/RangeRowWorker.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <limits>
#include <memory>
#include <random>
#include <thread>

namespace {
using Complex = std::complex<double>;
constexpr uint32_t Samples = 4096, Channels = 3;

struct Buffers {
  IqData reference{Samples};
  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> channels;
  std::vector<std::unique_ptr<Ambiguity>> ambiguity;
  std::vector<Ambiguity*> processors;
  Buffers() {
    for (uint32_t channel = 0; channel < Channels; ++channel) {
      owned.push_back(std::make_unique<IqData>(Samples));
      channels.push_back(owned.back().get());
      ambiguity.push_back(std::make_unique<Ambiguity>(-2, 9, -64, 64,
        Samples, Samples, true));
      processors.push_back(ambiguity.back().get());
    }
  }
};

void populate(Buffers& a, Buffers& b, uint32_t frame) {
  std::mt19937 generator(42 + frame);
  std::normal_distribution<double> random;
  std::vector<Complex> direct(Samples), echo(Samples);
  for (uint32_t sample = 0; sample < Samples; ++sample) {
    direct[sample] = {random(generator), random(generator)};
    echo[sample] = {random(generator), random(generator)};
  }
  for (uint32_t channel = 0; channel < Channels; ++channel) {
    auto& output = a.channels[channel]->resize_for_write(Samples);
    for (uint32_t sample = 0; sample < Samples; ++sample)
      output[sample] = std::polar(1.0 + .1 * channel, .3 * channel + .02 * frame) *
        direct[sample] + std::polar(.2, .7 * channel) * echo[sample] +
        Complex(random(generator), random(generator)) * .03;
    b.channels[channel]->replace(a.channels[channel]->get_data());
  }
}

void compare(Buffers& expected, Buffers& actual) {
  REQUIRE(actual.reference.view_data() == expected.reference.view_data());
  for (uint32_t channel = 0; channel < Channels; ++channel) {
    REQUIRE(actual.channels[channel]->view_data() == expected.channels[channel]->view_data());
    const auto* left = expected.processors[channel]->result();
    const auto* right = actual.processors[channel]->result();
    REQUIRE(right->data == left->data);
    REQUIRE(right->delay == left->delay);
    REQUIRE(right->doppler == left->doppler);
  }
}
}

TEST_CASE("Canonical fusion reuses exclusive matrices and preserves retained frames") {
  Map<Complex> first(3, 5), second(3, 5);
  Noncoherent noncoherent;
  CoherentBeamBank coherent({539000000, 8, {{0, 0, 0}, {.1, 0, 0}}});
  for (bool useCoherent : {false, true}) {
    CAPTURE(useCoherent);
    std::unique_ptr<Map<Complex>> direct;
    std::shared_ptr<Map<Complex>> shared;
    const auto fuse = [&] {
      const std::vector<Map<Complex>*> maps{&first, &second};
      auto* selected = useCoherent ? &coherent : nullptr;
      blah2::pipeline::fuseMaps(maps, noncoherent, selected, direct);
      blah2::pipeline::fuseMaps(maps, noncoherent, selected, shared);
      Map<Complex> expected(first.get_nRows(), first.get_nCols());
      expected.delay = first.delay; expected.doppler = first.doppler;
      for (uint32_t row = 0; row < first.get_nRows(); ++row)
        for (uint32_t col = 0; col < first.get_nCols(); ++col) {
          double power = (std::norm(first.data[row][col]) +
            std::norm(second.data[row][col])) / 2;
          if (useCoherent) {
            const auto beams = coherent.powerBankAt(maps, row, col);
            power = *std::max_element(beams.begin(), beams.end());
          }
          expected.data[row][col] = {std::sqrt(power), 0};
        }
      expected.set_metrics();
      for (auto* actual : {direct.get(), shared.get()}) {
        REQUIRE(actual->data == expected.data);
        REQUIRE(actual->delay == expected.delay);
        REQUIRE(actual->doppler == expected.doppler);
        REQUIRE(actual->noisePower == expected.noisePower);
        REQUIRE(actual->maxPower == expected.maxPower);
      }
    };
    for (uint32_t frame = 0; frame < 3; ++frame) {
      first.delay = second.delay = {-2, -1, 0, 1, 2};
      first.doppler = second.doppler = {-10., 0., 10.};
      for (uint32_t row = 0; row < 3; ++row)
        for (uint32_t col = 0; col < 5; ++col) {
          first.data[row][col] = {double(frame + row + 1), double(col + 1)};
          second.data[row][col] = {double(col + 2), -double(frame + row + 2)};
        }
      const auto* directMatrix = direct ? direct->data.front().data() : nullptr;
      const auto* sharedMatrix = shared ? shared->data.front().data() : nullptr;
      fuse();
      if (frame) {
        REQUIRE(direct->data.front().data() == directMatrix);
        REQUIRE(shared->data.front().data() == sharedMatrix);
      }
    }
    const auto retained = shared;
    const auto retainedValues = retained->data;
    const auto retainedNoise = retained->noisePower;
    first.data[0][0] *= 4;
    first.doppler.front() = -20;
    fuse();
    REQUIRE(shared.get() != retained.get());
    REQUIRE(retained->data == retainedValues);
    REQUIRE(retained->noisePower == retainedNoise);
    REQUIRE(retained->doppler.front() == -10);
    // A shape change must replace exclusive output as well as shared output.
    first = Map<Complex>(2, 4); second = Map<Complex>(2, 4);
    first.delay = second.delay = {-1, 0, 1, 2};
    first.doppler = second.doppler = {-5, 5};
    fuse();
    REQUIRE(shared->get_nRows() == 2);
    REQUIRE(direct->get_nCols() == 4);
    REQUIRE_THROWS_AS(blah2::pipeline::fuseMaps({}, noncoherent, nullptr, shared),
      std::invalid_argument);
    REQUIRE_THROWS_AS(blah2::pipeline::fuseMaps({nullptr}, noncoherent, nullptr, direct),
      std::invalid_argument);
    first = Map<Complex>(3, 5); second = Map<Complex>(3, 5);
  }
}

TEST_CASE("immutable float reference preparation overlaps clutter with exact output", "[reference-clutter]") {
  using blah2::pipeline::RawIqStages;
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  std::mt19937 random(4581); std::normal_distribution<float> noise;
  std::vector<std::complex<float>> reference(Samples), surveillance(Samples);
  for (size_t i = 0; i < Samples; ++i) {
    reference[i] = {noise(random), noise(random)};
    surveillance[i] = reference[i] * std::complex<float>(.7f, .2f) +
      std::complex<float>(noise(random), noise(random)) * .1f;
  }
  const auto originalReference = reference, originalSurveillance = surveillance;
  for (const size_t paths : {size_t(1), size_t(3)}) {
    RawIqStages::Config config{-2, 4, Samples, paths, 1, true, {}, false, 1, 1};
    RawIqStages serial(config); config.temporalWorkers = 2; RawIqStages concurrent(config);
    const std::vector<const std::complex<float>*> inputs(paths, surveillance.data());
    std::vector<Complex> expectedReference(Samples), actualReference(Samples);
    std::optional<Complex> expectedPilot, actualPilot;
    const auto prepare = [&](std::vector<Complex>& output, std::optional<Complex>& pilot) {
      for (size_t i = 0; i < Samples; ++i)
        output[i] = Complex(reference[i]) * Complex(.75, .25);
      pilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
        IqSampleView{output.data(), output.size()},
        blah2::iq::SampleView{reference.data(), reference.size()});
    };
    RawIqStages::ReferenceClutterTiming expectedTiming, actualTiming;
    std::thread::id preparationThread;
    const auto caller = std::this_thread::get_id();
    REQUIRE(serial.clutter_float(reference.data(), inputs, Samples,
      [&] { prepare(expectedReference, expectedPilot); }, &expectedTiming));
    REQUIRE(concurrent.clutter_float(reference.data(), inputs, Samples, [&] {
      preparationThread = std::this_thread::get_id(); prepare(actualReference, actualPilot);
    }, &actualTiming));
    REQUIRE(preparationThread != caller); REQUIRE(actualTiming.concurrent);
    REQUIRE(actualTiming.available); REQUIRE(expectedTiming.available);
    REQUIRE_FALSE(expectedTiming.concurrent); REQUIRE(expectedTiming.overlapMs == 0);
    REQUIRE(actualTiming.referenceMs > 0); REQUIRE(actualTiming.clutterMs > 0);
    REQUIRE(actualTiming.overlapMs <= std::min(actualTiming.referenceMs, actualTiming.clutterMs));
    REQUIRE(actualReference == expectedReference); REQUIRE(actualPilot == expectedPilot);
    const auto expected = serial.borrowed_views(), actual = concurrent.borrowed_views();
    for (size_t path = 0; path < paths; ++path) {
      REQUIRE(std::equal(expected[path].rotatedReference, expected[path].rotatedReference + Samples,
        actual[path].rotatedReference));
      REQUIRE(std::equal(expected[path].filteredSurveillance, expected[path].filteredSurveillance + Samples,
        actual[path].filteredSurveillance));
    }
    REQUIRE(reference == originalReference); REQUIRE(surveillance == originalSurveillance);
    REQUIRE(concurrent.clutter_float(reference.data(), inputs, Samples, {}, &actualTiming));
    REQUIRE_FALSE(actualTiming.concurrent); REQUIRE(actualTiming.referenceMs == 0);
    REQUIRE(actualTiming.waitMs == 0); REQUIRE(actualTiming.overlapMs == 0);
  }
}

TEST_CASE("float clutter joins reference preparation before rejection and exceptions", "[reference-clutter]") {
  using blah2::pipeline::RawIqStages;
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  std::vector<std::complex<float>> zero(Samples);
  for (const bool failPreparation : {false, true}) {
    RawIqStages stages({-2, 4, Samples, 1, 1, true, {}, false, 2, 1});
    std::promise<void> started, release;
    auto startedFuture = started.get_future(); auto released = release.get_future().share();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto result = std::async(std::launch::async, [&] {
      return stages.clutter_float(zero.data(), {zero.data()}, Samples, [&] {
        started.set_value(); released.wait();
        if (failPreparation) throw std::runtime_error("reference preparation failed");
      });
    });
    const bool entered = startedFuture.wait_until(deadline) == std::future_status::ready;
    const bool returnedEarly = result.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    // Always release before assertions, so a failure cannot strand a worker.
    release.set_value();
    REQUIRE(entered); REQUIRE_FALSE(returnedEarly);
    REQUIRE(result.wait_until(deadline) == std::future_status::ready);
    if (failPreparation) {
      try {
        (void)result.get();
        FAIL("reference preparation exception was not propagated");
      } catch (const std::runtime_error& error) {
        REQUIRE(std::string(error.what()) == "reference preparation failed");
      }
    } else REQUIRE_FALSE(result.get());
    unsigned calls = 0;
    REQUIRE_FALSE(stages.clutter_float(zero.data(), {zero.data()}, Samples, [&] { ++calls; }));
    REQUIRE(calls == 1); // Both failure paths leave the bounded executor usable.
  }
}

TEST_CASE("reference preparation overlap hides measured work at CPI scale",
    "[.performance][reference-clutter-performance]") {
  using blah2::pipeline::RawIqStages;
  if (blah2::available_cpu_threads() < 2) SKIP("Reference/clutter overlap requires two available CPUs");
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  constexpr uint32_t count = 1u << 18;
  std::mt19937 random(7421); std::normal_distribution<float> noise;
  std::vector<std::complex<float>> reference(count), surveillance(count);
  for (size_t i = 0; i < count; ++i) {
    reference[i] = {noise(random), noise(random)};
    surveillance[i] = .75f * reference[i] + std::complex<float>(noise(random), noise(random)) * .1f;
  }
  RawIqStages::Config config{-2, 4, count, 1, 1, true, {}, false, 1, 1};
  RawIqStages serial(config); config.temporalWorkers = 2; RawIqStages concurrent(config);
  const auto measure = [&](RawIqStages& stages) {
    blah2::conditioning::AtscPilotProjector projector({6144000});
    std::vector<Complex> projected;
    std::optional<Complex> pilot;
    RawIqStages::ReferenceClutterTiming timing;
    const auto begin = std::chrono::steady_clock::now();
    const bool accepted = stages.clutter_float(reference.data(), {surveillance.data()}, count, [&] {
      const auto projection = projector.process(reference.data(), count, projected, 0, true);
      const blah2::iq::SampleView raw{reference.data(), count};
      pilot = projection.applied ? ArrayReferenceSynthesizer::direct_path_anchor_pilot(
        IqSampleView{projected.data(), projected.size()}, raw) :
        ArrayReferenceSynthesizer::direct_path_anchor_pilot(raw, raw);
    }, &timing);
    const double wall = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - begin).count();
    REQUIRE(accepted); REQUIRE(pilot);
    return std::make_pair(wall, timing);
  };
  double serialMs = std::numeric_limits<double>::infinity(), concurrentMs = serialMs;
  double bestOverlapFraction = 0;
  const unsigned maxRounds = std::getenv("CI") != nullptr ? 16 : 6;
  for (unsigned round = 0; round < maxRounds; ++round) {
    const bool serialFirst = round % 2 == 0;
    const auto first = measure(serialFirst ? serial : concurrent);
    const auto second = measure(serialFirst ? concurrent : serial);
    if (!round) continue;
    const auto& expected = serialFirst ? first : second;
    const auto& actual = serialFirst ? second : first;
    serialMs = std::min(serialMs, expected.first); concurrentMs = std::min(concurrentMs, actual.first);
    bestOverlapFraction = std::max(bestOverlapFraction,
      actual.second.overlapMs / std::min(actual.second.referenceMs, actual.second.clutterMs));
    if (round >= 5 && bestOverlapFraction > .5 && concurrentMs < serialMs) break;
  }
  INFO("serial ms=" << serialMs << ", concurrent ms=" << concurrentMs << ", overlap=" << bestOverlapFraction);
  REQUIRE(bestOverlapFraction > .5);
  REQUIRE(concurrentMs < serialMs);
}

TEST_CASE("explicit clutter allocations preserve blocked float output and reset", "[clutter-workers]") {
  using blah2::pipeline::RawIqStages;
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  constexpr uint32_t count = 20003;
  std::mt19937 random(41328); std::normal_distribution<float> noise;
  std::vector<std::complex<float>> reference(count), surveillance(count);
  const auto shares = blah2::distribute_clutter_worker_budget(3, 0, 16);
  REQUIRE(shares == std::vector<std::size_t>{2, 2, 2});
  const std::vector<size_t> qualifiedSlots{1, 2, 3};
  for (int first : {-3, 0, 2}) for (size_t slots : qualifiedSlots) {
    RawIqStages::Config config{first, first + 8, count, 1, 1, true, {}, false, 1, 1};
    RawIqStages serial(config); config.clutterWorkerSlots = slots; RawIqStages allocated(config);
    for (unsigned frame = 0; frame < 3; ++frame) {
      for (size_t i = 0; i < count; ++i) {
        reference[i] = {noise(random), noise(random)};
        surveillance[i] = .75f * reference[i] +
          std::complex<float>(noise(random), noise(random)) * .1f;
      }
      if (frame == 1) { serial.resetReference(); allocated.resetReference(); }
      REQUIRE(serial.clutter_float(reference.data(), {surveillance.data()}, count));
      REQUIRE(allocated.clutter_float(reference.data(), {surveillance.data()}, count));
      const auto expected = serial.borrowed_views().front();
      const auto actual = allocated.borrowed_views().front();
      REQUIRE(expected.generation == actual.generation);
      double error = 0;
      for (size_t i = 0; i < count; ++i) {
        REQUIRE(expected.rotatedReference[i] == actual.rotatedReference[i]);
        error = std::max(error, std::abs(expected.filteredSurveillance[i] -
          actual.filteredSurveillance[i]));
      }
      // Ordered correlation retains its existing cross-compiler FP64 bound;
      // the FIR-only test separately requires identical output bytes.
      REQUIRE(error < 2e-12);
      REQUIRE(blah2::fftw_planner_threads() == 1);
    }
  }
}

TEST_CASE("multi-path clutter shares one aggregate lane allocation", "[clutter-workers]") {
  using blah2::pipeline::RawIqStages;
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  constexpr uint32_t count = 20003;
  std::mt19937 random(635); std::normal_distribution<float> noise;
  std::vector<std::complex<float>> reference(count), surveillance(count);
  for (size_t i = 0; i < count; ++i) {
    reference[i] = {noise(random), noise(random)};
    surveillance[i] = .5f * reference[i] +
      std::complex<float>(noise(random), noise(random)) * .1f;
  }
  RawIqStages serial({-3, 5, count, 1, 1, true, {}, false, 1, 1});
  REQUIRE(serial.clutter_float(reference.data(), {surveillance.data()}, count));
  const auto expected = serial.borrowed_views().front();
  for (size_t paths : {1U, 3U, 5U}) for (size_t budget : {1U, 2U, 3U, 8U}) {
    CAPTURE(paths, budget);
    RawIqStages allocated({-3, 5, count, paths, paths, true, {}, false, paths, budget});
    for (unsigned reset = 0; reset < 3; ++reset) {
      if (reset == 1) allocated.resetReference();
      if (reset == 2) { allocated.setBorrowed(false); allocated.setBorrowed(true); }
      const auto slots = allocated.clutter_worker_slots();
      REQUIRE(slots.size() == paths);
      size_t helpers = 0;
      for (size_t path = 0; path < paths; ++path) {
        REQUIRE(slots[path] >= 1);
        REQUIRE(slots[path] == std::max<size_t>(1, budget / paths + (path < budget % paths)));
        helpers += slots[path] - 1;
      }
      REQUIRE(allocated.clutter_path_workers() == std::min(paths, budget));
      REQUIRE(helpers + allocated.clutter_path_workers() <= budget);
      REQUIRE(allocated.clutter_float(reference.data(),
        std::vector<const std::complex<float>*>(paths, surveillance.data()), count));
      for (const auto& actual : allocated.borrowed_views()) {
        double error = 0;
        for (size_t i = 0; i < count; ++i)
          error = std::max(error, std::abs(expected.filteredSurveillance[i] -
            actual.filteredSurveillance[i]));
        REQUIRE(error < 2e-12);
      }
    }
  }
}

TEST_CASE("bounded clutter workers reduce CPI processing time",
    "[.performance][clutter-workers-performance]") {
  using blah2::pipeline::RawIqStages;
  if (blah2::available_cpu_threads() < 3) SKIP("Clutter scaling requires three available CPUs");
  REQUIRE(fftw_init_threads()); blah2::set_fftw_planner_threads(1);
  constexpr uint32_t count = 1u << 20;
  std::mt19937 random(9532); std::normal_distribution<float> noise;
  std::vector<std::complex<float>> reference(count), surveillance(count);
  for (size_t i = 0; i < count; ++i) {
    reference[i] = {noise(random), noise(random)};
    surveillance[i] = .75f * reference[i] +
      std::complex<float>(noise(random), noise(random)) * .1f;
  }
  RawIqStages::Config config{-2, 30, count, 1, 1, true, {}, false, 1, 1};
  RawIqStages serial(config); config.clutterWorkerSlots = 3; RawIqStages parallel(config);
  const auto measure = [&](RawIqStages& stages) {
    const auto begin = std::chrono::steady_clock::now();
    const bool accepted = stages.clutter_float(reference.data(), {surveillance.data()}, count);
    const double ms = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - begin).count();
    REQUIRE(accepted);
    return ms;
  };
  double serialMs = std::numeric_limits<double>::infinity(), parallelMs = serialMs;
  const unsigned maxRounds = std::getenv("CI") != nullptr ? 12 : 6;
  for (unsigned round = 0; round < maxRounds; ++round) {
    const bool serialFirst = round % 2 == 0;
    const auto first = measure(serialFirst ? serial : parallel);
    const auto second = measure(serialFirst ? parallel : serial);
    if (!round) continue;
    serialMs = std::min(serialMs, serialFirst ? first : second);
    parallelMs = std::min(parallelMs, serialFirst ? second : first);
    if (round >= 5 && parallelMs < .95 * serialMs) break;
  }
  INFO("one slot ms=" << serialMs << ", three slots ms=" << parallelMs);
  REQUIRE(parallelMs < .95 * serialMs);
}

TEST_CASE("Frontend reference preparation preserves exact maps and disabled clutter") {
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  for (bool clutter : {false, true}) for (bool acceleration : {false, true}) {
    CAPTURE(clutter, acceleration);
    Buffers expected, actual;
    populate(expected, actual, 17);
    expected.reference.replace(expected.channels.front()->get_data());
    actual.reference.replace(expected.reference.get_data());
    const auto rawReference = actual.reference.get_data();
    IqData projectedExpected(Samples), projectedActual(Samples);
    const auto project = [&](IqData& output) {
      auto& destination = output.resize_for_write(Samples);
      std::transform(rawReference.begin(), rawReference.end(), destination.begin(),
        [](Complex sample) { return sample * Complex(.75, .25); });
    };
    ArrayReferenceSynthesizer::Config referenceConfig;
    blah2::pipeline::RawIqStages::Config config{-2, 4, Samples,
      Channels, 2, false, referenceConfig, clutter};
    blah2::pipeline::RawIqStages expectedStages(config), actualStages(config);
    project(projectedExpected);
    if (clutter) REQUIRE(expectedStages.clutter(expected.reference, expected.channels));
    expectedStages.ambiguity(projectedExpected, expected.channels, expected.processors, true);
    const auto& shape = *actual.processors.front();
    blah2::Acceleration cpu("cpu", {shape.get_nfft(), shape.get_n_doppler_bins(),
      shape.get_n_delay_bins(), Channels, -2, Samples, 6, -2},
      shape.get_n_corr(), Samples, 0);
    unsigned preparations = 0;
    REQUIRE(blah2::pipeline::processFrontend(actualStages, acceleration ? &cpu : nullptr,
      actual.reference, actual.channels, actual.processors, clutter, true, {}, {}, nullptr,
      [&]() -> IqData* {
        ++preparations;
        REQUIRE(actual.reference.view_data() == rawReference);
        project(projectedActual);
        return &projectedActual;
      }));
    REQUIRE(preparations == 1);
    REQUIRE(projectedActual.view_data() == projectedExpected.view_data());
    compare(expected, actual);
  }
}

TEST_CASE("Raw-IQ library is exact against the former live orchestration across CPIs") {
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  for (bool borrowed : {false, true}) {
    for (bool preserve : {false, true}) {
      CAPTURE(borrowed, preserve);
      ArrayReferenceSynthesizer::Config referenceConfig;
      referenceConfig.analysisSamples = 256;
      referenceConfig.analysisInterval = 2;
      ArrayReferenceSynthesizer original(referenceConfig);
      blah2::pipeline::RawIqStages extracted({-2, 4, Samples,
        Channels, 2, borrowed, referenceConfig});
      Buffers expected, actual;
      std::vector<std::unique_ptr<WienerHopf>> filters;
      WienerHopf::PreparedReference prepared(-2, 4, Samples);
      for (uint32_t channel = 0; channel < Channels; ++channel)
        filters.push_back(std::make_unique<WienerHopf>(-2, 4, Samples,
          borrowed ? WienerHopf::Workspace::Pi : WienerHopf::Workspace::SharedReference));
      for (uint32_t frame = 0; frame < 12; ++frame) {
        CAPTURE(frame);
        if (frame == 7) {
          original = ArrayReferenceSynthesizer(referenceConfig);
          extracted.resetReference();
        }
        populate(expected, actual, frame);
        for (auto* channel : actual.channels) {
          channel->resize_contiguous_for_write(Samples);
          channel->take_storage_metrics();
        }
        actual.reference.take_storage_metrics();
        original.process_into(expected.channels, expected.reference);
        expected.reference.view_data(); // Keep the historical deque oracle.
        extracted.reference().process_into(actual.channels, actual.reference);
        REQUIRE(extracted.reference().get_metrics().weights == original.get_metrics().weights);
        REQUIRE(extracted.reference().get_metrics().updates == original.get_metrics().updates);
        REQUIRE(extracted.reference().get_metrics().coherentFraction == original.get_metrics().coherentFraction);
        REQUIRE(extracted.reference().get_metrics().coherentGainDb == original.get_metrics().coherentGainDb);
        if (!borrowed) REQUIRE(prepared.prepare(expected.reference));
        for (uint32_t channel = 0; channel < Channels; ++channel) {
          if (borrowed)
            REQUIRE(filters[channel]->process(&expected.reference, expected.channels[channel], true));
          else
            REQUIRE(filters[channel]->process(prepared, expected.channels[channel]));
        }
        REQUIRE(extracted.clutter(actual.reference, actual.channels));
        for (uint32_t channel = 0; channel < Channels; ++channel) {
          if (borrowed) {
            const auto view = filters[channel]->filtered_view();
            expected.processors[channel]->process_borrowed(expected.reference.view_data(),
              expected.channels[channel], view.rotatedReference, view.filteredSurveillance,
              view.samples, view.delayMin, preserve);
          } else {
            expected.processors[channel]->process(expected.reference.view_data(),
              expected.channels[channel], preserve);
          }
        }
        extracted.ambiguity(actual.reference, actual.channels, actual.processors, preserve);
        REQUIRE(actual.reference.take_storage_metrics().materializations == 0);
        for (auto* channel : actual.channels)
          REQUIRE(channel->take_storage_metrics().materializations == 0);
        compare(expected, actual);
      }
    }
  }
}

TEST_CASE("Raw-IQ library preserves the uncluttered CPU path and validates shape") {
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  Buffers expected, actual;
  blah2::pipeline::RawIqStages extracted({-2, 4, Samples, Channels, 1, false, {}});
  populate(expected, actual, 0);
  expected.reference.replace(expected.channels.front()->get_data());
  actual.reference.replace(actual.channels.front()->get_data());
  actual.reference.resize_contiguous_for_write(Samples);
  for (auto* channel : actual.channels) channel->resize_contiguous_for_write(Samples);
  for (uint32_t channel = 0; channel < Channels; ++channel)
    expected.processors[channel]->process(expected.reference.view_data(), expected.channels[channel], false);
  extracted.ambiguity(actual.reference, actual.channels, actual.processors, false);
  REQUIRE(actual.reference.take_storage_metrics().materializations == 0);
  for (auto* channel : actual.channels)
    REQUIRE(channel->take_storage_metrics().materializations == 0);
  compare(expected, actual);
  REQUIRE_THROWS_AS(extracted.clutter(actual.reference, {}), std::invalid_argument);
  REQUIRE_THROWS_AS(extracted.ambiguity(actual.reference, actual.channels, {}, false), std::invalid_argument);
}

TEST_CASE("Contiguous FM conditioning and resident ingress preserve exact FP64 boundaries") {
  Buffers legacy, contiguous;
  blah2::conditioning::FmReferenceQualityFilter expectedFilter(Samples), actualFilter(Samples);
  IqData expectedOutput(Samples), actualOutput(Samples);
  blah2::resident::Config config;
  config.inputChannels = Channels; config.geometry.clutterSamples = Samples;
  std::vector<Complex> expectedResident(Channels * Samples), actualResident(Channels * Samples);
  for (unsigned frame = 0; frame < 3; ++frame) {
    populate(legacy, contiguous, frame);
    for (auto* channel : contiguous.channels) {
      channel->resize_contiguous_for_write(Samples);
      channel->take_storage_metrics();
    }
    const auto expected = expectedFilter.process(*legacy.channels.front(), expectedOutput);
    const auto actual = actualFilter.process(*contiguous.channels.front(), actualOutput);
    REQUIRE(actual.applied == expected.applied);
    REQUIRE(actual.retainedBlocks == expected.retainedBlocks);
    const auto a = actualOutput.sample_view(), b = expectedOutput.sample_view();
    REQUIRE(std::equal(a.begin(), a.end(), b.begin()));
    IqData inPlace(Samples);
    inPlace.replace(legacy.channels.front()->get_data());
    blah2::conditioning::FmReferenceQualityFilter inPlaceFilter(Samples);
    inPlaceFilter.process(inPlace, inPlace);
    const auto inPlaceResult = inPlace.sample_view();
    REQUIRE(std::equal(inPlaceResult.begin(), inPlaceResult.end(), b.begin()));
    blah2::resident::copyCanonicalInput(config, {expectedResident.data(), expectedResident.size()},
      legacy.owned, [](const auto& channel) -> const auto& { return channel->view_data(); });
    blah2::resident::copyCanonicalInput(config, {actualResident.data(), actualResident.size()},
      contiguous.owned, [](const auto& channel) { return channel->sample_view(); });
    REQUIRE(actualResident == expectedResident);
    for (auto* channel : contiguous.channels)
      REQUIRE(channel->take_storage_metrics().materializations == 0);
    REQUIRE(actualOutput.take_storage_metrics().materializations == 0);
  }
}

TEST_CASE("Contiguous ambiguity range workers preserve exact row math and synchronous lifetime") {
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  Buffers legacy, contiguous;
  populate(legacy, contiguous, 19);
  for (auto* channel : contiguous.channels) channel->resize_contiguous_for_write(Samples);
  constexpr uint32_t rows = 8, corr = 32, fft = 64, delays = 12;
  std::vector<Complex> expected(rows * delays), actual(rows * delays);
  std::mutex planner;
  RangeRowWorker caller(fft, FFTW_ESTIMATE, planner, false);
  RangeRowWorker threaded(fft, FFTW_ESTIMATE, planner, true);
  RangeRowWorker::Job oracle{legacy.channels[0]->sample_view(), legacy.channels[1]->sample_view(),
    &expected, 0, rows, corr, fft, delays, Samples, -2, 17};
  auto candidate = oracle;
  candidate.x = contiguous.channels[0]->sample_view();
  candidate.y = contiguous.channels[1]->sample_view(); candidate.rows = &actual;
  caller.executeCaller(oracle);
  threaded.start(candidate); threaded.finish();
  REQUIRE(actual == expected);
  for (auto* channel : contiguous.channels) {
    REQUIRE(channel->take_storage_metrics().materializations == 0);
    channel->clear(); // Worker has joined before its view can be overwritten.
  }
  REQUIRE(actual == expected);
}

TEST_CASE("Raw-IQ library preserves clutter rejection and recovery") {
  REQUIRE(fftw_init_threads());
  blah2::set_fftw_planner_threads(1);
  Buffers expected, actual;
  blah2::pipeline::RawIqStages extracted({-2, 4, Samples, Channels, 1, false, {}});
  expected.reference.resize_for_write(Samples);
  actual.reference.resize_for_write(Samples);
  WienerHopf::PreparedReference original(-2, 4, Samples);
  REQUIRE_FALSE(original.prepare(expected.reference));
  REQUIRE_FALSE(extracted.clutter(actual.reference, actual.channels));
  populate(expected, actual, 1);
  actual.reference.replace(actual.channels.front()->get_data());
  REQUIRE(extracted.clutter(actual.reference, actual.channels));
}

TEST_CASE("Resident map import preserves the shifted phase, beam separation and ownership")
{
  using namespace blah2::resident;
  using ResidentMap = Map<std::complex<double>>;
  for (uint32_t rows : {1u, 2u, 3u, 4u, 7u, 8u, 15u, 16u, 17u, 31u, 97u}) {
    const uint32_t cols = 19;
    ResidentMap model(rows, cols);
    model.delay = {-4, 0, 4};
    model.doppler = {-1.5, 0, 1.5};
    model.noisePower = 9.5;
    model.maxPower = 7.5;
    std::vector<std::complex<float>> bins(rows * cols);
    std::vector<std::complex<double>> beams(rows * cols);
    for (size_t i = 0; i < bins.size(); ++i) {
      bins[i] = {float(i), -float(i)};
      beams[i] = {-double(i), double(1+i%13)};
    }
    REQUIRE_THROWS_AS(importPhaseMap(model, {bins.data(), bins.size()-1}), std::invalid_argument);
    REQUIRE_THROWS_AS(importFusedMap(model, {nullptr, beams.size()}), std::runtime_error);
    auto phase = importPhaseMap(model, {bins.data(), bins.size()});
    auto fused = importFusedMap(model, {beams.data(), beams.size()});
    std::fill(bins.begin(), bins.end(), std::complex<float>{});
    std::fill(beams.begin(), beams.end(), std::complex<double>{});
    auto reference = model;
    bool exact = true;
    for (uint32_t r = 0; r < rows; ++r) {
      for (uint32_t c = 0; c < cols; ++c) {
        const double index = c * rows + (r + rows / 2 + 1) % rows;
        const std::complex<double> expected{index, -index};
        reference.data[r][c] = {-double(r * cols + c), 0.0};
        exact &= std::memcmp(&expected, &phase->data[r][c], sizeof(expected)) == 0 &&
          std::memcmp(&reference.data[r][c], &fused->data[r][c], sizeof(expected)) == 0;
      }
    }
    REQUIRE(exact);
    for (const auto* map : {phase.get(), fused.get()}) {
      REQUIRE(map->delay == model.delay);
      REQUIRE(map->doppler == model.doppler);
      REQUIRE(map->noisePower == model.noisePower);
      REQUIRE(map->maxPower == model.maxPower);
    }
    reference.set_metrics();
    fused->set_metrics();
    REQUIRE(reference.noisePower == fused->noisePower);
    REQUIRE(reference.maxPower == fused->maxPower);
    REQUIRE_THROWS_AS(ResidentMap(model, {{}}), std::invalid_argument);
  }
}
