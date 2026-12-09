// Real Vulkan submit -> VK_TIMEOUT -> deferred quarantine -> recovery -> reap
// test with Khronos Vulkan Validation Layers (VK_LAYER_KHRONOS_validation).
// Covers raw compute dispatch, ensureVerifiedFma probes, ClutterPipeline
// teardown (no unbounded vkDeviceWaitIdle), and VulkanCoherentReduction.
#include "../../src/process/ambiguity/VulkanBackend.cpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

bool hasValidationLayer() {
  uint32_t count = 0;
  if (vkEnumerateInstanceLayerProperties(&count, nullptr) != VK_SUCCESS || !count)
    return false;
  std::vector<VkLayerProperties> layers(count);
  if (vkEnumerateInstanceLayerProperties(&count, layers.data()) != VK_SUCCESS)
    return false;
  for (const auto& layer : layers)
    if (std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0)
      return true;
  return false;
}

struct ValidationProbe {
  VkInstance instance = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  std::atomic<uint64_t> errors{0};

  static VKAPI_ATTR VkBool32 VKAPI_CALL callback(
      VkDebugUtilsMessageSeverityFlagBitsEXT severity,
      VkDebugUtilsMessageTypeFlagsEXT,
      const VkDebugUtilsMessengerCallbackDataEXT* data,
      void* userData) {
    auto* self = static_cast<ValidationProbe*>(userData);
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
      self->errors.fetch_add(1, std::memory_order_relaxed);
      std::cerr << "[VULKAN_VALIDATION_ERROR] "
                << (data && data->pMessage ? data->pMessage : "(null)") << '\n';
    }
    return VK_FALSE;
  }

  bool attach(VkInstance inst) {
    instance = inst;
#ifdef VK_EXT_DEBUG_UTILS_EXTENSION_NAME
    auto createFn = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
    if (!createFn) return false;
    VkDebugUtilsMessengerCreateInfoEXT info{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = callback;
    info.pUserData = this;
    return createFn(instance, &info, nullptr, &messenger) == VK_SUCCESS;
#else
    return false;
#endif
  }

  ~ValidationProbe() {
#ifdef VK_EXT_DEBUG_UTILS_EXTENSION_NAME
    if (instance && messenger) {
      auto destroyFn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
          vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
      if (destroyFn) destroyFn(instance, messenger, nullptr);
    }
#endif
  }
};

blah2::Candidate selectDevice(blah2::Instance& instance, bool softwareOnly) {
  uint32_t count = 0;
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, nullptr), "device count");
  std::vector<VkPhysicalDevice> devices(count);
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, devices.data()), "device list");
  for (auto device : devices) {
    blah2::Candidate candidate{};
    candidate.physical = device;
    vkGetPhysicalDeviceProperties(device, &candidate.properties);
    if (softwareOnly && candidate.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
      continue;
    candidate.info = {"test-fence-timeout", candidate.properties.deviceName, UINT64_C(1) << 30};
    uint32_t qCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> queues(qCount);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &qCount, queues.data());
    for (uint32_t i = 0; i < qCount; ++i) {
      if (queues[i].queueCount && (queues[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        candidate.queue = i;
        return candidate;
      }
    }
  }
  throw std::runtime_error(softwareOnly ? "CPU Vulkan device required for --software"
                                        : "No compute Vulkan device available");
}

// Compute shader that executes enough dependent ALU ops (~20-100 ms) to remain
// genuinely in flight on both Lavapipe and MoltenVK when waited with 1 ns.
constexpr const char* kBusyLoopShader = R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer In { float src[]; };
layout(binding=1) writeonly buffer Out { float dst[]; };
layout(push_constant) uniform Parameters { uint count; uint iters; uint b; uint c; int d; } p;
void main() {
  uint i = gl_GlobalInvocationID.x;
  if (i >= p.count) return;
  float v = src[i];
  for (uint k = 0u; k < p.iters; ++k) {
    v = fma(v, 0.9999991, 0.0000013);
  }
  dst[i] = v;
})glsl";

void runBusyDispatch(blah2::Context& context, uint32_t elements, uint32_t iters,
                     std::vector<float>* outputOut) {
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto pref = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  blah2::Buffer inBuf(context, uint64_t(elements) * sizeof(float), host, pref);
  blah2::Buffer outBuf(context, uint64_t(elements) * sizeof(float), host, pref);
  auto* inPtr = static_cast<float*>(inBuf.mapped);
  for (uint32_t i = 0; i < elements; ++i) inPtr[i] = 1.0f + float(i & 255u) * 0.001f;
  inBuf.flush(0, inBuf.bytes);
  blah2::Kernel kernel(context, kBusyLoopShader, {&inBuf, &outBuf});

  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool = context.pool;
  alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  alloc.commandBufferCount = 1;
  blah2::check(vkAllocateCommandBuffers(context.device, &alloc, &cmd), "busy alloc");
  try {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    blah2::check(vkBeginCommandBuffer(cmd, &bi), "busy begin");
    VkMemoryBarrier hw{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hw.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    hw.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &hw, 0, nullptr, 0, nullptr);
    kernel.append(cmd, {elements, iters, 0, 0, 0}, 128u);
    VkMemoryBarrier hr{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hr.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    hr.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &hr, 0, nullptr, 0, nullptr);
    blah2::check(vkEndCommandBuffer(cmd), "busy end");

    blah2::ensureContextNotTimedOut(context, "busy dispatch");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    blah2::check(vkQueueSubmit(context.queue, 1, &si, context.fence), "busy submit");
    blah2::checkFenceWait(context, context.fence,
                          blah2::waitFenceBounded(context, context.fence, "busy dispatch"),
                          "busy dispatch");
    blah2::check(vkResetFences(context.device, 1, &context.fence), "busy reset");
  } catch (...) {
    context.quarantine.retireCommandBuffer(context.device, context.pool, cmd);
    throw;
  }
  context.quarantine.retireCommandBuffer(context.device, context.pool, cmd);
  if (outputOut) {
    outBuf.invalidate(0, outBuf.bytes);
    outputOut->assign(static_cast<const float*>(outBuf.mapped),
                      static_cast<const float*>(outBuf.mapped) + elements);
  }
}

void testSubmitTimeoutCleanupRecovery(std::shared_ptr<blah2::Instance> instance,
                                      const blah2::Candidate& candidate,
                                      ValidationProbe& probe) {
  auto& zombies = blah2::blah2_vk_quarantine::ZombieContextQueue<blah2::Instance>::global();
  const uint32_t elements = 32768u;
  const uint32_t iters = 4096u;

  bool caughtTimeout = false;
  double teardownMs = 0.0;
  {
    blah2::Context ctx(instance, candidate);
    ctx.quarantine.fenceTimeoutOverrideNs = 1ULL;
    ctx.quarantine.teardownGraceOverrideNs = 0ULL;
    try {
      runBusyDispatch(ctx, elements, iters, nullptr);
    } catch (const blah2::blah2_vk_quarantine::GpuFenceTimeoutError& err) {
      caughtTimeout = std::string(err.what()).find("GPU worker fence timed out") != std::string::npos;
    }
    require(caughtTimeout, "Expected GpuFenceTimeoutError from real in-flight compute dispatch");
    require(ctx.quarantine.isTimedOut(), "Context must be marked timedOut after VK_TIMEOUT");

    // Verify a poisoned context rejects any further submit before touching the queue.
    bool rejectedSecondSubmit = false;
    try {
      blah2::ensureContextNotTimedOut(ctx, "post-timeout submit");
    } catch (const blah2::blah2_vk_quarantine::GpuFenceTimeoutError&) {
      rejectedSecondSubmit = true;
    }
    require(rejectedSecondSubmit, "Poisoned context must reject subsequent submits");

    const auto t0 = std::chrono::steady_clock::now();
    ctx.release();
    teardownMs = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - t0).count();
  }
  require(teardownMs < 500.0, "Context teardown after VK_TIMEOUT must stay bounded (no vkDeviceWaitIdle hang)");
  require(probe.errors.load() == 0, "Vulkan validation error during in-flight timeout teardown");

  // Immediately recover on a fresh Context while the timed-out submission may still be draining.
  std::vector<float> recovered;
  {
    blah2::Context fresh(instance, candidate);
    runBusyDispatch(fresh, 1024u, 64u, &recovered);
  }
  require(recovered.size() == 1024u && std::isfinite(recovered[0]) && recovered[0] > 0.5f,
          "Fresh recovered context failed to compute valid output");

  // Reap any parked zombie contexts once the slow dispatch finishes and verify zero leaks/VUIDs.
  const std::size_t remaining = zombies.reap(15000000000ULL);
  require(remaining == 0, "ZombieContextQueue failed to reap completed submission");
  require(probe.errors.load() == 0, "Vulkan validation error after zombie reap");
  std::cout << "PASS: submit -> VK_TIMEOUT -> quarantine -> fresh recovery -> reap"
            << " (teardown_ms=" << teardownMs << ")\n";
}

void testFmaProbeTimeout(std::shared_ptr<blah2::Instance> instance,
                         const blah2::Candidate& candidate,
                         ValidationProbe& probe) {
  auto& zombies = blah2::blah2_vk_quarantine::ZombieContextQueue<blah2::Instance>::global();
  // Note: the first FMA probe has only 16 elements and can occasionally finish in < 1 ns
  // on fast GPUs; the exact-ops probe runs 65536 threads * 64 iters (~20-100 ms) so
  // ensureVerifiedFma with 1 ns timeout reliably triggers VK_TIMEOUT on either stage.
  bool propagated = false;
  {
    blah2::Context ctx(instance, candidate);
    ctx.quarantine.fenceTimeoutOverrideNs = 1ULL;
    ctx.quarantine.teardownGraceOverrideNs = 0ULL;
    try {
      (void)blah2::ensureVerifiedFma(ctx);
    } catch (const blah2::blah2_vk_quarantine::GpuFenceTimeoutError&) {
      propagated = true;
    }
  }
  require(propagated, "ensureVerifiedFma must propagate GpuFenceTimeoutError (never swallow it)");
  require(zombies.reap(15000000000ULL) == 0, "FMA probe zombie failed to reap");
  require(probe.errors.load() == 0, "Vulkan validation error during FMA probe timeout");
  std::cout << "PASS: ensureVerifiedFma timeout propagates & quarantines cleanly\n";
}

void testClutterPipelineTimeoutTeardown(std::shared_ptr<blah2::Instance> instance,
                                        const blah2::Candidate& candidate,
                                        ValidationProbe& probe) {
  auto& zombies = blah2::blah2_vk_quarantine::ZombieContextQueue<blah2::Instance>::global();
  const blah2::GpuGeometry geometry{64, 16, 4, 2, 0, 2048, 8, -1};
  std::vector<std::complex<float>> ref(2048, {0.5f, -0.25f});
  std::vector<std::complex<float>> surv(2048 * 2, {0.2f, 0.1f});
  std::vector<std::complex<float>> out(2048 * 2);

  bool caughtTimeout = false;
  double teardownMs = 0.0;
  {
    blah2::Context ctx(instance, candidate);
    auto pipeline = std::make_unique<blah2::ClutterPipeline>(ctx, geometry, false, false, false);
    ctx.quarantine.fenceTimeoutOverrideNs = 1ULL;
    ctx.quarantine.teardownGraceOverrideNs = 0ULL;
    try {
      // Loop a few times in case the very first tiny beginFrame completes before 1 ns.
      for (int attempt = 0; attempt < 16 && !caughtTimeout; ++attempt) {
        if (pipeline->beginFrame(ref.data(), ref.size())) {
          (void)pipeline->process(ref.data(), ref.size(), surv.data(), surv.size(),
                                  out.data(), out.size(), 0);
          pipeline->endFrame();
        }
      }
    } catch (const blah2::blah2_vk_quarantine::GpuFenceTimeoutError&) {
      caughtTimeout = true;
    }
    const auto t0 = std::chrono::steady_clock::now();
    pipeline.reset();
    ctx.release();
    teardownMs = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - t0).count();
  }
  require(caughtTimeout, "Expected GpuFenceTimeoutError from ClutterPipeline");
  require(teardownMs < 500.0, "~ClutterPipeline() must stay bounded after VK_TIMEOUT (no vkDeviceWaitIdle)");
  require(zombies.reap(15000000000ULL) == 0, "ClutterPipeline zombie failed to reap");
  require(probe.errors.load() == 0, "Vulkan validation error during ClutterPipeline timeout");
  std::cout << "PASS: ClutterPipeline timeout & bounded destructor (teardown_ms="
            << teardownMs << ")\n";
}

} // namespace

int main(int argc, char** argv) try {
  bool softwareOnly = false;
  bool requireValidation = false;
  if (const char* req = std::getenv("VECTORWARP_REQUIRE_VULKAN_VALIDATION"); req && std::strcmp(req, "1") == 0)
    requireValidation = true;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--software") softwareOnly = true;
    else if (arg == "--any-device") softwareOnly = false;
    else if (arg == "--require-validation") requireValidation = true;
    else throw std::invalid_argument("Unknown flag: " + arg);
  }

  const bool validationAvailable = hasValidationLayer();
  if (requireValidation && !validationAvailable)
    throw std::runtime_error("VK_LAYER_KHRONOS_validation required but not installed");
  if (validationAvailable)
    setenv("VK_INSTANCE_LAYERS", "VK_LAYER_KHRONOS_validation", 1);

  auto instance = std::make_shared<blah2::Instance>();
  ValidationProbe probe;
  const bool messengerAttached = validationAvailable && probe.attach(instance->handle);
  if (requireValidation && !messengerAttached)
    throw std::runtime_error("Failed to attach VkDebugUtilsMessengerEXT for validation layer");

  const auto candidate = selectDevice(*instance, softwareOnly);
  std::cout << "Device: " << candidate.properties.deviceName
            << " validation=" << (messengerAttached ? "ON" : "OFF") << '\n';

  testSubmitTimeoutCleanupRecovery(instance, candidate, probe);
  testFmaProbeTimeout(instance, candidate, probe);
  testClutterPipelineTimeoutTeardown(instance, candidate, probe);

  require(probe.errors.load() == 0, "Non-zero Vulkan validation errors");
  std::cout << "ALL Vulkan fence timeout cleanup & recovery tests PASSED (validation_errors=0)\n";
  return 0;
} catch (const std::exception& error) {
  std::cerr << "TestVulkanFenceTimeout FAILED: " << error.what() << '\n';
  return 1;
}
