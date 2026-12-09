#include "capture/usrp/UsrpIngress.h"
#include "data/CanonicalSignal.h"
#include "data/IqData.h"
#include "process/ambiguity/Ambiguity.h"
#include "process/analysis/MultiIlluminatorRadar.h"
#include "process/clutter/WienerHopf.h"
#include "process/conditioning/SubbandChannelizer.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

std::vector<std::complex<double>> synthetic_tone(size_t count, double phaseScale, double freq) {
  std::vector<std::complex<double>> out(count);
  for (size_t i = 0; i < count; ++i) {
    const double t = static_cast<double>(i);
    const double a = freq * t + phaseScale;
    out[i] = std::complex<double>(std::cos(a) + 0.35 * std::cos(2.7 * a),
                                  std::sin(a) - 0.25 * std::sin(1.9 * a));
  }
  return out;
}

blah2::multi_illuminator::RadarConfig make_bulkhead_config() {
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = 0.1;
  config.delayMin = -2;
  config.delayMax = 20;
  config.dopplerMin = -100;
  config.dopplerMax = 100;
  config.clutterDelayMin = -2;
  config.clutterDelayMax = 4;
  config.pfa = 0.001;
  config.guardCells = 1;
  config.trainingCells = 4;
  config.minimumDelay = 3;
  config.minimumDopplerHz = 5;
  config.centroidRadius = 2;
  config.laneWorkers = 2;
  config.reference.analysisSamples = 256;
  config.trackerM = 1;
  config.trackerN = 1;
  config.trackerDelete = 2;
  config.accelerationMode = "cpu";
  // Disable clutter so injected NaN hits Ambiguity's runtime_error throw,
  // directly exercising RadarBank's per-lane try/catch bulkhead.
  config.stages.clutter = false;
  return config;
}

blah2::iq::SignalBlock make_signal_block(
    const std::string& id,
    uint64_t frequencyHz,
    uint64_t firstInputSample,
    size_t count,
    bool injectNan) {
  blah2::iq::SignalBlock block;
  block.id = id;
  block.frequencyHz = frequencyHz;
  block.samples.firstInputSample = firstInputSample;
  block.samples.hasFirstInputSample = true;
  block.samples.inputSamplesPerOutput = 1;
  block.samples.channels.resize(2);
  const auto refD = synthetic_tone(count, 0.1, 0.13);
  const auto survD = synthetic_tone(count, 0.4, 0.13);
  block.samples.channels[0].resize(count);
  block.samples.channels[1].resize(count);
  for (size_t i = 0; i < count; ++i) {
    block.samples.channels[0][i] = std::complex<float>(static_cast<float>(refD[i].real()),
                                                       static_cast<float>(refD[i].imag()));
    block.samples.channels[1][i] = std::complex<float>(static_cast<float>(survD[i].real()),
                                                       static_cast<float>(survD[i].imag()));
  }
  // Add a distinct target echo in surveillance so ambiguity maps have non-trivial structure.
  constexpr double kPi = 3.14159265358979323846;
  for (size_t i = 6; i < count; ++i) {
    const double doppler = 2.0 * kPi * 35.0 * static_cast<double>(i) / 20000.0;
    const auto echo = 0.15 * refD[i - 6] * std::complex<double>(std::cos(doppler), std::sin(doppler));
    block.samples.channels[1][i] += std::complex<float>(static_cast<float>(echo.real()),
                                                        static_cast<float>(echo.imag()));
  }
  if (injectNan) {
    block.samples.channels[1][count / 2] =
      std::complex<float>(std::numeric_limits<float>::quiet_NaN(), 0.0f);
  }
  return block;
}

} // namespace

TEST_CASE("Multi-illuminator per-lane bulkhead isolates single-lane faults and self-recovers", "[fdir][bulkhead]") {
  using namespace blah2;
  constexpr uint32_t kRate = 20000;
  constexpr size_t kCpiSamples = 2000;

  const std::vector<iq::SignalDefinition> definitions = {
    {"ch-fault", 500000000ULL, kRate, kRate, 16},
    {"ch-clean-a", 506000000ULL, kRate, kRate, 16},
    {"ch-clean-b", 512000000ULL, kRate, kRate, 16},
  };

  auto config = make_bulkhead_config();
  pipeline::RadarBank bulkheadBank(kRate, 2, definitions, config);
  pipeline::RadarBank referenceBank(kRate, 2, definitions, config);

  // Run 3 CPIs where lane 0 has an injected NaN fault while lanes 1 & 2 stay clean.
  for (uint64_t cpi = 0; cpi < 3; ++cpi) {
    const uint64_t first = cpi * kCpiSamples;
    std::vector<iq::SignalBlock> faultedInputs = {
      make_signal_block("ch-fault", 500000000ULL, first, kCpiSamples, true),
      make_signal_block("ch-clean-a", 506000000ULL, first, kCpiSamples, false),
      make_signal_block("ch-clean-b", 512000000ULL, first, kCpiSamples, false),
    };
    std::vector<iq::SignalBlock> cleanInputs = {
      make_signal_block("ch-fault", 500000000ULL, first, kCpiSamples, false),
      make_signal_block("ch-clean-a", 506000000ULL, first, kCpiSamples, false),
      make_signal_block("ch-clean-b", 512000000ULL, first, kCpiSamples, false),
    };

    const auto bulkheadFrames = bulkheadBank.process(faultedInputs);
    const auto referenceFrames = referenceBank.process(cleanInputs);

    // Faulted lane is isolated, while both healthy sibling lanes still produce outputs.
    REQUIRE(bulkheadFrames.size() == 2);
    REQUIRE(referenceFrames.size() == 3);

    // Sibling lane maps must be bit-exact identical to the all-clean reference run.
    for (size_t idx = 0; idx < 2; ++idx) {
      const auto& actual = bulkheadFrames[idx];
      const auto& expected = referenceFrames[idx + 1];
      REQUIRE(actual.illuminatorId == expected.illuminatorId);
      REQUIRE(actual.map != nullptr);
      REQUIRE(expected.map != nullptr);
      REQUIRE(actual.map->data == expected.map->data);
      REQUIRE(actual.detections->to_json(1) == expected.detections->to_json(1));
    }

    const auto health = bulkheadBank.laneHealth();
    REQUIRE(health.size() == 3);
    REQUIRE(health[0].illuminatorId == "ch-fault");
    REQUIRE(health[0].consecutiveFaults == cpi + 1);
    REQUIRE(health[0].healthState == (cpi + 1 >= 3 ? "isolated" : "degraded"));
    REQUIRE(health[1].healthState == "nominal");
    REQUIRE(health[1].consecutiveFaults == 0);
    REQUIRE(health[2].healthState == "nominal");
    REQUIRE(health[2].consecutiveFaults == 0);
  }

  // Feed a clean CPI to all 3 lanes: lane 0 must self-recover to nominal.
  const uint64_t recoveryFirst = 3 * kCpiSamples;
  const auto recoveredFrames = bulkheadBank.process({
    make_signal_block("ch-fault", 500000000ULL, recoveryFirst, kCpiSamples, false),
    make_signal_block("ch-clean-a", 506000000ULL, recoveryFirst, kCpiSamples, false),
    make_signal_block("ch-clean-b", 512000000ULL, recoveryFirst, kCpiSamples, false),
  });
  REQUIRE(recoveredFrames.size() == 3);
  const auto recoveredHealth = bulkheadBank.laneHealth();
  for (const auto& lane : recoveredHealth) {
    REQUIRE(lane.healthState == "nominal");
    REQUIRE(lane.consecutiveFaults == 0);
  }
  REQUIRE(recoveredHealth[0].recoveryCount == 1);
  REQUIRE(recoveredHealth[0].lastFaultTimestampMs > 0);
  REQUIRE(recoveredHealth[0].lastRecoveryTimestampMs >= recoveredHealth[0].lastFaultTimestampMs);
  REQUIRE_FALSE(recoveredHealth[0].lastRecoveredReason.empty());
}

TEST_CASE("Deferred product drain isolates single-lane faults while siblings publish on cadence", "[fdir][drain]") {
  using namespace blah2;
  constexpr uint32_t kRate = 20000;
  constexpr size_t kCpiSamples = 2000;
  const std::vector<iq::SignalDefinition> definitions = {
    {"ch-fault", 500000000ULL, kRate, kRate, 16},
    {"ch-clean-a", 506000000ULL, kRate, kRate, 16},
    {"ch-clean-b", 512000000ULL, kRate, kRate, 16},
  };
  auto config = make_bulkhead_config();
  pipeline::RadarBank bank(kRate, 2, definitions, config);

  size_t faultFrames = 0, cleanAFrames = 0, cleanBFrames = 0;
  const auto tally = [&](const std::vector<pipeline::RadarFrame>& frames) {
    for (const auto& f : frames) {
      if (f.illuminatorId == "ch-fault") ++faultFrames;
      else if (f.illuminatorId == "ch-clean-a") ++cleanAFrames;
      else if (f.illuminatorId == "ch-clean-b") ++cleanBFrames;
    }
  };

  // CPI 0: all clean (pipelined -> queued into productExecutor)
  tally(bank.processPipelined({
    make_signal_block("ch-fault", 500000000ULL, 0, kCpiSamples, false),
    make_signal_block("ch-clean-a", 506000000ULL, 0, kCpiSamples, false),
    make_signal_block("ch-clean-b", 512000000ULL, 0, kCpiSamples, false),
  }));
  // CPI 1 & 2: lane 0 faults while lanes 1 & 2 stay clean on cadence.
  for (uint64_t cpi = 1; cpi <= 2; ++cpi) {
    tally(bank.processPipelined({
      make_signal_block("ch-fault", 500000000ULL, cpi * kCpiSamples, kCpiSamples, true),
      make_signal_block("ch-clean-a", 506000000ULL, cpi * kCpiSamples, kCpiSamples, false),
      make_signal_block("ch-clean-b", 512000000ULL, cpi * kCpiSamples, kCpiSamples, false),
    }));
  }
  const auto midHealth = bank.laneHealth();
  REQUIRE(midHealth[0].healthState == "degraded");
  REQUIRE(midHealth[0].consecutiveFaults == 2);
  REQUIRE(midHealth[1].healthState == "nominal");
  REQUIRE(midHealth[2].healthState == "nominal");

  // CPI 3: lane 0 recovers, then drain() flushes all deferred products cleanly.
  tally(bank.processPipelined({
    make_signal_block("ch-fault", 500000000ULL, 3 * kCpiSamples, kCpiSamples, false),
    make_signal_block("ch-clean-a", 506000000ULL, 3 * kCpiSamples, kCpiSamples, false),
    make_signal_block("ch-clean-b", 512000000ULL, 3 * kCpiSamples, kCpiSamples, false),
  }));
  tally(bank.drain());

  // Healthy siblings published all 4 CPIs on cadence; faulted lane published CPI 0 & 3 (2 CPIs) and recovered.
  REQUIRE(cleanAFrames == 4);
  REQUIRE(cleanBFrames == 4);
  REQUIRE(faultFrames == 2);
  const auto endHealth = bank.laneHealth();
  REQUIRE(endHealth[0].healthState == "nominal");
  REQUIRE(endHealth[0].consecutiveFaults == 0);
  REQUIRE(endHealth[0].recoveryCount == 1);
  REQUIRE(endHealth[0].lastRecoveryTimestampMs > 0);
}

TEST_CASE("Two lanes faulting concurrently in the same batch leave third publishing and both recover", "[fdir][concurrent-dual-fault]") {
  using namespace blah2;
  constexpr uint32_t kRate = 20000;
  constexpr size_t kCpiSamples = 2000;
  const std::vector<iq::SignalDefinition> definitions = {
    {"ch-fault-a", 500000000ULL, kRate, kRate, 16},
    {"ch-fault-b", 506000000ULL, kRate, kRate, 16},
    {"ch-healthy", 512000000ULL, kRate, kRate, 16},
  };
  auto config = make_bulkhead_config();
  // Use 3 lane workers so ch-fault-a, ch-fault-b, and ch-healthy execute in parallel.
  config.laneWorkers = 3;
  pipeline::RadarBank bank(kRate, 2, definitions, config);
  pipeline::RadarBank referenceBank(kRate, 2, definitions, config);

  size_t faultAFrames = 0, faultBFrames = 0, healthyFrames = 0;
  const auto tally = [&](const std::vector<pipeline::RadarFrame>& frames) {
    for (const auto& f : frames) {
      if (f.illuminatorId == "ch-fault-a") ++faultAFrames;
      else if (f.illuminatorId == "ch-fault-b") ++faultBFrames;
      else if (f.illuminatorId == "ch-healthy") ++healthyFrames;
    }
  };

  // CPI 0: all 3 lanes clean
  tally(bank.process({
    make_signal_block("ch-fault-a", 500000000ULL, 0, kCpiSamples, false),
    make_signal_block("ch-fault-b", 506000000ULL, 0, kCpiSamples, false),
    make_signal_block("ch-healthy", 512000000ULL, 0, kCpiSamples, false),
  }));
  (void)referenceBank.process({
    make_signal_block("ch-fault-a", 500000000ULL, 0, kCpiSamples, false),
    make_signal_block("ch-fault-b", 506000000ULL, 0, kCpiSamples, false),
    make_signal_block("ch-healthy", 512000000ULL, 0, kCpiSamples, false),
  });

  // CPI 1: BOTH ch-fault-a AND ch-fault-b fault concurrently in the same parallel batch!
  // ch-healthy must keep publishing bit-exact frames on cadence with zero missed CPIs.
  const auto faultStart = std::chrono::steady_clock::now();
  const auto faultBatch = bank.process({
    make_signal_block("ch-fault-a", 500000000ULL, kCpiSamples, kCpiSamples, true),
    make_signal_block("ch-fault-b", 506000000ULL, kCpiSamples, kCpiSamples, true),
    make_signal_block("ch-healthy", 512000000ULL, kCpiSamples, kCpiSamples, false),
  });
  const auto refBatch = referenceBank.process({
    make_signal_block("ch-fault-a", 500000000ULL, kCpiSamples, kCpiSamples, false),
    make_signal_block("ch-fault-b", 506000000ULL, kCpiSamples, kCpiSamples, false),
    make_signal_block("ch-healthy", 512000000ULL, kCpiSamples, kCpiSamples, false),
  });
  REQUIRE(faultBatch.size() == 1);
  REQUIRE(faultBatch[0].illuminatorId == "ch-healthy");
  REQUIRE(faultBatch[0].map->data == refBatch[2].map->data);
  tally(faultBatch);

  const auto midHealth = bank.laneHealth();
  REQUIRE(midHealth[0].healthState == "degraded");
  REQUIRE(midHealth[0].consecutiveFaults == 1);
  REQUIRE(midHealth[0].rejectedCpis == 1);
  REQUIRE(midHealth[1].healthState == "degraded");
  REQUIRE(midHealth[1].consecutiveFaults == 1);
  REQUIRE(midHealth[1].rejectedCpis == 1);
  REQUIRE(midHealth[2].healthState == "nominal");
  REQUIRE(midHealth[2].consecutiveFaults == 0);
  REQUIRE(midHealth[2].rejectedCpis == 0);

  // CPI 2: clean input -> BOTH faulted lanes recover cleanly on the next CPI!
  const auto recoveryBatch = bank.process({
    make_signal_block("ch-fault-a", 500000000ULL, 2 * kCpiSamples, kCpiSamples, false),
    make_signal_block("ch-fault-b", 506000000ULL, 2 * kCpiSamples, kCpiSamples, false),
    make_signal_block("ch-healthy", 512000000ULL, 2 * kCpiSamples, kCpiSamples, false),
  });
  const double recoveryMs = std::chrono::duration<double, std::milli>(
    std::chrono::steady_clock::now() - faultStart).count();
  REQUIRE(recoveryBatch.size() == 3);
  tally(recoveryBatch);

  REQUIRE(healthyFrames == 3);
  REQUIRE(faultAFrames == 2); // Missed exactly 1 CPI (CPI 1)
  REQUIRE(faultBFrames == 2); // Missed exactly 1 CPI (CPI 1)
  const auto endHealth = bank.laneHealth();
  for (size_t i = 0; i < 2; ++i) {
    REQUIRE(endHealth[i].healthState == "nominal");
    REQUIRE(endHealth[i].consecutiveFaults == 0);
    REQUIRE(endHealth[i].rejectedCpis == 1);
    REQUIRE(endHealth[i].recoveryCount == 1);
    REQUIRE(endHealth[i].lastRecoveryTimestampMs >= endHealth[i].lastFaultTimestampMs);
  }
  REQUIRE(endHealth[2].healthState == "nominal");
  REQUIRE(endHealth[2].rejectedCpis == 0);
  REQUIRE(endHealth[2].recoveryCount == 0);
  std::cout << "Concurrent dual-lane fault recovery: ch-fault-a missed=1 CPI, ch-fault-b missed=1 CPI, ch-healthy missed=0 CPIs, recovery_wall_ms="
            << recoveryMs << "\n";
}

TEST_CASE("Single-lane node recovers from a single bad CPI without terminating", "[fdir][single-lane]") {
  using namespace blah2;
  constexpr uint32_t kRate = 20000;
  constexpr size_t kCpiSamples = 2000;
  const std::vector<iq::SignalDefinition> definitions = {
    {"sole-lane", 500000000ULL, kRate, kRate, 16},
  };
  for (bool clutterEnabled : {false, true}) {
    auto config = make_bulkhead_config();
    config.stages.clutter = clutterEnabled;
    pipeline::RadarBank bank(kRate, 2, definitions, config);

    const auto f0 = bank.process({make_signal_block("sole-lane", 500000000ULL, 0, kCpiSamples, false)});
    REQUIRE(f0.size() == 1);
    REQUIRE(bank.laneHealth()[0].healthState == "nominal");

    // Inject a single corrupt CPI: must NOT throw, must emit 0 invalid frames, and mark degraded.
    const auto f1 = bank.process({make_signal_block("sole-lane", 500000000ULL, kCpiSamples, kCpiSamples, true)});
    REQUIRE(f1.empty());
    const auto h1 = bank.laneHealth()[0];
    REQUIRE(h1.healthState == "degraded");
    REQUIRE(h1.consecutiveFaults == 1);
    REQUIRE_FALSE(h1.lastAccepted);
    REQUIRE_FALSE(h1.lastReason.empty());
    REQUIRE(h1.lastFaultTimestampMs > 0);

    // Next valid CPI restores service immediately.
    const auto f2 = bank.process({make_signal_block("sole-lane", 500000000ULL, 2 * kCpiSamples, kCpiSamples, false)});
    REQUIRE(f2.size() == 1);
    const auto h2 = bank.laneHealth()[0];
    REQUIRE(h2.healthState == "nominal");
    REQUIRE(h2.consecutiveFaults == 0);
    REQUIRE(h2.lastAccepted);
    REQUIRE(h2.recoveryCount == 1);
    REQUIRE(h2.lastRecoveryTimestampMs >= h1.lastFaultTimestampMs);
  }
}

TEST_CASE("O(1) NaN and Inf boundary guards reject corrupt CPIs and recover cleanly", "[fdir][nan-guard]") {
  SECTION("SubbandChannelizer rejects NaN/Inf and resets causal FIR history") {
    blah2::channelizer::SubbandChannelizer::Config cfg;
    cfg.inputRateHz = 100000;
    cfg.outputRateHz = 25000;
    cfg.centerOffsetHz = 10000;
    cfg.occupiedBandwidthHz = 15000;
    cfg.tapsPerPhase = 8;
    blah2::channelizer::SubbandChannelizer ddc(cfg, 2);

    std::vector<std::vector<std::complex<float>>> corrupt(2, std::vector<std::complex<float>>(1024, {0.5f, -0.25f}));
    corrupt[0][511] = {std::numeric_limits<float>::quiet_NaN(), 0.0f};
    REQUIRE_THROWS_AS(ddc.process(corrupt, 0), std::runtime_error);

    corrupt[0][511] = {0.5f, -0.25f};
    corrupt[1][1023] = {std::numeric_limits<float>::infinity(), 0.0f};
    REQUIRE_THROWS_AS(ddc.process(corrupt, 1024), std::runtime_error);

    std::vector<std::vector<std::complex<float>>> clean(2, std::vector<std::complex<float>>(1024, {0.5f, -0.25f}));
    const auto out = ddc.process(clean, 2048);
    REQUIRE(out.channels.size() == 2);
    REQUIRE(!out.channels[0].empty());
    for (const auto& ch : out.channels) {
      for (const auto& s : ch) {
        REQUIRE(std::isfinite(s.real()));
        REQUIRE(std::isfinite(s.imag()));
      }
    }
  }

  SECTION("WienerHopf rejects NaN/Inf even with relativeDiagonalLoading == 0") {
    constexpr uint32_t kSamples = 1024;
    WienerHopf filter(-2, 8, kSamples, WienerHopf::Workspace::Pi, 0.0, 1);

    const auto refTone = synthetic_tone(kSamples, 0.2, 0.17);
    const auto survTone = synthetic_tone(kSamples, 0.7, 0.17);

    IqData refNan(kSamples), survClean(kSamples);
    for (uint32_t i = 0; i < kSamples; ++i) {
      refNan.push_back(i == 400 ? std::complex<double>(std::numeric_limits<double>::quiet_NaN(), 0.0) : refTone[i]);
      survClean.push_back(survTone[i]);
    }
    REQUIRE_FALSE(filter.process(&refNan, &survClean));

    IqData refClean(kSamples), survInf(kSamples);
    for (uint32_t i = 0; i < kSamples; ++i) {
      refClean.push_back(refTone[i]);
      survInf.push_back(i == 777 ? std::complex<double>(0.0, std::numeric_limits<double>::infinity()) : survTone[i]);
    }
    REQUIRE_FALSE(filter.process(&refClean, &survInf));

    // Next clean CPI succeeds with finite weights and finite filtered samples.
    IqData refOk(kSamples), survOk(kSamples);
    for (uint32_t i = 0; i < kSamples; ++i) {
      refOk.push_back(refTone[i]);
      survOk.push_back(survTone[i]);
    }
    REQUIRE(filter.process(&refOk, &survOk));
    for (uint32_t i = 0; i < kSamples; ++i) {
      const auto s = survOk.get_data()[i];
      REQUIRE(std::isfinite(s.real()));
      REQUIRE(std::isfinite(s.imag()));
    }
  }

  SECTION("Ambiguity rejects NaN/Inf inputs cleanly and recovers on next CPI") {
    constexpr uint32_t kSamples = 2000;
    Ambiguity ambig(-2, 16, -50, 50, 20000, kSamples, true);
    const auto refTone = synthetic_tone(kSamples, 0.3, 0.11);
    const auto survTone = synthetic_tone(kSamples, 0.9, 0.11);

    IqData refBad(kSamples), survOk(kSamples);
    for (uint32_t i = 0; i < kSamples; ++i) {
      refBad.push_back(i == 1000 ? std::complex<double>(std::numeric_limits<double>::quiet_NaN(), 0.0) : refTone[i]);
      survOk.push_back(survTone[i]);
    }
    REQUIRE_THROWS_AS(ambig.process(&refBad, &survOk), std::runtime_error);

    IqData refGood(kSamples), survGood(kSamples);
    for (uint32_t i = 0; i < kSamples; ++i) {
      refGood.push_back(refTone[i]);
      survGood.push_back(survTone[i]);
    }
    auto* map = ambig.process(&refGood, &survGood);
    REQUIRE(map != nullptr);
    for (const auto& row : map->data) {
      for (const auto& cell : row) {
        REQUIRE(std::isfinite(cell.real()));
        REQUIRE(std::isfinite(cell.imag()));
      }
    }
  }
}

TEST_CASE("UsrpQueueOverflow is distinct from fatal channel alignment errors", "[fdir][usrp-overflow]") {
  IqData a(8), b(8);
  UsrpIngressTiming timing;
  std::vector<std::complex<float>> block(6, {1.0f, -1.0f});
  append_usrp_block(a, b, block.data(), block.data(), block.size(), timing);
  REQUIRE(a.get_length() == 6);
  REQUIRE(b.get_length() == 6);

  // Pushing 6 more into capacity 8 must throw UsrpQueueOverflow without mutating queues.
  REQUIRE_THROWS_AS(append_usrp_block(a, b, block.data(), block.data(), block.size(), timing),
                    UsrpQueueOverflow);
  REQUIRE(a.get_length() == 6);
  REQUIRE(b.get_length() == 6);

  // Asymmetric lengths remain a plain std::runtime_error (NOT UsrpQueueOverflow).
  IqData c(16), d(16);
  c.push_back({1.0, 0.0});
  bool caughtOverflow = false;
  bool caughtRuntime = false;
  try {
    append_usrp_block(c, d, block.data(), block.data(), 2, timing);
  } catch (const UsrpQueueOverflow&) {
    caughtOverflow = true;
  } catch (const std::runtime_error&) {
    caughtRuntime = true;
  }
  REQUIRE_FALSE(caughtOverflow);
  REQUIRE(caughtRuntime);
}
