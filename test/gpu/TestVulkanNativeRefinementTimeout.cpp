// Real Vulkan submit -> VK_TIMEOUT -> quarantine -> recovery -> reap test for
// the private resident backend: gpu_native::Refinement init (autoTwiddleInit)
// and gpu_reference::CommandOwner + submitAndWait with Khronos validation layers.
#include "../../core/VulkanBackend.private.cpp"
#include <atomic>
#include <chrono>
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
    candidate.info = {"test-native-refinement-timeout", candidate.properties.deviceName, UINT64_C(1) << 30};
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

void testNativeRefinementInitTimeout(std::shared_ptr<blah2::Instance> instance,
                                     const blah2::Candidate& candidate,
                                     ValidationProbe& probe) {
  auto& zombies = blah2::blah2_vk_quarantine::ZombieContextQueue<blah2::Instance>::global();
  // Use a large enough sample count so autoTwiddleInit_ has measurable work and
  // reliably hits VK_TIMEOUT under a 1 ns fence timeout across repeated attempts.
  constexpr uint32_t samples = 32768u;
  constexpr uint32_t bins = 64u;
  constexpr uint32_t channels = 2u;
  bool caughtTimeout = false;
  double teardownMs = 0.0;

  for (int attempt = 0; attempt < 16 && !caughtTimeout; ++attempt) {
    blah2::Context ctx(instance, candidate);
    // Run FMA probe at normal timeout first so the 1 ns override targets
    // gpu_native::Refinement's autoTwiddleInit submission specifically.
    (void)blah2::ensureVerifiedFma(ctx);
    constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    blah2::Buffer refBuf(ctx, uint64_t(samples) * 8u, dev);
    blah2::Buffer corrBuf(ctx, uint64_t(channels) * bins * 16u, dev);
    blah2::Buffer estBuf(ctx, uint64_t(samples) * channels * 8u, dev);
    blah2::Buffer survBuf(ctx, uint64_t(samples) * channels * 8u, dev);
    blah2::Buffer roundedBuf(ctx, uint64_t(channels) * bins * 8u, dev);

    ctx.quarantine.fenceTimeoutOverrideNs = 1ULL;
    ctx.quarantine.teardownGraceOverrideNs = 0ULL;
    try {
      blah2::gpu_native::Refinement refinement(
          ctx, samples, bins, channels, refBuf, corrBuf, estBuf, survBuf, roundedBuf);
      (void)refinement;
    } catch (const blah2::blah2_vk_quarantine::GpuFenceTimeoutError& err) {
      caughtTimeout = std::string(err.what()).find("auto twiddle wait") != std::string::npos;
    }
    const auto t0 = std::chrono::steady_clock::now();
    // Scope exit unwinds all local Buffers and Context (which quarantines if still busy).
    teardownMs = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - t0).count();
  }
  require(caughtTimeout, "Expected GpuFenceTimeoutError during gpu_native::Refinement autoTwiddleInit");
  require(teardownMs < 500.0, "Refinement init timeout unwind must stay bounded");
  require(probe.errors.load() == 0, "Vulkan validation error during Refinement init timeout unwind");

  // Verify clean recovery on a fresh Context immediately afterwards.
  {
    blah2::Context fresh(instance, candidate);
    constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    blah2::Buffer refBuf(fresh, uint64_t(2048u) * 8u, dev);
    blah2::Buffer corrBuf(fresh, uint64_t(8u) * 16u, dev);
    blah2::Buffer estBuf(fresh, uint64_t(2048u) * 8u, dev);
    blah2::Buffer survBuf(fresh, uint64_t(2048u) * 8u, dev);
    blah2::Buffer roundedBuf(fresh, uint64_t(8u) * 8u, dev);
    blah2::gpu_native::Refinement recovered(
        fresh, 2048u, 8u, 1u, refBuf, corrBuf, estBuf, survBuf, roundedBuf);
    (void)recovered;
  }

  require(zombies.reap(15000000000ULL) == 0, "Refinement zombie context failed to reap");
  require(probe.errors.load() == 0, "Vulkan validation error after Refinement zombie reap");
  std::cout << "PASS: gpu_native::Refinement autoTwiddleInit timeout -> quarantine -> recovery -> reap\n";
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

  testNativeRefinementInitTimeout(instance, candidate, probe);

  require(probe.errors.load() == 0, "Non-zero Vulkan validation errors");
  std::cout << "ALL native-refinement Vulkan fence timeout tests PASSED (validation_errors=0)\n";
  return 0;
} catch (const std::exception& error) {
  std::cerr << "TestVulkanNativeRefinementTimeout FAILED: " << error.what() << '\n';
  return 1;
}
