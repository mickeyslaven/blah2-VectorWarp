// Focused Vulkan GPU parity, init-rollback safety & disjoint-timing test for
// Sparse ECA-CD proven-exact optimizations (VW_OPT_SPARSE_BATCH_BC,
// VW_OPT_SPARSE_TAIL, VW_OPT_SPARSE_EARLY_SELECT, forced fallback, late
// shader/descriptor/query/submit fault injection) and Host Import tiled parity
// (VW_OPT_HOST_IMPORT_TILED).
// Verifies 100% bitwise output/state parity, exact disjoint GPU timestamp
// accounting, selected-K histogram, and exact forward append/transform counts.
#include "data/Map.h"
#include "process/ambiguity/GpuResidentInput.h"
#include "../../core/VulkanBackend.private.cpp"

#include <algorithm>
#include <array>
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

using ComplexF = std::complex<float>;
using ComplexD = std::complex<double>;

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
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
    if (value) {
      setenv(key.c_str(), value, 1);
    } else {
      unsetenv(key.c_str());
    }
  }
  ~ScopedEnv() {
    if (hadOld) {
      setenv(key.c_str(), oldVal.c_str(), 1);
    } else {
      unsetenv(key.c_str());
    }
  }
};

blah2::Candidate selectDevice(blah2::Instance& instance) {
  auto candidates = blah2::enumerate(instance);
  if (!candidates.empty()) return candidates.front();
  throw std::runtime_error("No physical Vulkan compute GPU available");
}

void submitOneTime(blah2::Context& ctx, const std::function<void(VkCommandBuffer)>& record,
                   const char* phase) {
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = ctx.pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  blah2::check(vkAllocateCommandBuffers(ctx.device, &ai, &cmd), phase);
  try {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    blah2::check(vkBeginCommandBuffer(cmd, &bi), phase);
    record(cmd);
    blah2::check(vkEndCommandBuffer(cmd), phase);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    blah2::ensureContextNotTimedOut(ctx, phase);
    blah2::check(vkQueueSubmit(ctx.queue, 1, &si, ctx.fence), phase);
    blah2::checkFenceWait(ctx, ctx.fence, blah2::waitFenceBounded(ctx, ctx.fence, phase), phase);
    blah2::check(vkResetFences(ctx.device, 1, &ctx.fence), phase);
  } catch (...) {
    ctx.quarantine.retireCommandBuffer(ctx.device, ctx.pool, cmd);
    throw;
  }
  ctx.quarantine.retireCommandBuffer(ctx.device, ctx.pool, cmd);
}

void buildSyntheticSignal(uint32_t samples, uint32_t seed, bool injectClutterRidges,
                          std::vector<ComplexD>& refF64, std::vector<ComplexF>& survF32) {
  std::mt19937 rng(seed);
  std::normal_distribution<double> nd(0.0, 0.7071067811865475);
  refF64.resize(samples);
  for (uint32_t i = 0; i < samples; ++i) {
    refF64[i] = ComplexD(nd(rng), nd(rng));
  }
  survF32.resize(samples);
  const double twoPiOverN = 6.28318530717958647692 / double(samples);
  struct Ridge { uint32_t lag; int dopplerBin; ComplexD amp; };
  // 10 strong Doppler-broadened distant multipath clutter ridges well above median gate (K >= 8 mandatory).
  const std::array<Ridge, 10> ridges{{
      {31u,  1, ComplexD(1.10, -0.40)},
      {47u, -2, ComplexD(-0.95, 0.55)},
      {64u,  2, ComplexD(0.85,  0.35)},
      {83u, -1, ComplexD(-0.80, -0.45)},
      {101u, 1, ComplexD(0.75,  0.60)},
      {119u,-2, ComplexD(-0.72, 0.42)},
      {137u, 2, ComplexD(0.68, -0.52)},
      {155u,-1, ComplexD(-0.65, -0.38)},
      {173u, 1, ComplexD(0.62,  0.48)},
      {191u,-2, ComplexD(-0.58, 0.44)},
  }};
  for (uint32_t i = 0; i < samples; ++i) {
    ComplexD acc(0.05 * nd(rng), 0.05 * nd(rng));
    if (injectClutterRidges) {
      for (const auto& r : ridges) {
        if (i >= r.lag) {
          const double ang = twoPiOverN * double(r.dopplerBin) * double(i);
          const ComplexD mod(std::cos(ang), std::sin(ang));
          acc += r.amp * mod * refF64[i - r.lag];
        }
      }
    }
    survF32[i] = ComplexF(float(acc.real()), float(acc.imag()));
  }
}

struct SparseRunResult {
  std::vector<uint8_t> survOutBytes;
  std::vector<uint8_t> stateBytes;
  std::vector<uint8_t> corrBytes;
  std::vector<uint8_t> weightsBytes;
  blah2::gpu_sparse_eca_cd::Stage::SubstepTiming timing{};
  bool batchBcActive = false;
  bool tailPlanActive = false;
  bool earlySelectActive = false;
  bool earlyRetainA = false;
  bool hasTimestampQueryPool = false;
  bool hasPipelineStatsQueryPool = false;
  uint32_t fftSize = 0u;
  uint32_t numBlocks = 0u;
  uint32_t chunkBlocks = 0u;
  uint32_t tailBlocks = 0u;
  uint32_t fwdPlanAppends = 0u;
  uint32_t fwdTransforms = 0u;
  uint32_t earlyPreFwdTransforms = 0u;
  uint32_t earlyDefFwdTransforms = 0u;
  uint64_t histCountAtSelectedK = 0u;
};

SparseRunResult runSparseCase(blah2::Context& ctx,
                              const blah2::gpu_sparse_eca_cd::Config& cfg,
                              const std::vector<ComplexD>& refF64,
                              const std::vector<ComplexF>& survF32,
                              bool ownsTail,
                              bool forceFallbackBatchBc = false,
                              bool forceFallbackTail = false,
                              bool forceFallbackEarlySelect = false,
                              bool poisonCorr = false,
                              blah2::gpu_sparse_eca_cd::Stage::FaultInjection faultInject = {}) {
  constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto pref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

  const uint32_t samples = uint32_t(refF64.size());
  const uint64_t refBytes = uint64_t(samples) * 16ull;
  const uint64_t survBytes = uint64_t(samples) * 8ull;
  const uint64_t survAllocBytes = ownsTail ? (2ull * survBytes) : survBytes;

  blah2::Buffer refDev(ctx, refBytes, dev);
  blah2::Buffer survDev(ctx, survAllocBytes, dev);
  blah2::Buffer refUp(ctx, refBytes, host, pref);
  blah2::Buffer survUp(ctx, survBytes, host, pref);
  blah2::Buffer survDown(ctx, survBytes, host, pref);
  blah2::Buffer stateDown(ctx, 256ull, host, pref);

  std::memcpy(refUp.mapped, refF64.data(), refBytes);
  refUp.flush(0, refBytes);
  std::memcpy(survUp.mapped, survF32.data(), survBytes);
  survUp.flush(0, survBytes);

  blah2::gpu_sparse_eca_cd::Stage stage(
      ctx, cfg, samples, refDev, survDev, 0u, ownsTail,
      forceFallbackBatchBc, forceFallbackTail, forceFallbackEarlySelect, faultInject);
  blah2::Buffer corrDown(ctx, stage.corrBuffer().bytes, host, pref);
  blah2::Buffer weightsDown(ctx, stage.weightsBuffer().bytes, host, pref);

  submitOneTime(ctx, [&](VkCommandBuffer cb) {
    // Poison only the borrowed surveillance tail (no overlap with surv copy) and weights/optional corrBuf.
    if (survDev.bytes > survBytes) {
      vkCmdFillBuffer(cb, survDev.handle, survBytes, survDev.bytes - survBytes, 0x7fc12345u);
    }
    vkCmdFillBuffer(cb, stage.weightsBuffer().handle, 0, stage.weightsBuffer().bytes, 0x7fc98765u);
    if (poisonCorr) {
      vkCmdFillBuffer(cb, stage.corrBuffer().handle, 0, stage.corrBuffer().bytes, 0x7fc54321u);
    }
    VkBufferCopy cpRef{0, 0, refBytes};
    vkCmdCopyBuffer(cb, refUp.handle, refDev.handle, 1, &cpRef);
    VkBufferCopy cpSurv{0, 0, survBytes};
    vkCmdCopyBuffer(cb, survUp.handle, survDev.handle, 1, &cpSurv);
    blah2::barrier(cb);

    stage.append(cb, true /*copyBackToSurv*/);
    blah2::barrier(cb);

    VkBufferCopy cpOut{0, 0, survBytes};
    vkCmdCopyBuffer(cb, survDev.handle, survDown.handle, 1, &cpOut);
    VkBufferCopy cpSt{0, 0, 256ull};
    vkCmdCopyBuffer(cb, stage.stateBuffer().handle, stateDown.handle, 1, &cpSt);
    VkBufferCopy cpCorr{0, 0, stage.corrBuffer().bytes};
    vkCmdCopyBuffer(cb, stage.corrBuffer().handle, corrDown.handle, 1, &cpCorr);
    VkBufferCopy cpWts{0, 0, stage.weightsBuffer().bytes};
    vkCmdCopyBuffer(cb, stage.weightsBuffer().handle, weightsDown.handle, 1, &cpWts);
    VkMemoryBarrier hr{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hr.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hr.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &hr, 0, nullptr, 0, nullptr);
  }, "sparse eca opt parity");

  survDown.invalidate(0, survBytes);
  stateDown.invalidate(0, 256ull);
  corrDown.invalidate(0, stage.corrBuffer().bytes);
  weightsDown.invalidate(0, stage.weightsBuffer().bytes);

  SparseRunResult res{};
  res.survOutBytes.resize(survBytes);
  std::memcpy(res.survOutBytes.data(), survDown.mapped, survBytes);
  res.stateBytes.resize(256u);
  std::memcpy(res.stateBytes.data(), stateDown.mapped, 256u);
  res.corrBytes.resize(stage.corrBuffer().bytes);
  std::memcpy(res.corrBytes.data(), corrDown.mapped, stage.corrBuffer().bytes);
  res.weightsBytes.resize(stage.weightsBuffer().bytes);
  std::memcpy(res.weightsBytes.data(), weightsDown.mapped, stage.weightsBuffer().bytes);
  require(stage.readStatsAfterFence(res.timing), "Sparse ECA-CD stats readback failed");
  res.batchBcActive = stage.batchBcActive();
  res.tailPlanActive = stage.tailPlanActive();
  res.earlySelectActive = stage.earlySelectActive();
  res.earlyRetainA = stage.earlyRetainA();
  res.hasTimestampQueryPool = stage.hasTimestampQueryPool();
  res.hasPipelineStatsQueryPool = stage.hasPipelineStatsQueryPool();
  res.fftSize = stage.fftSize();
  res.numBlocks = stage.numBlocks();
  res.chunkBlocks = stage.chunkBlocks();
  res.tailBlocks = stage.tailBlocks();
  res.fwdPlanAppends = stage.forwardPlanAppendsPerCall();
  res.fwdTransforms = stage.forwardTransformsPerCall();
  res.earlyPreFwdTransforms = stage.earlyPreForwardTransforms();
  res.earlyDefFwdTransforms = stage.earlyDeferredForwardTransforms();
  const uint32_t kClamped = std::min<uint32_t>(res.timing.selectedK, blah2::gpu_sparse_eca_cd::Config::kMaxLags);
  res.histCountAtSelectedK = stage.kHistogram()[kClamped];
  return res;
}

struct SyntheticRidge {
  int32_t lag;
  int dopplerBin;
  ComplexD amp;
};

void buildControlledSignal(uint32_t samples, uint32_t seed,
                           const std::vector<SyntheticRidge>& ridges,
                           double noiseStd,
                           std::vector<ComplexD>& refF64,
                           std::vector<ComplexF>& survF32) {
  std::mt19937 rng(seed);
  std::normal_distribution<double> nd(0.0, 0.7071067811865475);
  refF64.resize(samples);
  for (uint32_t i = 0; i < samples; ++i) {
    refF64[i] = ComplexD(nd(rng), nd(rng));
  }
  survF32.resize(samples);
  const double twoPiOverN = 6.28318530717958647692 / double(samples);
  for (uint32_t i = 0; i < samples; ++i) {
    ComplexD acc(noiseStd * nd(rng), noiseStd * nd(rng));
    for (const auto& r : ridges) {
      const int64_t rIdx = int64_t(i) - int64_t(r.lag);
      if (rIdx >= 0 && rIdx < int64_t(samples)) {
        const double ang = twoPiOverN * double(r.dopplerBin) * double(i);
        const ComplexD mod(std::cos(ang), std::sin(ang));
        acc += r.amp * mod * refF64[size_t(rIdx)];
      }
    }
    survF32[i] = ComplexF(float(acc.real()), float(acc.imag()));
  }
}

void verifyDeferredPredicationAndCorr(const char* label,
                                      const SparseRunResult& got,
                                      const SparseRunResult& base,
                                      uint32_t halfSpan,
                                      bool expectVerify,
                                      bool expectPipeStats) {
  require(got.stateBytes == base.stateBytes,
          std::string(label) + ": stateBuffer bitwise mismatch vs baseline");
  require(got.survOutBytes == base.survOutBytes,
          std::string(label) + ": survOut bitwise mismatch vs baseline");
  const uint32_t D = 2u * halfSpan + 1u;
  const size_t planeBytes = size_t(got.fftSize) * 8u;
  const uint32_t numChunks = (got.numBlocks + got.chunkBlocks - 1u) / got.chunkBlocks;
  if (!got.earlySelectActive) {
    require(got.corrBytes == base.corrBytes,
            std::string(label) + ": fallback corrBytes mismatch vs baseline");
    return;
  }
  if (got.timing.selectedK == 0u) {
    // Non-static S planes must match baseline bitwise; deferred planes must remain untouched poison sentinel.
    for (uint32_t p = 0u; p < 2u * D; ++p) {
      const size_t off = size_t(p) * planeBytes;
      if (p < D && p != halfSpan) {
        require(std::memcmp(got.corrBytes.data() + off, base.corrBytes.data() + off, planeBytes) == 0,
                std::string(label) + ": non-static corrS plane " + std::to_string(p) + " mismatch");
      } else {
        const auto* words = reinterpret_cast<const uint32_t*>(got.corrBytes.data() + off);
        const size_t nWords = planeBytes / sizeof(uint32_t);
        for (size_t w = 0; w < nWords; ++w) {
          if (words[w] != 0x7fc54321u) {
            throw std::runtime_error(std::string(label) + ": deferred corr plane " +
                                     std::to_string(p) + " was modified on K==0 at word " + std::to_string(w));
          }
        }
      }
    }
    if (expectVerify) {
      require(got.timing.deferredWitnessValid,
              std::string(label) + ": deferred witness readback missing");
      require(got.timing.deferredPackDispatches == 0u && got.timing.deferredScatterDispatches == 0u,
              std::string(label) + ": deferred witness non-zero on K==0 (pack=" +
              std::to_string(got.timing.deferredPackDispatches) + " scatter=" +
              std::to_string(got.timing.deferredScatterDispatches) + ")");
      if (expectPipeStats) {
        require(got.timing.deferredInvocationsValid,
                std::string(label) + ": pipeline stats query missing on K==0");
        require(got.timing.deferredComputeInvocations == 0u,
                std::string(label) + ": deferred compute invocations non-zero on K==0 (" +
                std::to_string(got.timing.deferredComputeInvocations) + ")");
      }
    } else {
      require(!got.timing.deferredWitnessValid && !got.timing.deferredInvocationsValid,
              std::string(label) + ": verification instrumentation leaked into uninstrumented run");
    }
  } else {
    require(got.corrBytes == base.corrBytes,
            std::string(label) + ": active K>0 corrBytes bitwise mismatch vs baseline");
    const size_t activeWeightBytes = std::min<size_t>(
        size_t(got.timing.selectedK) * size_t(D) * 8u, got.weightsBytes.size());
    require(activeWeightBytes > 0u &&
            std::memcmp(got.weightsBytes.data(), base.weightsBytes.data(), activeWeightBytes) == 0,
            std::string(label) + ": active K>0 weightsBytes [0..M) bitwise mismatch vs baseline");
    require(got.weightsBytes == base.weightsBytes,
            std::string(label) + ": active K>0 full poisoned weightsBytes bitwise mismatch vs baseline");
    if (expectVerify) {
      require(got.timing.deferredWitnessValid,
              std::string(label) + ": deferred witness readback missing on K>0");
      const uint32_t expectedPacks = numChunks * (halfSpan + 1u);
      require(got.timing.deferredPackDispatches == expectedPacks &&
              got.timing.deferredScatterDispatches == 1u,
              std::string(label) + ": deferred witness count mismatch on K>0 (pack=" +
              std::to_string(got.timing.deferredPackDispatches) + " expected=" +
              std::to_string(expectedPacks) + " scatter=" +
              std::to_string(got.timing.deferredScatterDispatches) + ")");
      if (expectPipeStats) {
        require(got.timing.deferredInvocationsValid && got.timing.deferredComputeInvocations > 0u,
                std::string(label) + ": deferred compute invocations must be >0 on K>0");
      }
    }
  }
  const std::string invStr = !expectVerify
      ? "uninstrumented"
      : (got.timing.deferredInvocationsValid
             ? std::to_string(got.timing.deferredComputeInvocations)
             : "unavailable");
  std::cout << "[EARLY-PROOF] " << label
            << " K=" << got.timing.selectedK
            << " early_select=" << (got.earlySelectActive ? 1 : 0)
            << " retain_a=" << (got.earlyRetainA ? 1 : 0)
            << " batch_bc=" << (got.batchBcActive ? 1 : 0)
            << " tail=" << (got.tailPlanActive ? 1 : 0)
            << " verify=" << (expectVerify ? 1 : 0)
            << " def_pack=" << got.timing.deferredPackDispatches
            << " def_scatter=" << got.timing.deferredScatterDispatches
            << " invocations=" << invStr
            << " BITWISE EXACT\n";
}

void testDirectSelectorTieAndThreshold(blah2::Context& ctx) {
  constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto pref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  constexpr int32_t effMinLag = -100;
  constexpr uint32_t spanCount = 201u;
  constexpr uint32_t halfSpan = 2u;

  blah2::Buffer dummyRef(ctx, 64ull, dev), dummySurv(ctx, 64ull, dev), dummyCorr(ctx, 64ull, dev);
  blah2::Buffer lagEnergy(ctx, spanCount * sizeof(float), dev);
  blah2::Buffer state(ctx, 64ull * 4ull, dev);
  blah2::Buffer dummyNorm(ctx, 64ull, dev), dummyRhs(ctx, 64ull, dev);
  blah2::Buffer energyUp(ctx, spanCount * sizeof(float), host, pref);
  blah2::Buffer stateDown(ctx, 64ull * 4ull, host, pref);

  const std::string src = blah2::gpu_sparse_eca_cd::Stage::selectAndAssembleShaderSource(true);
  blah2::Kernel k(ctx, src.c_str(),
                  std::vector<blah2::Buffer*>{&dummyRef, &dummySurv, &dummyCorr, &lagEnergy,
                                              &state, &dummyNorm, &dummyRhs},
                  sizeof(blah2::gpu_sparse_eca_cd::Stage::AssemblePush));

  auto runSelect = [&](const std::vector<float>& energies, uint32_t maxLags, float minRatio,
                       std::array<uint32_t, 64>& outSt) {
    require(energies.size() == spanCount, "selector test energy size mismatch");
    std::memcpy(energyUp.mapped, energies.data(), spanCount * sizeof(float));
    energyUp.flush(0, spanCount * sizeof(float));
    uint32_t ratioBits = 0u;
    std::memcpy(&ratioBits, &minRatio, sizeof(ratioBits));
    blah2::gpu_sparse_eca_cd::Stage::AssemblePush p{
        128u, 1u, 200000u, 4096u, halfSpan, maxLags, spanCount, ratioBits, effMinLag, 16u, 0u, 0u};
    submitOneTime(ctx, [&](VkCommandBuffer cb) {
      vkCmdFillBuffer(cb, state.handle, 0, state.bytes, 0u);
      VkBufferCopy cpE{0, 0, spanCount * sizeof(float)};
      vkCmdCopyBuffer(cb, energyUp.handle, lagEnergy.handle, 1, &cpE);
      blah2::barrier(cb);
      k.appendWide(cb, p, 128u);
      blah2::barrier(cb);
      VkBufferCopy cpS{0, 0, state.bytes};
      vkCmdCopyBuffer(cb, state.handle, stateDown.handle, 1, &cpS);
      VkMemoryBarrier hr{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      hr.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      hr.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &hr, 0, nullptr, 0, nullptr);
    }, "direct selector tie/threshold");
    stateDown.invalidate(0, state.bytes);
    std::memcpy(outSt.data(), stateDown.mapped, sizeof(outSt));
  };

  // 1. Exact tie between -45 and +45 (identical energy 20.0f, identical |lag|=45): must pick -45.
  {
    std::vector<float> e(spanCount, 1.0f);
    e[size_t(45 - effMinLag)] = 20.0f;
    e[size_t(-45 - effMinLag)] = 20.0f;
    std::array<uint32_t, 64> st{};
    runSelect(e, 1u, 4.0f, st);
    require(st[0] == 1u && static_cast<int32_t>(st[4]) == -45,
            "selector signed tie-break failed: expected K=1, lag=-45, got K=" +
            std::to_string(st[0]) + " lag=" + std::to_string(static_cast<int32_t>(st[4])));
  }
  // 2. Exact tie on energy between +30 and -40 (|30| < |40|): must pick +30.
  {
    std::vector<float> e(spanCount, 1.0f);
    e[size_t(30 - effMinLag)] = 25.0f;
    e[size_t(-40 - effMinLag)] = 25.0f;
    std::array<uint32_t, 64> st{};
    runSelect(e, 1u, 4.0f, st);
    require(st[0] == 1u && static_cast<int32_t>(st[4]) == 30,
            "selector |lag| tie-break failed: expected K=1, lag=+30");
  }
  // 3. Exact threshold boundary: energy == 4.0f accepted, nextafter(4.0f, 0.0f) rejected.
  {
    std::vector<float> e(spanCount, 1.0f);
    e[size_t(20 - effMinLag)] = 4.0f;
    e[size_t(-20 - effMinLag)] = std::nextafter(4.0f, 0.0f);
    std::array<uint32_t, 64> st{};
    runSelect(e, 4u, 4.0f, st);
    require(st[0] == 1u && static_cast<int32_t>(st[4]) == 20,
            "selector threshold-equality boundary failed: expected K=1, lag=+20, got K=" +
            std::to_string(st[0]) + " lag=" + std::to_string(static_cast<int32_t>(st[4])));
  }
  std::cout << "[SELECTOR-EXACT] Signed tie (-45 vs +45), |lag| tie (+30 vs -40), and threshold equality (==4.0 vs 1-ULP below) PASSED!\n";
}

void runMultiCpiTransitionSequence(blah2::Context& baseCtx,
                                   blah2::Context& earlyCtx,
                                   const char* label,
                                   const blah2::gpu_sparse_eca_cd::Config& cfg,
                                   uint32_t samples,
                                   const std::vector<std::vector<SyntheticRidge>>& cpiRidges,
                                   const std::vector<uint32_t>& expectedK,
                                   bool expectVerify) {
  constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto pref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  const uint64_t refBytes = uint64_t(samples) * 16ull;
  const uint64_t survBytes = uint64_t(samples) * 8ull;

  blah2::Buffer refDevB(baseCtx, refBytes, dev), survDevB(baseCtx, 2ull * survBytes, dev);
  blah2::Buffer refUpB(baseCtx, refBytes, host, pref), survUpB(baseCtx, survBytes, host, pref);
  blah2::Buffer survDownB(baseCtx, survBytes, host, pref), stateDownB(baseCtx, 256ull, host, pref);

  blah2::Buffer refDevE(earlyCtx, refBytes, dev), survDevE(earlyCtx, 2ull * survBytes, dev);
  blah2::Buffer refUpE(earlyCtx, refBytes, host, pref), survUpE(earlyCtx, survBytes, host, pref);
  blah2::Buffer survDownE(earlyCtx, survBytes, host, pref), stateDownE(earlyCtx, 256ull, host, pref);

  std::unique_ptr<blah2::gpu_sparse_eca_cd::Stage> stageBase;
  {
    ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
    ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
    ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
    ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "0");
    stageBase = std::make_unique<blah2::gpu_sparse_eca_cd::Stage>(baseCtx, cfg, samples, refDevB, survDevB, 0u, true);
  }
  std::unique_ptr<blah2::gpu_sparse_eca_cd::Stage> stageEarly;
  {
    ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
    ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
    ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
    ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", expectVerify ? "1" : "0");
    stageEarly = std::make_unique<blah2::gpu_sparse_eca_cd::Stage>(earlyCtx, cfg, samples, refDevE, survDevE, 0u, true);
  }
  blah2::Buffer corrDownB(baseCtx, stageBase->corrBuffer().bytes, host, pref);
  blah2::Buffer corrDownE(earlyCtx, stageEarly->corrBuffer().bytes, host, pref);
  blah2::Buffer wtsDownB(baseCtx, stageBase->weightsBuffer().bytes, host, pref);
  blah2::Buffer wtsDownE(earlyCtx, stageEarly->weightsBuffer().bytes, host, pref);

  for (size_t cpi = 0; cpi < cpiRidges.size(); ++cpi) {
    std::vector<ComplexD> refF64;
    std::vector<ComplexF> survF32;
    buildControlledSignal(samples, uint32_t(7000u + cpi * 17u), cpiRidges[cpi], 0.05, refF64, survF32);

    auto execOne = [&](blah2::Context& c, blah2::gpu_sparse_eca_cd::Stage& st,
                       blah2::Buffer& rDev, blah2::Buffer& sDev,
                       blah2::Buffer& rUp, blah2::Buffer& sUp,
                       blah2::Buffer& sDown, blah2::Buffer& stDown,
                       blah2::Buffer& cDown, blah2::Buffer& wDown) -> SparseRunResult {
      std::memcpy(rUp.mapped, refF64.data(), refBytes);
      rUp.flush(0, refBytes);
      std::memcpy(sUp.mapped, survF32.data(), survBytes);
      sUp.flush(0, survBytes);
      submitOneTime(c, [&](VkCommandBuffer cb) {
        if (sDev.bytes > survBytes) {
          vkCmdFillBuffer(cb, sDev.handle, survBytes, sDev.bytes - survBytes, 0x7fc12345u);
        }
        vkCmdFillBuffer(cb, st.weightsBuffer().handle, 0, st.weightsBuffer().bytes, 0x7fc98765u);
        vkCmdFillBuffer(cb, st.corrBuffer().handle, 0, st.corrBuffer().bytes, 0x7fc54321u);
        VkBufferCopy cpRef{0, 0, refBytes};
        vkCmdCopyBuffer(cb, rUp.handle, rDev.handle, 1, &cpRef);
        VkBufferCopy cpSurv{0, 0, survBytes};
        vkCmdCopyBuffer(cb, sUp.handle, sDev.handle, 1, &cpSurv);
        blah2::barrier(cb);
        st.append(cb, true);
        blah2::barrier(cb);
        VkBufferCopy cpOut{0, 0, survBytes};
        vkCmdCopyBuffer(cb, sDev.handle, sDown.handle, 1, &cpOut);
        VkBufferCopy cpSt{0, 0, 256ull};
        vkCmdCopyBuffer(cb, st.stateBuffer().handle, stDown.handle, 1, &cpSt);
        VkBufferCopy cpCorr{0, 0, st.corrBuffer().bytes};
        vkCmdCopyBuffer(cb, st.corrBuffer().handle, cDown.handle, 1, &cpCorr);
        VkBufferCopy cpWts{0, 0, st.weightsBuffer().bytes};
        vkCmdCopyBuffer(cb, st.weightsBuffer().handle, wDown.handle, 1, &cpWts);
        VkMemoryBarrier hr{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        hr.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hr.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &hr, 0, nullptr, 0, nullptr);
      }, "sparse eca multi-cpi transition");
      sDown.invalidate(0, survBytes);
      stDown.invalidate(0, 256ull);
      cDown.invalidate(0, st.corrBuffer().bytes);
      wDown.invalidate(0, st.weightsBuffer().bytes);
      SparseRunResult r{};
      r.survOutBytes.resize(survBytes);
      std::memcpy(r.survOutBytes.data(), sDown.mapped, survBytes);
      r.stateBytes.resize(256u);
      std::memcpy(r.stateBytes.data(), stDown.mapped, 256u);
      r.corrBytes.resize(st.corrBuffer().bytes);
      std::memcpy(r.corrBytes.data(), cDown.mapped, st.corrBuffer().bytes);
      r.weightsBytes.resize(st.weightsBuffer().bytes);
      std::memcpy(r.weightsBytes.data(), wDown.mapped, st.weightsBuffer().bytes);
      require(st.readStatsAfterFence(r.timing), "multi-cpi stats readback failed");
      r.earlySelectActive = st.earlySelectActive();
      r.earlyRetainA = st.earlyRetainA();
      r.fftSize = st.fftSize();
      r.numBlocks = st.numBlocks();
      r.chunkBlocks = st.chunkBlocks();
      return r;
    };

    const auto rBase = execOne(baseCtx, *stageBase, refDevB, survDevB, refUpB, survUpB,
                               survDownB, stateDownB, corrDownB, wtsDownB);
    const auto rEarly = execOne(earlyCtx, *stageEarly, refDevE, survDevE, refUpE, survUpE,
                                survDownE, stateDownE, corrDownE, wtsDownE);
    const std::string tag = std::string(label) + "-cpi" + std::to_string(cpi);
    require(rBase.timing.selectedK == expectedK[cpi],
            tag + ": unexpected baseline K=" + std::to_string(rBase.timing.selectedK) +
            " expected=" + std::to_string(expectedK[cpi]));
    require(rEarly.timing.selectedK == expectedK[cpi],
            tag + ": unexpected early K=" + std::to_string(rEarly.timing.selectedK) +
            " expected=" + std::to_string(expectedK[cpi]));
    verifyDeferredPredicationAndCorr(tag.c_str(), rEarly, rBase, cfg.dopplerHalfSpanBins,
                                     expectVerify, earlyCtx.pipelineStatisticsQuery);
    const std::string invStr = !expectVerify
        ? "uninstrumented"
        : (rEarly.timing.deferredInvocationsValid
               ? std::to_string(rEarly.timing.deferredComputeInvocations)
               : "unavailable");
    std::cout << "[EARLY-TRANSITION] " << tag << " K=" << rEarly.timing.selectedK
              << " early=" << (rEarly.earlySelectActive ? 1 : 0)
              << " def_pack=" << rEarly.timing.deferredPackDispatches
              << " def_scatter=" << rEarly.timing.deferredScatterDispatches
              << " invocations=" << invStr
              << " max_ratio=" << std::fixed << std::setprecision(2) << rEarly.timing.ridgeToMedianMax
              << " BITWISE EXACT\n";
  }
}

void verifyDisjointTiming(const char* label, const SparseRunResult& r, bool expectTimestamps) {
  require(r.timing.kValid, std::string(label) + ": kValid should be true");
  require(r.histCountAtSelectedK == 1u, std::string(label) + ": K histogram count mismatch");
  if (expectTimestamps) {
    require(r.timing.tsValid, std::string(label) + ": tsValid should be true");
    require(r.timing.totalNs > 0u, std::string(label) + ": totalNs should be > 0");
    const uint64_t sumNs =
        r.timing.packRefNs + r.timing.packBcNs + r.timing.fftFwdNs +
        r.timing.xspecAccNs + r.timing.corrIfftNs + r.timing.rankSelectNs +
        r.timing.gramRhsNs + r.timing.solveNs + r.timing.subtractNs;
    const uint64_t diffNs = (sumNs >= r.timing.totalNs) ? (sumNs - r.timing.totalNs) : (r.timing.totalNs - sumNs);
    require(diffNs <= 16u, std::string(label) + ": disjoint sum drifted from totalNs by " + std::to_string(diffNs) + " ns");
  }
  const double tot = double(r.timing.totalNs) * 1e-6;
  const auto pct = [tot](uint64_t ns) {
    return (tot > 0.0) ? (100.0 * double(ns) * 1e-6 / tot) : 0.0;
  };
  std::cout << std::fixed << std::setprecision(3)
            << "[SPARSE] " << label
            << " K=" << r.timing.selectedK
            << " solved=" << (r.timing.solvedOk ? 1 : 0)
            << " rollback=" << (r.timing.rollback ? 1 : 0)
            << " batch_bc=" << (r.batchBcActive ? 1 : 0)
            << " tail=" << (r.tailPlanActive ? 1 : 0)
            << " early_select=" << (r.earlySelectActive ? 1 : 0)
            << " retain_a=" << (r.earlyRetainA ? 1 : 0)
            << " verify=" << (r.timing.deferredWitnessValid ? 1 : 0)
            << " def_pack=" << r.timing.deferredPackDispatches
            << " def_scatter=" << r.timing.deferredScatterDispatches
            << " invocations=" << (!r.timing.deferredWitnessValid
                                       ? "uninstrumented"
                                       : (r.timing.deferredInvocationsValid
                                              ? std::to_string(r.timing.deferredComputeInvocations)
                                              : "unavailable"))
            << " appends=" << r.fwdPlanAppends
            << " fwd_xforms=" << r.fwdTransforms
            << " | total=" << tot << " ms"
            << " (pack_ref=" << double(r.timing.packRefNs) * 1e-6 << " [" << pct(r.timing.packRefNs) << "%]"
            << " pack_bc=" << double(r.timing.packBcNs) * 1e-6 << " [" << pct(r.timing.packBcNs) << "%]"
            << " fft_fwd=" << double(r.timing.fftFwdNs) * 1e-6 << " [" << pct(r.timing.fftFwdNs) << "%]"
            << " xspec_acc=" << double(r.timing.xspecAccNs) * 1e-6 << " [" << pct(r.timing.xspecAccNs) << "%]"
            << " corr_ifft=" << double(r.timing.corrIfftNs) * 1e-6 << " [" << pct(r.timing.corrIfftNs) << "%]"
            << " rank_sel=" << double(r.timing.rankSelectNs) * 1e-6 << " [" << pct(r.timing.rankSelectNs) << "%]"
            << " gram_rhs=" << double(r.timing.gramRhsNs) * 1e-6 << " [" << pct(r.timing.gramRhsNs) << "%]"
            << " solve=" << double(r.timing.solveNs) * 1e-6 << " [" << pct(r.timing.solveNs) << "%]"
            << " subtract=" << double(r.timing.subtractNs) * 1e-6 << " [" << pct(r.timing.subtractNs) << "%])\n";
}

void verifyBitwiseParity(const char* label, const SparseRunResult& got, const SparseRunResult& ref,
                         bool allowUlpTolerance = false) {
  require(got.stateBytes == ref.stateBytes,
          std::string(label) + ": stateBuffer bitwise mismatch vs baseline");
  auto diffStats = [](const std::vector<uint8_t>& x, const std::vector<uint8_t>& y,
                      size_t& mismatches, float& maxDiff, uint32_t& maxUlp, size_t& firstIdx) {
    mismatches = 0u; maxDiff = 0.0f; maxUlp = 0u; firstIdx = SIZE_MAX;
    const auto* a = reinterpret_cast<const float*>(x.data());
    const auto* b = reinterpret_cast<const float*>(y.data());
    const size_t n = x.size() / sizeof(float);
    for (size_t i = 0; i < n; ++i) {
      uint32_t ua = 0, ub = 0;
      std::memcpy(&ua, &a[i], 4);
      std::memcpy(&ub, &b[i], 4);
      if (ua != ub) {
        if (firstIdx == SIZE_MAX) firstIdx = i;
        ++mismatches;
        maxDiff = std::max(maxDiff, std::abs(a[i] - b[i]));
        const int32_t ia = (ua & 0x80000000u) ? -int32_t(ua & 0x7fffffffu) : int32_t(ua);
        const int32_t ib = (ub & 0x80000000u) ? -int32_t(ub & 0x7fffffffu) : int32_t(ub);
        maxUlp = std::max(maxUlp, uint32_t(std::abs(int64_t(ia) - int64_t(ib))));
      }
    }
  };
  if (got.corrBytes != ref.corrBytes) {
    size_t mm = 0, fidx = 0; float md = 0.0f; uint32_t mu = 0;
    diffStats(got.corrBytes, ref.corrBytes, mm, md, mu, fidx);
    const size_t plane = (fidx / 2u) / got.fftSize;
    const size_t bin = (fidx / 2u) % got.fftSize;
    std::cout << "[CORR-DIFF] " << label << " count=" << mm << " maxDiff=" << std::setprecision(9)
              << md << " maxUlp=" << mu << " first=(plane=" << plane << ",bin=" << bin << ")\n";
  }
  if (got.weightsBytes != ref.weightsBytes) {
    size_t mm = 0, fidx = 0; float md = 0.0f; uint32_t mu = 0;
    diffStats(got.weightsBytes, ref.weightsBytes, mm, md, mu, fidx);
    std::cout << "[WTS-DIFF] " << label << " count=" << mm << " maxDiff=" << std::setprecision(9)
              << md << " maxUlp=" << mu << " firstIdx=" << fidx << "\n";
  }
  if (got.survOutBytes != ref.survOutBytes) {
    size_t mismatches = 0u, firstIdx = 0u;
    float maxDiff = 0.0f;
    uint32_t maxUlp = 0u;
    diffStats(got.survOutBytes, ref.survOutBytes, mismatches, maxDiff, maxUlp, firstIdx);
    char msg[256];
    std::snprintf(msg, sizeof(msg), "%s: survOut mismatch count=%zu maxDiff=%.9g maxUlp=%u",
                  label, mismatches, double(maxDiff), maxUlp);
    if (!allowUlpTolerance || maxDiff > 5e-6f) {
      throw std::runtime_error(msg);
    }
    std::cout << "[PARITY-NOTE] " << msg << "\n";
  } else {
    std::cout << "[PARITY-EXACT] " << label << ": 100% BITWISE IDENTICAL ("
              << got.survOutBytes.size() << " bytes)\n";
  }
}

void testHostImportTiledParity() {
  constexpr uint32_t rows = 601u;
  constexpr uint32_t cols = 1261u;
  const uint64_t cells = uint64_t(rows) * cols;

  Map<ComplexD> model(rows, cols);
  std::mt19937 rng(4242u);
  std::uniform_real_distribution<float> uf(-10.0f, 10.0f);
  std::vector<ComplexF> mapsIn(cells);
  std::vector<double> fusedRealIn(cells);
  std::vector<ComplexD> fusedCplxIn(cells);
  for (uint64_t i = 0; i < cells; ++i) {
    mapsIn[i] = ComplexF(uf(rng), uf(rng));
    const double rv = double(uf(rng));
    fusedRealIn[i] = rv;
    fusedCplxIn[i] = ComplexD(rv, double(i & 7u));
  }
  // Edge values: exact +/-0.0 and tiny values.
  fusedRealIn[0] = -0.0;
  fusedRealIn[1] = 0.0;
  fusedRealIn[2] = 1e-35;

  // 1. Phase map widening + shift + transpose parity (full & compact).
  auto pBase = blah2::resident::importPhaseMap(model, {mapsIn.data(), mapsIn.size()}, false);
  auto pTile = blah2::resident::importPhaseMap(model, {mapsIn.data(), mapsIn.size()}, true);
  for (uint32_t r = 0; r < rows; ++r) {
    require(pBase->data[r].size() == cols && pTile->data[r].size() == cols, "phase row size mismatch");
    require(std::memcmp(pBase->data[r].data(), pTile->data[r].data(), cols * sizeof(ComplexD)) == 0,
            "importPhaseMap tiled bitwise mismatch at row " + std::to_string(r));
  }
  auto cBase = blah2::resident::importCompactPhaseMap(model, {mapsIn.data(), mapsIn.size()}, false);
  auto cTile = blah2::resident::importCompactPhaseMap(model, {mapsIn.data(), mapsIn.size()}, true);
  for (uint32_t r = 0; r < rows; ++r) {
    require(std::memcmp(cBase->data[r].data(), cTile->data[r].data(), cols * sizeof(ComplexF)) == 0,
            "importCompactPhaseMap tiled bitwise mismatch at row " + std::to_string(r));
  }

  // 2. Fused real map expansion + metrics parity (finite).
  bool mBase = false, mTile = false;
  blah2::resident::FusedImportTiming tBase{}, tTile{};
  auto frBase = blah2::resident::importFusedRealMap(model, {fusedRealIn.data(), fusedRealIn.size()}, &mBase, &tBase, false);
  auto frTile = blah2::resident::importFusedRealMap(model, {fusedRealIn.data(), fusedRealIn.size()}, &mTile, &tTile, true);
  require(mBase && mTile, "fusedReal metrics should be computed for finite input");
  require(std::memcmp(&frBase->noisePower, &frTile->noisePower, sizeof(double)) == 0 &&
          std::memcmp(&frBase->maxPower, &frTile->maxPower, sizeof(double)) == 0,
          "importFusedRealMap tiled metrics bitwise mismatch");
  for (uint32_t r = 0; r < rows; ++r) {
    require(std::memcmp(frBase->data[r].data(), frTile->data[r].data(), cols * sizeof(ComplexD)) == 0,
            "importFusedRealMap tiled data bitwise mismatch at row " + std::to_string(r));
  }

  // 3. Fused complex map parity (finite + nonfinite short-circuit).
  auto fcBase = blah2::resident::importFusedMap(model, {fusedCplxIn.data(), fusedCplxIn.size()}, &mBase, &tBase, false);
  auto fcTile = blah2::resident::importFusedMap(model, {fusedCplxIn.data(), fusedCplxIn.size()}, &mTile, &tTile, true);
  require(mBase && mTile, "fusedComplex metrics should be computed for finite input");
  require(std::memcmp(&fcBase->noisePower, &fcTile->noisePower, sizeof(double)) == 0 &&
          std::memcmp(&fcBase->maxPower, &fcTile->maxPower, sizeof(double)) == 0,
          "importFusedMap tiled metrics bitwise mismatch");
  for (uint32_t r = 0; r < rows; ++r) {
    require(std::memcmp(fcBase->data[r].data(), fcTile->data[r].data(), cols * sizeof(ComplexD)) == 0,
            "importFusedMap tiled data bitwise mismatch at row " + std::to_string(r));
  }

  // Non-finite preservation: metricsComputed must be false, data still copied bitwise.
  fusedRealIn[rows * 10u + 7u] = std::numeric_limits<double>::quiet_NaN();
  auto nfBase = blah2::resident::importFusedRealMap(model, {fusedRealIn.data(), fusedRealIn.size()}, &mBase, nullptr, false);
  auto nfTile = blah2::resident::importFusedRealMap(model, {fusedRealIn.data(), fusedRealIn.size()}, &mTile, nullptr, true);
  require(!mBase && !mTile, "non-finite fusedReal must leave metricsComputed=false");
  for (uint32_t r = 0; r < rows; ++r) {
    require(std::memcmp(nfBase->data[r].data(), nfTile->data[r].data(), cols * sizeof(ComplexD)) == 0,
            "importFusedRealMap nonfinite tiled data mismatch at row " + std::to_string(r));
  }
  std::cout << "[HOST_IMPORT] Tiled parity PASSED (601x1261, bitwise exact for phase/compact/fusedReal/fusedComplex/nonfinite)\n";
}

} // namespace

int main() {
  try {
    testHostImportTiledParity();

    auto instance = std::make_shared<blah2::Instance>();
    auto candidate = selectDevice(*instance);
    ScopedEnv envEarlyOff("VW_OPT_SPARSE_EARLY_SELECT", "0");
    ScopedEnv envVerifyOff("VW_OPT_SPARSE_EARLY_VERIFY", "0");
    blah2::Context ctx(instance, candidate);
    require(!ctx.conditionalRendering && !ctx.pipelineStatisticsQuery,
            "Default Context startup must not enable conditionalRendering or pipelineStatisticsQuery");
    const bool expectTs = (ctx.timestampValidBits > 0u);
    std::cout << "Device: " << candidate.properties.deviceName
              << " timestampValidBits=" << ctx.timestampValidBits
              << " periodNs=" << candidate.properties.limits.timestampPeriod << "\n";

    ScopedEnv envStats("VW_OPT_SPARSE_STATS", "1");

    // Case 1: Medium FFT-Gram geometry with partial tail chunk (ownsTail=true).
    {
      blah2::gpu_sparse_eca_cd::Config cfg{};
      cfg.enabled = true;
      cfg.minLag = 27;
      cfg.maxLag = 200;
      cfg.maxLags = 16;
      cfg.dopplerHalfSpanBins = 2;
      cfg.diagonalLoading = 1e-3;
      cfg.minRidgeToMedianRatio = 4.0;

      std::vector<ComplexD> refF64;
      std::vector<ComplexF> survF32;
      buildSyntheticSignal(200000u, 1337u, true, refF64, survF32);

      SparseRunResult base{};
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "0");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "0");
        base = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("med-baseline", base, expectTs);
        require(base.timing.selectedK >= 8u && base.timing.solvedOk && !base.timing.rollback,
                "med-baseline expected active clutter cancellation with K >= 8");
        require(!base.batchBcActive && !base.tailPlanActive,
                "med-baseline flags should all be off");
      }
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "1");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "0");
        auto got = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("med-batch-bc", got, expectTs);
        require(got.batchBcActive, "med-batch-bc should be active");
        require(got.fwdPlanAppends < base.fwdPlanAppends, "med-batch-bc must reduce plan appends");
        verifyBitwiseParity("med-batch-bc", got, base);
      }
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "0");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "1");
        auto got = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("med-tail", got, expectTs);
        if (base.numBlocks % base.chunkBlocks != 0u) {
          require(got.tailPlanActive, "med-tail should be active when numBlocks % chunkBlocks != 0");
          require(got.fwdTransforms < base.fwdTransforms, "med-tail must reduce forward transforms");
        }
        verifyBitwiseParity("med-tail", got, base);
      }
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "1");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "1");
        auto got = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("med-both", got, expectTs);
        require(got.batchBcActive, "med-both batchBc should be active");
        verifyBitwiseParity("med-both", got, base);
      }
      {
        // Forced fallback test: env ON, fallback forced -> must cleanly disable opts & match baseline bitwise.
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "1");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "1");
        auto got = runSparseCase(ctx, cfg, refF64, survF32, true, true, true);
        verifyDisjointTiming("med-forced-fallback", got, expectTs);
        require(!got.batchBcActive && !got.tailPlanActive,
                "forced fallback must disable batchBc and tailPlan");
        require(got.fwdPlanAppends == base.fwdPlanAppends && got.fwdTransforms == base.fwdTransforms,
                "forced fallback must restore baseline append/transform counts");
        verifyBitwiseParity("med-forced-fallback", got, base);
      }
    }

    // Case 2: Production 3.072M-sample geometry (samples=3072000, lag=27..1229, H=2 -> 13 chunks, tail=6/8).
    {
      blah2::gpu_sparse_eca_cd::Config cfg{};
      cfg.enabled = true;
      cfg.minLag = 27;
      cfg.maxLag = 1229;
      cfg.maxLags = 16;
      cfg.dopplerHalfSpanBins = 2;
      cfg.diagonalLoading = 1e-3;
      cfg.minRidgeToMedianRatio = 4.0;

      std::vector<ComplexD> refF64;
      std::vector<ComplexF> survF32;
      buildSyntheticSignal(3072000u, 2026u, true, refF64, survF32);

      SparseRunResult base{};
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "0");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "0");
        base = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("prod3M-baseline", base, expectTs);
        require(base.timing.selectedK >= 8u && base.timing.solvedOk && !base.timing.rollback,
                "prod3M-baseline expected active clutter cancellation with K >= 8");
        require(base.fftSize == 32768u && base.numBlocks == 102u && base.chunkBlocks == 8u,
                "prod3M geometry mismatch");
        require(base.fwdPlanAppends == 143u, "prod3M baseline appends expected 143 (715 per 5-lane CPI)");
        require(base.fwdTransforms == 1144u, "prod3M baseline transforms expected 1144 (5720 per 5-lane CPI)");
      }
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "1");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "0");
        auto got = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("prod3M-batch-bc", got, expectTs);
        require(got.batchBcActive, "prod3M-batch-bc should be active");
        require(got.fwdPlanAppends == 78u, "prod3M batch_bc appends expected 78 (390 per 5-lane CPI)");
        require(got.fwdTransforms == 1144u, "prod3M batch_bc transform count unchanged");
        verifyBitwiseParity("prod3M-batch-bc", got, base);
      }
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "0");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "1");
        auto got = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("prod3M-tail", got, expectTs);
        require(got.tailPlanActive && got.tailBlocks == 6u, "prod3M-tail should be active with 6/8 tail");
        require(got.fwdTransforms == 1122u, "prod3M tail transforms expected 1122 (5610 per 5-lane CPI, -110 saved)");
        verifyBitwiseParity("prod3M-tail", got, base);
      }
      {
        ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "1");
        ScopedEnv e3("VW_OPT_SPARSE_TAIL", "1");
        auto got = runSparseCase(ctx, cfg, refF64, survF32, true);
        verifyDisjointTiming("prod3M-both", got, expectTs);
        require(got.batchBcActive && got.tailPlanActive,
                "prod3M-both should have batchBc+tail active");
        require(got.fwdPlanAppends == 78u && got.fwdTransforms == 1122u,
                "prod3M-both expected 78 appends & 1122 transforms");
        verifyBitwiseParity("prod3M-both", got, base);
      }
    }

    // Case 3: K=0 scenario (no ridge above threshold -> K=0 recorded in histogram, surv bitwise untouched).
    {
      blah2::gpu_sparse_eca_cd::Config cfg{};
      cfg.enabled = true;
      cfg.minLag = 27;
      cfg.maxLag = 200;
      cfg.maxLags = 16;
      cfg.dopplerHalfSpanBins = 2;
      cfg.diagonalLoading = 1e-3;
      cfg.minRidgeToMedianRatio = 1e6;

      std::vector<ComplexD> refF64;
      std::vector<ComplexF> survF32;
      buildSyntheticSignal(200000u, 9999u, false, refF64, survF32);

      ScopedEnv e2("VW_OPT_SPARSE_BATCH_BC", "1");
      ScopedEnv e3("VW_OPT_SPARSE_TAIL", "1");
      auto res = runSparseCase(ctx, cfg, refF64, survF32, true);
      verifyDisjointTiming("k0-no-ridge", res, expectTs);
      require(res.timing.selectedK == 0u, "k0 case expected selectedK == 0");
      require(std::memcmp(res.survOutBytes.data(), survF32.data(), res.survOutBytes.size()) == 0,
              "k0 case must preserve survF32 bitwise");
    }

    // Case 4: Opt-in Sparse ECA Early Selection (VW_OPT_SPARSE_EARLY_SELECT=1)
    // Separate uninstrumented Context (early only) and verified Context (early + witness + pipeline stats).
    {
      std::unique_ptr<blah2::Context> ctxEarly;
      {
        ScopedEnv e1("VW_OPT_SPARSE_EARLY_SELECT", "1");
        ScopedEnv e2("VW_OPT_SPARSE_EARLY_VERIFY", "0");
        ctxEarly = std::make_unique<blah2::Context>(instance, candidate);
        require(!ctxEarly->pipelineStatisticsQuery,
                "Uninstrumented early Context must not enable pipelineStatisticsQuery");
      }
      std::unique_ptr<blah2::Context> ctxVerify;
      {
        ScopedEnv e1("VW_OPT_SPARSE_EARLY_SELECT", "1");
        ScopedEnv e2("VW_OPT_SPARSE_EARLY_VERIFY", "1");
        ctxVerify = std::make_unique<blah2::Context>(instance, candidate);
      }
      const bool hasCond = ctxEarly->conditionalRendering;
      std::cout << "[EARLY-CAPS] conditionalRendering=" << (hasCond ? 1 : 0)
                << " verifyPipelineStats=" << (ctxVerify->pipelineStatisticsQuery ? 1 : 0) << "\n";

      // 4a. K==0 suppression proof + K>0 active parity (med + prod3M, retainA=1 & retainA=0, batch_bc 0/1, forced fallback).
      {
        blah2::gpu_sparse_eca_cd::Config cfg{};
        cfg.enabled = true;
        cfg.minLag = 27;
        cfg.maxLag = 200;
        cfg.maxLags = 16;
        cfg.dopplerHalfSpanBins = 2;
        cfg.diagonalLoading = 1e-3;
        cfg.minRidgeToMedianRatio = 4.0;

        // K == 0 with uniform noise floor.
        std::vector<ComplexD> ref0;
        std::vector<ComplexF> surv0;
        buildControlledSignal(200000u, 4101u, {}, 0.05, ref0, surv0);
        SparseRunResult base0{};
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
          base0 = runSparseCase(ctx, cfg, ref0, surv0, true, false, false, false, true);
          require(base0.timing.selectedK == 0u, "early-k0 baseline expected K==0");
          require(base0.timing.medianEnergy > 0.0f && base0.timing.ridgeToMedianMax > 0.0f,
                  "early-k0 diagnostics should report positive medianEnergy and max ratio");
        }
        for (bool verify : {false, true}) {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", verify ? "1" : "0");
          auto& c = verify ? *ctxVerify : *ctxEarly;
          auto got = runSparseCase(c, cfg, ref0, surv0, true, false, false, false, true);
          verifyDisjointTiming(verify ? "early-k0-verify" : "early-k0-uninst", got, expectTs);
          require(got.earlySelectActive == hasCond, "early-k0 active state must match conditionalRendering");
          verifyDeferredPredicationAndCorr(verify ? "early-k0-verify" : "early-k0-uninst",
                                           got, base0, cfg.dopplerHalfSpanBins,
                                           verify, c.pipelineStatisticsQuery);
        }

        // K > 0 active parity: retainA=1, retainA=0 (replay), non-batched, and forced fallback.
        std::vector<ComplexD> ref1;
        std::vector<ComplexF> surv1;
        buildSyntheticSignal(200000u, 1337u, true, ref1, surv1);
        SparseRunResult base1{};
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
          base1 = runSparseCase(ctx, cfg, ref1, surv1, true, false, false, false, true);
          require(base1.timing.selectedK >= 8u, "early-kpos baseline expected K>=8");
        }
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          ScopedEnv e5("VW_OPT_SPARSE_EARLY_RETAIN_A", "1");
          auto got = runSparseCase(*ctxVerify, cfg, ref1, surv1, true, false, false, false, true);
          verifyDisjointTiming("early-kpos-retainA", got, expectTs);
          require(got.earlySelectActive == hasCond, "early-kpos-retainA active mismatch");
          if (hasCond) require(got.earlyRetainA, "early-kpos-retainA expected retainA=1");
          verifyDeferredPredicationAndCorr("early-kpos-retainA", got, base1, cfg.dopplerHalfSpanBins,
                                           true, ctxVerify->pipelineStatisticsQuery);
          require(got.timing.selectedLags == base1.timing.selectedLags,
                  "early-kpos-retainA selectedLags diag mismatch");
        }
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          ScopedEnv e5("VW_OPT_SPARSE_EARLY_RETAIN_A", "0");
          auto got = runSparseCase(*ctxVerify, cfg, ref1, surv1, true, false, false, false, true);
          verifyDisjointTiming("early-kpos-replayA", got, expectTs);
          require(got.earlySelectActive == hasCond, "early-kpos-replayA active mismatch");
          require(!got.earlyRetainA, "early-kpos-replayA expected retainA=0");
          verifyDeferredPredicationAndCorr("early-kpos-replayA", got, base1, cfg.dopplerHalfSpanBins,
                                           true, ctxVerify->pipelineStatisticsQuery);
        }
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "0");
          auto got = runSparseCase(*ctxEarly, cfg, ref1, surv1, true, false, false, false, true);
          verifyDisjointTiming("early-kpos-nobatch", got, expectTs);
          verifyDeferredPredicationAndCorr("early-kpos-nobatch", got, base1, cfg.dopplerHalfSpanBins,
                                           false, false);
        }
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          auto got = runSparseCase(*ctxVerify, cfg, ref1, surv1, true, false, false, true, true);
          verifyDisjointTiming("early-forced-fallback", got, expectTs);
          require(!got.earlySelectActive, "forced fallback must disable earlySelectActive");
          verifyBitwiseParity("early-forced-fallback", got, base1);
        }
      }

      // 4b. Production 3.072M-sample transform count check (510 quiet / 612 deferred retainA / 714 deferred replayA).
      {
        blah2::gpu_sparse_eca_cd::Config cfg{};
        cfg.enabled = true;
        cfg.minLag = 27;
        cfg.maxLag = 1229;
        cfg.maxLags = 16;
        cfg.dopplerHalfSpanBins = 2;
        cfg.diagonalLoading = 1e-3;
        cfg.minRidgeToMedianRatio = 4.0;
        std::vector<ComplexD> refP;
        std::vector<ComplexF> survP;
        buildSyntheticSignal(3072000u, 2026u, true, refP, survP);
        SparseRunResult baseP{};
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
          baseP = runSparseCase(ctx, cfg, refP, survP, true);
        }
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "0");
          ScopedEnv e5("VW_OPT_SPARSE_EARLY_RETAIN_A", "1");
          auto got = runSparseCase(*ctxEarly, cfg, refP, survP, true);
          verifyDisjointTiming("prod3M-early-retainA", got, expectTs);
          if (hasCond) {
            require(got.earlySelectActive && got.earlyRetainA, "prod3M early retainA should be active");
            require(got.earlyPreFwdTransforms == 510u && got.earlyDefFwdTransforms == 612u &&
                    got.fwdTransforms == 1122u && got.fwdPlanAppends == 78u,
                    "prod3M early retainA transform/append counts mismatch");
          }
          verifyBitwiseParity("prod3M-early-retainA", got, baseP);
        }
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "0");
          ScopedEnv e5("VW_OPT_SPARSE_EARLY_RETAIN_A", "0");
          auto got = runSparseCase(*ctxEarly, cfg, refP, survP, true);
          verifyDisjointTiming("prod3M-early-replayA", got, expectTs);
          if (hasCond) {
            require(got.earlySelectActive && !got.earlyRetainA, "prod3M early replayA should be active");
            require(got.earlyPreFwdTransforms == 510u && got.earlyDefFwdTransforms == 714u &&
                    got.fwdTransforms == 1224u,
                    "prod3M early replayA transform counts mismatch");
          }
          verifyBitwiseParity("prod3M-early-replayA", got, baseP);
        }
      }

      // 4c. Multi-CPI K transitions on the SAME Stage instance: 0 -> 2 -> 1 and 2 -> 0 -> 3.
      {
        blah2::gpu_sparse_eca_cd::Config cfg{};
        cfg.enabled = true;
        cfg.minLag = 27;
        cfg.maxLag = 200;
        cfg.maxLags = 16;
        cfg.dopplerHalfSpanBins = 2;
        cfg.diagonalLoading = 1e-3;
        cfg.minRidgeToMedianRatio = 4.0;
        const std::vector<std::vector<SyntheticRidge>> seq021 = {
          {},
          {{41, 1, ComplexD(0.95, -0.30)}, {113, -2, ComplexD(-0.85, 0.40)}},
          {{77, 2, ComplexD(1.05, 0.25)}},
        };
        runMultiCpiTransitionSequence(ctx, *ctxVerify, "seq-0-2-1", cfg, 200000u, seq021, {0u, 2u, 1u}, true);
        const std::vector<std::vector<SyntheticRidge>> seq203 = {
          {{33, -1, ComplexD(0.90, 0.20)}, {129, 2, ComplexD(-0.80, -0.35)}},
          {},
          {{55, 1, ComplexD(0.92, -0.22)}, {99, -2, ComplexD(0.84, 0.31)}, {161, 2, ComplexD(-0.78, 0.29)}},
        };
        runMultiCpiTransitionSequence(ctx, *ctxVerify, "seq-2-0-3", cfg, 200000u, seq203, {2u, 0u, 3u}, true);
      }

      // 4d. Signed lags, lag 0, ties, rollback, explicit lags, both tails, and H=1..4.
      {
        // Signed lags + lag 0 + both tails (ownsTail=true and false).
        blah2::gpu_sparse_eca_cd::Config cfg{};
        cfg.enabled = true;
        cfg.minLag = -80;
        cfg.maxLag = 120;
        cfg.maxLags = 8;
        cfg.dopplerHalfSpanBins = 2;
        cfg.diagonalLoading = 1e-3;
        cfg.minRidgeToMedianRatio = 4.0;
        std::vector<ComplexD> refS;
        std::vector<ComplexF> survS;
        buildControlledSignal(200000u, 5201u,
            {{-53, -1, ComplexD(0.95, 0.20)}, {0, 2, ComplexD(-0.90, 0.35)}, {77, 1, ComplexD(0.85, -0.40)}},
            0.05, refS, survS);
        for (bool ownsTail : {true, false}) {
          SparseRunResult b{}, g{};
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
            b = runSparseCase(ctx, cfg, refS, survS, ownsTail, false, false, false, true);
          }
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
            ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
            g = runSparseCase(*ctxVerify, cfg, refS, survS, ownsTail, false, false, false, true);
          }
          require(b.timing.selectedK == 3u && g.timing.selectedK == 3u, "signed+zero lag expected K=3");
          verifyDeferredPredicationAndCorr(ownsTail ? "signed-tail1" : "signed-tail0",
                                           g, b, cfg.dopplerHalfSpanBins,
                                           true, ctxVerify->pipelineStatisticsQuery);
        }

        // Direct GPU selector tie-break (-45 vs +45, +30 vs -40) and exact threshold-equality test.
        testDirectSelectorTieAndThreshold(ctx);

        // NaN-before-FFT no-op parity test (NaN poisons correlation -> K==0, surv bitwise preserved).
        {
          std::vector<ComplexD> refN = refS;
          std::vector<ComplexF> survN = survS;
          survN[12345u] = ComplexF(std::numeric_limits<float>::quiet_NaN(), 0.0f);
          SparseRunResult b{}, g{};
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
            b = runSparseCase(ctx, cfg, refN, survN, true);
          }
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
            ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
            g = runSparseCase(*ctxVerify, cfg, refN, survN, true);
          }
          require(b.stateBytes == g.stateBytes && b.survOutBytes == g.survOutBytes,
                  "early-nan-noop bitwise mismatch vs baseline");
          require(std::memcmp(g.survOutBytes.data(), survN.data(), g.survOutBytes.size()) == 0,
                  "early-nan-noop must preserve survN bitwise");
          std::cout << "[PARITY-EXACT] early-nan-noop: K=" << g.timing.selectedK
                    << " rollback=" << (g.timing.rollback ? 1 : 0) << " BITWISE IDENTICAL\n";
        }

        // Real rollback test: finite 1e20f impulse in a zero-reference block leaves correlation/selection/solve
        // clean (K>0, solvedOk==1) while overflowing the residual energy guard (rollback==1, surv bitwise preserved).
        {
          std::mt19937 rngRb(6123u);
          std::normal_distribution<double> ndRb(0.0, 0.7071067811865475);
          std::vector<ComplexD> refRb(200000u, ComplexD(0.0, 0.0));
          std::vector<ComplexF> survRb(200000u, ComplexF(0.0f, 0.0f));
          for (uint32_t i = 100000u; i < 150000u; ++i) {
            refRb[i] = ComplexD(ndRb(rngRb), ndRb(rngRb));
          }
          const double twoPiOverN = 6.28318530717958647692 / 200000.0;
          const std::array<SyntheticRidge, 2> rbRidges{{
              {-53, -1, ComplexD(0.95, 0.20)},
              {77, 1, ComplexD(0.85, -0.40)},
          }};
          for (uint32_t i = 100000u; i < 150000u; ++i) {
            ComplexD acc(0.05 * ndRb(rngRb), 0.05 * ndRb(rngRb));
            for (const auto& r : rbRidges) {
              const int64_t rIdx = int64_t(i) - int64_t(r.lag);
              if (rIdx >= 0 && rIdx < 200000) {
                const double ang = twoPiOverN * double(r.dopplerBin) * double(i);
                acc += r.amp * ComplexD(std::cos(ang), std::sin(ang)) * refRb[size_t(rIdx)];
              }
            }
            survRb[i] = ComplexF(float(acc.real()), float(acc.imag()));
          }
          // Finite huge impulse in an isolated block where refRb == 0 -> overflows residual guard only!
          survRb[12345u] = ComplexF(1e20f, 0.0f);
          SparseRunResult b{}, g{};
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
            b = runSparseCase(ctx, cfg, refRb, survRb, true, false, false, false, true);
          }
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
            ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
            g = runSparseCase(*ctxVerify, cfg, refRb, survRb, true, false, false, false, true);
          }
          require(b.timing.selectedK > 0u && b.timing.solvedOk && b.timing.rollback,
                  "real rollback baseline must have K>0, solvedOk==1, rollback==1 (got K=" +
                  std::to_string(b.timing.selectedK) + " solved=" + std::to_string(b.timing.solvedOk) +
                  " rollback=" + std::to_string(b.timing.rollback) + ")");
          require(g.timing.selectedK == b.timing.selectedK && g.timing.solvedOk && g.timing.rollback,
                  "real rollback early must match K>0, solvedOk==1, rollback==1");
          verifyDeferredPredicationAndCorr("early-real-rollback", g, b, cfg.dopplerHalfSpanBins,
                                           true, ctxVerify->pipelineStatisticsQuery);
          require(std::memcmp(g.survOutBytes.data(), survRb.data(), g.survOutBytes.size()) == 0,
                  "early-real-rollback must preserve survRb bitwise");
          std::cout << "[PARITY-EXACT] early-real-rollback: K=" << g.timing.selectedK
                    << " solved=" << (g.timing.solvedOk ? 1 : 0)
                    << " rollback=" << (g.timing.rollback ? 1 : 0) << " BITWISE IDENTICAL\n";
        }

        // Explicit nonempty lag list must bypass early selection and match baseline bitwise.
        {
          blah2::gpu_sparse_eca_cd::Config expCfg = cfg;
          expCfg.explicitLags = {-53, 0, 77};
          SparseRunResult b{}, g{};
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
            b = runSparseCase(ctx, expCfg, refS, survS, true);
          }
          {
            ScopedEnv e0("VW_OPT_ROTATE", "0");
            ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
            ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
            ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
            ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
            g = runSparseCase(*ctxVerify, expCfg, refS, survS, true);
          }
          require(!g.earlySelectActive, "explicitLags must disable earlySelectActive");
          verifyBitwiseParity("early-explicit-lags", g, b);
        }

        // H = 1, 2, 3, 4 parity for both K==0 and K>0.
        for (uint32_t H = 1u; H <= 4u; ++H) {
          blah2::gpu_sparse_eca_cd::Config hCfg{};
          hCfg.enabled = true;
          hCfg.minLag = 20;
          hCfg.maxLag = 140;
          hCfg.maxLags = 8;
          hCfg.dopplerHalfSpanBins = H;
          hCfg.diagonalLoading = 1e-3;
          // H=1 sums 2 complex bins (4 DoF), so pure noise max/median can exceed 4.0;
          // use 8.0 for H=1 (still >1000x below injected ridges) and production 4.0 for H>=2.
          hCfg.minRidgeToMedianRatio = (H == 1u) ? 8.0 : 4.0;
          for (bool active : {false, true}) {
            std::vector<ComplexD> refH;
            std::vector<ComplexF> survH;
            std::vector<SyntheticRidge> ridgesH;
            if (active) {
              ridgesH.push_back({43, int(H), ComplexD(0.95, -0.25)});
              ridgesH.push_back({97, -int(H), ComplexD(-0.85, 0.35)});
            }
            buildControlledSignal(200000u, 8100u + H * 10u + (active ? 1u : 0u), ridgesH, 0.05, refH, survH);
            SparseRunResult b{}, g{};
            {
              ScopedEnv e0("VW_OPT_ROTATE", "0");
              ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
              ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
              ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
              b = runSparseCase(ctx, hCfg, refH, survH, true, false, false, false, true);
            }
            {
              ScopedEnv e0("VW_OPT_ROTATE", "0");
              ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
              ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
              ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
              ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
              g = runSparseCase(*ctxVerify, hCfg, refH, survH, true, false, false, false, true);
            }
            const std::string tag = "early-H" + std::to_string(H) + (active ? "-kpos" : "-k0");
            require((b.timing.selectedK > 0u) == active, tag + ": unexpected K activity");
            verifyDeferredPredicationAndCorr(tag.c_str(), g, b, H, true, ctxVerify->pipelineStatisticsQuery);
          }
        }
        std::cout << "[EARLY-ALL] H=1..4, signed+zero lags, both tails, ties, rollback, explicitLags PASSED!\n";
      }

      // Case 5: Stripped dev toggle inertness, transactional partial-init rollback,
      // optional query-pool failure fallback, and quarantine-aware RAII ownership.
      {
        blah2::gpu_sparse_eca_cd::Config cfg{};
        cfg.enabled = true;
        cfg.minLag = 27;
        cfg.maxLag = 200;
        cfg.maxLags = 16;
        cfg.dopplerHalfSpanBins = 2;
        cfg.diagonalLoading = 1e-3;
        cfg.minRidgeToMedianRatio = 4.0;

        std::vector<ComplexD> refF;
        std::vector<ComplexF> survF;
        buildSyntheticSignal(200000u, 31415u, true, refF, survF);

        SparseRunResult baseF{};
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "0");
          baseF = runSparseCase(ctx, cfg, refF, survF, true, false, false, false, true);
          require(baseF.timing.selectedK >= 8u && baseF.timing.solvedOk && !baseF.timing.rollback,
                  "fault-base expected active cancellation with K >= 8");
        }

        // 5a. Stripped non-parity dev toggles must have zero effect in the shipping binary.
        {
          ScopedEnv d0("VW_OPT_ROTATE", "1");
          ScopedEnv d1("VW_OPT_SHORT_FFT", "1");
          ScopedEnv d2("VW_OPT_MOMENTS", "2");
          ScopedEnv d3("VW_OPT_RESIDUAL", "linear");
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "0");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "0");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "0");
          auto got = runSparseCase(ctx, cfg, refF, survF, true, false, false, false, true);
          require(got.fftSize == baseF.fftSize && got.numBlocks == baseF.numBlocks &&
                  got.fwdPlanAppends == baseF.fwdPlanAppends && got.fwdTransforms == baseF.fwdTransforms,
                  "stripped dev toggles altered Sparse ECA-CD FFT schedule");
          verifyBitwiseParity("stripped-dev-toggles-inert", got, baseF);
        }

        // 5b. Late specialized shader failure during optional early-select init -> exact baseline fallback.
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          ScopedEnv e5("VW_OPT_SPARSE_EARLY_RETAIN_A", "1");
          blah2::gpu_sparse_eca_cd::Stage::FaultInjection fi{};
          fi.failEarlySelectShader = true;
          auto got = runSparseCase(*ctxVerify, cfg, refF, survF, true, false, false, false, true, fi);
          require(!got.earlySelectActive && !got.earlyRetainA,
                  "late early-select shader failure must roll back earlySelectActive and earlyRetainA");
          require(got.batchBcActive, "late early-select shader failure must preserve working batchBc schedule");
          verifyDisjointTiming("fault-early-shader-fallback", got, expectTs);
          verifyBitwiseParity("fault-early-shader-fallback", got, baseF);
        }

        // 5c. Late retained-A descriptor binding failure during optional early-select init -> exact baseline fallback.
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          ScopedEnv e5("VW_OPT_SPARSE_EARLY_RETAIN_A", "1");
          blah2::gpu_sparse_eca_cd::Stage::FaultInjection fi{};
          fi.failEarlySelectRetainABind = true;
          auto got = runSparseCase(*ctxVerify, cfg, refF, survF, true, false, false, false, true, fi);
          require(!got.earlySelectActive && !got.earlyRetainA,
                  "late retained-A descriptor failure must roll back earlySelectActive and earlyRetainA");
          verifyDisjointTiming("fault-early-retainA-bind-fallback", got, expectTs);
          verifyBitwiseParity("fault-early-retainA-bind-fallback", got, baseF);
        }

        // 5d. Optional query pool acquisition failures (timestamp, pipelineStats, both) -> clean fallback, bitwise exact.
        for (int mask = 1; mask <= 3; ++mask) {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          blah2::gpu_sparse_eca_cd::Stage::FaultInjection fi{};
          fi.failTimestampQueryPool = ((mask & 1) != 0);
          fi.failPipelineStatsQueryPool = ((mask & 2) != 0);
          auto got = runSparseCase(*ctxVerify, cfg, refF, survF, true, false, false, false, true, fi);
          if (fi.failTimestampQueryPool) {
            require(!got.hasTimestampQueryPool && !got.timing.tsValid,
                    "timestamp query pool failure must disable timestamp query cleanly");
          }
          if (fi.failPipelineStatsQueryPool) {
            require(!got.hasPipelineStatsQueryPool && !got.timing.deferredInvocationsValid,
                    "pipeline stats query pool failure must disable pipeline stats query cleanly");
          }
          require(got.timing.kValid && got.timing.selectedK == baseF.timing.selectedK,
                  "optional query pool failure must preserve production stats & selection");
          const std::string tag = "fault-query-pool-mask" + std::to_string(mask);
          verifyBitwiseParity(tag.c_str(), got, baseF);
        }

        // 5e. Late mandatory constructor failure AFTER query pool acquisition -> RAII unwind with zero leaks.
        {
          ScopedEnv e1("VW_OPT_SPARSE_BATCH_BC", "1");
          ScopedEnv e2("VW_OPT_SPARSE_TAIL", "1");
          ScopedEnv e3("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e4("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          blah2::gpu_sparse_eca_cd::Stage::FaultInjection fi{};
          fi.failPostQueryPoolInit = true;
          bool threw = false;
          try {
            (void)runSparseCase(*ctxVerify, cfg, refF, survF, true, false, false, false, false, fi);
          } catch (const std::runtime_error&) {
            threw = true;
          }
          require(threw, "failPostQueryPoolInit must throw from Stage constructor");
          require(ctxVerify->quarantine.queryPools.empty(),
                  "normal-path RAII unwind must destroy query pools immediately rather than leak/park");
        }

        // 5f. Submit / fence-timeout failure with optional instrumentation enabled -> quarantine-aware retirement.
        {
          ScopedEnv e1("VW_OPT_SPARSE_EARLY_SELECT", "1");
          ScopedEnv e2("VW_OPT_SPARSE_EARLY_VERIFY", "1");
          ScopedEnv e3("VW_OPT_SPARSE_STATS", "1");
          const size_t zombiesBefore = blah2::blah2_vk_quarantine::ZombieContextQueue<blah2::Instance>::global().size();
          {
            blah2::Context ctxTimeout(instance, candidate);
            constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            const uint32_t samples = uint32_t(refF.size());
            blah2::Buffer refDev(ctxTimeout, uint64_t(samples) * 16ull, dev);
            blah2::Buffer survDev(ctxTimeout, uint64_t(samples) * 16ull, dev);
            auto stage = std::make_unique<blah2::gpu_sparse_eca_cd::Stage>(
                ctxTimeout, cfg, samples, refDev, survDev, 0u, true);
            const size_t expectedPools =
                (stage->hasTimestampQueryPool() ? 1u : 0u) +
                (stage->hasPipelineStatsQueryPool() ? 1u : 0u);
            if (ctxTimeout.timestampValidBits > 0u) {
              require(stage->hasTimestampQueryPool(), "timeout test expected active timestamp query pool");
            }
            // Simulate a fence timeout using a real signaled fence so Context teardown drains deterministically.
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            VkFence timedOutFence = VK_NULL_HANDLE;
            blah2::check(vkCreateFence(ctxTimeout.device, &fci, nullptr, &timedOutFence),
                         "create signaled fence for quarantine test");
            ctxTimeout.quarantine.markTimedOut(timedOutFence);
            require(ctxTimeout.quarantine.isTimedOut(), "context quarantine must report timedOut");

            // Submitting against a timed-out context must fail closed without destroying in-flight resources.
            bool submitRejected = false;
            try {
              submitOneTime(ctxTimeout, [&](VkCommandBuffer cb) {
                stage->append(cb, true);
              }, "sparse eca timed-out submit");
            } catch (const blah2::blah2_vk_quarantine::GpuFenceTimeoutError&) {
              submitRejected = true;
            }
            require(submitRejected, "submit on timed-out context must throw GpuFenceTimeoutError");

            // Destroying Stage while timed out must park every active query pool into quarantine (zero premature destroy).
            stage.reset();
            require(ctxTimeout.quarantine.queryPools.size() == expectedPools,
                    "timed-out Stage destruction must retire exact active query pools into quarantine (got=" +
                    std::to_string(ctxTimeout.quarantine.queryPools.size()) + " expected=" +
                    std::to_string(expectedPools) + ")");
          }
          require(blah2::blah2_vk_quarantine::ZombieContextQueue<blah2::Instance>::global().size() == zombiesBefore,
                  "signaled fence quarantine drain must destroy parked query pools and leave zero zombies");
        }
        std::cout << "[FAULT-SAFETY] Stripped dev toggles inert, late shader/descriptor rollback, query-pool fallback, RAII unwind & quarantine retirement PASSED!\n";
      }
    }

    std::cout << "ALL SPARSE ECA-CD OPT PARITY & DISJOINT TIMING TESTS PASSED!\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAILED: " << e.what() << "\n";
    return 1;
  }
}
