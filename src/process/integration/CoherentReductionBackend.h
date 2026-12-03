#pragma once
#include "CoherentReduction.h"
#include "process/ambiguity/GpuProcess.h"
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace blah2::integration {
// Only the isolated worker loads a driver. Failure declines this capability;
// it never changes the availability of other GPU stages.
// Bounded working storage: IPC <=256 MiB+4 KiB, worker cached metadata plus
// optional owned result cells <=256 MiB, and Vulkan allocations <=256 MiB. The
// caller's immutable request/staged cells add <=256 MiB. Driver/compiler
// implementation overhead is additional; these are not free-RAM estimates.
std::shared_ptr<CoherentReduction::Backend> makeCoherentReductionBackend(
  std::chrono::milliseconds timeout = std::chrono::milliseconds{1000});
std::shared_ptr<CoherentReduction::Backend> makeCoherentReductionBackend(
  const std::string& device, const GpuProcessOptions& options);

namespace coherent_gpu {
inline constexpr unsigned moduleAbi = CoherentReduction::backendAbi;
using Create = CoherentReduction::Backend* (*)(unsigned, const char*);
using Factory = std::function<std::unique_ptr<CoherentReduction::Backend>(const std::string&)>;
int runWorker(const Factory&);
}
} // namespace blah2::integration
