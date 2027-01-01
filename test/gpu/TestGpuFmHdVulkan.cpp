// Dedicated Vulkan GPU parity, fail-closed, and 500 ms CPI performance test for
// US FM & NRSC-5 HD Radio reference conditioning (FmHdReferenceStage).
//
// Runs natively with ZERO shaderFloat64 on Apple Silicon MoltenVK, AMD/Intel/NVIDIA
// Linux Vulkan, or software Vulkan (--software).
#include "process/conditioning/FmHdReferenceConditioner.h"
#include "../../core/VulkanBackend.private.cpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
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

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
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
    const bool isCpu = cand.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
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
  if (matches.empty())
    throw std::runtime_error(softwareOnly ? "No software Vulkan compute device found"
                                          : "No Vulkan compute device found");
  if (!softwareOnly) {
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

void uploadComplex(blah2::Context& ctx, blah2::Buffer& dst, const std::vector<Complex>& src) {
  constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  const uint64_t bytes = uint64_t(src.size()) * sizeof(Complex);
  blah2::Buffer stage(ctx, bytes, hostVis, hostPref);
  std::memcpy(stage.mapped, src.data(), size_t(bytes));
  stage.flush(0, bytes);

  blah2::gpu_reference::CommandOwner cmd(ctx);
  cmd.allocate();
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  blah2::check(vkBeginCommandBuffer(cmd.command, &bi), "upload begin");
  VkBufferCopy cp{0, 0, bytes};
  vkCmdCopyBuffer(cmd.command, stage.handle, dst.handle, 1, &cp);
  blah2::barrier(cmd.command);
  blah2::check(vkEndCommandBuffer(cmd.command), "upload end");
  blah2::gpu_reference::submitAndWait(ctx, cmd.command, "upload complex");
}

std::vector<Complex> downloadComplex(blah2::Context& ctx, blah2::Buffer& src, std::size_t count) {
  constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  const uint64_t bytes = uint64_t(count) * sizeof(Complex);
  blah2::Buffer stage(ctx, bytes, hostVis, hostPref);

  blah2::gpu_reference::CommandOwner cmd(ctx);
  cmd.allocate();
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  blah2::check(vkBeginCommandBuffer(cmd.command, &bi), "download begin");
  VkBufferCopy cp{0, 0, bytes};
  vkCmdCopyBuffer(cmd.command, src.handle, stage.handle, 1, &cp);
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cmd.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                       0, 1, &mb, 0, nullptr, 0, nullptr);
  blah2::check(vkEndCommandBuffer(cmd.command), "download end");
  blah2::gpu_reference::submitAndWait(ctx, cmd.command, "download complex");

  stage.invalidate(0, bytes);
  std::vector<Complex> out(count);
  std::memcpy(out.data(), stage.mapped, size_t(bytes));
  return out;
}

std::vector<Complex> makeSyntheticWbfm(std::size_t n, double fs, double peakDevHz,
                                       double amDepth, double amFreqHz, double cfoHz,
                                       double scale = 1.0, bool talkPause = false) {
  std::vector<Complex> out(n);
  double phase = 0.23;
  for (std::size_t i = 0; i < n; ++i) {
    const double t = double(i) / fs;
    const double msg = talkPause
      ? (0.09 * std::sin(2.0 * kPi * 19000.0 * t) + 0.02 * std::sin(2.0 * kPi * 440.0 * t))
      : (0.55 * std::sin(2.0 * kPi * 1100.0 * t) + 0.30 * std::sin(2.0 * kPi * 3700.0 * t) +
         0.09 * std::sin(2.0 * kPi * 19000.0 * t) + 0.06 * std::sin(2.0 * kPi * 38000.0 * t));
    phase += 2.0 * kPi * (cfoHz + peakDevHz * msg) / fs;
    const double env = scale * (1.0 + amDepth * std::sin(2.0 * kPi * amFreqHz * t));
    out[i] = std::polar(env, phase);
  }
  return out;
}

void addNrsc5Sideband(std::vector<Complex>& sig, double fs, int kStart, int kEnd,
                      double cfoHz, double rmsAmplitude, uint32_t seed) {
  constexpr double kDf = 1488375.0 / 4096.0;
  constexpr double kTsym = 4320.0 / 1488375.0;
  const std::size_t n = sig.size();
  const int numSc = kEnd - kStart + 1;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> bitDist(0, 1);
  std::vector<Complex> hd(n, Complex{0.0, 0.0});
  const std::size_t symSamples = std::max<std::size_t>(1u, std::size_t(std::llround(kTsym * fs)));
  const double invSqrt2 = 1.0 / std::sqrt(2.0);
  for (std::size_t s0 = 0; s0 < n; s0 += symSamples) {
    const std::size_t s1 = std::min(n, s0 + symSamples);
    for (int idx = 0; idx < numSc; ++idx) {
      const double fHz = double(kStart + idx) * kDf + cfoHz;
      if (std::abs(fHz) >= 0.49 * fs) continue;
      const int kAbs = std::abs(kStart + idx);
      const bool isRef = ((kAbs - 280) % 19 == 0);
      const Complex sym = isRef
        ? Complex{bitDist(rng) ? 1.0 : -1.0, 0.0}
        : Complex{(bitDist(rng) ? 1.0 : -1.0) * invSqrt2, (bitDist(rng) ? 1.0 : -1.0) * invSqrt2};
      const double dPhi = 2.0 * kPi * fHz / fs;
      const Complex step = std::polar(1.0, dPhi);
      Complex osc = std::polar(1.0, dPhi * double(s0));
      for (std::size_t i = s0; i < s1; ++i) {
        hd[i] += sym * osc;
        osc *= step;
      }
    }
  }
  double p = 0.0;
  for (const auto& v : hd) p += std::norm(v);
  const double curRms = std::sqrt(p / double(n));
  if (curRms > 0.0) {
    const double g = rmsAmplitude / curRms;
    for (std::size_t i = 0; i < n; ++i) sig[i] += hd[i] * g;
  }
}

void addAwgn(std::vector<Complex>& sig, double noiseRms, uint32_t seed) {
  std::mt19937_64 rng(seed);
  std::normal_distribution<double> nd(0.0, noiseRms / std::sqrt(2.0));
  for (auto& v : sig) v += Complex{nd(rng), nd(rng)};
}

double relativeL2Error(const std::vector<Complex>& a, const std::vector<Complex>& b) {
  require(a.size() == b.size(), "parity vector size mismatch");
  double diff2 = 0.0, ref2 = 0.0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    require(std::isfinite(a[i].real()) && std::isfinite(a[i].imag()) &&
            std::isfinite(b[i].real()) && std::isfinite(b[i].imag()),
            "non-finite sample in parity comparison");
    diff2 += std::norm(a[i] - b[i]);
    ref2 += std::norm(a[i]);
  }
  return (ref2 > 0.0) ? std::sqrt(diff2 / ref2) : std::sqrt(diff2);
}

void runParityCase(blah2::Context& ctx,
                   const std::string& label,
                   const std::vector<Complex>& input,
                   const blah2::conditioning::FmHdReferenceConditioner::Config& cpuCfg,
                   double maxRelErr = 1e-4,
                   bool expectFailClosed = false) {
  blah2::conditioning::FmHdReferenceConditioner cpu(cpuCfg);
  std::vector<Complex> cpuEca, cpuCaf;
  const auto m = cpu.process(input, cpuEca, cpuCaf);
  require(m.applied == !expectFailClosed, label + ": unexpected CPU applied flag");

  blah2::FmHdReferenceConfig gpuCfg{};
  gpuCfg.enabled = true;
  gpuCfg.blockFftSize = cpuCfg.blockFftSize;
  gpuCfg.analogPassbandHz = cpuCfg.analogPassbandHz;
  gpuCfg.analogStopbandHz = cpuCfg.analogStopbandHz;
  gpuCfg.softFloorRatio = cpuCfg.softFloorRatio;
  gpuCfg.hdEnabled = cpuCfg.hdEnabled;
  gpuCfg.maxHdBoostDb = cpuCfg.maxHdBoostDb;
  gpuCfg.hdMinSnrDb = cpuCfg.hdMinSnrDb;
  gpuCfg.hdFlatnessMin = cpuCfg.hdFlatnessMin;
  gpuCfg.hdLocalMedianBandwidthHz = cpuCfg.hdLocalMedianBandwidthHz;
  gpuCfg.hdPeakRegularization = cpuCfg.hdPeakRegularization;
  gpuCfg.remodulateReferenceForEca = cpuCfg.remodulateReferenceForEca;

  const uint32_t n = uint32_t(input.size());
  blah2::Buffer rawBuf(ctx, uint64_t(n) * 16ull, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  uploadComplex(ctx, rawBuf, input);

  blah2::gpu_reference::FmHdReferenceStage stage(ctx, rawBuf, n, cpuCfg.sampleRateHz, gpuCfg);

  blah2::gpu_reference::CommandOwner cmd(ctx);
  cmd.allocate();
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  blah2::check(vkBeginCommandBuffer(cmd.command, &bi), "fmhd test record");
  stage.append(cmd.command);
  blah2::barrier(cmd.command);
  blah2::check(vkEndCommandBuffer(cmd.command), "fmhd test end");
  blah2::gpu_reference::submitAndWait(ctx, cmd.command, "fmhd test submit");

  const auto gpuCaf = downloadComplex(ctx, stage.ambiguityOutputBuffer(), n);
  const auto gpuEca = downloadComplex(ctx, stage.clutterOutputBuffer(), n);

  // Download and verify GPU-resident scalar metrics against CPU FmHdReferenceConditioner::Metrics.
  std::vector<uint32_t> scalarWords(blah2::gpu_reference::FmHdReferenceStage::kScalarWords, 0u);
  {
    constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const uint64_t sBytes = uint64_t(scalarWords.size()) * sizeof(uint32_t);
    blah2::Buffer stageBuf(ctx, sBytes, hostVis, hostPref);
    blah2::gpu_reference::CommandOwner rcmd(ctx);
    rcmd.allocate();
    VkCommandBufferBeginInfo rbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    blah2::check(vkBeginCommandBuffer(rcmd.command, &rbi), "fmhd scalar readback begin");
    VkBufferCopy cp{0, 0, sBytes};
    vkCmdCopyBuffer(rcmd.command, stage.scalarsBuffer().handle, stageBuf.handle, 1, &cp);
    blah2::barrier(rcmd.command);
    blah2::check(vkEndCommandBuffer(rcmd.command), "fmhd scalar readback end");
    blah2::gpu_reference::submitAndWait(ctx, rcmd.command, "fmhd scalar readback");
    stageBuf.invalidate(0, sBytes);
    std::memcpy(scalarWords.data(), stageBuf.mapped, size_t(sBytes));
  }
  const auto gm = blah2::gpu_reference::FmHdReferenceStage::decodeScalars(scalarWords.data(), scalarWords.size());
  require(gm.detailed, label + ": GPU FM/HD scalar metrics not marked detailed");
  require(gm.applied == m.applied, label + ": GPU FM/HD applied scalar mismatch");

  if (expectFailClosed) {
    require(gm.activeSubbandMask == 0u && !gm.hdPeakSnrValid &&
            gm.analogAmVarBefore == 0.0 && gm.analogAmVarAfter == 0.0,
            label + ": fail-closed GPU scalar metrics not zeroed");
    require(gpuCaf.size() == input.size() && gpuEca.size() == input.size(), label + ": fail-closed size");
    for (std::size_t i = 0; i < n; ++i) {
      const bool inNan = std::isnan(input[i].real()) || std::isnan(input[i].imag());
      if (inNan) {
        require(std::isnan(gpuCaf[i].real()) || std::isnan(gpuCaf[i].imag()), label + ": NaN passthrough mismatch");
      } else {
        require(gpuCaf[i] == input[i] && gpuEca[i] == input[i], label + ": exact passthrough mismatch");
      }
    }
    std::cout << "[PASS] " << label << " (fail-closed exact passthrough + zeroed scalars)\n";
    return;
  }

  require(gm.activeSubbandMask == m.activeSubbandMask,
          label + ": GPU activeSubbandMask mismatch cpu=" + std::to_string(m.activeSubbandMask) +
          " gpu=" + std::to_string(gm.activeSubbandMask));
  double cpuPeakSnr = -100.0;
  bool cpuAnySnr = false;
  for (uint32_t b = 0u; b < 6u; ++b) {
    if (m.activeSubbandMask & (1u << b)) {
      cpuPeakSnr = cpuAnySnr ? std::max(cpuPeakSnr, m.subbandSnrDb[b]) : m.subbandSnrDb[b];
      cpuAnySnr = true;
    }
  }
  require(gm.hdPeakSnrValid == cpuAnySnr, label + ": GPU hdPeakSnrValid mismatch");
  if (cpuAnySnr) {
    require(std::abs(gm.hdPeakSnrDb - cpuPeakSnr) <= 0.15,
            label + ": GPU hdPeakSnrDb mismatch cpu=" + std::to_string(cpuPeakSnr) +
            " gpu=" + std::to_string(gm.hdPeakSnrDb));
  }
  require(std::abs(gm.analogAmVarBefore - m.analogEnvelopeVarianceBefore) <= 1e-4,
          label + ": GPU analogAmVarBefore mismatch cpu=" + std::to_string(m.analogEnvelopeVarianceBefore) +
          " gpu=" + std::to_string(gm.analogAmVarBefore));
  require(std::abs(gm.analogAmVarAfter - m.analogEnvelopeVarianceAfter) <= 1e-4,
          label + ": GPU analogAmVarAfter mismatch cpu=" + std::to_string(m.analogEnvelopeVarianceAfter) +
          " gpu=" + std::to_string(gm.analogAmVarAfter));

  const double cafErr = relativeL2Error(cpuCaf, gpuCaf);
  const double ecaErr = relativeL2Error(cpuEca, gpuEca);
  std::cout << "[PASS] " << label
            << " | mask=0x" << std::hex << int(m.activeSubbandMask) << std::dec
            << " | CAF relL2=" << std::scientific << std::setprecision(3) << cafErr
            << " | ECA relL2=" << ecaErr << "\n";
  require(cafErr <= maxRelErr, label + ": CAF CPU/GPU mismatch relL2=" + std::to_string(cafErr));
  require(ecaErr <= maxRelErr, label + ": ECA CPU/GPU mismatch relL2=" + std::to_string(ecaErr));
}

void runBenchmark(blah2::Context& ctx, uint32_t fs, bool hdEnabled, int iters = 10) {
  const uint32_t n = fs / 2u; // Full 0.5 s CPI!
  auto input = makeSyntheticWbfm(n, double(fs), 65000.0, 0.25, 5.0, 150.0, 1.0);
  if (hdEnabled && fs >= 400000u) {
    addNrsc5Sideband(input, double(fs), 356, 546, 150.0, std::pow(10.0, -14.0 / 20.0), 901u);
    addNrsc5Sideband(input, double(fs), -546, -356, 150.0, std::pow(10.0, -14.0 / 20.0), 902u);
  }
  addAwgn(input, 0.015, 903u);

  blah2::conditioning::FmHdReferenceConditioner::Config cpuCfg;
  cpuCfg.sampleRateHz = fs;
  cpuCfg.blockFftSize = 4096u;
  cpuCfg.hdEnabled = hdEnabled;
  blah2::conditioning::FmHdReferenceConditioner cpu(cpuCfg);
  std::vector<Complex> cpuEca, cpuCaf;
  cpu.process(input, cpuEca, cpuCaf); // warm up FFTW plan

  const int kIters = std::max(1, iters);
  std::vector<double> cpuMs;
  for (int i = 0; i < kIters; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    cpu.process(input, cpuEca, cpuCaf);
    cpuMs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  }
  std::sort(cpuMs.begin(), cpuMs.end());

  blah2::FmHdReferenceConfig gpuCfg{};
  gpuCfg.enabled = true;
  gpuCfg.blockFftSize = 4096u;
  gpuCfg.hdEnabled = hdEnabled;
  blah2::Buffer rawBuf(ctx, uint64_t(n) * 16ull, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  uploadComplex(ctx, rawBuf, input);
  blah2::gpu_reference::FmHdReferenceStage stage(ctx, rawBuf, n, fs, gpuCfg);

  blah2::gpu_reference::CommandOwner cmd(ctx);
  cmd.allocate();
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  blah2::check(vkBeginCommandBuffer(cmd.command, &bi), "bench record");
  stage.append(cmd.command);
  blah2::barrier(cmd.command);
  blah2::check(vkEndCommandBuffer(cmd.command), "bench end");

  blah2::gpu_reference::submitAndWait(ctx, cmd.command, "bench warmup");
  std::vector<double> gpuMs;
  for (int i = 0; i < kIters; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    blah2::gpu_reference::submitAndWait(ctx, cmd.command, "bench submit");
    gpuMs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  }
  std::sort(gpuMs.begin(), gpuMs.end());

  const auto gpuCaf = downloadComplex(ctx, stage.ambiguityOutputBuffer(), n);
  const double relErr = relativeL2Error(cpuCaf, gpuCaf);
  std::cout << "[BENCH] 0.5s CPI fs=" << (fs / 1000u) << " kHz (N=" << n << ", hd=" << hdEnabled
            << ") | CPU median=" << std::fixed << std::setprecision(2) << cpuMs[kIters / 2] << " ms"
            << " | GPU median=" << gpuMs[kIters / 2] << " ms"
            << " | parity relL2=" << std::scientific << std::setprecision(3) << relErr << "\n";
  require(relErr <= 1e-4, "500 ms CPI benchmark CPU/GPU parity failed");
}

} // namespace

int main(int argc, char** argv) {
  bool software = false;
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--software") software = true;
  }

  auto instance = std::make_shared<blah2::Instance>();
  const auto cand = selectDevice(*instance, software);
  std::cout << "Testing FmHdReferenceStage on Vulkan device: " << cand.properties.deviceName << "\n";
  blah2::Context ctx(instance, cand, blah2::Context::Arithmetic::fp32);

  using Cfg = blah2::conditioning::FmHdReferenceConditioner::Config;

  // Case 1a: Pure analog WBFM + 5 Hz AM/AGC at 200 kHz (bypass fast path)
  {
    auto sig = makeSyntheticWbfm(32768u, 200000.0, 60000.0, 0.35, 5.0, 200.0);
    addAwgn(sig, 0.04, 11u);
    Cfg cfg; cfg.sampleRateHz = 200000u; cfg.blockFftSize = 2048u; cfg.hdEnabled = false;
    runParityCase(ctx, "1a. Analog 200 kHz bypass + 5 Hz AM", sig, cfg);
  }

  // Case 1b: Pure analog WBFM + 5 Hz AM/AGC at 250 kHz (crossover path)
  {
    auto sig = makeSyntheticWbfm(32768u, 250000.0, 65000.0, 0.35, 5.0, -310.0);
    addAwgn(sig, 0.04, 12u);
    Cfg cfg; cfg.sampleRateHz = 250000u; cfg.blockFftSize = 2048u; cfg.hdEnabled = true;
    runParityCase(ctx, "1b. Analog 250 kHz crossover + 5 Hz AM", sig, cfg);
  }

  // Case 2: Talk-pause CW + 19 kHz stereo pilot at 250 kHz
  {
    auto sig = makeSyntheticWbfm(32768u, 250000.0, 65000.0, 0.20, 5.0, 120.0, 1.0, true);
    addAwgn(sig, 0.02, 21u);
    Cfg cfg; cfg.sampleRateHz = 250000u; cfg.blockFftSize = 2048u; cfg.hdEnabled = false;
    runParityCase(ctx, "2. Talk-pause + 19 kHz pilot", sig, cfg);
  }

  // Case 3a: Hybrid FM + asymmetric NRSC-5 MP1/MP3 (-14/-20 dBc) + 2 ppm CFO at 500 kHz
  {
    auto sig = makeSyntheticWbfm(65536u, 500000.0, 65000.0, 0.20, 5.0, 187.0, 1.0, true);
    addNrsc5Sideband(sig, 500000.0, 356, 546, 187.0, std::pow(10.0, -14.0 / 20.0), 31u);
    addNrsc5Sideband(sig, 500000.0, -546, -356, 187.0, std::pow(10.0, -20.0 / 20.0), 32u);
    addNrsc5Sideband(sig, 500000.0, 280, 355, 187.0, std::pow(10.0, -16.0 / 20.0), 33u);
    addAwgn(sig, 0.015, 34u);
    Cfg cfg; cfg.sampleRateHz = 500000u; cfg.blockFftSize = 4096u; cfg.hdEnabled = true;
    runParityCase(ctx, "3a. Hybrid 500 kHz asymmetric MP1/MP3 + 2ppm CFO", sig, cfg);

    cfg.remodulateReferenceForEca = true;
    runParityCase(ctx, "3b. Hybrid 500 kHz with remodulateReferenceForEca=true", sig, cfg);
  }

  // Case 3c: Hybrid FM + MP1 at 400 kHz (edge clamping <= 0.47*fs)
  {
    auto sig = makeSyntheticWbfm(65536u, 400000.0, 60000.0, 0.15, 5.0, -140.0);
    addNrsc5Sideband(sig, 400000.0, 356, 515, -140.0, std::pow(10.0, -14.0 / 20.0), 35u);
    addNrsc5Sideband(sig, 400000.0, -515, -356, -140.0, std::pow(10.0, -14.0 / 20.0), 36u);
    addAwgn(sig, 0.015, 37u);
    Cfg cfg; cfg.sampleRateHz = 400000u; cfg.blockFftSize = 4096u; cfg.hdEnabled = true;
    runParityCase(ctx, "3c. Hybrid 400 kHz MP1 clamped edge", sig, cfg);
  }

  // Case 4: Analog-only + strong peaky +165 kHz first-adjacent interferer (zero false HD boost)
  {
    auto sig = makeSyntheticWbfm(65536u, 500000.0, 60000.0, 0.10, 5.0, 0.0);
    for (std::size_t i = 0; i < sig.size(); ++i) {
      const double t = double(i) / 500000.0;
      sig[i] += 0.25 * std::polar(1.0, 2.0 * kPi * 165000.0 * t + 3.0 * std::sin(2.0 * kPi * 1200.0 * t));
    }
    addAwgn(sig, 0.01, 41u);
    Cfg cfg; cfg.sampleRateHz = 500000u; cfg.blockFftSize = 4096u; cfg.hdEnabled = true;
    runParityCase(ctx, "4. Analog + strong adjacent interferer (flatness reject)", sig, cfg);
  }

  // Case 5: Tiny SDR IQ amplitude (1e-5 RMS) — proves zero FP32 underflow
  {
    auto sig = makeSyntheticWbfm(32768u, 500000.0, 60000.0, 0.30, 5.0, 80.0, 1e-5);
    addNrsc5Sideband(sig, 500000.0, 356, 546, 80.0, 1e-5 * std::pow(10.0, -14.0 / 20.0), 51u);
    addAwgn(sig, 1e-5 * 0.015, 52u);
    Cfg cfg; cfg.sampleRateHz = 500000u; cfg.blockFftSize = 4096u; cfg.hdEnabled = true;
    runParityCase(ctx, "5. Tiny 1e-5 RMS SDR IQ (no FP32 underflow)", sig, cfg);
  }

  // Case 6: Fail-closed zero, NaN, Inf + edge geometries (N < L, N % hop != 0, L = 16384 staging upload, 250 kHz hd=true)
  {
    Cfg cfg; cfg.sampleRateHz = 500000u; cfg.blockFftSize = 2048u; cfg.hdEnabled = true;
    std::vector<Complex> zeros(8192u, Complex{0.0, 0.0});
    runParityCase(ctx, "6a. All-zero fail-closed", zeros, cfg, 0.0, true);
    auto withNan = makeSyntheticWbfm(8192u, 500000.0, 50000.0, 0.1, 5.0, 0.0);
    withNan[777] = Complex{std::numeric_limits<double>::quiet_NaN(), 0.0};
    runParityCase(ctx, "6b. NaN fail-closed", withNan, cfg, 0.0, true);
    auto withInf = makeSyntheticWbfm(8192u, 500000.0, 50000.0, 0.1, 5.0, 0.0);
    withInf[333] = Complex{0.0, std::numeric_limits<double>::infinity()};
    runParityCase(ctx, "6c. Inf fail-closed", withInf, cfg, 0.0, true);

    auto shortSig = makeSyntheticWbfm(1500u, 500000.0, 55000.0, 0.25, 5.0, 80.0);
    runParityCase(ctx, "6d. Short buffer N < L (1500 < 2048)", shortSig, cfg);

    auto oddLen = makeSyntheticWbfm(15003u, 500000.0, 55000.0, 0.25, 5.0, 80.0);
    runParityCase(ctx, "6e. Non-multiple-of-hop length (15003)", oddLen, cfg);

    // L = 16384 exercises > 65536 B staging buffer upload path (filtersBuf_ = 3*16384*4 = 196608 B)!
    auto sig16k = makeSyntheticWbfm(32768u, 500000.0, 60000.0, 0.20, 5.0, 120.0);
    addNrsc5Sideband(sig16k, 500000.0, 356, 546, 120.0, std::pow(10.0, -14.0 / 20.0), 61u);
    addAwgn(sig16k, 0.015, 62u);
    Cfg cfg16k; cfg16k.sampleRateHz = 500000u; cfg16k.blockFftSize = 16384u; cfg16k.hdEnabled = true;
    runParityCase(ctx, "6f. L=16384 staging upload + HD parity", sig16k, cfg16k);

    // Regression test for fftshift wraparound guard: fs = 250 kHz with hdEnabled = true & PX energy
    auto sig250 = makeSyntheticWbfm(32768u, 250000.0, 60000.0, 0.25, 5.0, 100.0);
    addNrsc5Sideband(sig250, 250000.0, 280, 340, 100.0, std::pow(10.0, -14.0 / 20.0), 63u);
    addAwgn(sig250, 0.015, 64u);
    Cfg cfg250; cfg250.sampleRateHz = 250000u; cfg250.blockFftSize = 4096u; cfg250.hdEnabled = true;
    runParityCase(ctx, "6g. 250 kHz hd=true + PX energy (no fftshift wrap)", sig250, cfg250);

    // Analog-only (hd=false) + remodulateReferenceForEca=true on GPU
    Cfg cfgAnalogEca; cfgAnalogEca.sampleRateHz = 250000u; cfgAnalogEca.blockFftSize = 2048u;
    cfgAnalogEca.hdEnabled = false; cfgAnalogEca.remodulateReferenceForEca = true;
    runParityCase(ctx, "6h. 250 kHz hd=false + remodulateReferenceForEca=true", sig250, cfgAnalogEca);
  }

  // Benchmarks: full 0.5 s CPI at 250 kHz (analog) and 500 kHz (hybrid FM+HD)
  const int benchIters = software ? 1 : 10;
  runBenchmark(ctx, 250000u, false, benchIters);
  runBenchmark(ctx, 500000u, true, benchIters);

  std::cout << "ALL FM/HD VULKAN PARITY & BENCHMARK TESTS PASSED\n";
  return 0;
}
