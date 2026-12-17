#pragma once

#include "rapidjson/document.h"
#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace blah2 {
// Enumeration establishes feature eligibility, not arithmetic qualification.
// Keep these rules aligned with api/native-processing-capabilities.js: exact
// selectors are never silently replaced and automatic selection is ID-sorted.
struct SelectedGpuDevice { std::string id; uint64_t memoryBytes = 0; };
inline SelectedGpuDevice selectResidentGpuDeviceInfo(const std::string& json,
    const std::string& requested = "auto") {
  const auto invalid = []() -> void {
    throw std::runtime_error("Invalid GPU driver status; resident route stopped");
  };
  if (json.empty() || json.size() > 32768) invalid();
  rapidjson::Document report;
  report.Parse(json.data(), json.size());
  if (report.HasParseError() || !report.IsObject() ||
      !report.HasMember("version") || !report["version"].IsInt() || report["version"].GetInt() != 1 ||
      !report.HasMember("available") || !report["available"].IsBool() ||
      !report.HasMember("qualification") || !report["qualification"].IsString() ||
      std::string(report["qualification"].GetString()) != "not-run" ||
      !report.HasMember("devices") || !report["devices"].IsArray() ||
      report["devices"].Size() > 16) invalid();
  if (!report["available"].GetBool())
    throw std::runtime_error("GPU driver unavailable; resident route stopped");
  struct Entry { int rank = 3; uint64_t memory = 0; std::string id; };
  std::vector<Entry> eligible;
  std::vector<std::string> seen;
  for (const auto& device : report["devices"].GetArray()) {
    if (!device.IsObject() || !device.HasMember("id") || !device["id"].IsString() ||
        device["id"].GetStringLength() == 0 || device["id"].GetStringLength() >= 96 ||
        !device.HasMember("name") || !device["name"].IsString() ||
        device["name"].GetStringLength() == 0 || device["name"].GetStringLength() > 256 ||
        !device.HasMember("shaderFloat64") || !device["shaderFloat64"].IsBool()) invalid();
    const std::string id(device["id"].GetString(), device["id"].GetStringLength());
    if (id.find('\0') != std::string::npos ||
        std::find(seen.begin(), seen.end(), id) != seen.end()) invalid();
    seen.push_back(id);
    int rank = 3;
    if (device.HasMember("deviceType") && device["deviceType"].IsString()) {
      const std::string kind(device["deviceType"].GetString(), device["deviceType"].GetStringLength());
      rank = kind == "discrete" ? 0 : kind == "integrated" ? 1 : kind == "virtual" ? 2 : 3;
    }
    uint64_t memory = 0;
    if (device.HasMember("memoryBytes") && device["memoryBytes"].IsUint64())
      memory = device["memoryBytes"].GetUint64();
    // Unified FP32 + float-float resident pipeline runs on all Vulkan compute devices.
    eligible.push_back({rank, memory, id});
  }
  std::sort(eligible.begin(), eligible.end(), [](const Entry& a, const Entry& b) {
    if (a.rank != b.rank) return a.rank < b.rank;
    if (a.memory != b.memory) return a.memory > b.memory;
    return a.id < b.id;
  });
  if (!requested.empty() && requested != "auto") {
    auto it = std::find_if(eligible.begin(), eligible.end(), [&](const Entry& e) { return e.id == requested; });
    if (it == eligible.end())
      throw std::runtime_error("Selected resident GPU device is unavailable: " + requested);
    return {it->id, it->memory};
  }
  if (eligible.empty())
    throw std::runtime_error("No GPU devices available; resident route stopped");
  return {eligible.front().id, eligible.front().memory};
}
inline std::string selectResidentGpuDevice(const std::string& json,
    const std::string& requested = "auto") {
  return selectResidentGpuDeviceInfo(json, requested).id;
}
inline uint64_t clampResidentAggregateBytes(uint64_t configuredMaxBytes, uint64_t deviceMemoryBytes) {
  constexpr uint64_t conservativeUnknownCap = 6ULL << 30;
  if (deviceMemoryBytes == 0)
    return std::min(configuredMaxBytes, conservativeUnknownCap);
  const uint64_t deviceSafe = std::max<uint64_t>(64ULL << 20, deviceMemoryBytes - deviceMemoryBytes / 4);
  return std::min(configuredMaxBytes, deviceSafe);
}
}
