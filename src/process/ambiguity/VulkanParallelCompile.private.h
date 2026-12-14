#pragma once
// Parallel Vulkan compute pipeline compilation and constructor-scoped
// cross-stage precompilation. Included by VulkanResources.private.h after Kernel.
inline unsigned gpuCompileThreadLimit() {
  unsigned maxWorkers = std::min(std::max(1u, std::thread::hardware_concurrency()), 8u);
  if (const char* env = std::getenv("BLAH2_GPU_COMPILE_THREADS")) {
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end && *end == '\0' && parsed >= 1ul && parsed <= 16ul) maxWorkers = static_cast<unsigned>(parsed);
  }
  return maxWorkers;
}
struct CompileJob {
  const char* code; bool fma; uint32_t bindings; uint32_t pushBytes;
  const VkSpecializationInfo* spec; size_t dstIndex; size_t len;
};
inline void compileJobsParallel(Context& ctx, std::vector<CompileJob>& jobs, std::vector<Kernel::Compiled>& built) {
  if (jobs.empty()) return;
  const size_t workers = std::min(jobs.size(), size_t(gpuCompileThreadLimit()));
  if (workers <= 1u) {
    try {
      for (const auto& j : jobs)
        Kernel::compileHandles(ctx, j.code, j.fma, j.bindings, j.pushBytes, j.spec, ctx.pipelineCache, nullptr, built[j.dstIndex]);
    } catch (...) {
      for (const auto& j : jobs) Kernel::destroyCompiled(ctx.device, built[j.dstIndex]);
      throw;
    }
    return;
  }
  std::stable_sort(jobs.begin(), jobs.end(), [](const CompileJob& a, const CompileJob& b) { return a.len > b.len; });
  std::vector<uint8_t> seedCache;
  if (ctx.pipelineCache) {
    size_t sz = 0;
    if (vkGetPipelineCacheData(ctx.device, ctx.pipelineCache, &sz, nullptr) == VK_SUCCESS && sz) {
      seedCache.resize(sz);
      if (vkGetPipelineCacheData(ctx.device, ctx.pipelineCache, &sz, seedCache.data()) == VK_SUCCESS) seedCache.resize(sz);
      else seedCache.clear();
    }
  }
  std::vector<VkPipelineCache> threadCaches(workers, VK_NULL_HANDLE);
  std::atomic<size_t> cursor{0};
  std::atomic<bool> failed{false};
  static std::mutex glslangMu;
  std::mutex errMu;
  std::exception_ptr firstErr;
  std::vector<std::thread> pool;
  pool.reserve(workers);
  struct PoolGuard {
    std::vector<std::thread>& threads;
    std::atomic<bool>& stop;
    ~PoolGuard() {
      stop.store(true, std::memory_order_release);
      for (auto& t : threads) if (t.joinable()) t.join();
    }
  } poolGuard{pool, failed};
  try {
    for (size_t w = 0; w < workers; ++w) {
      pool.emplace_back([&, w]() {
        try {
          VkPipelineCache localCache = VK_NULL_HANDLE;
          VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
          ci.initialDataSize = seedCache.size();
          ci.pInitialData = seedCache.empty() ? nullptr : seedCache.data();
          if (vkCreatePipelineCache(ctx.device, &ci, nullptr, &localCache) != VK_SUCCESS) localCache = VK_NULL_HANDLE;
          threadCaches[w] = localCache;
          while (!failed.load(std::memory_order_acquire)) {
            const size_t pos = cursor.fetch_add(1, std::memory_order_relaxed);
            if (pos >= jobs.size()) break;
            const auto& j = jobs[pos];
            Kernel::compileHandles(ctx, j.code, j.fma, j.bindings, j.pushBytes, j.spec, localCache, &glslangMu, built[j.dstIndex]);
          }
        } catch (...) {
          failed.store(true, std::memory_order_release);
          std::lock_guard<std::mutex> g(errMu);
          if (!firstErr) firstErr = std::current_exception();
        }
      });
    }
  } catch (...) {
    failed.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> g(errMu);
    if (!firstErr) firstErr = std::current_exception();
  }
  for (auto& t : pool) if (t.joinable()) t.join();
  std::vector<VkPipelineCache> validCaches;
  for (VkPipelineCache c : threadCaches) if (c) validCaches.push_back(c);
  if (!validCaches.empty() && ctx.pipelineCache)
    vkMergePipelineCaches(ctx.device, ctx.pipelineCache, uint32_t(validCaches.size()), validCaches.data());
  for (VkPipelineCache c : validCaches) vkDestroyPipelineCache(ctx.device, c, nullptr);
  if (firstErr) {
    for (const auto& j : jobs) Kernel::destroyCompiled(ctx.device, built[j.dstIndex]);
    std::rethrow_exception(firstErr);
  }
}
struct PrecompiledKernelScope {
  struct Entry {
    std::string code; uint32_t bindings = 0; uint32_t pushBytes = 0;
    Kernel::Compiled compiled{}; bool taken = false;
  };
  Context& ctx;
  PrecompiledKernelScope* previous = nullptr;
  std::vector<Entry> entries;
  static std::mutex& registryMu() { static std::mutex m; return m; }
  static std::unordered_map<VkDevice, PrecompiledKernelScope*>& registry() {
    static std::unordered_map<VkDevice, PrecompiledKernelScope*> r;
    return r;
  }
  explicit PrecompiledKernelScope(Context& c) : ctx(c) {
    std::lock_guard<std::mutex> g(registryMu());
    auto& slot = registry()[ctx.device];
    previous = slot;
    slot = this;
  }
  ~PrecompiledKernelScope() {
    {
      std::lock_guard<std::mutex> g(registryMu());
      auto it = registry().find(ctx.device);
      if (it != registry().end() && it->second == this) {
        if (previous) it->second = previous;
        else registry().erase(it);
      }
    }
    for (auto& e : entries) if (!e.taken) Kernel::destroyCompiled(ctx.device, e.compiled);
  }
  PrecompiledKernelScope(const PrecompiledKernelScope&) = delete;
  PrecompiledKernelScope& operator=(const PrecompiledKernelScope&) = delete;
  void precompile(const std::vector<PrecompileSpec>& specs) {
    std::vector<Entry> pending;
    std::vector<CompileJob> jobs;
    std::vector<bool> fmaFlags;
    for (const auto& s : specs) {
      if (s.source.empty() || !s.pushBytes || s.pushBytes > 128 || s.pushBytes % 4) continue;
      std::string eff;
      const bool useFma = Kernel::prepareSource(ctx, s.source.c_str(), eff);
      std::string code = useFma ? std::move(eff) : s.source;
      auto match = [&](const Entry& e) {
        return !e.taken && e.bindings == s.bindings && e.pushBytes == s.pushBytes && e.code == code;
      };
      if (std::any_of(entries.begin(), entries.end(), match) ||
          std::any_of(pending.begin(), pending.end(), match)) continue;
      pending.push_back(Entry{std::move(code), s.bindings, s.pushBytes, {}, false});
      fmaFlags.push_back(useFma);
    }
    if (pending.empty()) return;
    std::vector<Kernel::Compiled> built(pending.size());
    jobs.reserve(pending.size());
    for (size_t i = 0; i < pending.size(); ++i)
      jobs.push_back(CompileJob{pending[i].code.c_str(), fmaFlags[i], pending[i].bindings,
        pending[i].pushBytes, nullptr, i, pending[i].code.size()});
    compileJobsParallel(ctx, jobs, built);
    for (size_t i = 0; i < pending.size(); ++i) {
      pending[i].compiled = built[i];
      entries.push_back(std::move(pending[i]));
    }
  }
  bool takeLocal(const char* code, uint32_t bindings, uint32_t pushBytes, Kernel::Compiled& out) {
    if (!code) return false;
    for (auto& e : entries) {
      if (!e.taken && e.bindings == bindings && e.pushBytes == pushBytes && e.code == code) {
        e.taken = true; out = e.compiled; e.compiled = {}; return true;
      }
    }
    return previous ? previous->takeLocal(code, bindings, pushBytes, out) : false;
  }
};
inline bool takePrecompiledKernel(VkDevice device, const char* code, uint32_t bindings,
    uint32_t pushBytes, CompiledKernel& out) {
  std::lock_guard<std::mutex> g(PrecompiledKernelScope::registryMu());
  auto it = PrecompiledKernelScope::registry().find(device);
  return it != PrecompiledKernelScope::registry().end() && it->second &&
         it->second->takeLocal(code, bindings, pushBytes, out);
}
inline std::vector<std::unique_ptr<Kernel>> createKernelsParallel(Context& ctx, const std::vector<KernelSpec>& specs) {
  std::vector<std::unique_ptr<Kernel>> out(specs.size());
  std::vector<size_t> active;
  active.reserve(specs.size());
  for (size_t i = 0; i < specs.size(); ++i) if (specs[i].source) active.push_back(i);
  if (active.empty()) return out;
  std::vector<std::string> effective(specs.size());
  std::vector<Kernel::Compiled> built(specs.size());
  std::vector<CompileJob> jobs;
  try {
    for (size_t idx : active) {
      const auto& s = specs[idx];
      if (!s.pushBytes || s.pushBytes > 128 || s.pushBytes % 4 || !s.descriptorSlots)
        throw std::invalid_argument("GPU push constant shape invalid");
      const bool useFma = Kernel::prepareSource(ctx, s.source, effective[idx]);
      const char* code = useFma ? effective[idx].c_str() : s.source;
      if (!s.specialization && takePrecompiledKernel(ctx.device, code, uint32_t(s.buffers.size()), s.pushBytes, built[idx]))
        continue;
      jobs.push_back(CompileJob{code, useFma, uint32_t(s.buffers.size()), s.pushBytes,
        s.specialization, idx, useFma ? effective[idx].size() : std::strlen(s.source)});
    }
    compileJobsParallel(ctx, jobs, built);
    for (size_t idx : active) {
      const auto& s = specs[idx];
      out[idx] = std::make_unique<Kernel>(ctx, std::move(built[idx]), s.buffers, s.pushBytes, s.descriptorSlots);
    }
  } catch (...) {
    for (size_t idx : active) Kernel::destroyCompiled(ctx.device, built[idx]);
    throw;
  }
  return out;
}
