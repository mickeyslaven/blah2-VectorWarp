// Opt-in physical Vulkan test of the GPU-resident Sliding ECA stage inside
// ResidentWidebandIngress. Compares 100% DEVICE_LOCAL GPU execution against the
// canonical CPU clutter::SlidingEca implementation across multi-CPI ring
// wraparound, left/right boundary clamping, reference bit-for-bit identity, and
// full-scale 6.144 MS/s 500 ms lane timing.
#include "process/clutter/SlidingEca.h"
#include "process/ambiguity/GpuResidentBackend.h"
#include "../../core/VulkanBackend.private.cpp"
#include "../../core/GpuWidebandStage.private.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace blah2 { namespace {
#include "../../core/ResidentWidebandIngress.private.h"

void require(bool condition, const char* reason) {
  if (!condition) throw std::runtime_error(reason);
}

struct ParitySummary {
  double maxSurvDiff = 0.0;
  double relRms = 0.0;
  double gpuPromoteMs = 0.0;
};

struct WidebandIngressQualification {
  static ParitySummary runDirectStageParity(
      const std::shared_ptr<Context>& context,
      uint32_t sampleRate,
      uint32_t cpiSamples,
      uint32_t numCpis) {
    clutter::SlidingEcaConfig cfg{};
    cfg.enabled = true;
    cfg.minLag = -4;
    cfg.maxLag = 4;
    cfg.windowMs = 25.0;
    cfg.stepMs = 2.5;
    cfg.diagonalLoading = 1e-3;
    const auto geom = clutter::SlidingEcaGeometry::resolve(cfg, sampleRate, cpiSamples);
    clutter::SlidingEca cpuEca(cfg, sampleRate, cpiSamples);

    const uint32_t channels = 2;
    const uint32_t refCh = 1;
    const uint32_t survCh = 0;
    const uint64_t totalSamples = uint64_t(cpiSamples) * numCpis;
    std::vector<std::complex<float>> ref(totalSamples), surv(totalSamples);

    std::mt19937 rng(20261209u);
    std::normal_distribution<float> gauss(0.0f, 1.0f);
    for (uint64_t n = 0; n < totalSamples; ++n) {
      ref[n] = {gauss(rng), gauss(rng)};
    }

    // Synthesize strong time-varying direct-path coupling across lags [-4, +4]
    // plus a weak Doppler-shifted target echo and noise.
    const double tau = 2.0 * std::acos(-1.0);
    const double targetDopplerHz = 173.0;
    const int targetDelay = 25;
    for (uint64_t n = 0; n < totalSamples; ++n) {
      const double t = double(n) / double(sampleRate);
      const double drift = 1.0 + 0.12 * std::sin(tau * 1.4 * t);
      std::complex<double> acc{0.0, 0.0};
      for (int lag = -4; lag <= 4; ++lag) {
        const int64_t idx = int64_t(n) - lag;
        if (idx < 0 || uint64_t(idx) >= totalSamples) continue;
        const double mag = (lag == 0 ? 1.2 : 0.35 / (1.0 + std::abs(lag))) * drift;
        const double ph = 0.41 * lag + 0.25 * std::cos(tau * 0.9 * t);
        acc += std::polar(mag, ph) * std::complex<double>(ref[size_t(idx)]);
      }
      if (n >= uint64_t(targetDelay)) {
        acc += 0.015 * std::polar(1.0, tau * targetDopplerHz * t) *
               std::complex<double>(ref[size_t(n - targetDelay)]);
      }
      acc += std::complex<double>(0.005 * gauss(rng), 0.005 * gauss(rng));
      surv[n] = std::complex<float>(float(acc.real()), float(acc.imag()));
    }

    // Ring buffer capacity that forces wraparound across CPIs.
    const uint32_t capacity = cpiSamples + 2u * geom.contextSamples + 128u;
    constexpr auto devLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto hostCoh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    Buffer ring(*context, uint64_t(channels) * capacity * 8ull, devLocal);
    Buffer dest(*context, uint64_t(channels) * cpiSamples * 16ull, devLocal);
    Buffer upload(*context, uint64_t(channels) * capacity * 8ull, hostVis, hostCoh);
    Buffer readback(*context, uint64_t(channels) * cpiSamples * 16ull, hostVis, hostCoh);

    gpu_sliding_eca::Stage stage(
      *context, cfg, sampleRate, cpiSamples, refCh, std::vector<uint32_t>{survCh}, ring);
    gpu_reference::CommandOwner cmd(*context);
    cmd.allocate();
    auto beginCmd = [&]() {
      check(vkResetCommandBuffer(cmd.command, 0), "eca test cmd reset");
      VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      check(vkBeginCommandBuffer(cmd.command, &info), "eca test cmd begin");
      barrier(cmd.command);
    };
    auto submitCmd = [&]() {
      barrier(cmd.command);
      check(vkEndCommandBuffer(cmd.command), "eca test cmd end");
      gpu_reference::submitAndWait(*context, cmd.command, "eca test submit");
    };

    const uint64_t baseOffset = capacity - (cpiSamples / 3u);
    ParitySummary summary{};

    for (uint32_t cpi = 0; cpi < numCpis; ++cpi) {
      const uint64_t cpiFirst = uint64_t(cpi) * cpiSamples;
      const uint64_t cpiEnd = cpiFirst + cpiSamples;
      const uint32_t leftAvail = uint32_t(std::min<uint64_t>(cpiFirst, geom.contextSamples));
      const uint32_t rightAvail = uint32_t(std::min<uint64_t>(totalSamples - cpiEnd, geom.contextSamples));

      const uint64_t spanStart = cpiFirst - leftAvail;
      const uint64_t spanEnd = cpiEnd + rightAvail;
      auto* up = static_cast<std::complex<float>*>(upload.mapped);
      std::memset(upload.mapped, 0, size_t(upload.bytes));
      for (uint64_t s = spanStart; s < spanEnd; ++s) {
        const uint32_t pos = uint32_t((baseOffset + s) % capacity);
        up[survCh * capacity + pos] = surv[size_t(s)];
        up[refCh * capacity + pos] = ref[size_t(s)];
      }
      upload.flush(0, upload.bytes);

      beginCmd();
      VkBufferCopy toDev{0, 0, upload.bytes};
      vkCmdCopyBuffer(cmd.command, upload.handle, ring.handle, 1, &toDev);
      submitCmd();

      // Time pure DEVICE_LOCAL Sliding ECA + fused FP32->FP64 promote pass.
      const uint32_t head = uint32_t((baseOffset + cpiFirst) % capacity);
      const auto t0 = std::chrono::steady_clock::now();
      beginCmd();
      stage.record(cmd.command, ring, dest, channels, capacity, head, leftAvail, rightAvail);
      submitCmd();
      const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
      summary.gpuPromoteMs = std::max(summary.gpuPromoteMs, ms);

      beginCmd();
      VkBufferCopy toHost{0, 0, readback.bytes};
      vkCmdCopyBuffer(cmd.command, dest.handle, readback.handle, 1, &toHost);
      gpu_resident::hostRead(cmd.command);
      submitCmd();
      readback.invalidate(0, readback.bytes);
      const auto* gpuOut = static_cast<const std::complex<double>*>(readback.mapped);

      // Bit-for-bit reference channel check.
      for (uint32_t i = 0; i < cpiSamples; ++i) {
        const std::complex<double> expectedRef(
          double(ref[size_t(cpiFirst + i)].real()),
          double(ref[size_t(cpiFirst + i)].imag()));
        if (gpuOut[size_t(refCh) * cpiSamples + i] != expectedRef) {
          throw std::runtime_error("GPU Sliding ECA modified reference sample at cpi=" +
            std::to_string(cpi) + " i=" + std::to_string(i));
        }
      }

      // Compare surveillance output against canonical CPU clutter::SlidingEca.
      std::vector<std::complex<float>> cpuSurv(cpiSamples);
      const auto m = cpuEca.cancel(
        leftAvail ? (ref.data() + (cpiFirst - leftAvail)) : nullptr, leftAvail,
        ref.data() + cpiFirst,
        rightAvail ? (ref.data() + cpiEnd) : nullptr, rightAvail,
        leftAvail ? (surv.data() + (cpiFirst - leftAvail)) : nullptr,
        surv.data() + cpiFirst,
        rightAvail ? (surv.data() + cpiEnd) : nullptr,
        cpuSurv.data(), nullptr);

      double errSq = 0.0, sigSq = 0.0, maxDiff = 0.0;
      for (uint32_t i = 0; i < cpiSamples; ++i) {
        const std::complex<double> cpuVal(double(cpuSurv[i].real()), double(cpuSurv[i].imag()));
        const std::complex<double> gpuVal = gpuOut[size_t(survCh) * cpiSamples + i];
        const double diff = std::abs(gpuVal - cpuVal);
        if (diff > maxDiff) maxDiff = diff;
        errSq += diff * diff;
        sigSq += std::norm(cpuVal);
      }
      const double relRms = std::sqrt(errSq / std::max(sigSq, 1e-30));
      summary.maxSurvDiff = std::max(summary.maxSurvDiff, maxDiff);
      summary.relRms = std::max(summary.relRms, relRms);

      std::cout << "  cpi=" << cpi << " left=" << leftAvail << " right=" << rightAvail
                << " head=" << head << " cap=" << capacity
                << " cancel_db=" << m.reductionDb
                << " max_diff=" << maxDiff << " rel_rms=" << relRms
                << " gpu_ms=" << ms << " cpu_ms=" << m.elapsedMs << "\n";
      require(maxDiff < 2e-5 && relRms < 1e-5,
        "GPU Sliding ECA surveillance output diverged from CPU clutter::SlidingEca");
    }
    return summary;
  }

  static void runResidentIngressIntegration(const std::shared_ptr<Context>& context) {
    const uint32_t inputRate = 128000;
    const uint32_t laneRate = 32000;
    const uint32_t decim = inputRate / laneRate;
    const uint32_t cpiSamples = 3200; // 100 ms at 32 kS/s
    const uint32_t rawPerCpi = cpiSamples * decim;
    auto taps = wideband_gpu::designFilter(inputRate, laneRate, 20000, 8);
    wideband_gpu::Config front{inputRate, 2, rawPerCpi, {{527000000, decim, 0.0, taps}}};

    std::vector<resident::Config> radarNoEca(1), radarEca(1);
    auto initRadar = [&](resident::Config& r, bool enableEca) {
      r.inputChannels = 2;
      r.sampleRate = laneRate;
      r.geometry.clutterSamples = cpiSamples;
      r.reference.centreHz = 527000000.0;
      r.reference.mode = resident::ReferenceMode::capturedDedicated;
      r.reference.channels = {1};
      r.surveillanceChannels = {0};
      r.coherent.enabled = true;
      r.coherent.deviceSource = true;
      r.coherent.sourceEpoch = 0;
      r.coherent.sourcePlan = 42;
      r.coherent.sourceLane = 0;
      r.coherent.sourceSamplesPerCpi = rawPerCpi;
      r.coherent.captureSampleRateHz = inputRate;
      r.slidingEca.enabled = enableEca;
      r.slidingEca.minLag = -4;
      r.slidingEca.maxLag = 4;
      r.slidingEca.windowMs = 25.0;
      r.slidingEca.stepMs = 2.5;
      r.slidingEca.diagonalLoading = 1e-3;
    };
    initRadar(radarNoEca[0], false);
    initRadar(radarEca[0], true);

    ResidentWidebandIngress streamNoEca(context, front, radarNoEca);
    ResidentWidebandIngress streamEca(context, front, radarEca);
    require(streamEca.lanes_[0].slidingEca != nullptr, "ResidentWidebandIngress did not instantiate GpuSlidingEca");
    require(streamEca.lanes_[0].capacity > streamNoEca.lanes_[0].capacity,
      "ResidentWidebandIngress did not expand ring capacity for Sliding ECA lookahead");

    constexpr auto devLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto hostCoh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    Buffer dstNoEca(*context, 2ull * cpiSamples * 16ull, devLocal);
    Buffer dstEca(*context, 2ull * cpiSamples * 16ull, devLocal);
    Buffer rbNoEca(*context, 2ull * cpiSamples * 16ull, hostVis, hostCoh);
    Buffer rbEca(*context, 2ull * cpiSamples * 16ull, hostVis, hostCoh);

    // Pre-capture eager promote compilation and synthetic warmup must leave
    // liveInputStarted() false so automatic channel role binding still succeeds.
    streamNoEca.prepareLaneOutput(0, dstNoEca);
    streamEca.prepareLaneOutput(0, dstEca);
    require(streamNoEca.lanes_[0].promote != nullptr, "prepareLaneOutput did not eagerly compile promote kernel");
    std::vector<std::complex<float>> warmupCh0(rawPerCpi, {0.25f, -0.15f});
    std::vector<std::complex<float>> warmupCh1(rawPerCpi, {0.40f, 0.20f});
    wideband_gpu::Backend::InputView warmupIn{{warmupCh0.data(), warmupCh1.data()}, rawPerCpi};
    streamEca.pushWarmupRaw(warmupIn, 0, 0);
    integration::matched_cfar::FrameStamp warmupStamp{0, 1, 0, rawPerCpi, 1, 42, 0, 1, 0};
    streamEca.promoteWindow(0, dstEca, warmupStamp);
    streamEca.reset();
    require(!streamEca.liveInputStarted(), "Startup warmup must not lock liveInputStarted before capture");
    require(!streamEca.poisoned(), "Startup warmup must not poison wideband ingress");
    require(streamEca.rawBlockCount() == 0 && streamEca.rawUploadedBytes() == 0 &&
      streamEca.sourceLastEnd() == 0 && streamEca.completedLaneMask() == 0,
      "reset() after startup warmup must zero ingress accounting");
    // The same physical signal reaches the prepared reference slot even
    // when capture delivers both channels in the opposite order.
    streamEca.bindLaneInputOrder(0, {1, 0});

    const uint32_t numCpis = 4;
    std::mt19937 rng(991177u);
    std::normal_distribution<float> gauss(0.0f, 1.0f);
    std::vector<std::vector<std::complex<float>>> rawBlocks0(numCpis), rawBlocks1(numCpis);
    for (uint32_t c = 0; c < numCpis; ++c) {
      rawBlocks0[c].resize(rawPerCpi);
      rawBlocks1[c].resize(rawPerCpi);
      for (uint32_t i = 0; i < rawPerCpi; ++i) {
        const std::complex<float> r(gauss(rng), gauss(rng));
        rawBlocks1[c][i] = r;
        const std::complex<float> prev = i >= 4 ? rawBlocks1[c][i - 4] : std::complex<float>{0.0f, 0.0f};
        rawBlocks0[c][i] = std::complex<float>(1.1f, -0.3f) * r + std::complex<float>(0.4f, 0.2f) * prev +
                           std::complex<float>(0.02f * gauss(rng), 0.02f * gauss(rng));
      }
    }

    std::vector<std::vector<std::complex<float>>> rawSurvCpis(numCpis), rawRefCpis(numCpis);
    std::vector<std::vector<std::complex<double>>> gpuEcaSurvCpis(numCpis);
    const auto readBack = [&](ResidentWidebandIngress& st, Buffer& src, Buffer& rb) {
      st.begin();
      VkBufferCopy cp{0, 0, rb.bytes};
      vkCmdCopyBuffer(st.command_.command, src.handle, rb.handle, 1, &cp);
      gpu_resident::hostRead(st.command_.command);
      st.submit();
      rb.invalidate(0, rb.bytes);
    };

    auto promoteAndCapture = [&](uint32_t cpi) {
      const uint64_t first = uint64_t(cpi) * rawPerCpi;
      const uint64_t end = first + rawPerCpi;
      integration::matched_cfar::FrameStamp stamp{0, cpi + 1, first, end, cpi + 1, 42, 0, 1, 0};
      require(streamEca.covers(0, stamp), "Sliding ECA ring failed to cover lookahead-delayed CPI");
      streamNoEca.promoteWindow(0, dstNoEca, stamp);
      streamEca.promoteWindow(0, dstEca, stamp);
      readBack(streamNoEca, dstNoEca, rbNoEca);
      readBack(streamEca, dstEca, rbEca);
      const auto* pNo = static_cast<const std::complex<double>*>(rbNoEca.mapped);
      const auto* pEc = static_cast<const std::complex<double>*>(rbEca.mapped);
      rawSurvCpis[cpi].resize(cpiSamples);
      rawRefCpis[cpi].resize(cpiSamples);
      gpuEcaSurvCpis[cpi].resize(cpiSamples);
      for (uint32_t i = 0; i < cpiSamples; ++i) {
        if (pEc[cpiSamples + i] != pNo[cpiSamples + i]) {
          throw std::runtime_error("ResidentWidebandIngress ECA altered reference channel at cpi=" +
            std::to_string(cpi) + " i=" + std::to_string(i));
        }
        rawSurvCpis[cpi][i] = std::complex<float>(float(pNo[i].real()), float(pNo[i].imag()));
        rawRefCpis[cpi][i] = std::complex<float>(float(pNo[cpiSamples + i].real()),
                                                 float(pNo[cpiSamples + i].imag()));
        gpuEcaSurvCpis[cpi][i] = pEc[i];
      }
    };

    for (uint32_t c = 0; c < numCpis; ++c) {
      const uint64_t first = uint64_t(c) * rawPerCpi;
      wideband_gpu::Backend::InputView in{{rawBlocks0[c].data(), rawBlocks1[c].data()}, rawPerCpi};
      streamNoEca.pushRaw(in, first, 0);
      std::swap(in.channels[0], in.channels[1]);
      streamEca.pushRaw(in, first, 0);
      if (c >= 1) promoteAndCapture(c - 1);
    }
    promoteAndCapture(numCpis - 1);

    const auto geom = clutter::SlidingEcaGeometry::resolve(radarEca[0].slidingEca, laneRate, cpiSamples);
    clutter::SlidingEca cpuEca(radarEca[0].slidingEca, laneRate, cpiSamples);
    double worstMaxDiff = 0.0;
    for (uint32_t c = 0; c < numCpis; ++c) {
      const uint32_t leftAvail = c > 0 ? std::min(cpiSamples, geom.contextSamples) : 0u;
      const uint32_t rightAvail = (c + 1 < numCpis) ? std::min(cpiSamples, geom.contextSamples) : 0u;
      std::vector<std::complex<float>> cpuSurv(cpiSamples);
      cpuEca.cancel(
        leftAvail ? (rawRefCpis[c - 1].data() + (cpiSamples - leftAvail)) : nullptr, leftAvail,
        rawRefCpis[c].data(),
        rightAvail ? rawRefCpis[c + 1].data() : nullptr, rightAvail,
        leftAvail ? (rawSurvCpis[c - 1].data() + (cpiSamples - leftAvail)) : nullptr,
        rawSurvCpis[c].data(),
        rightAvail ? rawSurvCpis[c + 1].data() : nullptr,
        cpuSurv.data(), nullptr);

      double maxDiff = 0.0, prePow = 0.0, postPow = 0.0;
      for (uint32_t i = 0; i < cpiSamples; ++i) {
        const std::complex<double> cpuVal(double(cpuSurv[i].real()), double(cpuSurv[i].imag()));
        maxDiff = std::max(maxDiff, std::abs(gpuEcaSurvCpis[c][i] - cpuVal));
        prePow += std::norm(std::complex<double>(rawSurvCpis[c][i]));
        postPow += std::norm(gpuEcaSurvCpis[c][i]);
      }
      worstMaxDiff = std::max(worstMaxDiff, maxDiff);
      const double cancelDb = 10.0 * std::log10(prePow / std::max(postPow, 1e-30));
      std::cout << "  ingress_cpi=" << c << " cancel_db=" << cancelDb
                << " max_diff=" << maxDiff << "\n";
      require(cancelDb > 25.0, "ResidentWidebandIngress Sliding ECA did not suppress direct path");
      require(maxDiff < 2e-5, "ResidentWidebandIngress Sliding ECA diverged from CPU oracle");
    }
    std::cout << "PASS ResidentWidebandIngress Sliding ECA integration worst_max_diff=" << worstMaxDiff << "\n";
  }
};

}} // namespace blah2::<anon>

int main() {
  try {
    auto instance = std::make_shared<blah2::Instance>();
    const auto candidates = blah2::enumerate(*instance);
    blah2::require(!candidates.empty(), "No physical Vulkan device available");
    auto selected = candidates.begin();
    if (const char* id = std::getenv("VECTORWARP_SLIDING_ECA_TEST_DEVICE")) {
      selected = std::find_if(candidates.begin(), candidates.end(),
        [&](const auto& c) { return c.info.id == id; });
      blah2::require(selected != candidates.end(), "Requested physical test device is absent");
    }
    std::cout << "device=" << selected->info.name << " id=" << selected->info.id << " mode=physical\n";
    auto context = std::make_shared<blah2::Context>(instance, *selected);

    std::cout << "[1/3] Direct GpuSlidingEca parity (32 kS/s, 4 CPIs, ring wraparound):\n";
    const auto smallSummary = blah2::WidebandIngressQualification::runDirectStageParity(context, 32000, 3200, 4);

    std::cout << "[2/3] ResidentWidebandIngress end-to-end Sliding ECA integration:\n";
    blah2::WidebandIngressQualification::runResidentIngressIntegration(context);

    std::cout << "[3/3] Full-scale 6.144 MS/s 500 ms CPI parity + timing (3,072,000 samples, 200 fragments):\n";
    const auto fullSummary = blah2::WidebandIngressQualification::runDirectStageParity(context, 6144000, 3072000, 2);

    std::cout << "COMPLETE physical_sliding_eca_parity small_max_diff=" << smallSummary.maxSurvDiff
              << " full_max_diff=" << fullSummary.maxSurvDiff
              << " full_rel_rms=" << fullSummary.relRms
              << " full_gpu_ms=" << fullSummary.gpuPromoteMs << "\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL sliding ECA Vulkan test: " << error.what() << "\n";
    return 1;
  }
}
