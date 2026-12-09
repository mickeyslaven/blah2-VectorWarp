#pragma once

#include <chrono>
#include <cstdint>
#include <string>

namespace blah2::multi_illuminator {

inline uint64_t lane_health_wall_ms() noexcept {
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  return ms > 0 ? static_cast<uint64_t>(ms) : 0;
}

struct LaneHealthStatus {
  std::string illuminatorId;
  uint64_t frequencyHz = 0;
  uint64_t acceptedCpis = 0;
  uint64_t rejectedCpis = 0;
  bool hasLastCpi = false;
  bool lastAccepted = false;
  uint64_t lastFirstInputSample = 0;
  uint64_t lastEndInputSample = 0;
  std::string lastReason;
  uint64_t consecutiveFaults = 0;
  std::string healthState = "nominal";
  uint64_t recoveryCount = 0;
  uint64_t lastFaultTimestampMs = 0;
  uint64_t lastRecoveryTimestampMs = 0;
  std::string lastRecoveredReason;
};

} // namespace blah2::multi_illuminator
