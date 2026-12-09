// Dedicated Vulkan GPU parity, fail-closed, and 500 ms CPI benchmark test for
// true full ATSC 1.0 8-VSB demodulation & remodulation (AtscRemodStage).
//
// Runs natively with ZERO shaderFloat64 on Apple Silicon MoltenVK, Intel/AMD/NVIDIA
// Vulkan, or software Vulkan (--software).
#define VECTORWARP_VULKAN_CONTEXT_ONLY_V1
#define VECTORWARP_INCLUDE_ATSC_REMOD_STAGE
#include "../../core/VulkanBackend.private.cpp"

#include "process/conditioning/Atsc8VsbCodec.h"
#include "process/conditioning/AtscFullRemodulator.h"

#include <cmath>
#include <complex>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Complex = std::complex<double>;
constexpr double kPi = 3.14159265358979323846;

struct MultipathTap {
  double delayUs;
  Complex gain;
};

// Exact FFT phase-ramp fractional-delay multipath channel (zero sinc droop).
std::vector<Complex> applyMultipathChannel(const std::vector<Complex>& in,
                                           double sampleRateHz,
                                           const std::vector<MultipathTap>& taps,
                                           double snrDb,
                                           double scaleRms,
                                           double chirpHzPerSec,
                                           uint32_t seed) {
  const std::size_t n = in.size();
  std::size_t nfft = 1;
  while (nfft < n + 4096u) nfft <<= 1;
  std::vector<Complex> buf(nfft, {0.0, 0.0});
  for (std::size_t i = 0; i < n; ++i) buf[i] = in[i];

  // Radix-2 FFT
  auto fft = [](std::vector<Complex>& x, bool inv) {
    const std::size_t N = x.size();
    for (std::size_t i = 1, j = 0; i < N; ++i) {
      std::size_t bit = N >> 1;
      for (; j & bit; bit >>= 1) j ^= bit;
      j ^= bit;
      if (i < j) std::swap(x[i], x[j]);
    }
    const double dir = inv ? 1.0 : -1.0;
    for (std::size_t len = 2; len <= N; len <<= 1) {
      const double ang = dir * 2.0 * kPi / double(len);
      const Complex wlen(std::cos(ang), std::sin(ang));
      for (std::size_t i = 0; i < N; i += len) {
        Complex w(1.0, 0.0);
        for (std::size_t j = 0; j < len / 2; ++j) {
          const Complex u = x[i + j], v = x[i + j + len / 2] * w;
          x[i + j] = u + v;
          x[i + j + len / 2] = u - v;
          w *= wlen;
        }
      }
    }
    if (inv) {
      const double invN = 1.0 / double(N);
      for (auto& v : x) v *= invN;
    }
  };

  fft(buf, false);
  for (std::size_t k = 0; k < nfft; ++k) {
    const double fk = (k <= nfft / 2) ? (double(k) * sampleRateHz / double(nfft))
                                      : ((double(k) - double(nfft)) * sampleRateHz / double(nfft));
    Complex H{0.0, 0.0};
    for (const auto& t : taps) {
      const double tauS = t.delayUs * 1e-6;
      H += t.gain * std::polar(1.0, -2.0 * kPi * fk * tauS);
    }
    buf[k] *= H;
  }
  fft(buf, true);

  std::vector<Complex> out(n);
  double sigPow = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    const double t = double(i) / sampleRateHz;
    const double chirpPhi = kPi * chirpHzPerSec * t * t;
    out[i] = buf[i] * std::polar(1.0, chirpPhi);
    sigPow += std::norm(out[i]);
  }
  const double curRms = std::sqrt(sigPow / double(n));
  const double gain = (curRms > 0.0) ? (scaleRms / curRms) : 1.0;

  std::mt19937_64 rng(seed);
  std::normal_distribution<double> nd(0.0, 1.0);
  const double noiseRms = scaleRms * std::pow(10.0, -snrDb / 20.0) / std::sqrt(2.0);
  for (std::size_t i = 0; i < n; ++i) {
    out[i] = out[i] * gain + Complex(nd(rng) * noiseRms, nd(rng) * noiseRms);
  }
  return out;
}

double complexCorrelation(const std::vector<Complex>& a,
                          const std::vector<Complex>& b,
                          std::size_t margin) {
  const std::size_t n = std::min(a.size(), b.size());
  if (n <= 2u * margin) return 0.0;
  Complex dot{0.0, 0.0};
  double pa = 0.0, pb = 0.0;
  for (std::size_t i = margin; i < n - margin; ++i) {
    dot += a[i] * std::conj(b[i]);
    pa += std::norm(a[i]);
    pb += std::norm(b[i]);
  }
  return (pa > 0.0 && pb > 0.0) ? (std::abs(dot) / std::sqrt(pa * pb)) : 0.0;
}

double relativeRmsDiff(const std::vector<Complex>& a,
                       const std::vector<Complex>& b,
                       std::size_t margin) {
  const std::size_t n = std::min(a.size(), b.size());
  if (n <= 2u * margin) return 1.0;
  double err2 = 0.0, ref2 = 0.0;
  for (std::size_t i = margin; i < n - margin; ++i) {
    err2 += std::norm(a[i] - b[i]);
    ref2 += std::norm(b[i]);
  }
  return (ref2 > 0.0) ? std::sqrt(err2 / ref2) : 1.0;
}

blah2::Candidate selectDevice(blah2::Instance& instance, bool softwareOnly) {
  uint32_t count = 0;
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, nullptr), "device count");
  std::vector<VkPhysicalDevice> devices(count);
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, devices.data()), "device enum");
  std::vector<blah2::Candidate> matches;
  for (auto dev : devices) {
    blah2::Candidate cand{};
    cand.physical = dev;
    vkGetPhysicalDeviceProperties(dev, &cand.properties);
    const bool isCpu = (cand.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
    if (softwareOnly && !isCpu) continue;
    uint32_t qCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(dev, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> queues(qCount);
    vkGetPhysicalDeviceQueueFamilyProperties(dev, &qCount, queues.data());
    for (uint32_t i = 0; i < qCount; ++i) {
      if (queues[i].queueCount && (queues[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        cand.queue = i;
        cand.info = {softwareOnly ? "software" : "gpu", cand.properties.deviceName, UINT64_C(2) << 30};
        matches.push_back(cand);
        break;
      }
    }
  }
  if (matches.empty()) {
    throw std::runtime_error(softwareOnly ? "No software Vulkan compute device found"
                                          : "No Vulkan compute device found");
  }
  if (!softwareOnly) {
    // Prefer discrete/integrated over CPU
    auto rank = [](VkPhysicalDeviceType t) {
      if (t == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return 0;
      if (t == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) return 1;
      return 2;
    };
    std::sort(matches.begin(), matches.end(), [&](const auto& a, const auto& b) {
      return rank(a.properties.deviceType) < rank(b.properties.deviceType);
    });
  }
  return matches.front();
}

void uploadAndReadback(blah2::Context& ctx,
                       blah2::Buffer& dst,
                       const std::vector<Complex>& src) {
  constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  const uint64_t bytes = src.size() * sizeof(Complex);
  blah2::Buffer stage(ctx, bytes, hostVis, hostPref);
  std::memcpy(stage.mapped, src.data(), bytes);
  stage.flush(0, bytes);

  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = ctx.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
  blah2::check(vkAllocateCommandBuffers(ctx.device, &ai, &cmd), "upload cmd alloc");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  blah2::check(vkBeginCommandBuffer(cmd, &bi), "upload begin");
  VkBufferCopy cp{0, 0, bytes};
  vkCmdCopyBuffer(cmd, stage.handle, dst.handle, 1, &cp);
  blah2::check(vkEndCommandBuffer(cmd), "upload end");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
  blah2::check(vkQueueSubmit(ctx.queue, 1, &si, ctx.fence), "upload submit");
  blah2::check(vkWaitForFences(ctx.device, 1, &ctx.fence, VK_TRUE, UINT64_MAX), "upload wait");
  blah2::check(vkResetFences(ctx.device, 1, &ctx.fence), "upload reset");
  vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmd);
}

std::vector<Complex> downloadBuffer(blah2::Context& ctx, blah2::Buffer& src, std::size_t count) {
  constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  const uint64_t bytes = count * sizeof(Complex);
  blah2::Buffer stage(ctx, bytes, hostVis, hostPref);

  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = ctx.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
  blah2::check(vkAllocateCommandBuffers(ctx.device, &ai, &cmd), "download cmd alloc");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  blah2::check(vkBeginCommandBuffer(cmd, &bi), "download begin");
  VkBufferCopy cp{0, 0, bytes};
  vkCmdCopyBuffer(cmd, src.handle, stage.handle, 1, &cp);
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                       0, 1, &mb, 0, nullptr, 0, nullptr);
  blah2::check(vkEndCommandBuffer(cmd), "download end");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
  blah2::check(vkQueueSubmit(ctx.queue, 1, &si, ctx.fence), "download submit");
  blah2::check(vkWaitForFences(ctx.device, 1, &ctx.fence, VK_TRUE, UINT64_MAX), "download wait");
  blah2::check(vkResetFences(ctx.device, 1, &ctx.fence), "download reset");
  vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmd);

  stage.invalidate(0, bytes);
  std::vector<Complex> out(count);
  std::memcpy(out.data(), stage.mapped, bytes);
  return out;
}

std::array<uint32_t, 32> downloadState(blah2::Context& ctx, blah2::Buffer& src) {
  constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  blah2::Buffer stage(ctx, 32u * 4u, hostVis, hostPref);
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = ctx.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
  blah2::check(vkAllocateCommandBuffers(ctx.device, &ai, &cmd), "state cmd alloc");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  blah2::check(vkBeginCommandBuffer(cmd, &bi), "state begin");
  VkBufferCopy cp{0, 0, 32u * 4u};
  vkCmdCopyBuffer(cmd, src.handle, stage.handle, 1, &cp);
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                       0, 1, &mb, 0, nullptr, 0, nullptr);
  blah2::check(vkEndCommandBuffer(cmd), "state end");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
  blah2::check(vkQueueSubmit(ctx.queue, 1, &si, ctx.fence), "state submit");
  blah2::check(vkWaitForFences(ctx.device, 1, &ctx.fence, VK_TRUE, UINT64_MAX), "state wait");
  blah2::check(vkResetFences(ctx.device, 1, &ctx.fence), "state reset");
  vkFreeCommandBuffers(ctx.device, ctx.pool, 1, &cmd);
  stage.invalidate(0, 32u * 4u);
  std::array<uint32_t, 32> out{};
  std::memcpy(out.data(), stage.mapped, sizeof(out));
  return out;
}

void require(bool cond, const std::string& msg) {
  if (!cond) throw std::runtime_error("TEST FAILED: " + msg);
}

} // namespace

int main(int argc, char** argv) {
  try {
    bool softwareOnly = false;
    bool skip500ms = false;
    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--software") softwareOnly = true;
      if (arg == "--short") skip500ms = true;
    }

    auto instance = std::make_shared<blah2::Instance>();
    auto cand = selectDevice(*instance, softwareOnly);
    // Explicitly select Arithmetic::fp32 (ZERO shaderFloat64!) to prove wide-GPU compatibility!
    blah2::Context ctx(instance, cand, blah2::Context::Arithmetic::fp32);
    std::cout << "=== Vulkan ATSC Full Remodulation Parity & Benchmark ===\n"
              << "Device: " << cand.properties.deviceName
              << " (shaderFloat64 enabled: 0, wide-GPU FP32+ff mode)\n";

    using namespace blah2::conditioning;
    constexpr uint32_t kRate = 6144000u;

    // -------------------------------------------------------------------------
    // Test 0: < 6 MHz bandwidth rejection (fail-closed)
    // -------------------------------------------------------------------------
    {
      AtscFullRemodulator::Config badCfg{};
      badCfg.sampleRateHz = 2400000u;
      blah2::Buffer tinyRaw(ctx, 4096u * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      bool threw = false;
      try {
        blah2::AtscRemodStage badStage(ctx, tinyRaw, 4096u, badCfg);
      } catch (const std::invalid_argument&) {
        threw = true;
      }
      require(threw, "< 6.0 MHz sample rate must be rejected by AtscRemodStage");
      std::cout << "[PASS] Bandwidth gate (< 6.0 MHz rejected cleanly)\n";
    }

    // -------------------------------------------------------------------------
    // Test 1: 80 ms Severe Multipath + Low-RMS (0.07) + B200 LO Chirp (-0.66 Hz/s)
    //         CPU vs Vulkan parity check + Fail-closed pure-noise fallback
    // -------------------------------------------------------------------------
    {
      const uint32_t nSamples = 491520u; // 80 ms @ 6.144 MS/s
      const auto syms = generateAtsc8VsbFields(5, 0xC0FFEE42ull);
      AtscModulationParams txParams{};
      txParams.sampleRateHz = double(kRate);
      txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 + 8.5e-6); // +8.5 ppm SCO
      txParams.startSymbolOffset = 14321.37;
      txParams.cfoHz = 137.5;
      txParams.complexGain = std::polar(1.0, 0.73);
      txParams.includePilot = true;

      std::vector<Complex> cleanTx;
      modulateAtscSymbolsToBaseband(syms, nSamples, txParams, cleanTx);

      const std::vector<MultipathTap> mpChannel = {
          {-3.5,  std::polar(0.35, 1.15)},  // strong pre-echo
          { 0.0,  std::polar(1.00, 0.00)},  // direct path
          { 4.2,  std::polar(0.55, -2.10)}, // severe post-echo 1
          { 9.6,  std::polar(0.38,  0.85)}, // long post-echo 2
          {14.5,  std::polar(0.25, -0.45)}, // long post-echo 3 (156 syms, inside +192 tap span)
      };
      const auto rx = applyMultipathChannel(
          cleanTx, double(kRate), mpChannel, 24.0, 0.07, -0.66, 0x12345678u);

      AtscFullRemodulator::Config cfg{};
      cfg.sampleRateHz = kRate;

      // CPU Reference
      AtscFullRemodulator cpuRemod(cfg);
      std::vector<Complex> cpuClutt, cpuAmbig;
      const auto cpuM = cpuRemod.process(::IqSampleView(rx.data(), rx.size()), cpuClutt, cpuAmbig);
      if (!cpuM.applied || !cpuM.locked) {
        std::cerr << "CPU debug: reason=" << cpuM.reason << " fsCount=" << cpuM.fieldSyncCount
                  << " fsCorr=" << cpuM.fieldSyncCorr << " mer=" << cpuM.postEqualizerMerDb
                  << " remodCorr=" << cpuM.remodCorrelation << "\n";
      }
      require(cpuM.applied && cpuM.locked, "CPU AtscFullRemodulator failed on 80 ms severe multipath: " + cpuM.reason);

      // Vulkan GPU
      blah2::Buffer rawDev(ctx, uint64_t(nSamples) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      uploadAndReadback(ctx, rawDev, rx);

      blah2::AtscRemodStage gpuStage(ctx, rawDev, nSamples, cfg);
      const auto gpuM = gpuStage.execute();
      const auto gpuT = gpuStage.lastTimings();

      if (!gpuM.applied || !gpuM.locked) {
        std::cerr << "CPU: cfo=" << cpuM.cfoHz << " sco=" << cpuM.symbolClockOffsetPpm
                  << " fs=" << cpuM.fieldSyncCount << " corr=" << cpuM.fieldSyncCorr
                  << " preMer=" << cpuM.preEqualizerMerDb << " postMer=" << cpuM.postEqualizerMerDb
                  << " remodCorr=" << cpuM.remodCorrelation << " mpDb=" << cpuM.multipathEnergyRatioDb << "\n";
        std::cerr << "GPU: cfo=" << gpuM.cfoHz << " sco=" << gpuM.symbolClockOffsetPpm
                  << " fs=" << gpuM.fieldSyncCount << " corr=" << gpuM.fieldSyncCorr
                  << " preMer=" << gpuM.preEqualizerMerDb << " postMer=" << gpuM.postEqualizerMerDb
                  << " remodCorr=" << gpuM.remodCorrelation << " mpDb=" << gpuM.multipathEnergyRatioDb
                  << " reason=" << gpuM.reason << "\n";
      }
      require(gpuM.applied && gpuM.locked, "GPU AtscRemodStage failed: " + gpuM.reason);
      const auto gpuClutt = downloadBuffer(ctx, gpuStage.clutterOutputBuffer(), nSamples);
      const auto gpuAmbig = downloadBuffer(ctx, gpuStage.ambiguityOutputBuffer(), nSamples);
      const auto stateWords = downloadState(ctx, gpuStage.stateBuffer());

      const double corrClutt = complexCorrelation(gpuClutt, cpuClutt, 1024u);
      const double corrAmbig = complexCorrelation(gpuAmbig, cpuAmbig, 1024u);
      const double rmsClutt = relativeRmsDiff(gpuClutt, cpuClutt, 1024u);
      const double rmsAmbig = relativeRmsDiff(gpuAmbig, cpuAmbig, 1024u);

      AtscPilotReceipt::Words receiptWords{};
      std::copy_n(stateWords.begin(), receiptWords.size(), receiptWords.begin());
      const auto decodedReceipt = AtscPilotReceipt::decode(receiptWords, nSamples, kRate);
      std::cout << std::fixed << std::setprecision(4)
                << "[TEST 1: 80 ms Severe Multipath + 0.07 RMS + -0.66 Hz/s Chirp]\n"
                << "  CPU: MER=" << cpuM.postEqualizerMerDb << " dB, RS="
                << cpuM.rsTotalSegments << " (corr=" << cpuM.rsCorrectedSegments
                << ", uncorr=" << cpuM.rsUncorrectedSegments << "), time=" << cpuM.processingMs << " ms\n"
                << "  GPU: MER=" << gpuM.postEqualizerMerDb << " dB, RS="
                << gpuM.rsTotalSegments << " (corr=" << gpuM.rsCorrectedSegments
                << ", uncorr=" << gpuM.rsUncorrectedSegments << "), time=" << gpuT.totalMs << " ms\n"
                << "  Parity: clutterCorr=" << corrClutt << " (relRms=" << rmsClutt
                << "), ambigCorr=" << corrAmbig << " (relRms=" << rmsAmbig << ")\n"
                << "  State receipt marker: 0x" << std::hex << stateWords[22] << std::dec
                << " AtscPilotReceipt::decode=OK applied=" << decodedReceipt.projection.applied << "\n";

      require(gpuM.postEqualizerMerDb > 22.0, "GPU MER too low");
      require(std::abs(gpuM.postEqualizerMerDb - cpuM.postEqualizerMerDb) < 0.75,
              "GPU vs CPU MER mismatch");
      require(gpuM.rsUncorrectedSegments == 0, "GPU had uncorrected RS segments");
      require(corrClutt > 0.9999, "Clutter output parity < 0.9999");
      require(corrAmbig > 0.9999, "Ambiguity output parity < 0.9999");
      require(rmsClutt < 0.015 && rmsAmbig < 0.015, "Relative RMS diff > 1.5%");
      require(decodedReceipt.projection.applied && decodedReceipt.quality.pilotCandidate &&
              decodedReceipt.projection.reason == "qualified_atsc_full_remodulation" &&
              stateWords[22] == 0x524d4431u && stateWords[23] == 1u,
              "GPU state receipt invalid");
      std::cout << "[PASS] 80 ms CPU vs Vulkan parity (> 0.9999 correlation)\n";

      // Fail-closed fallback on pure Gaussian noise (reusing the SAME stage — zero realloc!)
      std::mt19937_64 rng(0xBADBEEFull);
      std::normal_distribution<double> nd(0.0, 0.05);
      std::vector<Complex> noise(nSamples);
      for (auto& v : noise) v = {nd(rng), nd(rng)};
      uploadAndReadback(ctx, rawDev, noise);
      const auto noiseM = gpuStage.execute();
      require(!noiseM.applied && !noiseM.locked, "Pure noise must fail-closed");
      const auto noiseState = downloadState(ctx, gpuStage.stateBuffer());
      AtscPilotReceipt::Words noiseWords{};
      std::copy_n(noiseState.begin(), noiseWords.size(), noiseWords.begin());
      const auto decodedNoise = AtscPilotReceipt::decode(noiseWords, nSamples, kRate);
      require(!decodedNoise.projection.applied && decodedNoise.projection.reason == noiseM.reason &&
              decodedNoise.projection.reason != "pilot_unqualified",
              "GPU fail-closed receipt must preserve explicit reject reason (got " +
                  decodedNoise.projection.reason + ", expected " + noiseM.reason + ")");
      const auto fbClutt = downloadBuffer(ctx, gpuStage.clutterOutputBuffer(), nSamples);
      const auto fbAmbig = downloadBuffer(ctx, gpuStage.ambiguityOutputBuffer(), nSamples);
      for (std::size_t i = 0; i < nSamples; i += 257u) {
        require(fbClutt[i] == noise[i] && fbAmbig[i] == noise[i],
                "Fail-closed pass-through did not preserve exact raw IQ");
      }
      std::cout << "[PASS] Fail-closed fallback on pure noise (exact raw pass-through, explicit receipt reason="
                << decodedNoise.projection.reason << ")\n";
    }

    // -------------------------------------------------------------------------
    // Test 2: Full 500 ms Live-Scale HomePortal CPI (3,072,000 samples @ 6.144 MS/s)
    //         CPU vs Vulkan Parity + Cold & Warm Per-Stage GPU Timings!
    // -------------------------------------------------------------------------
    if (!skip500ms) {
      const uint32_t n500 = 3072000u; // 500 ms @ 6.144 MS/s
      const auto syms = generateAtsc8VsbFields(23, 0xFACEB00Cull);
      AtscModulationParams txParams{};
      txParams.sampleRateHz = double(kRate);
      txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 - 4.2e-6);
      txParams.startSymbolOffset = 22011.63;
      txParams.cfoHz = -82.4;
      txParams.complexGain = std::polar(1.0, -1.12);
      txParams.includePilot = true;

      std::vector<Complex> cleanTx;
      modulateAtscSymbolsToBaseband(syms, n500, txParams, cleanTx);
      const std::vector<MultipathTap> mp500 = {
          {-2.8, std::polar(0.30, -0.75)},
          { 0.0, std::polar(1.00,  0.00)},
          { 3.9, std::polar(0.50,  1.60)},
          {11.4, std::polar(0.32, -1.20)},
      };
      const auto rx500 = applyMultipathChannel(
          cleanTx, double(kRate), mp500, 26.0, 0.08, -0.50, 0x99887766u);

      AtscFullRemodulator::Config cfg{};
      cfg.sampleRateHz = kRate;

      AtscFullRemodulator cpuRemod(cfg);
      std::vector<Complex> cpuClutt, cpuAmbig;
      const auto cpuM = cpuRemod.process(::IqSampleView(rx500.data(), rx500.size()), cpuClutt, cpuAmbig);
      require(cpuM.applied && cpuM.locked, "CPU 500 ms failed");

      blah2::Buffer rawDev(ctx, uint64_t(n500) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      uploadAndReadback(ctx, rawDev, rx500);
      blah2::AtscRemodStage gpuStage(ctx, rawDev, n500, cfg);

      // Run CPI 0 (cold lock) and CPI 1 (warm tracked lock, zero realloc!)
      const auto gpuM0 = gpuStage.execute();
      const auto t0 = gpuStage.lastTimings();
      require(gpuM0.applied && gpuM0.locked, "GPU 500 ms CPI 0 failed: " + gpuM0.reason);

      const auto gpuClutt = downloadBuffer(ctx, gpuStage.clutterOutputBuffer(), n500);
      const auto gpuAmbig = downloadBuffer(ctx, gpuStage.ambiguityOutputBuffer(), n500);
      const double corrClutt = complexCorrelation(gpuClutt, cpuClutt, 2048u);
      const double corrAmbig = complexCorrelation(gpuAmbig, cpuAmbig, 2048u);

      const auto gpuM1 = gpuStage.execute();
      const auto t1 = gpuStage.lastTimings();
      require(gpuM1.applied && gpuM1.locked, "GPU 500 ms CPI 1 failed: " + gpuM1.reason);

      std::cout << std::fixed << std::setprecision(2)
                << "[TEST 2: Full 500 ms HomePortal CPI (3,072,000 samples @ 6.144 MS/s)]\n"
                << "  CPU: MER=" << cpuM.postEqualizerMerDb << " dB, RS=" << cpuM.rsTotalSegments
                << " (uncorr=" << cpuM.rsUncorrectedSegments << "), wall=" << cpuM.processingMs << " ms\n"
                << "  GPU CPI 0 (cold): MER=" << gpuM0.postEqualizerMerDb << " dB, RS=" << gpuM0.rsTotalSegments
                << " (corr=" << gpuM0.rsCorrectedSegments << ", uncorr=" << gpuM0.rsUncorrectedSegments
                << "), wall=" << t0.totalMs << " ms\n"
                << "  GPU CPI 1 (warm): MER=" << gpuM1.postEqualizerMerDb << " dB, RS=" << gpuM1.rsTotalSegments
                << " (corr=" << gpuM1.rsCorrectedSegments << ", uncorr=" << gpuM1.rsUncorrectedSegments
                << "), wall=" << t1.totalMs << " ms (speedup=" << (cpuM.processingMs / std::max(t1.totalMs, 0.01)) << "x)\n"
                << "  Per-stage GPU timings (warm 500 ms CPI):\n"
                << "    unpack+pilot=" << t1.unpackPilotMs << " ms, rrcUpsample=" << t1.rrcUpsampleMs
                << " ms, syncAcquire=" << t1.syncAcquireMs << " ms, cirSolve=" << t1.cirSolveMs
                << " ms, ibdfe+viterbi=" << t1.ibdfeViterbiMs << " ms, rsFec=" << t1.rsFecMs
                << " ms, remodAlign=" << t1.remodAlignMs << " ms\n"
                << std::setprecision(6)
                << "  500 ms Parity: clutterCorr=" << corrClutt << ", ambigCorr=" << corrAmbig
                << " (CPU cfo=" << cpuM.cfoHz << " sco=" << cpuM.symbolClockOffsetPpm
                << " | GPU cfo=" << gpuM0.cfoHz << " sco=" << gpuM0.symbolClockOffsetPpm << ")\n";

      require(gpuM0.rsUncorrectedSegments == 0 && gpuM1.rsUncorrectedSegments == 0,
              "500 ms GPU RS had uncorrected segments");
      require(corrClutt > 0.9999 && corrAmbig > 0.9999,
              "500 ms GPU vs CPU correlation < 0.9999");
      std::cout << "[PASS] Full 500 ms HomePortal CPI Vulkan parity & benchmark!\n";
    }

    // -------------------------------------------------------------------------
    // Test 3: Heavy RS(207,187) Correction Parity (deep multipath notch + lower SNR)
    //         Exercises hundreds of RS-corrected segments and batched GPU patch scatter
    //         to catch trellis branch conv^3 / precoder state slips and vkCmdUpdateBuffer stalls!
    // -------------------------------------------------------------------------
    {
      const uint32_t nHeavy = 983040u; // 160 ms @ 6.144 MS/s (~1,800 RS segments)
      const auto syms = generateAtsc8VsbFields(8, 0x29A77F01ull);
      AtscModulationParams txParams{};
      txParams.sampleRateHz = double(kRate);
      txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 + 0.14e-6);
      txParams.startSymbolOffset = 9103.25;
      txParams.cfoHz = 87.6;
      txParams.complexGain = std::polar(1.0, 0.41);
      txParams.includePilot = true;

      std::vector<Complex> cleanTx;
      modulateAtscSymbolsToBaseband(syms, nHeavy, txParams, cleanTx);
      // Deep mid-band spectral notch (~18 dB, matching HomePortal WWAT-RF29)
      const std::vector<MultipathTap> notchMp = {
          {-0.65, std::polar(0.18,  0.90)},
          { 0.00, std::polar(1.00,  0.00)},
          { 0.37, std::polar(0.76, -2.85)},
          { 1.15, std::polar(0.24,  1.40)},
      };
      const auto rxHeavy = applyMultipathChannel(
          cleanTx, double(kRate), notchMp, 21.4, 0.02, -0.25, 0x29292929u);

      AtscFullRemodulator::Config cfg{};
      cfg.sampleRateHz = kRate;

      AtscFullRemodulator cpuRemod(cfg);
      std::vector<Complex> cpuClutt, cpuAmbig;
      const auto cpuM = cpuRemod.process(::IqSampleView(rxHeavy.data(), rxHeavy.size()), cpuClutt, cpuAmbig);
      require(cpuM.applied && cpuM.locked, "CPU heavy-RS notch test failed: " + cpuM.reason);

      blah2::Buffer rawDev(ctx, uint64_t(nHeavy) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      uploadAndReadback(ctx, rawDev, rxHeavy);
      blah2::AtscRemodStage gpuStage(ctx, rawDev, nHeavy, cfg);
      const auto gpuM = gpuStage.execute();
      const auto gpuT = gpuStage.lastTimings();
      require(gpuM.applied && gpuM.locked, "GPU heavy-RS notch test failed: " + gpuM.reason);

      const auto gpuClutt = downloadBuffer(ctx, gpuStage.clutterOutputBuffer(), nHeavy);
      const auto gpuAmbig = downloadBuffer(ctx, gpuStage.ambiguityOutputBuffer(), nHeavy);
      const double corrClutt = complexCorrelation(gpuClutt, cpuClutt, 2048u);
      const double corrAmbig = complexCorrelation(gpuAmbig, cpuAmbig, 2048u);
      const double rmsClutt = relativeRmsDiff(gpuClutt, cpuClutt, 2048u);

      std::cout << std::fixed << std::setprecision(4)
                << "[TEST 3: 160 ms Deep-Notch Heavy RS(207,187) Correction]\n"
                << "  CPU: MER=" << cpuM.postEqualizerMerDb << " dB, RS=" << cpuM.rsTotalSegments
                << " (corr=" << cpuM.rsCorrectedSegments << ", uncorr=" << cpuM.rsUncorrectedSegments
                << ", bytes=" << cpuM.rsCorrectedBytes << "), remodCorr=" << cpuM.remodCorrelation << "\n"
                << "  GPU: MER=" << gpuM.postEqualizerMerDb << " dB, RS=" << gpuM.rsTotalSegments
                << " (corr=" << gpuM.rsCorrectedSegments << ", uncorr=" << gpuM.rsUncorrectedSegments
                << ", bytes=" << gpuM.rsCorrectedBytes << "), remodCorr=" << gpuM.remodCorrelation
                << ", wall=" << gpuT.totalMs << " ms (ibdfe=" << gpuT.ibdfeViterbiMs
                << " ms, rs=" << gpuT.rsFecMs << " ms)\n"
                << "  Parity: clutterCorr=" << corrClutt << " (relRms=" << rmsClutt
                << "), ambigCorr=" << corrAmbig << "\n";

      require(gpuM.rsCorrectedSegments >= 100u,
              "Test 3 must exercise heavy RS correction (>= 100 corrected segments)");
      require(gpuM.rsUncorrectedSegments == 0u,
              "Test 3 should fully correct all RS segments");
      require(corrClutt > 0.9995 && corrAmbig > 0.9995,
              "Heavy-RS GPU vs CPU parity degraded (< 0.9995)");
      require(rmsClutt < 0.035, "Heavy-RS relative RMS diff > 3.5%");
      std::cout << "[PASS] Deep-notch heavy RS correction parity (> 0.9995 correlation)\n";

      // Test 4: Partial RS recovery (lower SNR where some RS segments are uncorrectable
      //         while most are corrected — verifies boundary-matched island re-encoding).
      const auto rxPartial = applyMultipathChannel(
          cleanTx, double(kRate), notchMp, 19.2, 0.02, -0.25, 0x2929292Au);
      AtscFullRemodulator cpuPartial(cfg);
      std::vector<Complex> cpuPClutt, cpuPAmbig;
      const auto cpuPM = cpuPartial.process(::IqSampleView(rxPartial.data(), rxPartial.size()), cpuPClutt, cpuPAmbig);
      require(cpuPM.applied && cpuPM.locked, "CPU partial-RS test failed: " + cpuPM.reason);

      uploadAndReadback(ctx, rawDev, rxPartial);
      const auto gpuPM = gpuStage.execute();
      const auto gpuPT = gpuStage.lastTimings();
      require(gpuPM.applied && gpuPM.locked, "GPU partial-RS test failed: " + gpuPM.reason);
      const auto gpuPClutt = downloadBuffer(ctx, gpuStage.clutterOutputBuffer(), nHeavy);
      const double corrPClutt = complexCorrelation(gpuPClutt, cpuPClutt, 2048u);

      std::cout << std::fixed << std::setprecision(4)
                << "[TEST 4: 160 ms Partial RS(207,187) Recovery]\n"
                << "  CPU: MER=" << cpuPM.postEqualizerMerDb << " dB, RS=" << cpuPM.rsTotalSegments
                << " (corr=" << cpuPM.rsCorrectedSegments << ", uncorr=" << cpuPM.rsUncorrectedSegments << ")\n"
                << "  GPU: MER=" << gpuPM.postEqualizerMerDb << " dB, RS=" << gpuPM.rsTotalSegments
                << " (corr=" << gpuPM.rsCorrectedSegments << ", uncorr=" << gpuPM.rsUncorrectedSegments
                << "), wall=" << gpuPT.totalMs << " ms, clutterCorr=" << corrPClutt << "\n";

      require(gpuPM.rsCorrectedSegments >= 100u && gpuPM.rsUncorrectedSegments >= 1u,
              "Test 4 must exercise partial RS recovery (both corrected and uncorrected segments)");
      require(corrPClutt > 0.990, "Partial-RS GPU vs CPU parity degraded (< 0.990)");
      std::cout << "[PASS] Partial RS recovery parity (> 0.990 correlation)\n";
    }

    std::cout << "ALL VULKAN ATSC FULL REMODULATION TESTS PASSED!\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "ERROR: " << e.what() << "\n";
    return 1;
  }
}
