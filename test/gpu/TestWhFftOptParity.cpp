// Focused Vulkan GPU parity test for Wiener-Hopf direct in-place cache_
// reference plan (VW_OPT_WH_DIRECT_CACHE) and exact-tail VkFFT plans.
// Verifies bitwise spectral/suffix/status/correlation/weight/estimate parity
// across multiple geometries, twiddle policies, poisoned scratch, repeated
// frames, multi-surveillance with inactive slots, and nonfinite rejection.
#include "../../core/VulkanBackend.private.cpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using ComplexF = std::complex<float>;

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

struct FrameOutputs {
  std::vector<uint8_t> cacheBytes;
  std::vector<uint8_t> suffixBytes;
  std::vector<uint8_t> corrBytes;
  std::vector<uint8_t> roundedBytes;
  std::vector<uint8_t> estimateBytes;
  std::vector<uint8_t> baselineBytes;
  std::array<uint32_t, blah2::gpu_native::statusWords> refStatus{};
  std::array<uint32_t, blah2::gpu_native::statusWords> batchStatus{};
};

struct CapturedOutputs {
  std::vector<FrameOutputs> frames;
  bool directCacheActive = false;
  uint32_t tailWorkBatches = 0u;
};

struct GeometryCase {
  const char* label;
  uint32_t samples;
  uint32_t bins;
  uint32_t channels;
  uint32_t activeChannels;
  uint32_t expectedRem;
};

void fillSignals(uint32_t samples, uint32_t channels, uint32_t seed,
                 std::vector<ComplexF>& ref, std::vector<ComplexF>& surv) {
  std::mt19937 rng(seed);
  std::normal_distribution<float> nd(0.0f, 0.25f);
  ref.resize(samples);
  for (uint32_t i = 0; i < samples; ++i) {
    const float ph1 = 0.071f * float(i);
    const float ph2 = -0.193f * float(i);
    ref[i] = ComplexF(0.6f * std::cos(ph1) + 0.25f * std::cos(ph2) + nd(rng),
                      0.6f * std::sin(ph1) + 0.25f * std::sin(ph2) + nd(rng));
  }
  // Asymmetric edge samples to stress block-0 circular wrap and suffix copy.
  ref.front() = ComplexF(1.75f, -0.875f);
  ref.back() = ComplexF(-1.125f, 1.375f);

  surv.assign(size_t(samples) * channels, ComplexF(0.0f, 0.0f));
  for (uint32_t ch = 0; ch < channels; ++ch) {
    const ComplexF g0(1.8f + 0.25f * float(ch), -0.35f * float(ch));
    const ComplexF g1(-0.4f, 0.22f + 0.05f * float(ch));
    const uint32_t lag1 = std::min(samples - 1u, 3u + ch);
    for (uint32_t i = 0; i < samples; ++i) {
      const ComplexF x0 = ref[i];
      const ComplexF x1 = ref[(i + samples - lag1) % samples];
      const ComplexF resid(1e-3f * nd(rng), 1e-3f * nd(rng));
      surv[size_t(ch) * samples + i] = g0 * x0 + g1 * x1 + resid;
    }
  }
}

CapturedOutputs runSinglePipeline(blah2::Context& ctx,
                                  const GeometryCase& g,
                                  bool twiddleLut,
                                  const std::vector<ComplexF>& refHost,
                                  const std::vector<ComplexF>& survHost,
                                  const std::vector<ComplexF>& refHost2,
                                  const std::vector<ComplexF>& survHost2,
                                  bool forceFallbackDirectCache = false,
                                  bool forceFallbackTailFft = false) {
  constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto pref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

  const uint64_t refBytes = uint64_t(g.samples) * 8ull;
  const uint64_t survBytes = uint64_t(g.samples) * g.channels * 8ull;
  const uint64_t corrBytes = uint64_t(g.bins) * (1u + g.channels) * 8ull;
  const uint64_t roundedBytes = uint64_t(g.bins) * g.channels * 8ull;

  blah2::Buffer refBuf(ctx, refBytes, dev);
  blah2::Buffer survBuf(ctx, survBytes, dev);
  blah2::Buffer estBuf(ctx, survBytes, dev);
  blah2::Buffer corrBuf(ctx, corrBytes, dev);
  blah2::Buffer roundedBuf(ctx, roundedBytes, dev);

  blah2::gpu_native::Refinement refiner(
      ctx, g.samples, g.bins, g.channels,
      refBuf, corrBuf, estBuf, survBuf, roundedBuf,
      false /*deviceStatus*/, twiddleLut,
      forceFallbackDirectCache, forceFallbackTailFft);

  const uint64_t validCacheBytes = uint64_t(refiner.blocks()) * refiner.fft() * 8ull;
  const uint64_t suffixBytes = refiner.suffixBuffer().bytes;

  blah2::Buffer uploadRef(ctx, refBytes, host, pref);
  blah2::Buffer uploadSurv(ctx, survBytes, host, pref);
  blah2::Buffer readCache(ctx, validCacheBytes, host, pref);
  blah2::Buffer readSuffix(ctx, suffixBytes, host, pref);
  blah2::Buffer readCorr(ctx, corrBytes, host, pref);
  blah2::Buffer readRounded(ctx, roundedBytes, host, pref);
  blah2::Buffer readEst(ctx, survBytes, host, pref);
  blah2::Buffer readBase(ctx, survBytes, host, pref);

  CapturedOutputs out{};
  out.directCacheActive = refiner.directCacheEnabled();
  out.tailWorkBatches = refiner.tailWorkBatches();
  out.frames.resize(2u);

  // Run 2 distinct frames with poisoned cache_ and work_ before every frame,
  // reading back and capturing EVERY frame (never skipping earlier frames).
  for (int frame = 0; frame < 2; ++frame) {
    auto& fout = out.frames[static_cast<std::size_t>(frame)];
    const auto& rSrc = (frame == 0) ? refHost : refHost2;
    const auto& sSrc = (frame == 0) ? survHost : survHost2;
    std::memcpy(uploadRef.mapped, rSrc.data(), refBytes);
    uploadRef.flush(0, refBytes);
    std::memcpy(uploadSurv.mapped, sSrc.data(), survBytes);
    uploadSurv.flush(0, survBytes);

    refiner.resetStatus(0u);
    submitOneTime(ctx, [&](VkCommandBuffer cb) {
      // Poison cache_, work_, and suffix_ with quiet-NaN bit pattern before every frame!
      const uint32_t poison = (frame == 0) ? 0x7fc12345u : 0x7fc54321u;
      vkCmdFillBuffer(cb, refiner.borrowedReference().handle, 0, refiner.borrowedReference().bytes, poison);
      vkCmdFillBuffer(cb, refiner.borrowedWork().handle, 0, refiner.borrowedWork().bytes, poison);
      vkCmdFillBuffer(cb, refiner.suffixBuffer().handle, 0, refiner.suffixBuffer().bytes, poison);
      VkBufferCopy cpRef{0, 0, refBytes};
      vkCmdCopyBuffer(cb, uploadRef.handle, refBuf.handle, 1, &cpRef);
      VkBufferCopy cpSurv{0, 0, survBytes};
      vkCmdCopyBuffer(cb, uploadSurv.handle, survBuf.handle, 1, &cpSurv);
      blah2::barrier(cb);

      refiner.appendAutoCorrelation(cb);
      refiner.appendReference(cb);
      refiner.appendReferenceCirc(cb);
      refiner.appendFactor(cb);
      blah2::barrier(cb);

      // Snapshot valid cache_ and suffix_ immediately after reference preparation.
      VkBufferCopy cpCache{0, 0, validCacheBytes};
      vkCmdCopyBuffer(cb, refiner.borrowedReference().handle, readCache.handle, 1, &cpCache);
      VkBufferCopy cpSuf{0, 0, suffixBytes};
      vkCmdCopyBuffer(cb, refiner.suffixBuffer().handle, readSuffix.handle, 1, &cpSuf);
      VkMemoryBarrier hr{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      hr.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
      hr.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &hr, 0, nullptr, 0, nullptr);
    }, "wh parity reference");

    fout.refStatus = refiner.readStatus();
    require(fout.refStatus[blah2::gpu_native::referenceBlocks] == refiner.blocks(),
            std::string(g.label) + ": referenceBlocks coverage mismatch");
    require(fout.refStatus[blah2::gpu_native::factorizations] == 1u,
            std::string(g.label) + ": factorization count mismatch");

    // Now run full solve + baseline + residual + second correlation + merge!
    refiner.resetStatus(g.activeChannels);
    submitOneTime(ctx, [&](VkCommandBuffer cb) {
      // Poison work_ before correlations too so no stale data leaks into tail.
      vkCmdFillBuffer(cb, refiner.borrowedWork().handle, 0, refiner.borrowedWork().bytes, 0x7fc99999u);
      blah2::barrier(cb);
      refiner.appendCrossCorrelations(cb);
      refiner.appendSolve(cb, true);
      refiner.appendBaseline(cb);
      refiner.appendResidual(cb);
      refiner.appendCrossCorrelations(cb);
      refiner.appendSolve(cb, false);
      refiner.appendCorrectionAndMerge(cb, false);
      blah2::barrier(cb);

      VkBufferCopy cpCorr{0, 0, corrBytes};
      vkCmdCopyBuffer(cb, corrBuf.handle, readCorr.handle, 1, &cpCorr);
      VkBufferCopy cpRnd{0, 0, roundedBytes};
      vkCmdCopyBuffer(cb, roundedBuf.handle, readRounded.handle, 1, &cpRnd);
      VkBufferCopy cpEst{0, 0, survBytes};
      vkCmdCopyBuffer(cb, estBuf.handle, readEst.handle, 1, &cpEst);
      VkBufferCopy cpBase{0, 0, survBytes};
      vkCmdCopyBuffer(cb, refiner.baselineBuffer().handle, readBase.handle, 1, &cpBase);
      VkMemoryBarrier hr{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      hr.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
      hr.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &hr, 0, nullptr, 0, nullptr);
    }, "wh parity batch");

    fout.batchStatus = refiner.readStatus();
    require(fout.batchStatus[blah2::gpu_native::baselineBlocks] == g.activeChannels * refiner.blocks(),
            std::string(g.label) + ": baselineBlocks mismatch");

    readCache.invalidate(0, validCacheBytes);
    readSuffix.invalidate(0, suffixBytes);
    readCorr.invalidate(0, corrBytes);
    readRounded.invalidate(0, roundedBytes);
    readEst.invalidate(0, survBytes);
    readBase.invalidate(0, survBytes);

    fout.cacheBytes.resize(validCacheBytes);
    std::memcpy(fout.cacheBytes.data(), readCache.mapped, validCacheBytes);
    fout.suffixBytes.resize(suffixBytes);
    std::memcpy(fout.suffixBytes.data(), readSuffix.mapped, suffixBytes);
    fout.corrBytes.resize(corrBytes);
    std::memcpy(fout.corrBytes.data(), readCorr.mapped, corrBytes);
    fout.roundedBytes.resize(roundedBytes);
    std::memcpy(fout.roundedBytes.data(), readRounded.mapped, roundedBytes);
    fout.estimateBytes.resize(survBytes);
    std::memcpy(fout.estimateBytes.data(), readEst.mapped, survBytes);
    fout.baselineBytes.resize(survBytes);
    std::memcpy(fout.baselineBytes.data(), readBase.mapped, survBytes);
  }

  return out;
}

void verifyBitwiseEqual(const std::string& tag, const CapturedOutputs& a, const CapturedOutputs& b) {
  require(a.frames.size() == b.frames.size() && !a.frames.empty(), tag + ": frame count mismatch");
  for (std::size_t f = 0; f < a.frames.size(); ++f) {
    const std::string ft = tag + "_frame" + std::to_string(f);
    const auto& fa = a.frames[f];
    const auto& fb = b.frames[f];
    require(fa.refStatus == fb.refStatus, ft + ": refStatus mismatch");
    require(fa.batchStatus == fb.batchStatus, ft + ": batchStatus mismatch");
    require(fa.suffixBytes == fb.suffixBytes, ft + ": suffix_ bitwise mismatch");
    require(fa.cacheBytes == fb.cacheBytes, ft + ": cache_ spectra bitwise mismatch");
    require(fa.corrBytes == fb.corrBytes, ft + ": correlations_ bitwise mismatch");
    require(fa.roundedBytes == fb.roundedBytes, ft + ": rounded weights bitwise mismatch");
    require(fa.baselineBytes == fb.baselineBytes, ft + ": baseline bitwise mismatch");
    require(fa.estimateBytes == fb.estimateBytes, ft + ": estimate bitwise mismatch");
  }
}

void verifyNonFiniteRejection(blah2::Context& ctx) {
  constexpr uint32_t samples = 32768u, bins = 65u, channels = 1u;
  std::vector<ComplexF> ref, surv;
  fillSignals(samples, channels, 9101u, ref, surv);
  for (uint32_t badPos : {0u, samples / 2u, samples - 1u}) {
    auto badRef = ref;
    badRef[badPos] = ComplexF(std::numeric_limits<float>::quiet_NaN(), 0.0f);
    std::string baselineErr, directErr;
    for (int mode = 0; mode < 2; ++mode) {
      ScopedEnv env("VW_OPT_WH_DIRECT_CACHE", mode ? "1" : "0");
      constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
      constexpr auto pref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
      blah2::Buffer refBuf(ctx, uint64_t(samples) * 8u, dev);
      blah2::Buffer survBuf(ctx, uint64_t(samples) * 8u, dev);
      blah2::Buffer estBuf(ctx, uint64_t(samples) * 8u, dev);
      blah2::Buffer corrBuf(ctx, uint64_t(bins) * 16u, dev);
      blah2::Buffer roundedBuf(ctx, uint64_t(bins) * 8u, dev);
      blah2::gpu_native::Refinement refiner(
          ctx, samples, bins, channels, refBuf, corrBuf, estBuf, survBuf, roundedBuf, false, false);
      require(refiner.directCacheEnabled() == (mode == 1), "directCacheEnabled state mismatch in NaN test");
      blah2::Buffer upRef(ctx, uint64_t(samples) * 8u, host, pref);
      std::memcpy(upRef.mapped, badRef.data(), upRef.bytes);
      upRef.flush(0, upRef.bytes);
      refiner.resetStatus(0u);
      submitOneTime(ctx, [&](VkCommandBuffer cb) {
        VkBufferCopy cp{0, 0, upRef.bytes};
        vkCmdCopyBuffer(cb, upRef.handle, refBuf.handle, 1, &cp);
        blah2::barrier(cb);
        refiner.appendAutoCorrelation(cb);
        refiner.appendReference(cb);
        refiner.appendFactor(cb);
      }, "wh nan test");
      bool caught = false;
      try {
        (void)refiner.readStatus();
      } catch (const blah2::ClutterRejected& e) {
        caught = true;
        (mode ? directErr : baselineErr) = e.what();
      }
      require(caught, "Non-finite reference was not rejected");
    }
    require(!baselineErr.empty() && !directErr.empty(), "Missing rejection reason");
  }
  std::cout << "PASS nonfinite reference rejection (first/mid/last sample)\n";
}

}  // namespace

int main() {
  try {
    auto instance = std::make_shared<blah2::Instance>();
    const auto candidate = selectDevice(*instance);
    blah2::Context ctx(instance, candidate);
    std::cout << "WH FFT opt parity device: " << candidate.info.name << '\n';

    // Select geometries exercising FFT=1024 (tile=512), FFT=2048 (tile=256), FFT=4096 (tile=256),
    // tail sizes rem = 0, 1, 60, 255, < tileBlocks, multi-surveillance + inactive channel slots,
    // plus nominal 3,072,000 / B=1261 (blocks=1084, rem=60).
    const std::vector<GeometryCase> cases = {
        {"fft1024_lt_tile_rem17", 17u * 960u, 65u, 2u, 1u, 17u},
        {"fft1024_rem0", 512u * 960u, 65u, 1u, 1u, 0u},
        {"fft2048_rem1", 257u * 1449u, 600u, 2u, 2u, 1u},
        {"fft4096_lt_tile_rem60_multisurv", 60u * 2836u, 1261u, 3u, 2u, 60u},
        {"fft4096_rem255", 511u * 2836u, 1261u, 1u, 1u, 255u},
        {"fft4096_nominal_3072000_rem60", 3072000u, 1261u, 1u, 1u, 60u},
    };

    for (const auto& g : cases) {
      const uint32_t f = blah2::gpu_native::selectFft(g.bins);
      const uint32_t tb = blah2::gpu_native::selectTileBlocks(f);
      const uint32_t hop = f - g.bins + 1u;
      const uint32_t blocks = (g.samples + hop - 1u) / hop;
      require(blocks % tb == g.expectedRem,
              std::string(g.label) + ": geometry rem mismatch (got " + std::to_string(blocks % tb) + ")");

      std::vector<ComplexF> ref1, surv1, ref2, surv2;
      fillSignals(g.samples, g.channels, 7301u + g.bins, ref1, surv1);
      fillSignals(g.samples, g.channels, 9901u + g.bins, ref2, surv2);

      for (bool lut : {false, true}) {
        CapturedOutputs base;
        {
          ScopedEnv e1("VW_OPT_WH_DIRECT_CACHE", "0");
          ScopedEnv e2("VW_OPT_WH_TAIL_FFT", "0");
          base = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2);
          require(!base.directCacheActive, std::string(g.label) + ": direct cache active when disabled");
          require(base.tailWorkBatches == 0u, std::string(g.label) + ": tail FFT active when disabled");
        }
        {
          ScopedEnv e1("VW_OPT_WH_DIRECT_CACHE", nullptr);
          ScopedEnv e2("VW_OPT_WH_TAIL_FFT", nullptr);
          auto ship = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2);
          require(!ship.directCacheActive, std::string(g.label) + ": direct cache active when unset");
#if defined(VKFFT_BACKEND) && !defined(__APPLE__)
          const bool expectDefaultTail = (ctx.candidate.properties.vendorID != 0x106Bu) && (g.expectedRem > 0u);
#else
          const bool expectDefaultTail = false;
#endif
          if (expectDefaultTail) {
            require(ship.tailWorkBatches == g.expectedRem,
                    std::string(g.label) + ": shipping default tail FFT batch mismatch when unset");
          } else {
            require(ship.tailWorkBatches == 0u, std::string(g.label) + ": tail FFT active when unset on Apple/no-tail");
          }
          verifyBitwiseEqual(std::string(g.label) + (lut ? "_lut1_default" : "_lut0_default"), base, ship);
        }
        {
          ScopedEnv e1("VW_OPT_WH_DIRECT_CACHE", "1");
          ScopedEnv e2("VW_OPT_WH_TAIL_FFT", "0");
          auto direct = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2);
          require(direct.directCacheActive, std::string(g.label) + ": direct cache failed to activate");
          require(direct.tailWorkBatches == 0u, std::string(g.label) + ": tail FFT active when disabled");
          verifyBitwiseEqual(std::string(g.label) + (lut ? "_lut1_direct" : "_lut0_direct"), base, direct);
        }
        {
          ScopedEnv e1("VW_OPT_WH_DIRECT_CACHE", "0");
          ScopedEnv e2("VW_OPT_WH_TAIL_FFT", "1");
          auto tail = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2);
          require(!tail.directCacheActive, std::string(g.label) + ": direct cache active when disabled");
          require(tail.tailWorkBatches == g.expectedRem,
                  std::string(g.label) + ": tail FFT batch mismatch (got " + std::to_string(tail.tailWorkBatches) + ")");
          verifyBitwiseEqual(std::string(g.label) + (lut ? "_lut1_tail" : "_lut0_tail"), base, tail);
        }
        {
          ScopedEnv e1("VW_OPT_WH_DIRECT_CACHE", "1");
          ScopedEnv e2("VW_OPT_WH_TAIL_FFT", "1");
          auto both = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2);
          require(both.directCacheActive, std::string(g.label) + ": direct cache failed in combined mode");
          require(both.tailWorkBatches == g.expectedRem,
                  std::string(g.label) + ": tail FFT batch mismatch in combined mode");
          verifyBitwiseEqual(std::string(g.label) + (lut ? "_lut1_both" : "_lut0_both"), base, both);
        }
        // Explicit forced fallback tests for F1 (direct cache) and F2 (tail FFT):
        // verifies clean schedule/fallback rejection leaves bitwise-identical outputs on every frame.
        if (g.expectedRem > 0u) {
          ScopedEnv e1("VW_OPT_WH_DIRECT_CACHE", "1");
          ScopedEnv e2("VW_OPT_WH_TAIL_FFT", "1");
          auto fbDirect = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2, true, false);
          require(!fbDirect.directCacheActive, std::string(g.label) + ": forced direct-cache fallback did not disable F1");
          require(fbDirect.tailWorkBatches == g.expectedRem, std::string(g.label) + ": forced direct-cache fallback broke F2");
          verifyBitwiseEqual(std::string(g.label) + (lut ? "_lut1_fb_direct" : "_lut0_fb_direct"), base, fbDirect);

          auto fbTail = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2, false, true);
          require(fbTail.directCacheActive, std::string(g.label) + ": forced tail fallback broke F1");
          require(fbTail.tailWorkBatches == 0u, std::string(g.label) + ": forced tail fallback did not disable F2");
          verifyBitwiseEqual(std::string(g.label) + (lut ? "_lut1_fb_tail" : "_lut0_fb_tail"), base, fbTail);

          auto fbBoth = runSinglePipeline(ctx, g, lut, ref1, surv1, ref2, surv2, true, true);
          require(!fbBoth.directCacheActive, std::string(g.label) + ": forced combined fallback did not disable F1");
          require(fbBoth.tailWorkBatches == 0u, std::string(g.label) + ": forced combined fallback did not disable F2");
          verifyBitwiseEqual(std::string(g.label) + (lut ? "_lut1_fb_both" : "_lut0_fb_both"), base, fbBoth);
        }
      }
      std::cout << "PASS " << g.label << " (fft=" << f << " blocks=" << blocks
                << " rem=" << (blocks % tb) << " ch=" << g.channels
                << " active=" << g.activeChannels
                << " lut=0,1 frames=2 modes=base,direct,tail,both,forced_fallback bitwise=OK)\n";
    }

    verifyNonFiniteRejection(ctx);
    std::cout << "ALL WH FFT OPT PARITY TESTS PASSED\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
