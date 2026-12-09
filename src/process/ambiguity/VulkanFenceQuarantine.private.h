#pragma once
// Deferred Vulkan handle retirement after VK_TIMEOUT.
// Per the Vulkan specification, no command buffer, fence, buffer, memory,
// pipeline, descriptor pool, query pool, command pool, or VkDevice referenced
// by an in-flight submission may be freed/destroyed while its fence remains
// unsignaled. When a bounded fence wait times out, this quarantine preserves
// all in-flight handles and retires them only after the fence signals (or
// VK_ERROR_DEVICE_LOST), keeping worker teardown strictly bounded.
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <vulkan/vulkan.h>

namespace blah2_vk_quarantine {

struct GpuFenceTimeoutError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct ContextQuarantine {
  struct RetiredBuffer {
    VkBuffer handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    bool mapped = false;
  };
  struct RetiredKernel {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  };

  mutable std::mutex mutex;
  std::atomic<bool> timedOut{false};
  // Optional test-only overrides (0 / UINT64_MAX = production defaults).
  uint64_t fenceTimeoutOverrideNs = 0;
  uint64_t teardownGraceOverrideNs = UINT64_MAX;
  std::vector<VkFence> fences;
  std::vector<VkCommandBuffer> commandBuffers;
  std::vector<RetiredBuffer> buffers;
  std::vector<RetiredKernel> kernels;
  std::vector<VkQueryPool> queryPools;
  std::vector<std::function<void(VkDevice)>> deferredCleanups;

  ContextQuarantine() = default;
  ContextQuarantine(const ContextQuarantine&) = delete;
  ContextQuarantine& operator=(const ContextQuarantine&) = delete;

  bool isTimedOut() const noexcept {
    return timedOut.load(std::memory_order_acquire);
  }

  void markTimedOut(VkFence& fenceHandle) {
    std::lock_guard<std::mutex> lock(mutex);
    timedOut.store(true, std::memory_order_release);
    if (fenceHandle != VK_NULL_HANDLE) {
      fences.push_back(fenceHandle);
      fenceHandle = VK_NULL_HANDLE;
    }
  }

  void retireCommandBuffers(VkDevice device, VkCommandPool pool,
                            const VkCommandBuffer* handles, uint32_t count) noexcept {
    if (!handles || !count) return;
    if (isTimedOut()) {
      std::lock_guard<std::mutex> lock(mutex);
      for (uint32_t i = 0; i < count; ++i)
        if (handles[i] != VK_NULL_HANDLE) commandBuffers.push_back(handles[i]);
      return;
    }
    if (device && pool) {
      std::vector<VkCommandBuffer> valid;
      valid.reserve(count);
      for (uint32_t i = 0; i < count; ++i)
        if (handles[i] != VK_NULL_HANDLE) valid.push_back(handles[i]);
      if (!valid.empty())
        vkFreeCommandBuffers(device, pool, uint32_t(valid.size()), valid.data());
    }
  }

  void retireCommandBuffer(VkDevice device, VkCommandPool pool, VkCommandBuffer& handle) noexcept {
    if (handle == VK_NULL_HANDLE) return;
    VkCommandBuffer copy = handle;
    handle = VK_NULL_HANDLE;
    retireCommandBuffers(device, pool, &copy, 1);
  }

  void retireFence(VkDevice device, VkFence& fenceHandle) noexcept {
    if (fenceHandle == VK_NULL_HANDLE) return;
    VkFence copy = fenceHandle;
    fenceHandle = VK_NULL_HANDLE;
    if (isTimedOut()) {
      std::lock_guard<std::mutex> lock(mutex);
      fences.push_back(copy);
      return;
    }
    if (device) vkDestroyFence(device, copy, nullptr);
  }

  template <class FreeMemFn>
  void retireBuffer(VkDevice device, VkBuffer& handle, VkDeviceMemory& memory,
                    void*& mapped, FreeMemFn&& freeMem) noexcept {
    if (isTimedOut()) {
      std::lock_guard<std::mutex> lock(mutex);
      if (handle || memory)
        buffers.push_back({handle, memory, mapped != nullptr});
      mapped = nullptr;
      handle = VK_NULL_HANDLE;
      memory = VK_NULL_HANDLE;
      return;
    }
    if (mapped && device && memory) vkUnmapMemory(device, memory);
    if (handle && device) vkDestroyBuffer(device, handle, nullptr);
    if (memory && device) freeMem(device, memory, nullptr);
    mapped = nullptr;
    handle = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
  }

  void retireKernel(VkDevice device, VkPipeline& pipeline, VkShaderModule& shader,
                    VkPipelineLayout& layout, VkDescriptorPool& pool,
                    VkDescriptorSetLayout& setLayout) noexcept {
    if (isTimedOut()) {
      std::lock_guard<std::mutex> lock(mutex);
      if (pipeline || shader || layout || pool || setLayout)
        kernels.push_back({pipeline, shader, layout, pool, setLayout});
      pipeline = VK_NULL_HANDLE;
      shader = VK_NULL_HANDLE;
      layout = VK_NULL_HANDLE;
      pool = VK_NULL_HANDLE;
      setLayout = VK_NULL_HANDLE;
      return;
    }
    if (device) {
      if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
      if (shader) vkDestroyShaderModule(device, shader, nullptr);
      if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
      if (pool) vkDestroyDescriptorPool(device, pool, nullptr);
      if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    }
    pipeline = VK_NULL_HANDLE;
    shader = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE;
    setLayout = VK_NULL_HANDLE;
  }

  void retireQueryPool(VkDevice device, VkQueryPool& queryPool) noexcept {
    if (queryPool == VK_NULL_HANDLE) return;
    VkQueryPool copy = queryPool;
    queryPool = VK_NULL_HANDLE;
    if (isTimedOut()) {
      std::lock_guard<std::mutex> lock(mutex);
      queryPools.push_back(copy);
      return;
    }
    if (device) vkDestroyQueryPool(device, copy, nullptr);
  }

  void retireDeferred(VkDevice device, std::function<void(VkDevice)> fn) noexcept {
    if (!fn) return;
    if (isTimedOut()) {
      std::lock_guard<std::mutex> lock(mutex);
      deferredCleanups.push_back(std::move(fn));
      return;
    }
    try { fn(device); } catch (...) {}
  }

  // Move all accumulated quarantine vectors out (used when transferring to ZombieContext).
  void moveInto(ContextQuarantine& destination) noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    destination.timedOut.store(timedOut.load(std::memory_order_acquire), std::memory_order_release);
    destination.fences = std::move(fences);
    destination.commandBuffers = std::move(commandBuffers);
    destination.buffers = std::move(buffers);
    destination.kernels = std::move(kernels);
    destination.queryPools = std::move(queryPools);
    destination.deferredCleanups = std::move(deferredCleanups);
    fences.clear();
    commandBuffers.clear();
    buffers.clear();
    kernels.clear();
    queryPools.clear();
    deferredCleanups.clear();
  }

  void drainResources(VkDevice device, VkCommandPool pool,
                      const std::function<void(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*)>& freeMem) noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    if (device && pool && !commandBuffers.empty())
      vkFreeCommandBuffers(device, pool, uint32_t(commandBuffers.size()), commandBuffers.data());
    commandBuffers.clear();

    if (device) {
      for (VkQueryPool qp : queryPools)
        if (qp) vkDestroyQueryPool(device, qp, nullptr);
    }
    queryPools.clear();

    for (auto& fn : deferredCleanups) {
      if (fn) { try { fn(device); } catch (...) {} }
    }
    deferredCleanups.clear();

    if (device) {
      for (const auto& k : kernels) {
        if (k.pipeline) vkDestroyPipeline(device, k.pipeline, nullptr);
        if (k.shader) vkDestroyShaderModule(device, k.shader, nullptr);
        if (k.layout) vkDestroyPipelineLayout(device, k.layout, nullptr);
        if (k.pool) vkDestroyDescriptorPool(device, k.pool, nullptr);
        if (k.setLayout) vkDestroyDescriptorSetLayout(device, k.setLayout, nullptr);
      }
    }
    kernels.clear();

    if (device) {
      for (const auto& b : buffers) {
        if (b.mapped && b.memory) vkUnmapMemory(device, b.memory);
        if (b.handle) vkDestroyBuffer(device, b.handle, nullptr);
        if (b.memory && freeMem) freeMem(device, b.memory, nullptr);
      }
    }
    buffers.clear();

    if (device) {
      for (VkFence f : fences)
        if (f) vkDestroyFence(device, f, nullptr);
    }
    fences.clear();
  }
};

template <class InstanceT>
class ZombieContextQueue {
 public:
  struct Entry {
    std::shared_ptr<InstanceT> instance;
    VkDevice device = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    ContextQuarantine quarantine;
    std::function<void(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*)> freeMem;
    std::function<void(VkDevice)> onDeviceDestroyed;
    std::function<void(VkDevice, VkPipelineCache)> saveCache;
  };

  static constexpr uint64_t kDefaultTeardownGraceNs = 50000000ULL; // 50 ms bounded grace

  static ZombieContextQueue& global() {
    static auto* queue = new ZombieContextQueue();
    return *queue;
  }

  static void destroyEntry(Entry& entry, bool canSaveCache) noexcept {
    entry.quarantine.drainResources(entry.device, entry.pool, entry.freeMem);
    if (entry.device && entry.pipelineCache) {
      if (canSaveCache && entry.saveCache) {
        try { entry.saveCache(entry.device, entry.pipelineCache); } catch (...) {}
      }
      vkDestroyPipelineCache(entry.device, entry.pipelineCache, nullptr);
      entry.pipelineCache = VK_NULL_HANDLE;
    }
    if (entry.device && entry.fence) {
      vkDestroyFence(entry.device, entry.fence, nullptr);
      entry.fence = VK_NULL_HANDLE;
    }
    if (entry.device && entry.pool) {
      vkDestroyCommandPool(entry.device, entry.pool, nullptr);
      entry.pool = VK_NULL_HANDLE;
    }
    if (entry.device) {
      VkDevice dev = entry.device;
      entry.device = VK_NULL_HANDLE;
      vkDestroyDevice(dev, nullptr);
      if (entry.onDeviceDestroyed) {
        try { entry.onDeviceDestroyed(dev); } catch (...) {}
      }
    }
    entry.instance.reset();
  }

  static VkResult pollFences(const Entry& entry, uint64_t waitNs) noexcept {
    if (!entry.device || entry.quarantine.fences.empty())
      return VK_SUCCESS;
    return vkWaitForFences(
        entry.device,
        uint32_t(entry.quarantine.fences.size()),
        entry.quarantine.fences.data(),
        VK_TRUE,
        waitNs);
  }

  // Returns true if retired immediately, false if parked as a zombie pending GPU completion.
  bool releaseOrQuarantine(std::unique_ptr<Entry> entry, uint64_t graceNs) noexcept {
    if (!entry) return true;
    const VkResult res = pollFences(*entry, graceNs);
    if (res == VK_SUCCESS || res == VK_ERROR_DEVICE_LOST) {
      destroyEntry(*entry, res != VK_ERROR_DEVICE_LOST);
      return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.push_back(std::move(entry));
    return false;
  }

  std::size_t reap(uint64_t waitNs = 0) noexcept {
    std::vector<std::unique_ptr<Entry>> pending;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending.swap(entries_);
    }
    std::vector<std::unique_ptr<Entry>> stillBusy;
    for (auto& entry : pending) {
      const VkResult res = pollFences(*entry, waitNs);
      if (res == VK_SUCCESS || res == VK_ERROR_DEVICE_LOST) {
        destroyEntry(*entry, res != VK_ERROR_DEVICE_LOST);
      } else {
        stillBusy.push_back(std::move(entry));
      }
    }
    if (!stillBusy.empty()) {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& entry : stillBusy) entries_.push_back(std::move(entry));
    }
    return size();
  }

  std::size_t size() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::unique_ptr<Entry>> entries_;
};

// Optional controlled test-only fault injection for subprocess E2E tests:
// When VECTORWARP_TEST_FENCE_TIMEOUT_ONCE_FILE points to an existing sentinel file
// (and optional VECTORWARP_TEST_FENCE_TIMEOUT_PHASE matches phase), atomically
// removes the sentinel file once and returns 1 ns so a real GPU wait hits VK_TIMEOUT.
inline uint64_t consumeTestSubprocessTimeoutNs(const char* phase) noexcept {
  const char* sentinel = std::getenv("VECTORWARP_TEST_FENCE_TIMEOUT_ONCE_FILE");
  if (!sentinel || !*sentinel) return 0;
  const char* filter = std::getenv("VECTORWARP_TEST_FENCE_TIMEOUT_PHASE");
  if (filter && *filter && (!phase || std::string(phase).find(filter) == std::string::npos))
    return 0;
  if (std::remove(sentinel) == 0)
    return 1ULL;
  return 0;
}

} // namespace blah2_vk_quarantine
