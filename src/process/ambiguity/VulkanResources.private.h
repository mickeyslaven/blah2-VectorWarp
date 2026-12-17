#pragma once
// Shared module-local Vulkan resources, FFT plans and common shaders, included
// after each backend's Context and check/allocation hooks. Callers select FFT
// precision; admission, allocation evidence and factory policy stay local.
gpu_memory::Properties memoryProperties(VkPhysicalDevice physical, VkInstance instance,
    const std::vector<VkExtensionProperties>& extensions) {
  VkPhysicalDeviceMemoryProperties source{};
  vkGetPhysicalDeviceMemoryProperties(physical, &source);
  gpu_memory::Properties result;
  for (uint32_t i = 0; i < source.memoryHeapCount; ++i)
    result.heaps.push_back({source.memoryHeaps[i].size,
      bool(source.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)});
  for (uint32_t i = 0; i < source.memoryTypeCount; ++i)
    result.types.push_back({source.memoryTypes[i].propertyFlags,
      source.memoryTypes[i].heapIndex});
#ifdef VK_EXT_memory_budget
  if (!instance || !std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) {
      return std::strcmp(extension.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0;
    })) return result;
  auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
    vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceMemoryProperties2"));
  if (!query) query = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
    vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceMemoryProperties2KHR"));
  if (!query) return result;
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
  properties.pNext = &budget;
  query(physical, &properties);
  for (uint32_t i = 0; i < result.heaps.size(); ++i) {
    const uint64_t limit = std::min(result.heaps[i].bytes, uint64_t(budget.heapBudget[i]));
    result.heaps[i].available = budget.heapUsage[i] < limit ? limit - budget.heapUsage[i] : 0;
  }
#endif
  return result;
}
#include <algorithm>
#include <atomic>
#include <unordered_map>
#include "CafScratchClock.private.h"
inline uint64_t nextGpuBufferId() noexcept {
  static std::atomic<uint64_t> sequence{1};
  return sequence.fetch_add(1, std::memory_order_relaxed);
}
inline uint64_t boundedFenceTimeoutNs(VkPhysicalDeviceType deviceType) noexcept {
  return deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU
      ? 90000000000ULL : 15000000000ULL;
}
inline uint64_t boundedFenceTimeoutNs(const Context& context, const char* phase = nullptr) noexcept {
  if (context.quarantine.fenceTimeoutOverrideNs)
    return context.quarantine.fenceTimeoutOverrideNs;
  if (const uint64_t injected = blah2_vk_quarantine::consumeTestSubprocessTimeoutNs(phase))
    return injected;
  return boundedFenceTimeoutNs(context.candidate.properties.deviceType);
}
inline void ensureContextNotTimedOut(const Context& context, const char* phase) {
  if (context.quarantine.isTimedOut())
    throw blah2_vk_quarantine::GpuFenceTimeoutError(
        std::string("GPU worker fence timed out (context already timed out before ") + phase + ")");
}
inline VkResult waitFenceBounded(const Context& context, VkFence fence, const char* phase = nullptr) noexcept {
  return vkWaitForFences(context.device, 1, &fence, VK_TRUE, boundedFenceTimeoutNs(context, phase));
}
inline void checkFenceWait(Context& context, VkFence& fence, VkResult result, const char* phase) {
  if (result == VK_TIMEOUT) {
    context.quarantine.markTimedOut(fence);
    throw blah2_vk_quarantine::GpuFenceTimeoutError(
        std::string("GPU worker fence timed out (") + phase + ")");
  }
  check(result, phase);
}
inline std::string pipelineCachePath(const VkPhysicalDeviceProperties& properties,
    bool fmaDisabled = float_float::fmaDisabledByEnv(),
    bool exactOpsDisabled = float_float::fmaExactOpsDisabledByEnv()) {
  const char* dir = std::getenv("VECTORWARP_VULKAN_CACHE_DIR");
  if (!dir || !*dir) return {};
  const char digits[] = "0123456789abcdef";
  std::ostringstream path;
  path << dir << "/vk-pipeline-" << std::hex << properties.vendorID << '-'
       << properties.deviceID << '-' << properties.driverVersion << '-';
  for (uint32_t i = 0; i < VK_UUID_SIZE; ++i)
    path << digits[properties.pipelineCacheUUID[i] >> 4]
         << digits[properties.pipelineCacheUUID[i] & 15];
  path << float_float::pipelineCacheSuffix(fmaDisabled, exactOpsDisabled) << ".bin";
  return path.str();
}
inline void Context::initPipelineCache() {
  constexpr std::size_t maxCacheBytes = 64u << 20;
  std::vector<char> initial;
  const auto path = pipelineCachePath(candidate.properties);
  if (!path.empty()) {
    try {
      std::ifstream input(path, std::ios::binary | std::ios::ate);
      const auto size = input ? input.tellg() : std::streampos(-1);
      if (size > 0 && std::size_t(size) <= maxCacheBytes) {
        initial.resize(std::size_t(size));
        input.seekg(0, std::ios::beg);
        if (!input.read(initial.data(), std::streamsize(initial.size())))
          initial.clear();
      }
    } catch (...) { initial.clear(); }
  }
  if (!initial.empty()) {
    VkPipelineCacheCreateInfo cacheInfo{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    cacheInfo.initialDataSize = initial.size();
    cacheInfo.pInitialData = initial.data();
    if (vkCreatePipelineCache(device, &cacheInfo, nullptr, &pipelineCache) == VK_SUCCESS)
      return;
    pipelineCache = VK_NULL_HANDLE;
  }
  VkPipelineCacheCreateInfo cacheInfo{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
  check(vkCreatePipelineCache(device, &cacheInfo, nullptr, &pipelineCache), "pipeline cache allocation");
}
inline void Context::savePipelineCache() const noexcept {
  constexpr std::size_t maxCacheBytes = 64u << 20;
  if (!device || !pipelineCache) return;
  try {
    const auto path = pipelineCachePath(candidate.properties);
    if (path.empty()) return;
    std::size_t size = 0;
    if (vkGetPipelineCacheData(device, pipelineCache, &size, nullptr) != VK_SUCCESS ||
        !size || size > maxCacheBytes)
      return;
    std::vector<char> data(size);
    if (vkGetPipelineCacheData(device, pipelineCache, &size, data.data()) != VK_SUCCESS || !size)
      return;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string temporary = path + ".tmp." + std::to_string(stamp) + "." + std::to_string(nextGpuBufferId());
    {
      std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
      if (!output.write(data.data(), std::streamsize(size)) || !output.flush()) {
        std::remove(temporary.c_str());
        return;
      }
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0)
      std::remove(temporary.c_str());
  } catch (...) {}
}
struct Buffer {
  Context& context;
  uint64_t id = nextGpuBufferId();
  VkBuffer handle = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  void* mapped = nullptr;
  uint64_t bytes, allocationBytes = 0;
  VkMemoryPropertyFlags properties = 0;
  uint32_t heap = UINT32_MAX, memoryType = UINT32_MAX;
  Buffer(Context& ctx, uint64_t size, VkMemoryPropertyFlags required,
      VkMemoryPropertyFlags preferred = 0, VkBufferUsageFlags extraUsage = 0) : context(ctx), bytes(size) {
    caf_scratch_clock::Event timing(true,allocationBytes);
    try {
      VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      info.size = size;
      info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT | extraUsage;
      check(vkCreateBuffer(ctx.device, &info, nullptr, &handle), "buffer allocation");
      VkMemoryRequirements requirements{};
      vkGetBufferMemoryRequirements(ctx.device, handle, &requirements);
      const auto fallbackView = ctx.memProps.types.empty() ? memoryProperties(ctx.candidate.physical) : gpu_memory::Properties{};
      const auto& view = ctx.memProps.types.empty() ? fallbackView : ctx.memProps;
      const uint32_t type = gpu_memory::chooseType(requirements.memoryTypeBits,
        required, preferred, view);
      if (type == gpu_memory::noType)
        throw std::runtime_error(std::string("GPU has no suitable memory; ") + memoryFailureAction);
      this->properties = view.types[type].flags;
      heap = view.types[type].heap;
      memoryType = type;
      allocationBytes = requirements.size;
      VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      allocation.allocationSize = requirements.size; allocation.memoryTypeIndex = type;
      check(budgetAllocateMemory(ctx.device, &allocation, nullptr, &memory), "memory allocation");
      check(vkBindBufferMemory(ctx.device, handle, memory, 0), "memory binding");
      if (required & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        check(vkMapMemory(ctx.device, memory, 0, allocationBytes, 0, &mapped), "host mapping");
    } catch (...) { release(); throw; }
  }
  void synchronize(uint64_t offset, uint64_t size, bool flush) {
    if (properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) return;
    const auto range = gpu_memory::alignedRange(offset, size, allocationBytes,
      context.candidate.properties.limits.nonCoherentAtomSize);
    if ((!range.bytes && !range.whole) || !mapped)
      throw std::runtime_error(std::string("GPU mapped-memory range is invalid; ") + memoryFailureAction);
    VkMappedMemoryRange memoryRange{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    memoryRange.memory = memory; memoryRange.offset = range.offset;
    memoryRange.size = range.whole ? VK_WHOLE_SIZE : range.bytes;
    check(flush ? vkFlushMappedMemoryRanges(context.device, 1, &memoryRange) :
      vkInvalidateMappedMemoryRanges(context.device, 1, &memoryRange),
      flush ? "host-memory flush" : "host-memory invalidate");
  }
  void flush(uint64_t offset, uint64_t size) { synchronize(offset, size, true); }
  void invalidate(uint64_t offset, uint64_t size) {
#ifdef VECTORWARP_RESIDENT_READBACK_GUARD
    context.requireReadable();
#endif
    synchronize(offset,size,false);
  }
  void release() {
    caf_scratch_clock::Event timing(false,allocationBytes);
    context.quarantine.retireBuffer(context.device, handle, memory, mapped, budgetFreeMemory);
  }
  // Check the selected Vulkan memory type for every hot strict-path binding.
  void requireDeviceLocal(const char* role) const {
    if (!(properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      throw std::runtime_error(std::string("Resident buffer selected a nondevice heap: ")+role);
  }
  ~Buffer() { release(); }
};

struct BoundaryBuffer {
  enum class Direction { Upload, Readback, ReadWrite };
  std::unique_ptr<Buffer> device_, host_;
  bool unified = false;
  BoundaryBuffer(Context& ctx, uint64_t bytes, Direction dir)
      : unified(ctx.topology.unifiedDirect) {
    constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr auto vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr auto cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    if (unified) {
      device_ = std::make_unique<Buffer>(ctx, bytes, dev | vis, cached | coh);
    } else {
      device_ = std::make_unique<Buffer>(ctx, bytes, dev);
      host_ = std::make_unique<Buffer>(ctx, bytes, vis,
        dir == Direction::Upload ? coh : (coh | cached));
    }
  }
  Buffer& device() { return *device_; }
  const Buffer& device() const { return *device_; }
  Buffer& host() { return unified ? *device_ : *host_; }
  const Buffer& host() const { return unified ? *device_ : *host_; }
  void* mapped() { return host().mapped; }
  void flush(uint64_t offset, uint64_t size) { host().flush(offset, size); }
  void invalidate(uint64_t offset, uint64_t size) { host().invalidate(offset, size); }
  void recordUpload(VkCommandBuffer cb, uint64_t offset = 0, uint64_t size = 0) const {
    const uint64_t n = size ? size : device_->bytes;
    if (unified) {
      VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      b.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 1, &b, 0, nullptr, 0, nullptr);
    } else {
      VkBufferCopy copy{offset, offset, n};
      vkCmdCopyBuffer(cb, host_->handle, device_->handle, 1, &copy);
      VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
    }
  }
  void recordReadback(VkCommandBuffer cb, uint64_t offset = 0, uint64_t size = 0) const {
    const uint64_t n = size ? size : device_->bytes;
    if (unified) {
      VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
    } else {
      VkMemoryBarrier pre{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      pre.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      pre.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, nullptr, 0, nullptr);
      VkBufferCopy copy{offset, offset, n};
      vkCmdCopyBuffer(cb, device_->handle, host_->handle, 1, &copy);
      VkMemoryBarrier post{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      post.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &post, 0, nullptr, 0, nullptr);
    }
  }
};

[[maybe_unused]] inline bool ensureVerifiedFma(Context& context);
struct Push { uint32_t count, range, doppler, delays;
int32_t delayMin; };
struct CompiledKernel {
  VkShaderModule shader = VK_NULL_HANDLE; VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE; VkPipeline pipeline = VK_NULL_HANDLE; bool fmaEnabled = false;
};
struct PrecompileSpec { std::string source; uint32_t bindings = 0; uint32_t pushBytes = sizeof(Push); };
inline bool takePrecompiledKernel(VkDevice device, const char* code, uint32_t bindings, uint32_t pushBytes, CompiledKernel& out);
struct KernelSpec {
  const char* source = nullptr; std::vector<Buffer*> buffers;
  uint32_t pushBytes = sizeof(Push); const VkSpecializationInfo* specialization = nullptr; uint32_t descriptorSlots = 1u;
};
struct Kernel {
  using Compiled = CompiledKernel;
  Context& context;
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE; std::vector<VkDescriptorSet> sets;
  VkPipelineLayout layout = VK_NULL_HANDLE; VkShaderModule shader = VK_NULL_HANDLE; VkPipeline pipeline = VK_NULL_HANDLE;
  uint32_t pushBytes=sizeof(Push), bindingCount=0; bool fmaEnabled = false;
  static void destroyCompiled(VkDevice device, Compiled& c) noexcept {
    if (c.pipeline) vkDestroyPipeline(device, c.pipeline, nullptr);
    if (c.layout) vkDestroyPipelineLayout(device, c.layout, nullptr);
    if (c.setLayout) vkDestroyDescriptorSetLayout(device, c.setLayout, nullptr);
    if (c.shader) vkDestroyShaderModule(device, c.shader, nullptr);
    c = {};
  }
  static bool prepareSource(Context& ctx, const char* source, std::string& effectiveSource) {
    const bool useFma = float_float::usesFloatFloat(source) && ensureVerifiedFma(ctx);
    if (!useFma && source && std::strstr(source, "#define FF_USE_FMA") != nullptr)
      throw std::logic_error("FF_USE_FMA enabled without verified GPU FMA probe");
    effectiveSource = useFma ? float_float::withFma(source, true, ctx.verifiedFmaExactOps) : std::string();
    return useFma;
  }
  static void compileHandles(Context& ctx, const char* code, bool useFma, uint32_t count,
      uint32_t pushBytes, const VkSpecializationInfo* specialization,
      VkPipelineCache cache, std::mutex* glslangMu, Compiled& out) {
    out = {}; out.fmaEnabled = useFma;
    try {
      std::vector<uint32_t> spirvWords;
      {
        std::unique_lock<std::mutex> lock;
        if (glslangMu) lock = std::unique_lock<std::mutex>(*glslangMu);
        glslang_input_t input{};
        input.language = GLSLANG_SOURCE_GLSL; input.stage = GLSLANG_STAGE_COMPUTE;
        input.client = GLSLANG_CLIENT_VULKAN; input.client_version = GLSLANG_TARGET_VULKAN_1_0;
        input.target_language = GLSLANG_TARGET_SPV; input.target_language_version = GLSLANG_TARGET_SPV_1_0;
        input.code = code; input.default_version = 450; input.default_profile = GLSLANG_NO_PROFILE;
        input.messages = static_cast<glslang_messages_t>(GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT);
        input.resource = glslang_default_resource();
        auto shaderSource = std::unique_ptr<glslang_shader_t, decltype(&glslang_shader_delete)>(
          glslang_shader_create(&input), glslang_shader_delete);
        if (!shaderSource || !glslang_shader_preprocess(shaderSource.get(), &input) ||
            !glslang_shader_parse(shaderSource.get(), &input)) {
          const char* info = shaderSource ? glslang_shader_get_info_log(shaderSource.get()) : nullptr;
          const char* debug = shaderSource ? glslang_shader_get_info_debug_log(shaderSource.get()) : nullptr;
          std::string reason = "GPU shader compilation failed";
          if (info && *info) reason += std::string(": ") + info;
          if (debug && *debug) reason += std::string("; ") + debug;
          throw std::runtime_error(reason);
        }
        auto program = std::unique_ptr<glslang_program_t, decltype(&glslang_program_delete)>(
          glslang_program_create(), glslang_program_delete);
        if (!program) throw std::runtime_error("GPU shader compiler allocation failed");
        glslang_program_add_shader(program.get(), shaderSource.get());
        if (!glslang_program_link(program.get(), input.messages)) {
          const char* info = glslang_program_get_info_log(program.get());
          const char* debug = glslang_program_get_info_debug_log(program.get());
          std::string reason = "GPU shader link failed";
          if (info && *info) reason += std::string(": ") + info;
          if (debug && *debug) reason += std::string("; ") + debug;
          throw std::runtime_error(reason);
        }
        glslang_program_SPIRV_generate(program.get(), input.stage);
        const auto words = glslang_program_SPIRV_get_size(program.get());
        if (!words) throw std::runtime_error("GPU shader generation failed");
        const uint32_t* rawCode = glslang_program_SPIRV_get_ptr(program.get());
        spirvWords.assign(rawCode, rawCode + words);
      }
      const auto patchedCode = float_float::decorateFmaNoContraction(spirvWords.data(), spirvWords.size());
      const auto& limits = ctx.candidate.properties.limits;
      if (count > limits.maxPerStageDescriptorStorageBuffers ||
          count > limits.maxDescriptorSetStorageBuffers)
        throw std::runtime_error("GPU_RESIDENT_UNAVAILABLE storage descriptor count exceeds device limit");
      VkShaderModuleCreateInfo shaderInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      shaderInfo.codeSize = (patchedCode.empty() ? spirvWords.size() : patchedCode.size()) * sizeof(uint32_t);
      shaderInfo.pCode = patchedCode.empty() ? spirvWords.data() : patchedCode.data();
      check(vkCreateShaderModule(ctx.device, &shaderInfo, nullptr, &out.shader), "shader creation");
      std::vector<VkDescriptorSetLayoutBinding> bindings(count);
      for (uint32_t i = 0; i < count; ++i)
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      setInfo.bindingCount = bindings.size(); setInfo.pBindings = bindings.data();
      check(vkCreateDescriptorSetLayout(ctx.device, &setInfo, nullptr, &out.setLayout), "descriptor layout");
      VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
      VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layoutInfo.setLayoutCount = 1; layoutInfo.pSetLayouts = &out.setLayout;
      layoutInfo.pushConstantRangeCount = 1; layoutInfo.pPushConstantRanges = &range;
      check(vkCreatePipelineLayout(ctx.device, &layoutInfo, nullptr, &out.layout), "pipeline layout");
      VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      pipelineInfo.layout = out.layout;
      pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
        VK_SHADER_STAGE_COMPUTE_BIT, out.shader, "main", specialization};
      check(vkCreateComputePipelines(ctx.device, cache, 1, &pipelineInfo, nullptr, &out.pipeline), "compute pipeline");
    } catch (...) { destroyCompiled(ctx.device, out); throw; }
  }
  void initDescriptors(const std::vector<Buffer*>& buffers, uint32_t descriptorSlots) {
    const auto& limits = context.candidate.properties.limits;
    if (buffers.size() > limits.maxPerStageDescriptorStorageBuffers ||
        buffers.size() > limits.maxDescriptorSetStorageBuffers)
      throw std::runtime_error("GPU_RESIDENT_UNAVAILABLE storage descriptor count exceeds device limit");
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, uint32_t(buffers.size()) * descriptorSlots};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = descriptorSlots; poolInfo.poolSizeCount = 1; poolInfo.pPoolSizes = &poolSize;
    check(vkCreateDescriptorPool(context.device, &poolInfo, nullptr, &pool), "descriptor pool");
    std::vector<VkDescriptorSetLayout> layouts(descriptorSlots, setLayout);
    sets.resize(descriptorSlots, VK_NULL_HANDLE);
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = pool; allocation.descriptorSetCount = descriptorSlots; allocation.pSetLayouts = layouts.data();
    check(vkAllocateDescriptorSets(context.device, &allocation, sets.data()), "descriptor allocation");
    set = sets[0];
    for (uint32_t slot = 0; slot < descriptorSlots; ++slot) bindBuffersSlot(slot, buffers);
  }
  Kernel(Context& ctx, Compiled&& c, const std::vector<Buffer*>& buffers, uint32_t reqPush, uint32_t slots)
      : context(ctx), setLayout(c.setLayout), layout(c.layout), shader(c.shader), pipeline(c.pipeline),
        pushBytes(reqPush), bindingCount(uint32_t(buffers.size())), fmaEnabled(c.fmaEnabled) {
    c = {};
    try { initDescriptors(buffers, slots); } catch (...) { release(); throw; }
  }
  Kernel(Context& ctx, const char* source, const std::vector<Buffer*>& buffers,
      uint32_t requestedPushBytes=sizeof(Push), const VkSpecializationInfo* specialization=nullptr, uint32_t descriptorSlots=1u)
      : context(ctx), pushBytes(requestedPushBytes), bindingCount(uint32_t(buffers.size())) {
    if(!pushBytes||pushBytes>128||pushBytes%4||!descriptorSlots)throw std::invalid_argument("GPU push constant shape invalid");
    try {
      std::string eff; const bool useFma = prepareSource(ctx, source, eff);
      const char* effCode = useFma ? eff.c_str() : source;
      Compiled c{};
      if (specialization || !takePrecompiledKernel(ctx.device, effCode, uint32_t(buffers.size()), pushBytes, c))
        compileHandles(ctx, effCode, useFma, uint32_t(buffers.size()), pushBytes, specialization, ctx.pipelineCache, nullptr, c);
      shader = c.shader; setLayout = c.setLayout; layout = c.layout; pipeline = c.pipeline; fmaEnabled = c.fmaEnabled;
      initDescriptors(buffers, descriptorSlots);
    } catch (...) { release(); throw; }
  }
  // Rebind only after prior submissions have completed. The pipeline and shader
  // remain cached when a stateless capability changes its buffer geometry.
  void bindBuffersSlot(uint32_t slot, const std::vector<Buffer*>& buffers) {
    if (slot >= sets.size()) throw std::out_of_range("GPU descriptor slot out of range");
    if (buffers.size() != bindingCount) throw std::invalid_argument("GPU descriptor count differs");
    const uint64_t maxRange = context.candidate.properties.limits.maxStorageBufferRange;
    for (uint32_t i = 0; i < buffers.size(); ++i)
      if (!buffers[i] || buffers[i]->bytes > maxRange)
        throw std::runtime_error("GPU_RESIDENT_UNAVAILABLE storage buffer exceeds maxStorageBufferRange");
    for (uint32_t i = 0; i < buffers.size(); ++i) {
      VkDescriptorBufferInfo bufferInfo{buffers[i]->handle, 0, buffers[i]->bytes};
      VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = sets[slot];
      write.dstBinding = i;
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      write.pBufferInfo = &bufferInfo;
      vkUpdateDescriptorSets(context.device, 1, &write, 0, nullptr);
    }
  }
  void bindBuffers(const std::vector<Buffer*>& buffers) { bindBuffersSlot(0, buffers); }
  VkDescriptorSet descriptorSet(uint32_t slot = 0) const { return sets.at(slot); }
  void release() {
    context.quarantine.retireKernel(context.device, pipeline, shader, layout, pool, setLayout);
  }
  ~Kernel() { release(); }
  // Most resident shaders use 128 lanes.  A narrowly specialized shader may
  // use a smaller, explicitly supplied workgroup without making the generic
  // dispatch geometry lie about its invocation count.
  void append(VkCommandBuffer command, Push push, uint32_t workgroupSize=128u) {
    if(!workgroupSize)throw std::invalid_argument("GPU workgroup size is zero");
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    const uint32_t groups = (push.count + workgroupSize - 1u) / workgroupSize;
    const uint32_t x = std::min(groups, 65535u);
    vkCmdDispatch(command, x, (groups + x - 1) / x, 1);
  }
  template<class T>void appendWide(VkCommandBuffer command,const T& push,uint32_t count,uint32_t depth=1,uint32_t slot=0){
    static_assert(std::is_trivially_copyable<T>::value,"GPU push constants must be trivial");
    if(sizeof(T)!=pushBytes)throw std::logic_error("GPU push constant ABI differs");
    const auto selected=descriptorSet(slot);
    vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
    vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&selected,0,nullptr);
    vkCmdPushConstants(command,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(T),&push);
    const uint32_t groups=(count+127)/128,x=std::min(groups,65535u);
    if(groups)vkCmdDispatch(command,x,(groups+x-1)/x,depth);
  }
};
#include "VulkanParallelCompile.private.h"
[[maybe_unused]] inline bool ensureVerifiedFma(Context& context) {
  if (context.verifiedFmaProbed) return context.verifiedFma;
#ifdef VECTORWARP_RESIDENT_READBACK_GUARD
  if (context.strictSignalInterval) return false;
#endif
  context.verifiedFmaProbed = true;
  if (float_float::fmaDisabledByEnv()) {
    startupTrace("hardware FMA probe disabled by env (Dekker fallback)");
    return false;
  }
  static constexpr const char* fmaProbeSource = R"glsl(#version 450
layout(local_size_x=16) in;
layout(binding=0) readonly buffer In { vec2 pairs[]; };
layout(binding=1) writeonly buffer Out { vec2 results[]; };
layout(push_constant) uniform Parameters { uint count; uint a; uint b; uint c; int d; } p;
void main() {
  uint i = gl_GlobalInvocationID.x;
  if (i >= p.count) return;
  float a = pairs[i].x, b = pairs[i].y;
  precise float prod = a * b;
  precise float err = fma(a, b, -prod);
  results[i] = vec2(prod, err);
})glsl";
  auto bitsToF32 = [](uint32_t u) { float v = 0.0f; std::memcpy(&v, &u, 4); return v; };
  auto f32ToBits = [](float v) { uint32_t u = 0; std::memcpy(&u, &v, 4); return u; };
  const std::array<std::pair<float, float>, 16> pairs{{
    {1.0f + std::ldexp(1.0f, -23), 1.0f + std::ldexp(1.0f, -22)},
    {1.0f + std::ldexp(1.0f, -23), 1.0f - std::ldexp(1.0f, -23)},
    {1.33333337f, 1.66666663f},
    {-1.33333337f, 1.66666663f},
    {-1.33333337f, -1.66666663f},
    {3.14159274f, 2.71828175f},
    {bitsToF32(0x3fffffffu), bitsToF32(0x3fffffffu)},
    {bitsToF32(0x3f800001u), bitsToF32(0x3f800001u)},
    {std::ldexp(1.0f + std::ldexp(1.0f, -23), 50), std::ldexp(1.0f + std::ldexp(1.0f, -23), -50)},
    {std::ldexp(1.0f + std::ldexp(1.0f, -23), 60), std::ldexp(1.0f + std::ldexp(1.0f, -23), 60)},
    {std::ldexp(1.0f + std::ldexp(1.0f, -23), -40), std::ldexp(1.0f + std::ldexp(1.0f, -23), -40)},
    {1.5f + std::ldexp(1.0f, -23), 1.5f + std::ldexp(1.0f, -22)},
    {bitsToF32(0x41c90fdbu), bitsToF32(0xbf3504f3u)},
    {bitsToF32(0x3eaaaaabu), bitsToF32(0x3f2aaaabu)},
    {std::ldexp(1.75f + std::ldexp(1.0f, -22), 30), std::ldexp(-1.25f - std::ldexp(1.0f, -23), 25)},
    {bitsToF32(0x461c3ffeu), bitsToF32(0xc59c3fffu)}
  }};
  try {
    constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    constexpr auto preferred = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    Buffer inBuf(context, pairs.size() * 8, host, preferred);
    Buffer outBuf(context, pairs.size() * 8, host, preferred);
    auto* inPtr = static_cast<float*>(inBuf.mapped);
    for (size_t i = 0; i < pairs.size(); ++i) {
      inPtr[2 * i] = pairs[i].first;
      inPtr[2 * i + 1] = pairs[i].second;
    }
    inBuf.flush(0, inBuf.bytes);
    Kernel probe(context, fmaProbeSource, {&inBuf, &outBuf});
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = context.pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(context.device, &alloc, &cmd), "FMA probe command allocation");
    try {
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      check(vkBeginCommandBuffer(cmd, &bi), "FMA probe recording");
      VkMemoryBarrier hostWrite{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      hostWrite.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
      hostWrite.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 1, &hostWrite, 0, nullptr, 0, nullptr);
      probe.append(cmd, {uint32_t(pairs.size()), 0, 0, 0, 0}, 16u);
      VkMemoryBarrier hostRead{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      hostRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      hostRead.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        0, 1, &hostRead, 0, nullptr, 0, nullptr);
      check(vkEndCommandBuffer(cmd), "FMA probe recording");
      VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cmd;
      ensureContextNotTimedOut(context, "FMA probe submit");
      check(vkQueueSubmit(context.queue, 1, &si, context.fence), "FMA probe submit");
      checkFenceWait(context, context.fence, waitFenceBounded(context, context.fence, "FMA probe wait"), "FMA probe wait");
      check(vkResetFences(context.device, 1, &context.fence), "FMA probe fence reset");
    } catch (...) {
      context.quarantine.retireCommandBuffer(context.device, context.pool, cmd);
      throw;
    }
    context.quarantine.retireCommandBuffer(context.device, context.pool, cmd);
    outBuf.invalidate(0, outBuf.bytes);
    const auto* outPtr = static_cast<const float*>(outBuf.mapped);
    bool allExact = true;
    for (size_t i = 0; i < pairs.size(); ++i) {
      const float a = pairs[i].first, b = pairs[i].second;
      const volatile float prodVol = a * b;
      const float expectedProd = prodVol;
      const float expectedErr = static_cast<float>(double(a) * double(b) - double(expectedProd));
      if (f32ToBits(outPtr[2 * i]) != f32ToBits(expectedProd) ||
          f32ToBits(outPtr[2 * i + 1]) != f32ToBits(expectedErr)) {
        allExact = false;
        break;
      }
    }
    context.verifiedFma = allExact;
    if (allExact) {
      if (!float_float::fmaExactOpsDisabledByEnv()) {
        try {
          // Runtime self-verifying exact-ops probe: activates FF_FMA_EXACT_OPS ONLY when
          // inline fma(1.0,a,b)/fma(-1.0,b,a)/fma(a,b,0.0) proves BOTH (1) 100% bit-exact
          // parity with NoContraction TwoSum/QuickTwoSum/TwoProd across adversarial
          // catastrophic cancellation workloads AND (2) >= 2.0x measured speedup over
          // NoContraction (e.g. SPIRV-Cross/MoltenVK).
          static constexpr const char* kExactOpsBase = R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer In { vec4 inData[]; };
layout(binding=1) writeonly buffer Out { vec4 outData[]; };
layout(push_constant) uniform Parameters { uint count; uint iters; uint b; uint c; int d; } p;
vec2 q2s(float a, float b) { float s = OP_ADD(a, b); float d = OP_SUB(s, a); float e = OP_SUB(b, d); return vec2(s, e); }
vec2 t2s(float a, float b) {
  float s = OP_ADD(a, b); float bb = OP_SUB(s, a); float aa = OP_SUB(s, bb);
  float da = OP_SUB(a, aa); float db = OP_SUB(b, bb); float e = OP_ADD(da, db);
  return vec2(s, e);
}
vec2 t2p(float a, float b) { float pr = OP_MUL(a, b); float er = fma(a, b, -pr); return vec2(pr, er); }
vec2 add_s(vec2 a, vec2 b) {
  vec2 s = t2s(a.x, b.x);
  float v = OP_ADD(a.y, b.y);
  float w = OP_ADD(s.y, v);
  return q2s(s.x, w);
}
void main() {
  uint i = gl_GlobalInvocationID.x;
  if (i >= p.count) return;
  vec4 v = inData[i & 31u];
  vec2 acc = vec2(v.x, v.y), delta = vec2(v.z, v.w);
  vec2 ts = t2s(v.x, v.z);
  vec2 tp = t2p(v.x, v.z);
  for (uint k = 0u; k < p.iters; ++k) {
    acc = add_s(acc, delta);
    if ((k & 15u) == 15u) acc = add_s(acc, t2p(delta.x, 1.000001));
  }
  if (i < 32u || acc.x == 1e37) {
    outData[(i & 31u) * 2u] = vec4(acc, ts);
    outData[(i & 31u) * 2u + 1u] = vec4(tp, t2s(ts.x, tp.y));
  }
})glsl";
          const std::string preciseSrc = std::string("#version 450\n"
            "float OP_ADD(float a, float b) { precise float r = a + b; return r; }\n"
            "float OP_SUB(float a, float b) { precise float r = a - b; return r; }\n"
            "float OP_MUL(float a, float b) { precise float r = a * b; return r; }\n") + kExactOpsBase;
          const std::string fmaOpsSrc = std::string("#version 450\n"
            "float OP_ADD(float a, float b) { return fma(1.0, a, b); }\n"
            "float OP_SUB(float a, float b) { return fma(-1.0, b, a); }\n"
            "float OP_MUL(float a, float b) { return fma(a, b, 0.0); }\n") + kExactOpsBase;
          constexpr uint32_t kProbeSamples = 32u, kProbeThreads = 65536u, kProbeIters = 64u;
          Buffer eIn(context, kProbeSamples * 16u, host, preferred);
          Buffer eOutP(context, kProbeSamples * 32u, host, preferred);
          Buffer eOutF(context, kProbeSamples * 32u, host, preferred);
          auto* ep = static_cast<float*>(eIn.mapped);
          for (uint32_t i = 0; i < kProbeSamples; ++i) {
            if (i < 8u) {
              // Adversarial catastrophic cancellation: (1 + 2^-20) + (-1) across chained TwoSums.
              ep[4 * i + 0] = 1.0f + std::ldexp(1.0f, -20 + int(i & 3u));
              ep[4 * i + 1] = ((i & 4u) ? -1.0f : 1.0f) * std::ldexp(1.0f, -28);
              ep[4 * i + 2] = -1.0f + ((i & 1u) ? std::ldexp(1.0f, -23) : 0.0f);
              ep[4 * i + 3] = ((i & 2u) ? -1.0f : 1.0f) * std::ldexp(1.0f, -31);
            } else {
              ep[4 * i + 0] = (i & 1u) ? (1.0f + float(i) * 0.03125f) : pairs[i & 15u].first;
              ep[4 * i + 1] = ((i & 2u) ? -1.0f : 1.0f) * 1.25e-8f * float(1u + (i & 7u));
              ep[4 * i + 2] = (i & 4u) ? (1e-6f * float(1u + i)) : (pairs[i & 15u].second * 1e-6f);
              ep[4 * i + 3] = ((i & 8u) ? -1.0f : 1.0f) * 3.5e-14f * float(1u + (i & 3u));
            }
          }
          eIn.flush(0, eIn.bytes);
          Kernel kPrecise(context, preciseSrc.c_str(), {&eIn, &eOutP});
          Kernel kFmaOps(context, fmaOpsSrc.c_str(), {&eIn, &eOutF});
          auto timeKernel = [&](Kernel& k, uint32_t threads) -> double {
            VkCommandBuffer c = VK_NULL_HANDLE;
            check(vkAllocateCommandBuffers(context.device, &alloc, &c), "exact-ops probe alloc");
            double bestMs = 1e9;
            try {
              VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
              check(vkBeginCommandBuffer(c, &bi), "exact-ops probe record");
              k.append(c, {threads, kProbeIters, 0, 0, 0}, 128u);
              VkMemoryBarrier hr{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
              hr.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; hr.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
              vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hr, 0, nullptr, 0, nullptr);
              check(vkEndCommandBuffer(c), "exact-ops probe end");
              VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &c;
              for (int pass = 0; pass < 3; ++pass) {
                const auto t0 = std::chrono::steady_clock::now();
                ensureContextNotTimedOut(context, "exact-ops probe submit");
                check(vkQueueSubmit(context.queue, 1, &si, context.fence), "exact-ops probe submit");
                checkFenceWait(context, context.fence, waitFenceBounded(context, context.fence, "exact-ops probe wait"), "exact-ops probe wait");
                check(vkResetFences(context.device, 1, &context.fence), "exact-ops probe reset");
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (pass > 0 && ms < bestMs) bestMs = ms;
              }
            } catch (...) {
              context.quarantine.retireCommandBuffer(context.device, context.pool, c);
              throw;
            }
            context.quarantine.retireCommandBuffer(context.device, context.pool, c);
            return bestMs;
          };
          const double preciseMs = timeKernel(kPrecise, kProbeThreads);
          const double fmaMs = timeKernel(kFmaOps, kProbeThreads);
          eOutP.invalidate(0, eOutP.bytes);
          eOutF.invalidate(0, eOutF.bytes);
          const auto* op = static_cast<const float*>(eOutP.mapped);
          const auto* of = static_cast<const float*>(eOutF.mapped);
          bool exactBitMatch = true;
          uint32_t nonZeroTsErrors = 0u, nonZeroTpErrors = 0u;
          for (uint32_t i = 0; i < kProbeSamples * 8u; ++i) {
            if (f32ToBits(op[i]) != f32ToBits(of[i])) { exactBitMatch = false; break; }
            if ((i & 7u) == 3u && of[i] != 0.0f) ++nonZeroTsErrors;
            if ((i & 7u) == 5u && of[i] != 0.0f) ++nonZeroTpErrors;
          }
          context.verifiedFmaExactOps = exactBitMatch && nonZeroTsErrors >= 16u &&
                                        nonZeroTpErrors >= 16u &&
                                        preciseMs > 0.4 && preciseMs > fmaMs * 2.0;
        } catch (const blah2_vk_quarantine::GpuFenceTimeoutError&) {
          context.verifiedFmaExactOps = false;
          throw;
        } catch (...) {
          context.verifiedFmaExactOps = false;
        }
      }
    }
    startupTrace(allExact
      ? (context.verifiedFmaExactOps ? "hardware FMA probe verified=1 exact_fma_ops=1"
                                     : "hardware FMA probe verified=1 exact_fma_ops=0")
      : "hardware FMA probe verified=0 (Dekker fallback)");
  } catch (const blah2_vk_quarantine::GpuFenceTimeoutError&) {
    context.verifiedFma = false;
    context.verifiedFmaExactOps = false;
    throw;
  } catch (...) {
    context.verifiedFma = false;
    context.verifiedFmaExactOps = false;
  }
  return context.verifiedFma;
}
constexpr const char* multiplySource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Reference { vec2 ref[]; };
layout(binding=1) buffer Surveillance { vec2 surv[]; };
layout(push_constant) uniform Parameters { uint count; uint range; uint doppler; uint invRangeBits; int channels; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u;
  if (i >= p.count) return;
  vec2 b = ref[i];
  float invR = uintBitsToFloat(p.invRangeBits);
  uint chCount = uint(p.channels);
  for (uint c = 0u; c < chCount; ++c) {
    uint idx = c * p.count + i;
    vec2 a = surv[idx];
    surv[idx] = vec2(a.x * b.x + a.y * b.y, a.y * b.x - a.x * b.y) * invR;
  }
})glsl";
[[maybe_unused]] inline void appendMultiply(VkCommandBuffer cmd, Kernel& k, uint32_t channels,
    uint32_t range, uint32_t doppler) {
  if (!channels || !range || !doppler) return;
  const float invRange = 1.0f / float(range);
  uint32_t invBits = 0u;
  std::memcpy(&invBits, &invRange, sizeof(invBits));
  k.append(cmd, Push{range * doppler, range, doppler, invBits, int32_t(channels)});
}
constexpr const char* gatherSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Surveillance { vec2 surv[]; };
layout(binding=1) writeonly buffer Doppler { vec2 result[]; };
layout(push_constant) uniform Parameters { uint count; uint range; uint doppler; uint delays; int delayMin; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128;
  if (i >= p.count) return;
  uint channel = i / (p.delays * p.doppler);
  uint delay = (i / p.doppler) % p.delays, d = i % p.doppler;
  int lag = int(delay) + p.delayMin;
  uint bin = uint(lag < 0 ? int(p.range) + lag : lag);
  result[i] = surv[(channel * p.doppler + d) * p.range + bin];
})glsl";
// 16x16 shared-memory tiled transpose for coalesced range-bin reads and coalesced doppler writes.
constexpr const char* gatherTiledSource = R"glsl(#version 450
layout(local_size_x=16, local_size_y=16) in;
layout(binding=0) readonly buffer Surveillance { vec2 surv[]; };
layout(binding=1) writeonly buffer Doppler { vec2 result[]; };
layout(push_constant) uniform Parameters { uint count; uint range; uint doppler; uint delays; int delayMin; } p;
shared vec2 tile[16][17];
void main() {
  uint lx = gl_LocalInvocationID.x, ly = gl_LocalInvocationID.y;
  uint channel = gl_WorkGroupID.z;
  uint delayBase = gl_WorkGroupID.x * 16u;
  uint dopplerBase = gl_WorkGroupID.y * 16u;
  uint delay = delayBase + lx;
  uint d = dopplerBase + ly;
  if (delay < p.delays && d < p.doppler) {
    int lag = int(delay) + p.delayMin;
    uint bin = uint(lag < 0 ? int(p.range) + lag : lag);
    tile[ly][lx] = surv[(channel * p.doppler + d) * p.range + bin];
  }
  memoryBarrierShared();
  barrier();
  uint outD = dopplerBase + lx;
  uint outDelay = delayBase + ly;
  if (outDelay < p.delays && outD < p.doppler) {
    result[(channel * p.delays + outDelay) * p.doppler + outD] = tile[lx][ly];
  }
})glsl";
[[maybe_unused]] inline void appendGatherTiled(VkCommandBuffer cmd, Kernel& k, uint32_t channels,
    uint32_t range, uint32_t doppler, uint32_t delays, int32_t delayMin) {
  if (!channels || !doppler || !delays) return;
  Push push{channels * delays * doppler, range, doppler, delays, delayMin};
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.layout, 0, 1, &k.set, 0, nullptr);
  vkCmdPushConstants(cmd, k.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
  vkCmdDispatch(cmd, (delays + 15u) / 16u, (doppler + 15u) / 16u, channels);
}
void barrier(VkCommandBuffer command) {
  VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  memory.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  memory.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memory, 0, nullptr, 0, nullptr);
}
[[maybe_unused]] void computeBarrier(VkCommandBuffer command) {
  VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  memory.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  memory.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &memory, 0, nullptr, 0, nullptr);
}
#ifndef VECTORWARP_VULKAN_CONTEXT_ONLY_V1
// Single-pass shared-memory DIF/DIT Bluestein FFT for prime/non-smooth lengths
// where L = M * 2^K >= 2*N - 1 fits in workgroup shared memory (M in {1,3,5}, L <= 2048).
// Eliminates global work buffer, bit-reversal pass, 5x VRAM round-trips, and per-CPI HOST_WRITE barrier.
constexpr const char* bluesteinFusedSource = R"glsl(#version 450
layout(local_size_x=256) in;
layout(constant_id=0) const uint RADIX_M = 5u;
layout(constant_id=1) const uint LOG2_N2 = 8u;
layout(constant_id=2) const uint PADDED = 1280u;
layout(constant_id=3) const uint ZPAD_LEFT = 0u;
layout(constant_id=4) const uint ZPAD_RIGHT = 0u;
layout(binding=0) buffer Data { vec2 data[]; };
layout(binding=1) readonly buffer Chirp { vec2 chirp[]; };
layout(binding=2) readonly buffer Spectrum { vec2 spectrum[]; };
layout(binding=3) readonly buffer Twiddle { vec2 twiddle[]; };
layout(push_constant) uniform Parameters { uint count; uint n; uint padded; uint batches; int direction; } p;
shared vec2 sh[PADDED];
vec2 mulC(vec2 a, vec2 b) { return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
bool zeroPadded(uint j) { return ZPAD_RIGHT > ZPAD_LEFT && j >= ZPAD_LEFT && j < ZPAD_RIGHT; }
vec2 loadChirp(uint base, uint j, float dirSgn) {
  if (j >= p.n || (p.direction < 0 && zeroPadded(j))) return vec2(0.0);
  vec2 c = chirp[j]; c.y *= dirSgn;
  return mulC(data[base + j], c);
}
void storeChirp(uint base, uint j, vec2 v, float dirSgn) {
  if (j >= p.n || (p.direction > 0 && zeroPadded(j))) return;
  vec2 c = chirp[j]; c.y *= dirSgn;
  data[base + j] = mulC(v, c);
}
void main() {
  uint batch = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  if (batch >= p.batches) return;
  uint lane = gl_LocalInvocationID.x;
  uint base = batch * p.n;
  float dirSgn = p.direction > 0 ? -1.0 : 1.0;
  const uint N2 = 1u << LOG2_N2;
  // Step 1: Load + chirp + forward outer radix-M DIF
  for (uint j = lane; j < N2; j += 256u) {
    if (RADIX_M == 1u) {
      sh[j] = loadChirp(base, j, dirSgn);
    } else if (RADIX_M == 3u) {
      vec2 x0 = loadChirp(base, j, dirSgn);
      vec2 x1 = loadChirp(base, j + N2, dirSgn);
      vec2 x2 = loadChirp(base, j + 2u * N2, dirSgn);
      const float s3 = 0.8660254037844386;
      vec2 a12 = x1 + x2, d12 = x1 - x2;
      vec2 mid = x0 - 0.5 * a12;
      vec2 im = vec2(d12.y, -d12.x) * s3;
      sh[j]           = x0 + a12;
      sh[N2 + j]      = mulC(mid + im, twiddle[j]);
      sh[2u * N2 + j] = mulC(mid - im, twiddle[2u * j]);
    } else {
      vec2 x0 = loadChirp(base, j, dirSgn);
      vec2 x1 = loadChirp(base, j + N2, dirSgn);
      vec2 x2 = loadChirp(base, j + 2u * N2, dirSgn);
      vec2 x3 = loadChirp(base, j + 3u * N2, dirSgn);
      vec2 x4 = loadChirp(base, j + 4u * N2, dirSgn);
      const float c1 = 0.30901699437494745, s1 = 0.9510565162951535;
      const float c2 = -0.8090169943749474, s2 = 0.5877852522924731;
      vec2 t1 = x1 + x4, t2 = x2 + x3, t3 = x1 - x4, t4 = x2 - x3;
      vec2 r1 = x0 + c1 * t1 + c2 * t2;
      vec2 r2 = x0 + c2 * t1 + c1 * t2;
      vec2 i1 = vec2(s1 * t3.y + s2 * t4.y, -(s1 * t3.x + s2 * t4.x));
      vec2 i2 = vec2(s2 * t3.y - s1 * t4.y, -(s2 * t3.x - s1 * t4.x));
      sh[j]           = x0 + t1 + t2;
      sh[N2 + j]      = mulC(r1 + i1, twiddle[j]);
      sh[2u * N2 + j] = mulC(r2 + i2, twiddle[2u * j]);
      sh[3u * N2 + j] = mulC(r2 - i2, twiddle[3u * j]);
      sh[4u * N2 + j] = mulC(r1 - i1, twiddle[4u * j]);
    }
  }
  memoryBarrierShared(); barrier();
  // Step 2: Forward inner N2-pt radix-4 (+ optional radix-2) DIF
  uint rem = LOG2_N2;
  const uint bPerBlk = N2 >> 2u;
  const uint totalB4 = RADIX_M * bPerBlk;
  while (rem >= 2u) {
    rem -= 2u;
    uint stride = 1u << rem;
    uint step = PADDED >> (rem + 2u);
    for (uint b = lane; b < totalB4; b += 256u) {
      uint pIdx = b >> (LOG2_N2 - 2u);
      uint u = b & (bPerBlk - 1u);
      uint sub = u >> rem;
      uint j = u & (stride - 1u);
      uint i0 = pIdx * N2 + (sub << (rem + 2u)) + j;
      vec2 x0 = sh[i0], x1 = sh[i0 + stride], x2 = sh[i0 + 2u * stride], x3 = sh[i0 + 3u * stride];
      vec2 t0 = x0 + x2, t1 = x0 - x2;
      vec2 t2 = x1 + x3, t3 = x1 - x3;
      vec2 t3i = vec2(t3.y, -t3.x);
      uint twIdx = j * step;
      sh[i0]               = t0 + t2;
      sh[i0 + stride]      = mulC(t1 + t3i, twiddle[twIdx]);
      sh[i0 + 2u * stride] = mulC(t0 - t2,  twiddle[2u * twIdx]);
      sh[i0 + 3u * stride] = mulC(t1 - t3i, twiddle[3u * twIdx]);
    }
    memoryBarrierShared(); barrier();
  }
  if (rem == 1u) {
    uint totalB2 = PADDED >> 1u;
    for (uint b = lane; b < totalB2; b += 256u) {
      uint i0 = b << 1u;
      vec2 x0 = sh[i0], x1 = sh[i0 + 1u];
      sh[i0]      = x0 + x1;
      sh[i0 + 1u] = x0 - x1;
    }
    memoryBarrierShared(); barrier();
  }
  // Step 3: Pointwise multiply by DIF-permuted, 1/PADDED-scaled chirp spectrum
  uint specOff = p.direction > 0 ? PADDED : 0u;
  for (uint idx = lane; idx < PADDED; idx += 256u) {
    sh[idx] = mulC(sh[idx], spectrum[specOff + idx]);
  }
  memoryBarrierShared(); barrier();
  // Step 4: Inverse inner N2-pt radix-2 (if odd K) + radix-4 DIT
  uint cur = 0u;
  if ((LOG2_N2 & 1u) != 0u) {
    uint totalB2 = PADDED >> 1u;
    for (uint b = lane; b < totalB2; b += 256u) {
      uint i0 = b << 1u;
      vec2 x0 = sh[i0], x1 = sh[i0 + 1u];
      sh[i0]      = x0 + x1;
      sh[i0 + 1u] = x0 - x1;
    }
    memoryBarrierShared(); barrier();
    cur = 1u;
  }
  while (cur < LOG2_N2) {
    uint stride = 1u << cur;
    uint step = PADDED >> (cur + 2u);
    for (uint b = lane; b < totalB4; b += 256u) {
      uint pIdx = b >> (LOG2_N2 - 2u);
      uint u = b & (bPerBlk - 1u);
      uint sub = u >> cur;
      uint j = u & (stride - 1u);
      uint i0 = pIdx * N2 + (sub << (cur + 2u)) + j;
      uint twIdx = j * step;
      vec2 w1 = twiddle[twIdx]; w1.y = -w1.y;
      vec2 w2 = twiddle[2u * twIdx]; w2.y = -w2.y;
      vec2 w3 = twiddle[3u * twIdx]; w3.y = -w3.y;
      vec2 x0 = sh[i0];
      vec2 x1 = mulC(sh[i0 + stride], w1);
      vec2 x2 = mulC(sh[i0 + 2u * stride], w2);
      vec2 x3 = mulC(sh[i0 + 3u * stride], w3);
      vec2 t0 = x0 + x2, t1 = x0 - x2;
      vec2 t2 = x1 + x3, t3 = x1 - x3;
      vec2 t3i = vec2(-t3.y, t3.x);
      sh[i0]               = t0 + t2;
      sh[i0 + stride]      = t1 + t3i;
      sh[i0 + 2u * stride] = t0 - t2;
      sh[i0 + 3u * stride] = t1 - t3i;
    }
    memoryBarrierShared(); barrier();
    cur += 2u;
  }
  // Step 5: Inverse outer radix-M DIT + chirp finish + direct store
  for (uint j = lane; j < N2; j += 256u) {
    if (RADIX_M == 1u) {
      storeChirp(base, j, sh[j], dirSgn);
    } else if (RADIX_M == 3u) {
      vec2 w1 = twiddle[j]; w1.y = -w1.y;
      vec2 w2 = twiddle[2u * j]; w2.y = -w2.y;
      vec2 v0 = sh[j];
      vec2 v1 = mulC(sh[N2 + j], w1);
      vec2 v2 = mulC(sh[2u * N2 + j], w2);
      const float s3 = 0.8660254037844386;
      vec2 a12 = v1 + v2, d12 = v1 - v2;
      vec2 mid = v0 - 0.5 * a12;
      vec2 im = vec2(-d12.y, d12.x) * s3;
      storeChirp(base, j,           v0 + a12, dirSgn);
      storeChirp(base, j + N2,      mid + im, dirSgn);
      storeChirp(base, j + 2u * N2, mid - im, dirSgn);
    } else {
      vec2 w1 = twiddle[j]; w1.y = -w1.y;
      vec2 w2 = twiddle[2u * j]; w2.y = -w2.y;
      vec2 w3 = twiddle[3u * j]; w3.y = -w3.y;
      vec2 w4 = twiddle[4u * j]; w4.y = -w4.y;
      vec2 v0 = sh[j];
      vec2 v1 = mulC(sh[N2 + j], w1);
      vec2 v2 = mulC(sh[2u * N2 + j], w2);
      vec2 v3 = mulC(sh[3u * N2 + j], w3);
      vec2 v4 = mulC(sh[4u * N2 + j], w4);
      const float c1 = 0.30901699437494745, s1 = 0.9510565162951535;
      const float c2 = -0.8090169943749474, s2 = 0.5877852522924731;
      vec2 t1 = v1 + v4, t2 = v2 + v3, t3 = v1 - v4, t4 = v2 - v3;
      vec2 r1 = v0 + c1 * t1 + c2 * t2;
      vec2 r2 = v0 + c2 * t1 + c1 * t2;
      vec2 i1 = vec2(-(s1 * t3.y + s2 * t4.y), s1 * t3.x + s2 * t4.x);
      vec2 i2 = vec2(-(s2 * t3.y - s1 * t4.y), s2 * t3.x - s1 * t4.x);
      storeChirp(base, j,           v0 + t1 + t2, dirSgn);
      storeChirp(base, j + N2,      r1 + i1, dirSgn);
      storeChirp(base, j + 2u * N2, r2 + i2, dirSgn);
      storeChirp(base, j + 3u * N2, r2 - i2, dirSgn);
      storeChirp(base, j + 4u * N2, r1 - i1, dirSgn);
    }
  }
})glsl";
constexpr const char* chirpPrepareSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint ZPAD_LEFT = 0u;
layout(constant_id=1) const uint ZPAD_RIGHT = 0u;
layout(binding=0) readonly buffer Input { vec2 inputData[]; };
layout(binding=1) writeonly buffer Work { vec2 workData[]; };
layout(binding=2) readonly buffer Chirp { vec2 chirp[]; };
layout(push_constant) uniform Parameters { uint count; uint n; uint padded; uint batches; int direction; } p;
void main() {
  uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
  if(i>=p.count) return;
  uint j=i%p.padded;
  if(j>=p.n || (p.direction<0 && ZPAD_RIGHT>ZPAD_LEFT && j>=ZPAD_LEFT && j<ZPAD_RIGHT)) { workData[i]=vec2(0); return; }
  vec2 a=inputData[(i/p.padded)*p.n+j], b=chirp[j];
  if(p.direction>0) b.y=-b.y;
  workData[i]=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);
})glsl";
constexpr const char* chirpProductSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) buffer Work { vec2 workData[]; };
layout(binding=1) readonly buffer Spectrum { vec2 spectrum[]; };
layout(push_constant) uniform Parameters { uint count; uint n; uint padded; uint batches; int direction; } p;
void main() {
  uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
  if(i>=p.count) return;
  vec2 a=workData[i], b=spectrum[(p.direction>0?p.padded:0)+i%p.padded];
  workData[i]=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);
})glsl";
constexpr const char* chirpFinishSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint ZPAD_LEFT = 0u;
layout(constant_id=1) const uint ZPAD_RIGHT = 0u;
layout(binding=0) readonly buffer Work { vec2 workData[]; };
layout(binding=1) buffer Output { vec2 outputData[]; };
layout(binding=2) readonly buffer Chirp { vec2 chirp[]; };
layout(push_constant) uniform Parameters { uint count; uint n; uint padded; uint batches; int direction; } p;
void main() {
  uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
  if(i>=p.count) return;
  uint j=i%p.n;
  if(p.direction>0 && ZPAD_RIGHT>ZPAD_LEFT && j>=ZPAD_LEFT && j<ZPAD_RIGHT) return;
  vec2 a=workData[(i/p.n)*p.padded+j], b=chirp[j];
  if(p.direction>0) b.y=-b.y;
  outputData[i]=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);
})glsl";

struct NativePlan {
  struct OverlapInput {
    Buffer* raw;
    uint32_t blocks, channels, hop, stride;
  };
  Buffer* raw_ = nullptr;
  uint32_t hop_ = 0, lastStart_ = 0;
  Context& context_;
  VkFFTApplication app{};
  Buffer& buffer_;
  uint64_t planBytes_ = 0;
  bool forwardOnly_ = false;
  template <class Ctx>
  static auto retireApp(Ctx& ctx, VkFFTApplication& handle, int)
      -> decltype(ctx.quarantine.isTimedOut(), void()) {
    if (ctx.quarantine.isTimedOut()) {
      auto* deferred = new VkFFTApplication(handle);
      ctx.quarantine.retireDeferred(ctx.device, [deferred](VkDevice liveDevice) {
        VkDevice devCopy = liveDevice;
        deferred->configuration.device = &devCopy;
        deleteVkFFT(deferred);
        delete deferred;
      });
    } else {
      deleteVkFFT(&handle);
    }
  }
  template <class Ctx>
  static void retireApp(Ctx&, VkFFTApplication& handle, long) {
    deleteVkFFT(&handle);
  }
  NativePlan(Context& context, Buffer& buffer, uint32_t length, uint32_t batches,
      bool twiddleLut = false, bool fp64 = false,
      uint32_t zeroPadLeft = 0, uint32_t zeroPadRight = 0, uint32_t groupedBatch = 0,
      const OverlapInput* input = nullptr, bool forwardOnly = false)
    : context_(context), buffer_(buffer), planBytes_(uint64_t(length) * batches * (fp64 ? 16ull : 8ull)),
      forwardOnly_(forwardOnly || input != nullptr) {
    VkFFTConfiguration config{};
    config.FFTdim = 1; config.size[0] = length; config.numberBatches = batches;
    config.doublePrecision = fp64 ? 1 : 0;
    if (twiddleLut) config.useLUT = 1;
#ifdef VKFFT_BACKEND
    if (forwardOnly) config.makeForwardPlanOnly = 1;
    config.groupedBatch[0] = groupedBatch;
    if (input) {
      const auto& a = *input;
      if (!a.raw || a.raw == &buffer || !a.channels || !a.blocks || !a.hop ||
          a.hop > length || uint64_t(a.blocks) * a.channels != batches ||
          uint64_t(a.blocks - 1) * a.hop + length > a.stride ||
          a.stride > a.raw->bytes / 8 / a.channels || planBytes_ > buffer.bytes ||
          fp64 || zeroPadRight || zeroPadLeft)
        throw std::invalid_argument("Invalid overlapped FFT input");
      raw_ = a.raw;
      hop_ = a.hop;
      lastStart_ = a.stride - length - (a.blocks - 1) * a.hop;
      // Window b is a batch, channel c is an untransformed axis.
      // Read c*stride + b*hop + j, write (c*blocks + b)*length + j.
      // Putting blocks on an omitted FFT axis can change VkFFT's choice
      // of twiddles for some batch counts. Only channels belong there.
      // Strides count complex elements, launch offsets count bytes.
      config.FFTdim = 2;
      config.size[1] = a.channels;
      config.omitDimension[1] = 1;
      config.numberBatches = a.blocks;
      config.makeForwardPlanOnly = 1;
      config.isInputFormatted = 1;
      config.inputBufferSize = &raw_->bytes;
      config.inputBufferStride[0] = a.stride;
      config.inputBufferStride[1] = a.hop;
      config.bufferStride[0] = uint64_t(length) * a.blocks;
      config.bufferStride[1] = length;
      config.specifyOffsetsAtLaunch = 1;
    }
    if (zeroPadRight > zeroPadLeft && zeroPadRight <= length) {
      config.performZeropadding[0] = 1;
      config.fft_zeropad_left[0] = zeroPadLeft;
      config.fft_zeropad_right[0] = zeroPadRight;
    }
#else
    if (input) throw std::invalid_argument("Overlapped input requires VkFFT");
    (void)groupedBatch; (void)zeroPadLeft; (void)zeroPadRight;
#endif
    config.device = &context.device; config.queue = &context.queue;
    config.fence = &context.fence; config.commandPool = &context.pool;
    config.physicalDevice = &context.candidate.physical;
    config.bufferSize = &buffer.bytes;
    config.isCompilerInitialized = 1;
    startupTrace(("VkFFT plan begin length=" + std::to_string(length) + " batches=" + std::to_string(batches)).c_str());
    const auto result = initializeVkFFT(&app, config);
    startupTrace(("VkFFT plan complete result=" + std::to_string(result)).c_str());
    if (result != VKFFT_SUCCESS) { deleteVkFFT(&app); checkFft(result); }
  }
#ifdef VKFFT_BACKEND
  void appendOverlap(VkCommandBuffer command, uint32_t firstBlock) {
    const uint64_t start = uint64_t(firstBlock) * hop_;
    if (!raw_ || start > lastStart_) throw std::invalid_argument("Overlapped FFT exceeds channel");
    VkFFTLaunchParams params{};
    params.commandBuffer = &command;
    params.buffer = &buffer_.handle;
    params.inputBuffer = &raw_->handle;
    params.inputBufferOffset = start * 8;
    checkFft(VkFFTAppend(&app, -1, &params));
  }
#endif
  ~NativePlan() { retireApp(context_, app, 0); }
  static bool sameSchedule(const NativePlan& a, const NativePlan& b, bool checkInverse = false) {
#ifdef VKFFT_BACKEND
    const auto& cfgA = a.app.configuration;
    const auto& cfgB = b.app.configuration;
    if (cfgA.FFTdim != cfgB.FFTdim || cfgA.size[0] != cfgB.size[0] ||
        cfgA.doublePrecision != cfgB.doublePrecision ||
        cfgA.normalize != cfgB.normalize ||
        cfgA.useLUT != cfgB.useLUT || cfgA.useLUT_4step != cfgB.useLUT_4step ||
        cfgA.allocateTempBuffer != cfgB.allocateTempBuffer ||
        a.app.useBluesteinFFT[0] != b.app.useBluesteinFFT[0]) {
      return false;
    }
    const auto samePlan = [](const VkFFTPlan* pA, const VkFFTPlan* pB) -> bool {
      if (!pA || !pB) return false;
      if (pA->numAxisUploads[0] != pB->numAxisUploads[0] || pA->numAxisUploads[0] > 4u) return false;
      for (uint64_t u = 0; u < pA->numAxisUploads[0]; ++u) {
        if (pA->axisSplit[0][u] != pB->axisSplit[0][u]) return false;
        const auto& scA = pA->axes[0][u].specializationConstants;
        const auto& scB = pB->axes[0][u].specializationConstants;
        if (scA.LUT != scB.LUT || scA.LUT_4step != scB.LUT_4step ||
            scA.normalize != scB.normalize ||
            scA.numStages != scB.numStages || scA.numStages < 0 || scA.numStages > 33) {
          return false;
        }
        for (int s = 0; s < scA.numStages; ++s) {
          if (scA.stageRadix[s] != scB.stageRadix[s]) return false;
        }
      }
      return true;
    };
    if (!samePlan(a.app.localFFTPlan, b.app.localFFTPlan)) return false;
    if (checkInverse && !samePlan(a.app.localFFTPlan_inverse, b.app.localFFTPlan_inverse)) return false;
    return true;
#else
    (void)a; (void)b; (void)checkInverse;
    return true;
#endif
  }
  void append(VkCommandBuffer command, Buffer& target, int direction) {
    if (raw_) throw std::logic_error("Overlapped FFT needs an explicit window offset");
    if (forwardOnly_ && direction > 0) throw std::logic_error("Inverse FFT requested on forward-only NativePlan");
    if (target.bytes < planBytes_) throw std::invalid_argument("VkFFT target buffer smaller than plan");
    VkFFTLaunchParams params{}; params.commandBuffer = &command;
    params.buffer = &target.handle;
    checkFft(VkFFTAppend(&app, direction, &params));
  }
  void append(VkCommandBuffer command, int direction) { append(command, buffer_, direction); }
};
// Express Bluestein explicitly using a single-pass shared-memory DIF/DIT GPU
// FFT when L = M * 2^K <= 2048 fits in shared memory (used on all platforms for
// small prime lengths such as 601-bin Doppler, and on MoltenVK portability devices
// with smooth VkFFT multi-pass fallback for larger primes). Static chirp/spectrum/
// twiddle tables are uploaded once to DEVICE_LOCAL memory.
struct PortablePrimePlan {
  uint32_t length_, batches_, padded_ = 0;
  bool fusedMode_ = false;
  std::unique_ptr<Buffer> work_, chirp_, spectrum_, twiddle_;
  std::unique_ptr<NativePlan> fft_;
  std::unique_ptr<Kernel> fused_, prepare_, product_, finish_;
  static bool selectFusedShape(uint32_t length, uint32_t maxShmemBytes,
      uint32_t& outM, uint32_t& outK, uint32_t& outL) {
    const uint64_t need = 2ULL * length - 1ULL;
    uint32_t bestL = UINT32_MAX, bestM = 0, bestK = 0;
    for (uint32_t m : {1u, 3u, 5u}) {
      for (uint32_t k = 6u; k <= 11u; ++k) {
        const uint64_t l = uint64_t(m) << k;
        if (l >= need && l <= 2048u && l * 8u <= maxShmemBytes && l < bestL) {
          bestL = uint32_t(l); bestM = m; bestK = k;
        }
      }
    }
    if (bestL == UINT32_MAX) return false;
    outM = bestM; outK = bestK; outL = bestL;
    return true;
  }
  static uint32_t difPermIndex(uint32_t idx, uint32_t kBits) {
    uint32_t q = 0u, shift = 0u, rem = kBits;
    while (rem >= 2u) {
      q |= (((idx >> (rem - 2u)) & 3u) << shift);
      shift += 2u; rem -= 2u;
    }
    if (rem == 1u) q |= ((idx & 1u) << shift);
    return q;
  }
  static std::unique_ptr<Buffer> uploadStaticDevice(Context& context, const void* src, uint64_t bytes) {
    auto dst = std::make_unique<Buffer>(context, bytes, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = context.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(context.device, &ai, &cb), "prime constant upload alloc");
    std::unique_ptr<Buffer> staging;
    try {
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      check(vkBeginCommandBuffer(cb, &bi), "prime constant upload begin");
      if (bytes <= 65536u && (bytes & 3u) == 0u) {
        vkCmdUpdateBuffer(cb, dst->handle, 0, bytes, src);
      } else {
        staging = std::make_unique<Buffer>(context, bytes, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        std::memcpy(staging->mapped, src, size_t(bytes));
        staging->flush(0, bytes);
        VkBufferCopy cp{0, 0, bytes};
        vkCmdCopyBuffer(cb, staging->handle, dst->handle, 1, &cp);
      }
      VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 1, &mb, 0, nullptr, 0, nullptr);
      check(vkEndCommandBuffer(cb), "prime constant upload end");
      VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.commandBufferCount = 1; si.pCommandBuffers = &cb;
      ensureContextNotTimedOut(context, "prime constant upload submit");
      check(vkQueueSubmit(context.queue, 1, &si, context.fence), "prime constant upload submit");
      checkFenceWait(context, context.fence, waitFenceBounded(context, context.fence, "prime constant upload fence"), "prime constant upload fence");
      check(vkResetFences(context.device, 1, &context.fence), "prime constant upload reset");
    } catch (...) {
      context.quarantine.retireCommandBuffer(context.device, context.pool, cb);
      throw;
    }
    context.quarantine.retireCommandBuffer(context.device, context.pool, cb);
    return dst;
  }
  PortablePrimePlan(Context& context, Buffer& buffer, uint32_t length, uint32_t batches,
      uint32_t zeroPadLeft = 0, uint32_t zeroPadRight = 0)
    : length_(length), batches_(batches) {
    const auto& lim = context.candidate.properties.limits;
    uint32_t mRadix = 0u, kBits = 0u, fusedL = 0u;
    const bool canFuse = lim.maxComputeWorkGroupInvocations >= 256u &&
      lim.maxComputeWorkGroupSize[0] >= 256u &&
      selectFusedShape(length, lim.maxComputeSharedMemorySize, mRadix, kBits, fusedL);
    padded_ = canFuse ? fusedL : gpu_memory::nextSmooth(2ULL * length - 1);
    const uint64_t elements = uint64_t(padded_) * batches;
    if (!padded_ || (!canFuse && (elements > UINT32_MAX / 2 ||
        elements * sizeof(std::complex<float>) > lim.maxStorageBufferRange)))
      throw std::runtime_error(std::string("GPU prime FFT capacity is too small; ") + memoryFailureAction);
    std::vector<std::complex<double>> chirps(length), input(padded_), output(padded_);
    std::vector<std::complex<float>> chirpHost(length), spectrumHost(2u * padded_);
    const double pi = std::acos(-1.);
    for (uint32_t i = 0; i < length; ++i) {
      // Reduce the integer phase before conversion to avoid large-angle error.
      const uint64_t phase = uint64_t(i) * i % (2ULL * length);
      chirps[i] = std::polar(1., -pi * double(phase) / length);
      chirpHost[i] = static_cast<std::complex<float>>(chirps[i]);
    }
    const double invPadded = 1.0 / double(padded_);
    auto plan = clutter_refinement::makePlan(padded_, input.data(), output.data(), FFTW_FORWARD);
    for (unsigned inverse = 0; inverse < 2; ++inverse) {
      std::fill(input.begin(), input.end(), std::complex<double>{}); input[0] = 1.;
      for (uint32_t i = 1; i < length; ++i)
        input[i] = input[padded_ - i] = inverse ? chirps[i] : std::conj(chirps[i]);
      fftw_execute(plan.get());
      if (canFuse) {
        const uint32_t n2 = 1u << kBits;
        for (uint32_t p = 0; p < mRadix; ++p)
          for (uint32_t idx = 0; idx < n2; ++idx) {
            const uint32_t m = difPermIndex(idx, kBits) * mRadix + p;
            spectrumHost[inverse * padded_ + p * n2 + idx] =
              static_cast<std::complex<float>>(output[m] * invPadded);
          }
      } else {
        for (uint32_t i = 0; i < padded_; ++i)
          spectrumHost[inverse * padded_ + i] = static_cast<std::complex<float>>(output[i] * invPadded);
      }
    }
    plan.reset();
    chirp_ = uploadStaticDevice(context, chirpHost.data(), uint64_t(length) * 8);
    spectrum_ = uploadStaticDevice(context, spectrumHost.data(), uint64_t(padded_) * 16);
    const bool zpad = zeroPadRight > zeroPadLeft && zeroPadRight <= length;
    const uint32_t zpLeft = zpad ? zeroPadLeft : 0u;
    const uint32_t zpRight = zpad ? zeroPadRight : 0u;
    if (canFuse) {
      std::vector<std::complex<float>> twHost(padded_);
      for (uint32_t k = 0; k < padded_; ++k)
        twHost[k] = static_cast<std::complex<float>>(std::polar(1., -2.0 * pi * double(k) / double(padded_)));
      twiddle_ = uploadStaticDevice(context, twHost.data(), uint64_t(padded_) * 8);
      const std::array<VkSpecializationMapEntry, 5> entries{{{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}, {4, 16, 4}}};
      const std::array<uint32_t, 5> values{mRadix, kBits, padded_, zpLeft, zpRight};
      const VkSpecializationInfo spec{5u, entries.data(), sizeof(values), values.data()};
      fused_ = std::make_unique<Kernel>(context, bluesteinFusedSource,
        std::vector<Buffer*>{&buffer, chirp_.get(), spectrum_.get(), twiddle_.get()},
        sizeof(Push), &spec);
      fusedMode_ = true;
      startupTrace(("portable single-pass prime FFT length=" + std::to_string(length) +
        " padded=" + std::to_string(padded_) + " M=" + std::to_string(mRadix)).c_str());
    } else {
      work_ = std::make_unique<Buffer>(context, elements * 8, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      fft_ = std::make_unique<NativePlan>(context, *work_, padded_, batches, true);
      const std::array<VkSpecializationMapEntry, 2> zpEntries{{{0, 0, 4}, {1, 4, 4}}};
      const std::array<uint32_t, 2> zpValues{zpLeft, zpRight};
      const VkSpecializationInfo zpSpec{2u, zpEntries.data(), sizeof(zpValues), zpValues.data()};
      prepare_ = std::make_unique<Kernel>(context, chirpPrepareSource,
        std::vector<Buffer*>{&buffer, work_.get(), chirp_.get()}, sizeof(Push), &zpSpec);
      product_ = std::make_unique<Kernel>(context, chirpProductSource,
        std::vector<Buffer*>{work_.get(), spectrum_.get()});
      finish_ = std::make_unique<Kernel>(context, chirpFinishSource,
        std::vector<Buffer*>{work_.get(), &buffer, chirp_.get()}, sizeof(Push), &zpSpec);
      startupTrace(("portable prime FFT length=" + std::to_string(length) +
        " convolution=" + std::to_string(padded_)).c_str());
    }
  }
  void append(VkCommandBuffer command, int direction) {
    if (fusedMode_) {
      Push push{batches_ * 256u, length_, padded_, batches_, direction};
      fused_->append(command, push, 256u);
      return;
    }
    Push push{padded_ * batches_, length_, padded_, batches_, direction};
    prepare_->append(command, push); computeBarrier(command);
    fft_->append(command, -1); computeBarrier(command);
    product_->append(command, push); computeBarrier(command);
    fft_->append(command, 1); computeBarrier(command);
    push.count = length_ * batches_;
    finish_->append(command, push);
  }
};
struct Plan {
  std::unique_ptr<NativePlan> native_;
  std::unique_ptr<PortablePrimePlan> portable_;
  Plan(Context& context,Buffer& buffer,uint32_t length,uint32_t batches,
      bool twiddleLut=false,uint32_t zeroPadLeft=0,uint32_t zeroPadRight=0) {
    uint32_t rest=length;
    for (uint32_t radix:{2u,3u,5u,7u,11u,13u}) while(rest%radix==0) rest/=radix;
    if (rest!=1) {
      const auto& lim = context.candidate.properties.limits;
      uint32_t m=0, k=0, l=0;
      const bool canFuse = lim.maxComputeWorkGroupInvocations >= 256u &&
        lim.maxComputeWorkGroupSize[0] >= 256u &&
        PortablePrimePlan::selectFusedShape(length, lim.maxComputeSharedMemorySize, m, k, l);
      if (context.portability || canFuse) {
        portable_=std::make_unique<PortablePrimePlan>(context,buffer,length,batches,zeroPadLeft,zeroPadRight);
        return;
      }
    }
    native_=std::make_unique<NativePlan>(context,buffer,length,batches,twiddleLut,false,zeroPadLeft,zeroPadRight);
  }
  static bool sameSchedule(const Plan& a, const Plan& b, bool checkInverse = false) {
    return a.native_ && b.native_ && NativePlan::sameSchedule(*a.native_, *b.native_, checkInverse);
  }
  void append(VkCommandBuffer command,Buffer& target,int direction) {
    if (portable_) { portable_->append(command,direction); return; }
    native_->append(command,target,direction);
  }
  void append(VkCommandBuffer command,int direction) {
    if (portable_) { portable_->append(command,direction); return; }
    native_->append(command,direction);
  }
};
constexpr const char* clutterProductsSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Reference { vec2 ref[]; };
layout(binding=1) readonly buffer Surveillance { vec2 surv[]; };
layout(binding=2) writeonly buffer Cross { vec2 crosscorr[]; };
layout(push_constant) uniform Parameters { uint count; uint samples; uint channels; uint unused; int unused2; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128;
  if (i >= p.count) return;
  vec2 x = ref[p.channels == 1u ? i : (i % p.samples)], y = surv[i];
  crosscorr[i] = vec2(y.x*x.x+y.y*x.y, y.y*x.x-y.x*x.y);
})glsl";
constexpr const char* clutterProductsInPlaceSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Reference { vec2 ref[]; };
layout(binding=1) buffer Surveillance { vec2 surv[]; };
layout(push_constant) uniform Parameters { uint count; uint samples; uint channels; uint unused; int unused2; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128;
  if (i >= p.count) return;
  vec2 x = ref[p.channels == 1u ? i : (i % p.samples)], y = surv[i];
  surv[i] = vec2(y.x*x.x+y.y*x.y, y.y*x.x-y.x*x.y);
})glsl";
constexpr const char* clutterMultiplySource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Reference { vec2 ref[]; };
layout(binding=1) readonly buffer Weights { vec2 weights[]; };
layout(binding=2) writeonly buffer Filtered { vec2 filtered[]; };
layout(push_constant) uniform Parameters { uint count; uint fftLength; uint channels; uint unused; int unused2; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128;
  if (i >= p.count) return;
  vec2 a = ref[p.channels == 1u ? i : (i % p.fftLength)], b = weights[i];
  filtered[i] = vec2(a.x*b.x-a.y*b.y, a.x*b.y+a.y*b.x);
})glsl";
constexpr const char* clutterNormalizeSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Filtered { vec2 filtered[]; };
layout(binding=1) writeonly buffer Estimate { vec2 estimate[]; };
layout(push_constant) uniform Parameters { uint count; uint samples; uint fftLength; uint invFftBits; int unused2; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128;
  if (i >= p.count) return;
  uint channel = i / p.samples, sampleIndex = i - channel * p.samples;
  float inv = p.invFftBits != 0u ? uintBitsToFloat(p.invFftBits) : (1.0 / float(p.fftLength));
  estimate[i] = filtered[channel * p.fftLength + sampleIndex] * inv;
})glsl";
#endif
