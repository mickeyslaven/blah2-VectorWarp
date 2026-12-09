#include <catch2/catch_test_macros.hpp>

#include "data/IqData.h"
#include "process/ambiguity/Ambiguity.h"
#include "process/clutter/WienerHopf.h"
#include "process/conditioning/Atsc8VsbCodec.h"
#include "process/conditioning/IlluminatorChannelizerBank.h"
#include "process/conditioning/SubbandChannelizer.h"
#include "process/spectrum/SpectrumAnalyser.h"
#include "process/utility/FftwThreads.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Complex = std::complex<double>;
using ComplexF = std::complex<float>;

std::vector<Complex> makeDeterministicIq(std::size_t n, uint32_t seed) {
  std::vector<Complex> out(n);
  uint32_t s = seed ? seed : 1u;
  auto next = [&]() -> double {
    s = s * 1664525u + 1013904223u;
    return (double(s >> 8) / double(1u << 24)) * 2.0 - 1.0;
  };
  for (std::size_t i = 0; i < n; ++i)
    out[i] = {next(), next()};
  return out;
}

void fillIqData(IqData& dst, const std::vector<Complex>& samples) {
  for (const auto& v : samples) dst.push_back(v);
}

template <typename T>
double maxDiff(const std::vector<std::complex<T>>& a, const std::vector<std::complex<T>>& b) {
  REQUIRE(a.size() == b.size());
  double worst = 0.0;
  for (std::size_t i = 0; i < a.size(); ++i)
    worst = std::max(worst, double(std::abs(a[i] - b[i])));
  return worst;
}

} // namespace

TEST_CASE("Concurrent multi-stage FFTW planning and teardown stay race-free and exact", "[fftw][fdir]") {
  constexpr uint32_t kSamples = 4096;
  constexpr uint32_t kFs = 48000;
  const auto refVec = makeDeterministicIq(kSamples, 0x1111u);
  const auto survVec = makeDeterministicIq(kSamples, 0x2222u);

  // 1) Compute serial golden baselines for every FFTW-using DSP stage.
  std::vector<Complex> goldAmbig;
  {
    Ambiguity amb(-4, 16, -60, 60, kFs, kSamples, true);
    IqData ref(kSamples), surv(kSamples);
    fillIqData(ref, refVec); fillIqData(surv, survVec);
    amb.process(ref.view_data(), &surv);
    const auto* res = amb.result();
    for (const auto& row : res->data)
      goldAmbig.insert(goldAmbig.end(), row.begin(), row.end());
  }

  std::vector<Complex> goldClutter;
  {
    WienerHopf wh(-4, 16, kSamples);
    IqData ref(kSamples), surv(kSamples);
    fillIqData(ref, refVec); fillIqData(surv, survVec);
    REQUIRE(wh.process(&ref, &surv));
    goldClutter.assign(surv.view_data().begin(), surv.view_data().end());
  }

  std::string goldSpectrum;
  {
    SpectrumAnalyser spec(kSamples, 12000.0, 100e6, double(kFs));
    IqData ref(kSamples);
    fillIqData(ref, refVec);
    spec.process(&ref);
    goldSpectrum = ref.to_json(1000);
  }

  std::vector<std::vector<ComplexF>> wideInput(2, std::vector<ComplexF>(8192));
  for (std::size_t i = 0; i < 8192; ++i) {
    wideInput[0][i] = {static_cast<float>(refVec[i % kSamples].real()),
                       static_cast<float>(refVec[i % kSamples].imag())};
    wideInput[1][i] = {static_cast<float>(survVec[i % kSamples].real()),
                       static_cast<float>(survVec[i % kSamples].imag())};
  }
  blah2::channelizer::SubbandChannelizer::Config subCfg{};
  subCfg.inputRateHz = 192000;
  subCfg.outputRateHz = 48000;
  subCfg.centerOffsetHz = 24000.0;
  subCfg.occupiedBandwidthHz = 32000.0;
  subCfg.tapsPerPhase = 8;

  std::vector<ComplexF> goldSubband;
  {
    blah2::channelizer::SubbandChannelizer ch(subCfg, 2);
    auto out = ch.process(wideInput, 0);
    goldSubband = out.channels[0];
  }

  std::vector<blah2::channelizer::IlluminatorDefinition> defs(2);
  defs[0].id = "L0"; defs[0].frequencyHz = 100024000; defs[0].outputRateHz = 48000; defs[0].occupiedBandwidthHz = 32000;
  defs[1].id = "L1"; defs[1].frequencyHz = 99976000;  defs[1].outputRateHz = 48000; defs[1].occupiedBandwidthHz = 32000;
  std::vector<ComplexF> goldBank;
  {
    blah2::channelizer::IlluminatorChannelizerBank bank(100000000, 192000, 2, defs);
    auto out = bank.process(wideInput, 0);
    goldBank = out[0].samples.channels[0];
  }

  const auto atscSyms = blah2::conditioning::generateAtsc8VsbFields(1, 0x55AAu);
  blah2::conditioning::AtscModulationParams modP{};
  modP.sampleRateHz = 6144000.0;
  modP.symbolRateHz = blah2::conditioning::kAtscSymbolRateHz;
  std::vector<Complex> goldAtsc;
  blah2::conditioning::modulateAtscSymbolsToBaseband(atscSyms, 4096, modP, goldAtsc);

  // 2) Concurrent construct / plan / execute / destroy storm across 6 threads.
  constexpr int kIters = 12;
  std::atomic<bool> start{false};
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;

  workers.emplace_back([&] {
    while (!start.load(std::memory_order_acquire)) {}
    for (int it = 0; it < kIters; ++it) {
      Ambiguity amb(-4, 16, -60, 60, kFs, kSamples, true);
      IqData ref(kSamples), surv(kSamples);
      fillIqData(ref, refVec); fillIqData(surv, survVec);
      amb.process(ref.view_data(), &surv);
      std::vector<Complex> got;
      for (const auto& row : amb.result()->data) got.insert(got.end(), row.begin(), row.end());
      if (got.size() != goldAmbig.size() || maxDiff(got, goldAmbig) > 1e-11) ++failures;
    }
  });
  workers.emplace_back([&] {
    while (!start.load(std::memory_order_acquire)) {}
    for (int it = 0; it < kIters; ++it) {
      WienerHopf wh(-4, 16, kSamples);
      IqData ref(kSamples), surv(kSamples);
      fillIqData(ref, refVec); fillIqData(surv, survVec);
      if (!wh.process(&ref, &surv)) { ++failures; continue; }
      std::vector<Complex> got(surv.view_data().begin(), surv.view_data().end());
      if (maxDiff(got, goldClutter) > 1e-11) ++failures;
    }
  });
  workers.emplace_back([&] {
    while (!start.load(std::memory_order_acquire)) {}
    for (int it = 0; it < kIters; ++it) {
      SpectrumAnalyser spec(kSamples, 12000.0, 100e6, double(kFs));
      IqData ref(kSamples);
      fillIqData(ref, refVec);
      spec.process(&ref);
      if (ref.to_json(1000) != goldSpectrum) ++failures;
    }
  });
  workers.emplace_back([&] {
    while (!start.load(std::memory_order_acquire)) {}
    for (int it = 0; it < kIters; ++it) {
      blah2::channelizer::SubbandChannelizer ch(subCfg, 2);
      auto out = ch.process(wideInput, 0);
      if (maxDiff(out.channels[0], goldSubband) > 1e-5) ++failures;
    }
  });
  workers.emplace_back([&] {
    while (!start.load(std::memory_order_acquire)) {}
    for (int it = 0; it < kIters; ++it) {
      blah2::channelizer::IlluminatorChannelizerBank bank(100000000, 192000, 2, defs);
      auto out = bank.process(wideInput, 0);
      if (maxDiff(out[0].samples.channels[0], goldBank) > 1e-5) ++failures;
    }
  });
  workers.emplace_back([&] {
    while (!start.load(std::memory_order_acquire)) {}
    for (int it = 0; it < kIters; ++it) {
      std::vector<Complex> got;
      blah2::conditioning::modulateAtscSymbolsToBaseband(atscSyms, 4096, modP, got);
      if (maxDiff(got, goldAtsc) > 1e-11) ++failures;
    }
  });

  start.store(true, std::memory_order_release);
  for (auto& w : workers) w.join();
  REQUIRE(failures.load() == 0);
}

TEST_CASE("Steady-state FFTW execution never blocks on fftw_planner_mutex", "[fftw][fdir]") {
  constexpr uint32_t kSamples = 4096;
  constexpr uint32_t kFs = 48000;
  const auto refVec = makeDeterministicIq(kSamples, 0x3333u);
  const auto survVec = makeDeterministicIq(kSamples, 0x4444u);

  Ambiguity amb(-4, 16, -60, 60, kFs, kSamples, true);
  WienerHopf wh(-4, 16, kSamples);
  SpectrumAnalyser spec(kSamples, 12000.0, 100e6, double(kFs));

  // Hold the global planner lock on another thread while executing pre-planned
  // stages; if any steady-state fftw_execute touched fftw_planner_mutex(), this
  // would deadlock because releaseLock is set only after execution returns.
  std::atomic<bool> lockHeld{false};
  std::atomic<bool> releaseLock{false};
  std::thread holder([&] {
    std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
    lockHeld.store(true, std::memory_order_release);
    while (!releaseLock.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  while (!lockHeld.load(std::memory_order_acquire)) {}

  const auto t0 = std::chrono::steady_clock::now();
  IqData ref1(kSamples), surv1(kSamples);
  fillIqData(ref1, refVec); fillIqData(surv1, survVec);
  REQUIRE(wh.process(&ref1, &surv1));
  IqData ref2(kSamples), surv2(kSamples);
  fillIqData(ref2, refVec); fillIqData(surv2, survVec);
  amb.process(ref2.view_data(), &surv2);
  IqData ref3(kSamples);
  fillIqData(ref3, refVec);
  spec.process(&ref3);
  const double execMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - t0).count();

  releaseLock.store(true, std::memory_order_release);
  holder.join();

  CHECK(execMs >= 0.0);
}
