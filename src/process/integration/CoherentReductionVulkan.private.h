#pragma once
// Included inside the portable module's private namespace, after its existing
// Context/Buffer/Kernel definitions. No second device or allocation policy.
#include "MatchedFamilyCfarVulkan.private.h"
#include "MatchedPeakRankVulkan.private.h"
#include "MatchedDescriptorVulkan.private.h"
class VulkanCoherentReduction final : public integration::CoherentReduction::Backend, public integration::CoherentReduction::DirectBackend,
    public integration::matched_cfar::Backend, public integration::matched_cfar::PeakBackend {
public:
  // Private qualification controls, not receiver or user configuration.
  enum class InputTransport { automatic, mapped, staged };
  struct ProjectionTransportEvidence {
    uint32_t stagedMask = 0;
    std::array<uint32_t, 3> hostHeaps{}, shaderHeaps{};
    std::array<VkMemoryPropertyFlags, 3> hostFlags{}, shaderFlags{};
    std::array<uint64_t, 3> roleAllocations{};
    uint64_t reductionBytes = 0, aggregateLimit = 0, deviceLimit = 0, localHeapLimit = 0;
    uint64_t allocatedBytes = 0, sourceCopies = 0, metadataCopies = 0, outputCopies = 0;
  };
private:
  using Reduction = integration::CoherentReduction;
  Context context_;
  std::unique_ptr<Buffer> metadata_, samples_, output_;
  std::unique_ptr<Buffer> deviceMetadata_, deviceSamples_;
  std::array<std::unique_ptr<Kernel>, 6> kernels_;
  std::unique_ptr<Kernel> parallelKernel_, directFirKernel_;
  std::unique_ptr<MatchedFamilyCfarVulkan> matched_;
  std::unique_ptr<MatchedPeakRankVulkan> rank_;
  std::unique_ptr<Buffer> projectionMetadata_, projectionSamples_, projectionOutput_;
  std::array<std::unique_ptr<Buffer>, 3> projectionLocal_;
  ProjectionTransportEvidence lastProjectionTransport_;
  const bool stageProjection_;
  uint64_t projectionAggregateLimit_ = 0, projectionDeviceLimit_ = 0;
  bool projectionDescriptorsDirty_ = false;
  uint64_t completedProjections_ = 0;
  uint32_t localSourceSlots_ = 0, declinedLocalRoles_ = 0;
  std::unique_ptr<Kernel> projectionKernel_;
  // Synchronous worker-owned source suffix. No pointer or acknowledgement
  // survives a buffer generation change; every dispatch completes its fence.
  static constexpr uint32_t projectionRetainedSlots = Reduction::maximumProjectionRetainedSources;
  std::array<Reduction::ProjectionSourceSlice, projectionRetainedSlots> projectionSources_{};
  uint64_t projectionTransientBytes_ = 0, projectionSlotSamples_ = 0;
  bool projectionCacheUnavailable_ = false;
  uint64_t allocationRequirement(uint64_t bytes) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
      VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    check(vkCreateBuffer(context_.device, &info, nullptr, &buffer), "projection cache size query");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(context_.device, buffer, &requirements);
    vkDestroyBuffer(context_.device, buffer, nullptr);
    return requirements.size;
  }
  uint64_t reductionAllocationBytes() const noexcept {
    uint64_t n = 0;
    for (const auto* b : {metadata_.get(), samples_.get(), output_.get(),
                          deviceMetadata_.get(), deviceSamples_.get()})
      if (b) n += b->allocationBytes;
    for (const auto& b : directBuffers_) if (b) n += b->allocationBytes;
    return n;
  }
  void releaseReductionStorage() noexcept {
    deviceMetadata_.reset(); deviceSamples_.reset();
    metadata_.reset(); samples_.reset(); output_.reset();
    directBuffers_ = {}; directBound_ = true;
  }
  uint64_t projectionMappedBytes() const noexcept {
    uint64_t n = 0;
    for (const auto* b : {projectionMetadata_.get(), projectionSamples_.get(), projectionOutput_.get()})
      if (b) n += b->allocationBytes;
    return n;
  }
  uint64_t projectionAllocationBytes() const noexcept {
    uint64_t n = projectionMappedBytes();
    for (const auto& b : projectionLocal_) if (b) n += b->allocationBytes;
    return n;
  }
  void forgetProjectionSources() noexcept { projectionSources_ = {}; localSourceSlots_ = 0; }
  void releaseProjectionMirrors() noexcept {
    for (auto& local : projectionLocal_) {
      if (local) { local.reset(); projectionDescriptorsDirty_ = true; }
    }
    localSourceSlots_ = declinedLocalRoles_ = 0;
  }
  void bindProjectionTransport() {
    const std::array<Buffer*, 3> host{projectionMetadata_.get(), projectionSamples_.get(), projectionOutput_.get()};
    std::array<Buffer*, 3> shader = host;
    if (stageProjection_) {
      // Admit roles independently, in source/metadata/output priority. The
      // alignments are from actual allocations of identical VkBufferCreateInfo.
      // Canonical host allocations stay within the request envelope. Only
      // discrete local mirrors can use one additional admitted projection
      // footprint; the allocator also enforces supervisor, per-device and
      // per-heap allowances against every actual Vulkan allocation.
      const bool discrete = context_.candidate.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
      const uint64_t limit = std::min(projectionAggregateLimit_, Reduction::maximumBytes +
        (discrete ? projectionMappedBytes() : 0));
      uint64_t used = reductionAllocationBytes() + projectionAllocationBytes();
      for (unsigned role : {1u, 0u, 2u}) {
        auto& local = projectionLocal_[role];
        if (!local && !(declinedLocalRoles_ & (1u << role)) &&
            !(host[role]->properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            used <= limit && host[role]->allocationBytes <= limit - used) {
          try {
            local = std::make_unique<Buffer>(context_, host[role]->bytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (local->heap == host[role]->heap || local->allocationBytes > limit - used)
              local.reset();
          } catch (const std::exception&) { local.reset(); }
          if (local) { used += local->allocationBytes; projectionDescriptorsDirty_ = true; }
          else declinedLocalRoles_ |= 1u << role;
        }
        if (local) shader[role] = local.get();
      }
    }
    if (projectionDescriptorsDirty_) {
      projectionKernel_->bindBuffers({shader[0], shader[1], shader[2]});
      projectionDescriptorsDirty_ = false;
    }
  }
  static bool requestProjectionStaging(const Candidate& candidate, InputTransport mode) {
    if (mode != InputTransport::automatic) return mode == InputTransport::staged;
    // A recorded qualification can opt in a named physical device. A vendor
    // alone says nothing about mapped bandwidth, driver policy, or copy cost.
    const char* name = std::getenv("BLAH2_GPU_COHERENT_PROJECTION_STAGED_DEVICE");
    return name && candidate.info.name == name;
  }
  void releaseProjectionStorage() {
    // Called only between synchronous dispatches; old descriptors are rebound
    // by the next projection allocation before they can be submitted again.
    releaseProjectionMirrors(); forgetProjectionSources(); projectionSlotSamples_ = projectionTransientBytes_ = 0;
    projectionMetadata_.reset(); projectionSamples_.reset(); projectionOutput_.reset();
  }
  bool projectionUsable_ = false;
  std::array<std::unique_ptr<Buffer>, 4> directBuffers_;
  Reduction::DirectFirStatistics directStatistics_;
  bool directBound_ = false;
  bool usable_ = true;
  const bool mixedPrecision_;
  const InputTransport inputTransport_;
  const bool indexedGuides_;
  bool stagingUnavailable_ = false;
  uint64_t parallelPathBanks_ = 0;
  uint64_t stagedInputBanks_ = 0, stagingFallbacks_ = 0;
  Reduction::Statistics statistics_;
  struct DeviceCell {
    std::complex<double> amplitude; double coherence;
    uint32_t path, trialAndRepair;
  };
  static_assert(sizeof(DeviceCell) == integration::coherent_gpu::shaderCellWords * 4 &&
    offsetof(DeviceCell, coherence) == 16 && offsetof(DeviceCell, path) == 24 &&
    offsetof(DeviceCell, trialAndRepair) == 28, "Compact coherent device result layout differs");
  static size_t kernelIndex(const Reduction::Request& request) {
    return (request.depth == 2 ? 0u : request.depth == 4 ? 2u : 4u) + (request.phaseTrials > 1 ? 1u : 0u);
  }
  static void put(uint32_t* words, size_t at, double value) {
    std::memcpy(words + at, &value, sizeof(value));
  }
  static bool unitRotation(std::complex<double> value) {
    // The FP32 error envelope assumes unit rotations. The request contract
    // also admits arbitrary finite coefficients; those retain full FP64.
    return std::abs(std::norm(value) - 1.0) <= 8 * std::numeric_limits<double>::epsilon();
  }
  bool wantsStaging() const noexcept {
    // Device-local staging is qualified explicitly below, but is not a safe
    // automatic win: on cached discrete mappings its copy cost can exceed the
    // saved reads. Production keeps the exact mapped path until a backend has
    // a measured transport selector.
    return !stagingUnavailable_ && inputTransport_ == InputTransport::staged;
  }
  static uint32_t canonicalTransformDirection(const Reduction::Request& request) {
    if (request.phaseTrials != 2 * request.depth) return 0;
    // Recognize the canonical owner's exact coefficients once per request,
    // never per cell/path. A changed coefficient, even by one ULP, retains
    // direct FP64 evaluation. Signed zero does not change the transform.
    static const auto banks = [] {
      std::array<decltype(Reduction::Request::residualPhase), 3> result{};
      for (uint32_t bank = 0; bank < result.size(); ++bank) {
        const uint32_t depth = 2u << bank;
        for (uint32_t trial = 0; trial < 2 * depth; ++trial) {
          const int index = !trial ? 0 : trial <= depth ? int(trial) - int(depth) - 1 : int(trial) - int(depth);
          for (uint32_t age = 0; age < depth; ++age)
            result[bank][trial][age] = std::polar(1., 2 * std::acos(-1.) * double(index) * age / double(2 * depth));
        }
      }
      return result;
    }();
    const auto& expected = banks[request.depth == 2 ? 0 : request.depth == 4 ? 1 : 2];
    bool positive = true, negative = true;
    for (uint32_t trial = 0; trial < request.phaseTrials; ++trial)
      for (uint32_t age = 0; age < request.depth; ++age) {
        positive &= request.residualPhase[trial][age] == expected[trial][age];
        negative &= request.residualPhase[trial][age] == std::conj(expected[trial][age]);
      }
    return positive ? 1u : negative ? 2u : 0u;
  }
public:
  // The final arguments supply serial/unpruned references to physical
  // qualification tests; production constructs the default precise backend.
  VulkanCoherentReduction(std::shared_ptr<Instance> owner, Candidate candidate, bool mixedPrecision = false,
      bool pruneCoherence = true, bool parallelPaths = false, InputTransport inputTransport = InputTransport::automatic,
      bool indexedGuides = true, InputTransport projectionTransport = InputTransport::automatic)
    : context_(std::move(owner), candidate, true,
        requestProjectionStaging(candidate, projectionTransport) &&
        candidate.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 0 : Reduction::maximumBytes),
      stageProjection_(requestProjectionStaging(context_.candidate, projectionTransport)),
      mixedPrecision_(mixedPrecision), inputTransport_(inputTransport),
      indexedGuides_(indexedGuides) {
    {
      std::lock_guard<std::mutex> lock(allocationsMutex);
      const auto& budget = deviceAllocations.at(context_.device).budget;
      projectionAggregateLimit_ = budget.limit(); projectionDeviceLimit_ = budget.deviceLimit();
    }
    // Specialize the same canonical kernel during capability startup, before
    // the worker advertises readiness. Descriptor storage needs no radar
    // geometry or synthetic execution; real request sizes are still admitted
    // and allocated below. The startup deadline and initialization receipt
    // account for compilation instead of charging the first 2-CPI window.
    constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto preferred = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    metadata_ = std::make_unique<Buffer>(context_, 16, host, preferred);
    samples_ = std::make_unique<Buffer>(context_, 16, host, preferred);
    output_ = std::make_unique<Buffer>(context_, 16, host, preferred);
    // Fixed depth/trial bounds let the driver remove unused FFT branches and
    // unroll private-array indexing. No receiver/geometry selects arithmetic.
    const std::array<VkSpecializationMapEntry, 5> entries{{{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}, {4, 16, 4}}};
    for (uint32_t bank = 0; bank < 3; ++bank) for (uint32_t refine = 0; refine < 2; ++refine) {
      const uint32_t depth = 2u << bank;
      const std::array<uint32_t, 5> values{depth, refine ? 2 * depth : 1u, mixedPrecision_ ? 1u : 0u,
        pruneCoherence ? 1u : 0u, 1u};
      const VkSpecializationInfo specialization{uint32_t(entries.size()), entries.data(), sizeof(values), values.data()};
      kernels_[2 * bank + refine] = std::make_unique<Kernel>(context_, integration::coherent_gpu::reductionShader,
        std::vector<Buffer*>{metadata_.get(), samples_.get(), output_.get()},
        sizeof(integration::coherent_gpu::ReductionPush), &specialization);
    }
    if (context_.projectionFloat64 && context_.candidate.properties.limits.maxPerStageDescriptorStorageBuffers >= 4) {
      try {
        directFirKernel_ = std::make_unique<Kernel>(context_, integration::coherent_gpu::directFirShader,
          std::vector<Buffer*>{metadata_.get(), samples_.get(), samples_.get(), output_.get()}, 2 * sizeof(uint32_t));
      } catch (const std::exception&) {
        // Unsupported compiler/driver execution modes decline only this producer.
      }
    }
    try { matched_ = std::make_unique<MatchedFamilyCfarVulkan>(context_, context_.projectionFloat64); }
    catch (const std::exception& error) { startupTrace(error.what()); }
    try { rank_ = std::make_unique<MatchedPeakRankVulkan>(context_, context_.projectionFloat64); }
    catch (const std::exception& error) { startupTrace(error.what()); }
    if (parallelPaths && !mixedPrecision_ && context_.candidate.properties.limits.maxComputeSharedMemorySize >=
        integration::coherent_gpu::parallelPathSharedBytes) {
      const std::array<uint32_t, 5> values{8u, 16u, 0u, pruneCoherence ? 1u : 0u,
        integration::coherent_gpu::parallelPathLanes};
      const VkSpecializationInfo specialization{uint32_t(entries.size()), entries.data(), sizeof(values), values.data()};
      parallelKernel_ = std::make_unique<Kernel>(context_, integration::coherent_gpu::reductionShader,
        std::vector<Buffer*>{metadata_.get(), samples_.get(), output_.get()},
        sizeof(integration::coherent_gpu::ReductionPush), &specialization);
    }
    if (context_.normalProjectionFloat64 && context_.candidate.properties.limits.maxComputeWorkGroupInvocations >= 128 &&
        context_.candidate.properties.limits.maxComputeWorkGroupSize[0] >= 128 &&
        context_.candidate.properties.limits.maxPerStageDescriptorStorageBuffers >= 3) {
      try {
        projectionMetadata_ = std::make_unique<Buffer>(context_, 16, host, preferred);
        projectionSamples_ = std::make_unique<Buffer>(context_, 16, host, preferred);
        projectionOutput_ = std::make_unique<Buffer>(context_, 16, host, preferred);
        const auto shader = integration::coherent_gpu::projectionKernelSource(context_.projectionFloat64);
        projectionKernel_ = std::make_unique<Kernel>(context_, shader.c_str(),
          std::vector<Buffer*>{projectionMetadata_.get(), projectionSamples_.get(), projectionOutput_.get()},
          sizeof(integration::coherent_gpu::ProjectionPush));
        projectionUsable_ = true;
      } catch (const std::exception& error) {
        startupTrace(error.what()); projectionKernel_.reset(); projectionMetadata_.reset();
        projectionSamples_.reset(); projectionOutput_.reset();
      }
    }
  }
  bool exactFloat64Available() const noexcept override { return usable_; }
  bool spatialProjectionAvailable() const noexcept override {
    return usable_ && projectionUsable_ && bool(projectionKernel_);
  }
  ProjectionTransportEvidence projectionTransportEvidence() const noexcept { return lastProjectionTransport_; }
  Reduction::ProjectionResult projectSpatial(const Reduction::ProjectionRequest& request) override {
    using namespace integration::coherent_gpu;
    Reduction::ProjectionResult result;
    lastProjectionTransport_ = {};
    if (!spatialProjectionAvailable()) return result;
    try { request.validate(); } catch (const std::invalid_argument&) { return result; }
    if (!context_.projectionFloat64) {
      const auto all = (uint32_t{1} << request.sourceSliceCount) - 1;
      if (request.sourcePayloadMask != all) { result.sourceCacheMiss = 1; return result; }
      if (!integration::projection_normal_domain::certified(request)) return result;
    }
    const auto source = request.sourceValues(), weights = request.weightValues();
    const auto profiles = request.profileValues(); const auto points = request.pointValues();
    if (points.empty()) { result.status = Reduction::Status::completed; return result; }
    const uint64_t metadataBytes = (profiles.size() * uint64_t(projectionProfileWords) +
      points.size() * uint64_t(projectionPointWords)) * 4;
    const uint64_t sampleBytes = (source.size() + weights.size()) * uint64_t(16);
    const uint64_t outputBytes = points.size() * uint64_t(sizeof(Reduction::ProjectionCell));
    const auto& limits = context_.candidate.properties.limits;
    if (metadataBytes + sampleBytes + outputBytes > Reduction::maximumBytes ||
        std::max({metadataBytes, sampleBytes, outputBytes}) > limits.maxStorageBufferRange ||
        points.size() > uint64_t(limits.maxComputeWorkGroupCount[0]) * 128 ||
        points.size() > UINT32_MAX || source.size() + weights.size() > UINT32_MAX)
      return result;
    try {
      const auto start = std::chrono::steady_clock::now();
      const uint32_t allSources = (1u << request.sourceSliceCount) - 1u;
      std::vector<uint32_t> profileSlices(profiles.size(), UINT32_MAX);
      // A profile's entire referenced footprint must remain in one immutable
      // slice. Whole-array validity alone cannot justify suffix remapping.
      bool sliceGeometry = context_.projectionFloat64 && request.sourceSliceCount != 0;
      if (sliceGeometry) {
        for (size_t i = 0; i < profiles.size(); ++i)
          for (uint32_t j = 0; j < request.sourceSliceCount; ++j) {
            const auto& slice = request.sourceSlices[j];
            if (profiles[i].source >= slice.sourceOffset &&
                profiles[i].source - slice.sourceOffset < slice.samples) {
              profileSlices[i] = j; break;
            }
          }
        for (const auto& point : points) {
          const auto& profile = profiles[point.profile];
          const uint32_t j = profileSlices[point.profile];
          if (j == UINT32_MAX) { sliceGeometry = false; break; }
          const auto& slice = request.sourceSlices[j];
          const uint64_t last = uint64_t(int64_t(point.column) +
            (profile.taps ? profile.first + int64_t(profile.taps) - 1 : 0));
          const uint64_t offset = profile.source - slice.sourceOffset;
          if (uint64_t(request.channels - 1) * profile.channelStride + last >= slice.samples - offset) {
            sliceGeometry = false; break;
          }
        }
        // Unused invalid profile addresses do not enter the shader. Keep the
        // dense route for them rather than invent a suffix address.
        for (const auto j : profileSlices) if (j == UINT32_MAX) sliceGeometry = false;
      }
      if (!sliceGeometry && request.sourcePayloadMask != allSources) { result.sourceCacheMiss = 1; return result; }
      const uint32_t retainedCount = std::min(request.sourceSliceCount, projectionRetainedSlots);
      uint64_t slotSamples = projectionSlotSamples_;
      if (sliceGeometry)
        for (uint32_t i = 0; i < retainedCount; ++i)
          slotSamples = std::max(slotSamples, request.sourceSlices[i].samples);
      uint64_t transientCapacity = std::max(sampleBytes, projectionTransientBytes_);
      uint64_t metaCapacity = std::max(metadataBytes, projectionMetadata_ ? projectionMetadata_->bytes : 0);
      uint64_t outputCapacity = std::max(outputBytes, projectionOutput_ ? projectionOutput_->bytes : 0);
      uint64_t cacheBytes = slotSamples * projectionRetainedSlots * 16;
      uint64_t otherBytes = reductionAllocationBytes();
      const auto aligned = [&](const std::unique_ptr<Buffer>& old, uint64_t bytes) {
        return old && old->bytes == bytes ? old->allocationBytes : allocationRequirement(bytes);
      };
      const auto admitAligned = [&](uint64_t sourceCapacity) {
        const auto wanted = aligned(projectionMetadata_, metaCapacity) +
          aligned(projectionSamples_, sourceCapacity) + aligned(projectionOutput_, outputCapacity);
        if (wanted > Reduction::maximumBytes) return false;
        // All preceding op1 work is fenced, so its idle high-water allocation
        // can be released before op4 grows. Op1 rebinds on its next request.
        if (stageProjection_ && otherBytes > Reduction::maximumBytes - wanted) {
          releaseReductionStorage(); otherBytes = 0;
        }
        return otherBytes <= Reduction::maximumBytes - wanted;
      };
      // A larger dense tile would relocate the optional suffix. Drop it and
      // report zero resident bytes, while retaining the larger dense prefix.
      // The parent can invalidate acknowledgements before its next sealed tile.
      const bool denseMovesSuffix = !sliceGeometry && projectionSlotSamples_ &&
        transientCapacity != projectionTransientBytes_;
      bool cacheFits = !denseMovesSuffix && !projectionCacheUnavailable_ && (sliceGeometry || projectionSlotSamples_) &&
        (stageProjection_ ? 0 : otherBytes) + metaCapacity + transientCapacity + outputCapacity + cacheBytes <= Reduction::maximumBytes;
      cacheFits = cacheFits && transientCapacity + cacheBytes <= limits.maxStorageBufferRange &&
        (transientCapacity + cacheBytes) / 16 <= UINT32_MAX;
      if (cacheFits) {
        try { cacheFits = admitAligned(transientCapacity + cacheBytes); }
        catch (const std::exception&) { cacheFits = false; projectionCacheUnavailable_ = true; }
      }
      if (!cacheFits) {
        slotSamples = 0; cacheBytes = 0;
        if (request.sourcePayloadMask != allSources) { releaseProjectionStorage(); result.sourceCacheMiss = 1; return result; }
        bool highWaterFits = metaCapacity + transientCapacity + outputCapacity <= Reduction::maximumBytes;
        if (stageProjection_ && highWaterFits) {
          try { highWaterFits = admitAligned(transientCapacity); }
          catch (const std::exception&) { highWaterFits = false; }
        }
        if (!highWaterFits) {
          metaCapacity = metadataBytes; transientCapacity = sampleBytes; outputCapacity = outputBytes;
          if (stageProjection_) {
            try { if (!admitAligned(transientCapacity)) return result; }
            catch (const std::exception&) { return result; }
          }
        }
      }
      const uint64_t sampleCapacity = transientCapacity + cacheBytes;
      if (sampleCapacity > limits.maxStorageBufferRange || sampleCapacity / 16 > UINT32_MAX) return result;
      const bool replaceMetadata = !projectionMetadata_ || projectionMetadata_->bytes != metaCapacity;
      const bool replaceOutput = !projectionOutput_ || projectionOutput_->bytes != outputCapacity;
      const bool replaceSamples = !projectionSamples_ || projectionSamples_->bytes != sampleCapacity ||
        projectionTransientBytes_ != transientCapacity || projectionSlotSamples_ != slotSamples;
      if (replaceMetadata || replaceSamples || replaceOutput) {
        // Metadata/output growth does not change immutable source addresses.
        // Preserve their independently owned sample allocation and sealed slots.
        if (replaceSamples && request.sourcePayloadMask != allSources) {
          releaseProjectionStorage(); result.sourceCacheMiss = 1; return result;
        }
        releaseProjectionMirrors();
        if (replaceMetadata) projectionMetadata_.reset();
        if (replaceOutput) projectionOutput_.reset();
        if (replaceSamples) { forgetProjectionSources(); projectionSamples_.reset(); }
        constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        constexpr auto preferred = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        try {
          if (replaceMetadata) projectionMetadata_ = std::make_unique<Buffer>(context_, metaCapacity, host, preferred);
          if (replaceSamples) projectionSamples_ = std::make_unique<Buffer>(context_, sampleCapacity, host, preferred);
          if (replaceOutput) projectionOutput_ = std::make_unique<Buffer>(context_, outputCapacity, host, preferred);
          projectionTransientBytes_ = transientCapacity; projectionSlotSamples_ = slotSamples;
          projectionDescriptorsDirty_ = true;
        } catch (const std::exception&) {
          releaseProjectionStorage();
          if (!slotSamples) throw;
          projectionCacheUnavailable_ = true;
          return projectSpatial(request);
        }
        if (slotSamples && otherBytes + projectionAllocationBytes() > Reduction::maximumBytes) {
          releaseProjectionStorage(); projectionCacheUnavailable_ = true; return projectSpatial(request);
        }
      }
      bindProjectionTransport();
      const bool useSources = sliceGeometry && projectionSlotSamples_ != 0;
      std::array<VkBufferCopy, 9> sampleCopies{};
      uint32_t sampleCopyCount = 0;
      const auto copySamples = [&](uint64_t offset, uint64_t size) {
        if (projectionLocal_[1] && size) sampleCopies[sampleCopyCount++] = {offset, offset, size};
      };
      std::array<uint32_t, 8> slots{}; slots.fill(UINT32_MAX);
      uint32_t pinnedSlots = 0;
      if (useSources) {
        // Three most recent age slices keep the original tile schedule intact.
        // Unretained slices still execute through their original dense offsets.
        for (uint32_t i = retainedCount; i < request.sourceSliceCount; ++i)
          if (!(request.sourcePayloadMask & (1u << i))) { result.sourceCacheMiss = 1; return result; }
        // A known immutable seal remains binding even when it ages out of
        // the retained subset and this request supplies its bytes in full.
        for (uint32_t i = 0; i < request.sourceSliceCount; ++i) {
          const auto& slice = request.sourceSlices[i];
          for (uint32_t j = 0; j < projectionSources_.size(); ++j) {
            const auto& retained = projectionSources_[j];
            if (!retained.seal || retained.generation != slice.generation || retained.seal != slice.seal) continue;
            if (!retained.sameSource(slice)) {
              forgetProjectionSources(); result.status = Reduction::Status::numericalRejection; return result;
            }
            const auto* cached = static_cast<const uint8_t*>(projectionSamples_->mapped) +
              projectionTransientBytes_ + j * projectionSlotSamples_ * 16;
            if (request.sourcePayloadMask & (1u << i)) {
              result.sourceVerificationBytes += slice.samples * 16;
              if (std::memcmp(cached, source.data() + slice.sourceOffset, slice.samples * 16)) {
                forgetProjectionSources(); result.status = Reduction::Status::numericalRejection; return result;
              }
            }
          }
        }
        // Resolve and pin every hit before selecting eviction victims.
        for (uint32_t i = 0; i < retainedCount; ++i) {
          const auto& slice = request.sourceSlices[i];
          for (uint32_t j = 0; j < projectionSources_.size(); ++j) {
            const auto& retained = projectionSources_[j];
            if (!retained.seal) continue;
            if (retained.generation == slice.generation && retained.seal == slice.seal &&
                !retained.sameSource(slice)) { forgetProjectionSources(); result.status = Reduction::Status::numericalRejection; return result; }
            if (!retained.sameSource(slice)) continue;
            slots[i] = j; pinnedSlots |= 1u << j;
            break;
          }
          if (slots[i] == UINT32_MAX && !(request.sourcePayloadMask & (1u << i))) { result.sourceCacheMiss = 1; return result; }
        }
        for (uint32_t i = 0; i < retainedCount; ++i) {
          const auto& slice = request.sourceSlices[i];
          if (slots[i] != UINT32_MAX) { result.sourceReuseBytes += slice.samples * 16; continue; }
          uint32_t slot = 0; while (pinnedSlots & (1u << slot)) ++slot;
          slots[i] = slot; pinnedSlots |= 1u << slot;
          // Invalidate before overwrite; publish a replacement seal only after
          // the successful fence and validated output below.
          projectionSources_[slot] = {};
          localSourceSlots_ &= ~(1u << slot);
          const uint64_t at = projectionTransientBytes_ + slot * projectionSlotSamples_ * 16;
          std::memcpy(static_cast<uint8_t*>(projectionSamples_->mapped) + at,
            source.data() + slice.sourceOffset, slice.samples * 16);
          projectionSamples_->flush(at, slice.samples * 16);
          result.sourceUploadBytes += slice.samples * 16;
        }
        // An optional mirror can be discarded under op1 pressure while its
        // mapped immutable seal stays valid. Refill only slots bound here.
        for (uint32_t i = 0; i < retainedCount; ++i)
          if (!(localSourceSlots_ & (1u << slots[i])))
            copySamples(projectionTransientBytes_ + slots[i] * projectionSlotSamples_ * 16,
              request.sourceSlices[i].samples * 16);
        for (uint32_t i = retainedCount; i < request.sourceSliceCount; ++i) {
          const auto& slice = request.sourceSlices[i];
          std::memcpy(static_cast<uint8_t*>(projectionSamples_->mapped) + slice.sourceOffset * 16,
            source.data() + slice.sourceOffset, slice.samples * 16);
          projectionSamples_->flush(slice.sourceOffset * 16, slice.samples * 16);
          copySamples(slice.sourceOffset * 16, slice.samples * 16);
          result.sourceUploadBytes += slice.samples * 16;
        }
      } else {
        std::memcpy(projectionSamples_->mapped, source.data(), source.size() * 16);
        projectionSamples_->flush(0, source.size() * 16);
        copySamples(0, source.size() * 16);
        result.sourceUploadBytes = source.size() * 16;
      }
      std::vector<uint32_t> metadata(metadataBytes / 4);
      for (size_t i = 0; i < profiles.size(); ++i) {
        auto* words = metadata.data() + i * projectionProfileWords;
        const auto& profile = profiles[i];
        // Validated request capacity bounds every referenced source below 2^32.
        uint64_t sourceAddress = profile.source;
        if (useSources && slots[profileSlices[i]] != UINT32_MAX) {
          const uint32_t slice = profileSlices[i];
          sourceAddress = projectionTransientBytes_ / 16 + slots[slice] * projectionSlotSamples_ +
            profile.source - request.sourceSlices[slice].sourceOffset;
        }
        words[0] = uint32_t(sourceAddress); words[1] = profile.channelStride;
        words[2] = profile.taps; words[3] = uint32_t(profile.first);
        if (profile.taps) for (uint32_t tap = 0; tap < 16; ++tap) {
          put(words, 8 + 4 * tap, profile.coefficients[tap].real());
          put(words, 10 + 4 * tap, profile.coefficients[tap].imag());
        }
      }
      const uint32_t pointBase = uint32_t(profiles.size() * projectionProfileWords);
      for (size_t i = 0; i < points.size(); ++i) {
        auto* words = metadata.data() + pointBase + i * projectionPointWords;
        const auto& point = points[i];
        words[0] = point.profile; words[1] = point.column; words[2] = point.weightBase;
        put(words, 4, point.phase.real()); put(words, 6, point.phase.imag());
      }
      std::memcpy(projectionMetadata_->mapped, metadata.data(), metadataBytes);
      if (!weights.empty()) std::memcpy(static_cast<uint8_t*>(projectionSamples_->mapped) + source.size() * 16,
        weights.data(), weights.size() * 16);
      projectionMetadata_->flush(0, metadataBytes);
      if (!weights.empty()) projectionSamples_->flush(source.size() * 16, weights.size() * 16);
      copySamples(source.size() * 16, weights.size() * 16);
      statistics_.deviceUploadBytes += metadataBytes + result.sourceUploadBytes + weights.size() * 16;
      statistics_.packingMilliseconds += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
      struct Command {
        Context& context; VkCommandBuffer handle = VK_NULL_HANDLE;
        ~Command() { context.quarantine.retireCommandBuffer(context.device, context.pool, handle); }
      } command{context_};
      VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      allocation.commandPool = context_.pool; allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      allocation.commandBufferCount = 1;
      check(vkAllocateCommandBuffers(context_.device, &allocation, &command.handle), "projection command allocation");
      VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      check(vkBeginCommandBuffer(command.handle, &begin), "projection command begin");
      const auto barrier = [&](VkPipelineStageFlags src, VkAccessFlags writes,
                               VkPipelineStageFlags dst, VkAccessFlags reads) {
        VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        memory.srcAccessMask = writes; memory.dstAccessMask = reads;
        vkCmdPipelineBarrier(command.handle, src, dst, 0, 1, &memory, 0, nullptr, 0, nullptr);
      };
      const bool transferInputs = bool(projectionLocal_[0]) || sampleCopyCount;
      if (transferInputs) {
        barrier(VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_WRITE_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
        if (projectionLocal_[0]) {
          const VkBufferCopy copy{0, 0, metadataBytes};
          vkCmdCopyBuffer(command.handle, projectionMetadata_->handle, projectionLocal_[0]->handle, 1, &copy);
        }
        if (sampleCopyCount)
          vkCmdCopyBuffer(command.handle, projectionSamples_->handle, projectionLocal_[1]->handle,
            sampleCopyCount, sampleCopies.data());
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      } else barrier(VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      const ProjectionPush push{uint32_t(points.size()), request.channels, pointBase, uint32_t(source.size())};
      projectionKernel_->appendWide(command.handle, push, push.count);
      if (projectionLocal_[2]) {
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy copy{0, 0, outputBytes};
        vkCmdCopyBuffer(command.handle, projectionLocal_[2]->handle, projectionOutput_->handle, 1, &copy);
        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
      } else barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
      check(vkEndCommandBuffer(command.handle), "projection command end");
      ensureContextNotTimedOut(context_, "projection submit");
      VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      submit.commandBufferCount = 1; submit.pCommandBuffers = &command.handle;
      const auto submitted = std::chrono::steady_clock::now();
      check(vkQueueSubmit(context_.queue, 1, &submit, context_.fence), "projection submit");
      ++statistics_.submissions;
      // Bounded fence wait: on VK_TIMEOUT, quarantine all in-flight handles and
      // propagate GpuFenceTimeoutError to worker recovery.
      checkFenceWait(context_, context_.fence, waitFenceBounded(context_, context_.fence, "projection fence"), "projection fence");
      ++statistics_.fences;
      statistics_.gpuMilliseconds += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - submitted).count();
      check(vkResetFences(context_.device, 1, &context_.fence), "projection fence reset");
      projectionOutput_->invalidate(0, outputBytes);
      const auto readback = std::chrono::steady_clock::now();
      result.cells.resize(points.size());
      std::memcpy(result.cells.data(), projectionOutput_->mapped, outputBytes);
      for (const auto& cell : result.cells)
        if (cell.reserved || cell.repair > 1 || (!cell.repair &&
            (!std::isfinite(cell.value.real()) || !std::isfinite(cell.value.imag())))) {
          forgetProjectionSources(); result.cells.clear(); result.status = Reduction::Status::numericalRejection; return result;
        }
      statistics_.deviceReadbackBytes += outputBytes;
      statistics_.readbackMilliseconds += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - readback).count();
      if (useSources) {
        for (uint32_t i = 0; i < retainedCount; ++i) {
          projectionSources_[slots[i]] = request.sourceSlices[i];
          if (projectionLocal_[1]) localSourceSlots_ |= 1u << slots[i];
        }
        result.retainedSourceMask = (1u << retainedCount) - 1u;
      }
      result.sourceAccountingAvailable = 1;
      result.sourceResidentBytes = projectionSlotSamples_ * projectionRetainedSlots * 16;
      const std::array<Buffer*, 3> host{projectionMetadata_.get(), projectionSamples_.get(), projectionOutput_.get()};
      for (size_t i = 0; i < host.size(); ++i) {
        const auto* shader = projectionLocal_[i] ? projectionLocal_[i].get() : host[i];
        if (projectionLocal_[i]) lastProjectionTransport_.stagedMask |= 1u << i;
        lastProjectionTransport_.hostHeaps[i] = host[i]->heap;
        lastProjectionTransport_.shaderHeaps[i] = shader->heap;
        lastProjectionTransport_.hostFlags[i] = host[i]->properties;
        lastProjectionTransport_.shaderFlags[i] = shader->properties;
      }
      lastProjectionTransport_.reductionBytes = reductionAllocationBytes();
      lastProjectionTransport_.allocatedBytes = lastProjectionTransport_.reductionBytes + projectionAllocationBytes();
      lastProjectionTransport_.aggregateLimit = projectionAggregateLimit_;
      lastProjectionTransport_.deviceLimit = projectionDeviceLimit_;
      for (size_t i = 0; i < host.size(); ++i) lastProjectionTransport_.roleAllocations[i] = host[i]->allocationBytes;
      if (stageProjection_ && std::getenv("BLAH2_GPU_DIAGNOSTICS")) {
        std::lock_guard<std::mutex> lock(allocationsMutex);
        const auto& budget = deviceAllocations.at(context_.device).budget;
        for (const auto& local : projectionLocal_) if (local) {
          const auto limit = budget.heapLimit(local->heap);
          auto& minimum = lastProjectionTransport_.localHeapLimit;
          minimum = minimum ? std::min(minimum, limit) : limit;
        }
      }
      lastProjectionTransport_.metadataCopies = projectionLocal_[0] ? metadataBytes : 0;
      lastProjectionTransport_.outputCopies = projectionLocal_[2] ? outputBytes : 0;
      for (uint32_t i = 0; i < sampleCopyCount; ++i) lastProjectionTransport_.sourceCopies += sampleCopies[i].size;
      ++completedProjections_;
      if (stageProjection_ && std::getenv("BLAH2_GPU_DIAGNOSTICS")) {
        // One bounded write prevents pipe records from different workers
        // interleaving. Diagnostics never affect a completed transaction.
        try {
          const auto& t = lastProjectionTransport_;
          std::ostringstream record;
          record << "coherent_projection_transport pid=" << ::getpid() << " op=" << completedProjections_
            << " epoch=" << request.epoch << " seq=" << request.sequence << " points=" << points.size()
            << " staged_mask=" << t.stagedMask << " vk_bytes=" << t.allocatedBytes
            << " meta_copy_bytes=" << t.metadataCopies << " sample_copy_bytes=" << t.sourceCopies
            << " out_copy_bytes=" << t.outputCopies << " heaps=" << t.shaderHeaps[0] << "," << t.shaderHeaps[1]
            << "," << t.shaderHeaps[2] << " host_heaps=" << t.hostHeaps[0] << "," << t.hostHeaps[1]
            << "," << t.hostHeaps[2] << " op1=" << t.reductionBytes << " roles=" << t.roleAllocations[0] << ","
            << t.roleAllocations[1] << "," << t.roleAllocations[2] << " lane_limit=" << t.aggregateLimit
            << " device_limit=" << t.deviceLimit << " local_heap_limit=" << t.localHeapLimit << '\n';
          const auto line = record.str();
          if (line.size() <= 512) {
            ssize_t written;
            do { written = ::write(STDERR_FILENO, line.data(), line.size()); } while (written < 0 && errno == EINTR);
          }
        } catch (const std::bad_alloc&) {}
      }
      result.status = Reduction::Status::completed;
    } catch (const blah2_vk_quarantine::GpuFenceTimeoutError&) {
      forgetProjectionSources(); usable_ = false; projectionUsable_ = false; result.cells.clear(); throw;
    } catch (const std::exception&) {
      forgetProjectionSources(); projectionUsable_ = false; result.cells.clear(); result.status = Reduction::Status::unavailable;
    }
    return result;
  }
  Reduction::Statistics statistics() const override { return statistics_; }
  // Private backend qualification diagnostic; no worker/public ABI change.
  uint64_t parallelPathBanks() const noexcept { return parallelPathBanks_; }
  uint64_t stagedInputBanks() const noexcept { return stagedInputBanks_; }
  uint64_t stagingFallbacks() const noexcept { return stagingFallbacks_; }
  bool inputsStaged() const noexcept { return bool(deviceSamples_); }
  uint32_t sampleHeap() const noexcept { return deviceSamples_ ? deviceSamples_->heap : samples_ ? samples_->heap : UINT32_MAX; }
  VkMemoryPropertyFlags sampleProperties() const noexcept { return deviceSamples_ ? deviceSamples_->properties :
    samples_ ? samples_->properties : VkMemoryPropertyFlags{}; }
  static bool stagingFits(uint64_t metadata, uint64_t samples, uint64_t output) noexcept {
    // The immutable request itself remains bounded by maximumBytes. A
    // discrete GPU may retain one additional device-local copy of its two
    // inputs, bounded independently to at most one further request budget.
    // Subtraction avoids overflow for rejected sizes and smaller devices keep
    // the exact mapped fallback when allocation-budget admission refuses it.
    constexpr uint64_t stagedLimit = 2 * Reduction::maximumBytes;
    return output <= stagedLimit && metadata <= (stagedLimit - output) / 2 &&
      samples <= (stagedLimit - output) / 2 - metadata;
  }
  Reduction::Status execute(const Reduction::Request& request, std::vector<Reduction::Cell>& cells) override {
    auto results = executeBatch({&request});
    if (results[0].status == Reduction::Status::completed) {
      if (results[0].borrowedCells.pointer) {
        const auto values = results[0].values();
        if (cells.data() != values.data() || cells.size() != values.size()) cells.assign(values.begin(), values.end());
      } else cells.swap(results[0].cells);
    }
    return results[0].status;
  }
  bool matchedPeakRankAvailable() const noexcept override {return usable_ && bool(rank_);}
  bool rankMatchedPeaks(const integration::matched_cfar::RankRequest& input,integration::matched_cfar::Ranked& out) override {
    out={}; if(!matchedPeakRankAvailable()) return false;
    try {return rank_->run(input,out);}
    catch(const blah2_vk_quarantine::GpuFenceTimeoutError&) {usable_=false; projectionUsable_=false; throw;}
    catch(const std::exception&) {rank_.reset(); return false;}
  }
  bool matchedFamilyAvailable() const noexcept override { return usable_ && bool(matched_); }
  bool evaluateMatchedFamily(const integration::matched_cfar::View& input,
      std::vector<integration::matched_cfar::Phase>& output) override {
    output.clear();
    if (!matchedFamilyAvailable()) return false;
    try {
      if (!matched_->run(input)) return false;
      matched_->read(output);
      if (input.validResults(output.data())) return true;
    } catch (const blah2_vk_quarantine::GpuFenceTimeoutError&) { usable_ = false; projectionUsable_ = false; output.clear(); throw; }
    catch (const std::exception&) { matched_.reset(); }
    output.clear(); return false;
  }
  bool directFirAvailable() const noexcept override { return usable_ && bool(directFirKernel_); }
  Reduction::DirectFirStatistics directFirStatistics() const override { return directStatistics_; }
  std::vector<Reduction::Result> executeDirectBatch(const Reduction::Batch& requests,
      const Reduction::DirectFirInput& direct, Reduction::DirectFirStatistics& receipt) override {
    receipt = {}; return executeBatchImpl(requests, &direct, &receipt);
  }
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    return executeBatchImpl(requests, nullptr, nullptr);
  }
private:
  std::vector<Reduction::Result> executeBatchImpl(const Reduction::Batch& requests,
      const Reduction::DirectFirInput* direct, Reduction::DirectFirStatistics* receipt) {
    using namespace integration::coherent_gpu;
    std::vector<Reduction::Result> results(requests.size());
    if (!usable_) { for (auto& result : results) result.status = Reduction::Status::unavailable; return results; }
    if (direct && !directFirAvailable()) return results;
    try {
      if (direct) Reduction::validateDirectBatch(requests, *direct);
      else Reduction::validateBatch(requests);
    } catch (const std::invalid_argument&) { return results; }
    if (direct) releaseProjectionStorage();
    try {
      const auto started = std::chrono::steady_clock::now();
      struct Span {
        uint64_t metadata, samples, output, beamBase, guideBase, activeBase;
        uint32_t pathBase, count, maximumPaths = 0, direction = 0, pathLanes = 1;
        bool compacted = false;
        std::vector<uint32_t> active, outputIndices;
      };
      std::vector<Span> spans; uint64_t metadataBytes = 0, sampleBytes = 0, outputBytes = 0;
      const auto& limits = context_.candidate.properties.limits;
      const uint64_t directExtent = direct ? direct->samplePrefixes[requests.size() - 1] : 0;
      if (direct && (direct->spans.size() > limits.maxComputeWorkGroupCount[1] ||
          (uint64_t(requests.front()->columns) + 63) / 64 > limits.maxComputeWorkGroupCount[0]))
        return results;
      for (const auto* input : requests) {
      const auto& request = *input;
      const uint32_t pathBase = (shaderHeaderWords + request.rows + 2u) & ~1u;
      const uint64_t beamBase = pathBase + uint64_t(request.pathValues().size()) * shaderPathWords;
      const uint64_t guideBase = beamBase + request.beamValues().size();
      const uint64_t activeBase = guideBase + request.guideValues().size();
      Span span{metadataBytes, sampleBytes, outputBytes, beamBase, guideBase, activeBase,
        pathBase, uint32_t(request.outputCellsCount()), 0, canonicalTransformDirection(request), 1, false, {}, {}};
      const auto guide = request.guideValues(); const auto active = request.activeValues();
      if (parallelKernel_ && request.depth == 8 && request.phaseTrials == 16 && guide.empty() && span.direction) {
        uint32_t rowPaths = 0, previousRow = UINT32_MAX;
        for (const auto& path : request.pathValues()) {
          if (path.row != previousRow) { previousRow = path.row; rowPaths = 0; }
          span.maximumPaths = std::max(span.maximumPaths, ++rowPaths);
        }
        if (span.maximumPaths >= parallelPathLanes) span.pathLanes = parallelPathLanes;
      }
      if (!guide.empty()) {
        // A guide's unsupported bit already forbids every path and numerical
        // repair for that cell. Compose it with the caller's ordered active
        // view, then restore that exact output shape after compact readback.
        for (uint32_t outputIndex = 0; outputIndex < span.count; ++outputIndex) {
          const uint32_t cell = active.empty() ? outputIndex : active[outputIndex];
          if (guide[cell] & 0x10000u) { span.compacted = true; break; }
        }
        if (span.compacted) {
          for (uint32_t outputIndex = 0; outputIndex < span.count; ++outputIndex) {
            const uint32_t cell = active.empty() ? outputIndex : active[outputIndex];
            if (!(guide[cell] & 0x10000u)) { span.active.push_back(cell); span.outputIndices.push_back(outputIndex); }
          }
          span.count = uint32_t(span.active.size());
        }
      }
      metadataBytes += ((activeBase + (span.compacted ? span.active.size() : active.size())) * 4 + 7) & ~UINT64_C(7);
      if (!direct) sampleBytes += std::max(UINT64_C(16), uint64_t(request.sampleValues().size()) * 16);
      outputBytes += uint64_t(span.count) * shaderCellWords * 4;
      // Expanding lanes must never decline geometry the serial exact kernel
      // already admits. Keep its narrow dispatch fallback at the grid limit.
      if (limits.maxComputeWorkGroupCount[0] < (uint64_t(span.count) * span.pathLanes + 127) / 128)
        span.pathLanes = 1;
      if (limits.maxComputeWorkGroupCount[0] < (uint64_t(span.count) * span.pathLanes + 127) / 128)
        return results;
      spans.push_back(std::move(span));
      }
      sampleBytes = std::max(UINT64_C(16), sampleBytes);
      const uint64_t directBytes = direct ? direct->bytes() + 16 * directExtent + (direct->coefficients.empty() ? 16 : 0) : 0;
      if (metadataBytes + sampleBytes + std::max(UINT64_C(16), outputBytes) + directBytes > Reduction::maximumBytes ||
          std::max({metadataBytes, sampleBytes, outputBytes}) > limits.maxStorageBufferRange ||
          limits.maxComputeWorkGroupInvocations < 128 || limits.maxComputeWorkGroupSize[0] < 128 ||
          limits.maxPerStageDescriptorStorageBuffers < 3)
        return results;
      const bool grow = !metadata_ || metadata_->bytes < metadataBytes || samples_->bytes < sampleBytes || output_->bytes < outputBytes;
      if (stageProjection_ && (grow || wantsStaging())) releaseProjectionMirrors();
      if (projectionSlotSamples_ || (stageProjection_ && projectionSamples_)) {
        bool keepSources = !wantsStaging();
        if (keepSources && grow) {
          auto m = std::max(metadataBytes, metadata_ ? metadata_->bytes : 0);
          auto in = std::max(sampleBytes, samples_ ? samples_->bytes : 0);
          auto out = std::max(std::max(UINT64_C(16), outputBytes), output_ ? output_->bytes : 0);
          if (m + in + out > Reduction::maximumBytes) {
            m = metadataBytes; in = sampleBytes; out = std::max(UINT64_C(16), outputBytes);
          }
          try {
            // Query driver alignment BEFORE any allocation, retaining immutable
            // sources only if the actual replacement reduction set still fits.
            keepSources = projectionAllocationBytes() + allocationRequirement(m) +
              allocationRequirement(in) + allocationRequirement(out) <= Reduction::maximumBytes;
          } catch (const std::exception&) { keepSources = false; }
        }
        if (!keepSources) releaseProjectionStorage();
      }
      // 2/4/8 banks alternate sizes every CPI. Retain their high-water storage
      // instead of freeing/reallocating three buffers at every depth change.
      // A different shape may exceed the combined retained limit; in that case
      // use exact request sizes. Release the old set before allocating growth.
      if (!direct && directBuffers_[0]) directBuffers_ = {};
      const bool exactStageFits = !direct && wantsStaging() && stagingFits(metadataBytes, sampleBytes, std::max(UINT64_C(16), outputBytes));
      const bool shrinkForStaging = exactStageFits && metadata_ &&
        !stagingFits(metadata_->bytes, samples_->bytes, output_->bytes);
      const bool shrinkForDirect = direct && metadata_ &&
        metadata_->bytes + samples_->bytes + output_->bytes + directBytes > Reduction::maximumBytes;
      if (grow || shrinkForStaging || shrinkForDirect) {
        uint64_t metadataCapacity = std::max(metadataBytes, metadata_ ? metadata_->bytes : 0);
        uint64_t sampleCapacity = std::max(sampleBytes, samples_ ? samples_->bytes : 0);
        uint64_t outputCapacity = std::max(outputBytes, output_ ? output_->bytes : 0);
        if (metadataCapacity + sampleCapacity + outputCapacity + directBytes > Reduction::maximumBytes ||
            (exactStageFits && !stagingFits(metadataCapacity, sampleCapacity, outputCapacity))) {
          metadataCapacity = metadataBytes; sampleCapacity = sampleBytes; outputCapacity = std::max(UINT64_C(16), outputBytes);
        }
        if (direct) directBuffers_ = {};
        deviceSamples_.reset(); deviceMetadata_.reset();
        output_.reset(); samples_.reset(); metadata_.reset();
        constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        constexpr auto preferred = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        metadata_ = std::make_unique<Buffer>(context_, metadataCapacity, host, preferred);
        samples_ = std::make_unique<Buffer>(context_, sampleCapacity, host, preferred);
        output_ = std::make_unique<Buffer>(context_, outputCapacity, host, preferred);
      }
      // Discrete GPUs reuse history across paths. Copy it once to their local
      // heap instead of repeatedly reading mapped host RAM. Unified-memory
      // and CPU devices keep direct mappings; oversized/failed staging keeps
      // the same exact shader and existing mapped transport.
      const bool stage = !direct && wantsStaging() && stagingFits(metadata_->bytes, samples_->bytes, output_->bytes);
      bool rebound = grow || shrinkForStaging || shrinkForDirect || directBound_;
      directBound_ = false;
      if (stage && !deviceSamples_) {
        try {
          deviceMetadata_ = std::make_unique<Buffer>(context_, metadata_->bytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
          deviceSamples_ = std::make_unique<Buffer>(context_, samples_->bytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
          if (metadata_->allocationBytes + samples_->allocationBytes + output_->allocationBytes +
              deviceMetadata_->allocationBytes + deviceSamples_->allocationBytes > 2 * Reduction::maximumBytes)
            throw std::runtime_error("Aligned coherent staging exceeds its storage bound");
        } catch (const std::exception&) {
          deviceSamples_.reset(); deviceMetadata_.reset(); stagingUnavailable_ = true; ++stagingFallbacks_;
        }
        rebound = true;
      } else if (!stage && deviceSamples_) {
        deviceSamples_.reset(); deviceMetadata_.reset(); rebound = true;
      }
      if (direct) {
        const std::array<uint64_t, 4> sizes{direct->spans.size() * sizeof(Reduction::DirectFirSpan),
          direct->sources.size() * 16, std::max(UINT64_C(16), uint64_t(direct->coefficients.size()) * 16),
          directExtent * 16};
        if (*std::max_element(sizes.begin(), sizes.end()) > limits.maxStorageBufferRange) {
          directBound_ = rebound; return results;
        }
        try {
          uint64_t retained = metadata_->bytes + samples_->bytes + output_->bytes;
          for (size_t i = 0; i < sizes.size(); ++i)
            retained += std::max(sizes[i], directBuffers_[i] ? directBuffers_[i]->bytes : uint64_t{0});
          if (retained > Reduction::maximumBytes) directBuffers_ = {};
          for (size_t i = 0; i < sizes.size(); ++i) {
            if (!directBuffers_[i] || directBuffers_[i]->bytes < sizes[i]) {
              directBuffers_[i].reset();
              directBuffers_[i] = i == 3 ? std::make_unique<Buffer>(context_, sizes[i], VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) :
                std::make_unique<Buffer>(context_, sizes[i], VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            }
          }
          const std::array<const void*, 3> inputs{direct->spans.data(), direct->sources.data(), direct->coefficients.data()};
          for (size_t i = 0; i < inputs.size(); ++i) {
            if (i == 2 && direct->coefficients.empty()) continue;
            std::memcpy(directBuffers_[i]->mapped, inputs[i], sizes[i]); directBuffers_[i]->flush(0, sizes[i]);
          }
          directFirKernel_->bindBuffers({directBuffers_[0].get(), directBuffers_[1].get(),
            directBuffers_[2].get(), directBuffers_[3].get()});
        } catch (const std::exception&) {
          directBuffers_ = {}; directBound_ = true; return results;
        }
        directBound_ = true; rebound = true;
      }
      if (rebound) {
        const std::vector<Buffer*> buffers{deviceMetadata_ ? deviceMetadata_.get() : metadata_.get(),
          direct ? directBuffers_[3].get() : (deviceSamples_ ? deviceSamples_.get() : samples_.get()), output_.get()};
        for (auto& kernel : kernels_) kernel->bindBuffers(buffers);
        if (parallelKernel_) parallelKernel_->bindBuffers(buffers);
      }
      if (projectionSlotSamples_ && reductionAllocationBytes() + projectionMappedBytes() > Reduction::maximumBytes)
        releaseProjectionStorage();
      // Metadata consists of many small writes. Form it in cached host memory
      // and upload once; host-visible device heaps may be uncached/write-combined.
      // This scratch plus staged output is bounded by the same allocation sum.
      std::vector<uint32_t> metadataStaging(metadataBytes / 4);
      for (size_t index = 0; index < requests.size(); ++index) {
      const auto& request = *requests[index]; const auto& span = spans[index];
      const auto paths = request.pathValues(); const auto samples = request.sampleValues(); const auto beams = request.beamValues();
      const auto guide = request.guideValues(); const auto pathBase = span.pathBase;
      const auto active = span.compacted ? Reduction::View<uint32_t>{span.active.data(), span.active.size()} : request.activeValues();
      const auto beamBase = span.beamBase;
      const auto guideBase = span.guideBase; const auto activeBase = span.activeBase;
      auto* words = metadataStaging.data() + span.metadata / 4;
      bool screened = mixedPrecision_;
      bool indexedGuide = indexedGuides_ && !guide.empty();
      words[555] = span.direction;
      put(words, 0, request.minimumCoherence); put(words, 2, request.rootDepth);
      words[548] = request.beamCount; words[549] = uint32_t(beamBase);
      if (!beams.empty()) std::memcpy(words + beamBase, beams.data(), beams.size() * 4);
      words[552] = uint32_t(guideBase); words[553] = guide.empty() ? 0u : 1u;
      if (!guide.empty()) std::memcpy(words + guideBase, guide.data(), guide.size() * 4);
      words[550] = uint32_t(activeBase); words[551] = active.empty() ? 0u : 1u;
      if (!active.empty()) std::memcpy(words + activeBase, active.data(), active.size() * 4);
      for (uint32_t trial = 0; trial < request.phaseTrials; ++trial) {
        put(words, 4 + 2 * trial, request.offsetsHz[trial]);
        for (uint32_t age = 0; age < request.depth; ++age) {
          const uint32_t at = 36 + 4 * (trial * 8 + age);
          put(words, at, request.residualPhase[trial][age].real());
          put(words, at + 2, request.residualPhase[trial][age].imag());
          if (request.phaseTrials > 1 && !unitRotation(request.residualPhase[trial][age])) screened = false;
        }
      }
      uint32_t pathIndex = 0;
      for (uint32_t row = 0; row <= request.rows; ++row) {
        while (pathIndex < paths.size() && paths[pathIndex].row < row) ++pathIndex;
        words[shaderHeaderWords + row] = pathIndex;
      }
      for (uint32_t i = 0; i < paths.size(); ++i) {
        const auto& path = paths[i]; const uint32_t at = pathBase + i * shaderPathWords;
        // Wider integer motions retain the existing low-byte comparison.
        // Canonical byte motions also preserve signed sort order for lookup.
        indexedGuide &= path.delayMotion >= -128 && path.delayMotion <= 127 &&
          path.dopplerMotion >= -128 && path.dopplerMotion <= 127;
        words[at] = path.first; words[at + 1] = path.end;
        words[at + 2] = uint32_t(path.delayMotion); words[at + 3] = uint32_t(path.dopplerMotion);
        put(words, at + 4, path.whiteNoiseGain);
        for (uint32_t age = 0; age < request.depth; ++age) {
          words[at + 6 + age] = uint32_t(path.shift[age]); words[at + 14 + age] = uint32_t(path.source[age]);
          put(words, at + 22 + 4 * age, path.phase[age].real());
          put(words, at + 24 + 4 * age, path.phase[age].imag());
          if (!unitRotation(path.phase[age])) screened = false;
        }
      }
      if (indexedGuide) words[553] = 2u;
      words[554] = screened ? 1u : 0u;
      if (!samples.empty()) std::memcpy(static_cast<uint8_t*>(samples_->mapped) + span.samples,
        samples.data(), samples.size() * 16);
      }
      std::memcpy(metadata_->mapped, metadataStaging.data(), metadataBytes);
      metadata_->flush(0, metadataBytes);
      if (!direct) samples_->flush(0, sampleBytes);
      statistics_.deviceUploadBytes += metadataBytes + (direct ? direct->bytes() : sampleBytes);
      statistics_.packingMilliseconds += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
      struct Command {
        Context& context; VkCommandBuffer handle = VK_NULL_HANDLE;
        ~Command() { context.quarantine.retireCommandBuffer(context.device, context.pool, handle); }
      } command{context_};
      VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      allocation.commandPool = context_.pool; allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; allocation.commandBufferCount = 1;
      check(vkAllocateCommandBuffers(context_.device, &allocation, &command.handle), "coherent command allocation");
      VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      check(vkBeginCommandBuffer(command.handle, &begin), "coherent command begin");
      if (deviceSamples_) {
        VkMemoryBarrier upload{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        upload.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT; upload.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(command.handle, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          0, 1, &upload, 0, nullptr, 0, nullptr);
        const VkBufferCopy metadataCopy{0, 0, metadataBytes}, sampleCopy{0, 0, sampleBytes};
        vkCmdCopyBuffer(command.handle, metadata_->handle, deviceMetadata_->handle, 1, &metadataCopy);
        vkCmdCopyBuffer(command.handle, samples_->handle, deviceSamples_->handle, 1, &sampleCopy);
        upload.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; upload.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(command.handle, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          0, 1, &upload, 0, nullptr, 0, nullptr);
      }
      if (direct) {
        const std::array<uint32_t, 2> shape{requests.front()->columns, uint32_t(direct->spans.size())};
        auto& fir = *directFirKernel_;
        vkCmdBindPipeline(command.handle, VK_PIPELINE_BIND_POINT_COMPUTE, fir.pipeline);
        vkCmdBindDescriptorSets(command.handle, VK_PIPELINE_BIND_POINT_COMPUTE, fir.layout, 0, 1, &fir.set, 0, nullptr);
        vkCmdPushConstants(command.handle, fir.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(shape), shape.data());
        vkCmdDispatch(command.handle, (shape[0] + 63) / 64, shape[1], 1);
        VkBufferMemoryBarrier ready{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ready.srcQueueFamilyIndex = ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ready.buffer = directBuffers_[3]->handle; ready.size = directExtent * 16;
        vkCmdPipelineBarrier(command.handle, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          0, 0, nullptr, 1, &ready, 0, nullptr);
      }
      for (size_t index = 0; index < requests.size(); ++index) {
        const auto& request = *requests[index]; const auto& span = spans[index];
        const ReductionPush push{span.count, request.columns, request.depth,
          request.phaseTrials, span.pathBase, uint32_t(span.metadata / 4), uint32_t(span.samples / 16),
          uint32_t(span.output / 4), span.maximumPaths};
        auto& kernel = span.pathLanes > 1 ? parallelKernel_ : kernels_[kernelIndex(request)];
        kernel->appendWide(command.handle, push, push.count * span.pathLanes);
        if (span.count && span.pathLanes > 1) ++parallelPathBanks_;
        if (span.count && deviceSamples_) ++stagedInputBanks_;
      }
      VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      memory.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; memory.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(command.handle, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        0, 1, &memory, 0, nullptr, 0, nullptr);
      check(vkEndCommandBuffer(command.handle), "coherent command end");
      ensureContextNotTimedOut(context_, "coherent submit");
      VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO}; submit.commandBufferCount = 1; submit.pCommandBuffers = &command.handle;
      const auto submitted = std::chrono::steady_clock::now();
      check(vkQueueSubmit(context_.queue, 1, &submit, context_.fence), "coherent submit");
      ++statistics_.submissions; statistics_.banks += requests.size();
      // Bounded fence wait: on VK_TIMEOUT, quarantine all in-flight handles and
      // propagate GpuFenceTimeoutError to worker recovery.
      checkFenceWait(context_, context_.fence, waitFenceBounded(context_, context_.fence, "coherent fence"), "coherent fence");
      ++statistics_.fences;
      if (direct) {
        receipt->batches = 1; receipt->banks = requests.size();
        for (const auto& span : direct->spans) receipt->preparedSamples += span.count;
        receipt->inputBytes = direct->bytes(); receipt->reducedReadbackBytes = outputBytes;
        directStatistics_.add(*receipt);
      }
      const auto readback = std::chrono::steady_clock::now();
      statistics_.gpuMilliseconds += std::chrono::duration<double, std::milli>(readback - submitted).count();
      check(vkResetFences(context_.device, 1, &context_.fence), "coherent fence reset");
      if (outputBytes) output_->invalidate(0, outputBytes);
      statistics_.deviceReadbackBytes += outputBytes;
      for (size_t index = 0; index < requests.size(); ++index) {
      const auto& request = *requests[index]; const auto& span = spans[index]; auto& result = results[index];
      result.status = Reduction::Status::completed;
      const size_t count = request.outputCellsCount();
      auto* destination = request.outputCells;
      if (!destination) {
        if (span.compacted) { result.cells.resize(count); destination = result.cells.data(); }
        else result.cells.reserve(count);
      } else {
        result.borrowedCells = {destination, count};
        if (span.compacted) std::fill_n(destination, count, Reduction::Cell{});
      }
      const auto paths = request.pathValues();
      const auto* source = static_cast<const uint8_t*>(output_->mapped) + span.output;
      // Reconstruct only immutable metadata. Numerical values and repair bits
      // are copied unchanged; no host zero pass precedes full output writes.
      for (size_t cellIndex = 0; cellIndex < span.count; ++cellIndex) {
        DeviceCell packed; std::memcpy(&packed, source + cellIndex * sizeof(packed), sizeof(packed));
        const uint32_t trial = packed.trialAndRepair & 0x7fffffffu;
        Reduction::Cell cell{packed.amplitude, packed.coherence, 0, 0, 0, 0, 0, packed.trialAndRepair >> 31u};
        if (packed.path != UINT32_MAX) {
          if (packed.path >= paths.size() || trial >= request.phaseTrials) {
            result.status = Reduction::Status::numericalRejection; break;
          }
          const auto& path = paths[packed.path];
          cell.phaseOffsetHz = request.offsetsHz[trial]; cell.whiteNoiseGain = path.whiteNoiseGain;
          cell.delayMotion = path.delayMotion; cell.dopplerMotion = path.dopplerMotion; cell.valid = 1;
        } else if (trial != 0) { result.status = Reduction::Status::numericalRejection; break; }
        if (!validCell(cell, request)) { result.status = Reduction::Status::numericalRejection; break; }
        if (destination) destination[span.compacted ? span.outputIndices[cellIndex] : cellIndex] = cell;
        else result.cells.push_back(cell);
      }
      if (result.status != Reduction::Status::completed) { result.cells.clear(); result.borrowedCells = {}; }
      }
      statistics_.readbackMilliseconds += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readback).count();
      return results;
    } catch (const blah2_vk_quarantine::GpuFenceTimeoutError&) { usable_ = false; projectionUsable_ = false; throw; }
    catch (const std::exception&) { usable_ = false;
      for (auto& result : results) { result.status = Reduction::Status::unavailable; result.cells.clear(); result.borrowedCells = {}; } return results; }
  }
};
