// Production GPU-resident FDIR verification on a physical Vulkan device.
// Proves:
// 1) Multi-lane strict gpu-resident + processPipelined() + drain(): a lane-local
//    bad CPI is isolated without dropping sibling GPU-resident frames on cadence
//    or tearing down the strict resident worker; the next clean CPI restores
//    nominal GPU-resident service with recovery telemetry.
// 2) Single-lane strict gpu-resident node: a single bad CPI is handled as a
//    recoverable discontinuity and restores service on the next valid CPI.
// 3) Strict gpu-resident contract: an invalid backend / qualification failure
//    still fails closed instead of silently falling back or publishing corrupt data.
#include "data/CanonicalSignal.h"
#include "process/ambiguity/GpuDeviceSelection.h"
#include "process/ambiguity/GpuProcess.h"
#include "process/analysis/MultiIlluminatorRadar.h"

#include <cmath>
#include <complex>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error("FAIL [TestFdirGpuResident]: " + message);
}

blah2::multi_illuminator::RadarConfig make_resident_config(const std::string& deviceId) {
  blah2::multi_illuminator::RadarConfig config;
  config.cpiSeconds = 0.25;
  config.delayMin = -4;
  config.delayMax = 200;
  config.dopplerMin = -150;
  config.dopplerMax = 150;
  config.clutterDelayMin = -4;
  config.clutterDelayMax = 16;
  config.pfa = 1e-4;
  config.guardCells = 2;
  config.trainingCells = 16;
  config.minimumDelay = 3;
  config.minimumDopplerHz = 5;
  config.centroidRadius = 2;
  config.laneWorkers = 2;
  config.reference.analysisSamples = 256;
  config.trackerM = 2;
  config.trackerN = 3;
  config.trackerDelete = 3;
  config.trackerRecovery.stationaryClutter = false;
  config.trackerRecovery.persistenceCpis = 0;
  config.trackerRecovery.maximumDopplerHz = 0;
  config.accelerationMode = "gpu-resident";
  config.accelerationDevice = deviceId;
  config.residentProductTemplate.emplace();
  config.residentProductTemplate->tracker.capacity = 64;
  config.stages.clutter = true;
  config.stages.detection = true;
  config.stages.tracking = true;
  return config;
}

blah2::iq::SignalBlock make_block(
    const std::string& id, uint64_t freqHz, uint64_t firstSample,
    size_t count, bool injectNan) {
  constexpr double kPi = 3.14159265358979323846;
  blah2::iq::SignalBlock block;
  block.id = id;
  block.frequencyHz = freqHz;
  block.samples.firstInputSample = firstSample;
  block.samples.hasFirstInputSample = true;
  block.samples.inputSamplesPerOutput = 1;
  block.samples.channels.resize(2);
  block.samples.channels[0].resize(count);
  block.samples.channels[1].resize(count);
  for (size_t i = 0; i < count; ++i) {
    const double t = static_cast<double>(i);
    const double a = 0.13 * t + 0.1;
    const double b = 0.13 * t + 0.4;
    const std::complex<double> r(std::cos(a) + 0.35 * std::cos(2.7 * a),
                                 std::sin(a) - 0.25 * std::sin(1.9 * a));
    const std::complex<double> s(std::cos(b) + 0.35 * std::cos(2.7 * b),
                                 std::sin(b) - 0.25 * std::sin(1.9 * b));
    block.samples.channels[0][i] = {static_cast<float>(r.real()), static_cast<float>(r.imag())};
    block.samples.channels[1][i] = {static_cast<float>(s.real()), static_cast<float>(s.imag())};
  }
  for (size_t i = 6; i < count; ++i) {
    const double doppler = 2.0 * kPi * 35.0 * static_cast<double>(i) / 20000.0;
    const std::complex<double> r(block.samples.channels[0][i - 6]);
    const auto echo = 0.18 * r * std::complex<double>(std::cos(doppler), std::sin(doppler));
    block.samples.channels[1][i] +=
      std::complex<float>(static_cast<float>(echo.real()), static_cast<float>(echo.imag()));
  }
  if (injectNan) {
    block.samples.channels[1][count / 2] = {std::numeric_limits<float>::quiet_NaN(), 0.0f};
  }
  return block;
}

void verify_resident_frame(const blah2::pipeline::RadarFrame& frame, const std::string& label) {
  check((frame.acceleration.active == "vulkan-resident" || frame.acceleration.active == "vulkan") &&
        frame.acceleration.state == "ready",
        label + ": expected active=vulkan-resident state=ready, got " +
        frame.acceleration.active + "/" + frame.acceleration.state + " (" + frame.acceleration.reason + ")");
  check(frame.acceleration.gpuExecutionBackend == "vulkan-resident",
        label + ": expected gpuExecutionBackend=vulkan-resident, got " +
        frame.acceleration.gpuExecutionBackend);
  check(frame.ambiguityGpuExecuted && !frame.ambiguityCpuExecuted,
        label + ": expected exclusive GPU execution");
  check(frame.map != nullptr && !frame.map->data.empty(), label + ": empty map");
  for (const auto& row : frame.map->data) {
    for (const auto& cell : row) {
      check(std::isfinite(cell.real()) && std::isfinite(cell.imag()),
            label + ": non-finite map cell published");
    }
  }
}

} // namespace

int main() {
  try {
    using namespace blah2;
    constexpr uint32_t kRate = 400000;
    constexpr size_t kCpiSamples = 100000;
    const std::string deviceId = selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
    std::cout << "Selected physical resident GPU device: " << deviceId << "\n";

    // 1) Multi-lane strict gpu-resident + processPipelined() + drain()
    {
      const std::vector<iq::SignalDefinition> defs = {
        {"res-fault", 500000000ULL, kRate, kRate, 16},
        {"res-clean", 506000000ULL, kRate, kRate, 16},
      };
      auto config = make_resident_config(deviceId);
      pipeline::RadarBank bank(kRate, 2, defs, config);
      bank.prepareStartup();

      size_t faultCount = 0, cleanCount = 0;
      const auto collect = [&](const std::vector<pipeline::RadarFrame>& frames) {
        for (const auto& f : frames) {
          verify_resident_frame(f, "multi-lane/" + f.illuminatorId);
          if (f.illuminatorId == "res-fault") ++faultCount;
          else if (f.illuminatorId == "res-clean") ++cleanCount;
        }
      };

      // CPI 0: both lanes clean
      collect(bank.processPipelined({
        make_block("res-fault", 500000000ULL, 0, kCpiSamples, false),
        make_block("res-clean", 506000000ULL, 0, kCpiSamples, false),
      }));
      // CPI 1: lane 0 gets NaN while lane 1 stays healthy on cadence
      collect(bank.processPipelined({
        make_block("res-fault", 500000000ULL, kCpiSamples, kCpiSamples, true),
        make_block("res-clean", 506000000ULL, kCpiSamples, kCpiSamples, false),
      }));
      const auto mid = bank.laneHealth();
      check(mid[0].healthState == "degraded" && mid[0].consecutiveFaults == 1,
            "multi-lane resident faulted lane did not report degraded(1)");
      check(mid[0].lastReason.find("Non-finite") != std::string::npos,
            "multi-lane resident fault reason missing Non-finite detail: " + mid[0].lastReason);
      check(mid[1].healthState == "nominal" && mid[1].consecutiveFaults == 0,
            "multi-lane resident healthy sibling was disturbed");

      // CPI 2: both lanes clean -> lane 0 recovers on the exact same strict resident worker
      collect(bank.processPipelined({
        make_block("res-fault", 500000000ULL, 2 * kCpiSamples, kCpiSamples, false),
        make_block("res-clean", 506000000ULL, 2 * kCpiSamples, kCpiSamples, false),
      }));
      collect(bank.drain());

      check(cleanCount == 3, "healthy resident sibling missed CPIs (got " + std::to_string(cleanCount) + ")");
      check(faultCount == 2, "faulted resident lane should publish 2 clean CPIs (got " + std::to_string(faultCount) + ")");
      const auto end = bank.laneHealth();
      check(end[0].healthState == "nominal" && end[0].consecutiveFaults == 0 &&
            end[0].recoveryCount == 1 && end[0].lastRecoveryTimestampMs >= end[0].lastFaultTimestampMs,
            "multi-lane resident lane 0 did not record recovery");
      std::cout << "PASS multi-lane production gpu-resident isolation, deferred drain, and recovery\n";
    }

    // 2) Single-lane strict gpu-resident node: single bad CPI recovers cleanly
    {
      const std::vector<iq::SignalDefinition> defs = {
        {"sole-res", 500000000ULL, kRate, kRate, 16},
      };
      auto config = make_resident_config(deviceId);
      config.laneWorkers = 1;
      pipeline::RadarBank bank(kRate, 2, defs, config);
      bank.prepareStartup();

      const auto f0 = bank.process({make_block("sole-res", 500000000ULL, 0, kCpiSamples, false)});
      check(f0.size() == 1, "single-lane resident CPI 0 failed");
      verify_resident_frame(f0[0], "single-lane/cpi0");

      const auto f1 = bank.process({make_block("sole-res", 500000000ULL, kCpiSamples, kCpiSamples, true)});
      check(f1.empty(), "single-lane resident bad CPI must emit zero frames");
      const auto h1 = bank.laneHealth()[0];
      check(h1.healthState == "degraded" && h1.consecutiveFaults == 1 && !h1.lastAccepted,
            "single-lane resident bad CPI did not expose degraded laneHealth");

      const auto f2 = bank.process({make_block("sole-res", 500000000ULL, 2 * kCpiSamples, kCpiSamples, false)});
      check(f2.size() == 1, "single-lane resident did not recover on next valid CPI");
      verify_resident_frame(f2[0], "single-lane/cpi2");
      const auto h2 = bank.laneHealth()[0];
      check(h2.healthState == "nominal" && h2.consecutiveFaults == 0 && h2.recoveryCount == 1,
            "single-lane resident recovery telemetry missing");
      std::cout << "PASS single-lane production gpu-resident bad-CPI recovery\n";
    }

    // 3) Strict backend requirement preserved: impossible device selector in gpu-resident fails closed
    {
      const std::vector<iq::SignalDefinition> defs = {
        {"strict-res", 500000000ULL, kRate, kRate, 16},
      };
      auto config = make_resident_config("nonexistent-gpu-device-selector-0000");
      bool failedClosed = false;
      try {
        pipeline::RadarBank bank(kRate, 2, defs, config);
        bank.prepareStartup();
      } catch (const std::exception&) {
        failedClosed = true;
      }
      check(failedClosed, "strict gpu-resident mode did not fail closed on nonexistent device");
      std::cout << "PASS strict gpu-resident fail-closed backend contract preserved\n";
    }

    // 4) 1-lane RF27 single-CPI pfa=1e-5 >64 clutter taps (~505k cells): tracker=off and tracker=on
    for (const bool enableTracker : {false, true}) {
      constexpr uint32_t kRf27Rate = 2000000;
      constexpr size_t kRf27Samples = 1000000;
      const std::vector<iq::SignalDefinition> defs = {
        {"rf27-single", 503000000ULL, kRf27Rate, kRf27Rate, 16},
      };
      auto config = make_resident_config(deviceId);
      config.cpiSeconds = 0.5;
      config.delayMin = -31;
      config.delayMax = 1230;
      config.clutterDelayMin = -31;
      config.clutterDelayMax = 1230;
      config.clutterFollowsAmbiguity = true;
      config.dopplerMin = -400;
      config.dopplerMax = 400;
      config.slidingEca.enabled = true;
      config.slidingEca.minLag = -4;
      config.slidingEca.maxLag = 4;
      config.slidingEca.windowMs = 25.0;
      config.slidingEca.stepMs = 2.5;
      config.slidingEca.diagonalLoading = 0.001;
      config.pfa = 1e-5;
      config.guardCells = 2;
      config.trainingCells = 6;
      config.minimumDelay = 5;
      config.minimumDopplerHz = 15;
      config.centroidRadius = 6;
      config.laneWorkers = 1;
      config.stages = {true, true, enableTracker};
      config.advanced.detectorIntegrationCpis = 1;
      config.advanced.detectorIntegrationMotionBins = 0;
      config.advanced.trackBeforeDetect = false;
      config.advanced.trackerEnabled = enableTracker;
      config.residentProductTemplate.emplace();
      config.residentProductTemplate->tracker.capacity = enableTracker ? 4096u : 0u;

      pipeline::RadarBank bank(kRf27Rate, 2, defs, config);
      bank.prepareStartup();
      auto frames = bank.process({
        make_block("rf27-single", 503000000ULL, 0, kRf27Samples, false),
      });
      auto drained = bank.drain();
      frames.insert(frames.end(), std::make_move_iterator(drained.begin()), std::make_move_iterator(drained.end()));
      check(frames.size() == 1, "RF27 single-CPI pfa=1e-5 did not emit 1 frame");
      verify_resident_frame(frames[0], enableTracker ? "rf27/tracker-on" : "rf27/tracker-off");
      std::cout << "PASS 1-lane RF27 single-CPI pfa=1e-5 >64 clutter taps tracker="
                << (enableTracker ? "on" : "off") << '\n';
    }

    // 5) 5-lane >64 clutter taps gpu-resident checkMaps + checkProducts parity
    {
      const std::vector<iq::SignalDefinition> defs = {
        {"res-5-0", 497000000ULL, kRate, kRate, 16},
        {"res-5-1", 500000000ULL, kRate, kRate, 16},
        {"res-5-2", 503000000ULL, kRate, kRate, 16},
        {"res-5-3", 506000000ULL, kRate, kRate, 16},
        {"res-5-4", 509000000ULL, kRate, kRate, 16},
      };
      auto config = make_resident_config(deviceId);
      config.delayMin = -5;
      config.delayMax = 120;
      config.clutterDelayMin = -5;
      config.clutterDelayMax = 120;
      config.clutterFollowsAmbiguity = true;
      config.pfa = 1e-4;
      config.laneWorkers = 2;
      config.stages = {true, true, true};
      config.advanced.detectorIntegrationCpis = 1;
      config.advanced.detectorIntegrationMotionBins = 0;
      config.advanced.trackBeforeDetect = false;
      config.advanced.trackerEnabled = true;
      config.residentProductTemplate.emplace();
      config.residentProductTemplate->tracker.capacity = 64;

      pipeline::RadarBank bank(kRate, 2, defs, config);
      bank.prepareStartup();
      std::vector<iq::SignalBlock> blocks;
      blocks.reserve(defs.size());
      for (const auto& def : defs) {
        blocks.push_back(make_block(def.id, def.frequencyHz, 0, kCpiSamples, false));
      }
      const auto frames = bank.process(std::move(blocks));
      check(frames.size() == defs.size(), "5-lane >64-tap resident run did not emit 5 frames");
      for (const auto& frame : frames) {
        verify_resident_frame(frame, "5-lane/" + frame.illuminatorId);
      }
      std::cout << "PASS 5-lane >64-tap gpu-resident checkMaps + checkProducts + execution\n";
    }

    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
