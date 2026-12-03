#pragma once

#include "capture/Sha256.h"
#include "data/Map.h"
#include "data/meta/EventTime.h"
#include "data/meta/StageExecution.h"
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace blah2::analysis {

// Exact replay-parity identity belongs to publication analysis, not the
// processing pipeline or capture ingress.  It intentionally hashes native
// values before presentation quantization.
template<class T>
inline std::string native_map_sha256(const Map<T>& map) {
  blah2::Sha256 hash;
  const auto values = [&](const auto& items) {
    const uint64_t count = items.size();
    hash.update(&count, sizeof(count));
    for (const auto& value : items) hash.update(&value, sizeof(value));
  };
  values(map.delay); values(map.doppler);
  for (const auto& row : map.data) values(row);
  hash.update(&map.noisePower, sizeof(map.noisePower));
  hash.update(&map.maxPower, sizeof(map.maxPower));
  return hash.finish();
}

inline void require_native_primary_products(bool offline, const std::string& mode,
    bool mapAvailable, bool qualifiedGpuMap, bool canonicalProducts)
{
  if (!offline || !mapAvailable ||
      (mode != "cpu" && (!(mode == "gpu" || mode == "gpu-resident") || !qualifiedGpuMap)))
    throw std::runtime_error("Exact primary parity requires CPU or qualified GPU map replay products");
  if (!canonicalProducts)
    throw std::runtime_error("Exact primary parity cannot hash spatial resident detector/tracker placeholders");
}

struct NativeProductIdentity {
  std::string illuminatorId;
  uint64_t frequencyHz = 0;
  uint32_t sampleRateHz = 0;
  uint64_t firstInputSample = 0, endInputSample = 0;
  uint32_t inputSamplesPerOutput = 1;
  bool captureSamplePositionAvailable = false;
  uint64_t captureEpoch = 0, captureFirst = 0, captureEnd = 0;
  std::vector<uint32_t> channelIds, referenceChannelIds;
  EventTimeProvenance eventTime;
  std::string productBackend, productDevice, fusionBackend, fusionDevice, resolvedProductPlan, resolvedFrontendPlan;
  bool temporalExecuted = false, detectorExecuted = false, trackerExecuted = false;
  bool bearingExecuted = false;
  bool trackerOnHost = false;
  bool fusionOnHost = false;
  std::string inputProcessingJson;
  std::string primaryParityJson;
};

// Both objects come from native serializers; preserve the bytes and field order.
inline std::string append_native_product_fields(std::string json, std::string_view fields) {
  if (json.size() < 2 || json.front() != '{' || json.back() != '}')
    throw std::invalid_argument("Native product must be a JSON object");
  if (fields.size() < 2 || fields.front() != '{' || fields.back() != '}')
    throw std::invalid_argument("Native product fields must be a JSON object");
  if (fields.size() == 2) return json;
  json.pop_back();
  if (json.back() != '{') json += ',';
  json.append(fields.data() + 1, fields.size() - 1);
  return json;
}

// Add identity without parsing/reformatting the scientific payload. Map and
// detection saves retain their legacy top-level schema and full native raster.
inline std::string annotate_native_product(std::string json,
    const NativeProductIdentity& identity) {
  if (json.size() < 2 || json.front() != '{' || json.back() != '}')
    throw std::invalid_argument("Native product must be a JSON object");
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartObject();
  writer.Key("illuminator_id"); writer.String(identity.illuminatorId.c_str());
  writer.Key("frequency_hz"); writer.Uint64(identity.frequencyHz);
  writer.Key("sample_rate_hz"); writer.Uint(identity.sampleRateHz);
  if (!identity.primaryParityJson.empty()) {
    writer.Key("primary_parity");
    writer.RawValue(identity.primaryParityJson.data(), identity.primaryParityJson.size(), rapidjson::kObjectType);
  }
  if (!identity.inputProcessingJson.empty()) {
    writer.Key("input_processing");
    writer.RawValue(identity.inputProcessingJson.data(), identity.inputProcessingJson.size(), rapidjson::kObjectType);
  }
  if (!identity.resolvedProductPlan.empty()) {
    writer.Key("resolved_product_plan"); writer.String(identity.resolvedProductPlan.c_str());
  }
  if (!identity.resolvedFrontendPlan.empty()) {
    writer.Key("resolved_frontend_plan"); writer.String(identity.resolvedFrontendPlan.c_str());
  }
  writer.Key("first_input_sample"); writer.Uint64(identity.firstInputSample);
  writer.Key("end_input_sample"); writer.Uint64(identity.endInputSample);
  // Preserve the legacy inclusive last output-sample position. The explicit
  // canonical interval below is half-open in original capture sample units.
  writer.Key("input_samples_per_output"); writer.Uint(identity.inputSamplesPerOutput);
  writer.Key("input_lineage");
  rapidjson::Document lineage;
  const bool validEnd = identity.inputSamplesPerOutput &&
    identity.endInputSample <= UINT64_MAX - identity.inputSamplesPerOutput;
  sample_interval_json(
    identity.captureSamplePositionAvailable && validEnd, identity.captureEpoch,
    identity.firstInputSample, validEnd ?
      identity.endInputSample + identity.inputSamplesPerOutput : 0,
    lineage.GetAllocator()).Accept(writer);
  if (!identity.productBackend.empty()) {
    writer.Key("product_stage_execution"); writer.StartObject();
    const auto stage = [&](const char* name, bool executed, bool onHost = false,
        const std::string& selectedBackend = {}, const std::string& selectedDevice = {}) {
      const std::string backend = !selectedBackend.empty() ? selectedBackend : onHost ? "cpu" : identity.productBackend;
      writer.Key(name); writer.StartObject();
      writer.Key("backend"); writer.String(backend.c_str());
      writer.Key("device"); writer.String(!selectedBackend.empty() ? selectedDevice.c_str() :
        onHost ? "" : identity.productDevice.c_str());
      writer.Key("execution");
      stage_execution_json(true, executed && backend != "cpu",
        executed && backend == "cpu",
        identity.captureSamplePositionAvailable && validEnd, identity.captureEpoch,
        identity.firstInputSample, validEnd ?
          identity.endInputSample + identity.inputSamplesPerOutput : 0,
        lineage.GetAllocator()).Accept(writer);
      writer.EndObject();
    };
    stage("fusion", true, identity.fusionOnHost, identity.fusionBackend, identity.fusionDevice);
    stage("temporal", identity.temporalExecuted);
    stage("detector", identity.detectorExecuted);
    stage("tracker", identity.trackerExecuted, identity.trackerOnHost);
    stage("bearing", identity.bearingExecuted);
    writer.EndObject();
  }
  writer.Key("capture_sample_position_available"); writer.Bool(identity.captureSamplePositionAvailable);
  writer.Key("capture_epoch"); writer.Uint64(identity.captureEpoch);
  writer.Key("capture_first_input_sample"); writer.Uint64(identity.captureFirst);
  writer.Key("capture_end_input_sample"); writer.Uint64(identity.captureEnd);
  if (!identity.channelIds.empty()) {
    writer.Key("channel_ids"); writer.StartArray();
    for (const auto channel : identity.channelIds) writer.Uint(channel);
    writer.EndArray();
  }
  if (!identity.referenceChannelIds.empty()) {
    writer.Key("reference_channel_ids"); writer.StartArray();
    for (const auto channel : identity.referenceChannelIds) writer.Uint(channel);
    writer.EndArray();
  }
  if (identity.eventTime.present) {
    rapidjson::Document metadata;
    writer.Key("eventTime");
    event_time_json(identity.eventTime, metadata.GetAllocator()).Accept(writer);
  }
  writer.EndObject();
  return append_native_product_fields(std::move(json), {buffer.GetString(), buffer.GetSize()});
}
}
