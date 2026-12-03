#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace blah2::integration::recorded_cpi {

// Offline recording replay has one raw CPI allocation at a time. Its limit is
// explicit in the immutable replay manifest, but that request may never exceed
// the currently available host capability. This policy is independent of
// receiver, channelizer, and backend identity.
constexpr uint32_t hostReserveDivisor = 8;

struct Admission {
  uint64_t rawBytes = 0, requestedBytes = 0, capabilityBytes = 0;
};

inline uint64_t checkedMultiply(uint64_t left, uint64_t right, const char* reason) {
  if (!left || !right || left > std::numeric_limits<uint64_t>::max() / right)
    throw std::invalid_argument(reason);
  return left * right;
}

inline uint64_t rawCpiBytes(uint32_t channels, uint32_t captureRateHz,
    uint32_t canonicalRateHz, uint32_t canonicalCpiSamples) {
  if (!channels || !captureRateHz || !canonicalRateHz || !canonicalCpiSamples ||
      captureRateHz % canonicalRateHz)
    throw std::invalid_argument("Recorded CPI dimensions are invalid");
  const uint64_t rawSamples = checkedMultiply(canonicalCpiSamples,
    captureRateHz / canonicalRateHz, "Recorded CPI sample count overflows");
  return checkedMultiply(checkedMultiply(rawSamples, channels,
      "Recorded CPI channel allocation overflows"), sizeof(float) * 2,
      "Recorded CPI byte allocation overflows");
}

inline uint64_t capabilityBudget(uint64_t availableHostBytes, uint64_t addressSpaceBytes) {
  if (!availableHostBytes)
    throw std::invalid_argument("Recorded CPI host-memory capability is unavailable");
  uint64_t allowed = availableHostBytes / hostReserveDivisor;
  if (addressSpaceBytes != std::numeric_limits<uint64_t>::max())
    allowed = std::min(allowed, addressSpaceBytes / hostReserveDivisor);
  if (!allowed)
    throw std::invalid_argument("Recorded CPI host-memory safety reserve leaves no budget");
  return allowed;
}

inline Admission admit(uint32_t channels, uint32_t captureRateHz,
    uint32_t canonicalRateHz, uint32_t canonicalCpiSamples,
    uint64_t requestedBytes, uint64_t availableHostBytes, uint64_t addressSpaceBytes) {
  if (!requestedBytes)
    throw std::invalid_argument("Recorded CPI memory budget must be nonzero");
  const uint64_t capability = capabilityBudget(availableHostBytes, addressSpaceBytes);
  if (requestedBytes > capability)
    throw std::invalid_argument("Recorded CPI memory budget exceeds current host capability");
  const uint64_t raw = rawCpiBytes(channels, captureRateHz, canonicalRateHz, canonicalCpiSamples);
  if (raw > requestedBytes)
    throw std::invalid_argument("Recording CPI exceeds its declared memory budget");
  return {raw, requestedBytes, capability};
}

} // namespace blah2::integration::recorded_cpi
