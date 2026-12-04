#include "DirectPathCoherentExperiment.h"
#include "capture/Sha256.h"
#include "capture/Recording.h"
#include "process/pipeline/CanonicalRadar.h"
#include "process/ambiguity/GpuResidentWire.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <queue>
#include <set>
#include <unistd.h>

namespace blah2::integration {
std::vector<uint64_t> DirectPathCoherentExperiment::selectTerminals(const ComplexMap& map,
    const EvidenceSourceDomain& domain, uint32_t maximum, bool inputIsPower,
    const std::vector<uint8_t>* valid) {
  const auto rows = map.rows(), columns = map.cols();
  if (!maximum || maximum > 256 || !rows || !columns || uint64_t(rows) * columns > (1u << 20) ||
      map.data.size() != rows || map.delay.size() != columns || map.doppler.size() != rows ||
      (valid && !valid->empty() && valid->size() != uint64_t(rows) * columns))
    throw std::invalid_argument("Sparse terminal selection requires bounded explicit map axes");
  domain.validate(map.delay, map.doppler, rows, columns);
  using Rank = std::pair<double, uint64_t>;
  std::priority_queue<Rank, std::vector<Rank>, std::greater<Rank>> selected;
  for (uint32_t row = 0; row < rows; ++row) {
    if (map.data[row].size() != columns) throw std::invalid_argument("Sparse terminal map storage invalid");
    for (uint32_t column = 0; column < columns; ++column) {
      if (valid && !valid->empty() && !valid->at(uint64_t(row) * columns + column)) continue;
      const auto value = map.data[row][column];
      const double power = inputIsPower ? value.real() : std::norm(value);
      if (!std::isfinite(power) || power < 0 || (inputIsPower && value.imag() != 0))
        throw std::invalid_argument("Sparse terminal power is invalid");
      if (!domain.contains(map.delay[column], map.doppler[row])) continue;
      const Rank rank{power, UINT64_MAX - (uint64_t(row) * columns + column)};
      if (selected.size() < maximum) selected.push(rank);
      else if (rank > selected.top()) { selected.pop(); selected.push(rank); }
    }
  }
  std::vector<uint64_t> result; result.reserve(selected.size());
  while (!selected.empty()) { result.push_back(UINT64_MAX - selected.top().second); selected.pop(); }
  std::sort(result.begin(), result.end()); return result;
}
std::vector<uint64_t> DirectPathCoherentExperiment::selectNativeAuditCells(const Result& result,
    const EvidenceSourceDomain& domain, uint32_t maximum) {
  if (!result.powerFallback || !maximum || maximum > 64)
    throw std::invalid_argument("Native audit selection requires power and 1..64 cells");
  const auto& current = *result.powerFallback; const auto rows = current.rows(), columns = current.cols();
  std::array<std::vector<uint64_t>, 4> ranked;
  const auto rank = [&](size_t family, const ComplexMap& power, const std::vector<uint8_t>* valid) {
    ranked[family] = selectTerminals(power, domain, maximum, true, valid);
    std::sort(ranked[family].begin(), ranked[family].end(), [&](uint64_t a, uint64_t b) {
      const double x = power.data[a / columns][a % columns].real(), y = power.data[b / columns][b % columns].real();
      return x > y || (x == y && a < b);
    });
  };
  rank(0, current, nullptr);
  ComplexMap power(rows, columns); power.delay = current.delay; power.doppler = current.doppler;
  for (size_t family = 1; family < ranked.size(); ++family) {
    const auto& bank = result.noncoherent.banks[family]; if (!bank.ready) continue;
    if (!bank.map || bank.map->delay != current.delay || bank.map->doppler != current.doppler ||
        bank.detectorPower.size() != uint64_t(rows) * columns)
      throw std::invalid_argument("Native audit NC geometry differs from current power");
    for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column)
      power.data[row][column] = bank.detectorPower[uint64_t(row) * columns + column];
    rank(family, power, &bank.validCells);
  }
  std::array<size_t, 4> next{}; std::set<uint64_t> selected;
  while (selected.size() < maximum) {
    const auto before = selected.size();
    for (size_t family = 0; family < ranked.size() && selected.size() < maximum; ++family)
      while (next[family] < ranked[family].size())
        if (selected.insert(ranked[family][next[family]++]).second) break;
    if (selected.size() == before) break;
  }
  if (selected.empty()) throw std::invalid_argument("Native audit selection domain is empty");
  return {selected.begin(), selected.end()};
}
} // namespace blah2::integration

namespace blah2::integration::coherent_replay {
namespace {
using resident::wire::Reader;
using resident::wire::Writer;
using resident::wire::require;
using resident_replay::Hash;

constexpr uint32_t magic = 0x4c525744; // DWRL, little-endian
constexpr size_t hashOffset = 400, digestOffset = 432;
constexpr size_t retainedOffset = 512, retainedDigestOffset = 992;
bool nonzero(const Hash& value) { return std::any_of(value.begin(), value.end(), [](uint8_t b) { return b != 0; }); }
Hash digest(const uint8_t* data, size_t size) { blah2::Sha256 h; h.update(data, size); return h.finishBytes(); }
void writeRetained(Writer& w, const RetainedLineage& p) {
  require(p.channelIds.size() <= 8 && p.referenceChannelIds.size() <= 8 && p.gainChannelIds.size() <= 8 && p.actualGainDb.size() <= 8,
    "Retained product channel count exceeds bound");
  w.copy(512, p.radarPlanHash.data(), 32); w.copy(544, p.frontendPlanHash.data(), 32);
  w.copy(576, p.conditioningHash.data(), 32); w.copy(608, p.referenceGaugeHash.data(), 32);
  w.u32(640, uint32_t(p.representation)); w.u32(644, uint32_t(p.reference));
  w.u32(648, p.occupiedBandwidthHz); w.u32(652, p.canonicalSampleRateHz);
  w.u64(656, p.canonicalFirstSample); w.u64(664, p.canonicalEndSample); w.u64(672, p.spatialCalibrationEpoch);
  w.u32(680, p.synchronizedChannels); w.u32(684, p.phaseCalibrated);
  const std::vector<uint32_t>* lists[] = {&p.channelIds, &p.referenceChannelIds, &p.gainChannelIds};
  for (size_t list = 0; list < 3; ++list) {
    w.u32(688 + list * 36, uint32_t(lists[list]->size()));
    for (size_t i = 0; i < lists[list]->size(); ++i) w.u32(692 + list * 36 + i * 4, lists[list]->at(i));
  }
  w.u32(796, uint32_t(p.actualGainDb.size()));
  for (size_t i = 0; i < p.actualGainDb.size(); ++i) w.f64(800 + 8 * i, p.actualGainDb[i]);
  w.u32(864, p.referenceGaugeChannelId);
}
RetainedLineage readRetained(const Reader& r) {
  RetainedLineage p;
  std::memcpy(p.radarPlanHash.data(), r.b.data + 512, 32); std::memcpy(p.frontendPlanHash.data(), r.b.data + 544, 32);
  std::memcpy(p.conditioningHash.data(), r.b.data + 576, 32); std::memcpy(p.referenceGaugeHash.data(), r.b.data + 608, 32);
  require(r.u32(640) <= uint32_t(RetainedLineage::Representation::powerOnly) &&
    r.u32(644) <= uint32_t(RetainedLineage::Reference::arraySynthesized) && r.u32(680) <= 1 && r.u32(684) <= 1,
    "Retained product capability encoding invalid");
  p.representation = RetainedLineage::Representation(r.u32(640)); p.reference = RetainedLineage::Reference(r.u32(644));
  p.occupiedBandwidthHz = r.u32(648); p.canonicalSampleRateHz = r.u32(652);
  p.canonicalFirstSample = r.u64(656); p.canonicalEndSample = r.u64(664); p.spatialCalibrationEpoch = r.u64(672);
  p.synchronizedChannels = r.u32(680); p.phaseCalibrated = r.u32(684);
  std::vector<uint32_t>* lists[] = {&p.channelIds, &p.referenceChannelIds, &p.gainChannelIds};
  for (size_t list = 0; list < 3; ++list) {
    const auto count = r.u32(688 + list * 36); require(count <= 8, "Retained product channel count exceeds bound");
    for (size_t i = 0; i < count; ++i) lists[list]->push_back(r.u32(692 + list * 36 + i * 4));
  }
  require(r.u32(796) <= 8, "Retained product gain count exceeds bound");
  for (size_t i = 0; i < r.u32(796); ++i) p.actualGainDb.push_back(r.f64(800 + 8 * i));
  p.referenceGaugeChannelId = r.u32(864);
  return p;
}
resident::ConstBytes block(const Reader& r, uint32_t kind) {
  const size_t descriptor = 512 + 24 * (kind - 1);
  require(r.u32(descriptor) == kind && !r.u32(descriptor + 4), "Replay snapshot block descriptor invalid");
  const auto offset = r.u64(descriptor + 8), length = r.u64(descriptor + 16);
  require(offset >= resident_replay::headerBytes && offset <= r.b.size && length <= r.b.size - offset,
    "Replay snapshot block outside input");
  return {r.b.data + size_t(offset), size_t(length)};
}
resident::Config snapshotConfig(const uint8_t* bytes, size_t size) {
  const Reader r{{bytes, size}};
  require(r.u32(0) == 0x52505331 && r.u32(4) == resident_replay::version &&
    r.u32(8) == resident_replay::headerBytes && r.u32(12) == 20 && r.u64(16) == size,
    "Replay snapshot envelope invalid");
  const auto metadata = block(r, uint32_t(resident_replay::BlockKind::postprocessMetadata));
  const Reader m{metadata};
  const auto rows = r.u32(76), columns = r.u32(80);
  require(rows && columns && rows <= 65535 && columns <= 65535, "Replay snapshot geometry invalid");
  const size_t doppler = track_before_detect::postprocessAxesWord * 4, delays = doppler + size_t(rows) * 8;
  m.range(doppler, size_t(rows) * 8); m.range(delays, size_t(columns) * 4);
  return resident::decodeConfig(block(r, uint32_t(resident_replay::BlockKind::configuration)),
    {metadata.data + delays, size_t(columns) * 4}, {metadata.data + doppler, size_t(rows) * 8});
}
}

Hash retainedLineageHash(const RetainedLineage& lineage) {
  std::vector<uint8_t> bytes(retainedDigestOffset, 0); Writer writer{{bytes.data(), bytes.size()}};
  writeRetained(writer, lineage); return digest(bytes.data() + retainedOffset, bytes.size() - retainedOffset);
}
namespace {
RetainedLineage canonicalLineage(const pipeline::NativeCafIdentity& frame,
    const RecordingContext& context, const std::string& gainProvenance,
    const std::vector<double>& actualGains, bool sourceQualified,
    RetainedLineage::Representation representation) {
  RetainedLineage result;
  const auto hash = [](const std::string& value) {
    return value.empty() ? Hash{} : digest(reinterpret_cast<const uint8_t*>(value.data()), value.size());
  };
  result.radarPlanHash = hash(frame.resolvedProductPlan);
  result.frontendPlanHash = hash(frame.resolvedFrontendPlan);
  result.conditioningHash = hash(frame.referenceConditioningIdentity);
  result.referenceGaugeHash = hash(frame.referenceGaugeIdentity);
  result.representation = representation;
  result.channelIds = frame.channelIds; result.referenceChannelIds = frame.referenceChannelIds;
  result.reference = frame.arrayReference ? RetainedLineage::Reference::arraySynthesized : RetainedLineage::Reference::dedicated;
  result.occupiedBandwidthHz = frame.occupiedBandwidthHz;
  result.canonicalSampleRateHz = frame.sampleRateHz;
  if (frame.inputSamplesPerOutput && frame.samples) {
    result.canonicalFirstSample = frame.firstInputSample / frame.inputSamplesPerOutput;
    if (frame.samples <= UINT64_MAX - result.canonicalFirstSample)
      result.canonicalEndSample = result.canonicalFirstSample + frame.samples;
  }
  if (frame.pilotAnchorChannel) result.referenceGaugeChannelId = *frame.pilotAnchorChannel;
  const auto contains = [](const auto& source, const auto& selected) {
    return !selected.empty() && std::all_of(selected.begin(), selected.end(), [&](auto channel) {
      return std::find(source.begin(), source.end(), channel) != source.end();
    });
  };
  const bool roles = contains(context.referenceChannels, frame.referenceChannelIds) &&
    contains(context.surveillanceChannels, frame.channelIds) &&
    context.referenceMode == (frame.arrayReference ? "array_eigenbeam" : "dedicated");
  const bool gains = sourceQualified && roles &&
    (gainProvenance == "sample-aligned-readback" || gainProvenance == "sample-aligned-receiver-header");
  if (gains) {
    result.actualGainDb = actualGains;
    for (size_t channel = 0; channel < result.actualGainDb.size(); ++channel) result.gainChannelIds.push_back(uint32_t(channel));
  }
  const uint64_t span = uint64_t(frame.samples) * frame.inputSamplesPerOutput;
  const bool interval = frame.samplePositionAvailable && frame.samples && frame.inputSamplesPerOutput &&
    frame.captureEndSample > frame.captureFirstSample && frame.captureEndSample - frame.captureFirstSample == span &&
    frame.firstInputSample >= frame.captureFirstSample && frame.firstInputSample - frame.captureFirstSample < frame.inputSamplesPerOutput &&
    frame.endInputSample >= frame.firstInputSample && frame.endInputSample - frame.firstInputSample == uint64_t(frame.samples - 1) * frame.inputSamplesPerOutput &&
    uint64_t(frame.sampleRateHz) * frame.inputSamplesPerOutput == frame.captureSampleRateHz;
  // Pilot quality is per-CPI evidence, not stable lineage or spatial calibration.
  result.synchronizedChannels = gains && interval;
  return result;
}
}
RetainedLineage canonicalRetainedLineage(const pipeline::NativeCafIdentity& frame,
    const RecordingProvenance& recorded, RetainedLineage::Representation representation) {
  uint64_t retainedSamples = 0;
  bool schedule = !recorded.frames.empty();
  for (const auto& run : recorded.frames) {
    if (!run.count || !run.repeat || run.count > (UINT64_MAX - retainedSamples) / run.repeat) { schedule = false; break; }
    retainedSamples += run.count * run.repeat;
  }
  const bool sourceQualified = recorded.acquisitionIntegrityValid && recorded.acquisitionHashTrusted &&
    frame.captureEpoch && frame.captureEpoch == recorded.epoch &&
    recorded.sourceSampleAvailable && schedule && frame.captureFirstSample >= recorded.sourceFirstSample &&
    frame.captureEndSample >= recorded.sourceFirstSample &&
    frame.captureEndSample - recorded.sourceFirstSample <= retainedSamples;
  return canonicalLineage(frame, recorded.acquisitionContext, recorded.gainProvenance,
    recorded.perChannelGainDb, sourceQualified, representation);
}
RetainedLineage canonicalRetainedLineage(const pipeline::NativeCafIdentity& frame,
    RetainedLineage::Representation representation) {
  if (!frame.liveAcquisition || !frame.liveAcquisition->metadata)
    return canonicalLineage(frame, {}, {}, {}, false, representation);
  const auto& live = *frame.liveAcquisition;
  const auto& metadata = *live.metadata;
  const auto sha = [](const std::string& value) { return value.size() == 64 &&
    value.find_first_not_of("0123456789abcdef") == std::string::npos; };
  const bool sourceQualified = live.sessionId && frame.publicationSequence &&
    !frame.processingBackendIdentity.empty() && sha(metadata.context.configurationSha256) &&
    sha(metadata.context.codeSha256) && live.tuningHz && live.captureEpoch == frame.captureEpoch &&
    live.firstSample == frame.captureFirstSample && live.endSample == frame.captureEndSample &&
    live.sampleRateHz == frame.captureSampleRateHz;
  return canonicalLineage(frame, metadata.context, metadata.gainProvenance,
    metadata.perChannelGainDb, sourceQualified, representation);
}
bool sameRetainedLineage(const std::optional<RetainedLineage>& a, const std::optional<RetainedLineage>& b) {
  if (bool(a) != bool(b)) return false;
  if (!a) return true;
  auto left = *a, right = *b;
  left.canonicalFirstSample = right.canonicalFirstSample = 0;
  left.canonicalEndSample = right.canonicalEndSample = 0;
  return retainedLineageHash(left) == retainedLineageHash(right);
}
namespace {
RetainedAdmission admitProduct(const RetainedLineage& p, RetainedLineage::Representation actual,
    const std::vector<uint32_t>& channels, uint32_t sourceRate, uint64_t sourceTuning,
    uint64_t sourceFirst, uint64_t sourceEnd, uint64_t sequence, bool gainIdentityAvailable) {
  const auto refuse = [](const char* reason) { return RetainedAdmission{false, false, reason, reason}; };
  if ((actual != RetainedLineage::Representation::complexFloat32 && actual != RetainedLineage::Representation::complexFloat64) ||
      p.representation != actual) return refuse("retained_complex_representation_unavailable_or_mismatched");
  if (!nonzero(p.radarPlanHash)) return refuse("radar_plan_identity_unavailable");
  if (!nonzero(p.frontendPlanHash)) return refuse("frontend_plan_identity_unavailable");
  const auto unique = [](const std::vector<uint32_t>& ids) {
    if (ids.empty() || ids.size() > 8) return false;
    auto sorted = ids; std::sort(sorted.begin(), sorted.end());
    return std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end();
  };
  if (!unique(channels) || p.channelIds != channels || !unique(p.referenceChannelIds))
    return refuse("physical_channel_order_unavailable_or_mismatched");
  if ((p.reference != RetainedLineage::Reference::dedicated && p.reference != RetainedLineage::Reference::arraySynthesized) ||
      (p.reference == RetainedLineage::Reference::dedicated && (p.referenceChannelIds.size() != 1 ||
        std::find(channels.begin(), channels.end(), p.referenceChannelIds.front()) != channels.end())) ||
      (p.reference == RetainedLineage::Reference::arraySynthesized && p.referenceChannelIds.size() < 2))
    return refuse("reference_channel_roles_unavailable_or_mismatched");
  if (!nonzero(p.conditioningHash) || !nonzero(p.referenceGaugeHash)) return refuse("reference_gauge_or_conditioning_unavailable");
  if (!sourceRate || !sourceTuning || !sequence || sourceEnd <= sourceFirst ||
      !p.canonicalSampleRateHz || p.canonicalEndSample <= p.canonicalFirstSample ||
      !p.occupiedBandwidthHz || p.occupiedBandwidthHz > p.canonicalSampleRateHz)
    return refuse("exact_interval_or_bandwidth_unavailable");
  if (!gainIdentityAvailable || !unique(p.gainChannelIds) || p.gainChannelIds.size() != p.actualGainDb.size() ||
      std::any_of(p.actualGainDb.begin(), p.actualGainDb.end(), [](double gain) { return !std::isfinite(gain); }))
    return refuse("gain_calibration_lineage_unavailable");
  for (const auto* ids : {&channels, &p.referenceChannelIds}) for (auto id : *ids)
    if (std::find(p.gainChannelIds.begin(), p.gainChannelIds.end(), id) == p.gainChannelIds.end())
      return refuse("gain_channel_lineage_mismatched");
  if (std::find(p.gainChannelIds.begin(), p.gainChannelIds.end(), p.referenceGaugeChannelId) == p.gainChannelIds.end())
    return refuse("reference_gauge_channel_unavailable");
  if (!p.synchronizedChannels) return refuse("synchronized_channels_unavailable");
  RetainedAdmission result; result.coherent = true; result.coherentUnavailable.clear();
  if (channels.size() < 2) result.spatialUnavailable = "multiple_surveillance_channels_unavailable";
  else if (!p.phaseCalibrated || !p.spatialCalibrationEpoch) result.spatialUnavailable = "spatial_phase_calibration_unavailable";
  else { result.spatial = true; result.spatialUnavailable.clear(); }
  return result;
}
}
RetainedAdmission admitRetained(const Sidecar& source, RetainedLineage::Representation actual,
    const std::vector<uint32_t>& channels) {
  const auto refuse = [](const char* reason) { return RetainedAdmission{false, false, reason, reason}; };
  if (!source.retainedLineage) return refuse("retained_product_lineage_unavailable");
  if (!nonzero(source.sourceHash) || !nonzero(source.rfHash) || !nonzero(source.identity.rawIqHash))
    return refuse("source_identity_unavailable");
  if (!nonzero(source.identity.configHash) || !nonzero(source.identity.moduleHash) || !nonzero(source.identity.deviceHash))
    return refuse("backend_identity_unavailable");
  return admitProduct(*source.retainedLineage, actual, channels, source.sampleRateHz, source.tuningHz,
    source.firstSample, source.endSample, source.identity.consumedSequence ? source.identity.logicalFrame : 0,
    source.gainCalibrationEpoch);
}
RetainedAdmission admitRetained(const pipeline::NativeCafIdentity& frame, RetainedLineage::Representation actual) {
  const auto refuse = [](const char* reason) { return RetainedAdmission{false, false, reason, reason}; };
  if (!frame.liveAcquisition || !frame.liveAcquisition->metadata || !frame.liveAcquisition->sessionId)
    return refuse("live_acquisition_identity_unavailable");
  if (frame.processingBackendIdentity.empty()) return refuse("backend_identity_unavailable");
  const auto& source = *frame.liveAcquisition;
  const auto lineage = canonicalRetainedLineage(frame, actual);
  return admitProduct(lineage, actual, frame.channelIds, source.sampleRateHz, source.tuningHz,
    source.firstSample, source.endSample, frame.publicationSequence, true);
}
RetainedAdmission admitRetained(const pipeline::NativeCafIdentity& frame, const Sidecar& source,
    const RecordingProvenance& recorded, RetainedLineage::Representation actual) {
  const auto refuse = [](const char* reason) { return RetainedAdmission{false, false, reason, reason}; };
  const auto hex = [](const Hash& value) {
    constexpr char digits[] = "0123456789abcdef"; std::string result;
    for (auto byte : value) { result += digits[byte >> 4]; result += digits[byte & 15]; }
    return result;
  };
  if (!recorded.acquisitionIntegrityValid || !recorded.acquisitionHashTrusted ||
      hex(source.sourceHash) != recorded.recordingSha256 || hex(source.rfHash) != recorded.acquisitionSha256 ||
      source.captureEpoch != recorded.epoch || source.gainCalibrationEpoch != recorded.epoch ||
      source.captureEpoch != frame.captureEpoch || source.firstSample != frame.captureFirstSample ||
      source.endSample != frame.captureEndSample || source.sampleRateHz != frame.captureSampleRateHz)
    return refuse("recorded_acquisition_identity_mismatched");
  if (frame.processingBackendIdentity.empty()) return refuse("backend_identity_unavailable");
  const auto lineage = canonicalRetainedLineage(frame, recorded, actual);
  if (source.retainedLineage && retainedLineageHash(*source.retainedLineage) != retainedLineageHash(lineage))
    return refuse("retained_canonical_lineage_mismatched");
  return admitProduct(lineage, actual, frame.channelIds, source.sampleRateHz, source.tuningHz,
    source.firstSample, source.endSample, source.identity.logicalFrame, source.gainCalibrationEpoch);
}

std::filesystem::path sidecarPath(const std::filesystem::path& snapshot) {
  require(snapshot.extension() == ".vwrps", "Snapshot filename must end in .vwrps");
  return snapshot.string() + ".vwrl";
}

std::vector<uint8_t> encodeSidecar(const Sidecar& sidecar, const uint8_t* snapshot, size_t snapshotSize) {
  require(snapshot && snapshotSize >= resident_replay::headerBytes && snapshotSize <= resident_replay::byteLimit,
    "Snapshot binding outside bound");
  const auto& id = sidecar.identity;
  require(id.epoch && id.logicalFrame && id.generation && id.consumedSequence && nonzero(id.configHash) &&
    nonzero(id.moduleHash) && nonzero(id.rawIqHash) && nonzero(id.deviceHash) && nonzero(sidecar.sourceHash) &&
    nonzero(sidecar.rfHash) && sidecar.firstSample < sidecar.endSample &&
    sidecar.tuningHz && sidecar.gainCalibrationEpoch && sidecar.sampleRateHz &&
    !sidecar.actualGainDb.empty() && sidecar.actualGainDb.size() <= 8, "Replay sidecar lineage incomplete");
  for (double gain : sidecar.actualGainDb) require(std::isfinite(gain), "Replay sidecar gain invalid");
  std::vector<uint8_t> result(sidecar.retainedLineage ? retainedSidecarBytes : sidecarBytes, 0); Writer w{{result.data(), result.size()}};
  w.u32(0, magic); w.u32(4, sidecar.retainedLineage ? retainedSidecarVersion : sidecarVersion); w.u32(8, uint32_t(result.size())); w.u32(12, uint32_t(sidecar.actualGainDb.size()));
  const uint64_t values[] = {id.epoch,id.logicalFrame,id.generation,id.consumedSequence,id.signalTimestampMs,id.trackerTransaction,
    sidecar.captureEpoch,sidecar.firstSample,sidecar.endSample,sidecar.tuningHz,sidecar.gainCalibrationEpoch};
  for (size_t i = 0; i < std::size(values); ++i) w.u64(16 + 8 * i, values[i]);
  w.u32(104, sidecar.sampleRateHz);
  w.copy(112, id.configHash.data(), 32); w.copy(144, id.moduleHash.data(), 32); w.copy(176, id.rawIqHash.data(), 32); w.copy(208, id.deviceHash.data(), 32);
  w.copy(240, sidecar.sourceHash.data(), 32); w.copy(272, sidecar.rfHash.data(), 32); const auto snapshotDigest = digest(snapshot, snapshotSize); w.copy(hashOffset, snapshotDigest.data(), 32);
  for (size_t i = 0; i < sidecar.actualGainDb.size(); ++i) w.f64(304 + 8 * i, sidecar.actualGainDb[i]);
  const auto recordDigest = digest(result.data(), digestOffset); w.copy(digestOffset, recordDigest.data(), 32);
  if (sidecar.retainedLineage) {
    writeRetained(w, *sidecar.retainedLineage);
    const auto retainedDigest = digest(result.data(), retainedDigestOffset); w.copy(retainedDigestOffset, retainedDigest.data(), 32);
  }
  return result;
}

Sidecar decodeBoundSidecar(const uint8_t* data, size_t bytes, const Hash& parentHash) {
  require(data && (bytes == sidecarBytes || bytes == retainedSidecarBytes) && nonzero(parentHash),
    "Replay sidecar input bound differs");
  const Reader r{{data, bytes}}; require(r.u32(0) == magic &&
    ((r.u32(4) == sidecarVersion && bytes == sidecarBytes) || (r.u32(4) == retainedSidecarVersion && bytes == retainedSidecarBytes)) &&
    r.u32(8) == bytes && r.u32(12) > 0 && r.u32(12) <= 8,
    "Replay sidecar envelope invalid");
  Hash expected; std::memcpy(expected.data(), data + digestOffset, expected.size());
  require(expected == digest(data, digestOffset), "Replay sidecar digest differs");
  Sidecar result;
  if (bytes == retainedSidecarBytes) {
    std::memcpy(expected.data(), data + retainedDigestOffset, expected.size());
    require(expected == digest(data, retainedDigestOffset), "Retained product lineage digest differs");
    result.retainedLineage = readRetained(r);
  }
  uint64_t values[11]{}; for (size_t i = 0; i < std::size(values); ++i) values[i] = r.u64(16 + 8 * i);
  result.identity = {values[0],values[1],values[2],values[3],values[4],values[5]};
  result.captureEpoch=values[6]; result.firstSample=values[7]; result.endSample=values[8]; result.tuningHz=values[9]; result.gainCalibrationEpoch=values[10]; result.sampleRateHz=r.u32(104);
  std::memcpy(result.identity.configHash.data(), data + 112, 32); std::memcpy(result.identity.moduleHash.data(), data + 144, 32);
  std::memcpy(result.identity.rawIqHash.data(), data + 176, 32); std::memcpy(result.identity.deviceHash.data(), data + 208, 32);
  std::memcpy(result.sourceHash.data(), data + 240, 32); std::memcpy(result.rfHash.data(), data + 272, 32); std::memcpy(result.snapshotHash.data(), data + hashOffset, 32);
  for (uint32_t i = 0; i < r.u32(12); ++i) result.actualGainDb.push_back(r.f64(304 + 8 * i));
  require(result.snapshotHash == parentHash, "Replay sidecar snapshot binding differs");
  const auto& id = result.identity;
  require(id.epoch && id.logicalFrame && id.generation && id.consumedSequence &&
    nonzero(id.configHash) && nonzero(id.moduleHash) && nonzero(id.rawIqHash) &&
    nonzero(id.deviceHash) && nonzero(result.sourceHash) && nonzero(result.rfHash) &&
    result.firstSample < result.endSample && result.tuningHz && result.gainCalibrationEpoch &&
    result.sampleRateHz, "Replay sidecar lineage incomplete");
  for (double gain : result.actualGainDb) require(std::isfinite(gain), "Replay sidecar gain invalid");
  return result;
}
Sidecar decodeSidecar(const uint8_t* data, size_t bytes, const uint8_t* snapshot, size_t snapshotSize) {
  require(snapshot && snapshotSize >= resident_replay::headerBytes && snapshotSize <= resident_replay::byteLimit,
    "Replay sidecar input bound differs");
  return decodeBoundSidecar(data, bytes, digest(snapshot, snapshotSize));
}

void writeSidecarExclusive(const std::filesystem::path& snapshot, const Sidecar& sidecar) {
  std::ifstream input(snapshot, std::ios::binary | std::ios::ate); require(bool(input), "Cannot open replay snapshot for sidecar");
  const auto size = input.tellg(); require(size >= std::streamoff(resident_replay::headerBytes) && size <= std::streamoff(resident_replay::byteLimit), "Replay snapshot size invalid");
  std::vector<uint8_t> bytes(static_cast<size_t>(size)); input.seekg(0); require(bool(input.read(reinterpret_cast<char*>(bytes.data()), size)), "Cannot read replay snapshot for sidecar");
  const auto encoded = encodeSidecar(sidecar, bytes.data(), bytes.size()); const auto destination = sidecarPath(snapshot);
  const int fd = open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600); if (fd < 0) throw std::runtime_error("Cannot exclusively create replay lineage sidecar: " + destination.string());
  try { size_t done = 0; while (done < encoded.size()) { const auto count = write(fd, encoded.data() + done, encoded.size() - done); if (count <= 0) throw std::runtime_error("Cannot write replay lineage sidecar"); done += size_t(count); }
    if (fsync(fd) || close(fd)) throw std::runtime_error("Cannot sync replay lineage sidecar");
  } catch (...) { close(fd); unlink(destination.c_str()); throw; }
}

std::vector<uint8_t> readSidecar(const std::filesystem::path& snapshot) {
  const auto path = sidecarPath(snapshot); std::ifstream input(path, std::ios::binary | std::ios::ate); require(bool(input), "Replay lineage sidecar missing");
  const auto size = input.tellg(); require(size == std::streamoff(sidecarBytes) || size == std::streamoff(retainedSidecarBytes),
    "Replay lineage sidecar size differs"); std::vector<uint8_t> result(static_cast<size_t>(size)); input.seekg(0);
  require(bool(input.read(reinterpret_cast<char*>(result.data()), result.size())) && input.peek() == std::char_traits<char>::eof(), "Replay lineage sidecar read incomplete"); return result;
}

ValidatedSnapshot loadValidatedSnapshot(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  require(bool(input), "Cannot open replay snapshot");
  const auto end = input.tellg();
  require(end >= std::streamoff(resident_replay::headerBytes) &&
    end <= std::streamoff(resident_replay::byteLimit), "Replay snapshot size invalid");
  std::vector<uint8_t> bytes(static_cast<size_t>(end)); input.seekg(0);
  require(bool(input.read(reinterpret_cast<char*>(bytes.data()), end)) &&
    input.peek() == std::char_traits<char>::eof(), "Replay snapshot read incomplete");
  const auto sidecarBytesOnDisk = readSidecar(path);
  return decodeValidatedSnapshot(bytes.data(), bytes.size(), sidecarBytesOnDisk.data(), sidecarBytesOnDisk.size());
}

ValidatedSnapshot decodeValidatedSnapshot(const uint8_t* bytes, size_t size,
    const uint8_t* sidecarBytesOnDisk, size_t sidecarSize) {
  require(bytes && sidecarBytesOnDisk && size >= resident_replay::headerBytes &&
    size <= resident_replay::byteLimit, "Replay snapshot size invalid");
  const auto sidecar = decodeSidecar(sidecarBytesOnDisk, sidecarSize, bytes, size);
  const auto config = snapshotConfig(bytes, size);
  require(config.replay.sourceHash == sidecar.sourceHash &&
    config.replay.rfHash == sidecar.rfHash &&
    config.replay.actualGainDb == sidecar.actualGainDb &&
    uint64_t(config.sampleRate) == sidecar.sampleRateHz &&
    uint64_t(config.replay.frequencyHz) == sidecar.tuningHz,
    "Replay sidecar RF/config identity differs");
  return {sidecar, config, resident_replay::decode(bytes, size, config, sidecar.identity)};
}

ExperimentReader::DecodedFrame ExperimentReader::decodeCanonical(const pipeline::NativeCafView& view,
    Sidecar source, RetainedAdmission admitted) const {
  const bool selectedProjectionOnly = config_.selectedBeamProjection && view.selectedProjectionOnly;
  require((selectedProjectionOnly ? view.maps.empty() : !view.maps.empty() && view.maps.size() <= 8 &&
      view.maps.size() == view.channelIds.size()) && view.channelIds == config_.channelIds && view.fused &&
    view.samples && view.correlationSamples && view.sampleRateHz &&
    source.retainedLineage, "Canonical retained product geometry unavailable");
  require(!selectedProjectionOnly || (config_.migrationRates.empty() &&
    config_.spatialCoefficients.empty()),
    "Selected projection-only ingress forbids migration and spatial coefficients");
  for (const auto* identity : {&view.resolvedProductPlan, &view.resolvedFrontendPlan,
      &view.referenceConditioningIdentity, &view.referenceGaugeIdentity, &view.processingBackendIdentity})
    require(identity->size() <= (1u << 20), "Canonical retained identity exceeds bound");
  DecodedFrame decoded; decoded.source = std::move(source); decoded.canonicalSource = view;
  decoded.sequence = decoded.source.identity.logicalFrame;
  decoded.firstSample = decoded.source.retainedLineage->canonicalFirstSample;
  decoded.endSample = decoded.source.retainedLineage->canonicalEndSample;
  decoded.sampleRateHz = view.sampleRateHz; decoded.correlationSamples = view.correlationSamples;
  decoded.carrierHz = view.frequencyHz; decoded.referenceConditioningBandwidthHz = view.referenceConditioningBandwidthHz;
  decoded.integrationMotionBins = view.integrationMotionBins;
  decoded.integrationBeamTolerance = view.integrationBeamTolerance; decoded.beamCount = view.beamCount;
  decoded.admission = std::move(admitted);
  if (!view.pilotAnchorChannel || *view.pilotAnchorChannel != config_.anchorChannelId)
    decoded.admission = {false, false, "reference_gauge_channel_mismatched", "reference_gauge_channel_mismatched"};
  const auto rows = uint32_t(view.fused->data.size());
  const auto columns = rows ? uint32_t(view.fused->data.front().size()) : 0;
  const bool acceleratedMigration = !config_.migrationRates.empty() &&
    migration_ && migration_->exactFloat64Available();
  require(rows >= 3 && rows <= ((acceleratedMigration || config_.selectedBeamProjection) ? 1023u : 511u) && columns && columns <= 4096 &&
    uint64_t(rows) * columns <= config_.maximumCells,
    "Canonical retained CAF dimensions exceed bounds");
  require(view.localDftPhaseOriginTwiceSamples == uint64_t(rows - 1) * view.correlationSamples,
    "Canonical retained local DFT phase-origin identity differs from CAF geometry");
  if (!selectedProjectionOnly) {
    for (const auto* map : view.maps) {
      require(map && map->data.size() == rows && (!rows || map->data.front().size() == columns) &&
        map->delay.size() == columns && map->doppler.size() == rows &&
        map->delay == view.fused->delay && map->doppler == view.fused->doppler, "Canonical retained CAF axes differ");
      for (const auto& row : map->data) {
        require(row.size() == columns, "Canonical retained CAF storage differs");
        for (auto z : row) require(std::isfinite(z.real()) && std::isfinite(z.imag()), "Canonical retained CAF is nonfinite");
      }
      decoded.caf.push_back(*map);
    }
  }
  decoded.power = std::make_unique<DirectPathCoherentExperiment::ComplexMap>(rows, columns);
  decoded.power->delay = view.fused->delay; decoded.power->doppler = view.fused->doppler;
  require(view.fused->data.size() == rows, "Canonical retained fallback storage differs");
  for (uint32_t row = 0; row < rows; ++row) {
    require(view.fused->data[row].size() == columns, "Canonical retained fallback row differs");
    for (uint32_t column = 0; column < columns; ++column) {
      const auto amplitude = view.fused->data[row][column]; const double power = std::norm(amplitude);
      require(std::isfinite(power), "Canonical retained fallback power is nonfinite");
      decoded.power->data[row][column] = {power, 0};
    }
  }
  // Keep the noncoherent arm on the same immutable spatial projection as the
  // coherent arm.  A cellwise fused winner is not the fixed projection used
  // below and would make native and resident-snapshot replay disagree.
  if (decoded.admission.coherent && config_.matchedProjectionPower &&
      !config_.selectedBeamProjection) {
    require(decoded.caf.size() == config_.spatialCoefficients.size(),
      "Canonical matched projection channel geometry differs");
    for (uint32_t row = 0; row < rows; ++row)
      for (uint32_t column = 0; column < columns; ++column) {
        DirectPathCoherentExperiment::Complex projected{};
        for (size_t channel = 0; channel < decoded.caf.size(); ++channel)
          projected += config_.spatialCoefficients[channel] * decoded.caf[channel].data[row][column];
        decoded.power->data[row][column] = {std::norm(projected), 0};
      }
  }
  if (view.beamCount) {
    require(view.beamIds.size() == size_t(rows) * columns &&
      std::all_of(view.beamIds.begin(), view.beamIds.end(), [&](uint32_t id) { return id && id <= view.beamCount; }),
      "Canonical retained beam labels unavailable or invalid");
    decoded.beams = view.beamIds;
  } else { require(view.beamIds.empty(), "Canonical noncoherent product carries invented beam labels");
    decoded.beams.assign(size_t(rows) * columns, 0); }
  if (config_.selectedBeamProjection) {
    require(view.selectedComplex && view.beamCount == config_.declaredSpatialTrials &&
      view.selectedComplex->delay == view.fused->delay && view.selectedComplex->doppler == view.fused->doppler &&
      view.selectedComplex->data.size() == rows,
      "Canonical producer did not retain selected complex projection");
    for (const auto& row : view.selectedComplex->data) require(row.size() == columns &&
      std::all_of(row.begin(), row.end(), [](auto z) { return std::isfinite(z.real()) && std::isfinite(z.imag()); }),
      "Canonical selected complex projection is invalid");
    decoded.selectedComplex = std::make_unique<DirectPathCoherentExperiment::ComplexMap>(*view.selectedComplex);
  }
  decoded.frame = {decoded.source.captureEpoch, decoded.sequence, decoded.firstSample, decoded.endSample,
    view.frequencyHz, decoded.source.gainCalibrationEpoch, decoded.sampleRateHz, true, true};
  decoded.frame.gainCalibrationEpochAvailable = bool(view.liveAcquisition);
  if (view.directPathPilot && decoded.admission.coherent && (!usesSpatialSum() || decoded.admission.spatial)) {
    const auto z = *view.directPathPilot; const double coherence = std::norm(z);
    require(std::isfinite(coherence) && coherence <= 1 + 1e-9, "Canonical retained pilot normalization differs");
    if (coherence > 0) decoded.pilot = DirectPathCoherentExperiment::Pilot{
      decoded.frame, config_.anchorChannelId, z, std::min(1., coherence)};
  }
  // Empty CAF input is permitted only for this exact selected projection
  // contract; DirectPathCoherentExperiment consumes selectedComplex rather
  // than reconstructing a per-channel spatial sum.
  return decoded;
}

ExperimentReader::PreparedFrame ExperimentReader::prepareRecorded(const pipeline::NativeCafView& view,
    Sidecar source, const RecordingProvenance& recorded) const {
  require(!view.liveAcquisition && recorded.acquisitionIntegrityValid && recorded.acquisitionHashTrusted &&
    DirectPathCoherentExperiment::planSha256(source.sourceHash) == recorded.recordingSha256 &&
    DirectPathCoherentExperiment::planSha256(source.rfHash) == recorded.acquisitionSha256 &&
    source.captureEpoch == recorded.epoch && source.gainCalibrationEpoch == recorded.epoch,
    "Canonical retained recording/source authentication differs");
  // Map topology belongs to decodeCanonical: selected-projection-only output
  // intentionally carries no channel maps but has the same source identity.
  require(view.channelIds == config_.channelIds && view.fused && view.samples && view.correlationSamples && view.sampleRateHz &&
    view.captureEpoch == source.captureEpoch && view.captureFirstSample == source.firstSample &&
    view.captureEndSample == source.endSample && view.captureSampleRateHz == source.sampleRateHz,
    "Canonical retained product/source identity differs");
  const auto lineage = canonicalRetainedLineage(view, recorded, RetainedLineage::Representation::complexFloat64);
  require(!source.retainedLineage || retainedLineageHash(*source.retainedLineage) == retainedLineageHash(lineage),
    "Canonical retained product carries stale producer lineage");
  source.retainedLineage = lineage;
  const auto admitted = admitRetained(view, source, recorded, RetainedLineage::Representation::complexFloat64);
  return PreparedFrame(this, std::make_shared<DecodedFrame>(decodeCanonical(view, std::move(source), admitted)));
}

std::vector<ExperimentReader::RateResult> ExperimentReader::appendPrepared(PreparedFrame prepared,
    utility::FixedExecutor* familyExecutor) {
  require(prepared.owner_ == this && prepared.frame_, "Prepared replay frame belongs to another reader or was consumed");
  return appendDecoded(std::move(*prepared.frame_),
    reduction_ && reduction_->exactFloat64Available() ? familyExecutor : nullptr);
}

OrderedRecordingExperiment::OrderedRecordingExperiment(ExperimentReader& reader, Consumer consumer)
  : reader_(reader), consumer_(std::move(consumer)), executor_(2) {
  if (!consumer_) throw std::invalid_argument("Offline experiment consumer unavailable");
}
OrderedRecordingExperiment::~OrderedRecordingExperiment() { if (pending_.valid()) pending_.wait(); }
double OrderedRecordingExperiment::milliseconds(Clock::duration elapsed) {
  return std::chrono::duration<double, std::milli>(elapsed).count();
}
void OrderedRecordingExperiment::rethrowFailure() const { if (failure_) std::rethrow_exception(failure_); }
void OrderedRecordingExperiment::join() {
  if (!pending_.valid()) return;
  const auto began = Clock::now();
  pending_.get(); // Synchronizes owned results/timing and propagates fail-stop errors.
  statistics_.joinMilliseconds += milliseconds(Clock::now() - began);
  consumer_(std::move(results_), timing_); ++statistics_.completed;
}
void OrderedRecordingExperiment::admit(const pipeline::NativeCafView& view, Sidecar source,
    const RecordingProvenance& recorded, Clock::time_point cpiStarted) {
  rethrowFailure();
  try {
    if (finished_) throw std::logic_error("Offline experiment window already drained");
    join();
    const auto decodeStarted = Clock::now();
    auto prepared = std::make_shared<ExperimentReader::PreparedFrame>(
      reader_.prepareRecorded(view, std::move(source), recorded));
    timing_ = {}; timing_.decodeMilliseconds = milliseconds(Clock::now() - decodeStarted);
    pending_ = executor_.submit([this, prepared = std::move(prepared), cpiStarted] {
      const auto began = Clock::now();
      results_ = reader_.appendPrepared(std::move(*prepared), &executor_);
      const auto ended = Clock::now();
      timing_.workMilliseconds = milliseconds(ended - began);
      timing_.evidenceLatencyMilliseconds = milliseconds(ended - cpiStarted);
    });
    ++statistics_.admitted; statistics_.maximumPending = 1;
  } catch (...) { failure_ = std::current_exception(); throw; }
}
void OrderedRecordingExperiment::finish() {
  rethrowFailure();
  try { join(); finished_ = true; }
  catch (...) { failure_ = std::current_exception(); throw; }
}

} // namespace blah2::integration::coherent_replay
