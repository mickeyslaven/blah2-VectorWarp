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

#include <atomic>
#include <cmath>
#include <complex>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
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

// Direct GPU kernel unit + microbenchmark suite for VW_OPT_VITERBI_CERT:
// verifies bit-for-bit equivalence of kTiledViterbiCertShader + kTiledViterbiFallback(Lds)Shader
// against kTiledViterbi(Lds)Shader across AWGN (19-36 dB), -7 -> -5.99 single-symbol burst,
// 3-step burst, exact guard edge +-(1 - 2^-10), ties/out-of-range/non-finite, trailing-guard
// failures, and edge-padded first/last tiles, plus single-pass vs two-pass GPU timing.
void runCertifiedViterbiKernelSuite(blah2::Context& ctx) {
  struct ViterbiPushLocal {
    uint32_t count, mode, numSyms;
    int32_t fs0, mMin;
    uint32_t tilesPerBranch, fs0Odd, writeZ3;
  };

  auto atscSymIdx = [](int32_t fs0, int32_t m, uint32_t e) -> int32_t {
    const int32_t fieldNum = (m >= 0) ? (m / 21528) : -(((-m - 1) / 21528) + 1);
    const int32_t inFieldM = m - fieldNum * 21528;
    const uint32_t dataSeg = static_cast<uint32_t>(inFieldM / 69);
    const uint32_t q = static_cast<uint32_t>(inFieldM - int32_t(dataSeg) * 69);
    const uint32_t s0 = (e + 12u - (dataSeg % 3u) * 4u) % 12u;
    const int32_t fieldBase = fs0 + fieldNum * 260416;
    return fieldBase + int32_t(dataSeg + 1u) * 832 + 4 + int32_t(s0 + 12u * q);
  };

  // Single-pass in-kernel certification shader (used ONLY in microbenchmark comparison to
  // measure SIMD/wavefront divergence vs two-pass classify + compact indirect fallback).
  const std::string kSinglePassCertBenchShader = blah2::gpu_atsc_remod::kCommonHeader + R"glsl(
layout(local_size_x = 64) in;
layout(binding = 0) readonly buffer YEq { float yEq[]; };
layout(binding = 1) buffer AClean { float aClean[]; };
layout(binding = 2) writeonly buffer Z3Packed { uint z3Packed[]; };
layout(binding = 3) readonly buffer KnownSync { float knownSync[]; };
layout(binding = 4) writeonly buffer MerPartials { vec4 merPartials[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;
  int fs0;
  int mMin;
  uint tilesPerBranch;
  uint fs0Odd;
  uint writeZ3;
} p;
shared uint shTb[20][64];
void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 64u + lid;
  if (gid >= p.count) return;
  uint tile = gid / 12u;
  uint e = gid - tile * 12u;
  if (tile >= p.tilesPerBranch) return;
  const int TILE = 64;
  const int GUARD = 16;
  const int LEN = 96;
  const float CERT_GUARD = 0.9990234375;
  int mCoreStart = p.mMin + int(tile) * TILE;
  int mStart = mCoreStart - GUARD;
  int fieldNum = (mStart >= 0) ? (mStart / 21528) : -(((-mStart - 1) / 21528) + 1);
  int inFieldM = mStart - fieldNum * 21528;
  uint dataSeg0 = uint(inFieldM / 69);
  uint q0 = uint(inFieldM - int(dataSeg0) * 69);
  uint s0_0 = (e + 12u - (dataSeg0 % 3u) * 4u) % 12u;
  int fieldBase0 = p.fs0 + fieldNum * 260416;
  int symIdx0 = fieldBase0 + int(dataSeg0 + 1u) * 832 + 4 + int(s0_0 + 12u * q0);
  uint outBase = (e * p.tilesPerBranch + tile) * 8u;
  bool cert = true;
  {
    int symIdx = symIdx0, fieldBase = fieldBase0;
    uint dataSeg = dataSeg0, q = q0, s0 = s0_0;
    uint curW = 0u, bPrev2 = 0u, bPrev1 = 0u, aPrev1 = 0u;
    for (int step = 0; step < LEN; ++step) {
      if (symIdx < 0 || symIdx >= int(p.numSyms)) { cert = false; break; }
      float y = yEq[uint(symIdx)];
      if (((floatBitsToUint(y) & 0x7f800000u) == 0x7f800000u) || !(y > -8.0 && y < 8.0)) { cert = false; break; }
      uint h = min(uint(floor((y + 8.0) * 0.5)), 7u);
      float level = 2.0 * float(h) - 7.0;
      if (!(abs(y - level) <= CERT_GUARD)) { cert = false; break; }
      uint bCur = h & 1u, aCur = (h >> 1u) & 1u;
      if (step >= 2 && aPrev1 != (bPrev2 ^ bCur)) { cert = false; break; }
      bPrev2 = bPrev1; bPrev1 = bCur; aPrev1 = aCur;
      if (step >= GUARD && step < GUARD + TILE) {
        uint j = uint(step - GUARD);
        aClean[uint(symIdx)] = level;
        if (p.writeZ3 != 0u) {
          uint nib = j & 7u;
          if (nib == 0u) curW = h; else curW |= (h << (nib * 4u));
          if (nib == 7u) z3Packed[outBase + (j >> 3u)] = curW;
        }
      }
      if (q < 68u) { ++q; symIdx += 12; }
      else {
        q = 0u; ++dataSeg;
        if (dataSeg < 312u) { s0 = (s0 >= 4u) ? (s0 - 4u) : (s0 + 8u); symIdx = fieldBase + int(dataSeg + 1u) * 832 + 4 + int(s0); }
        else { dataSeg = 0u; fieldBase += 260416; s0 = e; symIdx = fieldBase + 836 + int(s0); }
      }
    }
  }
  if (cert) return;
  int symIdx = symIdx0, fieldBase = fieldBase0;
  uint dataSeg = dataSeg0, q = q0, s0 = s0_0;
  int coreSymIdx = 0, coreFieldBase = 0;
  uint coreDataSeg = 0u, coreQ = 0u, coreS0 = 0u;
  float pm0 = 0.0, pm1 = 0.0, pm2 = 0.0, pm3 = 0.0;
  uint tbWord = 0u;
  for (int step = 0; step < LEN; ++step) {
    if (step == GUARD + TILE - 1) { coreSymIdx = symIdx; coreFieldBase = fieldBase; coreDataSeg = dataSeg; coreQ = q; coreS0 = s0; }
    float bm0 = 0.0, bm1 = 0.0, bm2 = 0.0, bm3 = 0.0;
    uint z2_0 = 0u, z2_1 = 0u, z2_2 = 0u, z2_3 = 0u;
    if (symIdx >= 0 && symIdx < int(p.numSyms)) {
      float y = yEq[uint(symIdx)];
      float c0 = (y <= -3.0) ? -7.0 : 1.0; z2_0 = (y <= -3.0) ? 0u : 2u; float d0 = y - c0; bm0 = d0 * d0;
      float c1 = (y <= -1.0) ? -5.0 : 3.0; z2_1 = (y <= -1.0) ? 0u : 2u; float d1 = y - c1; bm1 = d1 * d1;
      float c2 = (y <=  1.0) ? -3.0 : 5.0; z2_2 = (y <=  1.0) ? 0u : 2u; float d2 = y - c2; bm2 = d2 * d2;
      float c3 = (y <=  3.0) ? -1.0 : 7.0; z2_3 = (y <=  3.0) ? 0u : 2u; float d3 = y - c3; bm3 = d3 * d3;
    }
    float c0a = pm0 + bm0, c0b = pm2 + bm2; float npm0 = (c0a <= c0b) ? c0a : c0b; uint p0 = (c0a <= c0b) ? z2_0 : (1u | z2_2);
    float c1a = pm0 + bm2, c1b = pm2 + bm0; float npm1 = (c1a <= c1b) ? c1a : c1b; uint p1 = (c1a <= c1b) ? z2_2 : (1u | z2_0);
    float c2a = pm1 + bm1, c2b = pm3 + bm3; float npm2 = (c2a <= c2b) ? c2a : c2b; uint p2 = (c2a <= c2b) ? z2_1 : (1u | z2_3);
    float c3a = pm1 + bm3, c3b = pm3 + bm1; float npm3 = (c3a <= c3b) ? c3a : c3b; uint p3 = (c3a <= c3b) ? z2_3 : (1u | z2_1);
    float minPm = min(min(npm0, npm1), min(npm2, npm3));
    pm0 = npm0 - minPm; pm1 = npm1 - minPm; pm2 = npm2 - minPm; pm3 = npm3 - minPm;
    if (step >= GUARD) {
      uint byteVal = p0 | (p1 << 2u) | (p2 << 4u) | (p3 << 6u);
      uint tbIdx = uint(step - GUARD); uint sub = tbIdx & 3u;
      if (sub == 0u) tbWord = byteVal; else tbWord |= (byteVal << (sub * 8u));
      if (sub == 3u) shTb[tbIdx >> 2u][lid] = tbWord;
    }
    if (q < 68u) { ++q; symIdx += 12; }
    else {
      q = 0u; ++dataSeg;
      if (dataSeg < 312u) { s0 = (s0 >= 4u) ? (s0 - 4u) : (s0 + 8u); symIdx = fieldBase + int(dataSeg + 1u) * 832 + 4 + int(s0); }
      else { dataSeg = 0u; fieldBase += 260416; s0 = e; symIdx = fieldBase + 836 + int(s0); }
    }
  }
  uint curSt = 0u; float bestPm = pm0;
  if (pm1 < bestPm) { bestPm = pm1; curSt = 1u; }
  if (pm2 < bestPm) { bestPm = pm2; curSt = 2u; }
  if (pm3 < bestPm) { curSt = 3u; }
  uint curW = 0u;
  for (int step = LEN - 1; step >= GUARD; --step) {
    uint tbIdx = uint(step - GUARD); uint sub = tbIdx & 3u;
    if (sub == 3u) tbWord = shTb[tbIdx >> 2u][lid];
    uint byteVal = (tbWord >> (sub * 8u)) & 255u;
    uint info = (byteVal >> (curSt * 2u)) & 3u;
    uint bit0 = info & 1u, bit1 = (info >> 1u) & 1u;
    uint prevSt = ((curSt & 2u) >> 1u) | (bit0 << 1u);
    uint z10 = prevSt ^ ((curSt & 1u) << 1u);
    uint z3 = (bit1 << 2u) | z10;
    if (step >= GUARD && step < GUARD + TILE) {
      uint j = uint(step - GUARD);
      if (coreSymIdx >= 0 && coreSymIdx < int(p.numSyms)) aClean[uint(coreSymIdx)] = 2.0 * float(z3) - 7.0;
      if (p.writeZ3 != 0u) {
        uint nib = j & 7u; curW |= (z3 << (nib * 4u));
        if (nib == 0u) { z3Packed[outBase + (j >> 3u)] = curW; curW = 0u; }
      }
      if (coreQ > 0u) { --coreQ; coreSymIdx -= 12; }
      else {
        coreQ = 68u;
        if (coreDataSeg > 0u) { --coreDataSeg; coreS0 = (coreS0 < 8u) ? (coreS0 + 4u) : (coreS0 - 8u); coreSymIdx = coreFieldBase + int(coreDataSeg + 1u) * 832 + 4 + int(coreS0 + 816u); }
        else { coreDataSeg = 311u; coreFieldBase -= 260416; coreS0 = (e < 8u) ? (e + 4u) : (e - 8u); coreSymIdx = coreFieldBase + 259588 + int(coreS0 + 816u); }
      }
    }
    curSt = prevSt;
  }
}
)glsl";

  constexpr auto devLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

  constexpr uint32_t kMaxSyms = 6000000u;
  constexpr uint32_t kMaxTilesPerBranch = 7200u;
  constexpr uint32_t kMaxVitThreads = 12u * kMaxTilesPerBranch;

  blah2::Buffer yEqDev(ctx, uint64_t(kMaxSyms) * 4u, devLocal);
  blah2::Buffer aCleanBase(ctx, uint64_t(kMaxSyms) * 4u, devLocal);
  blah2::Buffer aCleanCert(ctx, uint64_t(kMaxSyms) * 4u, devLocal);
  blah2::Buffer z3Base(ctx, uint64_t(kMaxVitThreads) * 8u * 4u, devLocal);
  blah2::Buffer z3Cert(ctx, uint64_t(kMaxVitThreads) * 8u * 4u, devLocal);
  blah2::Buffer dummySync(ctx, 1408u * 4u, devLocal);
  blah2::Buffer dummyMer(ctx, 64u * 16u, devLocal);
  blah2::Buffer certBuf(ctx, (16ull + kMaxVitThreads) * 4u, devLocal);
  blah2::AtscRemodStage::IndirectDispatchBuffer indBuf(ctx);
  blah2::Buffer stageHost(ctx, uint64_t(kMaxSyms) * 4u, hostVis, hostPref);
  blah2::Buffer z3Host0(ctx, uint64_t(kMaxVitThreads) * 8u * 4u, hostVis, hostPref);
  blah2::Buffer z3Host1(ctx, uint64_t(kMaxVitThreads) * 8u * 4u, hostVis, hostPref);
  blah2::Buffer certHost(ctx, 32u, hostVis, hostPref);

  blah2::Kernel baseK0(ctx, blah2::gpu_atsc_remod::kTiledViterbiShader.c_str(),
                       {&yEqDev, &aCleanBase, &z3Base, &dummySync, &dummyMer}, sizeof(ViterbiPushLocal));
  blah2::Kernel baseK1(ctx, blah2::gpu_atsc_remod::kTiledViterbiLdsShader.c_str(),
                       {&yEqDev, &aCleanBase, &z3Base, &dummySync, &dummyMer}, sizeof(ViterbiPushLocal));
  blah2::Kernel singlePassK(ctx, kSinglePassCertBenchShader.c_str(),
                            {&yEqDev, &aCleanCert, &z3Cert, &dummySync, &dummyMer}, sizeof(ViterbiPushLocal));
  blah2::Kernel certK(ctx, blah2::gpu_atsc_remod::kTiledViterbiCertShader.c_str(),
                      {&yEqDev, &aCleanCert, &z3Cert, &certBuf}, sizeof(ViterbiPushLocal));
  blah2::Kernel fbK0(ctx, blah2::gpu_atsc_remod::kTiledViterbiFallbackShader.c_str(),
                     {&yEqDev, &aCleanCert, &z3Cert, &certBuf}, sizeof(ViterbiPushLocal));
  blah2::Kernel fbK1(ctx, blah2::gpu_atsc_remod::kTiledViterbiFallbackLdsShader.c_str(),
                     {&yEqDev, &aCleanCert, &z3Cert, &certBuf}, sizeof(ViterbiPushLocal));

  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = ctx.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1u;
  blah2::check(vkAllocateCommandBuffers(ctx.device, &ai, &cmd), "cert test cmd alloc");

  auto submitAndWait = [&](const char* label) {
    blah2::check(vkEndCommandBuffer(cmd), label);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1u; si.pCommandBuffers = &cmd;
    blah2::check(vkQueueSubmit(ctx.queue, 1u, &si, ctx.fence), label);
    blah2::check(vkWaitForFences(ctx.device, 1u, &ctx.fence, VK_TRUE, UINT64_MAX), label);
    blah2::check(vkResetFences(ctx.device, 1u, &ctx.fence), label);
  };
  auto beginOne = [&]() {
    blah2::check(vkResetCommandBuffer(cmd, 0u), "cert test cmd reset");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    blah2::check(vkBeginCommandBuffer(cmd, &bi), "cert test cmd begin");
  };
  auto barrier = [&](VkPipelineStageFlags s, VkAccessFlags sa, VkPipelineStageFlags d, VkAccessFlags da) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, sa, da};
    vkCmdPipelineBarrier(cmd, s, d, 0u, 1u, &mb, 0u, nullptr, 0u, nullptr);
  };
  auto bindAndDispatch = [&](blah2::Kernel& k, const ViterbiPushLocal& push, uint32_t wgs) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.layout, 0u, 1u, &k.set, 0u, nullptr);
    vkCmdPushConstants(cmd, k.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);
    const uint32_t x = std::min(wgs, 65535u);
    vkCmdDispatch(cmd, x, (wgs + x - 1u) / x, 1u);
  };
  auto bindAndDispatchIndirect = [&](blah2::Kernel& k, const ViterbiPushLocal& push) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.layout, 0u, 1u, &k.set, 0u, nullptr);
    vkCmdPushConstants(cmd, k.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);
    vkCmdDispatchIndirect(cmd, indBuf.handle, 0u);
  };

  struct CaseResult {
    uint32_t totalTiles = 0u;
    uint32_t failTiles = 0u;
    uint32_t failG32 = 0u;
    uint32_t totalG32 = 0u;
    uint32_t failG64 = 0u;
    uint32_t totalG64 = 0u;
    std::vector<float> aClean;
    std::vector<uint32_t> z3;
  };

  auto runCompare = [&](const std::vector<float>& yEq, int32_t fs0, int32_t mMin,
                        uint32_t tilesPerBranch, bool ldsOpt, const char* tag) -> CaseResult {
    const uint32_t numSyms = static_cast<uint32_t>(yEq.size());
    const uint32_t totalVit = 12u * tilesPerBranch;
    const uint32_t wgs = (totalVit + 63u) / 64u;
    const uint64_t symBytes = uint64_t(numSyms) * 4u;
    const uint64_t z3Bytes = uint64_t(totalVit) * 8u * 4u;
    ViterbiPushLocal push{totalVit, 0u, numSyms, fs0, mMin, tilesPerBranch, 0u, 1u};

    // Upload yEq and clear outputs with distinct sentinels to catch missed/OOB writes.
    std::memcpy(stageHost.mapped, yEq.data(), symBytes);
    stageHost.flush(0u, symBytes);
    beginOne();
    VkBufferCopy upCp{0u, 0u, symBytes};
    vkCmdCopyBuffer(cmd, stageHost.handle, yEqDev.handle, 1u, &upCp);
    const uint32_t sentinelF = 0xc2c60000u; // -99.0f
    vkCmdFillBuffer(cmd, aCleanBase.handle, 0u, symBytes, sentinelF);
    vkCmdFillBuffer(cmd, aCleanCert.handle, 0u, symBytes, sentinelF);
    vkCmdFillBuffer(cmd, z3Base.handle, 0u, z3Bytes, 0xA5A5A5A5u);
    vkCmdFillBuffer(cmd, z3Cert.handle, 0u, z3Bytes, 0xA5A5A5A5u);
    static constexpr std::array<uint32_t, 8> kInit{0u, 0u, 0u, 1u, 1u, 0u, 0u, 0u};
    vkCmdUpdateBuffer(cmd, certBuf.handle, 0u, sizeof(kInit), kInit.data());
    barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    // Baseline ACS
    bindAndDispatch(ldsOpt ? baseK1 : baseK0, push, wgs);
    // Certified Pass 1 -> Indirect Copy -> Pass 2 Compact Fallback ACS
    bindAndDispatch(certK, push, wgs);
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferCopy indCp{8u, 0u, 12u};
    vkCmdCopyBuffer(cmd, certBuf.handle, indBuf.handle, 1u, &indCp);
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    bindAndDispatchIndirect(ldsOpt ? fbK1 : fbK0, push);
    barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

    VkBufferCopy z3Cp{0u, 0u, z3Bytes};
    vkCmdCopyBuffer(cmd, z3Base.handle, z3Host0.handle, 1u, &z3Cp);
    vkCmdCopyBuffer(cmd, z3Cert.handle, z3Host1.handle, 1u, &z3Cp);
    VkBufferCopy cCp{0u, 0u, 32u};
    vkCmdCopyBuffer(cmd, certBuf.handle, certHost.handle, 1u, &cCp);
    barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    submitAndWait(tag);

    z3Host0.invalidate(0u, z3Bytes);
    z3Host1.invalidate(0u, z3Bytes);
    certHost.invalidate(0u, 32u);
    require(std::memcmp(z3Host0.mapped, z3Host1.mapped, z3Bytes) == 0,
            std::string("z3Packed bit-for-bit mismatch in ") + tag + (ldsOpt ? " (LDS=1)" : " (LDS=0)"));

    // Read back aCleanBase and aCleanCert sequentially via stageHost
    std::vector<float> aBase(numSyms), aCert(numSyms);
    auto readAClean = [&](blah2::Buffer& src, std::vector<float>& dst) {
      beginOne();
      VkBufferCopy cp{0u, 0u, symBytes};
      vkCmdCopyBuffer(cmd, src.handle, stageHost.handle, 1u, &cp);
      barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
      submitAndWait("readAClean");
      stageHost.invalidate(0u, symBytes);
      std::memcpy(dst.data(), stageHost.mapped, symBytes);
    };
    readAClean(aCleanBase, aBase);
    readAClean(aCleanCert, aCert);
    require(std::memcmp(aBase.data(), aCert.data(), symBytes) == 0,
            std::string("aClean bit-for-bit mismatch in ") + tag + (ldsOpt ? " (LDS=1)" : " (LDS=0)"));

    CaseResult res{};
    const auto* cd = static_cast<const uint32_t*>(certHost.mapped);
    res.totalTiles = totalVit;
    res.failTiles = cd[0u];
    res.failG64 = cd[5u];
    res.failG32 = cd[6u];
    res.totalG64 = (totalVit + 63u) / 64u;
    res.totalG32 = (totalVit + 31u) / 32u;
    res.aClean = std::move(aCert);
    res.z3.resize(totalVit * 8u);
    std::memcpy(res.z3.data(), z3Host1.mapped, z3Bytes);
    return res;
  };

  // Helper: populate legal A/53 trellis-coded symbols for all 12 branches across [mMin-16 .. mMin+tiles*64+15].
  auto makeLegalStream = [&](uint32_t numSyms, int32_t fs0, int32_t mMin,
                             uint32_t tilesPerBranch, uint64_t seed) {
    std::vector<float> y(numSyms, 0.0f);
    std::mt19937_64 rng(seed);
    const int32_t mLo = mMin - 16;
    const int32_t mHi = mMin + int32_t(tilesPerBranch) * 64 + 16;
    const std::size_t len = static_cast<std::size_t>(mHi - mLo);
    for (uint32_t e = 0u; e < 12u; ++e) {
      std::vector<uint8_t> b(len + 2u);
      for (auto& bit : b) bit = static_cast<uint8_t>(rng() & 1u);
      for (std::size_t k = 0u; k < len; ++k) {
        const uint8_t z2 = static_cast<uint8_t>(rng() & 1u);
        const uint8_t a = b[k] ^ b[k + 2u];
        const uint8_t h = static_cast<uint8_t>((z2 << 2u) | (a << 1u) | b[k + 1u]);
        const int32_t sIdx = atscSymIdx(fs0, mLo + int32_t(k), e);
        if (sIdx >= 0 && sIdx < int32_t(numSyms)) {
          y[static_cast<std::size_t>(sIdx)] = 2.0f * float(h) - 7.0f;
        }
      }
    }
    return y;
  };

  std::cout << "[TEST 6: Direct GPU Certified Viterbi Kernel Verification (Bit-for-Bit vs ACS)]\n";

  // 6A: Clean AWGN sweep (19..36 dB) on 6,144 interior tiles, both LDS=0 and LDS=1
  {
    const int32_t fs0 = 10000;
    const int32_t mMin = 64; // mStart = 48 -> all 96 steps strictly inside [0..numSyms)
    const uint32_t tilesPerBranch = 512u;
    const uint32_t numSyms = 600000u;
    const auto clean = makeLegalStream(numSyms, fs0, mMin, tilesPerBranch, 0xC3A701ull);
    std::mt19937_64 rng(0xA75C2026ull);
    std::normal_distribution<double> nd(0.0, 1.0);
    std::cout << "  6A AWGN sweep (6144 interior tiles, bit-for-bit verified for LDS=0 & LDS=1):\n";
    for (double merDb : {19.0, 23.0, 24.0, 25.0, 26.0, 27.0, 32.0, 36.0}) {
      const double sigma = std::sqrt(21.0 * std::pow(10.0, -merDb / 10.0));
      std::vector<float> noisy = clean;
      for (float& v : noisy) v = static_cast<float>(double(v) + sigma * nd(rng));
      const auto r0 = runCompare(noisy, fs0, mMin, tilesPerBranch, false, "AWGN");
      const auto r1 = runCompare(noisy, fs0, mMin, tilesPerBranch, true, "AWGN");
      require(r0.failTiles == r1.failTiles, "AWGN failTiles mismatch between LDS=0 and LDS=1");
      if (merDb >= 32.0) {
        require(r0.failTiles == 0u, "32/36 dB AWGN should certify 100% of interior tiles (exercising indirectX=0)");
      }
      const uint32_t acc = r0.totalTiles - r0.failTiles;
      std::cout << std::fixed << std::setprecision(2)
                << "    " << std::setw(4) << merDb << " dB: certified=" << acc << "/" << r0.totalTiles
                << " (" << (100.0 * double(acc) / double(r0.totalTiles)) << "%)"
                << " | fail_grp32=" << r0.failG32 << "/" << r0.totalG32
                << " (" << (100.0 * double(r0.failG32) / double(r0.totalG32)) << "%)"
                << " | fail_grp64=" << r0.failG64 << "/" << r0.totalG64
                << " (" << (100.0 * double(r0.failG64) / double(r0.totalG64)) << "%)\n";
    }
  }

  // 6B: Single-symbol displaced -7 -> -5.99 burst (MUST NOT falsely certify, MUST recover -7.0f!)
  {
    const int32_t fs0 = 10000;
    const int32_t mMin = 64;
    const uint32_t tilesPerBranch = 32u;
    const uint32_t numSyms = 60000u;
    std::vector<float> y(numSyms, -7.0f);
    // Displace core step 48 of tile=5, branch e=3 (core m = mMin + 5*64 + 32 = 416)
    const int32_t burstM = mMin + 5 * 64 + 32;
    const int32_t burstIdx = atscSymIdx(fs0, burstM, 3u);
    require(burstIdx >= 0 && burstIdx < int32_t(numSyms), "6B burst index out of range");
    y[static_cast<std::size_t>(burstIdx)] = -5.99f;
    const auto r = runCompare(y, fs0, mMin, tilesPerBranch, false, "6B single-symbol -7->-5.99 burst");
    require(r.failTiles == 1u, "6B displaced -5.99 tile MUST fail certification (expected failTiles=1, got " + std::to_string(r.failTiles) + ")");
    require(r.aClean[static_cast<std::size_t>(burstIdx)] == -7.0f,
            "6B Viterbi MUST recover -7.0f (not hard-sliced -5.0f!)");
    std::cout << "  [PASS] 6B single-symbol burst (-7 -> -5.99): rejected from cert (failTiles=1/"
              << r.totalTiles << "), recovered exact -7.0f bit-for-bit!\n";
  }

  // 6C: 3-step burst uniform(-3, 3) on steps 43..45 of every tile
  {
    const int32_t fs0 = 10000;
    const int32_t mMin = 64;
    const uint32_t tilesPerBranch = 256u;
    const uint32_t numSyms = 350000u;
    auto y = makeLegalStream(numSyms, fs0, mMin, tilesPerBranch, 0xB05703ull);
    std::mt19937_64 rng(0xB05704ull);
    std::uniform_real_distribution<float> ud(-3.0f, 3.0f);
    for (uint32_t t = 0u; t < tilesPerBranch; ++t) {
      for (uint32_t e = 0u; e < 12u; ++e) {
        for (int32_t step = 43; step <= 45; ++step) {
          const int32_t m = mMin + int32_t(t) * 64 - 16 + step;
          const int32_t sIdx = atscSymIdx(fs0, m, e);
          if (sIdx >= 0 && sIdx < int32_t(numSyms)) y[static_cast<std::size_t>(sIdx)] += ud(rng);
        }
      }
    }
    const auto r0 = runCompare(y, fs0, mMin, tilesPerBranch, false, "6C 3-step burst");
    const auto r1 = runCompare(y, fs0, mMin, tilesPerBranch, true, "6C 3-step burst");
    require(r0.failTiles == r1.failTiles, "6C failTiles mismatch");
    const uint32_t acc = r0.totalTiles - r0.failTiles;
    std::cout << std::fixed << std::setprecision(2)
              << "  [PASS] 6C 3-step burst: certified=" << acc << "/" << r0.totalTiles
              << " (" << (100.0 * double(acc) / double(r0.totalTiles)) << "%), bit-for-bit identical (LDS=0 & LDS=1)!\n";
  }

  // 6D: Exact guard edge +-(1 - 2^-10), ties +-1.0, just-outside guard, out-of-range, non-finite, trailing-guard fail
  {
    const int32_t fs0 = 10000;
    const int32_t mMin = 64;
    const uint32_t tilesPerBranch = 64u;
    const uint32_t numSyms = 120000u;
    const auto clean = makeLegalStream(numSyms, fs0, mMin, tilesPerBranch, 0x6D6D01ull);

    // Subcase 6D.1: Exact guard edge +-(1 - 2^-10) at EVERY symbol -> 100% certified, 0 mismatches!
    {
      constexpr float kGuard = 1.0f - (1.0f / 1024.0f); // 0.9990234375f
      auto yEdge = clean;
      std::mt19937_64 rng(0x6D6D02ull);
      for (float& v : yEdge) v += ((rng() & 1u) ? kGuard : -kGuard);
      const auto r = runCompare(yEdge, fs0, mMin, tilesPerBranch, false, "6D.1 exact guard edge");
      require(r.failTiles == 0u, "6D.1 exact guard edge +-(1-2^-10) must certify 100% (got failTiles=" + std::to_string(r.failTiles) + ")");
      std::cout << "  [PASS] 6D.1 exact guard edge +-(1 - 2^-10): 100% certified ("
                << r.totalTiles << "/" << r.totalTiles << "), bit-for-bit identical!\n";
    }

    // Subcase 6D.2: Ties, just-outside guard, +-8, Inf, NaN, and trailing-guard failure (step 88)
    {
      auto yBad = clean;
      const float justOutLo = -7.0f + (1.0f - 1.0f / 2048.0f);
      const float justOutHi =  7.0f - (1.0f - 1.0f / 2048.0f);
      const std::vector<float> badVals = {
          -6.0f, -4.0f, -2.0f, 0.0f, 2.0f, 4.0f, 6.0f, -8.0f, 8.0f, -9.5f, 9.5f,
          justOutLo, justOutHi,
          std::numeric_limits<float>::infinity(),
          -std::numeric_limits<float>::infinity(),
          std::numeric_limits<float>::quiet_NaN()
      };
      // Inject each bad value into core step 48 of distinct tiles t = 2 + 2*i (spaced so guards don't overlap)
      uint32_t expectedFails = 0u;
      for (std::size_t i = 0; i < badVals.size(); ++i) {
        const uint32_t t = 2u + 2u * static_cast<uint32_t>(i);
        const int32_t m = mMin + int32_t(t) * 64 + 32; // step 48 (strictly inside core of tile t only)
        const int32_t sIdx = atscSymIdx(fs0, m, 0u);
        yBad[static_cast<std::size_t>(sIdx)] = badVals[i];
        ++expectedFails;
      }
      // Also inject a trailing-guard parity violation at step 88 of tile t=40 (which is ALSO step 24 of tile t=41)
      // so Pass 1 writes core [16..79] of tile 40 then FAILS at step 88, verifying Pass 2 overwrites tile 40 cleanly!
      {
        const int32_t mTrail = mMin + 40 * 64 + 72; // step 88 of tile 40, step 24 of tile 41
        const int32_t sIdx = atscSymIdx(fs0, mTrail, 1u);
        yBad[static_cast<std::size_t>(sIdx)] = (clean[static_cast<std::size_t>(sIdx)] == -7.0f) ? -5.0f : -7.0f;
        expectedFails += 2u; // both tile 40 (trailing guard step 88) and tile 41 (core step 24)
      }
      const auto r0 = runCompare(yBad, fs0, mMin, tilesPerBranch, false, "6D.2 ties/non-finite/trailing-guard");
      const auto r1 = runCompare(yBad, fs0, mMin, tilesPerBranch, true, "6D.2 ties/non-finite/trailing-guard");
      require(r0.failTiles == expectedFails && r1.failTiles == expectedFails,
              "6D.2 expected exactly " + std::to_string(expectedFails) + " rejected tiles, got " + std::to_string(r0.failTiles));
      std::cout << "  [PASS] 6D.2 ties (+-1.0), just-outside guard, +-8, +-Inf, NaN, trailing-guard fail: all "
                << expectedFails << " rejected & bit-for-bit identical (LDS=0 & LDS=1)!\n";
    }
  }

  // 6E: Edge-padded first & last tiles (matching AtscRemodStage mMin/mMax bounds)
  {
    const uint32_t numSyms = 120000u;
    const int32_t fs0 = 12345;
    const int32_t mMin = -(((fs0 / 832) + 2) * 69);
    const int32_t mMax = (((int32_t(numSyms) - fs0) / 832) + 2) * 69;
    const uint32_t tilesPerBranch = static_cast<uint32_t>((mMax - mMin + 63) / 64);
    const auto yEdge = makeLegalStream(numSyms, fs0, mMin, tilesPerBranch, 0x6E6E01ull);

    uint32_t expectedEdgeFails = 0u;
    for (uint32_t t = 0u; t < tilesPerBranch; ++t) {
      for (uint32_t e = 0u; e < 12u; ++e) {
        const int32_t mStart = mMin + int32_t(t) * 64 - 16;
        bool oob = false;
        for (int32_t step = 0; step < 96; ++step) {
          const int32_t sIdx = atscSymIdx(fs0, mStart + step, e);
          if (sIdx < 0 || sIdx >= int32_t(numSyms)) { oob = true; break; }
        }
        if (oob) ++expectedEdgeFails;
      }
    }
    require(expectedEdgeFails > 0u, "6E test must include edge-padded tiles");
    const auto r0 = runCompare(yEdge, fs0, mMin, tilesPerBranch, false, "6E edge-padded tiles");
    const auto r1 = runCompare(yEdge, fs0, mMin, tilesPerBranch, true, "6E edge-padded tiles");
    require(r0.failTiles == expectedEdgeFails && r1.failTiles == expectedEdgeFails,
            "6E expected exactly " + std::to_string(expectedEdgeFails) + " edge-padded rejects, got " + std::to_string(r0.failTiles));
    std::cout << "  [PASS] 6E edge-padded first/last tiles: all " << expectedEdgeFails << "/" << r0.totalTiles
              << " edge-padded tiles rejected, " << (r0.totalTiles - r0.failTiles)
              << " interior tiles certified, bit-for-bit identical!\n";
  }

  // 6G: Full 500 ms scale (~84,000 tiles) isolated GPU timing: Baseline vs Single-Pass vs Two-Pass Compact
  {
    const uint32_t numSyms = 5381119u;
    const int32_t fs0 = 22011;
    const int32_t mMin = -(((fs0 / 832) + 2) * 69);
    const int32_t mMax = (((int32_t(numSyms) - fs0) / 832) + 2) * 69;
    const uint32_t tilesPerBranch = std::min(kMaxTilesPerBranch, static_cast<uint32_t>((mMax - mMin + 63) / 64));
    const uint32_t totalVit = 12u * tilesPerBranch;
    const uint32_t wgs = (totalVit + 63u) / 64u;
    const auto clean500 = makeLegalStream(numSyms, fs0, mMin, tilesPerBranch, 0x500500ull);
    ViterbiPushLocal push{totalVit, 0u, numSyms, fs0, mMin, tilesPerBranch, 0u, 1u};
    std::mt19937_64 rng(0x500501ull);
    std::normal_distribution<double> nd(0.0, 1.0);

    auto timeKernel = [&](auto&& recordFn) -> double {
      // Warmup 2x, measure median of 7 runs
      for (int i = 0; i < 2; ++i) { beginOne(); recordFn(); submitAndWait("bench warmup"); }
      std::vector<double> ms(7u);
      for (int i = 0; i < 7; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        beginOne();
        recordFn();
        submitAndWait("bench iter");
        const auto t1 = std::chrono::steady_clock::now();
        ms[static_cast<std::size_t>(i)] = std::chrono::duration<double, std::milli>(t1 - t0).count();
      }
      std::sort(ms.begin(), ms.end());
      return ms[ms.size() / 2u];
    };

    std::cout << "  6G Isolated 500 ms Viterbi GPU Microbenchmark (" << totalVit
              << " tiles, median of 7 warm dispatches on " << ctx.candidate.properties.deviceName << "):\n"
              << "    MER    | cert%  | fGrp32% | fGrp64% | Base(LDS0) | Base(LDS1) | 1-PassBr  | 2-Pass(L0) | 2-Pass(L1)\n";
    for (double merDb : {19.0, 23.0, 24.0, 25.0, 27.0, 32.0}) {
      const double sigma = std::sqrt(21.0 * std::pow(10.0, -merDb / 10.0));
      std::vector<float> noisy = clean500;
      for (float& v : noisy) v = static_cast<float>(double(v) + sigma * nd(rng));
      const uint64_t symBytes = uint64_t(numSyms) * 4u;
      std::memcpy(stageHost.mapped, noisy.data(), symBytes);
      stageHost.flush(0u, symBytes);
      beginOne();
      VkBufferCopy upCp{0u, 0u, symBytes};
      vkCmdCopyBuffer(cmd, stageHost.handle, yEqDev.handle, 1u, &upCp);
      barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      submitAndWait("bench upload");

      const double tBase0 = timeKernel([&]() { bindAndDispatch(baseK0, push, wgs); });
      const double tBase1 = timeKernel([&]() { bindAndDispatch(baseK1, push, wgs); });
      const double tSingle = timeKernel([&]() { bindAndDispatch(singlePassK, push, wgs); });
      auto runTwoPass = [&](bool lds) {
        static constexpr std::array<uint32_t, 8> kInit{0u, 0u, 0u, 1u, 1u, 0u, 0u, 0u};
        vkCmdUpdateBuffer(cmd, certBuf.handle, 0u, sizeof(kInit), kInit.data());
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        bindAndDispatch(certK, push, wgs);
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferCopy indCp{8u, 0u, 12u};
        vkCmdCopyBuffer(cmd, certBuf.handle, indBuf.handle, 1u, &indCp);
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        bindAndDispatchIndirect(lds ? fbK1 : fbK0, push);
      };
      const double tTwo0 = timeKernel([&]() { runTwoPass(false); });
      const double tTwo1 = timeKernel([&]() { runTwoPass(true); });

      // Read stats from last run
      beginOne();
      VkBufferCopy cCp{0u, 0u, 32u};
      vkCmdCopyBuffer(cmd, certBuf.handle, certHost.handle, 1u, &cCp);
      barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
      submitAndWait("bench read stats");
      certHost.invalidate(0u, 32u);
      const auto* cd = static_cast<const uint32_t*>(certHost.mapped);
      const double certPct = 100.0 * double(totalVit - cd[0u]) / double(totalVit);
      const double g32Pct = 100.0 * double(cd[6u]) / double((totalVit + 31u) / 32u);
      const double g64Pct = 100.0 * double(cd[5u]) / double((totalVit + 63u) / 64u);
      std::cout << std::fixed << std::setprecision(2)
                << "    " << std::setw(4) << merDb << "dB | "
                << std::setw(5) << certPct << "% | "
                << std::setw(6) << g32Pct << "% | "
                << std::setw(6) << g64Pct << "% | "
                << std::setw(7) << tBase0 << " ms | "
                << std::setw(7) << tBase1 << " ms | "
                << std::setw(6) << tSingle << " ms | "
                << std::setw(7) << tTwo0 << " ms | "
                << std::setw(7) << tTwo1 << " ms\n";
    }
  }

  vkFreeCommandBuffers(ctx.device, ctx.pool, 1u, &cmd);
  std::cout << "[PASS] Direct GPU Certified Viterbi kernel suite passed with ZERO mismatches!\n";
}

void testWorkerPool() {
  using Pool = blah2::AtscRemodStage::WorkerPool;
  for (unsigned width : {1u, 2u, 5u, 6u}) {
    Pool pool(width);
    for (unsigned pass = 0; pass < 100; ++pass) {
      for (unsigned n : {0u, 1u, 2u, 24u, 3u, 12u}) {
        std::array<std::atomic<unsigned>, 24> seen{};
        pool.parallelFor(n, [&](unsigned i) { ++seen.at(i); });
        for (unsigned i = 0; i < seen.size(); ++i)
          require(seen[i] == (i < n ? 1u : 0u), "worker batch lost or repeated a task");
      }
    }
    bool caught = false;
    try {
      pool.parallelFor(24, [](unsigned i) { if (i == 2) throw std::range_error("test"); });
    } catch (const std::range_error&) { caught = true; }
    require(caught, "worker error was lost");
    std::atomic<unsigned> count{0};
    pool.parallelFor(8, [&](unsigned) { ++count; });
    require(count == 8, "worker pool failed to recover after a task error");
  }
}

} // namespace

int main(int argc, char** argv) {
  try {
    testWorkerPool();
    if (argc == 2 && std::string(argv[1]) == "--workers-only") return 0;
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
      // A second operation must not corrupt a recorded command before its fence.
      if (::blah2::shippingOptEnabled("VW_OPT_ATSC_DEFER_FINAL", true)) {
        blah2::AtscRemodStage deferred(ctx, rawDev, nSamples, cfg);
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        require(deferred.execute(true, false, &cmd).applied && cmd, "missing deferred command");
        const auto original = cmd;
        bool resetRejected = false, executeRejected = false;
        try { deferred.reset(); } catch (const std::logic_error&) { resetRejected = true; }
        try { deferred.execute(true, false, &cmd); } catch (const std::logic_error&) { executeRejected = true; }
        require(resetRejected && executeRejected && cmd == original, "pending command overwritten");
        deferred.cancelDeferredSubmit();
        deferred.reset();
        require(deferred.execute().applied, "cancelled stage could not resume");
        require(downloadBuffer(ctx, deferred.ambiguityOutputBuffer(), nSamples) == gpuAmbig,
                "cancel/reset changed remodulation");
      }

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

      // Explicit 500 ms CPI bit-for-bit parity check: VW_OPT_VITERBI_CERT=0 vs =1 (both LDS=0 and LDS=1)
      {
        const char* prevCert = std::getenv("VW_OPT_VITERBI_CERT");
        const char* prevLds = std::getenv("VW_OPT_VITERBI_LDS");
        const bool hadCert = (prevCert != nullptr), hadLds = (prevLds != nullptr);
        const std::string prevCertVal = hadCert ? std::string(prevCert) : std::string();
        const std::string prevLdsVal = hadLds ? std::string(prevLds) : std::string();
        auto restoreEnv = [&]() {
          if (hadCert) setenv("VW_OPT_VITERBI_CERT", prevCertVal.c_str(), 1); else unsetenv("VW_OPT_VITERBI_CERT");
          if (hadLds) setenv("VW_OPT_VITERBI_LDS", prevLdsVal.c_str(), 1); else unsetenv("VW_OPT_VITERBI_LDS");
        };
        try {
          setenv("VW_OPT_VITERBI_CERT", "0", 1);
          setenv("VW_OPT_VITERBI_LDS", "0", 1);
          blah2::AtscRemodStage stBase(ctx, rawDev, n500, cfg);
          const auto mBase0 = stBase.execute();
          const auto mBase = stBase.execute();
          const auto tBase = stBase.lastTimings();
          const auto cBase = downloadBuffer(ctx, stBase.clutterOutputBuffer(), n500);
          const auto aBase = downloadBuffer(ctx, stBase.ambiguityOutputBuffer(), n500);
          require(mBase0.applied && mBase.applied, "500 ms baseline cert=0 failed");

          for (int ldsMode : {0, 1}) {
            setenv("VW_OPT_VITERBI_CERT", "1", 1);
            setenv("VW_OPT_VITERBI_LDS", ldsMode ? "1" : "0", 1);
            blah2::AtscRemodStage stCert(ctx, rawDev, n500, cfg);
            const auto mCert0 = stCert.execute();
            const auto mCert = stCert.execute();
            const auto tCert = stCert.lastTimings();
            const auto cCert = downloadBuffer(ctx, stCert.clutterOutputBuffer(), n500);
            const auto aCert = downloadBuffer(ctx, stCert.ambiguityOutputBuffer(), n500);
            const auto vStat = stCert.lastViterbiCertStats();
            require(mCert0.applied && mCert.applied, "500 ms cert=1 failed");
            require(mBase.rsTotalSegments == mCert.rsTotalSegments &&
                    mBase.rsCorrectedSegments == mCert.rsCorrectedSegments &&
                    mBase.rsUncorrectedSegments == mCert.rsUncorrectedSegments &&
                    mBase.rsCorrectedBytes == mCert.rsCorrectedBytes &&
                    mBase.fieldSyncCount == mCert.fieldSyncCount &&
                    mBase.postEqualizerMerDb == mCert.postEqualizerMerDb &&
                    mBase.remodCorrelation == mCert.remodCorrelation &&
                    mBase.estimatedSer == mCert.estimatedSer &&
                    mBase.cfoHz == mCert.cfoHz &&
                    mBase.symbolClockOffsetPpm == mCert.symbolClockOffsetPpm,
                    "500 ms VW_OPT_VITERBI_CERT=1 metrics/RS/sync differ from CERT=0");
            require(std::memcmp(cBase.data(), cCert.data(), cBase.size() * sizeof(Complex)) == 0,
                    "500 ms VW_OPT_VITERBI_CERT=1 clutterOut differs bitwise from CERT=0");
            require(std::memcmp(aBase.data(), aCert.data(), aBase.size() * sizeof(Complex)) == 0,
                    "500 ms VW_OPT_VITERBI_CERT=1 ambigOut differs bitwise from CERT=0");
            const double pct = vStat.totalTiles ? (100.0 * double(vStat.acceptedTiles) / double(vStat.totalTiles)) : 0.0;
            const double g32 = vStat.totalGroups32 ? (100.0 * double(vStat.fallbackGroups32) / double(vStat.totalGroups32)) : 0.0;
            const double g64 = vStat.totalGroups64 ? (100.0 * double(vStat.fallbackGroups64) / double(vStat.totalGroups64)) : 0.0;
            std::cout << std::fixed << std::setprecision(2)
                      << "[PASS] 500 ms CPI VW_OPT_VITERBI_CERT=1 (LDS=" << ldsMode
                      << ", kernel=" << stCert.viterbiActiveKernelName() << ") bit-for-bit identical: "
                      << "cert=" << vStat.acceptedTiles << "/" << vStat.totalTiles << " (" << pct
                      << "%), fGrp32=" << g32 << "%, fGrp64=" << g64
                      << "%, warm wall=" << tCert.totalMs << " ms (base " << tBase.totalMs
                      << " ms), ibdfe+vit=" << tCert.ibdfeViterbiMs << " ms (base " << tBase.ibdfeViterbiMs << " ms)\n";
          }
          restoreEnv();
        } catch (...) {
          restoreEnv();
          throw;
        }
      }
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

      // Explicit bit-for-bit Viterbi LDS optimization parity check (VW_OPT_VITERBI_LDS=0 vs 1)
      // on the same heavy RS(207,187) correction workload.
      {
        const char* prevLds = std::getenv("VW_OPT_VITERBI_LDS");
        const bool hadPrevLds = (prevLds != nullptr);
        const std::string prevLdsVal = hadPrevLds ? std::string(prevLds) : std::string();
        auto restoreEnv = [&]() {
          if (hadPrevLds) setenv("VW_OPT_VITERBI_LDS", prevLdsVal.c_str(), 1);
          else unsetenv("VW_OPT_VITERBI_LDS");
        };
        try {
          setenv("VW_OPT_VITERBI_LDS", "0", 1);
          blah2::AtscRemodStage stage0(ctx, rawDev, nHeavy, cfg);
          const auto m0 = stage0.execute();
          const auto c0 = downloadBuffer(ctx, stage0.clutterOutputBuffer(), nHeavy);
          const auto a0 = downloadBuffer(ctx, stage0.ambiguityOutputBuffer(), nHeavy);

          setenv("VW_OPT_VITERBI_LDS", "1", 1);
          blah2::AtscRemodStage stage1(ctx, rawDev, nHeavy, cfg);
          const auto m1 = stage1.execute();
          const auto c1 = downloadBuffer(ctx, stage1.clutterOutputBuffer(), nHeavy);
          const auto a1 = downloadBuffer(ctx, stage1.ambiguityOutputBuffer(), nHeavy);
          restoreEnv();

          require(m0.applied == m1.applied && m0.locked == m1.locked &&
                  m0.rsTotalSegments == m1.rsTotalSegments &&
                  m0.rsCorrectedSegments == m1.rsCorrectedSegments &&
                  m0.rsUncorrectedSegments == m1.rsUncorrectedSegments &&
                  m0.rsCorrectedBytes == m1.rsCorrectedBytes &&
                  m0.postEqualizerMerDb == m1.postEqualizerMerDb &&
                  m0.remodCorrelation == m1.remodCorrelation,
                  "VW_OPT_VITERBI_LDS metrics/RS counts differ from default Viterbi");
          require(c0.size() == c1.size() &&
                  std::memcmp(c0.data(), c1.data(), c0.size() * sizeof(Complex)) == 0,
                  "VW_OPT_VITERBI_LDS clutter output differs bitwise from default Viterbi");
          require(a0.size() == a1.size() &&
                  std::memcmp(a0.data(), a1.data(), a0.size() * sizeof(Complex)) == 0,
                  "VW_OPT_VITERBI_LDS ambiguity output differs bitwise from default Viterbi");
          std::cout << "[PASS] VW_OPT_VITERBI_LDS=1 bit-for-bit identical Viterbi/RS/clutter/ambig outputs\n";

          // Also verify VW_OPT_VITERBI_CERT=0 vs 1 bit-for-bit parity on heavy RS(207,187) workload.
          const char* prevCert3 = std::getenv("VW_OPT_VITERBI_CERT");
          const bool hadCert3 = (prevCert3 != nullptr);
          const std::string prevCert3Val = hadCert3 ? std::string(prevCert3) : std::string();
          try {
            setenv("VW_OPT_VITERBI_LDS", "0", 1);
            setenv("VW_OPT_VITERBI_CERT", "0", 1);
            blah2::AtscRemodStage stageC0(ctx, rawDev, nHeavy, cfg);
            const auto mc0 = stageC0.execute();
            const auto cc0 = downloadBuffer(ctx, stageC0.clutterOutputBuffer(), nHeavy);
            const auto ac0 = downloadBuffer(ctx, stageC0.ambiguityOutputBuffer(), nHeavy);

            setenv("VW_OPT_VITERBI_CERT", "1", 1);
            blah2::AtscRemodStage stageC1(ctx, rawDev, nHeavy, cfg);
            const auto mc1 = stageC1.execute();
            const auto cc1 = downloadBuffer(ctx, stageC1.clutterOutputBuffer(), nHeavy);
            const auto ac1 = downloadBuffer(ctx, stageC1.ambiguityOutputBuffer(), nHeavy);
            if (hadCert3) setenv("VW_OPT_VITERBI_CERT", prevCert3Val.c_str(), 1);
            else unsetenv("VW_OPT_VITERBI_CERT");

            require(mc0.rsTotalSegments == mc1.rsTotalSegments &&
                    mc0.rsCorrectedSegments == mc1.rsCorrectedSegments &&
                    mc0.rsUncorrectedSegments == mc1.rsUncorrectedSegments &&
                    mc0.rsCorrectedBytes == mc1.rsCorrectedBytes &&
                    mc0.postEqualizerMerDb == mc1.postEqualizerMerDb &&
                    mc0.remodCorrelation == mc1.remodCorrelation,
                    "Heavy-RS VW_OPT_VITERBI_CERT=1 metrics/RS counts differ from CERT=0");
            require(std::memcmp(cc0.data(), cc1.data(), cc0.size() * sizeof(Complex)) == 0 &&
                    std::memcmp(ac0.data(), ac1.data(), ac0.size() * sizeof(Complex)) == 0,
                    "Heavy-RS VW_OPT_VITERBI_CERT=1 clutter/ambig outputs differ bitwise from CERT=0");
            std::cout << "[PASS] Heavy-RS VW_OPT_VITERBI_CERT=1 bit-for-bit identical Viterbi/RS/clutter/ambig outputs\n";
          } catch (...) {
            if (hadCert3) setenv("VW_OPT_VITERBI_CERT", prevCert3Val.c_str(), 1);
            else unsetenv("VW_OPT_VITERBI_CERT");
            throw;
          }
        } catch (...) {
          restoreEnv();
          throw;
        }
      }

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

    // -------------------------------------------------------------------------
    // Test 5: PN511 Acquisition Domain & First-Field Backstep Parity
    //         5A: Field 0 at ~10,840 (Field 1 at ~271,256, previously inside GPU
    //             271,996 domain and outside CPU 268,607 domain -> KDKA pub 19/22).
    //         5B: Field 0 at ~4,096 (Field 1 at ~264,512, inside both domains)
    //             with Field 0 attenuated 0.85x so Field 1 wins coarse peak ->
    //             both CPU and GPU must backstep to Field 0 instead of dropping it.
    // -------------------------------------------------------------------------
    {
      const uint32_t nAcq = 983040u; // 160 ms @ 6.144 MS/s (~6.6 fields)
      const auto syms = generateAtsc8VsbFields(9, 0xA75C511Cull);
      const std::vector<MultipathTap> mpAcq = {
          {0.00, std::polar(1.00,  0.00)},
          {2.40, std::polar(0.28, -0.95)},
      };
      struct AcqCase {
        const char* name;
        double fs0Target;
      };
      const AcqCase cases[] = {
          {"5A overhang (fs0~10840, fs1~271256)", 10840.25},
          {"5B shared-overlap backstep (fs0~4096, fs1~264512)", 4096.25},
      };
      AtscFullRemodulator::Config cfg{};
      cfg.sampleRateHz = kRate;
      cfg.blankSyncsInAmbiguityOutput = true;
      cfg.whitenAmbiguityOutput = true;

      blah2::Buffer rawDev(ctx, uint64_t(nAcq) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      blah2::AtscRemodStage gpuStage(ctx, rawDev, nAcq, cfg);

      for (const auto& tc : cases) {
        AtscModulationParams txParams{};
        txParams.sampleRateHz = double(kRate);
        txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 - 1.8e-6);
        txParams.startSymbolOffset = double(kAtscFieldSymbols) - tc.fs0Target;
        txParams.cfoHz = 96.94;
        txParams.complexGain = std::polar(1.0, 0.27);
        txParams.includePilot = true;

        std::vector<Complex> cleanTx;
        modulateAtscSymbolsToBaseband(syms, nAcq, txParams, cleanTx);
        auto rxAcq = applyMultipathChannel(cleanTx, double(kRate), mpAcq, 27.0, 0.05, 0.0, 0x511511u);
        // Slightly attenuate the first 16,000 samples (covering Field 0 PN511) so Field 1's
        // coarse PN511 peak is strictly stronger than Field 0's peak!
        for (std::size_t i = 0; i < 16000u && i < rxAcq.size(); ++i) rxAcq[i] *= 0.85;

        AtscFullRemodulator cpuRemod(cfg);
        std::vector<Complex> cpuClutt, cpuAmbig;
        const auto cpuM = cpuRemod.process(::IqSampleView(rxAcq.data(), rxAcq.size()), cpuClutt, cpuAmbig);
        require(cpuM.applied && cpuM.locked, std::string("CPU ") + tc.name + " failed: " + cpuM.reason);

        gpuStage.reset();
        uploadAndReadback(ctx, rawDev, rxAcq);
        const auto gpuM = gpuStage.execute();
        require(gpuM.applied && gpuM.locked, std::string("GPU ") + tc.name + " failed: " + gpuM.reason);

        const auto gpuClutt = downloadBuffer(ctx, gpuStage.clutterOutputBuffer(), nAcq);
        const auto gpuAmbig = downloadBuffer(ctx, gpuStage.ambiguityOutputBuffer(), nAcq);
        const double corrClutt = complexCorrelation(gpuClutt, cpuClutt, 2048u);
        const double corrAmbig = complexCorrelation(gpuAmbig, cpuAmbig, 2048u);
        const double rmsClutt = relativeRmsDiff(gpuClutt, cpuClutt, 2048u);
        const double rmsAmbig = relativeRmsDiff(gpuAmbig, cpuAmbig, 2048u);
        const double cfoDiff = std::abs(cpuM.cfoHz - gpuM.cfoHz);
        const double merDiff = std::abs(cpuM.postEqualizerMerDb - gpuM.postEqualizerMerDb);
        const double rcorrDiff = std::abs(cpuM.remodCorrelation - gpuM.remodCorrelation);

        std::cout << std::fixed << std::setprecision(6)
                  << "[TEST " << tc.name << "]\n"
                  << "  CPU: cfo=" << cpuM.cfoHz << " MER=" << cpuM.postEqualizerMerDb
                  << " remodCorr=" << cpuM.remodCorrelation << " RS=" << cpuM.rsTotalSegments << "\n"
                  << "  GPU: cfo=" << gpuM.cfoHz << " MER=" << gpuM.postEqualizerMerDb
                  << " remodCorr=" << gpuM.remodCorrelation << " RS=" << gpuM.rsTotalSegments << "\n"
                  << "  Diff: |dcfo|=" << cfoDiff << " Hz, |dMER|=" << merDiff
                  << " dB, |dRemodCorr|=" << rcorrDiff
                  << ", cluttRms=" << rmsClutt << ", ambigRms=" << rmsAmbig << "\n";

        require(cpuM.rsTotalSegments == gpuM.rsTotalSegments && cpuM.rsTotalSegments >= 1560u,
                std::string(tc.name) + ": RS segment count mismatch (Field 0 dropped!)");
        require(cfoDiff < 0.005, std::string(tc.name) + ": CFO parity > 0.005 Hz");
        require(merDiff < 0.15, std::string(tc.name) + ": MER parity > 0.15 dB");
        require(rcorrDiff < 0.005, std::string(tc.name) + ": remodCorrelation parity > 0.005");
        require(corrClutt > 0.9999 && corrAmbig > 0.9999,
                std::string(tc.name) + ": waveform correlation < 0.9999");
        require(rmsClutt < 0.005 && rmsAmbig < 0.005,
                std::string(tc.name) + ": waveform relRms >= 0.5%");
        std::cout << "[PASS] " << tc.name << "\n";
      }

      // Test 5C: High-SCO (+38.4 ppm, ~+10 symbols/field -> +170 symbols by field 17)
      //          Exercises GPU drift-padded batch + sequential recentered refill vs CPU!
      {
        const uint32_t nDrift = 2826240u; // 460 ms @ 6.144 MS/s (~19 fields)
        const auto symsDrift = generateAtsc8VsbFields(22, 0x38403840ull);
        AtscModulationParams txDrift{};
        txDrift.sampleRateHz = double(kRate);
        txDrift.symbolRateHz = kAtscSymbolRateHz * (1.0 + 38.4e-6); // +10 symbols/field!
        txDrift.startSymbolOffset = double(kAtscFieldSymbols) - 1000.25;
        txDrift.cfoHz = 42.5;
        txDrift.complexGain = std::polar(1.0, -0.33);
        txDrift.includePilot = true;

        std::vector<Complex> cleanDrift;
        modulateAtscSymbolsToBaseband(symsDrift, nDrift, txDrift, cleanDrift);
        const auto rxDrift = applyMultipathChannel(cleanDrift, double(kRate), mpAcq, 27.0, 0.05, 0.0, 0x384384u);

        AtscFullRemodulator cpuDrift(cfg);
        std::vector<Complex> cpuDClutt, cpuDAmbig;
        const auto cpuDM = cpuDrift.process(::IqSampleView(rxDrift.data(), rxDrift.size()), cpuDClutt, cpuDAmbig);
        require(cpuDM.applied && cpuDM.locked, "CPU 5C high-SCO drift failed: " + cpuDM.reason);

        blah2::Buffer rawDriftDev(ctx, uint64_t(nDrift) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        uploadAndReadback(ctx, rawDriftDev, rxDrift);
        blah2::AtscRemodStage gpuDrift(ctx, rawDriftDev, nDrift, cfg);
        const auto gpuDM = gpuDrift.execute();
        require(gpuDM.applied && gpuDM.locked, "GPU 5C high-SCO drift failed: " + gpuDM.reason);

        const auto gpuDClutt = downloadBuffer(ctx, gpuDrift.clutterOutputBuffer(), nDrift);
        const auto gpuDAmbig = downloadBuffer(ctx, gpuDrift.ambiguityOutputBuffer(), nDrift);
        const double corrDC = complexCorrelation(gpuDClutt, cpuDClutt, 2048u);
        const double rmsDC = relativeRmsDiff(gpuDClutt, cpuDClutt, 2048u);
        const double rmsDA = relativeRmsDiff(gpuDAmbig, cpuDAmbig, 2048u);
        const double scoDiff = std::abs(cpuDM.symbolClockOffsetPpm - gpuDM.symbolClockOffsetPpm);

        std::cout << std::fixed << std::setprecision(6)
                  << "[TEST 5C high-SCO drift (+38.4 ppm, 19 fields)]\n"
                  << "  CPU: sco=" << cpuDM.symbolClockOffsetPpm << " ppm, fields=" << cpuDM.fieldSyncCount
                  << ", MER=" << cpuDM.postEqualizerMerDb << ", remodCorr=" << cpuDM.remodCorrelation << "\n"
                  << "  GPU: sco=" << gpuDM.symbolClockOffsetPpm << " ppm, fields=" << gpuDM.fieldSyncCount
                  << ", MER=" << gpuDM.postEqualizerMerDb << ", remodCorr=" << gpuDM.remodCorrelation << "\n"
                  << "  Diff: |dSCO|=" << scoDiff << " ppm, cluttRms=" << rmsDC << ", ambigRms=" << rmsDA << "\n";

        require(cpuDM.fieldSyncCount == gpuDM.fieldSyncCount && cpuDM.fieldSyncCount >= 18u,
                "5C high-SCO drift: GPU missed late drifted Field Syncs!");
        require(scoDiff < 0.01, "5C high-SCO drift: SCO parity > 0.01 ppm");
        require(corrDC > 0.9999 && rmsDC < 0.005 && rmsDA < 0.005,
                "5C high-SCO drift: waveform parity degraded");
        std::cout << "[PASS] 5C high-SCO drift (+38.4 ppm, all " << gpuDM.fieldSyncCount << " fields locked identically)\n";
      }

      // Test 5D: Opposite-sign high-SCO drift (-38.4 ppm slower Tx -> +10 nominal symbols/field,
      //          crossing +168 on GPU fixed spacing!) verifying exact refill & CPU<->GPU parity.
      {
        const uint32_t nDrift = 2826240u; // 460 ms @ 6.144 MS/s (20 fields)
        const auto symsDrift = generateAtsc8VsbFields(22, 0x3840D5D5ull);
        AtscModulationParams txDrift{};
        txDrift.sampleRateHz = double(kRate);
        txDrift.symbolRateHz = kAtscSymbolRateHz * (1.0 - 38.4e-6); // slower Tx -> +10 nominal syms/field!
        txDrift.startSymbolOffset = double(kAtscFieldSymbols) - 1000.25;
        txDrift.cfoHz = -42.5;
        txDrift.complexGain = std::polar(1.0, 0.47);
        txDrift.includePilot = true;

        std::vector<Complex> cleanDrift;
        modulateAtscSymbolsToBaseband(symsDrift, nDrift, txDrift, cleanDrift);
        const auto rxDrift = applyMultipathChannel(cleanDrift, double(kRate), mpAcq, 27.0, 0.05, 0.0, 0x3845D5u);

        AtscFullRemodulator cpuDrift(cfg);
        std::vector<Complex> cpuDClutt, cpuDAmbig;
        const auto cpuDM = cpuDrift.process(::IqSampleView(rxDrift.data(), rxDrift.size()), cpuDClutt, cpuDAmbig);
        require(cpuDM.applied && cpuDM.locked, "CPU 5D opposite-sign SCO drift failed: " + cpuDM.reason);

        blah2::Buffer rawDriftDev(ctx, uint64_t(nDrift) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        uploadAndReadback(ctx, rawDriftDev, rxDrift);
        blah2::AtscRemodStage gpuDrift(ctx, rawDriftDev, nDrift, cfg);
        const auto gpuDM = gpuDrift.execute();
        require(gpuDM.applied && gpuDM.locked, "GPU 5D opposite-sign SCO drift failed: " + gpuDM.reason);

        const auto gpuDClutt = downloadBuffer(ctx, gpuDrift.clutterOutputBuffer(), nDrift);
        const auto gpuDAmbig = downloadBuffer(ctx, gpuDrift.ambiguityOutputBuffer(), nDrift);
        const double corrDC = complexCorrelation(gpuDClutt, cpuDClutt, 2048u);
        const double rmsDC = relativeRmsDiff(gpuDClutt, cpuDClutt, 2048u);
        const double rmsDA = relativeRmsDiff(gpuDAmbig, cpuDAmbig, 2048u);
        const double scoDiff = std::abs(cpuDM.symbolClockOffsetPpm - gpuDM.symbolClockOffsetPpm);

        std::cout << std::fixed << std::setprecision(6)
                  << "[TEST 5D opposite-sign high-SCO drift (-38.4 ppm, 20 fields)]\n"
                  << "  CPU: sco=" << cpuDM.symbolClockOffsetPpm << " ppm, fields=" << cpuDM.fieldSyncCount
                  << ", MER=" << cpuDM.postEqualizerMerDb << ", remodCorr=" << cpuDM.remodCorrelation << "\n"
                  << "  GPU: sco=" << gpuDM.symbolClockOffsetPpm << " ppm, fields=" << gpuDM.fieldSyncCount
                  << ", MER=" << gpuDM.postEqualizerMerDb << ", remodCorr=" << gpuDM.remodCorrelation << "\n"
                  << "  Diff: |dSCO|=" << scoDiff << " ppm, cluttRms=" << rmsDC << ", ambigRms=" << rmsDA << "\n";

        require(cpuDM.fieldSyncCount == 20u && gpuDM.fieldSyncCount == 20u,
                "5D opposite-sign SCO drift: expected 20 locked fields on both CPU and GPU!");
        require(std::abs(gpuDM.symbolClockOffsetPpm - (-38.4)) < 0.05,
                "5D opposite-sign SCO drift: measured SCO deviated from -38.4 ppm");
        require(scoDiff < 1e-4, "5D opposite-sign SCO drift: |dSCO| >= 1e-4 ppm");
        require(corrDC > 0.9999 && rmsDC < 1e-4 && rmsDA < 1e-4,
                "5D opposite-sign SCO drift: waveform parity >= 1e-4 RMS");
        std::cout << "[PASS] 5D opposite-sign high-SCO drift (-38.4 ppm, all " << gpuDM.fieldSyncCount
                  << " fields locked identically)\n";
      }

      // Test 5E: Direct full-span remodCorrelation gate regression test.
      //          Corrupt outer blocks ([72%..100%) of a 160 ms CPI, outside the centered 32 eqBlocks)
      //          while keeping the centered 32 blocks and acquisition head 100% intact.
      //          Both CPU and GPU must drop remodCorrelation sharply and reject identically!
      {
        const uint32_t nGate = 983040u; // 160 ms @ 6.144 MS/s (~112 eqBlocks; centered 32 = [40..71])
        const auto symsGate = generateAtsc8VsbFields(9, 0x5E5E5E5Eull);
        AtscModulationParams txGate{};
        txGate.sampleRateHz = double(kRate);
        txGate.symbolRateHz = kAtscSymbolRateHz * (1.0 + 1.2e-6);
        txGate.startSymbolOffset = 12345.5;
        txGate.cfoHz = 64.25;
        txGate.complexGain = std::polar(1.0, -0.55);
        txGate.includePilot = true;

        std::vector<Complex> cleanGate;
        modulateAtscSymbolsToBaseband(symsGate, nGate, txGate, cleanGate);
        const auto rxClean = applyMultipathChannel(cleanGate, double(kRate), mpAcq, 27.0, 0.05, 0.0, 0x5E5E01u);

        auto rxOuterCorrupt = rxClean;
        const std::size_t corruptStart = (std::size_t(nGate) * 70u) / 100u; // strictly beyond centered 32 blocks [~36%..64%]
        std::mt19937_64 rngCorrupt(0x5E5E02ull);
        std::normal_distribution<double> ndCorrupt(0.0, 0.05 * 4.0 / std::sqrt(2.0));
        for (std::size_t i = corruptStart; i < nGate; ++i) {
          rxOuterCorrupt[i] = {ndCorrupt(rngCorrupt), ndCorrupt(rngCorrupt)};
        }

        AtscFullRemodulator::Config gateCfg{};
        gateCfg.sampleRateHz = kRate;
        gateCfg.minimumMerDb = -30.0; // Isolate the remodCorrelation gate directly
        gateCfg.holdMinimumMerDb = -30.0;

        AtscFullRemodulator cpuGate(gateCfg);
        std::vector<Complex> cpuGClutt, cpuGAmbig;
        const auto cpuCleanM = cpuGate.process(::IqSampleView(rxClean.data(), rxClean.size()), cpuGClutt, cpuGAmbig);
        require(cpuCleanM.applied && cpuCleanM.remodCorrelation > 0.995,
                "5E clean CPU baseline failed");
        cpuGate.reset();
        const auto cpuCorruptM = cpuGate.process(
            ::IqSampleView(rxOuterCorrupt.data(), rxOuterCorrupt.size()), cpuGClutt, cpuGAmbig);

        blah2::Buffer rawGateDev(ctx, uint64_t(nGate) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        blah2::AtscRemodStage gpuGate(ctx, rawGateDev, nGate, gateCfg);
        uploadAndReadback(ctx, rawGateDev, rxClean);
        const auto gpuCleanM = gpuGate.execute();
        require(gpuCleanM.applied && gpuCleanM.remodCorrelation > 0.995,
                "5E clean GPU baseline failed");
        gpuGate.reset();
        uploadAndReadback(ctx, rawGateDev, rxOuterCorrupt);
        const auto gpuCorruptM = gpuGate.execute();

        const double corrDiff = std::abs(cpuCorruptM.remodCorrelation - gpuCorruptM.remodCorrelation);
        std::cout << std::fixed << std::setprecision(6)
                  << "[TEST 5E full-span remodCorrelation gate (outer [70%..100%) corrupted, center 32 blocks intact)]\n"
                  << "  Clean   remodCorr: CPU=" << cpuCleanM.remodCorrelation << ", GPU=" << gpuCleanM.remodCorrelation << "\n"
                  << "  Corrupt remodCorr: CPU=" << cpuCorruptM.remodCorrelation << " (reason=" << cpuCorruptM.reason
                  << "), GPU=" << gpuCorruptM.remodCorrelation << " (reason=" << gpuCorruptM.reason
                  << "), |diff|=" << corrDiff << "\n";

        require(!cpuCorruptM.applied && cpuCorruptM.reason == "remod_correlation_below_threshold",
                "5E CPU must reject outer-block corruption via remod_correlation_below_threshold (got " + cpuCorruptM.reason + ")");
        require(!gpuCorruptM.applied && gpuCorruptM.reason == "remod_correlation_below_threshold",
                "5E GPU must reject outer-block corruption via remod_correlation_below_threshold (got " + gpuCorruptM.reason + ")");
        require(cpuCorruptM.remodCorrelation < 0.78 && gpuCorruptM.remodCorrelation < 0.78,
                "5E outer-block corruption did not drop full-span remodCorrelation below 0.78!");
        require(corrDiff < 0.005, "5E CPU vs GPU full-span remodCorrelation mismatch >= 0.005");
        std::cout << "[PASS] 5E full-span remodCorrelation gate drops and rejects identically on CPU & GPU\n";
      }

      // -----------------------------------------------------------------------
      // Test 6: Explicit VW_OPT_ATSC_SHARED_FWD=0 vs 1 parity check
      //         Covers partial edge blocks (left halo + trailing partial block),
      //         unblanked vs blanked+whitened Stage 7 paths (verifying blanked
      //         pass never reuses unblanked paired spectra), and fail-closed
      //         remodCorrelation gate parity!
      // -----------------------------------------------------------------------
      {
        const char* prevShared = std::getenv("VW_OPT_ATSC_SHARED_FWD");
        const bool hadPrevShared = (prevShared != nullptr);
        const std::string prevSharedVal = hadPrevShared ? std::string(prevShared) : std::string();
        auto restoreSharedEnv = [&]() {
          if (hadPrevShared) setenv("VW_OPT_ATSC_SHARED_FWD", prevSharedVal.c_str(), 1);
          else unsetenv("VW_OPT_ATSC_SHARED_FWD");
        };
        try {
          // Use a non-multiple-of-15360 symbol count so both block 0 (left halo) and
          // the trailing block(s) are partial edge blocks, plus odd eqBlocks parity!
          const uint32_t nPar = 507904u; // ~82.67 ms -> ~889,670 symbols (~58 eqBlocks, trailing partial block!)
          const auto symsPar = generateAtsc8VsbFields(6, 0x5A7EF00Dull);
          AtscModulationParams txPar{};
          txPar.sampleRateHz = double(kRate);
          txPar.symbolRateHz = kAtscSymbolRateHz * (1.0 + 3.1e-6);
          txPar.startSymbolOffset = 11234.45;
          txPar.cfoHz = 73.25;
          txPar.complexGain = std::polar(1.0, 0.51);
          txPar.includePilot = true;

          std::vector<Complex> cleanPar;
          modulateAtscSymbolsToBaseband(symsPar, nPar, txPar, cleanPar);
          const auto rxPar = applyMultipathChannel(
              cleanPar, double(kRate), mpAcq, 23.0, 0.06, -0.30, 0x606060u);

          blah2::Buffer rawParDev(ctx, uint64_t(nPar) * 16u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
          uploadAndReadback(ctx, rawParDev, rxPar);

          auto checkSharedPair = [&](const char* label, bool blankSyncs, bool whiten) {
            AtscFullRemodulator::Config pCfg{};
            pCfg.sampleRateHz = kRate;
            pCfg.blankSyncsInAmbiguityOutput = blankSyncs;
            pCfg.whitenAmbiguityOutput = whiten;

            setenv("VW_OPT_ATSC_SHARED_FWD", "0", 1);
            blah2::AtscRemodStage st0(ctx, rawParDev, nPar, pCfg);
            const auto m0 = st0.execute();
            const auto c0 = downloadBuffer(ctx, st0.clutterOutputBuffer(), nPar);
            const auto a0 = downloadBuffer(ctx, st0.ambiguityOutputBuffer(), nPar);

            setenv("VW_OPT_ATSC_SHARED_FWD", "1", 1);
            blah2::AtscRemodStage st1(ctx, rawParDev, nPar, pCfg);
            const auto m1 = st1.execute();
            const auto c1 = downloadBuffer(ctx, st1.clutterOutputBuffer(), nPar);
            const auto a1 = downloadBuffer(ctx, st1.ambiguityOutputBuffer(), nPar);

            const double dCorr = std::abs(m0.remodCorrelation - m1.remodCorrelation);
            const double dMer = std::abs(m0.postEqualizerMerDb - m1.postEqualizerMerDb);
            const double rmsC = relativeRmsDiff(c0, c1, 0u);
            const double rmsA = relativeRmsDiff(a0, a1, 0u);
            const bool bitEqC = (c0.size() == c1.size() &&
                                 std::memcmp(c0.data(), c1.data(), c0.size() * sizeof(Complex)) == 0);
            const bool bitEqA = (a0.size() == a1.size() &&
                                 std::memcmp(a0.data(), a1.data(), a0.size() * sizeof(Complex)) == 0);
            std::cout << std::fixed << std::setprecision(8)
                      << "[TEST 6 " << label << "]\n"
                      << "  remodCorr0=" << m0.remodCorrelation << " remodCorr1=" << m1.remodCorrelation
                      << " |dCorr|=" << dCorr << " |dMer|=" << dMer
                      << " cluttBitEq=" << bitEqC << " (rms=" << rmsC
                      << ") ambigBitEq=" << bitEqA << " (rms=" << rmsA << ")\n";
            require(m0.applied && m1.applied && m0.locked && m1.locked && m0.reason == m1.reason,
                    std::string(label) + ": lock/applied/reason mismatch under VW_OPT_ATSC_SHARED_FWD");
            require(m0.rsTotalSegments == m1.rsTotalSegments &&
                    m0.rsCorrectedSegments == m1.rsCorrectedSegments &&
                    m0.rsUncorrectedSegments == m1.rsUncorrectedSegments &&
                    m0.rsCorrectedBytes == m1.rsCorrectedBytes,
                    std::string(label) + ": RS counts differ under VW_OPT_ATSC_SHARED_FWD");
            require(dMer == 0.0, std::string(label) + ": postEqualizerMerDb differs under VW_OPT_ATSC_SHARED_FWD");
            require(dCorr < 1e-6, std::string(label) + ": remodCorrelation diff >= 1e-6 under VW_OPT_ATSC_SHARED_FWD");
            require(bitEqC, std::string(label) + ": clutterOut differs bitwise under VW_OPT_ATSC_SHARED_FWD");
            require(bitEqA, std::string(label) + ": ambigOut differs bitwise under VW_OPT_ATSC_SHARED_FWD");
            if (blankSyncs) {
              require(std::memcmp(c1.data(), a1.data(), c1.size() * sizeof(Complex)) != 0,
                      std::string(label) + ": blanked ambigOut unexpectedly equals clutterOut");
            }
          };

          checkSharedPair("unblanked partial-edge", false, false);
          checkSharedPair("blanked+whitened partial-edge", true, true);

          // Also verify fail-closed model-fit gate parity on outer-corrupted partial-edge CPI
          auto rxParCorrupt = rxPar;
          const std::size_t cStart = (std::size_t(nPar) * 65u) / 100u;
          std::mt19937_64 rng6(0x606061ull);
          std::normal_distribution<double> nd6(0.0, 0.06 * 4.0 / std::sqrt(2.0));
          for (std::size_t i = cStart; i < nPar; ++i) {
            rxParCorrupt[i] = {nd6(rng6), nd6(rng6)};
          }
          uploadAndReadback(ctx, rawParDev, rxParCorrupt);
          AtscFullRemodulator::Config rejectCfg{};
          rejectCfg.sampleRateHz = kRate;
          rejectCfg.minimumMerDb = -30.0;
          rejectCfg.holdMinimumMerDb = -30.0;
          setenv("VW_OPT_ATSC_SHARED_FWD", "0", 1);
          blah2::AtscRemodStage rej0(ctx, rawParDev, nPar, rejectCfg);
          const auto rm0 = rej0.execute();
          setenv("VW_OPT_ATSC_SHARED_FWD", "1", 1);
          blah2::AtscRemodStage rej1(ctx, rawParDev, nPar, rejectCfg);
          const auto rm1 = rej1.execute();
          const double dRejCorr = std::abs(rm0.remodCorrelation - rm1.remodCorrelation);
          require(!rm0.applied && !rm1.applied &&
                  rm0.reason == "remod_correlation_below_threshold" &&
                  rm1.reason == "remod_correlation_below_threshold" &&
                  dRejCorr < 1e-6,
                  "Test 6 fail-closed remodCorrelation gate parity failed under VW_OPT_ATSC_SHARED_FWD");

          // Near-boundary & exact-midpoint correlation gate check:
          // Measure unrounded double correlations for SHARED_FWD=0 (corrBase) and SHARED_FWD=1
          // (corrShared) far from the threshold first, then test the EXACT unrounded midpoint
          // 0.5 * (corrBase + corrShared) plus tight brackets on fresh/unlocked instances with
          // MER passing! With the exact-recompute guard band, even the exact midpoint must
          // produce bit-identical double remodCorrelation (|dCorr| == 0.0) and identical
          // acquire/reject decisions (and bitwise-identical clutterOut/ambigOut when accepted).
          uploadAndReadback(ctx, rawParDev, rxPar);
          double corrBase = 0.0, corrShared = 0.0;
          {
            AtscFullRemodulator::Config probeCfg{};
            probeCfg.sampleRateHz = kRate;
            setenv("VW_OPT_ATSC_SHARED_FWD", "0", 1);
            blah2::AtscRemodStage p0(ctx, rawParDev, nPar, probeCfg);
            const auto pm0 = p0.execute();
            require(pm0.applied && pm0.locked, "Test 6 base boundary probe failed");
            corrBase = pm0.remodCorrelation;

            setenv("VW_OPT_ATSC_SHARED_FWD", "1", 1);
            blah2::AtscRemodStage p1(ctx, rawParDev, nPar, probeCfg);
            const auto pm1 = p1.execute();
            require(pm1.applied && pm1.locked, "Test 6 shared boundary probe failed");
            corrShared = pm1.remodCorrelation;
          }
          const double rawUnroundedDiff = std::abs(corrBase - corrShared);
          const double exactMidpoint = 0.5 * (corrBase + corrShared);
          double worstBoundaryCorrDiff = 0.0;
          const std::array<double, 5> boundaryThresholds = {
              corrBase - 1e-4,
              corrBase - 1e-12,
              exactMidpoint,
              corrBase + 1e-12,
              corrBase + 1e-4,
          };
          for (double thr : boundaryThresholds) {
            AtscFullRemodulator::Config bCfg{};
            bCfg.sampleRateHz = kRate;
            bCfg.minimumMerDb = -30.0; // MER passing unconditionally; isolate correlation gate
            bCfg.holdMinimumMerDb = -30.0;
            bCfg.minimumRemodCorrelation = std::clamp(thr, 0.0, 0.999999999);
            bCfg.holdMinimumRemodCorrelation = bCfg.minimumRemodCorrelation;
            setenv("VW_OPT_ATSC_SHARED_FWD", "0", 1);
            blah2::AtscRemodStage b0(ctx, rawParDev, nPar, bCfg); // fresh unlocked instance
            const auto bm0 = b0.execute();
            setenv("VW_OPT_ATSC_SHARED_FWD", "1", 1);
            blah2::AtscRemodStage b1(ctx, rawParDev, nPar, bCfg); // fresh unlocked instance
            const auto bm1 = b1.execute();
            const double dc = std::abs(bm0.remodCorrelation - bm1.remodCorrelation);
            worstBoundaryCorrDiff = std::max(worstBoundaryCorrDiff, dc);
            require(bm0.applied == bm1.applied && bm0.locked == bm1.locked &&
                    bm0.reason == bm1.reason && bm0.postEqualizerMerDb == bm1.postEqualizerMerDb,
                    "Test 6 exact-midpoint/boundary gate decision flipped under VW_OPT_ATSC_SHARED_FWD");
            if (std::abs(thr - corrBase) <= 5e-5) {
              require(dc == 0.0,
                      "Test 6 boundary exact fallback did not restore exact baseline remodCorrelation");
            } else {
              require(dc < 1e-6,
                      "Test 6 outer boundary remodCorrelation diff >= 1e-6");
            }
            if (bm0.applied) {
              const auto bc0 = downloadBuffer(ctx, b0.clutterOutputBuffer(), nPar);
              const auto bc1 = downloadBuffer(ctx, b1.clutterOutputBuffer(), nPar);
              const auto ba0 = downloadBuffer(ctx, b0.ambiguityOutputBuffer(), nPar);
              const auto ba1 = downloadBuffer(ctx, b1.ambiguityOutputBuffer(), nPar);
              require(std::memcmp(bc0.data(), bc1.data(), bc0.size() * sizeof(Complex)) == 0 &&
                      std::memcmp(ba0.data(), ba1.data(), ba0.size() * sizeof(Complex)) == 0,
                      "Test 6 boundary accepted outputs differ bitwise under VW_OPT_ATSC_SHARED_FWD");
            }
          }
          restoreSharedEnv();
          std::cout << std::scientific << std::setprecision(3)
                    << "[PASS] TEST 6 VW_OPT_ATSC_SHARED_FWD=0 vs 1 parity (unblanked, blanked+whitened, partial edges, fail-closed & exact-midpoint gate fallback; raw|dCorr|="
                    << rawUnroundedDiff << ", |dRejCorr|=" << dRejCorr
                    << ", maxBoundary|dCorr|=" << worstBoundaryCorrDiff << ")\n"
                    << std::fixed;
        } catch (...) {
          restoreSharedEnv();
          throw;
        }
      }
    }

    // -------------------------------------------------------------------------
    // Test 6: Direct GPU Certified Viterbi Kernel Verification & Microbenchmark
    // -------------------------------------------------------------------------
    runCertifiedViterbiKernelSuite(ctx);

    std::cout << "ALL VULKAN ATSC FULL REMODULATION TESTS PASSED!\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "ERROR: " << e.what() << "\n";
    return 1;
  }
}
