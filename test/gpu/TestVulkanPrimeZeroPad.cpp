// Software-Vulkan / physical-GPU test for PortablePrimePlan zero-padding bounds.
#include "../../src/process/ambiguity/VulkanBackend.cpp"
#include <algorithm>
#include <cmath>
#include <complex>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool ok, const char* msg) {
  if (!ok) throw std::runtime_error(msg);
}

blah2::Candidate selectComputeDevice(blah2::Instance& instance, bool softwareOnly) {
  uint32_t count = 0;
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, nullptr), "device count");
  std::vector<VkPhysicalDevice> devices(count);
  blah2::check(vkEnumeratePhysicalDevices(instance.handle, &count, devices.data()), "device list");
  for (auto device : devices) {
    blah2::Candidate candidate{};
    candidate.physical = device;
    vkGetPhysicalDeviceProperties(device, &candidate.properties);
    const auto type = candidate.properties.deviceType;
    if (softwareOnly ? (type != VK_PHYSICAL_DEVICE_TYPE_CPU)
                     : (type == VK_PHYSICAL_DEVICE_TYPE_CPU))
      continue;
    candidate.info = {"test-prime-zeropad", candidate.properties.deviceName, UINT64_C(1) << 30};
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
                                        : "No physical compute Vulkan device available");
}

std::vector<std::complex<double>> directDft(const std::vector<std::complex<double>>& in,
    uint32_t n, uint32_t batches, int direction) {
  std::vector<std::complex<double>> out(size_t(n) * batches);
  const double twoPiOverN = 2.0 * std::acos(-1.0) / double(n);
  const double sign = direction > 0 ? 1.0 : -1.0;
  for (uint32_t b = 0; b < batches; ++b) {
    const size_t base = size_t(b) * n;
    for (uint32_t k = 0; k < n; ++k) {
      std::complex<double> acc{};
      for (uint32_t j = 0; j < n; ++j) {
        const double ang = sign * twoPiOverN * double((uint64_t(j) * k) % n);
        acc += in[base + j] * std::polar(1.0, ang);
      }
      out[base + k] = acc;
    }
  }
  return out;
}

template <typename PlanType>
void runPlan(blah2::Context& context, blah2::BoundaryBuffer& io, PlanType& plan,
    int direction, uint64_t bytes) {
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = context.pool;
  ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  blah2::check(vkAllocateCommandBuffers(context.device, &ai, &cmd), "alloc cmd");
  try {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    blah2::check(vkBeginCommandBuffer(cmd, &bi), "begin cmd");
    io.recordUpload(cmd, 0, bytes);
    plan.append(cmd, direction);
    blah2::barrier(cmd);
    io.recordReadback(cmd, 0, bytes);
    blah2::check(vkEndCommandBuffer(cmd), "end cmd");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    blah2::check(vkQueueSubmit(context.queue, 1, &si, context.fence), "submit");
    blah2::checkFenceWait(context, context.fence,
      blah2::waitFenceBounded(context, context.fence, "prime zero-pad"), "prime zero-pad");
    blah2::check(vkResetFences(context.device, 1, &context.fence), "reset fence");
  } catch (...) {
    context.quarantine.retireCommandBuffer(context.device, context.pool, cmd);
    throw;
  }
  context.quarantine.retireCommandBuffer(context.device, context.pool, cmd);
}

void verifyCase(blah2::Context& context, uint32_t length, uint32_t batches,
    uint32_t zpLeft, uint32_t zpRight, bool forceMultipass, const char* label) {
  const uint64_t elems = uint64_t(length) * batches;
  const uint64_t bytes = elems * sizeof(std::complex<float>);
  blah2::BoundaryBuffer io(context, bytes, blah2::BoundaryBuffer::Direction::ReadWrite);
  const bool savedPortability = context.portability;
  if (forceMultipass) context.portability = true;
  std::unique_ptr<blah2::Plan> plan;
  try {
    plan = std::make_unique<blah2::Plan>(context, io.device(), length, batches, false, zpLeft, zpRight);
  } catch (...) {
    context.portability = savedPortability;
    throw;
  }
  context.portability = savedPortability;
  if (forceMultipass) {
    require(plan->portable_ && !plan->portable_->fusedMode_, "Expected multipass PortablePrimePlan");
  } else {
    require(plan->portable_ && plan->portable_->fusedMode_, "Expected fused PortablePrimePlan");
  }

  // Forward FFT: fill ALL elements with non-zero values, including non-zero sentinels
  // inside [zpLeft, zpRight) AND kept non-zero signal in [0, zpLeft) and [zpRight, length).
  std::vector<std::complex<float>> fwdInput(elems);
  std::vector<std::complex<double>> fwdOracleInput(elems);
  for (uint32_t b = 0; b < batches; ++b) {
    for (uint32_t j = 0; j < length; ++j) {
      const size_t idx = size_t(b) * length + j;
      const std::complex<float> v(
        float(int((idx * 17 + 3) % 23) - 11) * 0.25f + 0.1f,
        float(int((idx * 13 + 5) % 19) - 9) * 0.25f - 0.15f);
      const bool inZeroPad = zpRight > zpLeft && j >= zpLeft && j < zpRight;
      fwdInput[idx] = inZeroPad ? std::complex<float>(1234.5f, -6789.25f) : v;
      fwdOracleInput[idx] = inZeroPad ? std::complex<double>{} : std::complex<double>(v);
    }
  }
  std::memcpy(io.mapped(), fwdInput.data(), bytes);
  io.flush(0, bytes);
  runPlan(context, io, *plan, -1, bytes);
  io.invalidate(0, bytes);
  const auto fwdExpected = directDft(fwdOracleInput, length, batches, -1);
  const auto* fwdActual = static_cast<const std::complex<float>*>(io.mapped());
  double maxFwdErr = 0.0, refFwdNorm = 0.0;
  for (size_t i = 0; i < elems; ++i) {
    maxFwdErr = std::max(maxFwdErr, std::abs(std::complex<double>(fwdActual[i]) - fwdExpected[i]));
    refFwdNorm = std::max(refFwdNorm, std::abs(fwdExpected[i]));
  }
  if (!(maxFwdErr <= 2e-4 * std::max(1.0, refFwdNorm))) {
    throw std::runtime_error(std::string(label) + " forward error=" + std::to_string(maxFwdErr));
  }

  // Inverse FFT: input spans all bins; outputs inside [zpLeft, zpRight) must preserve
  // existing buffer sentinels while kept [0, zpLeft) and [zpRight, length) match IDFT.
  std::vector<std::complex<float>> invInput(elems);
  std::vector<std::complex<double>> invOracleInput(elems);
  for (uint32_t b = 0; b < batches; ++b) {
    for (uint32_t k = 0; k < length; ++k) {
      const size_t idx = size_t(b) * length + k;
      const std::complex<float> v(
        float(int((idx * 7 + 1) % 17) - 8) * 0.125f + 0.05f,
        float(int((idx * 11 + 2) % 15) - 7) * 0.125f - 0.05f);
      invInput[idx] = v;
      invOracleInput[idx] = std::complex<double>(v);
    }
  }
  std::memcpy(io.mapped(), invInput.data(), bytes);
  io.flush(0, bytes);
  runPlan(context, io, *plan, 1, bytes);
  io.invalidate(0, bytes);
  const auto invExpected = directDft(invOracleInput, length, batches, 1);
  const auto* invActual = static_cast<const std::complex<float>*>(io.mapped());
  double maxInvErr = 0.0, refInvNorm = 0.0;
  for (uint32_t b = 0; b < batches; ++b) {
    for (uint32_t j = 0; j < length; ++j) {
      const size_t idx = size_t(b) * length + j;
      const bool inZeroPad = zpRight > zpLeft && j >= zpLeft && j < zpRight;
      if (inZeroPad) {
        if (invActual[idx] != invInput[idx])
          throw std::runtime_error(std::string(label) + " inverse overwrote zero-padded slot");
      } else {
        maxInvErr = std::max(maxInvErr, std::abs(std::complex<double>(invActual[idx]) - invExpected[idx]));
        refInvNorm = std::max(refInvNorm, std::abs(invExpected[idx]));
      }
    }
  }
  if (!(maxInvErr <= 2e-4 * std::max(1.0, refInvNorm))) {
    throw std::runtime_error(std::string(label) + " inverse error=" + std::to_string(maxInvErr));
  }
  std::cout << "PASS " << label << " fwdErr=" << maxFwdErr << " invErr=" << maxInvErr << '\n';
}

} // namespace

int main(int argc, char** argv) try {
  const bool software = argc == 2 && std::string(argv[1]) == "--software";
  if (!software && argc != 1)
    throw std::runtime_error("Usage: testVulkanPrimeZeroPad [--software]");
  auto instance = std::make_shared<blah2::Instance>();
  blah2::Context context(instance, selectComputeDevice(*instance, software));
  verifyCase(context, 127u, 3u, 41u, 97u, false, "fused-127-interior");
  verifyCase(context, 127u, 2u, 41u, 127u, false, "fused-127-tail");
  verifyCase(context, 257u, 2u, 53u, 199u, false, "fused-257-interior");
  verifyCase(context, 1031u, 2u, 173u, 919u, true, "multipass-1031-interior");
  verifyCase(context, 1031u, 2u, 300u, 1031u, true, "multipass-1031-tail");
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
