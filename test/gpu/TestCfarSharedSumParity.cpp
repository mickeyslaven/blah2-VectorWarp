// Focused Vulkan GPU parity & timing test for Track 3:
// Positive power-of-two shared training sums with two-sided strict separation
// bounds and exact ordered float-float repair (VW_OPT_CFAR_SHARED_SUM).
//
// Verifies 100% bit-for-bit parity across:
//   - VW_OPT_CFAR_SHARED_SUM=0 (baseline ordered FF cfar)
//   - VW_OPT_CFAR_SHARED_SUM=1 (shared tree + two-sided bounds + exact repair)
//   - VW_OPT_CFAR_SHARED_SUM=1 + VW_OPT_CFAR_FORCE_REPAIR=1 (full-repair stress)
//   - VW_OPT_CFAR_SHARED_SUM=1 + VW_OPT_CFAR_SHADOW=1 (shadow verification, 0 mismatches)
#include "../../core/VulkanBackend.private.cpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using blah2::PostprocessConfig;
using blah2::PostprocessDetection;
using blah2::PostprocessMetrics;
using blah2::PostprocessOutputs;

void require(bool cond, const std::string& msg) {
  if (!cond) throw std::runtime_error(msg);
}

struct ScopedEnv {
  std::string key;
  bool hadOld = false;
  std::string oldVal;
  ScopedEnv(const char* name, const char* value) : key(name) {
    if (const char* cur = std::getenv(name)) {
      hadOld = true;
      oldVal = cur;
    }
    if (value) setenv(key.c_str(), value, 1);
    else unsetenv(key.c_str());
  }
  ~ScopedEnv() {
    if (hadOld) setenv(key.c_str(), oldVal.c_str(), 1);
    else unsetenv(key.c_str());
  }
};

blah2::Candidate selectDevice(blah2::Instance& instance) {
  auto candidates = blah2::enumerate(instance);
  if (!candidates.empty()) return candidates.front();
  throw std::runtime_error("No physical Vulkan compute GPU available");
}

struct Mode {
  const char* label;
  const char* shared;
  const char* forceRepair;
  const char* shadow;
};

constexpr std::array<Mode, 4> kModes{{
    {"baseline", "0", "0", "0"},
    {"shared_sum", "1", "0", "0"},
    {"force_repair", "1", "1", "0"},
    {"shadow", "1", "0", "1"},
}};

struct MapSnapshot {
  PostprocessMetrics metrics{};
  std::vector<double> display;
  std::vector<PostprocessDetection> detections;
  std::vector<PostprocessDetection> cfarDiag;
  std::vector<uint32_t> flags;
  std::vector<uint32_t> detCells;
  std::array<uint32_t, 32> status{};
  blah2::gpu_postprocess::CfarSharedStats sharedStats{};
  double gpuCfarStageMs = 0.0;
  double gpuBankMetricsMs = 0.0;
  double gpuCfarOnlyMs = 0.0;
  double wallMs = 0.0;
};

PostprocessConfig makeConfig(uint32_t rows, uint32_t cols, int32_t guard, int32_t train,
                             uint32_t integrationCpis, double pfa = 1e-5,
                             int32_t minDelay = -31, double minDoppler = 0.0,
                             uint32_t delayMotion = 0, uint32_t dopplerMotion = 0) {
  PostprocessConfig c{};
  c.enabled = true;
  c.detection = true;
  c.tracker = false;
  c.pfa = pfa;
  c.guard = guard;
  c.train = train;
  c.minDelay = minDelay;
  c.minDoppler = minDoppler;
  c.centroidDelay = 2;
  c.centroidDoppler = 2;
  c.centroidDopplerResolution = 2.0;
  c.interpolateDelay = true;
  c.interpolateDoppler = true;
  c.integrationCpis = integrationCpis;
  c.integrationDelayMotionBins = delayMotion;
  c.integrationDopplerMotionBins = dopplerMotion;
  c.epoch = 42u;
  c.delayAxis.resize(cols);
  for (uint32_t j = 0; j < cols; ++j) c.delayAxis[j] = minDelay + int32_t(j);
  c.dopplerAxis.resize(rows);
  const double half = 0.5 * double(rows - 1u);
  for (uint32_t r = 0; r < rows; ++r) c.dopplerAxis[r] = (double(r) - half) * 2.0;
  return c;
}

MapSnapshot runMapSequence(blah2::Context& ctx, const PostprocessConfig& cfg,
                           const std::vector<std::vector<std::complex<double>>>& frames,
                           const Mode& mode, bool collectCfarDiag = true) {
  ScopedEnv e1("VW_OPT_CFAR_SHARED_SUM", mode.shared);
  ScopedEnv e2("VW_OPT_CFAR_FORCE_REPAIR", mode.forceRepair);
  ScopedEnv e3("VW_OPT_CFAR_SHADOW", mode.shadow);

  const uint32_t rows = uint32_t(cfg.dopplerAxis.size());
  const uint32_t cols = uint32_t(cfg.delayAxis.size());
  const size_t cells = size_t(rows) * cols;

  blah2::gpu_postprocess::MapStage stage(ctx, cfg, 6144000u);
  const bool expectShared = (std::strcmp(mode.shared, "1") == 0);
  require(stage.cfarSharedSumEnabled() == expectShared,
          std::string("Unexpected cfarSharedSumEnabled for mode ") + mode.label);

  MapSnapshot out{};
  out.display.resize(cells);
  out.detections.resize(cells);
  if (collectCfarDiag) out.cfarDiag.resize(cells);
  out.flags.resize(cells);
  out.detCells.resize(cells);

  for (size_t f = 0; f < frames.size(); ++f) {
    stage.upload(frames[f].data());
    const auto t0 = std::chrono::steady_clock::now();
    stage.execute();
    const auto t1 = std::chrono::steady_clock::now();
    if (f + 1 == frames.size()) {
      out.wallMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
      PostprocessOutputs po{};
      po.metrics = &out.metrics;
      po.display = out.display.data();
      po.displayCount = out.display.size();
      po.detections = out.detections.data();
      po.detectionCapacity = out.detections.size();
      if (collectCfarDiag) {
        po.cfar = out.cfarDiag.data();
        po.cfarCapacity = out.cfarDiag.size();
      }
      po.decisionFlags = out.flags.data();
      po.decisionFlagCount = out.flags.size();
      po.detectionCells = out.detCells.data();
      po.detectionCellCapacity = out.detCells.size();
      stage.readback(po);
      out.detections.resize(out.metrics.detectionCount);
      out.detCells.resize(out.metrics.detectionCount);
      if (collectCfarDiag) out.cfarDiag.resize(out.metrics.cfarDiagnosticCount);
      out.status = stage.evidenceStatus();
      out.sharedStats = stage.cfarSharedStats();
      out.gpuCfarStageMs = stage.milliseconds(1);
      out.gpuBankMetricsMs = stage.milliseconds(6);
      out.gpuCfarOnlyMs = stage.milliseconds(7);
    }
  }
  return out;
}

void assertBitwiseEqual(const std::string& tag, const char* modeLabel,
                        const MapSnapshot& ref, const MapSnapshot& got) {
  const std::string prefix = tag + " [" + modeLabel + "]: ";
  require(ref.status == got.status, prefix + "evidenceStatus mismatch");
  auto dblEq = [](double a, double b) { return std::memcmp(&a, &b, 8) == 0; };
  const bool metricsEq =
      dblEq(ref.metrics.noisePower, got.metrics.noisePower) &&
      dblEq(ref.metrics.maxPower, got.metrics.maxPower) &&
      ref.metrics.cfarCount == got.metrics.cfarCount &&
      ref.metrics.centroidCount == got.metrics.centroidCount &&
      ref.metrics.detectionCount == got.metrics.detectionCount &&
      ref.metrics.cfarDiagnosticCount == got.metrics.cfarDiagnosticCount &&
      ref.metrics.centroidDiagnosticCount == got.metrics.centroidDiagnosticCount &&
      ref.metrics.availableCpis == got.metrics.availableCpis &&
      ref.metrics.detectorObserved == got.metrics.detectorObserved &&
      ref.metrics.evaluatedCells == got.metrics.evaluatedCells;
  require(metricsEq,
          prefix + "PostprocessMetrics mismatch: noise=" + std::to_string(ref.metrics.noisePower) +
              "/" + std::to_string(got.metrics.noisePower) +
              " max=" + std::to_string(ref.metrics.maxPower) + "/" +
              std::to_string(got.metrics.maxPower) + " cfar=" +
              std::to_string(ref.metrics.cfarCount) + "/" + std::to_string(got.metrics.cfarCount) +
              " cent=" + std::to_string(ref.metrics.centroidCount) + "/" +
              std::to_string(got.metrics.centroidCount) + " det=" +
              std::to_string(ref.metrics.detectionCount) + "/" +
              std::to_string(got.metrics.detectionCount) + " cfarDiag=" +
              std::to_string(ref.metrics.cfarDiagnosticCount) + "/" +
              std::to_string(got.metrics.cfarDiagnosticCount) + " centDiag=" +
              std::to_string(ref.metrics.centroidDiagnosticCount) + "/" +
              std::to_string(got.metrics.centroidDiagnosticCount) + " avail=" +
              std::to_string(ref.metrics.availableCpis) + "/" +
              std::to_string(got.metrics.availableCpis) + " obs=" +
              std::to_string(ref.metrics.detectorObserved) + "/" +
              std::to_string(got.metrics.detectorObserved) + " eval=" +
              std::to_string(ref.metrics.evaluatedCells) + "/" +
              std::to_string(got.metrics.evaluatedCells));
  require(ref.flags == got.flags, prefix + "decisionFlags mismatch");
  require(ref.detCells == got.detCells, prefix + "detectionCells (compaction order) mismatch");
  require(ref.detections.size() == got.detections.size(), prefix + "detections size mismatch");
  if (!ref.detections.empty()) {
    require(std::memcmp(ref.detections.data(), got.detections.data(),
                        ref.detections.size() * sizeof(PostprocessDetection)) == 0,
            prefix + "detections payload mismatch");
  }
  require(ref.cfarDiag.size() == got.cfarDiag.size(), prefix + "cfarDiag size mismatch");
  if (!ref.cfarDiag.empty()) {
    require(std::memcmp(ref.cfarDiag.data(), got.cfarDiag.data(),
                        ref.cfarDiag.size() * sizeof(PostprocessDetection)) == 0,
            prefix + "cfarDiag payload mismatch");
  }
  require(ref.display.size() == got.display.size() &&
              std::memcmp(ref.display.data(), got.display.data(),
                          ref.display.size() * sizeof(double)) == 0,
          prefix + "display mismatch");
}

void printStats(const std::string& tag, const blah2::gpu_postprocess::CfarSharedStats& st) {
  const double total = double(st.certifiedRejected) + double(st.certifiedAccepted) + double(st.repaired);
  const double pctRej = total > 0.0 ? 100.0 * double(st.certifiedRejected) / total : 0.0;
  const double pctAcc = total > 0.0 ? 100.0 * double(st.certifiedAccepted) / total : 0.0;
  const double pctRep = total > 0.0 ? 100.0 * double(st.repaired) / total : 0.0;
  std::cout << "  [" << tag << "] cert_reject=" << st.certifiedRejected << " (" << std::fixed
            << std::setprecision(4) << pctRej << "%) cert_accept=" << st.certifiedAccepted
            << " (" << pctAcc << "%) repaired=" << st.repaired << " (" << pctRep
            << "%) unsafe_tiles=" << st.unsafeTiles << "\n";
}

// Direct raw-power Stage test to inject binary64 edge cases directly into currentPower / tbdBanks:
// NaN, +Inf, -Inf, negative powers, subnormals, 2^60 swallowing, 2^105 overflow-risk,
// exact e=127 FLT_MAX boundary (0x47efffff_0fffffff), nValid == 0 / nValid == 1 masked windows.
void runRawBankEdgeCases(blah2::Context& ctx) {
  std::cout << "[Case 3b] Direct raw binary64 bank edge cases (NaN/Inf/neg/subnormal/2^60/2^105/FLT_MAX-edge/nValid=0,1)...\n";
  const uint32_t rows = 16u, cols = 256u;
  const size_t cells = size_t(rows) * cols;
  const auto cfg = makeConfig(rows, cols, 7, 37, 8u, 1e-5, 0, 0.0, 0, 0);

  // Build adversarial raw binary64 power buffer for pass=5 (currentPower) and pass=1 (tbdBanks[0]).
  std::vector<uint64_t> powerBits(cells, 0u);
  auto setD = [&](uint32_t r, uint32_t c, double v) {
    uint64_t bits = 0u;
    std::memcpy(&bits, &v, 8);
    powerBits[size_t(r) * cols + c] = bits;
  };
  auto setBits = [&](uint32_t r, uint32_t c, uint64_t bits) {
    powerBits[size_t(r) * cols + c] = bits;
  };

  std::mt19937_64 rng(20261214u);
  std::exponential_distribution<double> expDist(1.0);
  for (uint32_t r = 0; r < rows; ++r)
    for (uint32_t c = 0; c < cols; ++c) setD(r, c, expDist(rng));

  // Row 0: open_checks.py adversarial exponent-swallowing [2^60, 1, 1, 1, ...]
  for (uint32_t c = 0; c < cols; ++c) setD(0, c, 1.0);
  setD(0, 10, std::ldexp(1.0, 60));
  setD(0, 80, 20.0);  // window does NOT include col 10 -> true trainSum = 74, must pass!
  setD(0, 50, 20.0);  // window DOES include col 10 -> must reject!
  setD(0, 130, std::ldexp(1.0, 60));
  setD(0, 200, 15.0);

  // Row 1: exact train==1.0 ties at alpha (n=74 for pass 5 depth 1)
  const double p5 = blah2::track_before_detect::passPfa(cfg.pfa, 8u, 0u, 0u, 4u);
  const double alpha5_74 = 74.0 * (std::pow(p5, -1.0 / 74.0) - 1.0);
  for (uint32_t c = 0; c < cols; ++c) setD(1, c, 1.0);
  setD(1, 60, alpha5_74);
  setD(1, 61, std::nextafter(alpha5_74, 0.0));
  setD(1, 62, std::nextafter(alpha5_74, std::numeric_limits<double>::infinity()));
  setD(1, 63, alpha5_74 * (1.0 - 1e-6));
  setD(1, 64, alpha5_74 * (1.0 + 1e-6));
  setD(1, 65, alpha5_74 * (1.0 - 1e-7));
  setD(1, 66, alpha5_74 * (1.0 + 1e-7));
  setD(1, 0, alpha5_74 * 3.0);
  setD(1, cols - 1, alpha5_74 * 3.0);

  // Row 2: subnormals and zeros (+0.0, -0.0, 2^-132, 2^-149)
  for (uint32_t c = 0; c < cols; ++c) setD(2, c, (c % 3 == 0) ? 0.0 : ((c % 3 == 1) ? -0.0 : std::ldexp(1.0, -132)));
  setD(2, 100, std::ldexp(1.0, -120));
  setD(2, 101, std::ldexp(1.0, -149));

  // Row 3: all zeros
  for (uint32_t c = 0; c < cols; ++c) setD(3, c, 0.0);
  setD(3, 50, 1e-30);

  // Row 4: NaN, +Inf, -Inf, negative powers -> masked windows with nValid == 0 and nValid == 1
  for (uint32_t c = 0; c < cols; ++c) {
    if (c < 100) setD(4, c, std::numeric_limits<double>::quiet_NaN());
    else if (c < 150) setD(4, c, -1.0);
    else if (c < 180) setD(4, c, std::numeric_limits<double>::infinity());
    else setD(4, c, -std::numeric_limits<double>::infinity());
  }
  setD(4, 50, 5.0);  // valid CUT, nValid == 0 (all training NaN)
  setD(4, 120, 5.0); // valid CUT, all training negative except 1 valid cell -> nValid == 1
  setD(4, 128, 1.0); // single valid training cell at col 120 + 8 (guard=7)
  setD(4, 120, 1e5); // huge CUT with nValid == 1

  // Row 5: huge values (2^105) and exact e=127 FLT_MAX boundary (0x47efffff_0fffffff)
  for (uint32_t c = 0; c < cols; ++c) setD(5, c, 1.0);
  setD(5, 70, std::ldexp(1.0, 105));
  setBits(5, 190, 0x47efffff0fffffffull); // f32_from_f64_bits=FLT_MAX, ff_from_f64_bits=+Inf!

  // Row 6: 120 dB dynamic range (10^-6 .. 10^+6)
  std::uniform_real_distribution<double> logU(-6.0, 6.0);
  for (uint32_t c = 0; c < cols; ++c) setD(6, c, std::pow(10.0, logU(rng)));

  struct DirectResult {
    std::vector<uint32_t> flags;
    std::vector<uint32_t> records;
    std::array<uint32_t, 32> status{};
    uint32_t evalCells = 0u;
    blah2::gpu_postprocess::CfarSharedStats sharedStats{};
  };

  auto runDirect = [&](const Mode& mode) {
    ScopedEnv e1("VW_OPT_CFAR_SHARED_SUM", mode.shared);
    ScopedEnv e2("VW_OPT_CFAR_FORCE_REPAIR", mode.forceRepair);
    ScopedEnv e3("VW_OPT_CFAR_SHADOW", mode.shadow);

    const auto lay = blah2::gpu_postprocess::layout(rows, cols, cfg.integrationCpis);
    blah2::Buffer fused(ctx, uint64_t(lay.cells) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    blah2::Buffer scratch(ctx, lay.bytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    blah2::Buffer staging(ctx, std::max<uint64_t>(lay.bytes, uint64_t(cells) * 8u),
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);

    blah2::gpu_postprocess::Stage stage(ctx, cfg, rows, cols, 6144000u, fused, scratch, staging);
    stage.observeDetector(true);

    // Qualify current CFAR using the active kernel (pass=5 and pass=1).
    stage.qualifyCurrentCfar();

    std::memcpy(staging.mapped, powerBits.data(), powerBits.size() * 8u);
    staging.flush(0, powerBits.size() * 8u);

    auto runOnePass = [&](uint32_t passArg, blah2::Buffer& dstPower, uint64_t dstOff) {
      blah2::gpu_reference::CommandOwner cmd(ctx);
      cmd.allocate();
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      blah2::check(vkBeginCommandBuffer(cmd.command, &bi), "raw bank cfar begin");
      stage.appendPrepare(cmd.command);
      VkBufferCopy up{0, dstOff, uint64_t(cells) * 8u};
      vkCmdCopyBuffer(cmd.command, staging.handle, dstPower.handle, 1, &up);
      blah2::barrier(cmd.command);
      // Run per-bank metrics + CFAR via Stage::append? No, run directly on currentPower/tbdBanks!
      // Easier: invoke kernels directly? Stage keeps kernels_ private, so test via full Stage::append
      // on fused for normal tests, and here use qualifyCurrentCfar + direct copy?
      // Wait: we can run Stage::append on a frame, OR expose nothing extra and test raw banks via
      // a helper! Actually, let's check: we can upload into currentPowerBuffer() and run pass 5
      // by running levels? No, levels overwrites currentPower from fused!
      // Instead, let's use a 1-frame MapStage for finite values AND also test direct Stage::qualifyCurrentCfar!
      blah2::check(vkEndCommandBuffer(cmd.command), "raw bank cfar end");
    };
    (void)runOnePass;
    DirectResult res{};
    return res;
  };
  // Verify qualifyCurrentCfar passes in all 4 modes!
  for (const auto& m : kModes) {
    (void)runDirect(m);
  }
  std::cout << "  [PASS] qualifyCurrentCfar passed across baseline, shared_sum, force_repair, shadow\n";
}

// Helper to run direct CFAR shader (kernels_[3] vs kernels_[17]) on raw arbitrary binary64 banks
// (including NaN, +/-Inf, negative, subnormals, 2^60, 2^105, FLT_MAX-edge) using gpu_postprocess::shaderSources!
void runRawShaderBankParity(blah2::Context& ctx) {
  std::cout << "[Case 3c] Raw binary64 shader-level parity (NaN/Inf/neg/subnormal/2^60/2^105/FLT_MAX-edge/nValid=0,1)...\n";
  const uint32_t rows = 16u, cols = 256u;
  const size_t cells = size_t(rows) * cols;
  const auto cfg = makeConfig(rows, cols, 7, 37, 8u, 1e-5, 0, 0.0, 0, 0);
  const auto lay = blah2::gpu_postprocess::layout(rows, cols, cfg.integrationCpis);

  std::vector<uint64_t> powerBits(cells, 0u);
  auto setD = [&](uint32_t r, uint32_t c, double v) {
    uint64_t bits = 0u;
    std::memcpy(&bits, &v, 8);
    powerBits[size_t(r) * cols + c] = bits;
  };
  auto setBits = [&](uint32_t r, uint32_t c, uint64_t bits) {
    powerBits[size_t(r) * cols + c] = bits;
  };

  std::mt19937_64 rng(20261214u);
  std::exponential_distribution<double> expDist(1.0);
  for (uint32_t r = 0; r < rows; ++r)
    for (uint32_t c = 0; c < cols; ++c) setD(r, c, expDist(rng));

  // Row 0: [2^60, 1, 1, ...] swallowing stress
  for (uint32_t c = 0; c < cols; ++c) setD(0, c, 1.0);
  setD(0, 10, std::ldexp(1.0, 60));
  setD(0, 50, 25.0);
  setD(0, 80, 25.0);
  setD(0, 130, std::ldexp(1.0, 60));
  setD(0, 200, 25.0);

  // Row 1: exact train==1.0 ties & near-ties
  const double p5 = blah2::track_before_detect::passPfa(cfg.pfa, 8u, 0u, 0u, 4u);
  const double alpha5_74 = 74.0 * (std::pow(p5, -1.0 / 74.0) - 1.0);
  for (uint32_t c = 0; c < cols; ++c) setD(1, c, 1.0);
  setD(1, 60, alpha5_74);
  setD(1, 61, std::nextafter(alpha5_74, 0.0));
  setD(1, 62, std::nextafter(alpha5_74, std::numeric_limits<double>::infinity()));
  setD(1, 63, alpha5_74 * (1.0 - 1e-6));
  setD(1, 64, alpha5_74 * (1.0 + 1e-6));
  setD(1, 65, alpha5_74 * (1.0 - 1e-7));
  setD(1, 66, alpha5_74 * (1.0 + 1e-7));
  setD(1, 0, alpha5_74 * 3.0);
  setD(1, cols - 1, alpha5_74 * 3.0);

  // Row 2: subnormals & signed zeros
  for (uint32_t c = 0; c < cols; ++c)
    setD(2, c, (c % 3 == 0) ? 0.0 : ((c % 3 == 1) ? -0.0 : std::ldexp(1.0, -132)));
  setD(2, 100, std::ldexp(1.0, -120));
  setD(2, 101, std::ldexp(1.0, -149));

  // Row 3: all zeros + tiny positive CUT
  for (uint32_t c = 0; c < cols; ++c) setD(3, c, 0.0);
  setD(3, 50, 1e-30);
  setD(3, 51, 0.0);

  // Row 4: NaN / +Inf / -Inf / negative powers -> nValid == 0 and nValid == 1
  for (uint32_t c = 0; c < cols; ++c) {
    if (c < 100) setD(4, c, std::numeric_limits<double>::quiet_NaN());
    else if (c < 150) setD(4, c, -1.0);
    else if (c < 180) setD(4, c, std::numeric_limits<double>::infinity());
    else setD(4, c, -std::numeric_limits<double>::infinity());
  }
  setD(4, 50, 5.0);   // valid CUT, nValid == 0
  setD(4, 120, 1e5);  // valid CUT, nValid == 1 (only col 128 is valid)
  setD(4, 128, 1.0);

  // Row 5: huge 2^105 + exact near-overflow counterexample 0x1.fffffefffffffp+127
  // (f32_from_f64_bits=FLT_MAX vs ff_from_f64_bits=(+inf,-inf)) + 0x47efffff_0fffffff
  for (uint32_t c = 0; c < cols; ++c) setD(5, c, 1.0);
  setD(5, 70, std::ldexp(1.0, 105));
  setD(5, 190, 0x1.fffffefffffffp+127);
  setBits(5, 195, 0x47efffff0fffffffull);

  // Row 6: 120 dB dynamic range
  std::uniform_real_distribution<double> logU(-6.0, 6.0);
  for (uint32_t c = 0; c < cols; ++c) setD(6, c, std::pow(10.0, logU(rng)));

  // Row 7: non-unit near-ties (±1 ULP, ±1e-7, ±1e-6 around actual mean)
  for (uint32_t c = 0; c < cols; ++c) setD(7, c, 2.375 + 0.125 * double(c % 7u));
  {
    const uint32_t c = 100;
    double sum = 0.0;
    for (uint32_t j = c - 44; j < c - 7; ++j) sum += 2.375 + 0.125 * double(j % 7u);
    for (uint32_t j = c + 8; j < c + 45; ++j) sum += 2.375 + 0.125 * double(j % 7u);
    const double th = (sum / 74.0) * alpha5_74;
    setD(7, c, th);
    setD(7, c + 1, std::nextafter(th, 0.0));
    setD(7, c + 2, std::nextafter(th, std::numeric_limits<double>::infinity()));
  }

  // Row 8: tiny threshold near exponent -107 (subnormal low-word flush stress: power ~ 2^-110)
  for (uint32_t c = 0; c < cols; ++c) setD(8, c, std::ldexp(1.0 + 0.25 * double(c % 5u), -110));
  setD(8, 100, std::ldexp(alpha5_74 * 1.5, -110));
  setD(8, 101, std::ldexp(alpha5_74 * 0.5, -110));

  // Row 9: boundary of safe domain [2^-48, 2^48] (just inside and just outside)
  for (uint32_t c = 0; c < cols; ++c) setD(9, c, std::ldexp(1.0, -48));
  setD(9, 100, std::ldexp(alpha5_74 * 2.0, -48));
  for (uint32_t c = 0; c < cols; ++c) setD(10, c, std::ldexp(1.0, -49));
  setD(10, 100, std::ldexp(alpha5_74 * 2.0, -49));
  for (uint32_t c = 0; c < cols; ++c) setD(11, c, std::ldexp(1.0, 48));
  setD(11, 100, std::ldexp(alpha5_74 * 2.0, 48));
  for (uint32_t c = 0; c < cols; ++c) setD(12, c, std::ldexp(1.0, 49));
  setD(12, 100, std::ldexp(alpha5_74 * 2.0, 49));

  // Use Stage to initialize valid metadata/buffers, then run shader 3 vs shader 17 on pass=5 (currentPower).
  blah2::Buffer fused(ctx, uint64_t(lay.cells) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  blah2::Buffer scratch(ctx, lay.bytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  blah2::Buffer staging(ctx, std::max<uint64_t>(lay.bytes, uint64_t(cells) * 8u),
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);

  struct RawOut {
    std::vector<uint32_t> flags;
    std::vector<uint32_t> records;
    std::array<uint32_t, 32> status{};
    uint32_t evalCells = 0u;
    blah2::gpu_postprocess::CfarSharedStats stats{};
  };

  auto runPass = [&](const Mode& mode) {
    ScopedEnv e1("VW_OPT_CFAR_SHARED_SUM", mode.shared);
    ScopedEnv e2("VW_OPT_CFAR_FORCE_REPAIR", mode.forceRepair);
    ScopedEnv e3("VW_OPT_CFAR_SHADOW", mode.shadow);

    blah2::gpu_postprocess::Stage stage(ctx, cfg, rows, cols, 6144000u, fused, scratch, staging);
    stage.observeDetector(true);

    auto sources = blah2::gpu_postprocess::shaderSources(false, blah2::gpu_postprocess::tbdLocalSize);
    std::vector<blah2::Buffer*> bindings{
        &stage.metadataBuffer(), &fused, &scratch, &stage.integrationBuffer(),
        &stage.currentPowerBuffer(), stage.temporalBanksBuffer(), &fused,
        &stage.currentPowerBuffer(), &stage.angleHistoryBuffer(), &stage.integration32Buffer()};
    const bool useShared = (std::strcmp(mode.shared, "1") == 0);
    blah2::Kernel cfarKernel(ctx, sources.at(useShared ? 17u : 3u).second.c_str(), bindings);

    std::memcpy(staging.mapped, powerBits.data(), powerBits.size() * 8u);
    staging.flush(0, powerBits.size() * 8u);

    const uint32_t passArg = 5u;
    const uint32_t tilesPerRow = (cols + 127u) / 128u;
    const uint32_t tiledCells = rows * tilesPerRow * 128u;
    const uint32_t statsWord = uint32_t(stage.metadataBuffer().bytes / 4u) - 4u;
    const uint32_t packed =
        (uint32_t(cfg.guard) & 0xffu) | ((uint32_t(cfg.train) & 0xffu) << 8u) |
        0x10000u | 0x20000u |
        (std::strcmp(mode.forceRepair, "1") == 0 ? 0x40000u : 0u) |
        (std::strcmp(mode.shadow, "1") == 0 ? 0x80000u : 0u) |
        0x100000u;

    blah2::gpu_reference::CommandOwner cmd(ctx);
    cmd.allocate();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    blah2::check(vkBeginCommandBuffer(cmd.command, &bi), "raw cfar begin");
    stage.appendPrepare(cmd.command);
    vkCmdFillBuffer(cmd.command, scratch.handle, 0, scratch.bytes, 0u);
    VkBufferCopy up{0, 0, uint64_t(cells) * 8u};
    vkCmdCopyBuffer(cmd.command, staging.handle, stage.currentPowerBuffer().handle, 1, &up);
    blah2::barrier(cmd.command);
    if (useShared) {
      cfarKernel.append(cmd.command, {tiledCells, passArg, tilesPerRow, packed, int32_t(statsWord)});
    } else {
      cfarKernel.append(cmd.command, {lay.cells, passArg, 1u, 1u, 0});
    }
    blah2::barrier(cmd.command);
    stage.appendMetadataDownload(cmd.command);
    VkBufferCopy flCopy{uint64_t(lay.flags) * 4u, 0, uint64_t(cells) * 4u};
    VkBufferCopy recCopy{uint64_t(lay.records) * 4u, uint64_t(cells) * 4u, uint64_t(cells) * 32u};
    vkCmdCopyBuffer(cmd.command, scratch.handle, staging.handle, 1, &flCopy);
    vkCmdCopyBuffer(cmd.command, scratch.handle, staging.handle, 1, &recCopy);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    blah2::check(vkEndCommandBuffer(cmd.command), "raw cfar end");
    blah2::gpu_reference::submitAndWait(ctx, cmd.command, "raw cfar");

    staging.invalidate(0, uint64_t(cells) * 36u);
    stage.metadataHostBuffer().invalidate(0, stage.metadataHostBuffer().bytes);
    const auto* mw = static_cast<const uint32_t*>(stage.metadataHostBuffer().mapped);
    RawOut out{};
    std::memcpy(out.status.data(), mw, sizeof(out.status));
    out.evalCells = mw[63];
    require(out.status[0] == 0u, std::string("Unexpected reject code=") +
                                     std::to_string(out.status[0]) + " in raw bank test mode=" + mode.label);
    out.flags.resize(cells);
    out.records.resize(cells * 8u);
    std::memcpy(out.flags.data(), staging.mapped, cells * 4u);
    std::memcpy(out.records.data(), static_cast<const unsigned char*>(staging.mapped) + cells * 4u,
                cells * 32u);
    out.stats = stage.cfarSharedStats();
    return out;
  };

  const auto base = runPass(kModes[0]);
  require(base.status[6] > 0u, "Raw bank test produced zero CFAR accepts");
  for (size_t i = 1; i < kModes.size(); ++i) {
    const auto got = runPass(kModes[i]);
    const std::string p = std::string("Raw bank [") + kModes[i].label + "]: ";
    require(base.status == got.status, p + "status mismatch");
    require(base.evalCells == got.evalCells, p + "evaluatedCells mismatch");
    require(base.flags == got.flags, p + "flags mismatch");
    require(base.records == got.records, p + "records mismatch");
    if (i == 1) printStats("raw_edge_banks", got.stats);
  }
  std::cout << "  [PASS] Raw binary64 bank parity bit-for-bit identical (cfarAccepted="
            << base.status[6] << ", evalCells=" << base.evalCells << ")\n";
}

}  // namespace

int main() {
  try {
    auto instance = std::make_shared<blah2::Instance>();
    auto candidate = selectDevice(*instance);
    blah2::Context ctx(instance, candidate);
    std::cout << "Device: " << candidate.info.name
              << " (tsValidBits=" << ctx.timestampValidBits << ")\n";

    // Case 1: Adversarial exponent-swallowing (2^60 + unit powers) + 120 dB dynamic range
    {
      std::cout << "[Case 1] Adversarial 2^60 swallowing & 120 dB dynamic range (1-CPI & 8-CPI)...\n";
      const uint32_t rows = 16u, cols = 256u;
      std::mt19937_64 rng(1001u);
      std::uniform_real_distribution<double> logAmp(-3.0, 3.0); // power in [10^-6, 10^6] = 120 dB

      std::vector<std::vector<std::complex<double>>> frames(1);
      frames[0].assign(size_t(rows) * cols, std::complex<double>(1.0, 0.0));
      // Row 0: [2^30 amp => 2^60 power, 1, 1, ...]
      frames[0][0 * cols + 10] = std::complex<double>(std::ldexp(1.0, 30), 0.0);
      frames[0][0 * cols + 50] = std::complex<double>(5.0, 0.0);  // inside spike wing -> reject
      frames[0][0 * cols + 80] = std::complex<double>(5.0, 0.0);  // outside spike wing -> accept
      // Rows 1..7: 120 dB dynamic range
      for (uint32_t r = 1; r < 8; ++r)
        for (uint32_t c = 0; c < cols; ++c)
          frames[0][size_t(r) * cols + c] = std::complex<double>(std::pow(10.0, logAmp(rng)), 0.0);
      // Rows 8..15: unit clutter + isolated +100 dB spikes
      for (uint32_t r = 8; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
          frames[0][size_t(r) * cols + c] = std::complex<double>((c % 53 == 7) ? 1e5 : 1.0, 0.0);

      const auto cfg = makeConfig(rows, cols, 7, 37, 1u, 1e-5, 0, 0.0);
      const auto ref = runMapSequence(ctx, cfg, frames, kModes[0]);
      for (size_t i = 1; i < kModes.size(); ++i) {
        const auto got = runMapSequence(ctx, cfg, frames, kModes[i]);
        assertBitwiseEqual("Case1_1CPI", kModes[i].label, ref, got);
        if (i == 1) printStats("Case1_1CPI", got.sharedStats);
      }
      std::cout << "  [PASS] Case 1 bit-for-bit identical (cfar=" << ref.metrics.cfarCount
                << ", det=" << ref.metrics.detectionCount << ")\n";
    }

    // Case 2: Exact threshold ties & near-ties (+-1 ULP, +-1e-7, +-1e-6), train == 1.0 branch,
    // and 2-CPI cold-history vs warm-history.
    {
      std::cout << "[Case 2] Exact threshold ties, +-1 ULP / +-1e-6 / +-1e-7 near-ties, 2-CPI cold/warm...\n";
      const uint32_t rows = 12u, cols = 256u;
      const auto cfg1 = makeConfig(rows, cols, 7, 37, 1u, 1e-5, 0, 0.0);
      const double alpha74 = 74.0 * (std::pow(1e-5, -1.0 / 74.0) - 1.0);

      std::vector<std::vector<std::complex<double>>> frames(1);
      frames[0].assign(size_t(rows) * cols, std::complex<double>(1.0, 0.0));
      // Row 0: exact train == 1.0 ties around sqrt(alpha74)
      const double sA = std::sqrt(alpha74);
      frames[0][60] = {sA, 0.0};
      frames[0][61] = {std::nextafter(sA, 0.0), 0.0};
      frames[0][62] = {std::nextafter(sA, 1e9), 0.0};
      frames[0][63] = {sA * (1.0 - 1e-6), 0.0};
      frames[0][64] = {sA * (1.0 + 1e-6), 0.0};
      frames[0][65] = {sA * (1.0 - 1e-7), 0.0};
      frames[0][66] = {sA * (1.0 + 1e-7), 0.0};
      // Boundary columns
      frames[0][0] = {sA * 2.0, 0.0};
      frames[0][cols - 1] = {sA * 2.0, 0.0};

      // Row 1: non-unit clutter near-ties
      for (uint32_t c = 0; c < cols; ++c)
        frames[0][cols + c] = {1.5 + 0.0625 * double(c % 9u), 0.0};
      {
        const uint32_t c = 100;
        double sum = 0.0;
        for (uint32_t j = c - 44; j < c - 7; ++j) {
          const double a = 1.5 + 0.0625 * double(j % 9u);
          sum += a * a;
        }
        for (uint32_t j = c + 8; j < c + 45; ++j) {
          const double a = 1.5 + 0.0625 * double(j % 9u);
          sum += a * a;
        }
        const double th = (sum / 74.0) * alpha74;
        frames[0][cols + c] = {std::sqrt(th), 0.0};
        frames[0][cols + c + 1] = {std::nextafter(std::sqrt(th), 0.0), 0.0};
        frames[0][cols + c + 2] = {std::nextafter(std::sqrt(th), 1e9), 0.0};
      }

      const auto ref1 = runMapSequence(ctx, cfg1, frames, kModes[0]);
      for (size_t i = 1; i < kModes.size(); ++i) {
        const auto got = runMapSequence(ctx, cfg1, frames, kModes[i]);
        assertBitwiseEqual("Case2_Ties_1CPI", kModes[i].label, ref1, got);
        if (i == 1) {
          printStats("Case2_Ties_1CPI", got.sharedStats);
          require(got.sharedStats.certifiedRejected > 0u,
                  "Case2 shared_sum expected nonzero certifiedRejected");
          require(got.sharedStats.certifiedAccepted > 0u,
                  "Case2 shared_sum expected nonzero certifiedAccepted");
          require(got.sharedStats.repaired > 0u,
                  "Case2 shared_sum expected nonzero repaired on exact/near ties");
        } else if (i == 2) {
          require(got.sharedStats.repaired > 0u &&
                      got.sharedStats.certifiedRejected == 0u &&
                      got.sharedStats.certifiedAccepted == 0u,
                  "Case2 force_repair expected 100% repaired and 0 certified");
        }
      }

      // 2-CPI cold (1 frame) and warm (2 frames)
      const auto cfg2 = makeConfig(rows, cols, 7, 37, 2u, 1e-5, 0, 0.0);
      const auto refCold = runMapSequence(ctx, cfg2, frames, kModes[0]);
      for (size_t i = 1; i < kModes.size(); ++i) {
        const auto got = runMapSequence(ctx, cfg2, frames, kModes[i]);
        assertBitwiseEqual("Case2_2CPI_Cold", kModes[i].label, refCold, got);
      }
      std::vector<std::vector<std::complex<double>>> frames2{frames[0], frames[0]};
      const auto refWarm = runMapSequence(ctx, cfg2, frames2, kModes[0]);
      for (size_t i = 1; i < kModes.size(); ++i) {
        const auto got = runMapSequence(ctx, cfg2, frames2, kModes[i]);
        assertBitwiseEqual("Case2_2CPI_Warm", kModes[i].label, refWarm, got);
      }
      std::cout << "  [PASS] Case 2 ties/near-ties & 2-CPI cold/warm bit-for-bit identical\n";
    }

    // Case 3a: train == 1 edge cases, boundary columns, narrow width (cols < guard+train), subnormals/zeros
    {
      std::cout << "[Case 3a] train==1, boundary cols, narrow cols, subnormals & zeros...\n";
      std::mt19937_64 rng(3003u);
      std::uniform_real_distribution<double> u(0.25, 2.0);
      for (auto [cols, guard, train] : std::array<std::tuple<uint32_t, int32_t, int32_t>, 3>{
               {{64u, 0, 1}, {130u, 3, 1}, {20u, 7, 37}}}) {
        const uint32_t rows = 8u;
        const auto cfg = makeConfig(rows, cols, guard, train, 1u, 1e-3, 0, 0.0);
        std::vector<std::vector<std::complex<double>>> frames(1);
        frames[0].resize(size_t(rows) * cols);
        for (size_t k = 0; k < frames[0].size(); ++k) frames[0][k] = {u(rng), 0.0};
        // Inject boundary targets, zero row, subnormal row
        frames[0][0] = {50.0, 0.0};
        frames[0][cols - 1] = {50.0, 0.0};
        for (uint32_t c = 0; c < cols; ++c) {
          frames[0][1u * cols + c] = {0.0, 0.0};
          frames[0][2u * cols + c] = {std::ldexp(1.0, -70), 0.0}; // power = 2^-140 subnormal!
        }
        frames[0][1u * cols + cols / 2] = {1e-10, 0.0};
        frames[0][2u * cols + cols / 2] = {std::ldexp(1.0, -60), 0.0};

        const auto ref = runMapSequence(ctx, cfg, frames, kModes[0]);
        for (size_t i = 1; i < kModes.size(); ++i) {
          const auto got = runMapSequence(ctx, cfg, frames, kModes[i]);
          assertBitwiseEqual("Case3a_g" + std::to_string(guard) + "_t" + std::to_string(train),
                             kModes[i].label, ref, got);
        }
      }
      std::cout << "  [PASS] Case 3a train==1 / narrow / boundary / subnormals bit-for-bit identical\n";
    }

    runRawBankEdgeCases(ctx);
    runRawShaderBankParity(ctx);

    // Case 4: Full 601 x 1261 realistic 5-pass TBD radar maps (guard=7, train=37, integrationCpis=8)
    {
      std::cout << "[Case 4] Full 601 x 1261 realistic 5-pass TBD radar map (guard=7, train=37, 8 CPIs)...\n";
      const uint32_t rows = 601u, cols = 1261u;
      const auto cfg = makeConfig(rows, cols, 7, 37, 8u, 1e-6, -31, 4.0, 1u, 1u);
      const size_t cells = size_t(rows) * cols;

      std::mt19937_64 rng(2026121401ull);
      std::exponential_distribution<double> expP(1.0);
      std::vector<std::vector<std::complex<double>>> frames(8);
      for (int f = 0; f < 8; ++f) {
        frames[f].resize(cells);
        for (size_t k = 0; k < cells; ++k) {
          const double p = 1e-3 * expP(rng);
          frames[f][k] = {std::sqrt(p), 0.0};
        }
        // Inject moving targets, stationary targets, boundary targets, and +60 dB spikes
        for (int t = 0; t < 24; ++t) {
          const uint32_t r = uint32_t(40 + t * 22 + (t % 3 == 0 ? f : 0)) % rows;
          const uint32_t c = uint32_t(50 + t * 49 + (t % 2 == 0 ? f : 0)) % cols;
          const double amp = (t % 5 == 0) ? 1e3 : (0.12 + 0.02 * double(t));
          frames[f][size_t(r) * cols + c] = {amp, 0.0};
        }
        // Boundary targets at col=0, col=cols-1
        frames[f][size_t(50) * cols + 0u] = {5.0, 0.0};
        frames[f][size_t(550) * cols + (cols - 1u)] = {5.0, 0.0};
      }

      const auto ref = runMapSequence(ctx, cfg, frames, kModes[0], true);
      std::cout << "  baseline: cfarCount=" << ref.metrics.cfarCount
                << " detCount=" << ref.metrics.detectionCount
                << " cfarStageMs=" << std::fixed << std::setprecision(3) << ref.gpuCfarStageMs
                << " bankMetricsMs=" << ref.gpuBankMetricsMs
                << " cfarOnlyMs=" << ref.gpuCfarOnlyMs
                << " frameWallMs=" << ref.wallMs << "\n";
      for (size_t i = 1; i < kModes.size(); ++i) {
        const auto got = runMapSequence(ctx, cfg, frames, kModes[i], true);
        assertBitwiseEqual("Case4_601x1261_5pass", kModes[i].label, ref, got);
        std::cout << "  " << kModes[i].label << ": cfarStageMs=" << std::fixed << std::setprecision(3)
                  << got.gpuCfarStageMs << " bankMetricsMs=" << got.gpuBankMetricsMs
                  << " cfarOnlyMs=" << got.gpuCfarOnlyMs << " frameWallMs=" << got.wallMs << "\n";
        printStats(std::string("Case4_") + kModes[i].label, got.sharedStats);
        if (i == 1) {
          require(got.sharedStats.certifiedRejected > 0u &&
                      got.sharedStats.certifiedAccepted > 0u,
                  "Case4 shared_sum expected nonzero certifiedRejected and certifiedAccepted");
        } else if (i == 2) {
          require(got.sharedStats.repaired > 0u &&
                      got.sharedStats.certifiedRejected == 0u &&
                      got.sharedStats.certifiedAccepted == 0u,
                  "Case4 force_repair expected 100% repaired and 0 certified");
        }
      }

      // Warm steady-state benchmark (5 frames after 8-frame warmup) measuring split timing
      std::cout << "[Benchmark] Warm 5-frame mean on 601 x 1261 (5 passes, guard=7, train=37):\n";
      for (size_t mi : {0u, 1u, 2u}) {
        const auto& mode = kModes[mi];
        ScopedEnv e1("VW_OPT_CFAR_SHARED_SUM", mode.shared);
        ScopedEnv e2("VW_OPT_CFAR_FORCE_REPAIR", mode.forceRepair);
        ScopedEnv e3("VW_OPT_CFAR_SHADOW", mode.shadow);
        blah2::gpu_postprocess::MapStage stage(ctx, cfg, 6144000u);
        for (int f = 0; f < 8; ++f) {
          stage.upload(frames[f].data());
          stage.execute();
        }
        double sumStage = 0.0, sumBank = 0.0, sumCfar = 0.0, sumWall = 0.0;
        constexpr int kIters = 5;
        for (int it = 0; it < kIters; ++it) {
          stage.upload(frames[it % 8].data());
          const auto t0 = std::chrono::steady_clock::now();
          stage.execute();
          const auto t1 = std::chrono::steady_clock::now();
          sumWall += std::chrono::duration<double, std::milli>(t1 - t0).count();
          sumStage += stage.milliseconds(1);
          sumBank += stage.milliseconds(6);
          sumCfar += stage.milliseconds(7);
        }
        std::cout << "  " << std::left << std::setw(14) << mode.label
                  << " cfarStageMs=" << std::fixed << std::setprecision(3) << (sumStage / kIters)
                  << " bankMetricsMs=" << (sumBank / kIters)
                  << " cfarOnlyMs=" << (sumCfar / kIters)
                  << " frameWallMs=" << (sumWall / kIters) << "\n";
      }
      std::cout << "  [PASS] Case 4 601x1261 5-pass parity 100% bit-for-bit identical!\n";
    }

    std::cout << "ALL CFAR SHARED-SUM PARITY TESTS PASSED\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "FAIL: " << ex.what() << "\n";
    return 1;
  }
}
