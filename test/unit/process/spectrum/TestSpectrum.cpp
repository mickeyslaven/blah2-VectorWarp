#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include "process/spectrum/SpectrumAnalyser.h"
#include "process/spectrum/AsyncSpectrumPublisher.h"
#include "rapidjson/document.h"
#include <atomic>
#include <cmath>
#include <complex>
#include <deque>
#include <future>
#include <mutex>
#include <random>
#include <system_error>
#include <vector>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <limits>

namespace {
using Complex = std::complex<double>;
constexpr double Pi = 3.14159265358979323846;

std::vector<Complex> selected_dft(const std::deque<Complex>& input,
  uint32_t count, uint32_t decimation)
{
  std::vector<Complex> result;
  for (uint32_t first = 0; first < count; first += decimation) {
    const uint32_t k = (first + (count + 1) / 2) % count;
    Complex sum{};
    for (uint32_t sample = 0; sample < count; ++sample)
      sum += input[sample] * std::polar(1.0, -2.0 * Pi * k * sample / count);
    result.push_back(sum / static_cast<double>(count));
  }
  return result;
}

void verify_selected_bins(uint32_t count, double bandwidth)
{
  const double sampleRate = count * 64.0;
  SpectrumAnalyser spectrum(count, bandwidth, 101234500, sampleRate);
  IqData data(count);
  std::mt19937 rng(count);
  std::uniform_real_distribution<double> value(-1.0, 1.0);
  for (uint32_t i = 0; i < count; ++i) data.push_back({value(rng), value(rng)});
  const auto input = data.view_data();
  const uint32_t decimation = static_cast<uint32_t>(std::ceil(bandwidth / 64.0));
  const auto expected = selected_dft(input, count, decimation);
  spectrum.process(&data);
  REQUIRE(data.view_data() == input);
  rapidjson::Document doc;
  doc.Parse(data.to_json(0).c_str());
  REQUIRE_FALSE(doc.HasParseError());
  REQUIRE(doc["spectrum"].Size() == expected.size());
  REQUIRE(doc["frequency"].Size() == expected.size());
  for (rapidjson::SizeType i = 0; i < doc["spectrum"].Size(); ++i) {
    CHECK_THAT(doc["spectrum"][i].GetDouble(), Catch::Matchers::WithinAbs(
      20.0 * std::log10(std::max(1e-15, std::abs(expected[i]))), .011));
    const double basebandBin = static_cast<double>(i * decimation) - count / 2;
    CHECK_THAT(doc["frequency"][i].GetDouble(), Catch::Matchers::WithinAbs(
      (101234500 + basebandBin * 64.0) / 1000.0, .011));
  }
}
}

TEST_CASE("Reference spectrum has correctly shifted, sample-rate-based frequency bins", "[spectrum]")
{
  for (const uint32_t count : {8u, 9u, 16u}) {
    const double sampleRate = count * 1000;
    IqData data(count);
    for (uint32_t i = 0; i < count; ++i)
      data.push_back(std::polar(1.0, 2 * std::acos(-1.0) * i / count));
    SpectrumAnalyser spectrum(count, 1000, 100000000, sampleRate);
    spectrum.process(&data);
    rapidjson::Document doc;
    doc.Parse(data.to_json(0).c_str());
    REQUIRE_FALSE(doc.HasParseError());
    REQUIRE(doc["frequency"].Size() == count);
    REQUIRE(doc["spectrum"].Size() == count);
    size_t peak = 0;
    for (uint32_t i = 0; i < count; ++i) {
      CHECK_THAT(doc["frequency"][i].GetDouble(),
        Catch::Matchers::WithinAbs(100000.0 + static_cast<double>(i) - count / 2, .001));
      REQUIRE(std::isfinite(doc["spectrum"][i].GetDouble()));
      if (doc["spectrum"][i].GetDouble() > doc["spectrum"][peak].GetDouble()) peak = i;
    }
    CHECK_THAT(doc["frequency"][static_cast<rapidjson::SizeType>(peak)].GetDouble(),
      Catch::Matchers::WithinAbs(100001, .001));
    CHECK_THAT(doc["spectrum"][static_cast<rapidjson::SizeType>(peak)].GetDouble(),
      Catch::Matchers::WithinAbs(0, .01));
  }
}

TEST_CASE("Zero samples and short frames cannot produce malformed spectrum JSON", "[spectrum]")
{
  IqData data(8);
  SpectrumAnalyser spectrum(8, 2000, 100000000, 8000);
  CHECK_THROWS_AS(spectrum.process(&data), std::invalid_argument);
  for (int i = 0; i < 8; ++i) data.push_back({0, 0});
  spectrum.process(&data);
  rapidjson::Document doc;
  doc.Parse(data.to_json(0).c_str());
  REQUIRE_FALSE(doc.HasParseError());
  REQUIRE(doc["frequency"].Size() == 4);
  REQUIRE(doc["spectrum"].Size() == 4);
  for (const auto& value : doc["spectrum"].GetArray()) CHECK(value.GetDouble() == -300);
  CHECK_THROWS_AS(SpectrumAnalyser(0, 2000, 100000000, 8000), std::invalid_argument);
}

TEST_CASE("Folded spectrum preserves the selected full-FFT bins", "[spectrum][regression]")
{
  // 64 / 8 is divisible, so this exercises the short folded transform.
  verify_selected_bins(64, 512);
  verify_selected_bins(72, 512); // Even input with nonzero shift remainder.
  verify_selected_bins(81, 576); // Odd divisible input, decimation nine.
}

TEST_CASE("Nondivisible and odd spectrum geometry retain the full transform", "[spectrum][regression]")
{
  // Both use decimation eight but retain VectorWarp's ceil-shaped output.
  verify_selected_bins(65, 512);
  verify_selected_bins(63, 504);
}

TEST_CASE("Native float spectrum exactly matches widened input without owning samples", "[spectrum][regression]")
{
  for (const auto& geometry : std::vector<std::pair<uint32_t, double>>{
      {1, 128}, {8, 64}, {64, 512}, {72, 512}, {81, 576},
      {65, 512}, {63, 504}, {128, 65536}, {257, 64}}) {
    const auto count = geometry.first;
    SpectrumAnalyser legacy(count, geometry.second, 101234500, count * 64.0);
    SpectrumAnalyser native(count, geometry.second, 101234500, count * 64.0);
    IqData widened(count), output(count);
    output.push_back({7, -9}); // Spectrum publication must not replace IQ.
    const auto retained = output.get_data();
    std::vector<std::complex<float>> input(count + 3);
    const auto* address = input.data();
    const auto capacity = input.capacity();
    for (unsigned pattern = 0; pattern < 5; ++pattern) {
      for (uint32_t i = 0; i < input.size(); ++i) {
        if (pattern == 0) input[i] = {0.0f, -0.0f};
        else if (pattern == 1) input[i] = i == 0 ? std::complex<float>{1, -1} : std::complex<float>{};
        else if (pattern == 2) input[i] = {float(int(i % 17) - 8) / 8, float(int(i % 23) - 11) / 16};
        else if (pattern == 3) input[i] = {std::numeric_limits<float>::denorm_min(), -std::numeric_limits<float>::min()};
        else input[i] = {(i % 2 ? -1 : 1) * std::numeric_limits<float>::max(), std::numeric_limits<float>::epsilon()};
      }
      const auto original = input;
      auto& data = widened.resize_for_write(count);
      std::copy_n(input.begin(), count, data.begin());
      legacy.process(&widened);
      native.process(input, &output);
      REQUIRE(output.to_json(1234567) == widened.to_json(1234567));
      REQUIRE(input == original);
      REQUIRE(input.data() == address);
      REQUIRE(input.capacity() == capacity);
      REQUIRE(output.get_data() == retained);
      const auto storage = output.take_storage_metrics();
      REQUIRE(storage.allocations == 0);
      REQUIRE(storage.materializations == 0);
    }
    const auto previous = output.to_json(1234567);
    input.resize(count - 1);
    CHECK_THROWS_AS(native.process(input, &output), std::invalid_argument);
    REQUIRE(output.to_json(1234567) == previous);
    CHECK_THROWS_AS(native.process(input, nullptr), std::invalid_argument);
  }
}

TEST_CASE("Single-worker folded spectrum matches automatic multi-worker output", "[spectrum][regression]")
{
  // Exceed the 1,000,000-sample / 64-decimation multi-worker threshold to verify
  // maxWorkers=1 matches the default multi-worker folded transform.
  constexpr uint32_t count = 1024000;
  constexpr double sampleRate = 2048000.0;
  constexpr double bandwidth = 2000.0;
  SpectrumAnalyser autoSpec(count, bandwidth, 551000000.0, sampleRate);
  SpectrumAnalyser singleSpec(count, bandwidth, 551000000.0, sampleRate);
  std::vector<std::complex<float>> samples(count);
  for (uint32_t i = 0; i < count; ++i) {
    const float phase = float(2.0 * Pi * double(i) * 17.0 / double(count));
    samples[i] = {std::cos(phase), std::sin(phase)};
  }
  IqData outAuto(count), outSingle(count);
  autoSpec.process(samples, &outAuto, 0u);
  singleSpec.process(samples, &outSingle, 1u);
  REQUIRE(outSingle.to_json(424242) == outAuto.to_json(424242));
}

TEST_CASE("AsyncSpectrumPublisher isolates display work with owned input, exact metadata, busy skip, epoch invalidation, and clean shutdown", "[spectrum][async][regression]")
{
  constexpr uint32_t count = 128;
  constexpr double sampleRate = 128000.0;
  constexpr double centerHz = 551000000.0;
  constexpr double bandwidth = 8000.0;

  auto makeTone = [&](double binOffset) {
    std::vector<std::complex<float>> buf(count);
    for (uint32_t i = 0; i < count; ++i) {
      const double angle = 2.0 * Pi * binOffset * double(i) / double(count);
      buf[i] = {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
    }
    return buf;
  };

  auto makeEventTime = [&](uint64_t epoch, uint64_t firstSample, uint64_t endSample, int64_t ns) {
    blah2::EventTimeProvenance meta{};
    meta.present = true;
    meta.estimateAvailable = true;
    meta.estimateNanoseconds = ns;
    meta.epoch = epoch;
    meta.firstSample = firstSample;
    meta.endSample = endSample;
    meta.sampleRate = static_cast<uint32_t>(sampleRate);
    meta.source = "usrp_uhd_device_time";
    return meta;
  };

  SECTION("Float swap preserves exact spectrum/timestamp/eventTime even when caller immediately mutates buffer")
  {
    SpectrumAnalyser expectedAnalyser(count, bandwidth, centerHz, sampleRate);
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);

    const auto toneA = makeTone(16.0);
    const auto toneB = makeTone(-24.0);
    const auto eventA = makeEventTime(3, 1000, 1000 + count, 1733800000123456789LL);
    constexpr uint64_t tsA = 1733800000123ULL;

    IqData refIq(count);
    expectedAnalyser.process(toneA, &refIq, 1u);
    const std::string expectedJson = blah2::annotate_event_time(refIq.to_json(tsA), eventA);

    std::promise<void> analyzedPromise;
    auto analyzedFuture = analyzedPromise.get_future();
    std::promise<void> releasePromise;
    auto releaseFuture = releasePromise.get_future().share();
    std::mutex outMutex;
    std::vector<std::string> published;

    blah2::spectrum::AsyncSpectrumPublisher::Options opts{};
    opts.reserveFloatBuffer = true;
    opts.nonBlockingSink = true;
    opts.maxWorkers = 1u;
    opts.beforeCommitHook = [&]() {
      analyzedPromise.set_value();
      releaseFuture.wait();
    };
    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count,
      [&](const std::string& payload) {
        std::lock_guard<std::mutex> lock(outMutex);
        published.push_back(payload);
      },
      std::move(opts));

    auto staging = toneA;
    REQUIRE(publisher.trySubmitSwap(staging, tsA, eventA, eventA.epoch));
    REQUIRE(staging.size() == count);
    // Immediately overwrite caller's staging vector with unrelated samples
    // before the background worker publishes.
    staging = toneB;

    // While the worker is busy, additional submissions must skip immediately
    // without blocking or modifying the caller buffer.
    auto skippedBuf = toneB;
    REQUIRE_FALSE(publisher.trySubmitSwap(skippedBuf, tsA + 500, eventA, eventA.epoch));
    REQUIRE(skippedBuf == toneB);
    REQUIRE_FALSE(publisher.trySubmitSwap(skippedBuf, tsA + 1000, eventA, eventA.epoch));

    analyzedFuture.wait();
    releasePromise.set_value();
    publisher.drain();
    publisher.stop();

    const auto stats = publisher.stats();
    REQUIRE(stats.submitted == 1);
    REQUIRE(stats.published == 1);
    REQUIRE(stats.skippedBusy == 2);
    REQUIRE(stats.suppressedStale == 0);
    REQUIRE(stats.processErrors == 0);
    REQUIRE(stats.publishErrors == 0);
    REQUIRE_FALSE(stats.busy);

    REQUIRE(published.size() == 1);
    REQUIRE(published.front() == expectedJson);

    rapidjson::Document doc;
    doc.Parse(published.front().c_str());
    REQUIRE_FALSE(doc.HasParseError());
    REQUIRE(doc["timestamp"].GetUint64() == tsA);
    REQUIRE(std::string(doc["eventTime"]["epoch"].GetString()) == "3");
    REQUIRE(std::string(doc["eventTime"]["firstSample"].GetString()) == "1000");
    REQUIRE(std::string(doc["eventTime"]["endSample"].GetString()) == std::to_string(1000 + count));
  }

  SECTION("FP64 copy handoff matches direct SpectrumAnalyser output byte-for-byte")
  {
    SpectrumAnalyser expectedAnalyser(count, bandwidth, centerHz, sampleRate);
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    const auto eventMeta = makeEventTime(7, 4096, 4096 + count, 1733800005000000000LL);
    constexpr uint64_t ts = 1733800005000ULL;

    IqData inputIq(count);
    for (uint32_t i = 0; i < count; ++i) {
      const double angle = 2.0 * Pi * 8.0 * double(i) / double(count);
      inputIq.push_back({std::cos(angle), std::sin(angle)});
    }
    expectedAnalyser.process(&inputIq, 1u);
    const std::string expectedJson = blah2::annotate_event_time(inputIq.to_json(ts), eventMeta);

    std::vector<std::string> published;
    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count,
      [&](const std::string& payload) { published.push_back(payload); },
      /*reserveFloatBuffer=*/false, /*maxWorkers=*/1u);

    REQUIRE(publisher.trySubmitCopy(inputIq.sample_view(), ts, eventMeta, eventMeta.epoch));
    publisher.drain();
    publisher.stop();

    REQUIRE(published.size() == 1);
    REQUIRE(published.front() == expectedJson);
  }

  SECTION("Epoch invalidation suppresses stale-epoch publication while allowing subsequent epoch")
  {
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    const auto tone0 = makeTone(16.0);
    const auto tone1 = makeTone(-16.0);
    const auto event0 = makeEventTime(0, 0, count, 1733800010000000000LL);
    const auto event1 = makeEventTime(1, count, 2 * count, 1733800010500000000LL);

    std::atomic<int> callIndex{0};
    std::promise<void> firstAnalyzed;
    auto firstAnalyzedFuture = firstAnalyzed.get_future();
    std::promise<void> releaseFirst;
    auto releaseFirstFuture = releaseFirst.get_future().share();
    std::mutex outMutex;
    std::vector<std::string> published;

    blah2::spectrum::AsyncSpectrumPublisher::Options opts{};
    opts.reserveFloatBuffer = true;
    opts.nonBlockingSink = true;
    opts.maxWorkers = 1u;
    opts.beforeCommitHook = [&]() {
      if (callIndex.fetch_add(1) == 0) {
        firstAnalyzed.set_value();
        releaseFirstFuture.wait();
      }
    };
    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count,
      [&](const std::string& payload) {
        std::lock_guard<std::mutex> lock(outMutex);
        published.push_back(payload);
      },
      std::move(opts));

    auto buf0 = tone0;
    REQUIRE(publisher.trySubmitSwap(buf0, 1733800010000ULL, event0, event0.epoch));
    firstAnalyzedFuture.wait();
    publisher.invalidateEpoch();
    releaseFirst.set_value();
    publisher.drain();

    auto statsAfterReset = publisher.stats();
    REQUIRE(statsAfterReset.published == 0);
    REQUIRE(statsAfterReset.suppressedStale == 1);

    auto buf1 = tone1;
    REQUIRE(publisher.trySubmitSwap(buf1, 1733800010500ULL, event1, event1.epoch));
    publisher.drain();
    publisher.stop();

    const auto finalStats = publisher.stats();
    REQUIRE(finalStats.published == 1);
    REQUIRE(finalStats.suppressedStale == 1);
    REQUIRE(published.size() == 1);

    rapidjson::Document doc;
    doc.Parse(published.front().c_str());
    REQUIRE_FALSE(doc.HasParseError());
    REQUIRE(doc["timestamp"].GetUint64() == 1733800010500ULL);
    REQUIRE(std::string(doc["eventTime"]["epoch"].GetString()) == "1");
  }

  SECTION("Publish exceptions are isolated and shutdown never hangs")
  {
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    const auto tone = makeTone(8.0);
    const auto eventMeta = makeEventTime(2, 0, count, 1733800020000000000LL);

    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count,
      [](const std::string&) { throw std::runtime_error("simulated closed sink"); },
      /*reserveFloatBuffer=*/true, /*maxWorkers=*/1u);

    auto buf = tone;
    REQUIRE(publisher.trySubmitSwap(buf, 1733800020000ULL, eventMeta, eventMeta.epoch));
    publisher.drain();
    publisher.stop();

    const auto stats = publisher.stats();
    REQUIRE(stats.submitted == 1);
    REQUIRE(stats.published == 0);
    REQUIRE(stats.publishErrors == 1);
    REQUIRE_FALSE(stats.busy);
  }

  SECTION("Linearizable non-blocking commit boundary prevents post-invalidation stale enqueue")
  {
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    const auto tone0 = makeTone(16.0);
    const auto event0 = makeEventTime(10, 0, count, 1733800030000000000LL);

    std::promise<void> inEnqueue;
    auto inEnqueueFuture = inEnqueue.get_future();
    std::promise<void> releaseEnqueue;
    auto releaseEnqueueFuture = releaseEnqueue.get_future().share();
    std::atomic<bool> invalidateReturned{false};
    std::atomic<bool> enqueueFinishedBeforeInvalidateReturn{false};
    std::vector<std::string> queue;

    blah2::spectrum::AsyncSpectrumPublisher::Options opts{};
    opts.reserveFloatBuffer = true;
    opts.nonBlockingSink = true;
    opts.maxWorkers = 1u;
    opts.onInvalidate = [&]() { queue.clear(); };

    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count,
      [&](const std::string& payload) {
        inEnqueue.set_value();
        releaseEnqueueFuture.wait();
        queue.push_back(payload);
        enqueueFinishedBeforeInvalidateReturn.store(
          !invalidateReturned.load(std::memory_order_acquire),
          std::memory_order_release);
      },
      std::move(opts));

    auto buf = tone0;
    REQUIRE(publisher.trySubmitSwap(buf, 1733800030000ULL, event0, event0.epoch));
    inEnqueueFuture.wait();

    // Start invalidateEpoch() concurrently while worker holds commitMutex_ inside enqueue:
    // invalidateEpoch() MUST wait for the atomic enqueue to finish (never return while old
    // enqueue is still pending), and onInvalidate then clears the stale queued frame.
    std::thread invalidator([&]() {
      publisher.invalidateEpoch();
      invalidateReturned.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    REQUIRE_FALSE(invalidateReturned.load(std::memory_order_acquire));
    releaseEnqueue.set_value();
    invalidator.join();

    REQUIRE(enqueueFinishedBeforeInvalidateReturn.load(std::memory_order_acquire));
    REQUIRE(queue.empty());
    publisher.drain();
    publisher.stop();
  }

  SECTION("Blocking slow socket I/O never blocks invalidateEpoch() and queued stale outbox frames are evicted")
  {
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    const auto tone0 = makeTone(8.0);
    const auto tone1 = makeTone(16.0);
    const auto tone2 = makeTone(-24.0);
    const auto event0 = makeEventTime(20, 0, count, 1733800040000000000LL);
    const auto event1 = makeEventTime(20, count, 2 * count, 1733800040500000000LL);
    const auto event2 = makeEventTime(21, 2 * count, 3 * count, 1733800041000000000LL);

    std::atomic<int> sendIndex{0};
    std::promise<void> firstSendEntered;
    auto firstSendEnteredFuture = firstSendEntered.get_future();
    std::promise<void> releaseFirstSend;
    auto releaseFirstSendFuture = releaseFirstSend.get_future().share();
    std::mutex outMutex;
    std::vector<uint64_t> publishedTimestamps;

    blah2::spectrum::AsyncSpectrumPublisher::Options opts{};
    opts.reserveFloatBuffer = true;
    opts.nonBlockingSink = false; // Blocking transport path (replay mode)
    opts.maxWorkers = 1u;

    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count,
      [&](const std::string& payload) {
        if (sendIndex.fetch_add(1) == 0) {
          firstSendEntered.set_value();
          releaseFirstSendFuture.wait();
        }
        rapidjson::Document doc;
        doc.Parse(payload.c_str());
        std::lock_guard<std::mutex> lock(outMutex);
        publishedTimestamps.push_back(doc["timestamp"].GetUint64());
      },
      std::move(opts));

    // Unwind-safe release guard declared AFTER publisher so any failing REQUIRE
    // unblocks the simulated slow sink before ~AsyncSpectrumPublisher() joins sender_.
    struct ReleaseGuard {
      std::promise<void>& promise;
      bool released = false;
      void release() noexcept {
        if (!released) {
          released = true;
          promise.set_value();
        }
      }
      ~ReleaseGuard() noexcept { release(); }
    } releaseGuard{releaseFirstSend};

    // Frame 0 commits and blocks sender_ inside simulated slow socket write.
    auto buf0 = tone0;
    REQUIRE(publisher.trySubmitSwap(buf0, 1733800040000ULL, event0, event0.epoch));
    REQUIRE(firstSendEnteredFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    // Frame 1 (same old epoch 20) analyzes and queues in outbox_ while sender_ is blocked.
    // firstSendEntered proves sender_ woke, but worker_ may still be clearing busy_ on
    // contended/ARM schedulers; retry submission cleanly within a bounded window.
    auto buf1 = tone1;
    const auto submitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool frame1Submitted = false;
    while (!frame1Submitted && std::chrono::steady_clock::now() < submitDeadline) {
      frame1Submitted = publisher.trySubmitSwap(buf1, 1733800040500ULL, event1, event1.epoch);
      if (!frame1Submitted) std::this_thread::yield();
    }
    REQUIRE(frame1Submitted);
    const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!publisher.stats().outboxQueued && std::chrono::steady_clock::now() < waitDeadline)
      std::this_thread::yield();
    REQUIRE(publisher.stats().outboxQueued);

    // invalidateEpoch() MUST return immediately even while sender_ is blocked in slow I/O,
    // and MUST evict frame 1 from outbox_.
    const auto invStart = std::chrono::steady_clock::now();
    publisher.invalidateEpoch();
    const auto invMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - invStart).count();
    REQUIRE(invMs < 50.0);

    // Unblock slow frame 0 send; frame 1 must NOT be published.
    releaseGuard.release();
    publisher.drain();

    // Subsequent epoch-21 frame 2 must still publish cleanly.
    auto buf2 = tone2;
    REQUIRE(publisher.trySubmitSwap(buf2, 1733800041000ULL, event2, event2.epoch));
    publisher.drain();
    publisher.stop();

    const auto stats = publisher.stats();
    REQUIRE(stats.published == 2);
    REQUIRE(stats.suppressedStale == 1);
    REQUIRE(publishedTimestamps == std::vector<uint64_t>{1733800040000ULL, 1733800041000ULL});
  }

  SECTION("Partial startup thread failure cleanly signals and joins already-started sender thread")
  {
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    std::atomic<int> spawns{0};
    std::atomic<int> publishCalls{0};

    blah2::spectrum::AsyncSpectrumPublisher::Options opts{};
    opts.reserveFloatBuffer = true;
    opts.nonBlockingSink = false; // Starts sender_ first, then worker_.
    opts.maxWorkers = 1u;
    opts.threadFactory = [&](std::function<void()> entry) -> std::thread {
      const int idx = spawns.fetch_add(1, std::memory_order_acq_rel);
      if (idx == 0) {
        return std::thread(std::move(entry));
      }
      throw std::system_error(
        std::make_error_code(std::errc::resource_unavailable_try_again),
        "simulated worker thread exhaustion");
    };

    REQUIRE_THROWS_AS(
      blah2::spectrum::AsyncSpectrumPublisher(
        asyncAnalyser, count,
        [&](const std::string&) { publishCalls.fetch_add(1, std::memory_order_relaxed); },
        std::move(opts)),
      std::system_error);
    REQUIRE(spawns.load(std::memory_order_acquire) == 2);
    REQUIRE(publishCalls.load(std::memory_order_acquire) == 0);

    // Also verify clean exception propagation when the very first thread throws.
    blah2::spectrum::AsyncSpectrumPublisher::Options failFirstOpts{};
    failFirstOpts.nonBlockingSink = true;
    failFirstOpts.threadFactory = [](std::function<void()>) -> std::thread {
      throw std::system_error(
        std::make_error_code(std::errc::resource_unavailable_try_again),
        "simulated first thread exhaustion");
    };
    REQUIRE_THROWS_AS(
      blah2::spectrum::AsyncSpectrumPublisher(
        asyncAnalyser, count,
        [](const std::string&) {},
        std::move(failFirstOpts)),
      std::system_error);
  }

  SECTION("Commit-only overflow updates drop counters without synchronous stderr logging so reset and stop return immediately")
  {
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    const auto tone0 = makeTone(8.0);
    const auto tone1 = makeTone(16.0);
    const auto event0 = makeEventTime(30, 0, count, 1733800050000000000LL);
    const auto event1 = makeEventTime(30, count, 2 * count, 1733800050500000000LL);

    std::mutex queueMutex;
    std::deque<std::string> queue;
    std::atomic<uint64_t> dropOverwritten{0};

    blah2::spectrum::AsyncSpectrumPublisher::Options opts{};
    opts.reserveFloatBuffer = true;
    opts.nonBlockingSink = true;
    opts.maxWorkers = 1u;
    opts.onInvalidate = [&]() {
      std::lock_guard<std::mutex> lock(queueMutex);
      queue.clear();
    };
    opts.commitEnqueue = [&](const std::string& payload) -> int {
      std::lock_guard<std::mutex> lock(queueMutex);
      const bool evicted = !queue.empty();
      if (evicted) {
        queue.pop_front();
        dropOverwritten.fetch_add(1, std::memory_order_relaxed);
      }
      queue.push_back(payload);
      return evicted ? 1 : 0;
    };

    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count, nullptr, std::move(opts));

    auto buf0 = tone0;
    REQUIRE(publisher.trySubmitSwap(buf0, 1733800050000ULL, event0, event0.epoch));
    publisher.drain();
    auto buf1 = tone1;
    REQUIRE(publisher.trySubmitSwap(buf1, 1733800050500ULL, event1, event1.epoch));
    publisher.drain();

    REQUIRE(dropOverwritten.load(std::memory_order_relaxed) == 1);
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      REQUIRE(queue.size() == 1);
    }

    const auto t0 = std::chrono::steady_clock::now();
    publisher.invalidateEpoch();
    publisher.stop();
    const double closeMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - t0).count();
    REQUIRE(closeMs < 50.0);
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      REQUIRE(queue.empty());
    }
    REQUIRE(publisher.stats().published == 2);
  }

  SECTION("One-shot job staging allocation failure leaves caller buffer intact and subsequent submission succeeds")
  {
    SpectrumAnalyser asyncAnalyser(count, bandwidth, centerHz, sampleRate);
    const auto tone0 = makeTone(12.0);
    const auto tone1 = makeTone(-20.0);
    const auto event0 = makeEventTime(40, 0, count, 1733800060000000000LL);
    const auto event1 = makeEventTime(40, count, 2 * count, 1733800060500000000LL);

    std::atomic<int> stageCalls{0};
    std::vector<std::string> published;
    blah2::spectrum::AsyncSpectrumPublisher::Options opts{};
    opts.reserveFloatBuffer = true;
    opts.reserveDoubleBuffer = true;
    opts.nonBlockingSink = true;
    opts.maxWorkers = 1u;
    opts.beforeStageJobHook = [&]() {
      const int n = stageCalls.fetch_add(1, std::memory_order_acq_rel);
      if (n == 0 || n == 2) throw std::bad_alloc();
    };

    blah2::spectrum::AsyncSpectrumPublisher publisher(
      asyncAnalyser, count,
      [&](const std::string& payload) { published.push_back(payload); },
      std::move(opts));

    // Float swap path: first staging throws bad_alloc through the exact
    // production const-ref entry seam; must return false without throwing onto
    // radar thread, preserve callerBuffer, and allow next submit.
    auto floatBuf = tone0;
    REQUIRE_FALSE(publisher.trySubmitSwap(floatBuf, 1733800060000ULL, event0, event0.epoch));
    REQUIRE(floatBuf == tone0);
    REQUIRE_FALSE(publisher.stats().busy);
    REQUIRE(publisher.stats().processErrors == 1);

    auto floatBufNext = tone1;
    REQUIRE(publisher.trySubmitSwap(floatBufNext, 1733800060500ULL, event1, event1.epoch));
    publisher.drain();
    REQUIRE(publisher.stats().published == 1);

    // FP64 copy path: third staging throws bad_alloc through the exact
    // production const-ref entry seam; must return false cleanly and allow
    // subsequent FP64 submission to succeed.
    IqData iq(count);
    for (uint32_t i = 0; i < count; ++i) iq.push_back({double(tone0[i].real()), double(tone0[i].imag())});
    REQUIRE_FALSE(publisher.trySubmitCopy(iq.sample_view(), 1733800061000ULL, event0, event0.epoch));
    REQUIRE_FALSE(publisher.stats().busy);
    REQUIRE(publisher.stats().processErrors == 2);

    REQUIRE(publisher.trySubmitCopy(iq.sample_view(), 1733800061500ULL, event1, event1.epoch));
    publisher.drain();
    publisher.stop();

    const auto stats = publisher.stats();
    REQUIRE(stats.published == 2);
    REQUIRE(stats.processErrors == 2);
    REQUIRE_FALSE(stats.busy);
    REQUIRE(published.size() == 2);
  }
}

// Explicitly selected, bounded benchmark; excluded from ordinary unit runs.
// Alternate order to avoid assigning cache/thermal bias to one implementation.
TEST_CASE("Native float full CPI spectrum benchmark", "[.benchmark][spectrum]")
{
  constexpr uint32_t count = 12288000;
  std::vector<std::complex<float>> input(count);
  for (uint32_t i = 0; i < count; ++i)
    input[i] = {float(int(i % 251) - 125) / 128, float(int(i % 257) - 128) / 128};
  SpectrumAnalyser legacy(count, 2000, 527000000, 24576000);
  SpectrumAnalyser native(count, 2000, 527000000, 24576000);
  IqData widened(count), output(count);
  std::vector<double> legacyTimes, nativeTimes;
  const auto run = [&](bool direct) {
    const auto started = std::chrono::steady_clock::now();
    if (direct) native.process(input, &output);
    else {
      auto& data = widened.resize_for_write(count);
      std::copy(input.begin(), input.end(), data.begin());
      legacy.process(&widened);
    }
    auto json = (direct ? output : widened).to_json(1234567);
    const double elapsed = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    return std::make_pair(elapsed, std::move(json));
  };
  const auto coldLegacy = run(false);
  const auto coldNative = run(true);
  REQUIRE(coldLegacy.second == coldNative.second);
  for (unsigned iteration = 0; iteration < 9; ++iteration) {
    auto first = run(iteration % 2 != 0);
    auto second = run(iteration % 2 == 0);
    REQUIRE(first.second == second.second);
    legacyTimes.push_back(iteration % 2 ? second.first : first.first);
    nativeTimes.push_back(iteration % 2 ? first.first : second.first);
    REQUIRE(output.get_length() == 0);
    std::cout << "SPECTRUM_BENCH iteration=" << iteration
      << " samples=" << count << " legacy_ms=" << legacyTimes.back()
      << " native_ms=" << nativeTimes.back() << '\n';
  }
  std::sort(legacyTimes.begin(), legacyTimes.end());
  std::sort(nativeTimes.begin(), nativeTimes.end());
  std::cout << "SPECTRUM_BENCH_SUMMARY pairs=9 samples=" << count
    << " cold_legacy_ms=" << coldLegacy.first << " cold_native_ms=" << coldNative.first
    << " legacy_p50_ms=" << legacyTimes[4] << " native_p50_ms=" << nativeTimes[4]
    << " legacy_max_ms=" << legacyTimes.back() << " native_max_ms=" << nativeTimes.back()
    << " eliminated_fp64_sample_bytes=" << uint64_t(count) * sizeof(std::complex<double>)
    << " avoided_sample_read_write_bytes=" << uint64_t(count) * sizeof(std::complex<double>) * 2
    << '\n';
}
