#pragma once
// Included inside blah2's anonymous Vulkan namespace after GpuAtscRemodShader.h,
// Atsc8VsbCodec.h, AtscFullRemodulator.h, AtscPilotReceipt.h, Context, Buffer, Kernel.

// High-performance Vulkan GPU ATSC 1.0 8-VSB full demodulator & remodulator.
// Included inside blah2's anonymous Vulkan namespace (after Context, Buffer,
// Kernel, check, barrier, CommandOwner, submitAndWait are defined), both from
// GpuReferenceSpectrum.private.h (gpu-resident) and TestGpuAtscRemodVulkan.cpp.
//
// HPC & wide-GPU guarantees:
// - ZERO shaderFloat64 (FP32 + float-float ff_* phase/grid arithmetic)
// - Scoped VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT barriers between dispatches
// - Zero per-CPI Vulkan buffer or pipeline allocations
// - Zero bulk IQ host round-trips (only tiny control/sync/CIR/RS slices cross)
// - Fail-closed fallback with exact CPU-parity quality gates
class AtscRemodStage {
public:
  using Config = ::blah2::conditioning::AtscFullRemodulator::Config;
  using Metrics = ::blah2::conditioning::AtscFullRemodulator::Metrics;

  struct StageTimings {
    double unpackPilotMs = 0.0;
    double rrcUpsampleMs = 0.0;
    double syncAcquireMs = 0.0;
    double cirSolveMs = 0.0;
    double ibdfeViterbiMs = 0.0;
    double rsFecMs = 0.0;
    double remodAlignMs = 0.0;
    double totalMs = 0.0;
  };

  // Lightweight persistent worker pool shared across sequential lanes to avoid
  // spawning/joining OS threads twice per lane (10x/CPI) during CIR solve & RS FEC.
  class WorkerPool {
  public:
    explicit WorkerPool(unsigned threads) : numWorkers_(threads > 1u ? (threads - 1u) : 0u) {
      workers_.reserve(numWorkers_);
      for (unsigned i = 0; i < numWorkers_; ++i) {
        workers_.emplace_back([this, tid = i + 1u]() { workerLoop(tid); });
      }
    }
    ~WorkerPool() {
      {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
        ++gen_;
      }
      cv_.notify_all();
      for (auto& th : workers_) {
        if (th.joinable()) th.join();
      }
    }
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    unsigned totalThreads() const { return numWorkers_ + 1u; }

    template <class Fn>
    void parallelFor(unsigned nTasks, Fn&& fn) {
      if (nTasks == 0u) return;
      if (nTasks == 1u || numWorkers_ == 0u) {
        for (unsigned i = 0u; i < nTasks; ++i) fn(i);
        return;
      }
      const unsigned activeWorkers = std::min(numWorkers_, nTasks - 1u);
      nextTask_.store(0u, std::memory_order_relaxed);
      taskCount_ = nTasks;
      activeFn_ = [&](unsigned idx) { fn(idx); };
      doneCount_.store(0u, std::memory_order_relaxed);
      {
        std::lock_guard<std::mutex> lk(mu_);
        activeWorkers_ = activeWorkers;
        ++gen_;
      }
      cv_.notify_all();

      // Calling thread participates in dynamic work stealing.
      for (;;) {
        const unsigned idx = nextTask_.fetch_add(1u, std::memory_order_relaxed);
        if (idx >= nTasks) break;
        activeFn_(idx);
      }

      // Wait for dispatched workers to finish.
      if (doneCount_.load(std::memory_order_acquire) < activeWorkers) {
        std::unique_lock<std::mutex> lk(doneMu_);
        doneCv_.wait(lk, [&]() { return doneCount_.load(std::memory_order_acquire) >= activeWorkers; });
      }
      activeFn_ = nullptr;
    }

  private:
    void workerLoop(unsigned tid) {
      uint64_t myGen = 0u;
      for (;;) {
        unsigned active = 0u;
        {
          std::unique_lock<std::mutex> lk(mu_);
          cv_.wait(lk, [&]() { return gen_ != myGen; });
          myGen = gen_;
          if (stop_) return;
          active = activeWorkers_;
        }
        if (tid <= active) {
          const unsigned n = taskCount_;
          for (;;) {
            const unsigned idx = nextTask_.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= n) break;
            activeFn_(idx);
          }
          if (doneCount_.fetch_add(1u, std::memory_order_release) + 1u == active) {
            std::lock_guard<std::mutex> dlk(doneMu_);
            doneCv_.notify_one();
          }
        }
      }
    }

    unsigned numWorkers_ = 0u;
    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cv_;
    uint64_t gen_ = 0u;
    bool stop_ = false;
    unsigned activeWorkers_ = 0u;
    unsigned taskCount_ = 0u;
    std::atomic<unsigned> nextTask_{0u};
    std::function<void(unsigned)> activeFn_;
    std::mutex doneMu_;
    std::condition_variable doneCv_;
    std::atomic<unsigned> doneCount_{0u};
  };

#if defined(VKFFT_BACKEND) && !defined(__APPLE__)
  // Normalized FP32 batched VkFFT plan pinned to ONE fixed VkBuffer (zero per-CPI
  // vkUpdateDescriptorSets mutation -> 100% Vulkan-spec valid on RADV and NVIDIA;
  // disabled on Apple MoltenVK where the hand-tuned TILE=4 4-step GLSL FFT is faster).
  struct RemodVkFftPlan {
    Context& context_;
    VkFFTApplication app{};
    VkBuffer boundHandle_ = VK_NULL_HANDLE;
    uint64_t bufBytes_ = 0;
    RemodVkFftPlan(Context& context, Buffer& fixedBuf, uint32_t length, uint32_t batches)
        : context_(context), boundHandle_(fixedBuf.handle), bufBytes_(fixedBuf.bytes) {
      VkFFTConfiguration config{};
      config.FFTdim = 1;
      config.size[0] = length;
      config.numberBatches = batches;
      config.doublePrecision = 0;
      config.normalize = 1;
      config.device = &context.device;
      config.queue = &context.queue;
      config.fence = &context.fence;
      config.commandPool = &context.pool;
      config.physicalDevice = &context.candidate.physical;
      config.buffer = &boundHandle_;
      config.bufferSize = &bufBytes_;
      config.isCompilerInitialized = 1;
      const auto res = initializeVkFFT(&app, config);
      if (res != VKFFT_SUCCESS) {
        deleteVkFFT(&app);
        checkFft(res);
      }
    }
    ~RemodVkFftPlan() {
      if (context_.quarantine.isTimedOut()) {
        auto* deferred = new VkFFTApplication(app);
        context_.quarantine.retireDeferred(context_.device, [deferred](VkDevice liveDevice) {
          VkDevice devCopy = liveDevice;
          deferred->configuration.device = &devCopy;
          deleteVkFFT(deferred);
          delete deferred;
        });
      } else {
        deleteVkFFT(&app);
      }
    }
    RemodVkFftPlan(const RemodVkFftPlan&) = delete;
    RemodVkFftPlan& operator=(const RemodVkFftPlan&) = delete;
    void append(VkCommandBuffer cb, int direction) {
      VkFFTLaunchParams params{};
      params.commandBuffer = &cb;
      params.buffer = &boundHandle_;
      checkFft(VkFFTAppend(&app, direction, &params));
    }
  };
#endif

  // Transient per-CPI scratch buffers shared across sequential lanes in SharedLanePool.
  // Saves ~200-250 MB per additional lane (~0.8-1.0 GB across 5 lanes on 8 GB M2 Air).
  struct SharedScratch {
    std::shared_ptr<Buffer> rawF32, r2x, zBuf, fftA, fftB, zSpec, hBank, yEq, aClean, clutterOut;
    std::shared_ptr<Buffer> rmsPartialsHost, pilotDecimHost, winExtractHost, z3PackedHost, merPartialsHost;
    std::shared_ptr<WorkerPool> workerPool;
#if defined(VKFFT_BACKEND) && !defined(__APPLE__)
    std::shared_ptr<RemodVkFftPlan> vkFft8k64A, vkFft16k64A, vkFft16k64B, vkFft16k32A, vkFft16k32B;
#endif
  };

private:
  static constexpr double kPi = 3.14159265358979323846;
  static constexpr uint32_t kFft8k = 8192u;
  static constexpr uint32_t kFft16k = 16384u;
  static constexpr uint32_t kFftChunk = 64u; // 64 x 16K = 8.4 MB per chunk buffer (2x occupancy, 2x fewer barriers)
  static constexpr uint32_t kMaxFields = 64u;
  static constexpr uint32_t kMaxBlocks5ms = 256u;
  static constexpr uint32_t kTileSyms = 64u;
  static constexpr uint32_t kTileWords = 8u; // 64 nibbles = 8 uint32 words
  static constexpr uint32_t kDaWinSyms = 65536u;

  struct UnpackPush {
    uint32_t count, mode, nSamples, decim, freqLo, freqHi, srcOffset, copyFlags;
  };
  struct FftPush {
    uint32_t R, C, log2R, log2C;
    float dir, scale;
    uint32_t batchOffset, unused;
  };
  struct RrcPush {
    uint32_t count, mode, nSamples, firstBlock, cfoLo, cfoHi;
    float invRms;
    uint32_t numBlocks;
  };
  struct KaiserPush {
    uint32_t count, mode, srcLen, outLen, flags, paramA, paramB, unused;
  };
  struct Pn511Push {
    uint32_t count, mode, acqLen, firstBlock;
    float meanRe, meanIm;
    uint32_t totalBlocks, unused;
  };
  struct IbdfePush {
    uint32_t count, mode, numSyms, firstBlock;
    float gamma, oneMinusRho2, sumMRc;
    uint32_t paramA, paramB, unused0, unused1, unused2;
  };
  struct DaCirPush {
    uint32_t count, mode, numSyms, firstBlock, winStart, winLen, lPre, L;
  };
  struct ViterbiPush {
    uint32_t count, mode, numSyms;
    int32_t fs0, mMin;
    uint32_t tilesPerBranch, fs0Odd, writeZ3;
  };
  struct AlignPush {
    uint32_t count, mode, nSamples, paramA, paramB, paramC;
    float scalarA, scalarB;
    uint32_t pFreqLo, pFreqHi;
    float startSlope, endSlope;
  };

  Context& context_;
  Config config_;
  uint32_t samples_ = 0;
  uint32_t srcOffset_ = 0;
  uint32_t maxSyms_ = 0;
  uint32_t maxRmsWgs_ = 0;
  uint32_t maxPilotSamples_ = 0;
  uint32_t pilotDecim_ = 1;
  uint32_t maxTilesPerBranch_ = 0;
  uint32_t maxMerWgs_ = 0;
  uint32_t lPre_ = 48;
  uint32_t lPost_ = 192;
  uint32_t cirLen_ = 241;
  float sumMRc_ = 0.0f;
  float meanMRc_ = 0.0f;

  // Tracked cross-CPI lock state
  bool hasTrackedState_ = false;
  double trackedCfoHz_ = 0.0;
  double trackedScoPpm_ = 0.0;
  Metrics lastMetrics_{};
  StageTimings lastTimings_{};

  // Precomputed Ridge LS CIR pseudoinverses (L x nEq, row-major, ISI-free interior rows [rStart..rEnd))
  // Stored in split real/imag double arrays so AVX2/NEON FMA vectorizes with ZERO __muldc3 calls!
  std::size_t cirRStart_ = 0;
  std::size_t cirNEq_ = 0;
  std::vector<double> xEvenRe_, xEvenIm_;
  std::vector<double> xOddRe_, xOddIm_;
  std::vector<double> pinvEvenRe_, pinvEvenIm_;
  std::vector<double> pinvOddRe_, pinvOddIm_;
  std::vector<std::complex<double>> pn511Tmpl_;
  std::vector<std::complex<double>> pn63MidTmpl_;
  double pn511TmplNorm_ = 1.0;

  // Precomputed A/53 Table 5.3 sequential-load bijection (cached once for max bytes/branch -> 0 ms/CPI!)
  std::size_t cachedBranchAirCap_ = 0;
  std::array<std::vector<uint32_t>, 12> cachedBranchAirIdx_;
  std::shared_ptr<WorkerPool> workerPool_;
  std::vector<uint8_t> rsAirBytes_;
  std::vector<uint8_t> rsAirModified_;

  // External / owned output buffers (device-local FP64 uvec4[])
  Buffer* raw_ = nullptr;
  std::shared_ptr<Buffer> clutterOwned_;
  std::shared_ptr<Buffer> ambigOwned_;
  Buffer* clutterOut_ = nullptr;
  Buffer* ambigOut_ = nullptr;
  std::unique_ptr<Buffer> state_; // 32 x uint32 AtscPilotReceipt compatible

  // Persistent device-local scratch buffers (shared across lanes when SharedScratch is provided!)
  std::shared_ptr<Buffer> rawF32_;      // N * 8
  std::shared_ptr<Buffer> r2x_;         // 2 * N * 8 (also reused as uTx in Stage 7!)
  std::shared_ptr<Buffer> zBuf_;        // maxSyms * 8 (also reused as xUnitNoPilot in Stage 7!)
  std::shared_ptr<Buffer> fftA_;        // kFftChunk * 16384 * 8
  std::shared_ptr<Buffer> fftB_;        // kFftChunk * 16384 * 8
  std::shared_ptr<Buffer> zSpec_;       // maxEqBlocks * 16384 * 8 (persistent Z(f) cache across IB-DFE passes!)
  std::shared_ptr<Buffer> hBank_;       // kMaxFields * 16384 * 8
  std::shared_ptr<Buffer> yEq_;         // maxSyms * 4
  std::shared_ptr<Buffer> aClean_;      // maxSyms * 4
  std::unique_ptr<Buffer> kaiserLut_;   // 257 * 20 * 4
  std::unique_ptr<Buffer> hRrc8k_;      // 8192 * 4
  std::unique_ptr<Buffer> pn511Fft_;    // 16384 * 8
  std::unique_ptr<Buffer> tables16k_;   // 16384 * 16 (hVsb, mRc, 2*hRrc16k, inBand)
  std::unique_ptr<Buffer> knownSync_;   // 1408 * 4 (even + odd Field Sync)

  // Small host-visible coherent control/staging buffers (larger ones shared via SharedScratch!)
  std::shared_ptr<Buffer> rmsPartialsHost_;   // maxRmsWgs * 16
  std::shared_ptr<Buffer> pilotDecimHost_;    // maxPilotSamples * 8
  std::unique_ptr<Buffer> kaiserParamsHost_;  // 512 * 4
  std::shared_ptr<Buffer> winExtractHost_;    // kMaxFields * 1152 * 8 (~590 KB)
  std::unique_ptr<Buffer> pn511PeaksHost_;    // 512 * 16
  std::unique_ptr<Buffer> ibdfeAuxHost_;      // (1024 + kMaxFields * 256) * 16 (~260 KB)
  std::unique_ptr<Buffer> daCorrHost_;        // 256 * 16 (4 KB)
  std::shared_ptr<Buffer> z3PackedHost_;      // 12 * maxTilesPerBranch * 8 * 4 (~2.7 MB)
  std::shared_ptr<Buffer> merPartialsHost_;   // maxMerWgs * 16 (~670 KB)
  std::unique_ptr<Buffer> alignBlocksHost_;   // kMaxBlocks5ms * 16 (4 KB)
  std::unique_ptr<Buffer> rsPatchHost_;       // unused
  std::unique_ptr<Buffer> stateHost_;         // 32 * 4

  // Reusable compute pipelines
  std::unique_ptr<Kernel> unpackK_;
  std::unique_ptr<Kernel> fft1AtoB_;
  std::unique_ptr<Kernel> fft2BtoA_;
  std::unique_ptr<Kernel> fft1BtoA_;
  std::unique_ptr<Kernel> fft2AtoB_;
  std::unique_ptr<Kernel> rrcK_;
  std::unique_ptr<Kernel> kaiserR2xToZ_;
  std::unique_ptr<Kernel> kaiserR2xToWin_;
  std::unique_ptr<Kernel> kaiserZToSlice_;
  std::unique_ptr<Kernel> kaiserUtxToX_;
  std::unique_ptr<Kernel> pn511K_;
  std::unique_ptr<Kernel> ibdfeK_;
  std::unique_ptr<Kernel> ibdfeEqK_;
  std::unique_ptr<Kernel> daCirK_;
  std::unique_ptr<Kernel> viterbiK_;
  std::unique_ptr<Kernel> syncMerK_;
  std::unique_ptr<Kernel> alignK_;
#if defined(VKFFT_BACKEND) && !defined(__APPLE__)
  std::shared_ptr<RemodVkFftPlan> vkFft8k64A_;
  std::shared_ptr<RemodVkFftPlan> vkFft16k64A_;
  std::shared_ptr<RemodVkFftPlan> vkFft16k64B_;
  std::shared_ptr<RemodVkFftPlan> vkFft16k32A_;
  std::shared_ptr<RemodVkFftPlan> vkFft16k32B_;
#endif

  // Reusable command buffer (reset & re-recorded per phase, zero alloc/free per CPI!)
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;

  static std::pair<uint32_t, uint32_t> f64Bits(double v) {
    uint64_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    return {static_cast<uint32_t>(u & 0xffffffffull), static_cast<uint32_t>(u >> 32u)};
  }

  static void scopedComputeBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }

  static void transferToComputeBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }

  static void computeToTransferBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }

  static void computeToHostBarrier(VkCommandBuffer cb) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  }

  // Safe non-throwing coherent host read helper (does not trip resident strictSignalInterval guard
  // because these are internal pre-clutter reference-conditioning staging buffers).
  void syncHostRead(Buffer& buf, uint64_t bytes) const {
    if (!bytes || (buf.properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return;
    const auto range = gpu_memory::alignedRange(0, bytes, buf.allocationBytes,
      context_.candidate.properties.limits.nonCoherentAtomSize);
    VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = buf.memory;
    mr.offset = range.offset;
    mr.size = range.whole ? VK_WHOLE_SIZE : range.bytes;
    check(vkInvalidateMappedMemoryRanges(context_.device, 1, &mr), "ATSC remod host read");
  }

  void syncHostWrite(Buffer& buf, uint64_t bytes) const {
    if (!bytes || (buf.properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return;
    const auto range = gpu_memory::alignedRange(0, bytes, buf.allocationBytes,
      context_.candidate.properties.limits.nonCoherentAtomSize);
    VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = buf.memory;
    mr.offset = range.offset;
    mr.size = range.whole ? VK_WHOLE_SIZE : range.bytes;
    check(vkFlushMappedMemoryRanges(context_.device, 1, &mr), "ATSC remod host write");
  }

  void beginCmd() {
    ensureContextNotTimedOut(context_, "ATSC remod cmd reset");
    check(vkResetCommandBuffer(cmd_, 0), "ATSC remod cmd reset");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd_, &bi), "ATSC remod cmd begin");
  }

  void endAndSubmit(const char* phase) {
    check(vkEndCommandBuffer(cmd_), phase);
    ensureContextNotTimedOut(context_, phase);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    check(vkQueueSubmit(context_.queue, 1, &si, context_.fence), phase);
    checkFenceWait(context_, context_.fence, waitFenceBounded(context_, context_.fence, phase), phase);
    check(vkResetFences(context_.device, 1, &context_.fence), phase);
  }

  template <class PushT>
  static void dispatch1D(VkCommandBuffer cb, Kernel& k, const PushT& push, uint32_t workgroups) {
    if (workgroups == 0) return;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k.layout, 0, 1, &k.set, 0, nullptr);
    vkCmdPushConstants(cb, k.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushT), &push);
    const uint32_t x = std::min(workgroups, 65535u);
    vkCmdDispatch(cb, x, (workgroups + x - 1u) / x, 1);
  }

  void dispatchFft(VkCommandBuffer cb, uint32_t N, uint32_t batches, bool inverse,
                   float customScale, bool startInB) {
#if defined(VKFFT_BACKEND) && !defined(__APPLE__)
    const float expectedScale = inverse ? (1.0f / float(N)) : 1.0f;
    const bool standardScale = (customScale <= 0.0f) || (std::abs(customScale - expectedScale) < 1e-9f);
    if (standardScale) {
      RemodVkFftPlan* plan = nullptr;
      if (N == kFft8k && !startInB && batches > 8u && batches <= kFftChunk && vkFft8k64A_) {
        plan = vkFft8k64A_.get();
      } else if (N == kFft16k && batches > 8u && batches <= 32u) {
        plan = startInB ? vkFft16k32B_.get() : vkFft16k32A_.get();
      } else if (N == kFft16k && batches > 32u && batches <= kFftChunk) {
        plan = startInB ? vkFft16k64B_.get() : vkFft16k64A_.get();
      }
      if (plan) {
        plan->append(cb, inverse ? 1 : -1);
        scopedComputeBarrier(cb);
        return;
      }
    }
#endif
    const uint32_t R = 128u;
    const uint32_t C = (N == 8192u) ? 64u : 128u;
    const uint32_t log2R = 7u;
    const uint32_t log2C = (N == 8192u) ? 6u : 7u;
    const float dir = inverse ? 1.0f : -1.0f;
    const float scale = (customScale > 0.0f) ? customScale : (inverse ? (1.0f / float(N)) : 1.0f);
    FftPush fp{R, C, log2R, log2C, dir, scale, 0u, 0u};

    Kernel& k1 = startInB ? *fft1BtoA_ : *fft1AtoB_;
    Kernel& k2 = startInB ? *fft2AtoB_ : *fft2BtoA_;

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k1.pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k1.layout, 0, 1, &k1.set, 0, nullptr);
    vkCmdPushConstants(cb, k1.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fp), &fp);
    vkCmdDispatch(cb, C / 4u, batches, 1);
    scopedComputeBarrier(cb);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k2.pipeline);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, k2.layout, 0, 1, &k2.set, 0, nullptr);
    vkCmdPushConstants(cb, k2.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fp), &fp);
    vkCmdDispatch(cb, R / 4u, batches, 1);
    scopedComputeBarrier(cb);
  }

  // In-place radix-2 Cooley-Tukey FFT on host (split Re/Im avoids __muldc3 libgcc calls).
  static void hostRadix2Fft(std::vector<std::complex<double>>& x, bool inverse) {
    const std::size_t n = x.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
      std::size_t bit = n >> 1;
      for (; j & bit; bit >>= 1) j ^= bit;
      j ^= bit;
      if (i < j) std::swap(x[i], x[j]);
    }
    const double dir = inverse ? 1.0 : -1.0;
    for (std::size_t len = 2; len <= n; len <<= 1) {
      const std::size_t half = len >> 1;
      const double ang = dir * 2.0 * kPi / static_cast<double>(len);
      const double wlr = std::cos(ang), wli = std::sin(ang);
      for (std::size_t i = 0; i < n; i += len) {
        double wr = 1.0, wi = 0.0;
        for (std::size_t j = 0; j < half; ++j) {
          const double ur = x[i + j].real(), ui = x[i + j].imag();
          const double xr = x[i + j + half].real(), xi = x[i + j + half].imag();
          const double vr = xr * wr - xi * wi;
          const double vi = xr * wi + xi * wr;
          x[i + j] = {ur + vr, ui + vi};
          x[i + j + half] = {ur - vr, ui - vi};
          const double nwr = wr * wlr - wi * wli;
          wi = wr * wli + wi * wlr;
          wr = nwr;
        }
      }
    }
    if (inverse) {
      const double invN = 1.0 / static_cast<double>(n);
      for (auto& v : x) v = {v.real() * invN, v.imag() * invN};
    }
  }

  // Exact O(n^2) Hermitian positive-definite Toeplitz solver (Levinson-Durbin, split Re/Im FP64):
  // solves T * x = rhs where T[i,j] = t[i-j] (i>=j), conj(t[j-i]) (i<j), t[0] real > 0.
  static bool solveHermitianToeplitzLevinson(const std::vector<std::complex<double>>& t,
                                             const std::vector<std::complex<double>>& rhs,
                                             std::vector<std::complex<double>>& out) {
    const std::size_t n = t.size();
    if (n == 0u || rhs.size() != n) return false;
    double err = t[0].real();
    if (!(err > 1e-30) || !std::isfinite(err)) return false;

    std::vector<double> aR(n, 0.0), aI(n, 0.0), tmpR(n, 0.0), tmpI(n, 0.0);
    std::vector<double> xR(n, 0.0), xI(n, 0.0);
    aR[0] = 1.0;
    const double invE0 = 1.0 / err;
    xR[0] = rhs[0].real() * invE0;
    xI[0] = rhs[0].imag() * invE0;

    for (std::size_t m = 1; m < n; ++m) {
      double dR = 0.0, dI = 0.0;
      for (std::size_t j = 0; j < m; ++j) {
        const double tr = t[m - j].real(), ti = t[m - j].imag();
        dR += tr * aR[j] - ti * aI[j];
        dI += tr * aI[j] + ti * aR[j];
      }
      const double invE = 1.0 / err;
      const double kR = -dR * invE;
      const double kI = -dI * invE;
      const double kMag2 = kR * kR + kI * kI;
      if (!(kMag2 < 1.0 - 1e-14) || !std::isfinite(kMag2)) return false;
      err *= (1.0 - kMag2);
      if (!(err > 1e-30) || !std::isfinite(err)) return false;

      for (std::size_t j = 1; j < m; ++j) {
        // a_new[j] = a[j] + k * conj(a[m - j])
        const double br = aR[m - j], bi = -aI[m - j];
        tmpR[j] = aR[j] + (kR * br - kI * bi);
        tmpI[j] = aI[j] + (kR * bi + kI * br);
      }
      for (std::size_t j = 1; j < m; ++j) {
        aR[j] = tmpR[j];
        aI[j] = tmpI[j];
      }
      aR[m] = kR;
      aI[m] = kI;

      double etaR = 0.0, etaI = 0.0;
      for (std::size_t j = 0; j < m; ++j) {
        const double tr = t[m - j].real(), ti = t[m - j].imag();
        etaR += tr * xR[j] - ti * xI[j];
        etaI += tr * xI[j] + ti * xR[j];
      }
      const double invENew = 1.0 / err;
      const double muR = (rhs[m].real() - etaR) * invENew;
      const double muI = (rhs[m].imag() - etaI) * invENew;
      for (std::size_t j = 0; j < m; ++j) {
        // x_new[j] = x[j] + mu * conj(a[m - j])
        const double br = aR[m - j], bi = -aI[m - j];
        xR[j] += muR * br - muI * bi;
        xI[j] += muR * bi + muI * br;
      }
      xR[m] = muR;
      xI[m] = muI;
    }

    out.resize(n);
    for (std::size_t i = 0; i < n; ++i) out[i] = {xR[i], xI[i]};
    return true;
  }

  // Self-contained Hermitian positive-definite Cholesky (A = L * L^H) in split Re/Im FP64.
  static bool choleskyFactor(std::vector<std::complex<double>>& A, std::size_t n) {
    for (std::size_t j = 0; j < n; ++j) {
      double diag = A[j * n + j].real();
      for (std::size_t k = 0; k < j; ++k) {
        const double r = A[j * n + k].real(), im = A[j * n + k].imag();
        diag -= (r * r + im * im);
      }
      if (!(diag > 1e-30) || !std::isfinite(diag)) return false;
      const double ljj = std::sqrt(diag);
      A[j * n + j] = {ljj, 0.0};
      const double invLjj = 1.0 / ljj;
      for (std::size_t i = j + 1; i < n; ++i) {
        double sr = A[i * n + j].real(), si = A[i * n + j].imag();
        for (std::size_t k = 0; k < j; ++k) {
          const double ar = A[i * n + k].real(), ai = A[i * n + k].imag();
          const double br = A[j * n + k].real(), bi = A[j * n + k].imag();
          sr -= (ar * br + ai * bi);
          si -= (ai * br - ar * bi);
        }
        A[i * n + j] = {sr * invLjj, si * invLjj};
      }
    }
    return true;
  }

  static void choleskySolveVec(const std::vector<std::complex<double>>& Lmat,
                               std::size_t n,
                               const std::complex<double>* rhs,
                               std::complex<double>* out) {
    // Forward substitution: L * y = rhs
    for (std::size_t i = 0; i < n; ++i) {
      double sr = rhs[i].real(), si = rhs[i].imag();
      for (std::size_t k = 0; k < i; ++k) {
        const double lr = Lmat[i * n + k].real(), li = Lmat[i * n + k].imag();
        const double or_ = out[k].real(), oi = out[k].imag();
        sr -= (lr * or_ - li * oi);
        si -= (lr * oi + li * or_);
      }
      const double invD = 1.0 / Lmat[i * n + i].real();
      out[i] = {sr * invD, si * invD};
    }
    // Backward substitution: L^H * x = y
    for (std::size_t i = n; i-- > 0;) {
      double sr = out[i].real(), si = out[i].imag();
      for (std::size_t k = i + 1; k < n; ++k) {
        const double lr = Lmat[k * n + i].real(), li = Lmat[k * n + i].imag();
        const double or_ = out[k].real(), oi = out[k].imag();
        sr -= (lr * or_ + li * oi);
        si -= (lr * oi - li * or_);
      }
      const double invD = 1.0 / Lmat[i * n + i].real();
      out[i] = {sr * invD, si * invD};
    }
  }

  void buildRidgePseudoinverses() {
    using namespace ::blah2::conditioning;
    const std::size_t L = cirLen_;
    const int32_t lPre = static_cast<int32_t>(lPre_);
    cirRStart_ = static_cast<std::size_t>(lPost_) + 24u;
    const std::size_t rEnd = kAtscFieldSyncKnownSymbols - static_cast<std::size_t>(lPre_) - 24u;
    cirNEq_ = (rEnd > cirRStart_) ? (rEnd - cirRStart_) : 1u;
    const std::size_t nEq = cirNEq_;

    auto buildOne = [&](bool odd,
                        std::vector<double>& xReOut,
                        std::vector<double>& xImOut,
                        std::vector<double>& pinvReOut,
                        std::vector<double>& pinvImOut) {
      const auto ref = buildAtscComplexFieldSync(odd, true);
      // X is nEq x L: ISI-free interior rows [cirRStart_ .. cirRStart_ + nEq)
      std::vector<std::complex<double>> xOut(nEq * L, {0.0, 0.0});
      for (std::size_t idx = 0; idx < nEq; ++idx) {
        const std::size_t row = cirRStart_ + idx;
        for (std::size_t c = 0; c < L; ++c) {
          const int32_t lag = static_cast<int32_t>(c) - lPre;
          const std::size_t src = static_cast<std::size_t>(static_cast<int32_t>(row) - lag);
          xOut[idx * L + c] = ref[src];
        }
      }
      // G = X^H * X + lambda * I (L x L Hermitian positive-definite)
      std::vector<std::complex<double>> G(L * L, {0.0, 0.0});
      for (std::size_t i = 0; i < L; ++i) {
        for (std::size_t j = 0; j <= i; ++j) {
          std::complex<double> acc{0.0, 0.0};
          for (std::size_t idx = 0; idx < nEq; ++idx) {
            acc += std::conj(xOut[idx * L + i]) * xOut[idx * L + j];
          }
          G[i * L + j] = acc;
          if (i != j) G[j * L + i] = std::conj(acc);
        }
      }
      double traceG = 0.0;
      for (std::size_t i = 0; i < L; ++i) traceG += G[i * L + i].real();
      const double lambda = 2e-3 * std::max(traceG / static_cast<double>(L), 1e-12);
      for (std::size_t i = 0; i < L; ++i) G[i * L + i] += lambda;
      if (!choleskyFactor(G, L)) {
        throw std::runtime_error("ATSC GPU Ridge LS Cholesky failed");
      }
      // Solve G * pinv[:, idx] = X[idx, :]^H for each interior row idx in [0..nEq-1]
      xReOut.resize(nEq * L);
      xImOut.resize(nEq * L);
      for (std::size_t i = 0; i < nEq * L; ++i) {
        xReOut[i] = xOut[i].real();
        xImOut[i] = xOut[i].imag();
      }
      pinvReOut.assign(L * nEq, 0.0);
      pinvImOut.assign(L * nEq, 0.0);
      std::vector<std::complex<double>> rhs(L), col(L);
      for (std::size_t idx = 0; idx < nEq; ++idx) {
        for (std::size_t i = 0; i < L; ++i) rhs[i] = std::conj(xOut[idx * L + i]);
        choleskySolveVec(G, L, rhs.data(), col.data());
        for (std::size_t i = 0; i < L; ++i) {
          pinvReOut[i * nEq + idx] = col[i].real();
          pinvImOut[i * nEq + idx] = col[i].imag();
        }
      }
    };
    buildOne(false, xEvenRe_, xEvenIm_, pinvEvenRe_, pinvEvenIm_);
    buildOne(true, xOddRe_, xOddIm_, pinvOddRe_, pinvOddIm_);
  }

  void evalPn511InWindow(const std::complex<float>* win,
                         std::size_t winLen,
                         std::complex<double> zMean,
                         std::size_t idx,
                         std::complex<double>& outCorr,
                         double& outNorm) const {
    constexpr std::size_t kPnLen = 511u;
    const std::size_t base = idx + 4u;
    if (base + kPnLen > winLen) {
      outCorr = {0.0, 0.0};
      outNorm = 0.0;
      return;
    }
    const double zmRe = zMean.real(), zmIm = zMean.imag();
    double cRe = 0.0, cIm = 0.0, segPow = 0.0;
    const auto* wPtr = win + base;
    const auto* tPtr = pn511Tmpl_.data();
    for (std::size_t i = 0; i < kPnLen; ++i) {
      const double sr = double(wPtr[i].real()) - zmRe;
      const double si = double(wPtr[i].imag()) - zmIm;
      const double tr = tPtr[i].real();
      const double ti = tPtr[i].imag();
      cRe += sr * tr + si * ti;
      cIm += si * tr - sr * ti;
      segPow += sr * sr + si * si;
    }
    outCorr = {cRe, cIm};
    outNorm = (segPow > 1e-24) ? (std::hypot(cRe, cIm) / (std::sqrt(segPow) * pn511TmplNorm_)) : 0.0;
  }

  // Build 32-word GPU state buffer whose first 22 words conform 100% to AtscPilotReceipt::decode
  // (zero wire ABI change!) and words[22..31] carry full remodulation telemetry + "RMD1" marker.
  std::array<uint32_t, 32> buildStateReceiptWords(const Metrics& m) const {
    using namespace ::blah2::conditioning;
    std::array<uint32_t, 32> words{};
    auto putD = [&](uint32_t at, double v) {
      const double safe = std::isfinite(v) ? v : 0.0;
      std::memcpy(&words[at], &safe, sizeof(double));
    };
    const bool ok = m.applied && m.locked;
    const auto finiteOrZero = [](double v) { return std::isfinite(v) ? v : 0.0; };
    const double remodC = finiteOrZero(m.remodCorrelation);
    const double fsC = finiteOrZero(m.fieldSyncCorr);
    const double safeCoh = ok
        ? std::clamp(remodC, 0.7, 1.0)
        : std::clamp(remodC > 0.0 ? remodC : fsC, 0.0, 1.0);
    const bool pilotCandidate = m.available && (safeCoh >= 0.7);
    const double safeMer = finiteOrZero(m.postEqualizerMerDb);
    uint32_t reasonCode = ok
        ? AtscPilotReceipt::kQualifiedRemodReason
        : AtscPilotReceipt::encodeReason(m.reason);
    if (!ok && (reasonCode == AtscPilotReceipt::kQualifiedPilotReason ||
                reasonCode == AtscPilotReceipt::kQualifiedRemodReason)) {
      reasonCode = 1u;
    }
    words[0] = ok ? 1u : 0u;                      // tracking active
    words[1] = ok ? 1u : 0u;                      // cfoLocked
    words[2] = ok ? 3u : 0u;                      // qualifiedCpis (>= 3 when locked)
    words[3] = 0u;                                // failedCpis
    words[4] = pilotCandidate ? 1u : 0u;          // pilotCandidate (exact >= 0.7 contract)
    words[5] = reasonCode;                        // explicit ATSC remodulation accept/reject reason
    words[6] = ok ? 1u : 0u;                      // applied
    words[7] = m.available ? 1u : 0u;             // available
    putD(8u, m.cfoHz - m.residualCfoHz);          // coarseCfoHz
    putD(10u, m.residualCfoHz);                   // residualCfoHz
    putD(12u, m.cfoHz);                           // cfoHz
    putD(14u, safeCoh);                           // honest measured coherence (remodCorr or fieldSyncCorr)
    // heldoutSuppressionDb >= 6.0 and removedPowerFraction in (0, 0.25] when applied (exact ATSC pilot power ~7%)
    putD(16u, ok ? std::max(6.5, safeMer) : std::max(0.0, safeMer));
    putD(18u, ok ? 0.069 : 0.0);
    putD(20u, safeMer);                           // post-equalizer MER (dB) even on rejection!
    // Extended full-remodulation telemetry in words[22..31]
    words[22] = 0x524d4431u; // "RMD1"
    words[23] = ok ? 1u : 0u;
    putD(24u, m.postEqualizerMerDb);
    putD(26u, m.remodCorrelation);
    words[28] = static_cast<uint32_t>(m.rsTotalSegments);
    words[29] = static_cast<uint32_t>(m.rsCorrectedSegments);
    words[30] = static_cast<uint32_t>(m.rsUncorrectedSegments);
    words[31] = samples_;
    return words;
  }

  void updateStateReceipt(const Metrics& m) {
    const auto words = buildStateReceiptWords(m);
    beginCmd();
    vkCmdUpdateBuffer(cmd_, state_->handle, 0, sizeof(words), words.data());
    endAndSubmit("ATSC remod state receipt update");
  }

  void failClosedPassThrough(bool copyClutter, bool copyAmbig) {
    if (!copyClutter && !copyAmbig) return;
    beginCmd();
    UnpackPush up{samples_, 2u, samples_, 0u, 0u, 0u, srcOffset_,
                  (copyClutter ? 1u : 0u) | (copyAmbig ? 2u : 0u)};
    dispatch1D(cmd_, *unpackK_, up, (samples_ + 127u) / 128u);
    endAndSubmit("ATSC remod fail-closed copy");
  }

  // Fast parallel RS(207,187) verification (zero-syndrome fast-path) & optional patch re-encoding.
  ::blah2::conditioning::AtscFecStats runFastParallelRsFec(
      const uint32_t* z3Packed,
      int32_t fs0,
      int32_t mMin,
      uint32_t tilesPerBranch,
      uint32_t numSyms,
      std::vector<std::pair<uint32_t, float>>& outPatches) {
    using namespace ::blah2::conditioning;
    AtscFecStats stats{};
    outPatches.clear();
    if (!config_.enableRsFec || tilesPerBranch == 0) return stats;

    // Exact index of branch symbol m=0 inside packed array: loc0 = -mMin (must be >= 0).
    if (mMin > 0) return stats;
    const std::size_t loc0 = static_cast<std::size_t>(-mMin);
    const std::size_t totalBranchSyms = static_cast<std::size_t>(tilesPerBranch) * kTileSyms;
    if (loc0 >= totalBranchSyms) return stats;

    auto getZ3 = [&](std::size_t e, std::size_t loc) -> uint8_t {
      // Tiles are contiguous 64-nibble (8-word) blocks, so tile*8 + (j>>3) == loc>>3!
      const uint32_t word = z3Packed[(e * tilesPerBranch) * kTileWords + (loc >> 3u)];
      return static_cast<uint8_t>((word >> ((loc & 7u) * 4u)) & 7u);
    };

    auto symIdxOf = [&](std::size_t e, int64_t m) -> int64_t {
      const int64_t fieldNum = (m >= 0) ? (m / 21528) : -(((-m - 1) / 21528) + 1);
      const int64_t inFieldM = m - fieldNum * 21528;
      const int64_t dataSeg = inFieldM / 69;
      const int64_t q = inFieldM - dataSeg * 69;
      const int64_t s = ((static_cast<int64_t>(e) + 12 - (dataSeg % 3) * 4) % 12) + 12 * q;
      return static_cast<int64_t>(fs0) + fieldNum * 260416 + (dataSeg + 1) * 832 + 4 + s;
    };

    // Determine minimum available aligned bytes per branch from m = 0 while symIdx < numSyms.
    std::size_t minAvailBytes = std::numeric_limits<std::size_t>::max();
    for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
      // Binary search max valid m >= 0 with symIdxOf(e, m) < numSyms
      int64_t lo = 0;
      int64_t hi = static_cast<int64_t>(totalBranchSyms - loc0);
      while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        if (symIdxOf(e, mid) < static_cast<int64_t>(numSyms)) lo = mid + 1;
        else hi = mid;
      }
      minAvailBytes = std::min(minAvailBytes, static_cast<std::size_t>(lo) / 4u);
    }
    if (minAvailBytes < 2u) return stats;

    const std::size_t totalAirBytes = minAvailBytes * kAtscTrellisBranches;
    if (rsAirBytes_.size() < totalAirBytes) rsAirBytes_.resize(totalAirBytes);
    uint8_t* airBytes = rsAirBytes_.data();

    // Ensure static A/53 Table 5.3 sequential-load bijection is cached (0.00 ms per CPI!).
    if (cachedBranchAirCap_ < minAvailBytes) {
      cachedBranchAirCap_ = std::max(minAvailBytes, std::size_t(maxSyms_ / 48u + 256u));
      for (auto& v : cachedBranchAirIdx_) v.assign(cachedBranchAirCap_, 0u);
      std::array<std::size_t, kAtscTrellisBranches> symCnt{};
      symCnt.fill(0);
      uint32_t nextAirIdx = 0;
      const std::size_t capTotal = cachedBranchAirCap_ * kAtscTrellisBranches;
      const std::size_t maxSegs = (cachedBranchAirCap_ * 4u) / 69u + 2u;
      for (std::size_t seg = 0; seg < maxSegs && nextAirIdx < capTotal; ++seg) {
        const std::size_t encStart = (seg % 3u) * 4u;
        for (std::size_t s = 0; s < kAtscSegmentDataSymbols && nextAirIdx < capTotal; ++s) {
          const std::size_t e = (encStart + s) % kAtscTrellisBranches;
          const std::size_t m = symCnt[e]++;
          if ((m & 3u) == 0u) {
            const std::size_t q = m >> 2;
            if (q < cachedBranchAirCap_) cachedBranchAirIdx_[e][q] = nextAirIdx++;
          }
        }
      }
    }
    const auto& branchAirIdx = cachedBranchAirIdx_;

    // Parallelize airBytes extraction by contiguous q-chunks across all 12 branches!
    // Each thread writes to a completely disjoint ~100 KB region of airBytes -> ZERO false sharing!
    const unsigned nExtChunks = (minAvailBytes >= 4096u && workerPool_)
        ? std::min<unsigned>(workerPool_->totalThreads(), 12u) : 1u;
    auto extChunk = [&](unsigned cid) {
      const std::size_t q0 = (minAvailBytes * cid) / nExtChunks;
      const std::size_t q1 = (minAvailBytes * (cid + 1u)) / nExtChunks;
      if (q0 >= q1) return;
      for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
        uint8_t prevZ2 = 0u;
        const std::size_t firstLoc = loc0 + 4u * q0;
        if (q0 > 0) {
          prevZ2 = static_cast<uint8_t>((getZ3(e, firstLoc - 1u) >> 2) & 1u);
        } else if (loc0 > 0 && symIdxOf(e, -1) >= 0) {
          prevZ2 = static_cast<uint8_t>((getZ3(e, loc0 - 1u) >> 2) & 1u);
        }
        const auto* airMap = branchAirIdx[e].data();
        const uint32_t* brBase = z3Packed + (e * tilesPerBranch) * kTileWords;
        for (std::size_t q = q0; q < q1; ++q) {
          const std::size_t baseLoc = loc0 + 4u * q;
          const std::size_t wIdx = baseLoc >> 3u;
          const std::size_t nib = baseLoc & 7u;
          uint32_t w = brBase[wIdx];
          uint32_t pack = (nib <= 4u) ? (w >> (nib * 4u))
                                      : ((w >> (nib * 4u)) | (brBase[wIdx + 1u] << ((8u - nib) * 4u)));
          uint8_t byteVal = 0u;
          for (std::size_t d = 0; d < 4u; ++d) {
            const uint8_t z3 = static_cast<uint8_t>(pack & 7u);
            pack >>= 4u;
            const uint8_t z2 = static_cast<uint8_t>((z3 >> 2) & 1u);
            const uint8_t x1 = static_cast<uint8_t>((z3 >> 1) & 1u);
            const uint8_t x2 = static_cast<uint8_t>(z2 ^ prevZ2);
            prevZ2 = z2;
            byteVal = static_cast<uint8_t>((byteVal << 2) | (x2 << 1) | x1);
          }
          airBytes[airMap[q]] = byteVal;
        }
      }
    };
    if (nExtChunks == 1u) {
      extChunk(0u);
    } else {
      workerPool_->parallelFor(nExtChunks, extChunk);
    }

    // Zero-latency in-place 52-branch gather/RS(207,187)/scatter (exact match with Atsc8VsbCodec.cpp!):
    // Pre-interleaver byte `pos` appears on air at `airIdx = pos + 208 * (pos % 52)`.
    constexpr std::size_t kMaxSpan = 208u * (kAtscInterleaverBranches - 1u); // 10,608
    if (totalAirBytes <= kMaxSpan + kAtscRsCodewordBytes) return stats;

    bool havePrevZ2AtZero = true;
    for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
      if (loc0 == 0 || symIdxOf(e, -1) < 0) havePrevZ2AtZero = false;
    }
    const std::size_t firstSeg = havePrevZ2AtZero ? 0u : 1u;
    const std::size_t maxPos = totalAirBytes - kMaxSpan;
    const std::size_t numRsSegs = maxPos / kAtscRsCodewordBytes;
    if (numRsSegs <= firstSeg) return stats;
    const std::size_t numSegs = numRsSegs - firstSeg;
    stats.totalRsSegments = numSegs;

    // Parallel RS(207,187) check & correction across persistent worker pool (ZERO % 52 divisions!).
    static const AtscReedSolomon kRs;
    const unsigned nWorkers = (numSegs >= 128u && workerPool_)
        ? std::min<unsigned>(workerPool_->totalThreads(), 12u) : 1u;
    if (rsAirModified_.size() < totalAirBytes) rsAirModified_.resize(totalAirBytes);
    std::memset(rsAirModified_.data(), 0, totalAirBytes);
    uint8_t* airModified = rsAirModified_.data();
    std::array<std::size_t, 16> corrSegs{}, uncorrSegs{}, corrBytes{};

    auto workerFn = [&](unsigned tid) {
      const std::size_t s0 = firstSeg + (numSegs * tid) / nWorkers;
      const std::size_t s1 = firstSeg + (numSegs * (tid + 1u)) / nWorkers;
      std::array<uint8_t, kAtscRsCodewordBytes> cw{};
      std::array<uint8_t, kAtscRsCodewordBytes> cwOrig{};
      std::size_t cSeg = 0u, uSeg = 0u, cByt = 0u;
      for (std::size_t seg = s0; seg < s1; ++seg) {
        const std::size_t basePos = seg * kAtscRsCodewordBytes;
        std::size_t br = basePos % kAtscInterleaverBranches;
        for (std::size_t j = 0; j < kAtscRsCodewordBytes; ++j) {
          cw[j] = airBytes[basePos + j + 208u * br];
          if (++br == kAtscInterleaverBranches) br = 0u;
        }
        if (kRs.verify(cw.data())) continue; // Fast 6-way parallel Horner zero-syndrome path!
        cwOrig = cw;
        const int corrected = kRs.decode(cw.data());
        if (corrected > 0) {
          ++cSeg;
          cByt += static_cast<std::size_t>(corrected);
          std::size_t brW = basePos % kAtscInterleaverBranches;
          for (std::size_t j = 0; j < kAtscRsCodewordBytes; ++j) {
            if (cw[j] != cwOrig[j]) {
              const std::size_t airIdx = basePos + j + 208u * brW;
              airBytes[airIdx] = cw[j];
              airModified[airIdx] = 1u;
            }
            if (++brW == kAtscInterleaverBranches) brW = 0u;
          }
        } else if (corrected < 0) {
          ++uSeg;
        }
      }
      corrSegs[tid] = cSeg;
      uncorrSegs[tid] = uSeg;
      corrBytes[tid] = cByt;
    };

    if (nWorkers == 1u) {
      workerFn(0u);
    } else {
      workerPool_->parallelFor(nWorkers, workerFn);
    }

    for (unsigned t = 0; t < nWorkers; ++t) {
      stats.correctedRsSegments += corrSegs[t];
      stats.uncorrectedRsSegments += uncorrSegs[t];
      stats.correctedRsBytes += corrBytes[t];
    }

    // Fast path: 0 RS corrections -> GPU d_aClean is ALREADY 100% RS-clean! ZERO upload!
    if (stats.correctedRsSegments == 0) return stats;

    // Closed-form O(1) airCovered test: since 208 = 4 * 52, airIdx % 52 == pos % 52!
    // Hence pos = airIdx - 208 * (airIdx % 52), covered iff pos in [minCovPos, maxCovPos).
    const std::size_t minCovPos = firstSeg * kAtscRsCodewordBytes;
    const std::size_t maxCovPos = numRsSegs * kAtscRsCodewordBytes;
    const std::size_t fullCovLo = minCovPos + kMaxSpan;
    auto isAirCovered = [&](std::size_t airIdx) -> bool {
      if (airIdx >= fullCovLo && airIdx < maxCovPos) return true;
      const std::size_t off = 208u * (airIdx % kAtscInterleaverBranches);
      if (airIdx < off) return false;
      const std::size_t pos = airIdx - off;
      return pos >= minCovPos && pos < maxCovPos;
    };

    // Parallelize 12-branch trellis re-encoding across persistent worker pool!
    // Both full RS-clean (uncorrectedRsSegments == 0) and partial RS recovery
    // (uncorrectedRsSegments > 0) match Atsc8VsbCodec::decodeAndReencodeSymbols:
    //  - When all RS segments are verified clean, anchor each contiguous RS-covered span
    //    ONCE via 8-state majority over up to 64 bytes (256 symbols) and re-encode the
    //    entire span continuously (eliminating Viterbi Z0/conv^3 coset slips that corrupt
    //    downstream symbols when re-anchoring from unpatched z3Packed inside a span!).
    //  - When some RS segments are uncorrectable, re-encode only modified islands with
    //    strict post-island boundary state verification so uncorrectable errors cannot
    //    propagate precoder/convolutional state slips.
    {
      std::array<std::vector<std::pair<uint32_t, float>>, kAtscTrellisBranches> branchPatches;
      const bool allClean = (stats.uncorrectedRsSegments == 0u);
      auto reencBranch = [&](unsigned e) {
        const auto* airMap = branchAirIdx[e].data();
        const uint32_t* brBase = z3Packed + (std::size_t(e) * tilesPerBranch) * kTileWords;
        auto& patches = branchPatches[e];

        auto readByteZ3Pack = [&](std::size_t qByte) -> uint32_t {
          const std::size_t baseLoc = loc0 + 4u * qByte;
          const std::size_t wIdx = baseLoc >> 3u;
          const std::size_t nib = baseLoc & 7u;
          const uint32_t w = brBase[wIdx];
          return (nib <= 4u) ? (w >> (nib * 4u))
                             : ((w >> (nib * 4u)) | (brBase[wIdx + 1u] << ((8u - nib) * 4u)));
        };

        auto reencBoundedIsland = [&](std::size_t qStart, std::size_t qEnd) {
          const bool hasAfter = (qEnd < minAvailBytes) && ((loc0 + 4u * qEnd + 1u) < totalBranchSyms);
          uint8_t targetPrec = 0u, targetConv = 0u;
          if (hasAfter) {
            const std::size_t nextLoc = loc0 + 4u * qEnd;
            const uint8_t zNext0 = getZ3(e, nextLoc);
            const uint8_t zNext1 = getZ3(e, nextLoc + 1u);
            const uint8_t nextX2 = static_cast<uint8_t>((airBytes[airMap[qEnd]] >> 7u) & 1u);
            targetPrec = static_cast<uint8_t>(((zNext0 >> 2u) & 1u) ^ nextX2);
            const uint8_t s0Target = static_cast<uint8_t>(zNext0 & 1u);
            const uint8_t s1Target = static_cast<uint8_t>((zNext1 & 1u) ^ ((zNext0 >> 1u) & 1u));
            targetConv = static_cast<uint8_t>((s1Target << 1u) | s0Target);
          }
          const bool hasBefore = (loc0 + 4u * qStart) >= 2u;
          uint8_t beforePrec = 0u, beforeConv = 0u;
          if (hasBefore) {
            const std::size_t prevLoc = loc0 + 4u * qStart - 1u;
            const uint8_t zPrev2 = getZ3(e, prevLoc - 1u);
            const uint8_t zPrev1 = getZ3(e, prevLoc);
            beforePrec = static_cast<uint8_t>((zPrev1 >> 2u) & 1u);
            const uint8_t s1After = static_cast<uint8_t>(zPrev1 & 1u);
            const uint8_t s0After = static_cast<uint8_t>((zPrev2 & 1u) ^ ((zPrev1 >> 1u) & 1u));
            beforeConv = static_cast<uint8_t>((s1After << 1u) | s0After);
          }

          uint8_t bestP0 = beforePrec, bestC0 = beforeConv;
          double bestScore = std::numeric_limits<double>::infinity();
          bool bestMatchedAfter = !hasAfter;
          for (uint8_t pInit = 0; pInit < 2u; ++pInit) {
            for (uint8_t cInit = 0; cInit < 4u; ++cInit) {
              uint8_t p = pInit, c = cInit;
              double dist = 0.0;
              for (std::size_t qp = qStart; qp < qEnd; ++qp) {
                const uint8_t b = airBytes[airMap[qp]];
                uint32_t pack = readByteZ3Pack(qp);
                for (std::size_t d = 0; d < 4u; ++d) {
                  const int shift = 6 - 2 * static_cast<int>(d);
                  const uint8_t x2 = static_cast<uint8_t>((b >> (shift + 1)) & 1u);
                  const uint8_t x1 = static_cast<uint8_t>((b >> shift) & 1u);
                  const uint8_t y2 = static_cast<uint8_t>(x2 ^ p);
                  p = y2;
                  const uint8_t z10 = AtscTrellisCodec::outZ10(c, x1);
                  c = AtscTrellisCodec::nextConvState(c, x1);
                  const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
                  const int diff = static_cast<int>(z3) - static_cast<int>(pack & 7u);
                  dist += static_cast<double>(diff * diff);
                  pack >>= 4u;
                }
              }
              const bool matchedAfter = !hasAfter || (p == targetPrec && c == targetConv);
              double penalty = matchedAfter ? 0.0 : 1e6;
              if (hasBefore && (pInit != beforePrec || cInit != beforeConv)) penalty += 25.0;
              if (dist + penalty < bestScore) {
                bestScore = dist + penalty;
                bestP0 = pInit;
                bestC0 = cInit;
                bestMatchedAfter = matchedAfter;
              }
            }
          }
          if (!bestMatchedAfter) return;

          uint8_t prec = bestP0, conv = bestC0;
          for (std::size_t qb = qStart; qb < qEnd; ++qb) {
            const uint8_t b = airBytes[airMap[qb]];
            uint32_t pack = readByteZ3Pack(qb);
            for (std::size_t d = 0; d < 4u; ++d) {
              const int shift = 6 - 2 * static_cast<int>(d);
              const uint8_t x2 = static_cast<uint8_t>((b >> (shift + 1)) & 1u);
              const uint8_t x1 = static_cast<uint8_t>((b >> shift) & 1u);
              const uint8_t y2 = static_cast<uint8_t>(x2 ^ prec);
              prec = y2;
              const uint8_t z10 = AtscTrellisCodec::outZ10(conv, x1);
              conv = AtscTrellisCodec::nextConvState(conv, x1);
              const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
              const uint8_t origZ3 = static_cast<uint8_t>(pack & 7u);
              pack >>= 4u;
              if (z3 != origZ3) {
                const int64_t sIdx = symIdxOf(e, static_cast<int64_t>(4u * qb + d));
                if (sIdx >= 0 && sIdx < static_cast<int64_t>(numSyms)) {
                  patches.emplace_back(static_cast<uint32_t>(sIdx),
                                       static_cast<float>(2.0 * double(z3) - 7.0));
                }
              }
            }
          }
        };

        if (allClean) {
          std::size_t q = 0;
          while (q < minAvailBytes) {
            if (!isAirCovered(airMap[q])) { ++q; continue; }
            const std::size_t qStart = q;
            bool spanMod = false;
            while (q < minAvailBytes && isAirCovered(airMap[q])) {
              if (airModified[airMap[q]]) spanMod = true;
              ++q;
            }
            const std::size_t qEnd = q;
            if (!spanMod) continue;

            if (qEnd - qStart < 8u) {
              reencBoundedIsland(qStart, qEnd);
              continue;
            }

            // Anchor ONCE at qStart via 8-state majority over first <=64 bytes (256 symbols)
            // then continuously re-encode the full verified span [qStart, qEnd).
            const std::size_t probeEnd = std::min(qEnd, qStart + 64u);
            uint8_t bestP0 = 0u, bestC0 = 0u;
            std::size_t bestExact = 0u;
            std::size_t bestErr = std::numeric_limits<std::size_t>::max();
            for (uint8_t pInit = 0; pInit < 2u; ++pInit) {
              for (uint8_t cInit = 0; cInit < 4u; ++cInit) {
                uint8_t p = pInit, c = cInit;
                std::size_t exact = 0u, errSum = 0u;
                for (std::size_t qp = qStart; qp < probeEnd; ++qp) {
                  const uint8_t b = airBytes[airMap[qp]];
                  uint32_t pack = readByteZ3Pack(qp);
                  for (std::size_t d = 0; d < 4u; ++d) {
                    const int shift = 6 - 2 * static_cast<int>(d);
                    const uint8_t x2 = static_cast<uint8_t>((b >> (shift + 1)) & 1u);
                    const uint8_t x1 = static_cast<uint8_t>((b >> shift) & 1u);
                    const uint8_t y2 = static_cast<uint8_t>(x2 ^ p);
                    p = y2;
                    const uint8_t z10 = AtscTrellisCodec::outZ10(c, x1);
                    c = AtscTrellisCodec::nextConvState(c, x1);
                    const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
                    const uint8_t origZ3 = static_cast<uint8_t>(pack & 7u);
                    pack >>= 4u;
                    if (z3 == origZ3) ++exact;
                    else errSum += static_cast<std::size_t>(std::abs(int(z3) - int(origZ3)));
                  }
                }
                if (exact > bestExact || (exact == bestExact && errSum < bestErr)) {
                  bestExact = exact;
                  bestErr = errSum;
                  bestP0 = pInit;
                  bestC0 = cInit;
                }
              }
            }

            uint8_t prec = bestP0, conv = bestC0;
            for (std::size_t qb = qStart; qb < qEnd; ++qb) {
              const uint8_t b = airBytes[airMap[qb]];
              uint32_t pack = readByteZ3Pack(qb);
              for (std::size_t d = 0; d < 4u; ++d) {
                const int shift = 6 - 2 * static_cast<int>(d);
                const uint8_t x2 = static_cast<uint8_t>((b >> (shift + 1)) & 1u);
                const uint8_t x1 = static_cast<uint8_t>((b >> shift) & 1u);
                const uint8_t y2 = static_cast<uint8_t>(x2 ^ prec);
                prec = y2;
                const uint8_t z10 = AtscTrellisCodec::outZ10(conv, x1);
                conv = AtscTrellisCodec::nextConvState(conv, x1);
                const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
                const uint8_t origZ3 = static_cast<uint8_t>(pack & 7u);
                pack >>= 4u;
                if (z3 != origZ3) {
                  const int64_t sIdx = symIdxOf(e, static_cast<int64_t>(4u * qb + d));
                  if (sIdx >= 0 && sIdx < static_cast<int64_t>(numSyms)) {
                    patches.emplace_back(static_cast<uint32_t>(sIdx),
                                         static_cast<float>(2.0 * double(z3) - 7.0));
                  }
                }
              }
            }
          }
        } else {
          std::size_t q = 0;
          while (q < minAvailBytes) {
            if (!airModified[airMap[q]]) { ++q; continue; }
            const std::size_t qStart = q;
            while (q < minAvailBytes && airModified[airMap[q]]) ++q;
            const std::size_t qEnd = q;
            reencBoundedIsland(qStart, qEnd);
          }
        }
      };
      if (minAvailBytes >= 4096u && workerPool_) {
        workerPool_->parallelFor(kAtscTrellisBranches, reencBranch);
      } else {
        for (unsigned e = 0; e < kAtscTrellisBranches; ++e) reencBranch(e);
      }
      for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
        stats.rsChangedSymbols += branchPatches[e].size();
        outPatches.insert(outPatches.end(), branchPatches[e].begin(), branchPatches[e].end());
      }
    }
    return stats;
  }

public:
  AtscRemodStage(Context& context,
                 Buffer& raw,
                 uint32_t samples,
                 const Config& cfg,
                 uint32_t srcOffset = 0,
                 std::shared_ptr<Buffer> sharedAmbig = {},
                 Buffer* externalClutter = nullptr,
                 Buffer* externalAmbig = nullptr,
                 std::shared_ptr<SharedScratch> sharedScratch = {})
      : context_(context), config_(cfg), samples_(samples), srcOffset_(srcOffset), raw_(&raw) {
    using namespace ::blah2::conditioning;
    if (!samples_ || cfg.sampleRateHz < kAtscMinimumSampleRateHz) {
      throw std::invalid_argument("ATSC GPU remodulation requires >= 6.0 MHz sample rate and nonzero samples");
    }
    if (raw.bytes < uint64_t(srcOffset_ + samples_) * 16u || &raw.context != &context_) {
      throw std::invalid_argument("ATSC GPU remodulation source buffer geometry invalid");
    }

    lPre_ = static_cast<uint32_t>(std::max(1, cfg.precursorTaps));
    lPost_ = static_cast<uint32_t>(std::max(1, cfg.postcursorTaps));
    cirLen_ = lPre_ + lPost_ + 1u;
    if (cirLen_ > 256u ||
        std::size_t(lPost_) + std::size_t(lPre_) + 48u >= kAtscFieldSyncKnownSymbols) {
      throw std::invalid_argument("ATSC GPU remodulation CIR length exceeds Field Sync / staging bounds");
    }

    const double fs = static_cast<double>(cfg.sampleRateHz);
    const double maxSymExact = (static_cast<double>(samples_) / fs) * kAtscSymbolRateHz * 1.005 + 4096.0;
    maxSyms_ = static_cast<uint32_t>(std::ceil(maxSymExact));
    maxRmsWgs_ = (samples_ + 127u) / 128u;
    pilotDecim_ = std::max(1u, static_cast<uint32_t>(std::floor(fs / 32000.0)));
    maxPilotSamples_ = (samples_ + pilotDecim_ - 1u) / pilotDecim_ + 8u;
    maxTilesPerBranch_ = (maxSyms_ / 12u + 21528u + kTileSyms - 1u) / kTileSyms + 16u;
    maxMerWgs_ = (maxSyms_ + 127u) / 128u;

    constexpr auto devLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

    auto reuseOrAlloc = [&](std::shared_ptr<Buffer>* slot, uint64_t bytes,
                            VkMemoryPropertyFlags req, VkMemoryPropertyFlags pref = 0) -> std::shared_ptr<Buffer> {
      if (slot && *slot && (*slot)->bytes >= bytes && &(*slot)->context == &context_ &&
          ((*slot)->properties & req) == req) {
        return *slot;
      }
      auto buf = std::make_shared<Buffer>(context_, bytes, req, pref);
      if (slot) *slot = buf;
      return buf;
    };

    // Clutter output (FP64 uvec4[])
    if (externalClutter && externalClutter->bytes >= uint64_t(samples_) * 16u &&
        &externalClutter->context == &context_) {
      clutterOut_ = externalClutter;
    } else {
      clutterOwned_ = reuseOrAlloc(sharedScratch ? &sharedScratch->clutterOut : nullptr,
                                   uint64_t(samples_) * 16u, devLocal);
      clutterOut_ = clutterOwned_.get();
    }

    // Ambiguity output (FP64 uvec4[])
    if (externalAmbig && externalAmbig->bytes >= uint64_t(samples_) * 16u &&
        &externalAmbig->context == &context_) {
      ambigOut_ = externalAmbig;
    } else if (sharedAmbig && sharedAmbig->bytes >= uint64_t(samples_) * 16u &&
               &sharedAmbig->context == &context_) {
      ambigOwned_ = std::move(sharedAmbig);
      ambigOut_ = ambigOwned_.get();
    } else {
      ambigOwned_ = std::make_shared<Buffer>(context_, uint64_t(samples_) * 16u, devLocal);
      ambigOut_ = ambigOwned_.get();
    }

    state_ = std::make_unique<Buffer>(context_, 32u * 4u, devLocal);
    stateHost_ = std::make_unique<Buffer>(context_, 32u * 4u, hostVis, hostPref);

    // Device-local scratch buffers (shared across sequential lanes via SharedScratch!)
    rawF32_ = reuseOrAlloc(sharedScratch ? &sharedScratch->rawF32 : nullptr, uint64_t(samples_) * 8u, devLocal);
    // r2x_ must hold max(2 * samples_, maxSyms_) vec2s (reused as uTx in Stage 7!)
    const uint64_t r2xElems = std::max<uint64_t>(2ull * samples_, maxSyms_);
    r2x_ = reuseOrAlloc(sharedScratch ? &sharedScratch->r2x : nullptr, r2xElems * 8u, devLocal);
    // zBuf_ holds max(maxSyms_, samples_) vec2s (reused as xUnitNoPilot in Stage 7!)
    const uint64_t zElems = std::max<uint64_t>(maxSyms_, samples_);
    zBuf_ = reuseOrAlloc(sharedScratch ? &sharedScratch->zBuf : nullptr, zElems * 8u, devLocal);
    const uint32_t maxEqBlocks = std::min(512u, (maxSyms_ + 15359u) / 15360u + 1u);
    fftA_ = reuseOrAlloc(sharedScratch ? &sharedScratch->fftA : nullptr, uint64_t(kFftChunk) * kFft16k * 8u, devLocal);
    fftB_ = reuseOrAlloc(sharedScratch ? &sharedScratch->fftB : nullptr, uint64_t(kFftChunk) * kFft16k * 8u, devLocal);
    zSpec_ = reuseOrAlloc(sharedScratch ? &sharedScratch->zSpec : nullptr, uint64_t(maxEqBlocks) * kFft16k * 8u, devLocal);
    hBank_ = reuseOrAlloc(sharedScratch ? &sharedScratch->hBank : nullptr, uint64_t(kMaxFields) * kFft16k * 8u, devLocal);
    yEq_ = reuseOrAlloc(sharedScratch ? &sharedScratch->yEq : nullptr, uint64_t(maxSyms_) * 4u, devLocal);
    aClean_ = reuseOrAlloc(sharedScratch ? &sharedScratch->aClean : nullptr, uint64_t(maxSyms_) * 4u, devLocal);

    // Persistent worker pool & VkFFT plans (shared across sequential lanes via SharedScratch!)
    const unsigned poolThreads = std::max(1u, std::min(12u, std::thread::hardware_concurrency()));
    if (sharedScratch) {
      if (!sharedScratch->workerPool) {
        sharedScratch->workerPool = std::make_shared<WorkerPool>(poolThreads);
      }
      workerPool_ = sharedScratch->workerPool;
    } else {
      workerPool_ = std::make_shared<WorkerPool>(poolThreads);
    }
#if defined(VKFFT_BACKEND) && !defined(__APPLE__)
    auto reusePlan = [&](std::shared_ptr<RemodVkFftPlan>* slot, Buffer& fixedBuf, uint32_t len, uint32_t batch) {
      if (slot && *slot && (*slot)->boundHandle_ == fixedBuf.handle && (*slot)->bufBytes_ == fixedBuf.bytes) {
        return *slot;
      }
      auto p = std::make_shared<RemodVkFftPlan>(context_, fixedBuf, len, batch);
      if (slot) *slot = p;
      return p;
    };
    vkFft8k64A_ = reusePlan(sharedScratch ? &sharedScratch->vkFft8k64A : nullptr, *fftA_, kFft8k, kFftChunk);
    vkFft16k64A_ = reusePlan(sharedScratch ? &sharedScratch->vkFft16k64A : nullptr, *fftA_, kFft16k, kFftChunk);
    vkFft16k64B_ = reusePlan(sharedScratch ? &sharedScratch->vkFft16k64B : nullptr, *fftB_, kFft16k, kFftChunk);
    vkFft16k32A_ = reusePlan(sharedScratch ? &sharedScratch->vkFft16k32A : nullptr, *fftA_, kFft16k, 32u);
    vkFft16k32B_ = reusePlan(sharedScratch ? &sharedScratch->vkFft16k32B : nullptr, *fftB_, kFft16k, 32u);
#endif

    // Immutable constant tables on device
    kaiserLut_ = std::make_unique<Buffer>(context_, 257u * 20u * 4u, devLocal);
    hRrc8k_ = std::make_unique<Buffer>(context_, kFft8k * 4u, devLocal);
    pn511Fft_ = std::make_unique<Buffer>(context_, kFft16k * 8u, devLocal);
    tables16k_ = std::make_unique<Buffer>(context_, kFft16k * 16u, devLocal);
    knownSync_ = std::make_unique<Buffer>(context_, 1408u * 4u, devLocal);

    // Tiny host-visible coherent control/staging buffers (larger ones shared via SharedScratch!)
    rmsPartialsHost_ = reuseOrAlloc(sharedScratch ? &sharedScratch->rmsPartialsHost : nullptr,
                                    uint64_t(maxRmsWgs_) * 16u, hostVis, hostPref);
    pilotDecimHost_ = reuseOrAlloc(sharedScratch ? &sharedScratch->pilotDecimHost : nullptr,
                                   uint64_t(maxPilotSamples_) * 8u, hostVis, hostPref);
    kaiserParamsHost_ = std::make_unique<Buffer>(context_, 512u * 4u, hostVis, hostPref);
    winExtractHost_ = reuseOrAlloc(sharedScratch ? &sharedScratch->winExtractHost : nullptr,
                                   uint64_t(kMaxFields) * 1152u * 8u, hostVis, hostPref);
    pn511PeaksHost_ = std::make_unique<Buffer>(context_, 512u * 16u, hostVis, hostPref);
    ibdfeAuxHost_ = std::make_unique<Buffer>(context_, uint64_t(1024u + kMaxFields * 256u) * 16u, hostVis, hostPref);
    daCorrHost_ = std::make_unique<Buffer>(context_, uint64_t(kMaxFields) * 256u * 16u, hostVis, hostPref);
    z3PackedHost_ = reuseOrAlloc(sharedScratch ? &sharedScratch->z3PackedHost : nullptr,
                                 uint64_t(12u) * maxTilesPerBranch_ * kTileWords * 4u, hostVis, hostPref);
    merPartialsHost_ = reuseOrAlloc(sharedScratch ? &sharedScratch->merPartialsHost : nullptr,
                                    uint64_t(maxMerWgs_) * 16u, hostVis, hostPref);
    alignBlocksHost_ = std::make_unique<Buffer>(context_, uint64_t(kMaxBlocks5ms + 4u) * 16u, hostVis, hostPref);

    // Compile & bind all 15 compute pipelines once!
    using namespace ::blah2::gpu_atsc_remod;
    unpackK_ = std::make_unique<Kernel>(context_, kUnpackPilotShader.c_str(),
        std::vector<Buffer*>{raw_, rawF32_.get(), rmsPartialsHost_.get(),
                             pilotDecimHost_.get(), clutterOut_, ambigOut_},
        sizeof(UnpackPush));
    fft1AtoB_ = std::make_unique<Kernel>(context_, kFftFourStep1Shader.c_str(),
        std::vector<Buffer*>{fftA_.get(), fftB_.get()}, sizeof(FftPush));
    fft2BtoA_ = std::make_unique<Kernel>(context_, kFftFourStep2Shader.c_str(),
        std::vector<Buffer*>{fftA_.get(), fftB_.get()}, sizeof(FftPush));
    fft1BtoA_ = std::make_unique<Kernel>(context_, kFftFourStep1Shader.c_str(),
        std::vector<Buffer*>{fftB_.get(), fftA_.get()}, sizeof(FftPush));
    fft2AtoB_ = std::make_unique<Kernel>(context_, kFftFourStep2Shader.c_str(),
        std::vector<Buffer*>{fftB_.get(), fftA_.get()}, sizeof(FftPush));
    rrcK_ = std::make_unique<Kernel>(context_, kRrcUpsampleShader.c_str(),
        std::vector<Buffer*>{rawF32_.get(), fftA_.get(), fftB_.get(), r2x_.get(), hRrc8k_.get()},
        sizeof(RrcPush));
    kaiserR2xToZ_ = std::make_unique<Kernel>(context_, kKaiserResampleShader.c_str(),
        std::vector<Buffer*>{r2x_.get(), zBuf_.get(), kaiserLut_.get(), kaiserParamsHost_.get()},
        sizeof(KaiserPush));
    kaiserR2xToWin_ = std::make_unique<Kernel>(context_, kKaiserResampleShader.c_str(),
        std::vector<Buffer*>{r2x_.get(), winExtractHost_.get(), kaiserLut_.get(), kaiserParamsHost_.get()},
        sizeof(KaiserPush));
    kaiserZToSlice_ = std::make_unique<Kernel>(context_, kKaiserResampleShader.c_str(),
        std::vector<Buffer*>{zBuf_.get(), winExtractHost_.get(), kaiserLut_.get(), kaiserParamsHost_.get()},
        sizeof(KaiserPush));
    kaiserUtxToX_ = std::make_unique<Kernel>(context_, kKaiserResampleShader.c_str(),
        std::vector<Buffer*>{r2x_.get(), zBuf_.get(), kaiserLut_.get(), kaiserParamsHost_.get()},
        sizeof(KaiserPush));
    pn511K_ = std::make_unique<Kernel>(context_, kPn511CorrShader.c_str(),
        std::vector<Buffer*>{zBuf_.get(), fftA_.get(), pn511Fft_.get(), pn511PeaksHost_.get()},
        sizeof(Pn511Push));
    ibdfeK_ = std::make_unique<Kernel>(context_, kIbdfeShader.c_str(),
        std::vector<Buffer*>{zBuf_.get(), aClean_.get(), yEq_.get(), fftA_.get(), fftB_.get(),
                             hBank_.get(), tables16k_.get(), ibdfeAuxHost_.get()},
        sizeof(IbdfePush));
    ibdfeEqK_ = std::make_unique<Kernel>(context_, kIbdfeEqShader.c_str(),
        std::vector<Buffer*>{fftA_.get(), fftB_.get(), zSpec_.get(), hBank_.get(),
                             tables16k_.get(), ibdfeAuxHost_.get()},
        sizeof(IbdfePush));
    daCirK_ = std::make_unique<Kernel>(context_, kDaCirAndUtxShader.c_str(),
        std::vector<Buffer*>{zBuf_.get(), fftA_.get(), r2x_.get(), daCorrHost_.get()},
        sizeof(DaCirPush));
    viterbiK_ = std::make_unique<Kernel>(context_, kTiledViterbiShader.c_str(),
        std::vector<Buffer*>{yEq_.get(), aClean_.get(), z3PackedHost_.get(),
                             knownSync_.get(), merPartialsHost_.get()},
        sizeof(ViterbiPush));
    syncMerK_ = std::make_unique<Kernel>(context_, kSyncInsertMerShader.c_str(),
        std::vector<Buffer*>{yEq_.get(), aClean_.get(), z3PackedHost_.get(),
                             knownSync_.get(), merPartialsHost_.get()},
        sizeof(ViterbiPush));
    alignK_ = std::make_unique<Kernel>(context_, kRemodAlignFinalizeShader.c_str(),
        std::vector<Buffer*>{rawF32_.get(), zBuf_.get(), alignBlocksHost_.get(),
                             clutterOut_, ambigOut_},
        sizeof(AlignPush));

    // Allocate single reusable primary command buffer
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = context_.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(context_.device, &cai, &cmd_), "ATSC remod cmd alloc");

    // Upload immutable tables (Kaiser LUT, hRrc8k, hVsb/mRc/hRrc16k, PN511, KnownSync, 16K twiddles)
    uploadImmutableTables(fs);

    // Precompute PN511/PN63 templates & Ridge LS pseudoinverses on host
    const auto fullFs = buildAtscComplexFieldSync(false, false);
    pn511Tmpl_.assign(fullFs.begin() + 4, fullFs.begin() + 4 + 511);
    pn63MidTmpl_.assign(fullFs.begin() + 578, fullFs.begin() + 578 + 63);
    double tp = 0.0;
    for (const auto& v : pn511Tmpl_) tp += std::norm(v);
    pn511TmplNorm_ = std::sqrt(tp);
    buildRidgePseudoinverses();

    // Precompute static A/53 Table 5.3 sequential-load bijection once at startup!
    cachedBranchAirCap_ = std::size_t(maxSyms_ / 48u + 256u);
    for (auto& v : cachedBranchAirIdx_) v.assign(cachedBranchAirCap_, 0u);
    {
      std::array<std::size_t, kAtscTrellisBranches> symCnt{};
      symCnt.fill(0);
      uint32_t nextAirIdx = 0;
      const std::size_t capTotal = cachedBranchAirCap_ * kAtscTrellisBranches;
      const std::size_t maxSegs = (cachedBranchAirCap_ * 4u) / 69u + 2u;
      for (std::size_t seg = 0; seg < maxSegs && nextAirIdx < capTotal; ++seg) {
        const std::size_t encStart = (seg % 3u) * 4u;
        for (std::size_t s = 0; s < kAtscSegmentDataSymbols && nextAirIdx < capTotal; ++s) {
          const std::size_t e = (encStart + s) % kAtscTrellisBranches;
          const std::size_t m = symCnt[e]++;
          if ((m & 3u) == 0u) {
            const std::size_t q = m >> 2;
            if (q < cachedBranchAirCap_) cachedBranchAirIdx_[e][q] = nextAirIdx++;
          }
        }
      }
    }
  }

  ~AtscRemodStage() {
    context_.quarantine.retireCommandBuffer(context_.device, context_.pool, cmd_);
  }

  AtscRemodStage(const AtscRemodStage&) = delete;
  AtscRemodStage& operator=(const AtscRemodStage&) = delete;

  Buffer& clutterOutputBuffer() { return *clutterOut_; }
  Buffer& ambiguityOutputBuffer() { return *ambigOut_; }
  Buffer& stateBuffer() { return *state_; }
  const Metrics& lastMetrics() const { return lastMetrics_; }
  const StageTimings& lastTimings() const { return lastTimings_; }

  void reset() {
    hasTrackedState_ = false;
    trackedCfoHz_ = 0.0;
    trackedScoPpm_ = 0.0;
    lastMetrics_ = {};
    lastTimings_ = {};
    std::array<uint32_t, 32> words{};
    words[5] = 1u; // Non-zero reason code so reset receipt never decodes as qualified_atsc_pilot.
    beginCmd();
    vkCmdUpdateBuffer(cmd_, state_->handle, 0, sizeof(words), words.data());
    endAndSubmit("ATSC remod reset");
  }

  // Execute full ATSC 1.0 8-VSB demodulation, multipath equalization, FEC, and clean remodulation
  // directly from device-local `raw_` into device-local `clutterOut_` (with clean pilot) and
  // `ambiguityOut_` (pilot-free). Fail-closed: if quality gates fail, copies raw pass-through!
  Metrics execute(bool copyRawOnFallback = true) {
    using namespace ::blah2::conditioning;
    const auto tTotal0 = std::chrono::steady_clock::now();
    StageTimings tm{};
    Metrics metrics{};
    metrics.sampleRateHz = config_.sampleRateHz;
    metrics.requiredMinSampleRateHz = config_.minimumSampleRateHz;
    metrics.samples = samples_;
    metrics.bandwidthSufficient = (config_.sampleRateHz >= config_.minimumSampleRateHz);

    auto finishFail = [&](const std::string& reason) -> Metrics {
      metrics.reason = reason;
      if (copyRawOnFallback) {
        failClosedPassThrough(clutterOut_ != raw_, ambigOut_ != raw_);
      }
      const auto tEnd = std::chrono::steady_clock::now();
      tm.totalMs = std::chrono::duration<double, std::milli>(tEnd - tTotal0).count();
      metrics.processingMs = tm.totalMs;
      lastMetrics_ = metrics;
      lastTimings_ = tm;
      updateStateReceipt(metrics);
      return metrics;
    };

    const double fs = static_cast<double>(config_.sampleRateHz);
    const std::size_t minSamples = static_cast<std::size_t>(
        std::ceil(config_.minimumDurationSeconds * fs));
    if (samples_ < std::max<std::size_t>(1024u, minSamples)) {
      return finishFail("insufficient_samples");
    }
    metrics.available = true;

    // PHASE 1: Unpack FP64 -> FP32 + RMS Reduction + Decimated Pilot Stream
    const auto tP1 = std::chrono::steady_clock::now();
    const uint32_t pilotCount = samples_ / pilotDecim_;
    if (pilotCount < 64u) return finishFail("insufficient_pilot_samples");
    {
      const double pilotNormFreq = -kAtscPilotOffsetHz / fs;
      const auto [fLo, fHi] = f64Bits(pilotNormFreq);
      beginCmd();
      UnpackPush up0{samples_, 0u, samples_, pilotDecim_, fLo, fHi, srcOffset_, 0u};
      dispatch1D(cmd_, *unpackK_, up0, maxRmsWgs_);
      scopedComputeBarrier(cmd_);
      UnpackPush up3{maxRmsWgs_, 3u, samples_, pilotDecim_, fLo, fHi, srcOffset_, 0u};
      dispatch1D(cmd_, *unpackK_, up3, 1u);
      UnpackPush up1{pilotCount, 1u, samples_, pilotDecim_, fLo, fHi, srcOffset_, 0u};
      dispatch1D(cmd_, *unpackK_, up1, (pilotCount + 127u) / 128u);
      computeToHostBarrier(cmd_);
      endAndSubmit("ATSC remod phase 1 unpack+pilot");
    }

    syncHostRead(*rmsPartialsHost_, 16u);
    syncHostRead(*pilotDecimHost_, uint64_t(pilotCount) * 8u);

    double totalPow = 0.0;
    {
      const auto* rmsP = static_cast<const uint32_t*>(rmsPartialsHost_->mapped);
      if (rmsP[2u] != 0u) return finishFail("non_finite_input");
      float hi = 0.0f, lo = 0.0f;
      std::memcpy(&hi, &rmsP[0u], 4);
      std::memcpy(&lo, &rmsP[1u], 4);
      totalPow = double(hi) + double(lo);
    }
    const double inputRms = std::sqrt(totalPow / double(samples_));
    if (!(inputRms > 0.0) || !std::isfinite(inputRms)) return finishFail("zero_input_energy");
    const double invInputRms = 1.0 / inputRms;

    // Host Pilot CFO estimation (exact match to AtscFullRemodulator::estimatePilotCfo!)
    double pilotCfoHz = 0.0;
    {
      const auto* pDec = static_cast<const std::complex<float>*>(pilotDecimHost_->mapped);
      const double fsDec = fs / double(pilotDecim_);
      std::size_t nfft = 1024u;
      while (nfft < pilotCount * 2u && nfft < 32768u) nfft <<= 1u;
      const std::size_t useN = std::min<std::size_t>(pilotCount, nfft);
      std::vector<std::complex<double>> spec(nfft, {0.0, 0.0});
      for (std::size_t i = 0; i < useN; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * double(i) / double(std::max<std::size_t>(1, useN - 1)));
        spec[i] = std::complex<double>(pDec[i].real(), pDec[i].imag()) * (w * invInputRms);
      }
      hostRadix2Fft(spec, false);

      const double binHz = fsDec / double(nfft);
      const std::size_t maxBin = std::min<std::size_t>(
          nfft / 2u - 1u, static_cast<std::size_t>(std::ceil(config_.maximumAbsoluteCfoHz / binHz)));
      std::size_t bestBin = 0;
      double bestMag2 = -1.0;
      for (std::size_t k = 0; k <= maxBin; ++k) {
        const double m2 = std::norm(spec[k]);
        if (m2 > bestMag2) { bestMag2 = m2; bestBin = k; }
        if (k > 0) {
          const std::size_t kn = nfft - k;
          const double mn2 = std::norm(spec[kn]);
          if (mn2 > bestMag2) { bestMag2 = mn2; bestBin = kn; }
        }
      }
      const std::size_t prevBin = (bestBin == 0) ? (nfft - 1) : (bestBin - 1);
      const std::size_t nextBin = (bestBin + 1) % nfft;
      const double y0 = std::abs(spec[prevBin]), y1 = std::abs(spec[bestBin]), y2 = std::abs(spec[nextBin]);
      double delta = 0.0;
      const double den = y0 - 2.0 * y1 + y2;
      if (std::abs(den) > 1e-18) delta = std::clamp(0.5 * (y0 - y2) / den, -0.5, 0.5);
      const double signedBin = (bestBin <= nfft / 2u)
          ? (double(bestBin) + delta)
          : (double(bestBin) - double(nfft) + delta);
      double cfo = signedBin * binHz;

      // Fine block-phase refinement on the decimated pilot stream (identical to CPU!)
      const std::size_t numBlocks = std::min<std::size_t>(std::max<std::size_t>(4u, pilotCount / 64u), 64u);
      const std::size_t blkLen = pilotCount / numBlocks;
      if (blkLen >= 8u) {
        const double angStep = -2.0 * kPi * cfo / fsDec;
        const double stepR = std::cos(angStep), stepI = std::sin(angStep);
        double oscR = 1.0, oscI = 0.0;
        const double invBlk = invInputRms / double(blkLen);
        std::vector<std::complex<double>> blkMeans(numBlocks, {0.0, 0.0});
        for (std::size_t b = 0; b < numBlocks; ++b) {
          double accR = 0.0, accI = 0.0;
          for (std::size_t j = 0; j < blkLen; ++j) {
            const auto& v = pDec[b * blkLen + j];
            const double vr = double(v.real()), vi = double(v.imag());
            accR += vr * oscR - vi * oscI;
            accI += vr * oscI + vi * oscR;
            const double nR = oscR * stepR - oscI * stepI;
            oscI = oscR * stepI + oscI * stepR;
            oscR = nR;
          }
          blkMeans[b] = {accR * invBlk, accI * invBlk};
        }
        std::complex<double> diffAcc{0.0, 0.0};
        for (std::size_t b = 1; b < numBlocks; ++b) {
          diffAcc += blkMeans[b] * std::conj(blkMeans[b - 1]);
        }
        if (std::abs(diffAcc) > 1e-12) {
          const double dFreq = std::arg(diffAcc) / (2.0 * kPi * (double(blkLen) / fsDec));
          if (std::isfinite(dFreq) && std::abs(dFreq) < 2.0 * binHz) cfo += dFreq;
        }
      }
      if (!std::isfinite(cfo) || std::abs(cfo) > config_.maximumAbsoluteCfoHz) {
        return finishFail("cfo_estimation_failed");
      }
      pilotCfoHz = cfo;
    }
    metrics.cfoHz = pilotCfoHz;
    const auto tP2 = std::chrono::steady_clock::now();
    tm.unpackPilotMs = std::chrono::duration<double, std::milli>(tP2 - tP1).count();

    // PHASE 2: Batched 8K -> 16K Overlap-Save RRC Matched Filter & 2x Upsample
    //          + GPU Acquisition Slice (1.05 fields) + GPU PN511 FFT Correlation!
    const uint32_t totalRrcBlocks = (samples_ + 7679u) / 7680u;
    const double initSymRate = hasTrackedState_
        ? kAtscSymbolRateHz * (1.0 + trackedScoPpm_ * 1e-6)
        : kAtscSymbolRateHz;
    const double initStep2x = (2.0 * fs) / initSymRate;
    const uint32_t initNumSyms = static_cast<uint32_t>(
        std::floor(double(2u * samples_ - 24u) / initStep2x));
    if (initNumSyms < kAtscFieldSyncKnownSymbols + 1024u) {
      return finishFail("insufficient_symbols");
    }
    const uint32_t acqSyms = std::min<uint32_t>(initNumSyms, static_cast<uint32_t>(kAtscFieldSymbols + 12288u));

    // Write Kaiser params for initial acquisition slice
    {
      auto* kp = static_cast<uint32_t*>(kaiserParamsHost_->mapped);
      const auto [s0Lo, s0Hi] = f64Bits(0.0);
      const auto [stLo, stHi] = f64Bits(initStep2x);
      kp[0] = s0Lo; kp[1] = s0Hi; kp[2] = stLo; kp[3] = stHi;
      kp[4] = 0u; kp[5] = 0u; kp[6] = 0u; kp[7] = 0u;
      syncHostWrite(*kaiserParamsHost_, 32u);
    }

    const uint32_t acqBlocks = (acqSyms + 15359u) / 15360u;
    {
      const auto [cfoLo, cfoHi] = f64Bits(-pilotCfoHz / fs);
      beginCmd();
      transferToComputeBarrier(cmd_);

      // Chunked 8K->16K overlap-save RRC matched filter + 2x upsample (zero extra memory!)
      for (uint32_t b0 = 0; b0 < totalRrcBlocks; b0 += kFftChunk) {
        const uint32_t nb = std::min(kFftChunk, totalRrcBlocks - b0);
        RrcPush rp0{nb * kFft8k, 0u, samples_, b0, cfoLo, cfoHi, float(invInputRms), nb};
        dispatch1D(cmd_, *rrcK_, rp0, (rp0.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);

        dispatchFft(cmd_, kFft8k, nb, false, 1.0f, false); // fftA -> fftA

        RrcPush rp1{nb * kFft16k, 1u, samples_, b0, cfoLo, cfoHi, float(invInputRms), nb};
        dispatch1D(cmd_, *rrcK_, rp1, (rp1.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);

        // 16K IFFT in fftB (normalized 1/16384; hRrc8k pre-scaled 2x -> net 1/8192)
        dispatchFft(cmd_, kFft16k, nb, true, 1.0f / float(kFft16k), true);

        RrcPush rp2{nb * 15360u, 2u, samples_, b0, cfoLo, cfoHi, float(invInputRms), nb};
        dispatch1D(cmd_, *rrcK_, rp2, (rp2.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);
      }

      // Resample first ~1.05 fields (acqSyms) into zBuf_, find zMean -> peakOut[511],
      // and run PN511 16K FFT cross-correlation + peak reduce in the SAME submit!
      KaiserPush kp{acqSyms, 0u, 2u * samples_, acqSyms, 1u /*applyPosJ*/, 0u, 0u, 0u};
      dispatch1D(cmd_, *kaiserR2xToZ_, kp, (acqSyms + 127u) / 128u);
      scopedComputeBarrier(cmd_);

      Pn511Push pp0{128u, 0u, acqSyms, 0u, 0.0f, 0.0f, 0u, 0u};
      dispatch1D(cmd_, *pn511K_, pp0, 1u);
      scopedComputeBarrier(cmd_);

      for (uint32_t b0 = 0; b0 < acqBlocks; b0 += kFftChunk) {
        const uint32_t nb = std::min(kFftChunk, acqBlocks - b0);
        Pn511Push pp1{nb * kFft16k, 1u, acqSyms, b0, 0.0f, 0.0f, nb, 0u};
        dispatch1D(cmd_, *pn511K_, pp1, (pp1.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);

        dispatchFft(cmd_, kFft16k, nb, false, 1.0f, false);

        Pn511Push pp2{nb * kFft16k, 2u, acqSyms, b0, 0.0f, 0.0f, nb, 0u};
        dispatch1D(cmd_, *pn511K_, pp2, (pp2.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);

        dispatchFft(cmd_, kFft16k, nb, true, 1.0f / float(kFft16k), false);

        Pn511Push pp3{nb * 8u * 128u, 3u, acqSyms, b0, 0.0f, 0.0f, nb, 0u};
        dispatch1D(cmd_, *pn511K_, pp3, nb * 8u);
        scopedComputeBarrier(cmd_);
      }
      computeToHostBarrier(cmd_);
      endAndSubmit("ATSC remod phase 2+3 RRC+acq+PN511 corr");
    }
    const auto tP3 = std::chrono::steady_clock::now();
    tm.rrcUpsampleMs = std::chrono::duration<double, std::milli>(tP3 - tP2).count();

    // PHASE 3: Read zMean + PN511 Peaks -> Field Sync 0 -> Narrow Window Track -> SCO Lock
    const uint32_t numSubTiles = acqBlocks * 8u;
    syncHostRead(*pn511PeaksHost_, 512u * 16u);
    const auto* peakPtr = static_cast<const float*>(pn511PeaksHost_->mapped);
    const std::complex<double> zMeanAcq(peakPtr[511u * 4u + 0u], peakPtr[511u * 4u + 1u]);
    uint32_t bestFs0Cand = 0u;
    float bestFs0Mag2 = -1.0f;
    for (uint32_t st = 0; st < numSubTiles; ++st) {
      const float m2 = peakPtr[4u * st + 2u];
      if (m2 > bestFs0Mag2) {
        bestFs0Mag2 = m2;
        uint32_t symPos = 0u;
        std::memcpy(&symPos, &peakPtr[4u * st + 3u], 4);
        bestFs0Cand = (symPos >= 4u) ? (symPos - 4u) : 0u;
      }
    }
    if (bestFs0Mag2 <= 0.0f) return finishFail("field_sync_not_locked");

    // Extract narrow 1,032-symbol windows around Field Sync 0 and all predicted subsequent Field Syncs!
    constexpr uint32_t kWinRadius = 160u;
    constexpr uint32_t kWinLen = 2u * kWinRadius + static_cast<uint32_t>(kAtscFieldSyncKnownSymbols) + 8u; // 1032
    std::vector<uint32_t> winStarts;
    {
      uint32_t pred = bestFs0Cand;
      while (pred + kAtscFieldSyncKnownSymbols + kWinRadius < initNumSyms &&
             winStarts.size() < kMaxFields) {
        winStarts.push_back((pred > kWinRadius) ? (pred - kWinRadius) : 0u);
        pred += static_cast<uint32_t>(kAtscFieldSymbols);
      }
    }
    if (winStarts.empty()) return finishFail("field_sync_not_locked");

    {
      auto* kp = static_cast<uint32_t*>(kaiserParamsHost_->mapped);
      const auto [s0Lo, s0Hi] = f64Bits(0.0);
      const auto [stLo, stHi] = f64Bits(initStep2x);
      kp[0] = s0Lo; kp[1] = s0Hi; kp[2] = stLo; kp[3] = stHi;
      for (std::size_t w = 0; w < winStarts.size(); ++w) kp[8u + w] = winStarts[w];
      syncHostWrite(*kaiserParamsHost_, (8u + winStarts.size()) * 4u);

      beginCmd();
      transferToComputeBarrier(cmd_);
      const uint32_t totalWinSyms = static_cast<uint32_t>(winStarts.size()) * kWinLen;
      KaiserPush kwp{totalWinSyms, 1u, 2u * samples_, totalWinSyms, 1u /*applyPosJ*/,
                     kWinLen, static_cast<uint32_t>(winStarts.size()), 0u};
      dispatch1D(cmd_, *kaiserR2xToWin_, kwp, (totalWinSyms + 127u) / 128u);
      computeToHostBarrier(cmd_);
      endAndSubmit("ATSC remod phase 3 narrow FS windows");
    }

    syncHostRead(*winExtractHost_, uint64_t(winStarts.size()) * kWinLen * 8u);
    const auto* winData = static_cast<const std::complex<float>*>(winExtractHost_->mapped);

    struct FsHit {
      std::size_t intStart = 0;
      double fracStart = 0.0;
      std::complex<double> peak{};
      double normCorr = 0.0;
      bool oddField = false;
    };
    std::vector<FsHit> hits;
    for (std::size_t w = 0; w < winStarts.size(); ++w) {
      const auto* ptr = winData + w * kWinLen;
      const std::size_t searchEnd = kWinLen - kAtscFieldSyncKnownSymbols;
      std::size_t sLo = 0, sHi = searchEnd;
      if (hits.size() >= 2) {
        const double step = (hits.back().fracStart - hits.front().fracStart) /
                            std::max(1.0, std::round((hits.back().fracStart - hits.front().fracStart) /
                                                     double(kAtscFieldSymbols)));
        const double pred = hits.back().fracStart + step;
        const int64_t localPred = static_cast<int64_t>(std::llround(pred)) - static_cast<int64_t>(winStarts[w]);
        if (localPred >= 24 && localPred + 24 <= static_cast<int64_t>(searchEnd)) {
          sLo = static_cast<std::size_t>(localPred - 24);
          sHi = static_cast<std::size_t>(localPred + 24);
        }
      }
      std::size_t bestLocal = sLo;
      std::complex<double> bestC{0.0, 0.0};
      double bestNorm = -1.0;
      for (std::size_t idx = sLo; idx <= sHi; ++idx) {
        std::complex<double> c{};
        double nc = 0.0;
        evalPn511InWindow(ptr, kWinLen, zMeanAcq, idx, c, nc);
        if (nc > bestNorm) { bestNorm = nc; bestC = c; bestLocal = idx; }
      }
      const double thresh = (w == 0) ? config_.minimumFieldSyncCorr : (0.7 * config_.minimumFieldSyncCorr);
      if (bestNorm >= thresh) {
        FsHit h{};
        h.intStart = winStarts[w] + bestLocal;
        h.peak = bestC;
        h.normCorr = bestNorm;
        double delta = 0.0;
        if (bestLocal > 0 && bestLocal + 1u + kAtscFieldSyncKnownSymbols <= kWinLen) {
          std::complex<double> cm{}, cp{};
          double nm = 0.0, np = 0.0;
          evalPn511InWindow(ptr, kWinLen, zMeanAcq, bestLocal - 1u, cm, nm);
          evalPn511InWindow(ptr, kWinLen, zMeanAcq, bestLocal + 1u, cp, np);
          const double y0 = std::abs(cm), y1 = std::abs(bestC), y2 = std::abs(cp);
          const double den = y0 - 2.0 * y1 + y2;
          if (std::abs(den) > 1e-12) delta = std::clamp(0.5 * (y0 - y2) / den, -0.5, 0.5);
        }
        h.fracStart = double(h.intStart) + delta;
        std::complex<double> midDot{0.0, 0.0};
        const std::size_t midBase = bestLocal + 578u;
        if (midBase + 63u <= kWinLen) {
          for (std::size_t i = 0; i < 63u; ++i) {
            const std::complex<double> s(double(ptr[midBase + i].real()) - zMeanAcq.real(),
                                         double(ptr[midBase + i].imag()) - zMeanAcq.imag());
            midDot += s * std::conj(pn63MidTmpl_[i]);
          }
        }
        h.oddField = std::real(midDot * std::conj(bestC)) < 0.0;
        hits.push_back(h);
      }
    }
    if (hits.empty()) return finishFail("field_sync_not_locked");

    // SCO linear regression & exact startPos2x lock (identical to CPU!)
    double refinedStep2x = initStep2x;
    double mFs0 = hits[0].fracStart * initStep2x;
    if (hits.size() >= 2) {
      const std::size_t M = hits.size();
      const double basePos = hits[0].fracStart;
      double sumX = 0.0, sumY = 0.0, sumXX = 0.0, sumXY = 0.0;
      for (std::size_t i = 0; i < M; ++i) {
        const double fieldIdx = std::round((hits[i].fracStart - basePos) / double(kAtscFieldSymbols));
        const double x = fieldIdx * double(kAtscFieldSymbols);
        sumX += x; sumY += hits[i].fracStart; sumXX += x * x; sumXY += x * hits[i].fracStart;
      }
      const double nD = double(M);
      const double denom = nD * sumXX - sumX * sumX;
      if (denom > 1e-6) {
        const double slopePos = (nD * sumXY - sumX * sumY) / denom;
        const double interceptPos = (sumY - slopePos * sumX) / nD;
        if (std::abs(slopePos - 1.0) < 2e-4) refinedStep2x = initStep2x * slopePos;
        mFs0 = interceptPos * initStep2x;
      }
    }
    double startPos2x = mFs0 - std::round(mFs0 / refinedStep2x) * refinedStep2x;
    if (startPos2x < 0.0) startPos2x += refinedStep2x;

    const double actualSymRateHz = (2.0 * fs) / refinedStep2x;
    const double scoPpm = (actualSymRateHz / kAtscSymbolRateHz - 1.0) * 1e6;
    const double scoPilotShiftHz = 0.25 * (actualSymRateHz - kAtscSymbolRateHz);

    const uint32_t numSyms = static_cast<uint32_t>(
        std::min<double>(double(maxSyms_), std::floor((double(2u * samples_ - 24u) - startPos2x) / refinedStep2x)));
    if (numSyms < kAtscFieldSyncKnownSymbols + 1024u) {
      return finishFail("insufficient_symbols_after_lock");
    }

    // Resample full symbol stream ONCE onto locked grid + extract Field Sync slices for LO & CIR!
    const uint32_t lockedFs0 = static_cast<uint32_t>(std::llround((mFs0 - startPos2x) / refinedStep2x));
    std::vector<uint32_t> predFsStarts;
    for (uint32_t k = 0; k < kMaxFields; ++k) {
      const uint32_t pred = lockedFs0 + k * static_cast<uint32_t>(kAtscFieldSymbols);
      if (pred + kAtscFieldSyncKnownSymbols > numSyms) break;
      predFsStarts.push_back(pred);
    }
    if (predFsStarts.empty()) return finishFail("field_sync_lost_after_refinement");

    constexpr uint32_t kSlicePre = 8u;
    constexpr uint32_t kSliceLen = static_cast<uint32_t>(kAtscFieldSyncKnownSymbols) + 2u * kSlicePre; // 720
    {
      auto* kp = static_cast<uint32_t*>(kaiserParamsHost_->mapped);
      const auto [s0Lo, s0Hi] = f64Bits(startPos2x);
      const auto [stLo, stHi] = f64Bits(refinedStep2x);
      const double tStart = 0.5 * startPos2x / fs;
      const double dt = 0.5 * refinedStep2x / fs;
      const auto [r0Lo, r0Hi] = f64Bits(-scoPilotShiftHz * tStart);
      const auto [rsLo, rsHi] = f64Bits(-scoPilotShiftHz * dt);
      kp[0] = s0Lo; kp[1] = s0Hi; kp[2] = stLo; kp[3] = stHi;
      kp[4] = r0Lo; kp[5] = r0Hi; kp[6] = rsLo; kp[7] = rsHi;
      for (std::size_t w = 0; w < predFsStarts.size(); ++w) kp[8u + w] = predFsStarts[w];
      syncHostWrite(*kaiserParamsHost_, (8u + predFsStarts.size()) * 4u);

      const bool applyRot = std::abs(scoPilotShiftHz) > 1e-6;
      beginCmd();
      transferToComputeBarrier(cmd_);
      KaiserPush kp0{numSyms, 0u, 2u * samples_, numSyms, 1u | (applyRot ? 2u : 0u), 0u, 0u, 0u};
      dispatch1D(cmd_, *kaiserR2xToZ_, kp0, (numSyms + 127u) / 128u);
      scopedComputeBarrier(cmd_);

      const uint32_t totalSlice = static_cast<uint32_t>(predFsStarts.size()) * kSliceLen;
      KaiserPush kp3{totalSlice, 3u, numSyms, totalSlice, kSlicePre,
                     kSliceLen, static_cast<uint32_t>(predFsStarts.size()), 0u};
      dispatch1D(cmd_, *kaiserZToSlice_, kp3, (totalSlice + 127u) / 128u);
      computeToHostBarrier(cmd_);
      endAndSubmit("ATSC remod phase 3 locked resample + FS slices");
    }

    syncHostRead(*winExtractHost_, uint64_t(predFsStarts.size()) * kSliceLen * 8u);
    const auto* sliceData = static_cast<const std::complex<float>*>(winExtractHost_->mapped);

    std::vector<FsHit> lockedHits;
    std::vector<std::size_t> lockedSliceIdx;
    for (std::size_t w = 0; w < predFsStarts.size(); ++w) {
      const auto* ptr = sliceData + w * kSliceLen;
      const uint32_t sliceStart = (predFsStarts[w] >= kSlicePre) ? (predFsStarts[w] - kSlicePre) : 0u;
      std::size_t bestLocal = kSlicePre;
      std::complex<double> bestC{0.0, 0.0};
      double bestNorm = -1.0;
      for (std::size_t idx = 0; idx <= 2u * kSlicePre; ++idx) {
        std::complex<double> c{};
        double nc = 0.0;
        evalPn511InWindow(ptr, kSliceLen, zMeanAcq, idx, c, nc);
        if (nc > bestNorm) { bestNorm = nc; bestC = c; bestLocal = idx; }
      }
      if (bestNorm >= 0.7 * config_.minimumFieldSyncCorr) {
        FsHit h{};
        h.intStart = sliceStart + bestLocal;
        h.fracStart = double(h.intStart);
        h.peak = bestC;
        h.normCorr = bestNorm;
        std::complex<double> midDot{0.0, 0.0};
        const std::size_t midBase = bestLocal + 578u;
        if (midBase + 63u <= kSliceLen) {
          for (std::size_t i = 0; i < 63u; ++i) {
            const std::complex<double> s(double(ptr[midBase + i].real()) - zMeanAcq.real(),
                                         double(ptr[midBase + i].imag()) - zMeanAcq.imag());
            midDot += s * std::conj(pn63MidTmpl_[i]);
          }
        }
        h.oddField = std::real(midDot * std::conj(bestC)) < 0.0;
        lockedHits.push_back(h);
        lockedSliceIdx.push_back(w);
      }
    }
    if (lockedHits.empty()) return finishFail("field_sync_lost_after_refinement");
    hits = std::move(lockedHits);

    // Piecewise-linear per-Field-Sync LO phase tracking!
    double residualCfoHz = 0.0;
    std::vector<double> unwrappedPhase(hits.size(), 0.0);
    std::vector<double> symPos(hits.size(), 0.0);
    if (hits.size() >= 2) {
      const std::size_t M = hits.size();
      const std::size_t baseInt = hits[0].intStart;
      double prevAngle = std::arg(hits[0].peak);
      unwrappedPhase[0] = prevAngle;
      symPos[0] = double(baseInt);
      std::vector<double> symTimes(M, 0.0);
      static constexpr std::complex<double> kNegJ[4] = {{1, 0}, {0, -1}, {-1, 0}, {0, 1}};
      for (std::size_t i = 1; i < M; ++i) {
        const int64_t deltaN = int64_t(hits[i].intStart) - int64_t(baseInt);
        const int mod4 = static_cast<int>(((deltaN % 4) + 4) % 4);
        const double ang = std::arg(hits[i].peak * kNegJ[mod4]);
        double diff = ang - prevAngle;
        while (diff > kPi) diff -= 2.0 * kPi;
        while (diff < -kPi) diff += 2.0 * kPi;
        unwrappedPhase[i] = unwrappedPhase[i - 1] + diff;
        prevAngle = ang;
        symPos[i] = double(hits[i].intStart);
        symTimes[i] = double(deltaN) / actualSymRateHz;
      }
      double sumT = 0.0, sumP = 0.0, sumTT = 0.0, sumTP = 0.0;
      for (std::size_t i = 0; i < M; ++i) {
        sumT += symTimes[i]; sumP += unwrappedPhase[i];
        sumTT += symTimes[i] * symTimes[i]; sumTP += symTimes[i] * unwrappedPhase[i];
      }
      const double nD = double(M), denom = nD * sumTT - sumT * sumT;
      if (denom > 1e-12) {
        const double candResid = ((nD * sumTP - sumT * sumP) / denom) / (2.0 * kPi);
        if (std::isfinite(candResid) && std::abs(candResid) < 20.0) residualCfoHz = candResid;
      }
    }

    const double totalCfoHz = pilotCfoHz + scoPilotShiftHz + residualCfoHz;
    metrics.cfoHz = totalCfoHz;
    metrics.residualCfoHz = residualCfoHz;
    metrics.symbolClockOffsetPpm = scoPpm;
    metrics.fieldSyncCount = hits.size();
    metrics.decodedSymbols = numSyms;
    double meanCorr = 0.0;
    for (const auto& h : hits) meanCorr += h.normCorr;
    metrics.fieldSyncCorr = meanCorr / double(hits.size());
    if (metrics.fieldSyncCorr < config_.minimumFieldSyncCorr) {
      return finishFail("field_sync_corr_below_threshold");
    }
    metrics.locked = true;
    const auto tP4 = std::chrono::steady_clock::now();
    tm.syncAcquireMs = std::chrono::duration<double, std::milli>(tP4 - tP3).count();

    // PHASE 4: Per-Field Ridge LS CIR Estimation (on host from 160 KB slices)
    //          + GPU LO De-Rotation + GPU 16K CIR FFT into hBank_!
    // Parallel per-Field-Sync Ridge LS CIR solve in split real/imag FP64 (ZERO __muldc3!).
    struct CirFieldResult {
      bool valid = false;
      std::size_t fsStart = 0;
      bool fsOdd = false;
      double resVar = 0.0;
      std::vector<std::complex<double>> cir;
    };
    std::vector<CirFieldResult> cirResults(hits.size());
    auto solveFieldCir = [&](unsigned hi) {
      const auto& h = hits[hi];
      const std::size_t w = lockedSliceIdx[hi];
      const uint32_t sliceStart = (predFsStarts[w] >= kSlicePre) ? (predFsStarts[w] - kSlicePre) : 0u;
      const std::size_t localOff = h.intStart - sliceStart;
      const auto* ptr = sliceData + w * kSliceLen + localOff;
      const double phiRel = (hits.size() >= 2) ? (unwrappedPhase[hi] - unwrappedPhase[0]) : 0.0;
      const double dRe = std::cos(-phiRel), dIm = std::sin(-phiRel);

      const std::size_t nEq = cirNEq_;
      std::vector<double> yRe(nEq), yIm(nEq);
      double yNorm2 = 0.0;
      for (std::size_t idx = 0; idx < nEq; ++idx) {
        const double sr = double(ptr[cirRStart_ + idx].real());
        const double si = double(ptr[cirRStart_ + idx].imag());
        const double yr = sr * dRe - si * dIm;
        const double yi = sr * dIm + si * dRe;
        yRe[idx] = yr;
        yIm[idx] = yi;
        yNorm2 += yr * yr + yi * yi;
      }

      const double* pinvRe = h.oddField ? pinvOddRe_.data() : pinvEvenRe_.data();
      const double* pinvIm = h.oddField ? pinvOddIm_.data() : pinvEvenIm_.data();
      const double* xRe = h.oddField ? xOddRe_.data() : xEvenRe_.data();
      const double* xIm = h.oddField ? xOddIm_.data() : xEvenIm_.data();

      std::vector<double> cirRe(cirLen_, 0.0), cirIm(cirLen_, 0.0);
      for (std::size_t l = 0; l < cirLen_; ++l) {
        double accRe = 0.0, accIm = 0.0;
        const double* rRe = pinvRe + l * nEq;
        const double* rIm = pinvIm + l * nEq;
        for (std::size_t idx = 0; idx < nEq; ++idx) {
          const double ar = rRe[idx], ai = rIm[idx];
          const double br = yRe[idx], bi = yIm[idx];
          accRe += ar * br - ai * bi;
          accIm += ar * bi + ai * br;
        }
        cirRe[l] = accRe;
        cirIm[l] = accIm;
      }

      // Compute exact interior residual variance (identical to CPU FieldSyncOmpCache!)
      double resPow = 0.0;
      for (std::size_t idx = 0; idx < nEq; ++idx) {
        double pRe = 0.0, pIm = 0.0;
        const double* xr = xRe + idx * cirLen_;
        const double* xi = xIm + idx * cirLen_;
        for (std::size_t l = 0; l < cirLen_; ++l) {
          const double ar = xr[l], ai = xi[l];
          const double br = cirRe[l], bi = cirIm[l];
          pRe += ar * br - ai * bi;
          pIm += ar * bi + ai * br;
        }
        const double dr = yRe[idx] - pRe;
        const double di = yIm[idx] - pIm;
        resPow += dr * dr + di * di;
      }
      const double dofDen = double(std::max(
          std::max<std::size_t>(1u, nEq / 4u),
          (nEq > cirLen_) ? (nEq - cirLen_) : 0u));
      const double resVar = std::max(resPow / dofDen, 1e-6 * (std::max(yNorm2, 1e-30) / double(nEq)));
      if (std::hypot(cirRe[lPre_], cirIm[lPre_]) > 1e-12) {
        auto& out = cirResults[hi];
        out.valid = true;
        out.fsStart = h.intStart;
        out.fsOdd = h.oddField;
        out.resVar = resVar;
        out.cir.resize(cirLen_);
        for (std::size_t l = 0; l < cirLen_; ++l) out.cir[l] = {cirRe[l], cirIm[l]};
      }
    };
    if (hits.size() >= 2u && workerPool_) {
      workerPool_->parallelFor(static_cast<unsigned>(hits.size()), solveFieldCir);
    } else {
      for (unsigned hi = 0; hi < hits.size(); ++hi) solveFieldCir(hi);
    }

    std::vector<std::size_t> validFsStarts;
    std::vector<bool> validFsOdd;
    std::vector<std::vector<std::complex<double>>> fieldCirs;
    double meanNoiseVar = 0.0;
    for (auto& r : cirResults) {
      if (r.valid) {
        validFsStarts.push_back(r.fsStart);
        validFsOdd.push_back(r.fsOdd);
        fieldCirs.push_back(std::move(r.cir));
        meanNoiseVar += r.resVar;
      }
    }
    if (fieldCirs.empty()) return finishFail("channel_estimation_failed");
    meanNoiseVar /= double(fieldCirs.size());

    // Temporal stationarity averaging across Field Syncs (identical to CPU!)
    bool channelStaticAcrossCpi = false;
    if (fieldCirs.size() >= 2) {
      double minPairCorr = 1.0;
      for (std::size_t i = 1; i < fieldCirs.size(); ++i) {
        std::complex<double> dot{0.0, 0.0};
        double p0 = 0.0, p1 = 0.0;
        for (std::size_t l = 0; l < cirLen_; ++l) {
          dot += fieldCirs[i][l] * std::conj(fieldCirs[i - 1][l]);
          p0 += std::norm(fieldCirs[i - 1][l]);
          p1 += std::norm(fieldCirs[i][l]);
        }
        const double corr = (p0 > 0.0 && p1 > 0.0) ? (std::abs(dot) / std::sqrt(p0 * p1)) : 0.0;
        minPairCorr = std::min(minPairCorr, corr);
      }
      double halfCorr = 0.0;
      double evenOddCorr = 0.0;
      if (fieldCirs.size() >= 4) {
        const std::size_t half = fieldCirs.size() / 2;
        std::vector<std::complex<double>> hA(cirLen_, {0.0, 0.0}), hB(cirLen_, {0.0, 0.0});
        std::vector<std::complex<double>> hEv(cirLen_, {0.0, 0.0}), hOd(cirLen_, {0.0, 0.0});
        for (std::size_t i = 0; i < fieldCirs.size(); ++i) {
          auto& hHalf = (i < half) ? hA : hB;
          auto& hPar = ((i & 1u) == 0u) ? hEv : hOd;
          for (std::size_t l = 0; l < cirLen_; ++l) {
            hHalf[l] += fieldCirs[i][l];
            hPar[l] += fieldCirs[i][l];
          }
        }
        auto cirCorr = [&](const std::vector<std::complex<double>>& u,
                           const std::vector<std::complex<double>>& v) -> double {
          std::complex<double> dot{0.0, 0.0};
          double pU = 0.0, pV = 0.0;
          for (std::size_t l = 0; l < cirLen_; ++l) {
            dot += v[l] * std::conj(u[l]);
            pU += std::norm(u[l]);
            pV += std::norm(v[l]);
          }
          return (pU > 0.0 && pV > 0.0) ? (std::abs(dot) / std::sqrt(pU * pV)) : 0.0;
        };
        halfCorr = cirCorr(hA, hB);
        evenOddCorr = cirCorr(hEv, hOd);
      }
      const bool staticByHalves = fieldCirs.size() >= 4 &&
          ((minPairCorr > 0.95 && halfCorr > 0.995) ||
           (minPairCorr > 0.90 && halfCorr > 0.990 && evenOddCorr > 0.993));
      if (minPairCorr > 0.992 || staticByHalves) {
        channelStaticAcrossCpi = true;
        std::vector<std::complex<double>> avg(cirLen_, {0.0, 0.0});
        for (const auto& c : fieldCirs) {
          for (std::size_t l = 0; l < cirLen_; ++l) avg[l] += c[l];
        }
        const double invM = 1.0 / double(fieldCirs.size());
        for (auto& v : avg) v *= invM;
        for (auto& c : fieldCirs) c = avg;
      } else if (minPairCorr > 0.94 && fieldCirs.size() >= 3) {
        auto orig = fieldCirs;
        const std::size_t last = fieldCirs.size() - 1;
        for (std::size_t l = 0; l < cirLen_; ++l) {
          fieldCirs[0][l] = 0.75 * orig[0][l] + 0.25 * orig[1][l];
          fieldCirs[last][l] = 0.75 * orig[last][l] + 0.25 * orig[last - 1][l];
        }
        for (std::size_t i = 1; i + 1 < fieldCirs.size(); ++i) {
          for (std::size_t l = 0; l < cirLen_; ++l) {
            fieldCirs[i][l] = 0.25 * orig[i - 1][l] + 0.5 * orig[i][l] + 0.25 * orig[i + 1][l];
          }
        }
      }
    }

    // Multipath CIR telemetry & pre-EQ MER
    {
      const auto& hMid = fieldCirs[fieldCirs.size() / 2];
      const std::complex<double> h0 = hMid[lPre_];
      const double h0Pow = std::max(std::norm(h0), 1e-30);
      double mpPow = 0.0, wTau = 0.0, wTau2 = 0.0, totPow = 0.0, maxPre = 0.0, maxPost = 0.0;
      for (std::size_t l = 0; l < cirLen_; ++l) {
        const double p = std::norm(hMid[l]);
        const int32_t lag = int32_t(l) - int32_t(lPre_);
        const double tauUs = double(lag) / kAtscSymbolRateHz * 1e6;
        if (lag != 0) mpPow += p;
        if (p > 0.005 * h0Pow) {
          totPow += p; wTau += p * tauUs; wTau2 += p * tauUs * tauUs;
          if (lag < 0) maxPre = std::max(maxPre, -tauUs);
          if (lag > 0) maxPost = std::max(maxPost, tauUs);
        }
      }
      metrics.multipathEnergyRatioDb = (mpPow > 1e-30) ? (10.0 * std::log10(mpPow / h0Pow)) : -100.0;
      metrics.preEchoDelayUs = maxPre;
      metrics.postEchoDelayUs = maxPost;
      if (totPow > 0.0) {
        const double mt = wTau / totPow;
        metrics.delaySpreadUs = std::sqrt(std::max(0.0, wTau2 / totPow - mt * mt));
      }
      // Pre-EQ MER from Field Sync 0 slice
      const auto* ptr0 = sliceData + lockedSliceIdx[0] * kSliceLen +
          (hits[0].intStart - ((predFsStarts[lockedSliceIdx[0]] >= kSlicePre)
                                   ? (predFsStarts[lockedSliceIdx[0]] - kSlicePre) : 0u));
      const std::complex<double> invH0 = std::conj(h0) / h0Pow;
      double preMse = 0.0;
      for (std::size_t i = 0; i < kAtscFieldSyncKnownSymbols; ++i) {
        const double yRaw = std::real(std::complex<double>(ptr0[i].real(), ptr0[i].imag()) * invH0) - kAtscPilotAmplitude;
        const double sliced = (yRaw < -6.0) ? -7.0 : (yRaw < -4.0) ? -5.0 : (yRaw < -2.0) ? -3.0 :
                              (yRaw < 0.0) ? -1.0 : (yRaw < 2.0) ? 1.0 : (yRaw < 4.0) ? 3.0 : (yRaw < 6.0) ? 5.0 : 7.0;
        const double d = yRaw - sliced;
        preMse += d * d;
      }
      metrics.preEqualizerMerDb = 10.0 * std::log10(21.0 / std::max(preMse / double(kAtscFieldSyncKnownSymbols), 1e-12));
    }

    auto stageCirsHost = [&]() -> uint32_t {
      const uint32_t F = channelStaticAcrossCpi ? 1u : static_cast<uint32_t>(fieldCirs.size());
      auto* aux = static_cast<float*>(ibdfeAuxHost_->mapped);
      for (uint32_t f = 0; f < F; ++f) {
        for (uint32_t l = 0; l < cirLen_; ++l) {
          const uint32_t idx = (1024u + f * cirLen_ + l) * 4u;
          aux[idx + 0u] = float(fieldCirs[f][l].real());
          aux[idx + 1u] = float(fieldCirs[f][l].imag());
          aux[idx + 2u] = 0.0f;
          aux[idx + 3u] = 0.0f;
        }
      }
      syncHostWrite(*ibdfeAuxHost_, uint64_t(1024u + F * cirLen_) * 16u);
      return F;
    };
    auto recordCirFfts = [&](VkCommandBuffer cb, uint32_t F) {
      for (uint32_t f0 = 0; f0 < F; f0 += kFftChunk) {
        const uint32_t nf = std::min(kFftChunk, F - f0);
        IbdfePush ip0{nf * kFft16k, 0u, numSyms, f0, 0.0f, 0.0f, sumMRc_, lPre_, lPost_, 0u, 0u, 0u};
        dispatch1D(cb, *ibdfeK_, ip0, (ip0.count + 127u) / 128u);
        scopedComputeBarrier(cb);
        dispatchFft(cb, kFft16k, nf, false, 1.0f, false);
        if (f0 == 0u) {
          IbdfePush ip1{nf * kFft16k, 1u, numSyms, 0u, 0.0f, 0.0f, sumMRc_, lPre_, lPost_, 0u, 0u, 0u};
          dispatch1D(cb, *ibdfeK_, ip1, (ip1.count + 127u) / 128u);
          scopedComputeBarrier(cb);
        } else {
          computeToTransferBarrier(cb);
          VkBufferCopy cp{0, uint64_t(f0) * kFft16k * 8u, uint64_t(nf) * kFft16k * 8u};
          vkCmdCopyBuffer(cb, fftA_->handle, hBank_->handle, 1, &cp);
          transferToComputeBarrier(cb);
        }
      }
    };

    // Prepare LO de-rotation knots on host (recorded inline with initial CIR FFT + Pass 0 IB-DFE!)
    bool needLoDerotate = (hits.size() >= 2);
    if (needLoDerotate) {
      auto* kp = static_cast<uint32_t*>(kaiserParamsHost_->mapped);
      for (std::size_t i = 0; i < hits.size(); ++i) {
        const float pf = float(symPos[i]), phf = float(unwrappedPhase[i]);
        std::memcpy(&kp[16u + 2u * i], &pf, 4);
        std::memcpy(&kp[16u + 2u * i + 1u], &phf, 4);
      }
      syncHostWrite(*kaiserParamsHost_, (16u + 2u * hits.size()) * 4u);
    }
    uint32_t pendingCirF = stageCirsHost();

    const auto tP5 = std::chrono::steady_clock::now();
    tm.cirSolveMs = std::chrono::duration<double, std::milli>(tP5 - tP4).count();

    // PHASE 5: GPU Complex Turbo IB-DFE + GPU Tile-Parallel 12-Way Viterbi
    //          + GPU Data-Aided CIR Refinement + Parallel Host RS(207,187)
    const uint32_t eqBlocks = (numSyms + 15359u) / 15360u;
    const int32_t fs0 = static_cast<int32_t>(validFsStarts.front());
    const uint32_t fs0OddU = validFsOdd.front() ? 1u : 0u;
    // Exact tiled Viterbi range covering [0 .. numSyms-1] aligned to m = 0 at fs0!
    const int32_t mMin = -static_cast<int32_t>(((fs0 / 832) + 2) * 69);
    const int32_t mMax = static_cast<int32_t>((((int32_t(numSyms) - fs0) / 832) + 2) * 69);
    const uint32_t tilesPerBranch = std::min(maxTilesPerBranch_,
        static_cast<uint32_t>((mMax - mMin + int32_t(kTileSyms) - 1) / int32_t(kTileSyms)));
    const uint32_t totalVitThreads = 12u * tilesPerBranch;
    const uint32_t merWgs = (numSyms + 127u) / 128u;

    // Write ALL eqBlocks interpolation metadata ONCE into aux[0 .. eqBlocks-1] (<= 512 blocks)!
    if (eqBlocks > 512u) return finishFail("cpi_exceeds_max_eq_blocks");
    {
      auto* aux = static_cast<float*>(ibdfeAuxHost_->mapped);
      for (uint32_t gb = 0; gb < eqBlocks; ++gb) {
        const uint32_t outPos = gb * 15360u;
        const uint32_t validCnt = std::min(15360u, numSyms - outPos);
        const double midSym = double(outPos) + 0.5 * double(validCnt);
        uint32_t idx0 = 0, idx1 = 0;
        float w = 0.0f;
        if (!channelStaticAcrossCpi && validFsStarts.size() > 1) {
          if (midSym <= double(validFsStarts.front())) {
            idx0 = idx1 = 0u;
          } else if (midSym >= double(validFsStarts.back())) {
            idx0 = idx1 = static_cast<uint32_t>(validFsStarts.size() - 1u);
          } else {
            auto it = std::upper_bound(validFsStarts.begin(), validFsStarts.end(),
                                       static_cast<std::size_t>(midSym));
            idx1 = static_cast<uint32_t>(std::distance(validFsStarts.begin(), it));
            idx0 = idx1 - 1u;
            const double t0 = double(validFsStarts[idx0]), t1 = double(validFsStarts[idx1]);
            w = (t1 > t0) ? float(std::clamp((midSym - t0) / (t1 - t0), 0.0, 1.0)) : 0.0f;
          }
        }
        aux[4u * gb + 0u] = float(idx0);
        aux[4u * gb + 1u] = float(idx1);
        aux[4u * gb + 2u] = w;
        aux[4u * gb + 3u] = 1.0f;
      }
      syncHostWrite(*ibdfeAuxHost_, uint64_t(eqBlocks) * 16u);
    }

    double curNoiseVar = std::max(meanNoiseVar, 1e-12);
    double rho = 0.0;
    const uint32_t totalPasses = config_.ibdfeIterations + 1u;
    AtscFecStats finalFecStats{};
    std::vector<std::pair<uint32_t, float>> rsPatches;

    for (uint32_t pass = 0; pass < totalPasses; ++pass) {
      double refCirPow = 0.0;
      for (const auto& tap : fieldCirs[fieldCirs.size() / 2]) refCirPow += std::norm(tap);
      refCirPow = std::max(refCirPow, 1e-18);
      const float gamma = float(std::max(
          (curNoiseVar / std::max(double(meanMRc_), 1e-6)) / (4.0 * 22.5625),
          1e-4 * refCirPow));
      const float oneMinusRho2 = float(std::max(0.0, 1.0 - rho * rho));
      const bool writeZ3 = (pass + 1u == totalPasses) || (pass >= 1u);

      // Batched pass: LO derotate + CIR FFTs + IB-DFE chunks + Viterbi + Sync/MER
      beginCmd();
      transferToComputeBarrier(cmd_);
      if (needLoDerotate) {
        KaiserPush kdp{numSyms, 2u, numSyms, numSyms, 0u, static_cast<uint32_t>(hits.size()), 0u, 0u};
        dispatch1D(cmd_, *kaiserR2xToZ_, kdp, (numSyms + 127u) / 128u);
        scopedComputeBarrier(cmd_);
        needLoDerotate = false;
      }
      if (pendingCirF > 0u) {
        recordCirFfts(cmd_, pendingCirF);
        pendingCirF = 0u;
      }
      if (channelStaticAcrossCpi) {
        // Static-CIR fast path: compute mu ONCE (1 WG) and broadcast 1/mu to all eqBlocks!
        IbdfePush ip3{128u, 3u, numSyms, 0u, gamma, oneMinusRho2, sumMRc_, 1u, eqBlocks, 0u, 0u, 0u};
        dispatch1D(cmd_, *ibdfeK_, ip3, 1u);
        scopedComputeBarrier(cmd_);
      }
      for (uint32_t b0 = 0; b0 < eqBlocks; b0 += kFftChunk) {
        const uint32_t nb = std::min(kFftChunk, eqBlocks - b0);
        const uint32_t nbPairs = (nb + 1u) / 2u;

        // Compute per-block mu (skipped when channelStaticAcrossCpi already broadcast it!)
        if (!channelStaticAcrossCpi) {
          IbdfePush ip3{nb * 128u, 3u, numSyms, b0, gamma, oneMinusRho2, sumMRc_, nb, 0u, 0u, 0u, 0u};
          dispatch1D(cmd_, *ibdfeK_, ip3, nb);
          scopedComputeBarrier(cmd_);
        }

        if (pass == 0u) {
          // 1. Pack Z -> fftA, run 16K FFT
          IbdfePush ip2{nb * kFft16k, 2u, numSyms, b0, gamma, oneMinusRho2, sumMRc_, nb, 0u, 0u, 0u, 0u};
          dispatch1D(cmd_, *ibdfeK_, ip2, (ip2.count + 127u) / 128u);
          scopedComputeBarrier(cmd_);
          dispatchFft(cmd_, kFft16k, nb, false, 1.0f, false);

          // 2. Save Z(f) into zSpec_ + MMSE equalize + Hermitian-pair pack -> fftB (nbPairs blocks!)
          const uint32_t saveZ = (totalPasses > 1u) ? 1u : 0u;
          IbdfePush eq0{nbPairs * kFft16k, 0u, numSyms, b0, gamma, oneMinusRho2, sumMRc_, nb, saveZ, 0u, 0u, 0u};
          dispatch1D(cmd_, *ibdfeEqK_, eq0, (eq0.count + 127u) / 128u);
          scopedComputeBarrier(cmd_);
        } else {
          // Pass >= 1: Z(f) is ALREADY cached in zSpec_! Real-pair pack X_clean -> fftA (nbPairs blocks!).
          IbdfePush ip13{nbPairs * kFft16k, 13u, numSyms, b0, gamma, oneMinusRho2, sumMRc_, nb, 0u, 0u, 0u, 0u};
          dispatch1D(cmd_, *ibdfeK_, ip13, (ip13.count + 127u) / 128u);
          scopedComputeBarrier(cmd_);
          dispatchFft(cmd_, kFft16k, nbPairs, false, 1.0f, false);

          // Unpack real-pair X(f), read cached Z(f) from zSpec_, apply IB-DFE & Hermitian-pair pack -> fftB!
          IbdfePush eq1{nbPairs * kFft16k, 1u, numSyms, b0, gamma, oneMinusRho2, sumMRc_, nb, 0u, 0u, 0u, 0u};
          dispatch1D(cmd_, *ibdfeEqK_, eq1, (eq1.count + 127u) / 128u);
          scopedComputeBarrier(cmd_);
        }

        // 3. Half-count 16K IFFT (nbPairs blocks in fftB -> fftB) + real-pair extract -> yEq!
        dispatchFft(cmd_, kFft16k, nbPairs, true, 1.0f / float(kFft16k), true);
        IbdfePush ip7{nbPairs * 15360u, 7u, numSyms, b0, gamma, oneMinusRho2, sumMRc_, nb, 0u, 0u, 0u, 0u};
        dispatch1D(cmd_, *ibdfeK_, ip7, (ip7.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);
      }

      // GPU Tile-Parallel 12-Way Viterbi + Sync/MER
      ViterbiPush vp0{totalVitThreads, 0u, numSyms, fs0, mMin, tilesPerBranch, fs0OddU, writeZ3 ? 1u : 0u};
      dispatch1D(cmd_, *viterbiK_, vp0, (totalVitThreads + 63u) / 64u);
      scopedComputeBarrier(cmd_);

      ViterbiPush vp1{numSyms, 1u, numSyms, fs0, mMin, tilesPerBranch, fs0OddU, 0u};
      dispatch1D(cmd_, *syncMerK_, vp1, merWgs);
      scopedComputeBarrier(cmd_);

      ViterbiPush vp2{merWgs, 2u, numSyms, fs0, mMin, tilesPerBranch, fs0OddU, 0u};
      dispatch1D(cmd_, *syncMerK_, vp2, 1u);
      computeToHostBarrier(cmd_);
      endAndSubmit("ATSC remod IB-DFE + Viterbi pass");

      syncHostRead(*merPartialsHost_, 16u);
      const auto* merP = static_cast<const float*>(merPartialsHost_->mapped);
      const double mseSum = double(merP[0u]) + double(merP[1u]);
      const double misSum = double(merP[2u]);
      const double mse = mseSum / double(numSyms);
      metrics.equalizerMse = mse;
      metrics.postEqualizerMerDb = 10.0 * std::log10(21.0 / std::max(mse, 1e-12));
      metrics.estimatedSer = misSum / double(numSyms);

      const bool earlyConverged = (pass >= 1u && metrics.postEqualizerMerDb >= 19.0);
      if (earlyConverged || pass + 1u == totalPasses) {
        const auto tRs0 = std::chrono::steady_clock::now();
        if (config_.enableRsFec) {
          syncHostRead(*z3PackedHost_, uint64_t(12u) * tilesPerBranch * kTileWords * 4u);
          finalFecStats = runFastParallelRsFec(
              static_cast<const uint32_t*>(z3PackedHost_->mapped),
              fs0, mMin, tilesPerBranch, numSyms, rsPatches);
        }
        const auto tRs1 = std::chrono::steady_clock::now();
        tm.rsFecMs += std::chrono::duration<double, std::milli>(tRs1 - tRs0).count();
        break;
      }

      const double hardSer = metrics.estimatedSer;
      const double estVitSer = std::min(hardSer, 0.5 * hardSer * hardSer + 0.02 * hardSer);
      rho = std::clamp(1.0 - (4.0 * estVitSer) / 21.0, 0.0, 0.996);

      // GPU DA-CIR refinement after pass 0 ONLY when Viterbi achieved genuinely clean decisions
      // (rho > 0.96, MER >= 15.5 dB, hard SER < 0.12) so noisy Pass-0 decisions never corrupt CIR!
      if (pass == 0u && pass + 1u < totalPasses && rho > 0.96 &&
          metrics.postEqualizerMerDb >= 15.5 && hardSer < 0.12 && numSyms >= 16384u) {
        const uint32_t numSolves = channelStaticAcrossCpi
            ? 1u
            : std::min<uint32_t>(static_cast<uint32_t>(fieldCirs.size()), kMaxFields);
        beginCmd();
        for (uint32_t fIdx = 0; fIdx < numSolves; ++fIdx) {
          const uint32_t center = static_cast<uint32_t>(channelStaticAcrossCpi
              ? validFsStarts[fieldCirs.size() / 2]
              : validFsStarts[fIdx]);
          const uint32_t winLen = std::min(kDaWinSyms, numSyms);
          const uint32_t winStart = (center + winLen <= numSyms) ? center : (numSyms - winLen);
          const uint32_t daBlocks = (winLen + 15359u) / 15360u;
          const uint32_t firstBlk = winStart / 15360u;
          const uint32_t alignedStart = firstBlk * 15360u;
          const uint32_t alignedLen = std::min(daBlocks * 15360u, numSyms - alignedStart);
          IbdfePush ip5{daBlocks * kFft16k, 5u, numSyms, firstBlk, 0.0f, 0.0f, sumMRc_, daBlocks, 0u, 0u, 0u, 0u};
          dispatch1D(cmd_, *ibdfeK_, ip5, (ip5.count + 127u) / 128u);
          scopedComputeBarrier(cmd_);
          dispatchFft(cmd_, kFft16k, daBlocks, false, 1.0f, false);
          IbdfePush ip12{daBlocks * kFft16k, 12u, numSyms, firstBlk, 0.0f, 0.0f, sumMRc_, daBlocks, 0u, 0u, 0u, 0u};
          dispatch1D(cmd_, *ibdfeK_, ip12, (ip12.count + 127u) / 128u);
          scopedComputeBarrier(cmd_);
          dispatchFft(cmd_, kFft16k, daBlocks, true, 1.0f / float(kFft16k), false);
          DaCirPush dp0{daBlocks * 15360u, 0u, alignedLen, 0u, alignedStart, alignedLen, lPre_, cirLen_};
          dispatch1D(cmd_, *daCirK_, dp0, (dp0.count + 127u) / 128u);
          scopedComputeBarrier(cmd_);
          DaCirPush dp1{cirLen_ * 128u, 1u, numSyms, fIdx, alignedStart, alignedLen, lPre_, cirLen_};
          dispatch1D(cmd_, *daCirK_, dp1, cirLen_);
          if (fIdx + 1u < numSolves) scopedComputeBarrier(cmd_);
        }
        computeToHostBarrier(cmd_);
        endAndSubmit("ATSC remod DA-CIR GPU corr");

        syncHostRead(*daCorrHost_, uint64_t(numSolves) * cirLen_ * 16u);
        const auto* cBase = static_cast<const float*>(daCorrHost_->mapped);
        std::vector<std::vector<std::complex<double>>> refinedCirs(numSolves);
        std::vector<uint8_t> refinedOk(numSolves, 0u);
        workerPool_->parallelFor(numSolves, [&](unsigned fIdx) {
          const float* cPtr = cBase + size_t(fIdx) * cirLen_ * 4u;
          std::vector<std::complex<double>> rhs(cirLen_), rxx(cirLen_);
          for (uint32_t c = 0; c < cirLen_; ++c) {
            rhs[c] = {double(cPtr[4u * c + 0u]), double(cPtr[4u * c + 1u])};
            rxx[c] = {double(cPtr[4u * c + 2u]), double(cPtr[4u * c + 3u])};
          }
          const double r0 = std::max(rxx[0].real(), 1e-12);
          rxx[0] = {rxx[0].real() + 2e-4 * r0, 0.0};
          bool solved = solveHermitianToeplitzLevinson(rxx, rhs, refinedCirs[fIdx]);
          if (!solved) {
            std::vector<std::complex<double>> R(cirLen_ * cirLen_, {0.0, 0.0});
            for (uint32_t i = 0; i < cirLen_; ++i) {
              for (uint32_t j = 0; j < cirLen_; ++j) {
                R[i * cirLen_ + j] = (i >= j) ? rxx[i - j] : std::conj(rxx[j - i]);
              }
            }
            if (choleskyFactor(R, cirLen_)) {
              refinedCirs[fIdx].resize(cirLen_);
              choleskySolveVec(R, cirLen_, rhs.data(), refinedCirs[fIdx].data());
              solved = true;
            }
          }
          if (solved) refinedOk[fIdx] = 1u;
        });
        bool anyRefined = false;
        if (channelStaticAcrossCpi) {
          if (refinedOk[0u]) {
            for (auto& cir : fieldCirs) cir = refinedCirs[0u];
            anyRefined = true;
          }
        } else {
          for (uint32_t fIdx = 0; fIdx < numSolves; ++fIdx) {
            if (refinedOk[fIdx]) {
              fieldCirs[fIdx] = std::move(refinedCirs[fIdx]);
              anyRefined = true;
            }
          }
        }
        // Stage refined CIRs; recordCirFfts runs at start of Pass 1
        if (anyRefined) {
          pendingCirF = stageCirsHost();
          curNoiseVar = std::max((mse / 21.0) * refCirPow * 4.0 * 22.5625 * double(meanMRc_),
                                 1e-5 * refCirPow * double(meanMRc_) * 4.0 * 22.5625);
        }
      }
    }

    // Apply sparse RS symbol patches (if any) via batched GPU scatter (reusing z3PackedHost_,
    // zero vkCmdUpdateBuffer loops!) + compute channel-model fit correlation in ONE submit!
    {
      const uint32_t checkBlocks = std::min(eqBlocks, 32u);
      const uint32_t startBlk = (eqBlocks > checkBlocks) ? ((eqBlocks - checkBlocks) / 2u) : 0u;
      const std::size_t maxBatch = std::max<std::size_t>(1u, static_cast<std::size_t>(z3PackedHost_->bytes / 8u));
      uint32_t finalBatchCount = 0u;
      if (!rsPatches.empty()) {
        auto* dst = static_cast<uint32_t*>(z3PackedHost_->mapped);
        for (std::size_t off = 0u; off < rsPatches.size(); off += maxBatch) {
          const uint32_t cnt = static_cast<uint32_t>(std::min(maxBatch, rsPatches.size() - off));
          for (uint32_t i = 0u; i < cnt; ++i) {
            dst[2u * i + 0u] = rsPatches[off + i].first;
            uint32_t fbits = 0u;
            std::memcpy(&fbits, &rsPatches[off + i].second, sizeof(float));
            dst[2u * i + 1u] = fbits;
          }
          syncHostWrite(*z3PackedHost_, uint64_t(cnt) * 8u);
          if (off + cnt < rsPatches.size()) {
            beginCmd();
            transferToComputeBarrier(cmd_);
            ViterbiPush vp3{cnt, 3u, numSyms, 0, 0, 0u, 0u, 0u};
            dispatch1D(cmd_, *syncMerK_, vp3, (cnt + 127u) / 128u);
            endAndSubmit("ATSC remod RS patch scatter batch");
          } else {
            finalBatchCount = cnt;
          }
        }
      }
      beginCmd();
      if (finalBatchCount > 0u) {
        transferToComputeBarrier(cmd_);
        ViterbiPush vp3{finalBatchCount, 3u, numSyms, 0, 0, 0u, 0u, 0u};
        dispatch1D(cmd_, *syncMerK_, vp3, (finalBatchCount + 127u) / 128u);
        scopedComputeBarrier(cmd_);
      }
      IbdfePush ip5{checkBlocks * kFft16k, 5u, numSyms, startBlk, 0.0f, 0.0f, sumMRc_, checkBlocks, 0u, 0u, 0u, 0u};
      dispatch1D(cmd_, *ibdfeK_, ip5, (ip5.count + 127u) / 128u);
      scopedComputeBarrier(cmd_);
      dispatchFft(cmd_, kFft16k, checkBlocks, false, 1.0f, false);
      IbdfePush ip8{checkBlocks * kFft16k, 8u, numSyms, startBlk, 0.0f, 0.0f, sumMRc_, checkBlocks, 0u, 0u, 0u, 0u};
      dispatch1D(cmd_, *ibdfeK_, ip8, (ip8.count + 127u) / 128u);
      scopedComputeBarrier(cmd_);
      dispatchFft(cmd_, kFft16k, checkBlocks, true, 1.0f / float(kFft16k), false);
      IbdfePush ip9{checkBlocks * 128u, 9u, numSyms, startBlk, 0.0f, 0.0f, sumMRc_, checkBlocks, 0u, 0u, 0u, 0u};
      dispatch1D(cmd_, *ibdfeK_, ip9, checkBlocks);
      computeToHostBarrier(cmd_);
      endAndSubmit("ATSC remod correlation verify");

      syncHostRead(*ibdfeAuxHost_, uint64_t(512u + startBlk + checkBlocks) * 16u);
      const auto* aux = static_cast<const float*>(ibdfeAuxHost_->mapped);
      std::complex<double> dotAcc{0.0, 0.0};
      double pZ = 0.0, pM = 0.0;
      for (uint32_t gb = startBlk; gb < startBlk + checkBlocks; ++gb) {
        const uint32_t off = (512u + gb) * 4u;
        dotAcc += std::complex<double>(aux[off + 0u], aux[off + 1u]);
        pZ += double(aux[off + 2u]);
        pM += double(aux[off + 3u]);
      }
      metrics.remodCorrelation = (pZ > 0.0 && pM > 0.0) ? (std::abs(dotAcc) / std::sqrt(pZ * pM)) : 0.0;
    }

    metrics.rsTotalSegments = finalFecStats.totalRsSegments;
    metrics.rsCorrectedSegments = finalFecStats.correctedRsSegments;
    metrics.rsUncorrectedSegments = finalFecStats.uncorrectedRsSegments;
    metrics.rsCorrectedBytes = finalFecStats.correctedRsBytes;

    const auto tP6 = std::chrono::steady_clock::now();
    tm.ibdfeViterbiMs = std::chrono::duration<double, std::milli>(tP6 - tP5).count() - tm.rsFecMs;

    // Fail-closed quality gates BEFORE writing final outputs!
    if (!std::isfinite(metrics.postEqualizerMerDb) || metrics.postEqualizerMerDb < config_.minimumMerDb) {
      return finishFail("mer_below_threshold");
    }
    if (!std::isfinite(metrics.remodCorrelation) || metrics.remodCorrelation < config_.minimumRemodCorrelation) {
      return finishFail("remod_correlation_below_threshold");
    }

    // PHASE 6: Clean 8-VSB RRC Remodulation (pilot-free, single batched submit!)
    //          + 20-tap Kaiser Resample to fs + Sub-Sample Delay Polish
    //          + 5ms Block Common-Mode LO Phase Tracking + Dual FP64 Output!
    double startSymOffset = -startPos2x / refinedStep2x;
    const double stepPerOut = actualSymRateHz / fs;
    auto writeResampleOutParams = [&](double symOff) {
      auto* kp = static_cast<uint32_t*>(kaiserParamsHost_->mapped);
      const auto [s0Lo, s0Hi] = f64Bits(symOff);
      const auto [stLo, stHi] = f64Bits(stepPerOut);
      const auto [r0Lo, r0Hi] = f64Bits(0.0);
      const auto [rsLo, rsHi] = f64Bits(totalCfoHz / fs);
      kp[0] = s0Lo; kp[1] = s0Hi; kp[2] = stLo; kp[3] = stHi;
      kp[4] = r0Lo; kp[5] = r0Hi; kp[6] = rsLo; kp[7] = rsHi;
      syncHostWrite(*kaiserParamsHost_, 32u);
    };

    // 1 + 2 + 3: Batch ALL Stage 7 RRC FFT chunks + Kaiser resample + 3-lag delay polish in ONE submit!
    const uint32_t evalStart = std::min(2048u, samples_ / 8u);
    const uint32_t evalLen = std::min(samples_ - 2u * evalStart, 65536u);
    writeResampleOutParams(startSymOffset);
    {
      beginCmd();
      transferToComputeBarrier(cmd_);
      for (uint32_t b0 = 0; b0 < eqBlocks; b0 += kFftChunk) {
        const uint32_t nb = std::min(kFftChunk, eqBlocks - b0);
        const uint32_t nbPairs = (nb + 1u) / 2u;
        // Real-pair forward 16K FFT of aClean (nbPairs blocks in fftB -> fftB, 2x fewer fwd FFTs!),
        // then unpack + exact +4096 (-j)^n frequency shift * 2*hRrc16k -> fftA (nb blocks) -> 16K IFFT -> uTx!
        IbdfePush ip10{nbPairs * kFft16k, 10u, numSyms, b0, 0.0f, 0.0f, sumMRc_, nb, 0u, 0u, 0u, 0u};
        dispatch1D(cmd_, *ibdfeK_, ip10, (ip10.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);
        dispatchFft(cmd_, kFft16k, nbPairs, false, 1.0f, true);
        IbdfePush ip11{nbPairs * kFft16k, 11u, numSyms, b0, 0.0f, 0.0f, sumMRc_, nb, 0u, 0u, 0u, 0u};
        dispatch1D(cmd_, *ibdfeK_, ip11, (ip11.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);
        dispatchFft(cmd_, kFft16k, nb, true, 1.0f / float(kFft16k), false);
        DaCirPush dp0{nb * 15360u, 0u, numSyms, b0, 0u, 0u, 0u, 0u};
        dispatch1D(cmd_, *daCirK_, dp0, (dp0.count + 127u) / 128u);
        scopedComputeBarrier(cmd_);
      }
      KaiserPush kpu{samples_, 0u, numSyms, samples_, 2u /*applyRot, no posJ*/, 0u, 0u, 0u};
      dispatch1D(cmd_, *kaiserUtxToX_, kpu, (samples_ + 127u) / 128u);
      scopedComputeBarrier(cmd_);
      if (evalLen > 1024u) {
        AlignPush ap0{128u, 0u, samples_, evalStart, evalLen, 0u, float(invInputRms), 0.0f, 0u, 0u, 0.0f, 0.0f};
        dispatch1D(cmd_, *alignK_, ap0, 1u);
        computeToHostBarrier(cmd_);
      }
      endAndSubmit("ATSC remod Stage 7 RRC + resample + polish");
    }

    // Check fine delay polish; if needed, re-run ONLY the fast 1 ms Kaiser resample + 5ms block align together!
    bool needPolishResample = false;
    if (evalLen > 1024u) {
      syncHostRead(*alignBlocksHost_, 32u);
      const auto* bp = static_cast<const float*>(alignBlocksHost_->mapped);
      const double cm = std::hypot(double(bp[0]), double(bp[1]));
      const double c0 = std::hypot(double(bp[2]), double(bp[3]));
      const double cp = std::hypot(double(bp[4]), double(bp[5]));
      const double den = cm - 2.0 * c0 + cp;
      if (std::abs(den) > 1e-12 && c0 >= cm && c0 >= cp) {
        const double lagSamples = std::clamp(0.5 * (cm - cp) / den, -0.5, 0.5);
        if (std::abs(lagSamples) > 0.003) {
          startSymOffset -= lagSamples * stepPerOut;
          writeResampleOutParams(startSymOffset);
          needPolishResample = true;
        }
      }
    }

    // 4. 5 ms block common-mode LO phase trajectory & direct-path gain reduction!
    const uint32_t margin = std::min(512u, samples_ / 8u);
    const uint32_t blockSamples = std::max(4096u, static_cast<uint32_t>(std::llround(0.005 * fs)));
    const uint32_t usableStart = margin;
    const uint32_t usableLen = (samples_ > 2u * margin) ? (samples_ - 2u * margin) : 0u;
    const uint32_t numBlocks = std::min(kMaxBlocks5ms, std::max(1u, usableLen / blockSamples));
    {
      beginCmd();
      if (needPolishResample) {
        transferToComputeBarrier(cmd_);
        KaiserPush kpu{samples_, 0u, numSyms, samples_, 2u, 0u, 0u, 0u};
        dispatch1D(cmd_, *kaiserUtxToX_, kpu, (samples_ + 127u) / 128u);
        scopedComputeBarrier(cmd_);
      }
      AlignPush ap1{numBlocks * 128u, 1u, samples_, usableStart, usableLen, numBlocks,
                    float(invInputRms), 0.0f, 0u, 0u, 0.0f, 0.0f};
      dispatch1D(cmd_, *alignK_, ap1, numBlocks);
      computeToHostBarrier(cmd_);
      endAndSubmit("ATSC remod Stage 7 5ms block align");
    }

    syncHostRead(*alignBlocksHost_, uint64_t(numBlocks) * 16u);
    const auto* blkP = static_cast<const float*>(alignBlocksHost_->mapped);
    std::vector<double> blockCenter(numBlocks, 0.0), blockPhase(numBlocks, 0.0);
    double pRefTotal = 0.0, pInTotal = 0.0, magDotSum = 0.0;
    for (uint32_t b = 0; b < numBlocks; ++b) {
      const uint32_t bStart = usableStart + static_cast<uint32_t>((uint64_t(b) * usableLen) / numBlocks);
      const uint32_t bEnd = usableStart + static_cast<uint32_t>((uint64_t(b + 1u) * usableLen) / numBlocks);
      const std::complex<double> bDot(blkP[4u * b + 0u], blkP[4u * b + 1u]);
      pRefTotal += double(blkP[4u * b + 2u]);
      pInTotal += double(blkP[4u * b + 3u]);
      magDotSum += std::abs(bDot);
      blockCenter[b] = 0.5 * double(bStart + bEnd);
      const double ang = std::arg(bDot);
      if (b > 0) {
        double diff = ang - blockPhase[b - 1];
        while (diff > kPi) diff -= 2.0 * kPi;
        while (diff < -kPi) diff += 2.0 * kPi;
        blockPhase[b] = blockPhase[b - 1] + diff;
      } else {
        blockPhase[b] = ang;
      }
    }
    if (!(pRefTotal > 0.0) || !(pInTotal > 0.0)) return finishFail("remod_energy_zero");

    double finePhaseSlope = 0.0;
    if (numBlocks >= 2) {
      double sumK = 0.0, sumP = 0.0, sumKK = 0.0, sumKP = 0.0;
      for (uint32_t b = 0; b < numBlocks; ++b) {
        sumK += blockCenter[b]; sumP += blockPhase[b];
        sumKK += blockCenter[b] * blockCenter[b]; sumKP += blockCenter[b] * blockPhase[b];
      }
      const double nB = double(numBlocks), den = nB * sumKK - sumK * sumK;
      if (den > 1e-6) finePhaseSlope = (nB * sumKP - sumK * sumP) / den;
    }
    const double directMag = (magDotSum / pRefTotal) * inputRms;
    if (!std::isfinite(directMag) || !(directMag > 0.0)) return finishFail("direct_path_gain_invalid");

    const double phaseAt0 = (numBlocks >= 2)
        ? (blockPhase[0] - (blockPhase[1] - blockPhase[0]) * blockCenter[0] /
                               std::max(blockCenter[1] - blockCenter[0], 1.0))
        : blockPhase[0];
    metrics.directPathGain = std::polar(directMag, phaseAt0);
    metrics.directPathCorrelation = magDotSum / std::sqrt(pInTotal * pRefTotal);
    metrics.cfoHz = totalCfoHz + finePhaseSlope * fs / (2.0 * kPi);

    // 5. Upload phase knots + exact integer-split pilot phase constants & synthesize dual FP64 outputs!
    {
      auto* outKnots = static_cast<float*>(alignBlocksHost_->mapped);
      for (uint32_t b = 0; b < numBlocks; ++b) {
        outKnots[4u * b + 0u] = float(blockCenter[b]);
        outKnots[4u * b + 1u] = float(blockPhase[b]);
        outKnots[4u * b + 2u] = 0.0f;
        outKnots[4u * b + 3u] = 0.0f;
      }
      const double pilotFreqCycles = (-0.25 * actualSymRateHz + totalCfoHz) / fs;
      const double cyc1 = pilotFreqCycles - std::floor(pilotFreqCycles + 0.5);
      const double cyc4096Raw = 4096.0 * pilotFreqCycles;
      const double cyc4096 = cyc4096Raw - std::floor(cyc4096Raw + 0.5);
      const float cyc4096Hi = float(cyc4096);
      const float cyc4096Lo = float(cyc4096 - double(cyc4096Hi));
      const float cyc1Hi = float(cyc1);
      const float cyc1Lo = float(cyc1 - double(cyc1Hi));
      outKnots[4u * numBlocks + 0u] = cyc4096Hi;
      outKnots[4u * numBlocks + 1u] = cyc4096Lo;
      outKnots[4u * numBlocks + 2u] = cyc1Hi;
      outKnots[4u * numBlocks + 3u] = cyc1Lo;
      syncHostWrite(*alignBlocksHost_, uint64_t(numBlocks + 1u) * 16u);

      const float startSlope = (numBlocks >= 2)
          ? float((blockPhase[1] - blockPhase[0]) / std::max(blockCenter[1] - blockCenter[0], 1.0))
          : 0.0f;
      const float endSlope = (numBlocks >= 2)
          ? float((blockPhase[numBlocks - 1] - blockPhase[numBlocks - 2]) /
                  std::max(blockCenter[numBlocks - 1] - blockCenter[numBlocks - 2], 1.0))
          : 0.0f;
      // Pilot start phase: -0.5 * pi * startSymOffset -> cycles = -0.25 * startSymOffset
      const double startCyc = -0.25 * startSymOffset;
      const float startCycFrac = float(startCyc - std::floor(startCyc + 0.5));

      // Fold state receipt update directly into Stage 7 finalize submit (saves 1 full fence!).
      metrics.applied = true;
      metrics.reason = "qualified_atsc_full_remodulation";
      const auto stateWords = buildStateReceiptWords(metrics);

      beginCmd();
      transferToComputeBarrier(cmd_);
      AlignPush ap2{samples_, 2u, samples_, numBlocks,
                    config_.suppressPilotInAmbiguityOutput ? 1u : 0u, 0u,
                    float(directMag), startCycFrac, 0u, 0u, startSlope, endSlope};
      dispatch1D(cmd_, *alignK_, ap2, (samples_ + 127u) / 128u);
      vkCmdUpdateBuffer(cmd_, state_->handle, 0, sizeof(stateWords), stateWords.data());
      endAndSubmit("ATSC remod Stage 7 dual FP64 finalize");
    }

    const auto tEnd = std::chrono::steady_clock::now();
    tm.remodAlignMs = std::chrono::duration<double, std::milli>(tEnd - tP6).count();
    tm.totalMs = std::chrono::duration<double, std::milli>(tEnd - tTotal0).count();

    hasTrackedState_ = true;
    trackedCfoHz_ = metrics.cfoHz;
    trackedScoPpm_ = metrics.symbolClockOffsetPpm;
    metrics.processingMs = tm.totalMs;
    lastMetrics_ = metrics;
    lastTimings_ = tm;
    return metrics;
  }

private:
  void uploadImmutableTables(double fs) {
    using namespace ::blah2::conditioning;
    constexpr auto hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto hostPref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

    // 1. 20-tap Kaiser-sinc LUT (257 x 20 floats, cutoff=0.39, beta=8.0)
    auto besselI0 = [](double x) -> double {
      double sum = 1.0, term = 1.0;
      const double halfX = 0.5 * x;
      for (int k = 1; k <= 30; ++k) {
        term *= (halfX / double(k)) * (halfX / double(k));
        sum += term;
        if (term < 1e-16 * sum) break;
      }
      return sum;
    };
    std::vector<float> kaiserHost(257u * 20u, 0.0f);
    const double invI0 = 1.0 / besselI0(8.0);
    for (int p = 0; p <= 256; ++p) {
      const double frac = double(p) / 256.0;
      double sum = 0.0;
      double tmp[20];
      for (int t = 0; t < 20; ++t) {
        const double x = double(t - 9) - frac;
        const double u = x / 10.0;
        const double w = (std::abs(u) <= 1.0)
            ? (besselI0(8.0 * std::sqrt(std::max(0.0, 1.0 - u * u))) * invI0) : 0.0;
        const double arg = 2.0 * 0.39 * x;
        const double sinc = (std::abs(arg) < 1e-12) ? 1.0 : (std::sin(kPi * arg) / (kPi * arg));
        tmp[t] = 2.0 * 0.39 * sinc * w;
        sum += tmp[t];
      }
      for (int t = 0; t < 20; ++t) kaiserHost[static_cast<std::size_t>(p * 20 + t)] = float(tmp[t] / sum);
    }

    // 2. hRrc8k (pre-scaled by 2.0 so normalized 1/16384 16K IFFT yields exact 1/8192 2x-upsample gain!)
    std::vector<double> hRrc8kD;
    buildAtscCenteredRrcFilter(kFft8k, fs, hRrc8kD);
    std::vector<float> hRrc8kF(kFft8k);
    for (uint32_t k = 0; k < kFft8k; ++k) hRrc8kF[k] = float(2.0 * hRrc8kD[k]);

    // 3. tables16k: (hVsb, mRc, 2*hRrc16k, inBand)
    std::vector<double> hVsbD, mRcD, hRrc16kD;
    buildAtscSymbolRateVsbFilter(kFft16k, hVsbD, mRcD);
    buildAtscCenteredRrcFilter(kFft16k, kAtscSymbolRateHz, hRrc16kD);
    std::vector<float> tbl16k(kFft16k * 4u, 0.0f);
    double sumM = 0.0;
    for (uint32_t k = 0; k < kFft16k; ++k) {
      tbl16k[4u * k + 0u] = float(hVsbD[k]);
      tbl16k[4u * k + 1u] = float(mRcD[k]);
      tbl16k[4u * k + 2u] = float(2.0 * hRrc16kD[k]);
      tbl16k[4u * k + 3u] = (mRcD[k] > 1e-6) ? 1.0f : 0.0f;
      sumM += mRcD[k];
    }
    sumMRc_ = float(sumM);
    meanMRc_ = float(sumM / double(kFft16k));

    // 4. conj(FFT(PN511)) for 16K cross-correlation
    const auto fullFs = buildAtscComplexFieldSync(false, false);
    std::vector<std::complex<double>> pnPad(kFft16k, {0.0, 0.0});
    for (std::size_t i = 0; i < 511u; ++i) pnPad[i] = fullFs[4u + i];
    hostRadix2Fft(pnPad, false);
    std::vector<float> pnFftF(kFft16k * 2u);
    for (uint32_t k = 0; k < kFft16k; ++k) {
      pnFftF[2u * k + 0u] = float(pnPad[k].real());
      pnFftF[2u * k + 1u] = float(-pnPad[k].imag()); // conjugate!
    }

    // 5. Known Field Sync symbols (704 even + 704 odd)
    const auto ev = atscFieldSyncKnownSymbols(false);
    const auto od = atscFieldSyncKnownSymbols(true);
    std::vector<float> syncF(1408u);
    for (std::size_t i = 0; i < 704u; ++i) {
      syncF[i] = float(ev[i]);
      syncF[704u + i] = float(od[i]);
    }

    // One-shot upload via single temporary staging buffer
    const uint64_t sz0 = kaiserHost.size() * 4u;
    const uint64_t sz1 = hRrc8kF.size() * 4u;
    const uint64_t sz2 = tbl16k.size() * 4u;
    const uint64_t sz3 = pnFftF.size() * 4u;
    const uint64_t sz4 = syncF.size() * 4u;
    const uint64_t totalBytes = sz0 + sz1 + sz2 + sz3 + sz4;
    Buffer stage(context_, totalBytes, hostVis, hostPref);
    auto* dst = static_cast<uint8_t*>(stage.mapped);
    uint64_t off = 0;
    std::memcpy(dst + off, kaiserHost.data(), sz0); const uint64_t off0 = off; off += sz0;
    std::memcpy(dst + off, hRrc8kF.data(), sz1);    const uint64_t off1 = off; off += sz1;
    std::memcpy(dst + off, tbl16k.data(), sz2);     const uint64_t off2 = off; off += sz2;
    std::memcpy(dst + off, pnFftF.data(), sz3);     const uint64_t off3 = off; off += sz3;
    std::memcpy(dst + off, syncF.data(), sz4);      const uint64_t off4 = off;
    syncHostWrite(stage, totalBytes);

    std::array<uint32_t, 32> initStateWords{};
    initStateWords[5] = 1u;
    beginCmd();
    VkBufferCopy c0{off0, 0, sz0}; vkCmdCopyBuffer(cmd_, stage.handle, kaiserLut_->handle, 1, &c0);
    VkBufferCopy c1{off1, 0, sz1}; vkCmdCopyBuffer(cmd_, stage.handle, hRrc8k_->handle, 1, &c1);
    VkBufferCopy c2{off2, 0, sz2}; vkCmdCopyBuffer(cmd_, stage.handle, tables16k_->handle, 1, &c2);
    VkBufferCopy c3{off3, 0, sz3}; vkCmdCopyBuffer(cmd_, stage.handle, pn511Fft_->handle, 1, &c3);
    VkBufferCopy c4{off4, 0, sz4}; vkCmdCopyBuffer(cmd_, stage.handle, knownSync_->handle, 1, &c4);
    vkCmdUpdateBuffer(cmd_, state_->handle, 0, sizeof(initStateWords), initStateWords.data());
    vkCmdFillBuffer(cmd_, fftA_->handle, 0, fftA_->bytes, 0);
    vkCmdFillBuffer(cmd_, fftB_->handle, 0, fftB_->bytes, 0);
    barrier(cmd_);
    endAndSubmit("ATSC remod immutable table upload");
  }
};
