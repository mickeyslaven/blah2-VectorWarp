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
#include <atomic>
#include "CafScratchClock.private.h"
inline uint64_t nextGpuBufferId() noexcept {
  static std::atomic<uint64_t> sequence{1};
  return sequence.fetch_add(1, std::memory_order_relaxed);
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
  uint32_t heap = UINT32_MAX;
  Buffer(Context& ctx, uint64_t size, VkMemoryPropertyFlags required,
      VkMemoryPropertyFlags preferred = 0) : context(ctx), bytes(size) {
    caf_scratch_clock::Event timing(true,allocationBytes);
    try {
      VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      info.size = size;
      info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      check(vkCreateBuffer(ctx.device, &info, nullptr, &handle), "buffer allocation");
      VkMemoryRequirements requirements{};
      vkGetBufferMemoryRequirements(ctx.device, handle, &requirements);
      const auto view = memoryProperties(ctx.candidate.physical);
      const uint32_t type = gpu_memory::chooseType(requirements.memoryTypeBits,
        required, preferred, view);
      if (type == gpu_memory::noType)
        throw std::runtime_error(std::string("GPU has no suitable memory; ") + memoryFailureAction);
      this->properties = view.types[type].flags;
      heap = view.types[type].heap;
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
    if (mapped) vkUnmapMemory(context.device, memory);
    if (handle) vkDestroyBuffer(context.device, handle, nullptr);
    if (memory) budgetFreeMemory(context.device, memory, nullptr);
  }
  // Check the selected Vulkan memory type for every hot strict-path binding.
  void requireDeviceLocal(const char* role) const {
    if (!(properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      throw std::runtime_error(std::string("Resident buffer selected a nondevice heap: ")+role);
  }
  ~Buffer() { release(); }
};

[[maybe_unused]] inline bool ensureVerifiedFma(Context& context);
struct Push { uint32_t count, range, doppler, delays;
int32_t delayMin; };
struct Kernel {
  Context& context;
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  std::vector<VkDescriptorSet> sets;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkShaderModule shader = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  uint32_t pushBytes=sizeof(Push), bindingCount=0;
  bool fmaEnabled = false;
  Kernel(Context& ctx, const char* source, const std::vector<Buffer*>& buffers,
      uint32_t requestedPushBytes=sizeof(Push), const VkSpecializationInfo* specialization=nullptr,
      uint32_t descriptorSlots=1u)
      : context(ctx),pushBytes(requestedPushBytes),bindingCount(uint32_t(buffers.size())) {
    if(!pushBytes||pushBytes>128||pushBytes%4||!descriptorSlots)throw std::invalid_argument("GPU push constant shape invalid");
    try {
      const bool hasFloatFloat = float_float::usesFloatFloat(source);
      const bool useFma = hasFloatFloat && ensureVerifiedFma(ctx);
      if (!useFma && source && std::strstr(source, "#define FF_USE_FMA") != nullptr)
        throw std::logic_error("FF_USE_FMA enabled without verified GPU FMA probe");
      const bool useExactOps = useFma && ctx.verifiedFmaExactOps;
      const std::string effectiveSource = useFma ? float_float::withFma(source, true, useExactOps) : std::string();
      fmaEnabled = useFma;
      glslang_input_t input{};
      input.language = GLSLANG_SOURCE_GLSL;
      input.stage = GLSLANG_STAGE_COMPUTE;
      input.client = GLSLANG_CLIENT_VULKAN;
      input.client_version = GLSLANG_TARGET_VULKAN_1_0;
      input.target_language = GLSLANG_TARGET_SPV;
      input.target_language_version = GLSLANG_TARGET_SPV_1_0;
      input.code = useFma ? effectiveSource.c_str() : source;
      input.default_version = 450;
      input.default_profile = GLSLANG_NO_PROFILE;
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
      const auto patchedCode = float_float::decorateFmaNoContraction(rawCode, words);
      VkShaderModuleCreateInfo shaderInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      shaderInfo.codeSize = (patchedCode.empty() ? words : patchedCode.size()) * sizeof(uint32_t);
      shaderInfo.pCode = patchedCode.empty() ? rawCode : patchedCode.data();
      check(vkCreateShaderModule(ctx.device, &shaderInfo, nullptr, &shader), "shader creation");
      std::vector<VkDescriptorSetLayoutBinding> bindings(buffers.size());
      for (uint32_t i = 0; i < buffers.size(); ++i)
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      setInfo.bindingCount = bindings.size();
      setInfo.pBindings = bindings.data();
      check(vkCreateDescriptorSetLayout(ctx.device, &setInfo, nullptr, &setLayout), "descriptor layout");
      VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
      VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layoutInfo.setLayoutCount = 1;
      layoutInfo.pSetLayouts = &setLayout;
      layoutInfo.pushConstantRangeCount = 1;
      layoutInfo.pPushConstantRanges = &range;
      check(vkCreatePipelineLayout(ctx.device, &layoutInfo, nullptr, &layout), "pipeline layout");
      VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      pipelineInfo.layout = layout;
      pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      pipelineInfo.stage.module = shader;
      pipelineInfo.stage.pName = "main";
      pipelineInfo.stage.pSpecializationInfo = specialization;
      check(vkCreateComputePipelines(ctx.device, ctx.pipelineCache, 1, &pipelineInfo, nullptr, &pipeline), "compute pipeline");
      VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, uint32_t(buffers.size()) * descriptorSlots};
      VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      poolInfo.maxSets = descriptorSlots;
      poolInfo.poolSizeCount = 1;
      poolInfo.pPoolSizes = &poolSize;
      check(vkCreateDescriptorPool(ctx.device, &poolInfo, nullptr, &pool), "descriptor pool");
      std::vector<VkDescriptorSetLayout> layouts(descriptorSlots, setLayout);
      sets.resize(descriptorSlots, VK_NULL_HANDLE);
      VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      allocation.descriptorPool = pool;
      allocation.descriptorSetCount = descriptorSlots;
      allocation.pSetLayouts = layouts.data();
      check(vkAllocateDescriptorSets(ctx.device, &allocation, sets.data()), "descriptor allocation");
      set = sets[0];
      for (uint32_t slot = 0; slot < descriptorSlots; ++slot) bindBuffersSlot(slot, buffers);
    } catch (...) { release();
    throw; }
  }
  // Rebind only after prior submissions have completed. The pipeline and shader
  // remain cached when a stateless capability changes its buffer geometry.
  void bindBuffersSlot(uint32_t slot, const std::vector<Buffer*>& buffers) {
    if (slot >= sets.size()) throw std::out_of_range("GPU descriptor slot out of range");
    if (buffers.size() != bindingCount) throw std::invalid_argument("GPU descriptor count differs");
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
    if (pipeline) vkDestroyPipeline(context.device, pipeline, nullptr);
    if (shader) vkDestroyShaderModule(context.device, shader, nullptr);
    if (layout) vkDestroyPipelineLayout(context.device, layout, nullptr);
    if (pool) vkDestroyDescriptorPool(context.device, pool, nullptr);
    if (setLayout) vkDestroyDescriptorSetLayout(context.device, setLayout, nullptr);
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
  template<class T>void appendWide(VkCommandBuffer command,const T& push,uint32_t count){
    static_assert(std::is_trivially_copyable<T>::value,"GPU push constants must be trivial");
    if(sizeof(T)!=pushBytes)throw std::logic_error("GPU push constant ABI differs");
    vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
    vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&set,0,nullptr);
    vkCmdPushConstants(command,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(T),&push);
    const uint32_t groups=(count+127)/128,x=std::min(groups,65535u);
    if(groups)vkCmdDispatch(command,x,(groups+x-1)/x,1);
  }
};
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
      check(vkQueueSubmit(context.queue, 1, &si, context.fence), "FMA probe submit");
      check(vkWaitForFences(context.device, 1, &context.fence, VK_TRUE, UINT64_MAX), "FMA probe wait");
      check(vkResetFences(context.device, 1, &context.fence), "FMA probe fence reset");
    } catch (...) {
      vkFreeCommandBuffers(context.device, context.pool, 1, &cmd);
      throw;
    }
    vkFreeCommandBuffers(context.device, context.pool, 1, &cmd);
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
                check(vkQueueSubmit(context.queue, 1, &si, context.fence), "exact-ops probe submit");
                check(vkWaitForFences(context.device, 1, &context.fence, VK_TRUE, UINT64_MAX), "exact-ops probe wait");
                check(vkResetFences(context.device, 1, &context.fence), "exact-ops probe reset");
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (pass > 0 && ms < bestMs) bestMs = ms;
              }
            } catch (...) {
              vkFreeCommandBuffers(context.device, context.pool, 1, &c);
              throw;
            }
            vkFreeCommandBuffers(context.device, context.pool, 1, &c);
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
        } catch (...) {
          context.verifiedFmaExactOps = false;
        }
      }
    }
    startupTrace(allExact
      ? (context.verifiedFmaExactOps ? "hardware FMA probe verified=1 exact_fma_ops=1"
                                     : "hardware FMA probe verified=1 exact_fma_ops=0")
      : "hardware FMA probe verified=0 (Dekker fallback)");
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
layout(push_constant) uniform Parameters { uint count; uint range; uint doppler; uint delays; int delayMin; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128;
  if (i >= p.count) return;
  vec2 a = surv[i], b = ref[i % (p.range * p.doppler)];
  surv[i] = vec2(a.x*b.x+a.y*b.y, a.y*b.x-a.x*b.y) / float(p.range);
})glsl";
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
#ifdef __APPLE__
constexpr const char* chirpPrepareSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Input { vec2 inputData[]; };
layout(binding=1) writeonly buffer Work { vec2 workData[]; };
layout(binding=2) readonly buffer Chirp { vec2 chirp[]; };
layout(push_constant) uniform Parameters { uint count; uint n; uint padded; uint batches; int direction; } p;
void main() {
  uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
  if(i>=p.count) return;
  uint j=i%p.padded;
  if(j>=p.n) { workData[i]=vec2(0); return; }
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
layout(binding=0) readonly buffer Work { vec2 workData[]; };
layout(binding=1) writeonly buffer Output { vec2 outputData[]; };
layout(binding=2) readonly buffer Chirp { vec2 chirp[]; };
layout(push_constant) uniform Parameters { uint count; uint n; uint padded; uint batches; int direction; } p;
void main() {
  uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
  if(i>=p.count) return;
  uint j=i%p.n;
  vec2 a=workData[(i/p.n)*p.padded+j], b=chirp[j];
  if(p.direction>0) b.y=-b.y;
  outputData[i]=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x)/float(p.padded);
})glsl";

#endif // __APPLE__

struct NativePlan {
  VkFFTApplication app{};
  Buffer& buffer_;
  uint64_t bufferSize_ = 0;
  NativePlan(Context& context, Buffer& buffer, uint32_t length, uint32_t batches,
      bool twiddleLut = false, bool fp64 = false)
    : buffer_(buffer), bufferSize_(uint64_t(length) * batches * (fp64 ? 16ull : 8ull)) {
    if (bufferSize_ > buffer.bytes) bufferSize_ = buffer.bytes;
    VkFFTConfiguration config{};
    config.FFTdim = 1; config.size[0] = length; config.numberBatches = batches;
    config.doublePrecision = fp64 ? 1 : 0;
    if (twiddleLut) config.useLUT = 1;
    config.device = &context.device; config.queue = &context.queue;
    config.fence = &context.fence; config.commandPool = &context.pool;
    config.physicalDevice = &context.candidate.physical;
    config.bufferSize = &bufferSize_;
    config.isCompilerInitialized = 1;
    startupTrace(("VkFFT plan begin length=" + std::to_string(length) + " batches=" + std::to_string(batches)).c_str());
    const auto result = initializeVkFFT(&app, config);
    startupTrace(("VkFFT plan complete result=" + std::to_string(result)).c_str());
    if (result != VKFFT_SUCCESS) { deleteVkFFT(&app); checkFft(result); }
  }
  ~NativePlan() { deleteVkFFT(&app); }
  void append(VkCommandBuffer command, Buffer& target, int direction) {
    if (target.bytes < bufferSize_) throw std::invalid_argument("VkFFT target buffer smaller than plan");
    VkFFTLaunchParams params{}; params.commandBuffer = &command;
    params.buffer = &target.handle;
    checkFft(VkFFTAppend(&app, direction, &params));
  }
  void append(VkCommandBuffer command, int direction) { append(command, buffer_, direction); }
};
#ifdef __APPLE__
// Native VkFFT prime plans were intermittently incorrect through MoltenVK.
// Express Bluestein explicitly using smooth-length GPU FFTs. Only constant
// chirp spectra are generated in FP64 on the CPU at setup. The separate
// clutter baseline also uses CPU FFTW; ambiguity frame transforms stay on GPU.
struct PortablePrimePlan {
  uint32_t length_, batches_, padded_;
  std::unique_ptr<Buffer> work_, chirp_, spectrum_;
  std::unique_ptr<NativePlan> fft_;
  std::unique_ptr<Kernel> prepare_, product_, finish_;
  PortablePrimePlan(Context& context, Buffer& buffer, uint32_t length, uint32_t batches)
    : length_(length), batches_(batches), padded_(gpu_memory::nextSmooth(2ULL*length-1)) {
    const uint64_t elements=uint64_t(padded_)*batches;
    if (!padded_ || elements>UINT32_MAX/2 ||
        elements*sizeof(std::complex<float>)>context.candidate.properties.limits.maxStorageBufferRange)
      throw std::runtime_error(std::string("GPU prime FFT capacity is too small; ") + memoryFailureAction);
    work_=std::make_unique<Buffer>(context,elements*8,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const auto preferred=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    chirp_=std::make_unique<Buffer>(context,uint64_t(length)*8,host,preferred);
    spectrum_=std::make_unique<Buffer>(context,uint64_t(padded_)*16,host,preferred);
    std::vector<std::complex<double>> chirps(length), input(padded_), output(padded_);
    auto* chirp=static_cast<std::complex<float>*>(chirp_->mapped);
    auto* spectrum=static_cast<std::complex<float>*>(spectrum_->mapped);
    const double pi=std::acos(-1.);
    for (uint32_t i=0;i<length;++i) {
      // Reduce the integer phase before conversion to avoid large-angle error.
      const uint64_t phase=uint64_t(i)*i%(2ULL*length);
      chirps[i]=std::polar(1.,-pi*double(phase)/length);
      chirp[i]=static_cast<std::complex<float>>(chirps[i]);
    }
    auto plan=clutter_refinement::makePlan(padded_,input.data(),output.data(),FFTW_FORWARD);
    for (unsigned inverse=0;inverse<2;++inverse) {
      std::fill(input.begin(),input.end(),std::complex<double>{}); input[0]=1.;
      for (uint32_t i=1;i<length;++i)
        input[i]=input[padded_-i]=inverse?chirps[i]:std::conj(chirps[i]);
      fftw_execute(plan.get());
      for (uint32_t i=0;i<padded_;++i)
        spectrum[inverse*padded_+i]=static_cast<std::complex<float>>(output[i]);
    }
    plan.reset();
    chirp_->flush(0,chirp_->bytes); spectrum_->flush(0,spectrum_->bytes);
    fft_=std::make_unique<NativePlan>(context,*work_,padded_,batches,true);
    prepare_=std::make_unique<Kernel>(context,chirpPrepareSource,
      std::vector<Buffer*>{&buffer,work_.get(),chirp_.get()});
    product_=std::make_unique<Kernel>(context,chirpProductSource,
      std::vector<Buffer*>{work_.get(),spectrum_.get()});
    finish_=std::make_unique<Kernel>(context,chirpFinishSource,
      std::vector<Buffer*>{work_.get(),&buffer,chirp_.get()});
    startupTrace(("portable prime FFT length="+std::to_string(length)+
      " convolution="+std::to_string(padded_)).c_str());
  }
  void append(VkCommandBuffer command,int direction) {
    VkMemoryBarrier hostWrite{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hostWrite.srcAccessMask=VK_ACCESS_HOST_WRITE_BIT;
    hostWrite.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_HOST_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&hostWrite,0,nullptr,0,nullptr);
    Push push{padded_*batches_,length_,padded_,batches_,direction};
    prepare_->append(command,push); computeBarrier(command);
    fft_->append(command,-1); computeBarrier(command);
    product_->append(command,push); computeBarrier(command);
    fft_->append(command,1); computeBarrier(command);
    push.count=length_*batches_;
    finish_->append(command,push); barrier(command);
  }
};
#endif
struct Plan {
  std::unique_ptr<NativePlan> native_;
#ifdef __APPLE__
  std::unique_ptr<PortablePrimePlan> portable_;
#endif
  Plan(Context& context,Buffer& buffer,uint32_t length,uint32_t batches,
      bool twiddleLut=false) {
#ifdef __APPLE__
    uint32_t rest=length;
    for (uint32_t radix:{2u,3u,5u,7u,11u,13u}) while(rest%radix==0) rest/=radix;
    if (context.portability && rest!=1) {
      portable_=std::make_unique<PortablePrimePlan>(context,buffer,length,batches);
      return;
    }
#endif
    native_=std::make_unique<NativePlan>(context,buffer,length,batches,twiddleLut);
  }
  void append(VkCommandBuffer command,Buffer& target,int direction) {
#ifdef __APPLE__
    if (portable_) { portable_->append(command,direction); return; }
#endif
    native_->append(command,target,direction);
  }
  void append(VkCommandBuffer command,int direction) {
#ifdef __APPLE__
    if (portable_) { portable_->append(command,direction); return; }
#endif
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
  vec2 x = ref[i % p.samples], y = surv[i];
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
  vec2 x = ref[i % p.samples], y = surv[i];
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
  vec2 a = ref[i % p.fftLength], b = weights[i];
  filtered[i] = vec2(a.x*b.x-a.y*b.y, a.x*b.y+a.y*b.x);
})glsl";
constexpr const char* clutterNormalizeSource = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Filtered { vec2 filtered[]; };
layout(binding=1) writeonly buffer Estimate { vec2 estimate[]; };
layout(push_constant) uniform Parameters { uint count; uint samples; uint fftLength; uint unused; int unused2; } p;
void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128;
  if (i >= p.count) return;
  uint channel = i / p.samples, sampleIndex = i % p.samples;
  estimate[i] = filtered[channel * p.fftLength + sampleIndex] / float(p.fftLength);
})glsl";
#endif
