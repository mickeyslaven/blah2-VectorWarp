#include "process/integration/DirectPathCoherentExperiment.h"
#include "process/integration/RecordedCpiAdmission.h"
#include "ResidentReplayFixture.h"
#include "AdaptiveMixedGeometryFixture.h"
#include "process/ambiguity/Ambiguity.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <tuple>
#include <unistd.h>

namespace fs = std::filesystem;
namespace rr = blah2::resident_replay;
namespace cr = blah2::integration::coherent_replay;

namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class F> void rejects(F&& operation, const char* message) {
  bool rejected = false; try { operation(); } catch (const std::exception&) { rejected = true; } check(rejected, message);
}
blah2::resident::Config config() {
  blah2::resident::Config value; value.inputChannels = 2; auto& g = value.geometry;
  g.range=12; g.doppler=7; g.delays=3; g.channels=2; g.delayMin=-1; g.clutterSamples=64; g.clutterBins=4;
  value.correlation=9; value.sampleRate=128000; value.epoch=9; value.surveillanceChannels={0,1}; value.delayAxis={-1,0,1}; const double r=1.0/(63.0/128000); value.dopplerAxis={-3*r,-2*r,-r,0,r,2*r,3*r}; value.spectrumBins=64;
  value.reference.channels={0,1}; value.reference.analysisSamples=64; value.detector.enabled=true; value.detector.guard=0; value.detector.train=2; value.detector.pfa=.001; value.detector.centroidDopplerResolution=2; value.detector.integrationCpis=1;
  value.device="cpu-contract-only"; rr::test::enable(value); return value;
}
cr::Sidecar sidecar(const rr::ResidentReplaySnapshot& snapshot, const blah2::resident::Config& value, uint64_t first, uint64_t epoch = 3, uint64_t tuning = 539000000, uint64_t gain = 2) {
  cr::Sidecar result; result.identity=snapshot.identity; result.sourceHash=value.replay.sourceHash; result.rfHash=value.replay.rfHash;
  result.captureEpoch=epoch; result.firstSample=first; result.endSample=first+value.geometry.clutterSamples; result.tuningHz=tuning; result.gainCalibrationEpoch=gain; result.sampleRateHz=uint32_t(value.sampleRate); result.actualGainDb=value.replay.actualGainDb;
  rr::test::retainLineage(result, value); return result;
}
void write(const fs::path& path, const std::vector<uint8_t>& bytes) { std::ofstream output(path, std::ios::binary); output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size()); check(bool(output), "snapshot write failed"); }
void populatePilot(rr::ResidentReplaySnapshot& snapshot) {
  auto& raw=snapshot.blocks.at(uint32_t(rr::BlockKind::rawIq)-1).bytes;
  auto& reference=snapshot.blocks.at(uint32_t(rr::BlockKind::referenceIq)-1).bytes;
  blah2::resident::wire::Writer rawWriter{{raw.data(),raw.size()}}, referenceWriter{{reference.data(),reference.size()}};
  for (size_t offset=0;offset<raw.size();offset+=16) rawWriter.f64(offset,1);
  for (size_t offset=0;offset<reference.size();offset+=16) referenceWriter.f64(offset,1);
  blah2::Sha256 hash; hash.update(raw.data(),raw.size()); snapshot.identity.rawIqHash=hash.finishBytes();
}
blah2::integration::DirectPathCoherentExperiment::Config experimentConfig() {
  blah2::integration::DirectPathCoherentExperiment::Config result; result.channelIds={0,1}; result.anchorChannelId=0; result.spatialCoefficients={1/std::sqrt(2.),{0,-1/std::sqrt(2.)}}; result.temporal.minimumCoherence=.1; return result;
}
void recordedCpiMemoryAdmissionContracts() {
  namespace admission = blah2::integration::recorded_cpi;
  constexpr uint64_t gib = 1ULL << 30;
  // This is a generic two-channel complex-float CPI; it intentionally carries
  // no receiver identity. A declared 256 MiB budget admits its 187.5 MiB raw
  // allocation when the host safety reserve permits it.
  const auto accepted = admission::admit(2, 24576000, 6144000, 3072000,
    256ULL << 20, 8 * gib, UINT64_MAX);
  check(accepted.rawBytes == 196608000 && accepted.requestedBytes == 256ULL << 20 &&
    accepted.capabilityBytes == gib, "Capability-derived recorded CPI budget rejected valid dimensions");
  const auto lowRate = admission::admit(1, 1, 1, 1, 8, 1024, UINT64_MAX);
  check(lowRate.rawBytes == 8 && lowRate.capabilityBytes == 128,
    "Low-rate recorded CPI was rejected by a device-specific minimum");
  const auto wide = admission::admit(8, 100000000, 100000000, 20000000,
    2 * gib, 256 * gib, UINT64_MAX);
  check(wide.rawBytes == 1280000000 && wide.capabilityBytes == 32 * gib,
    "Wide recorded CPI was rejected by a device-specific maximum");
  rejects([&] { admission::admit(2, 24576000, 6144000, 3072000,
    128ULL << 20, 8 * gib, UINT64_MAX); },
    "Recorded CPI bypassed its declared memory budget");
  rejects([&] { admission::admit(2, 24576000, 6144000, 3072000,
    256ULL << 20, 1ULL << 30, UINT64_MAX); },
    "Recorded CPI bypassed the current host-memory capability");
  rejects([&] { admission::admit(2, 24576000, 6144001, 3072000,
    256ULL << 20, 8 * gib, UINT64_MAX); },
    "Malformed recorded CPI dimensions admitted");
  rejects([&] { admission::admit(UINT32_MAX, UINT32_MAX, 1, UINT32_MAX,
    256ULL << 20, 8 * gib, UINT64_MAX); },
    "Overflowing recorded CPI dimensions admitted");
}
void retainedAdmissionContracts() {
  using Lineage = cr::RetainedLineage;
  using Repr = Lineage::Representation;
  auto c = config(); auto snapshot = rr::test::fixture(c); populatePilot(snapshot);
  auto& caf = snapshot.blocks.at(uint32_t(rr::BlockKind::channelMaps) - 1).bytes;
  blah2::resident::wire::Writer cafWriter{{caf.data(), caf.size()}};
  for (size_t offset = 0; offset < caf.size(); offset += 8) {
    cafWriter.f32(offset, float(1 + offset / 8)); cafWriter.f32(offset + 4, -float(.25 + offset / 16.));
  }
  auto source = sidecar(snapshot, c, 9007199254741000ULL);
  const auto admit = [&](const cr::Sidecar& s) { return cr::admitRetained(s, Repr::complexFloat32, c.surveillanceChannels); };
  check(admit(source).coherent && admit(source).spatial, "Complete array-reference product refused");
  check(source.retainedLineage->radarPlanHash != source.identity.configHash &&
    source.retainedLineage->frontendPlanHash != source.retainedLineage->radarPlanHash,
    "Synthetic contract collapsed radar/frontend/backend identities");
  auto dedicated = source;
  dedicated.retainedLineage->reference = Lineage::Reference::dedicated;
  dedicated.retainedLineage->referenceChannelIds = {2};
  dedicated.retainedLineage->gainChannelIds.push_back(2);
  dedicated.retainedLineage->actualGainDb.push_back(18.5);
  check(admit(dedicated).coherent && admit(dedicated).spatial,
    "Dedicated reference was incorrectly required to be a surveillance CAF channel");
  auto dedicatedConfig = c; dedicatedConfig.inputChannels = 3;
  dedicatedConfig.reference.mode = blah2::resident::ReferenceMode::capturedDedicated;
  dedicatedConfig.reference.channels = {2};
  // Canonical retained admission above supports dedicated references; the
  // resident snapshot transport still explicitly supports array export only.
  rejects([&] { blah2::resident::encodeConfig(dedicatedConfig); },
    "Dedicated resident snapshot export bypassed its unsupported-topology guard");
  auto incomplete = dedicated; incomplete.retainedLineage->gainChannelIds.pop_back();
  incomplete.retainedLineage->actualGainDb.pop_back();
  check(admit(incomplete).coherentUnavailable == "gain_channel_lineage_mismatched",
    "Dedicated reference gained eligibility without its actual gain lineage");
  incomplete = source; std::swap(incomplete.retainedLineage->channelIds[0], incomplete.retainedLineage->channelIds[1]);
  check(!admit(incomplete).coherent, "Swapped physical channel order admitted");
  incomplete = source; incomplete.retainedLineage->radarPlanHash = {};
  check(admit(incomplete).coherentUnavailable == "radar_plan_identity_unavailable", "Backend config substituted for radar plan");
  incomplete = source; incomplete.retainedLineage->frontendPlanHash = {};
  check(admit(incomplete).coherentUnavailable == "frontend_plan_identity_unavailable", "Radar plan substituted for frontend plan");
  incomplete = source; incomplete.retainedLineage->referenceGaugeHash = {};
  check(admit(incomplete).coherentUnavailable == "reference_gauge_or_conditioning_unavailable", "Missing reference gauge admitted");
  incomplete = source; incomplete.retainedLineage->conditioningHash = {};
  check(!admit(incomplete).coherent, "Missing reference conditioning identity admitted");
  incomplete = source; incomplete.retainedLineage->representation = Repr::powerOnly;
  check(!admit(incomplete).coherent && !cr::admitRetained(incomplete, Repr::powerOnly, c.surveillanceChannels).coherent,
    "A magnitude/power product acquired retained complex phase");
  incomplete = source; incomplete.retainedLineage->representation = Repr::complexFloat64;
  check(!admit(incomplete).coherent && cr::admitRetained(incomplete, Repr::complexFloat64, c.surveillanceChannels).coherent,
    "Actual retained FP32 and FP64 representation were conflated");
  incomplete = source; incomplete.retainedLineage->canonicalEndSample = incomplete.retainedLineage->canonicalFirstSample;
  check(!admit(incomplete).coherent, "Empty exact CPI interval admitted");
  incomplete = source; incomplete.retainedLineage->actualGainDb.front() = NAN;
  check(!admit(incomplete).coherent, "Nonfinite actual gain admitted");
  incomplete = source; incomplete.retainedLineage->spatialCalibrationEpoch = 0;
  check(admit(incomplete).coherent && !admit(incomplete).spatial &&
    admit(incomplete).spatialUnavailable == "spatial_phase_calibration_unavailable", "Spatial calibration was inferred");
  incomplete = source; incomplete.retainedLineage->synchronizedChannels = false;
  check(!admit(incomplete).coherent, "Unsynchronized channels acquired coherent eligibility");
  for (unsigned field = 0; field < 5; ++field) {
    auto stale = source;
    if (field == 0) stale.retainedLineage->frontendPlanHash[0] ^= 1;
    if (field == 1) stale.retainedLineage->radarPlanHash[0] ^= 1;
    if (field == 2) stale.retainedLineage->referenceGaugeHash[0] ^= 1;
    if (field == 3) ++stale.retainedLineage->spatialCalibrationEpoch;
    if (field == 4) stale.retainedLineage->actualGainDb[0] += 1;
    check(!cr::experiment_detail::same(source, stale), "Stale retained lineage bridged coherent history");
  }
  auto advanced = source; ++advanced.retainedLineage->canonicalFirstSample; ++advanced.retainedLineage->canonicalEndSample;
  check(cr::experiment_detail::same(source, advanced), "Advancing CPI interval changed stable lineage");
  check(!cr::ExperimentReader::admission({advanced, c, snapshot}).coherent,
    "Native CPI with swapped canonical interval admitted");
  auto channelized = source; channelized.retainedLineage->canonicalSampleRateHz /= 2;
  channelized.retainedLineage->canonicalFirstSample /= 2; channelized.retainedLineage->canonicalEndSample /= 2;
  channelized.retainedLineage->occupiedBandwidthHz = channelized.retainedLineage->canonicalSampleRateHz;
  check(!cr::ExperimentReader::admission({channelized, c, snapshot}).coherent,
    "Native single-grid snapshot silently admitted a decimated canonical product");

  // These are adapter-contract fixtures: changing execution labels changes
  // backend provenance only, not the retained CAF or its capability decision.
  const auto oracle = cr::channelMaps({source, c, snapshot});
  for (const auto* backend : {"cpu", "portable-opencl", "portable-cuda", "resident-vulkan"}) {
    auto adapter = c; adapter.device = backend; rr::test::enable(adapter);
    auto retained = rr::test::fixture(adapter); populatePilot(retained);
    retained.blocks.at(uint32_t(rr::BlockKind::channelMaps) - 1).bytes = caf;
    auto lineage = sidecar(retained, adapter, source.firstSample);
    cr::ValidatedSnapshot input{lineage, adapter, retained};
    const auto decision = cr::ExperimentReader::admission(input); const auto maps = cr::channelMaps(input);
    check(decision.coherent && decision.spatial && maps.size() == oracle.size(), "Adapter changed canonical admission");
    for (size_t channel = 0; channel < maps.size(); ++channel)
      check(maps[channel].data == oracle[channel].data && maps[channel].delay == oracle[channel].delay &&
        maps[channel].doppler == oracle[channel].doppler, "Adapter changed admitted complex CAF");
  }
  auto single = dedicated; single.retainedLineage->channelIds = {0};
  for (const auto* receiver : {"HackRF", "KrakenSDR", "USRP", "SoapySDR"}) {
    auto named = c; named.device = receiver; single.identity.configHash = blah2::resident::wire::configHash(named);
    const auto decision = cr::admitRetained(single, Repr::complexFloat32, {0});
    check(decision.coherent && !decision.spatial &&
      decision.spatialUnavailable == "multiple_surveillance_channels_unavailable",
      "Single physical channel gained spatial eligibility from receiver naming");
  }
  const auto bytes = rr::encode(snapshot, c);
  auto modern = cr::encodeSidecar(source, bytes.data(), bytes.size());
  check(modern.size() == cr::retainedSidecarBytes, "Modern retained sidecar did not use bounded v2 envelope");
  const auto decoded = cr::decodeSidecar(modern.data(), modern.size(), bytes.data(), bytes.size());
  check(decoded.retainedLineage && cr::retainedLineageHash(*decoded.retainedLineage) ==
    cr::retainedLineageHash(*source.retainedLineage), "Retained sidecar lost sealed metadata");
  for (const size_t offset : {size_t(512), size_t(544), size_t(608), size_t(656), size_t(692), size_t(800), size_t(864)}) {
    auto swapped = modern; swapped[offset] ^= 1;
    rejects([&] { cr::decodeSidecar(swapped.data(), swapped.size(), bytes.data(), bytes.size()); },
      "Tampered retained identity/channel/gain/interval metadata admitted");
  }
  auto wrongGauge = source; wrongGauge.retainedLineage->referenceGaugeChannelId = 1;
  cr::ExperimentReader gaugeReader(experimentConfig());
  check(gaugeReader.appendAll({wrongGauge, c, snapshot}).front().admission.coherentUnavailable ==
    "reference_gauge_channel_mismatched", "Consumer silently changed the retained physical gauge anchor");
  auto temporal = experimentConfig(); temporal.spatialCoefficients = {1., 0.};
  temporal.temporal.delayMotionBins = temporal.temporal.dopplerMotionBins = 0;
  temporal.temporal.minimumCoherence = .99;
  auto spatial = temporal; spatial.spatialCoefficients = {1 / std::sqrt(2.), 1 / std::sqrt(2.)};
  cr::ExperimentReader oneChannel(temporal), relativePhaseRequired(spatial);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto next = rr::test::fixture(c, 1, {sequence, sequence, 1000 + sequence}); populatePilot(next);
    next.blocks.at(uint32_t(rr::BlockKind::channelMaps) - 1).bytes = caf;
    auto nextSource = sidecar(next, c, source.firstSample + (sequence - 1) * 64);
    nextSource.retainedLineage->spatialCalibrationEpoch = 0;
    const auto singleResult = oneChannel.appendAll({nextSource, c, next});
    const auto spatialResult = relativePhaseRequired.appendAll({nextSource, c, next});
    check(singleResult.front().admission.coherent && !singleResult.front().admission.spatial,
      "One-hot temporal projection lost independent capability facts");
    check(spatialResult.front().result.reason == "spatial_phase_calibration_unavailable",
      "Multichannel contributing sum escaped relative phase admission");
    if (sequence == 8) for (size_t bank = 0; bank < 3; ++bank) {
      const auto cell = singleResult.front().result.coherentAt(bank, 3 * c.geometry.delays + 1);
      const auto expected = oracle[0].data[3][1] * std::sqrt(double(2u << bank));
      check(cell.valid && std::abs(cell.amplitude - expected) < 1e-10 * std::max(1., std::abs(expected)),
        "One-hot 2/4/8 temporal coherence required unrelated spatial phase qualification");
      check(!spatialResult.front().result.coherentAt(bank, 3 * c.geometry.delays + 1).valid,
        "Unqualified relative phase entered a multichannel coherent bank");
    }
  }
  source.retainedLineage.reset();
  const auto legacy = cr::encodeSidecar(source, bytes.data(), bytes.size());
  check(legacy.size() == cr::sidecarBytes && !cr::decodeSidecar(legacy.data(), legacy.size(), bytes.data(), bytes.size()).retainedLineage,
    "Legacy recording acquired fabricated retained metadata");
  check(admit(source).coherentUnavailable == "retained_product_lineage_unavailable", "Legacy sidecar silently granted spatial capability");
  // Optional spatial refusal preserves the exact accepted normal radar map.
  cr::ExperimentReader reader(experimentConfig());
  const auto result = reader.appendAll({source, c, snapshot});
  const auto& power = snapshot.blocks.at(uint32_t(rr::BlockKind::currentPower) - 1).bytes;
  const blah2::resident::wire::Reader powerReader{{power.data(), power.size()}};
  check(!result.front().admission.coherent && result.front().result.producer().upstreamPlanSha256.empty() &&
    result.front().result.reason == "retained_product_lineage_unavailable" &&
    result.front().fallback->data[0][0].real() == powerReader.f64(0),
    "Optional retained-product refusal changed normal radar or invented a plan");
}
void canonicalRetainedReader() {
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  auto native = config(); auto snapshot = rr::test::fixture(native); populatePilot(snapshot);
  auto source = sidecar(snapshot, native, 200, 3, 539000000, 3); source.retainedLineage.reset();
  blah2::RecordingProvenance recorded; recorded.acquisitionIntegrityValid = recorded.acquisitionHashTrusted = true;
  recorded.recordingSha256 = Experiment::planSha256(source.sourceHash);
  recorded.acquisitionSha256 = Experiment::planSha256(source.rfHash);
  recorded.epoch = 3; recorded.sourceSampleAvailable = true; recorded.sourceFirstSample = 200;
  recorded.frames.push_back({1, 200, 1024, 0, 1024});
  recorded.gainProvenance = "sample-aligned-readback"; recorded.perChannelGainDb = native.replay.actualGainDb;
  recorded.acquisitionContext.referenceMode = "array_eigenbeam";
  recorded.acquisitionContext.referenceChannels = recorded.acquisitionContext.surveillanceChannels = {0, 1};
  Experiment::ComplexMap first(7, 3), second(7, 3), fused(7, 3);
  for (auto* map : {&first, &second, &fused}) {
    map->delay.assign(native.delayAxis.begin(), native.delayAxis.end());
    map->doppler.assign(native.dopplerAxis.begin(), native.dopplerAxis.end());
    for (auto& row : map->data) for (auto& value : row) value = {2, .5};
  }
  for (auto& row : fused.data) for (auto& value : row) value = {std::sqrt(9.25), 0};
  blah2::pipeline::NativeCafView view; view.maps = {&first, &second}; view.fused = &fused;
  view.resolvedProductPlan = "synthetic-canonical-radar-plan"; view.resolvedFrontendPlan = "synthetic-channelized-frontend-plan";
  view.referenceConditioningIdentity = "synthetic-reference-conditioning"; view.referenceGaugeIdentity = "synthetic-fixed-channel-zero-gauge";
  view.processingBackendIdentity = "synthetic-native-cpu-contract";
  view.frequencyHz = 537000000; view.sampleRateHz = 128000; view.occupiedBandwidthHz = 100000;
  view.samples = 64; view.correlationSamples = 9; view.inputSamplesPerOutput = 2;
  view.localDftPhaseOriginTwiceSamples = uint64_t(view.fused->rows() - 1) * view.correlationSamples;
  view.channelIds = view.referenceChannelIds = {0, 1}; view.arrayReference = view.samplePositionAvailable = true;
  view.captureEpoch = 3; view.captureSampleRateHz = 256000;
  view.directPathPilot = Experiment::Complex(1, 0); view.pilotAnchorChannel = 0;
  auto temporal = experimentConfig(); temporal.spatialCoefficients = {1., 0.};
  temporal.temporal.delayMotionBins = temporal.temporal.dopplerMotionBins = 0;
  temporal.temporal.minimumCoherence = .99; temporal.temporal.cpiHopSeconds = 32. / view.sampleRateHz;
  auto spatial = temporal; spatial.spatialCoefficients = {1 / std::sqrt(2.), 1 / std::sqrt(2.)};
  cr::ExperimentReader oneHot(temporal), relativePhase(spatial), liveReader(temporal);
  auto liveMetadata = std::make_shared<blah2::RecordingBlockMetadata>();
  liveMetadata->context = recorded.acquisitionContext;
  liveMetadata->context.configurationSha256 = std::string(64, 'a');
  liveMetadata->context.codeSha256 = std::string(64, 'b');
  liveMetadata->perChannelGainDb = recorded.perChannelGainDb;
  liveMetadata->gainProvenance = recorded.gainProvenance;
  blah2::pipeline::NativeCafView liveView;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    source.identity.logicalFrame = source.identity.generation = source.identity.consumedSequence = sequence;
    source.firstSample = view.captureFirstSample = view.firstInputSample = 200 + (sequence - 1) * 64;
    source.endSample = view.captureEndSample = source.firstSample + 128;
    source.sampleRateHz = view.captureSampleRateHz; view.endInputSample = view.firstInputSample + 126;
    const auto result = oneHot.appendAll(view, source, recorded);
    const auto refused = relativePhase.appendAll(view, source, recorded);
    liveView = view; liveView.captureEpoch = 0; liveView.publicationSequence = sequence;
    auto live = std::make_shared<blah2::LiveAcquisitionIdentity>();
    live->sessionId = 17; live->resetGeneration = 0; live->captureEpoch = 0;
    live->firstSample = view.captureFirstSample; live->endSample = view.captureEndSample;
    live->sampleRateHz = view.captureSampleRateHz; live->tuningHz = source.tuningHz; live->metadata = liveMetadata;
    liveView.liveAcquisition = live;
    const auto liveResult = liveReader.appendAll(liveView);
    const auto& item = result.front();
    check(liveResult.front().admission.coherent && liveResult.front().canonicalSource &&
      liveResult.front().canonicalSource->liveAcquisition->sessionId == 17 &&
      liveResult.front().source.sourceHash == rr::Hash{} && liveResult.front().source.identity.rawIqHash == rr::Hash{} &&
      liveResult.front().source.identity.configHash == rr::Hash{} && liveResult.front().source.identity.moduleHash == rr::Hash{} &&
      liveResult.front().source.identity.deviceHash == rr::Hash{} && liveResult.front().source.snapshotHash == rr::Hash{},
      "Live admission fabricated file provenance or lost its truthful zero acquisition epoch");
    check(item.admission.coherent && !item.admission.spatial && item.measuredPilot &&
      item.source.firstSample == source.firstSample && item.source.sampleRateHz == 256000 &&
      item.result.sources[0].firstSample == source.firstSample / 2 && item.result.sources[0].sampleRateHz == 128000 &&
      item.result.sources[0].tuningHz == view.frequencyHz && item.source.tuningHz != view.frequencyHz,
      "Canonical reader conflated source capture and channelized processing grid");
    check(std::abs(item.fallback->data[0][0].real() - 9.25) < 1e-12 &&
      refused.front().result.reason == "spatial_phase_calibration_unavailable" &&
      refused.front().fallback->data == item.fallback->data,
      "Optional relative-phase refusal changed canonical fallback power");
    check(!item.result.nullCalibrated && item.combinedPerCellTrials &&
      item.combinedPerCellTrials >= item.declaredPerCellTrials,
      "Generic adapter invented false-alarm calibration or lost trial accounting");
    if (sequence == 8) for (size_t bank = 0; bank < 3; ++bank) {
      const auto cell = item.result.coherentAt(bank, 10);
      check(cell.valid && std::abs(cell.amplitude - first.data[3][1] * std::sqrt(double(2u << bank))) < 1e-10,
        "Canonical retained adapter changed one-hot coherent 2/4/8 math");
      const auto liveCell = liveResult.front().result.coherentAt(bank, 10);
      check(liveCell.valid && liveCell.amplitude == cell.amplitude && liveCell.power == cell.power &&
        liveResult.front().combinedPerCellTrials == item.combinedPerCellTrials &&
        !liveResult.front().result.nullCalibrated,
        "Live/recorded adapters changed shared coherent math, trial accounting or calibration state");
      check(cell.lineage.depth == (2u << bank) && cell.lineage.endSamples[0] > cell.lineage.firstSamples[0] &&
        cell.lineage.endSamples[1] > cell.lineage.firstSamples[0],
        "Canonical overlapping CPI lineage was discarded");
    }
  }
  const auto liveLineage = cr::canonicalRetainedLineage(liveView, cr::RetainedLineage::Representation::complexFloat64);
  check(liveLineage.synchronizedChannels && !liveLineage.phaseCalibrated && !liveLineage.spatialCalibrationEpoch,
    "Live sample alignment was promoted into spatial phase calibration");
  for (bool reset : {false, true}) {
    auto stale = liveView; auto live = std::make_shared<blah2::LiveAcquisitionIdentity>(*liveView.liveAcquisition);
    ++stale.publicationSequence; stale.firstInputSample += 64; stale.endInputSample += 64;
    stale.captureFirstSample = live->firstSample += 64; stale.captureEndSample = live->endSample += 64;
    if (reset) ++live->resetGeneration; else ++live->sessionId;
    stale.liveAcquisition = live;
    rejects([&] { liveReader.appendAll(stale); }, "Changed live session/reset lineage bridged coherent history");
  }
  auto matched = temporal; matched.matchedProjectionPower = true;
  cr::ExperimentReader matchedNative(matched);
  const auto matchedResult = matchedNative.appendAll(view, source, recorded);
  check(std::abs(matchedResult.front().fallback->data[0][0].real() - std::norm(first.data[0][0])) < 1e-12,
    "Canonical native replay compared fixed coherent projection with cellwise fused power");
  auto staleRate = matched; staleRate.temporal.delaySampleRateHz = view.captureSampleRateHz;
  cr::ExperimentReader staleRateReader(staleRate);
  rejects([&] { staleRateReader.appendAll(view, source, recorded); },
    "Canonical producer silently retained a stale processed sample rate");
  auto badSource = source; badSource.sourceHash[0] ^= 1;
  cr::ExperimentReader rejectsSource(temporal);
  rejects([&] { rejectsSource.appendAll(view, badSource, recorded); }, "Unrelated recording source admitted");
  badSource = source; ++badSource.gainCalibrationEpoch;
  rejects([&] { rejectsSource.appendAll(view, badSource, recorded); }, "Stale recording gain epoch admitted");
  badSource = source; badSource.retainedLineage = cr::canonicalRetainedLineage(view, recorded,
    cr::RetainedLineage::Representation::complexFloat64); badSource.retainedLineage->frontendPlanHash[0] ^= 1;
  rejects([&] { rejectsSource.appendAll(view, badSource, recorded); }, "Stale canonical frontend plan admitted");
}
// The resident selected-projection route deliberately omits raw CAF maps only
// after the canonical winner, beam labels and fallback have been produced.
// Prove that this narrower transport is bit-for-bit equivalent to the normal
// selected-beam reader and that an empty map vector cannot enter otherwise.
void selectedProjectionOnlyCanonicalReader() {
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  Experiment::Config selected;
  selected.channelIds = {0, 1}; selected.anchorChannelId = 0;
  selected.selectedBeamProjection = true; selected.declaredSpatialTrials = 2;
  selected.fallbackBeamCount = 2; selected.fallbackBeamTolerance = 0;
  selected.temporal.maximumCpis = 8; selected.temporal.beamCount = 2;
  selected.temporal.delayMotionBins = selected.temporal.dopplerMotionBins = 0;
  selected.temporal.minimumCoherence = .1; selected.temporal.cpiHopSeconds = .5;
  selected.temporal.measureTiming = true;
  selected.temporal.sourceDomain = {true, 0, 0};
  Experiment::ComplexMap first(3, 4), second(3, 4), winner(3, 4), fused(3, 4);
  for (auto* map : {&first, &second, &winner, &fused}) {
    map->delay = {0, 1, 2, 3}; map->doppler = {-1, 0, 1};
  }
  std::vector<uint32_t> beams(12);
  for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 4; ++column) {
    const auto cell = row * 4 + column;
    first.data[row][column] = {double(cell + 1), .25 * cell};
    second.data[row][column] = {-double(cell + 2), -.5 * cell};
    beams[cell] = cell % 2 + 1;
    winner.data[row][column] = beams[cell] == 1 ? first.data[row][column] : second.data[row][column];
    fused.data[row][column] = {std::abs(winner.data[row][column]), 0};
  }
  auto metadata = std::make_shared<blah2::RecordingBlockMetadata>();
  metadata->context.referenceMode = "array_eigenbeam";
  metadata->context.referenceChannels = metadata->context.surveillanceChannels = {0, 1};
  metadata->context.configurationSha256 = std::string(64, 'c');
  metadata->context.codeSha256 = std::string(64, 'd');
  metadata->perChannelGainDb = {0, 0}; metadata->gainProvenance = "sample-aligned-readback";
  blah2::pipeline::NativeCafView view;
  view.maps = {&first, &second}; view.fused = &fused; view.selectedComplex = &winner;
  view.beamIds = beams; view.resolvedProductPlan = "selected-projection-plan";
  view.resolvedFrontendPlan = "selected-projection-frontend";
  view.referenceConditioningIdentity = "selected-projection-conditioning";
  view.referenceGaugeIdentity = "selected-projection-gauge";
  view.processingBackendIdentity = "selected-projection-backend";
  view.frequencyHz = 509000000; view.occupiedBandwidthHz = 100;
  view.sampleRateHz = view.captureSampleRateHz = 200; view.samples = 100; view.correlationSamples = 25;
  view.localDftPhaseOriginTwiceSamples = uint64_t(view.fused->rows() - 1) * view.correlationSamples;
  view.inputSamplesPerOutput = 1; view.channelIds = view.referenceChannelIds = {0, 1};
  view.integrationMotionBins = track_before_detect::encodeMotionBins(0, 0, false);
  view.arrayReference = view.samplePositionAvailable = true; view.captureEpoch = 4;
  view.firstInputSample = view.captureFirstSample = 0;
  view.endInputSample = 99; view.captureEndSample = 100;
  view.directPathPilot = Experiment::Complex(1, 0); view.pilotAnchorChannel = 0; view.beamCount = 2;
  auto missing = view; missing.maps.clear(); missing.selectedProjectionOnly = false;
  auto rejectedLive = std::make_shared<blah2::LiveAcquisitionIdentity>();
  rejectedLive->sessionId = 42; rejectedLive->captureEpoch = 4; rejectedLive->firstSample = 0;
  rejectedLive->endSample = 100; rejectedLive->sampleRateHz = 200; rejectedLive->tuningHz = 509000000;
  rejectedLive->metadata = metadata; missing.liveAcquisition = rejectedLive;
  cr::ExperimentReader refusesMapless(selected);
  rejects([&] { refusesMapless.appendAll(missing); },
    "Selected-beam reader accepted mapless input without projection-only admission");
  cr::Sidecar source;
  source.captureEpoch = source.gainCalibrationEpoch = view.captureEpoch;
  source.sampleRateHz = view.captureSampleRateHz; source.tuningHz = view.frequencyHz;
  source.actualGainDb = metadata->perChannelGainDb; source.sourceHash.fill(1); source.rfHash.fill(2);
  blah2::RecordingProvenance recorded;
  recorded.acquisitionIntegrityValid = recorded.acquisitionHashTrusted = true;
  recorded.recordingSha256 = Experiment::planSha256(source.sourceHash);
  recorded.acquisitionSha256 = Experiment::planSha256(source.rfHash);
  recorded.epoch = view.captureEpoch; recorded.sourceSampleAvailable = true; recorded.sourceFirstSample = 0;
  recorded.frames.push_back({1, 0, 900, 0, 900});
  recorded.gainProvenance = metadata->gainProvenance; recorded.perChannelGainDb = metadata->perChannelGainDb;
  recorded.acquisitionContext = metadata->context;
  cr::ExperimentReader full(selected), projectionOnly(selected), recordedFull(selected), recordedProjectionOnly(selected);
  cr::ExperimentReader queuedReader(selected), ownedReader(selected);
  std::vector<std::vector<cr::ExperimentReader::RateResult>> expected;
  size_t completed = 0;
  const auto equalEvidence = [&](const auto& actual, const auto& wanted) {
    check(actual.size() == wanted.size(), "Ordered replay changed rate count");
    for (size_t rate = 0; rate < actual.size(); ++rate) {
      const auto& a = actual[rate]; const auto& b = wanted[rate];
      check(a.source.identity.logicalFrame == b.source.identity.logicalFrame &&
        a.source.firstSample == b.source.firstSample && a.source.endSample == b.source.endSample &&
        cr::sameRetainedLineage(a.source.retainedLineage, b.source.retainedLineage) &&
        a.canonicalSource->resolvedProductPlan == b.canonicalSource->resolvedProductPlan &&
        a.canonicalSource->resolvedFrontendPlan == b.canonicalSource->resolvedFrontendPlan &&
        a.result.reason == b.result.reason && a.result.sourceCount == b.result.sourceCount &&
        a.result.producer().configurationSha256 == b.result.producer().configurationSha256 &&
        a.result.producer().combinedTrials == b.result.producer().combinedTrials &&
        a.recordedBeams == b.recordedBeams && a.fallback->data == b.fallback->data,
        "Ordered replay changed source, immutable plans, fallback or producer identity");
      check(a.result.noncoherentMilliseconds > 0 && a.result.coherentMilliseconds > 0,
        "Ordered replay stage timing unavailable");
      for (size_t bank = 0; bank < 3; ++bank) for (uint64_t cell = 0; cell < beams.size(); ++cell) {
        for (bool coherent : {false, true}) {
          const auto x = coherent ? a.result.coherentAt(bank, cell) : a.result.noncoherentAt(bank, cell);
          const auto y = coherent ? b.result.coherentAt(bank, cell) : b.result.noncoherentAt(bank, cell);
          check(x.valid == y.valid && x.amplitude == y.amplitude && x.power == y.power &&
            x.lineage.epoch == y.lineage.epoch && x.lineage.newestSequence == y.lineage.newestSequence &&
            x.lineage.delayMotion == y.lineage.delayMotion && x.lineage.dopplerMotion == y.lineage.dopplerMotion &&
            x.lineage.supportSequences() == y.lineage.supportSequences() &&
            x.lineage.firstSamples == y.lineage.firstSamples && x.lineage.endSamples == y.lineage.endSamples,
            "Ordered replay changed exact coherent/noncoherent evidence or capture lineage");
        }
      }
    }
  };
  cr::OrderedRecordingExperiment ordered(queuedReader, [&](auto result, const auto& timing) {
    check(completed < expected.size(), "Ordered replay consumed an unadmitted frame");
    equalEvidence(result, expected[completed++]);
    check(timing.decodeMilliseconds > 0 && timing.workMilliseconds > 0 &&
      timing.evidenceLatencyMilliseconds >= timing.workMilliseconds,
      "Ordered replay timing omitted preparation, work or completion latency");
  });
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    const uint64_t firstSample = (sequence - 1) * 100;
    view.publicationSequence = sequence; view.firstInputSample = view.captureFirstSample = firstSample;
    view.endInputSample = firstSample + 99; view.captureEndSample = firstSample + 100;
    auto live = std::make_shared<blah2::LiveAcquisitionIdentity>();
    live->sessionId = 43; live->captureEpoch = 4; live->firstSample = firstSample;
    live->endSample = firstSample + 100; live->sampleRateHz = 200; live->tuningHz = 509000000;
    live->metadata = metadata; view.liveAcquisition = live;
    const auto normalRates = full.appendAll(view);
    auto reduced = view; reduced.maps.clear(); reduced.selectedProjectionOnly = true;
    const auto compactRates = projectionOnly.appendAll(reduced);
    auto recordedView = view; recordedView.liveAcquisition.reset();
    auto recordedReduced = reduced; recordedReduced.liveAcquisition.reset();
    source.firstSample = firstSample; source.endSample = firstSample + 100;
    source.identity.logicalFrame = source.identity.generation = source.identity.consumedSequence = sequence;
    if (sequence == 1) {
      auto invalid = recordedReduced; invalid.selectedProjectionOnly = false;
      rejects([&] { recordedProjectionOnly.appendAll(invalid, source, recorded); },
        "Recorded mapless input bypassed projection-only admission");
      invalid = recordedReduced; ++invalid.captureEpoch;
      rejects([&] { recordedProjectionOnly.appendAll(invalid, source, recorded); },
        "Recorded projection-only input bypassed source identity");
      auto wrongSource = source; wrongSource.sourceHash[0] ^= 1;
      rejects([&] { recordedProjectionOnly.appendAll(recordedReduced, wrongSource, recorded); },
        "Recorded projection-only input bypassed source authentication");
    }
    const auto recordedNormalRates = recordedFull.appendAll(recordedView, source, recorded);
    auto recordedCompactRates = recordedProjectionOnly.appendAll(recordedReduced, source, recorded);
    check(recordedNormalRates.front().admission.coherent && recordedCompactRates.front().admission.coherent,
      "Recorded selected projection fixture lacks coherent admission");
    check(normalRates.front().admission.coherent && compactRates.front().admission.coherent,
      ("Selected projection fixture coherent admission: full=" + normalRates.front().admission.coherentUnavailable +
        " compact=" + compactRates.front().admission.coherentUnavailable).c_str());
    const auto& normal = normalRates.front().result;
    const auto& compact = compactRates.front().result;
    for (size_t bank = 0; bank < normal.banks.size(); ++bank)
      check(normal.banks[bank].ready == (sequence >= (2u << bank)) &&
        compact.banks[bank].ready == (sequence >= (2u << bank)),
        "Selected projection comparison lacks admitted coherent 2/4/8 history");
    check(normal.producer().configurationSha256 == compact.producer().configurationSha256 &&
      normal.producer().perRateTrials == compact.producer().perRateTrials &&
      normal.producer().combinedTrials == compact.producer().combinedTrials,
      "Projection-only canonical reader changed producer identity or trials");
    for (size_t bank = 0; bank < normal.banks.size(); ++bank) for (uint64_t cell = 0; cell < beams.size(); ++cell) {
      const auto a = normal.coherentAt(bank, cell), b = compact.coherentAt(bank, cell);
      check(a.valid == b.valid && a.amplitude == b.amplitude && a.power == b.power &&
        a.lineage.supportSequences() == b.lineage.supportSequences(),
        "Projection-only canonical reader changed coherent 2/4/8 evidence");
      const auto na = normal.noncoherentAt(bank, cell), nb = compact.noncoherentAt(bank, cell);
      check(na.valid == nb.valid && na.power == nb.power &&
        na.lineage.supportSequences() == nb.lineage.supportSequences(),
        "Projection-only canonical reader changed matched noncoherent evidence");
      const std::array<const Experiment::Result*, 2> recordedResults{
        &recordedNormalRates.front().result, &recordedCompactRates.front().result};
      for (const auto* recordedResult : recordedResults) {
        const auto c = recordedResult->coherentAt(bank, cell);
        const auto nc = recordedResult->noncoherentAt(bank, cell);
        check(c.valid == a.valid && c.amplitude == a.amplitude && c.power == a.power &&
          c.lineage.supportSequences() == a.lineage.supportSequences() &&
          nc.valid == na.valid && nc.power == na.power &&
          nc.lineage.supportSequences() == na.lineage.supportSequences(),
          "Recorded selected projection changed shared coherent/noncoherent evidence or lineage");
      }
    }
    expected.push_back(std::move(recordedCompactRates));
    auto owned = ownedReader.prepareRecorded(recordedReduced, source, recorded);
    ordered.admit(recordedReduced, source, recorded);
    check(ordered.statistics().admitted == sequence && ordered.statistics().completed + 1 == sequence,
      "Ordered replay admitted a second outstanding frame or consumed out of order");
    // A borrowed view must not escape admission. Poison all source map bytes
    // immediately, then restore them before producing the next canonical CPI.
    const auto savedWinner = winner.data, savedFused = fused.data;
    for (auto& row : winner.data) for (auto& value : row) value = {NAN, NAN};
    for (auto& row : fused.data) for (auto& value : row) value = {NAN, NAN};
    equalEvidence(ownedReader.appendPrepared(std::move(owned)), expected.back());
    winner.data = savedWinner; fused.data = savedFused;
  }
  ordered.finish();
  check(completed == 8 && ordered.statistics().completed == 8 &&
    ordered.statistics().maximumPending == 1 && ordered.statistics().joinMilliseconds >= 0,
    "Ordered replay did not drain exactly one bounded history");
  rejects([&] { ordered.admit(view, source, recorded); }, "Drained offline window accepted another CPI");

  // The same bounded executor must release CPI admission while reduction is
  // blocked, and must propagate consumer faults before any successor is admitted.
  using Reduction = blah2::integration::CoherentReduction;
  struct GatedReduction : Reduction::Backend {
    std::promise<void> entered, release;
    std::shared_future<void> released = release.get_future().share();
    bool seen = false;
    std::atomic<bool> timedOut{false};
    bool exactFloat64Available() const noexcept override { return true; }
    Reduction::Status execute(const Reduction::Request&, std::vector<Reduction::Cell>&) override {
      if (!seen) { seen = true; entered.set_value(); }
      if (released.wait_until(std::chrono::steady_clock::now() + std::chrono::seconds(5)) != std::future_status::ready) {
        timedOut = true;
        throw std::runtime_error("Offline worker release deadline exceeded");
      }
      return Reduction::Status::unsupported;
    }
    std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
      std::vector<Reduction::Cell> ignored; execute(*requests.front(), ignored);
      return std::vector<Reduction::Result>(requests.size());
    }
  };
  const auto recordedInput = [&](uint64_t sequence) {
    auto input = view; input.liveAcquisition.reset(); input.maps.clear(); input.selectedProjectionOnly = true;
    input.publicationSequence = sequence; input.firstInputSample = input.captureFirstSample = (sequence - 1) * 100;
    input.endInputSample = input.firstInputSample + 99; input.captureEndSample = input.firstInputSample + 100;
    auto identity = source; identity.firstSample = input.captureFirstSample; identity.endSample = input.captureEndSample;
    identity.identity.logicalFrame = identity.identity.generation = identity.identity.consumedSequence = sequence;
    return std::make_pair(input, identity);
  };
  for (bool failure : {false, true}) {
    auto gate = std::make_shared<GatedReduction>();
    auto entered = gate->entered.get_future(); cr::ExperimentReader gatedReader(selected, gate);
    size_t accepted = 0;
    cr::OrderedRecordingExperiment gated(gatedReader, [&](auto result, const auto&) {
      if (failure && accepted == 1) throw std::runtime_error("Injected offline evidence consumer failure");
      equalEvidence(result, expected[accepted++]);
    });
    const auto one = recordedInput(1), two = recordedInput(2), three = recordedInput(3);
    gated.admit(one.first, one.second, recorded); gated.admit(two.first, two.second, recorded);
    check(entered.wait_until(std::chrono::steady_clock::now() + std::chrono::seconds(5)) == std::future_status::ready,
      "Deferred experiment never reached its observable reduction boundary");
    check(!gate->timedOut && gated.statistics().admitted == 2 && gated.statistics().completed == 1 && accepted == 1,
      "CPI admission waited for its own reduction or admitted an unbounded backlog");
    gate->release.set_value();
    if (failure) {
      rejects([&] { gated.admit(three.first, three.second, recorded); }, "Consumer failure did not stop next CPI admission");
      rejects([&] { gated.finish(); }, "Consumer failure was hidden by final drain");
      rejects([&] { gated.admit(two.first, two.second, recorded); }, "Failed window silently restarted");
      check(gated.statistics().admitted == 2 && accepted == 1, "Failure published evidence after its gap");
    } else {
      gated.admit(three.first, three.second, recorded); gated.finish();
      check(accepted == 3 && gated.statistics().completed == 3, "Ordered backpressure dropped or reordered a CPI");
    }
  }
  for (bool preparationFailure : {false, true}) {
    cr::ExperimentReader badReader(selected); size_t accepted = 0;
    cr::OrderedRecordingExperiment bad(badReader, [&](auto, const auto&) { ++accepted; });
    const auto one = recordedInput(1), two = recordedInput(2), gap = recordedInput(3);
    bad.admit(one.first, one.second, recorded);
    if (preparationFailure) {
      auto stale = two.second; stale.sourceHash[0] ^= 1;
      rejects([&] { bad.admit(two.first, stale, recorded); }, "Queued frame bypassed recording authentication");
    } else {
      bad.admit(gap.first, gap.second, recorded);
      rejects([&] { bad.finish(); }, "Ordered evidence crossed a missing CPI");
    }
    rejects([&] { bad.admit(two.first, two.second, recorded); }, "Failed queued history accepted a later correction");
    check(accepted == 1, "Failed queued history emitted unsupported evidence");
  }
  cr::ExperimentReader liveRefused(selected);
  cr::OrderedRecordingExperiment offlineOnly(liveRefused, [](auto, const auto&) {});
  rejects([&] { offlineOnly.admit(view, source, recorded); }, "Offline worker accepted live acquisition");
  check(!offlineOnly.statistics().admitted, "Offline worker allocated a live frame");
  ++view.publicationSequence;
  view.firstInputSample += 100; view.captureFirstSample += 100;
  view.endInputSample += 100; view.captureEndSample += 100;
  auto nextLive = std::make_shared<blah2::LiveAcquisitionIdentity>(*view.liveAcquisition);
  nextLive->firstSample += 100; nextLive->endSample += 100; view.liveAcquisition = nextLive;
  auto changed = view; changed.referenceConditioningIdentity += ":changed";
  rejects([&] { full.appendAll(changed); }, "Selected beam bridged a changed conditioning contract");
  changed = view; changed.referenceGaugeIdentity += ":stale-v1";
  rejects([&] { full.appendAll(changed); }, "Selected beam bridged a changed physical-anchor phase contract");
  const auto resumed = full.appendAll(view);
  check(resumed.front().result.coherentAt(2, 4).valid &&
    resumed.front().result.banks[2].firstSamples[7] == 100 &&
    resumed.front().result.banks[2].window.newestSequence == 9,
    "Rejected conditioning/gauge transition poisoned the admitted selected-beam history");
}
void fractionalMaps(const fs::path& directory) {
  auto value=config(); value.detector.integrationCpis=8;
  value.detector.currentCpiPreferenceSnr=9.1;
  value.detector.integrationMotionBins=track_before_detect::encodeMotionBins(2,4,true);
  value.detector.integrationBeamTolerance=UINT32_MAX;
  value.fusion={blah2::resident::FusionMode::coherentRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,6,{}, {}};
  rr::test::enable(value); auto snapshot=rr::test::fixture(value);
  auto& maps=snapshot.blocks.at(uint32_t(rr::BlockKind::channelMaps)-1).bytes;
  blah2::resident::wire::Writer mapWriter{{maps.data(),maps.size()}};
  const auto rows=value.geometry.doppler,columns=value.geometry.delays;
  // Native buffers are channel-major, then delay-major, with unshifted Doppler.
  for(uint32_t channel=0;channel<value.geometry.channels;++channel)
    for(uint32_t column=0;column<columns;++column)for(uint32_t row=0;row<rows;++row){
      const size_t index=(size_t(channel)*columns+column)*rows+row;
      const float real=100*channel+10*column+row;
      mapWriter.f32(index*8,real);mapWriter.f32(index*8+4,-real);
    }
  const auto bytes=rr::encode(snapshot,value);const auto path=directory/"fractional.vwrps";
  write(path,bytes);cr::writeSidecarExclusive(path,sidecar(snapshot,value,100));
  const auto validated=cr::loadValidatedSnapshot(path);
  check(validated.config.detector.currentCpiPreferenceSnr==9.1,
    "Sidecar reader changed current-CPI merge threshold");
  check(validated.snapshot.blocks[4].bytes==snapshot.blocks[4].bytes,
    "Sidecar reader changed fractional metadata table");
  const auto decodedMaps=cr::channelMaps(validated);
  for(uint32_t channel=0;channel<value.geometry.channels;++channel){
    check(decodedMaps[channel].delay.size()==value.delayAxis.size()&&
      std::equal(value.delayAxis.begin(),value.delayAxis.end(),decodedMaps[channel].delay.begin())&&
      decodedMaps[channel].doppler.size()==value.dopplerAxis.size()&&
      std::equal(value.dopplerAxis.begin(),value.dopplerAxis.end(),decodedMaps[channel].doppler.begin()),
      "Fractional replay changed map axes");
    for(uint32_t row=0;row<rows;++row)for(uint32_t column=0;column<columns;++column){
      const double real=100*channel+10*column+(row+rows/2+1)%rows;
      check(decodedMaps[channel].data[row][column]==std::complex<double>(real,-real),
        "Fractional metadata tail changed native channel map order");
    }
  }
}
void hybridReplay(const fs::path& directory) {
  auto value = config(); value.detector.integrationCpis = 8;
  value.detector.integrationBeamTolerance = 0;
  value.fusion = {blah2::resident::FusionMode::coherentRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,6,{}, {}};
  rr::test::enable(value);
  cr::ExperimentReader reader(experimentConfig());
  for (uint64_t sequence = 1; sequence <= 3; ++sequence) {
    auto snapshot = rr::test::fixture(value, 1, {sequence, 100 + sequence, 1000 + sequence});
    populatePilot(snapshot);
    auto& power = snapshot.blocks.at(uint32_t(rr::BlockKind::currentPower) - 1).bytes;
    auto& fused = snapshot.blocks.at(uint32_t(rr::BlockKind::fused) - 1).bytes;
    blah2::resident::wire::Writer powerWriter{{power.data(), power.size()}},
      fusedWriter{{fused.data(), fused.size()}};
    for (size_t cell = 0; cell < power.size() / 8; ++cell) {
      powerWriter.f64(cell * 8, std::nextafter(1., 2.));
      fusedWriter.f64(cell * 16 + 8, sequence == 1 ? 0 : 1);
    }
    const auto path = directory / ("hybrid-" + std::to_string(sequence) + ".vwrps");
    write(path, rr::encode(snapshot, value));
    cr::writeSidecarExclusive(path, sidecar(snapshot, value, 100 + (sequence - 1) * 64));
    const auto rates = reader.appendAll(path);
    check(rates.size() == 1 && !rates[0].rateCorrectedFallback &&
      rates[0].declaredPerCellTrials == 1755 && rates[0].combinedPerCellTrials == 1755,
      "Legacy fallback beam trials were not charged");
    const auto& result = rates[0].result;
    check(result.producer().rateIndex == UINT32_MAX && !result.producer().rateCount &&
      !result.producer().rateCorrectedFallback && result.producer().perRateTrials == 1755,
      "Legacy fallback acquired a migrated fixed-projection identity");
    const auto selected = result.hybridAt(0, 0);
    check(selected.valid == (sequence == 3), "Hybrid fallback ignored recorded beam compatibility");
    if (selected.valid) {
      check(!selected.coherent && selected.power == std::nextafter(1., 2.),
        "Hybrid fallback changed exact recorded power");
      check(selected.lineage.supportSequences() == std::vector<uint64_t>{3, 2} &&
        result.sources[0].firstSample == 228 && result.sources[1].endSample == 228,
        "Hybrid fallback lost exact source CPI lineage");
    }
  }
}
void composedMigration(const fs::path& directory) {
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  using Complex = Experiment::Complex;
  constexpr uint32_t samples = 1088, hop = 544, rateHz = 1088, rows = 17, columns = 49;
  constexpr double tau = 6.283185307179586476925286766559, doppler = 3.;
  constexpr uint64_t firstSample = 9007199254741000ULL;
  auto value = config();
  value.geometry = { }; auto& g = value.geometry;
  g.range = 90; g.doppler = rows; g.delays = columns; g.channels = 2;
  g.delayMin = -24; g.clutterSamples = samples; g.clutterBins = 4;
  value.correlation = 64; value.sampleRate = rateHz; value.delayAxis.clear(); value.dopplerAxis.clear();
  for (int col = -24; col <= 24; ++col) value.delayAxis.push_back(col);
  for (int row = -8; row <= 8; ++row) value.dopplerAxis.push_back(row);
  value.reference.analysisSamples = samples; value.detector.integrationCpis = 8;
  value.reference.bandwidthHz = 64; value.spectrumBins = 17;
  value.fusion = {blah2::resident::FusionMode::coherentRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,6,{}, {}};
  rr::test::enable(value);
  auto request = experimentConfig(); request.spatialCoefficients = {0., 1.};
  request.temporal.delayMotionBins = 1; request.temporal.dopplerMotionBins = 0;
  request.temporal.minimumCoherence = .8; request.migrationRates = {0., 2., -2.};
  auto mislabeled = request; mislabeled.migrationRateCount = 3; mislabeled.migrationRateIndex = 0;
  rejects([&] { cr::ExperimentReader invalid(mislabeled); }, "Reader accepted caller-bound active migration labels");
  cr::ExperimentReader reader(request);
  struct MigrationCounter : blah2::integration::RangeMigrationReplay::Backend {
    uint64_t calls = 0;
    bool exactFloat64Available() const noexcept override { return true; }
    bool execute(const blah2::integration::RangeMigrationReplay::Request& input,
        std::vector<std::vector<Complex>>&) override { input.validate(); ++calls; return false; }
  };
  auto migrationCounter = std::make_shared<MigrationCounter>();
  auto projectedConfig = request;
  cr::ExperimentReader projectedReader(projectedConfig, {}, migrationCounter);
  std::mt19937 random(445); std::uniform_real_distribution<double> uniform(-.5,.5);
  std::array<double, 32> frequencies{}, phases{};
  for (size_t i = 0; i < frequencies.size(); ++i) { frequencies[i] = .65 * uniform(random); phases[i] = tau * uniform(random); }
  const auto signal = [&](double position) {
    Complex z{}; for (size_t i = 0; i < frequencies.size(); ++i)
      z += std::polar(1., tau * frequencies[i] * position + phases[i]);
    return z / std::sqrt(double(frequencies.size()));
  };
  std::array<std::vector<Experiment::ComplexMap>, 3> history;
  std::vector<cr::ExperimentReader::RateResult> retained;
  for (uint64_t sequence = 1; sequence <= 9; ++sequence) {
    const double gauge = .37 * sequence;
    std::deque<Complex> reference; IqData target(samples);
    std::vector<Complex> physicalReference(samples), surveillance(samples);
    for (uint32_t n = 0; n < samples; ++n) {
      const double global = double((sequence - 1) * hop + n);
      const double delay = -5. + 2 * global / rateHz; // Two bins/s, one bin per overlapping hop.
      physicalReference[n] = signal(global);
      surveillance[n] = signal(global - delay) * std::polar(1., tau * doppler * global / rateHz);
      reference.push_back(physicalReference[n] * std::polar(1., gauge)); target.push_back(surveillance[n]);
    }
    Ambiguity ambiguity(-24, 24, -8, 8, rateHz, samples, true);
    check(ambiguity.get_n_doppler_bins() == rows && ambiguity.get_n_corr() == 64, "Composed IQ geometry differs");
    const auto caf = ambiguity.process(reference, &target);
    auto snapshot = rr::test::fixture(value, 1, {sequence, sequence, 1000 + sequence});
    const auto writer = [&](rr::BlockKind kind) { auto& bytes = snapshot.blocks.at(uint32_t(kind) - 1).bytes; return blah2::resident::wire::Writer{{bytes.data(),bytes.size()}}; };
    auto raw = writer(rr::BlockKind::rawIq), ref = writer(rr::BlockKind::referenceIq);
    auto maps = writer(rr::BlockKind::channelMaps), power = writer(rr::BlockKind::currentPower), fused = writer(rr::BlockKind::fused);
    for (uint32_t n = 0; n < samples; ++n) {
      const Complex anchor = sequence == 9 ? Complex{} : physicalReference[n];
      raw.f64(n * 16, anchor.real()); raw.f64(n * 16 + 8, anchor.imag());
      raw.f64((samples + n) * 16, surveillance[n].real()); raw.f64((samples + n) * 16 + 8, surveillance[n].imag());
      ref.f64(n * 16, reference[n].real()); ref.f64(n * 16 + 8, reference[n].imag());
    }
    for (uint32_t row = 0; row < rows; ++row) for (uint32_t col = 0; col < columns; ++col) {
      const size_t native = (size_t(columns) + col) * rows + (row + rows / 2 + 1) % rows;
      maps.f32(native * 8, float(caf->data[row][col].real())); maps.f32(native * 8 + 4, float(caf->data[row][col].imag()));
      power.f64((size_t(row) * columns + col) * 8, 1e12); // Must never enter corrected fallback.
      fused.f64((size_t(row) * columns + col) * 16 + 8, col % value.fusion.beams);
    }
    const auto& rawBytes = snapshot.blocks.at(uint32_t(rr::BlockKind::rawIq) - 1).bytes;
    blah2::Sha256 hash; hash.update(rawBytes.data(), rawBytes.size()); snapshot.identity.rawIqHash = hash.finishBytes();
    const auto path = directory / ("composed-" + std::to_string(sequence) + ".vwrps");
    write(path, rr::encode(snapshot, value));
    auto source = sidecar(snapshot, value, firstSample + (sequence - 1) * hop);
    source.endSample = source.firstSample + samples; source.sampleRateHz = rateHz;
    cr::writeSidecarExclusive(path, source);
    const auto sealed = cr::loadValidatedSnapshot(path);
    if (sequence == 1) {
      rejects([&] { reader.append(sealed); }, "Legacy append silently selected a migration rate");
      auto bad = sealed; --bad.sidecar.endSample;
      rejects([&] { reader.appendAll(bad); }, "Wrong raw span seeded rate histories");
    }
    if (sequence == 2) {
      auto bad = sealed; bad.sidecar.identity.configHash[0] ^= 1;
      rejects([&] { reader.appendAll(bad); }, "Changed config seeded rate histories");
      bad = sealed; bad.sidecar.firstSample += 3 * samples; bad.sidecar.endSample += 3 * samples;
      rejects([&] { reader.appendAll(bad); }, "A raw-IQ gap bridged migration histories");
    }
    if (sequence == 1) {
      auto wrongPlan = request; wrongPlan.upstreamPlanSha256 = std::string(64, 'e');
      cr::ExperimentReader invalid(wrongPlan);
      rejects([&] { invalid.appendAll(sealed); }, "Reader accepted a mismatched upstream plan");
    }
    const auto decoded = cr::channelMaps(sealed);
    const auto migrated = blah2::integration::RangeMigrationReplay::process(decoded[1], rateHz, 64, request.migrationRates);
    for (size_t trial = 0; trial < history.size(); ++trial) {
      Experiment::ComplexMap expected(rows, migrated.columns);
      expected.delay.assign(value.delayAxis.begin() + migrated.firstColumn, value.delayAxis.begin() + migrated.firstColumn + migrated.columns);
      for (uint32_t row = 0; row < rows; ++row) for (uint32_t col = 0; col < migrated.columns; ++col)
        expected.data[row][col] = migrated.banks[trial].cells[size_t(row) * migrated.columns + col] *
          std::polar(1., gauge);
      history[trial].push_back(std::move(expected));
    }
    auto result = reader.appendAll(sealed);
    const auto projected = projectedReader.appendAll(sealed);
    check(migrationCounter->calls == sequence && projected.size() == result.size(),
      "One-hot projection transformed an inactive channel or lost a rate");
    for (size_t trial = 0; trial < result.size(); ++trial) {
      check(projected[trial].fallback->data == result[trial].fallback->data,
        "Skipping zero coefficients changed matched noncoherent input");
      for (size_t bank = 0; bank < 3; ++bank) {
        const auto& expected = result[trial].result.banks[bank];
        const auto& actual = projected[trial].result.banks[bank];
        check(actual.ready == expected.ready && actual.valid == expected.valid &&
          actual.coherence == expected.coherence && actual.dopplerOffsetHz == expected.dopplerOffsetHz,
          "Skipping zero coefficients changed coherent family admission");
        if (actual.ready) check(actual.map->data == expected.map->data && actual.firstSamples == expected.firstSamples,
          "Skipping zero coefficients changed coherent values or source lineage");
      }
    }
    check(result.size() == 3, "Composed reader spliced a winning migration rate");
    for (size_t trial = 0; trial < result.size(); ++trial) {
      const auto& rate = result[trial]; const auto& experiment = rate.result;
      const auto& producer = experiment.producer();
      check(producer.rateIndex == trial && producer.rateCount == 3 &&
        producer.rate == migrated.banks[trial].delayRateBinsPerSecond && producer.rateCorrectedFallback &&
        producer.perRateTrials == 18 && producer.combinedTrials == 54 &&
        producer.upstreamPlanSha256 == Experiment::planSha256(sealed.sidecar.retainedLineage->radarPlanHash) &&
        (!trial || producer.configurationSha256 != result[0].result.producer().configurationSha256),
        "Canonical temporal producer lost immutable rate/plan/exposure identity");
      check(rate.rateIndex == trial && rate.delayRateBinsPerSecond == request.migrationRates[trial] &&
        rate.rateCorrectedFallback && rate.firstColumn == migrated.firstColumn &&
        rate.source.firstSample == source.firstSample && rate.source.endSample == source.endSample &&
        rate.source.identity.configHash == sealed.sidecar.identity.configHash && rate.correlationSamples == 64,
        "Composed migration lost rate/raw/config lineage");
      check(rate.declaredPerCellTrials == 18 && rate.combinedPerCellTrials == 54,
        "Composed migration did not charge depth/path/rate/fallback trials");
      check(bool(rate.measuredPilot)==(sequence!=9) && (sequence==9 ||
        std::abs(rate.measuredPilot->normalizedCorrelation-std::polar(1.,-gauge))<1e-12),
        "Composed result lost measured pilot phase or its failure state");
      check(rate.recordedBeams.size() == rows * migrated.columns &&
        rate.recordedBeams[0] == migrated.firstColumn % value.fusion.beams + 1,
        "Recorded beam lineage did not use the same delay crop");
      const uint32_t col = uint32_t(int(sequence) - 5 - rate.fallback->delay.front());
      const size_t cell = 11 * migrated.columns + col;
      check(std::abs(rate.fallback->data[11][col].real() - std::norm(history[trial].back().data[11][col])) < 1e-6,
        "Corrected fallback used native power or a different rate");
      for (size_t bank = 0; bank < 3; ++bank) {
        const uint32_t depth = 2u << bank;
        if (sequence < depth || sequence == 9) continue;
        const auto& coherent = experiment.banks[bank]; const auto selected = experiment.hybridAt(bank, cell);
        check(coherent.ready && selected.valid && selected.coherent && coherent.motion[cell].delay == 1,
          "Continuous-IQ coherent path did not retain its one-bin motion");
        Complex oracle{};
        for (uint32_t age = 0; age < depth; ++age)
          oracle += history[trial][sequence - 1 - age].data[11][col - age] * std::polar(1., tau * doppler * age * hop / rateHz);
        oracle /= std::sqrt(double(depth));
        check(std::abs(selected.amplitude - oracle) < 1e-7 * std::max(1., std::abs(oracle)),
          "Composed 2/4/8-CPI complex phase differs from continuous-IQ oracle");
        check(selected.lineage.firstSamples[0] == source.firstSample &&
          selected.lineage.firstSamples[depth - 1] == source.firstSample - (depth - 1) * hop,
          "Composed coherent bank lost exact large sample counters");
      }
      if (sequence == 9) {
        const auto selected = experiment.hybridAt(2, cell);
        check(selected.valid && !selected.coherent && selected.power < 1e10 &&
          selected.lineage.depth == 8 && selected.lineage.firstSamples[0] == source.firstSample,
          "Pilot failure lost rate-corrected eight-CPI fallback or lineage");
      }
    }
    if (sequence == 1) retained = std::move(result);
    else check(retained[0].result.powerFallback == retained[0].fallback.get() &&
      std::isfinite(retained[0].fallback->data[0][0].real()), "Later append invalidated owned rate fallback");
    rejects([&] { reader.appendAll(sealed); }, "Duplicate source frame bridged rate histories");
  }
}
void overlappingFractionalReader(const fs::path& directory) {
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  constexpr uint32_t samples=1088, hop=544, fsHz=1088, rows=17, columns=49;
  constexpr double carrier=16320, tau=6.283185307179586476925286766559;
  auto value=config(); auto& g=value.geometry;
  g.range=90;g.doppler=rows;g.delays=columns;g.channels=2;g.delayMin=-24;
  g.clutterSamples=samples;value.correlation=64;value.sampleRate=fsHz;
  value.delayAxis.clear();value.dopplerAxis.clear();
  for(int c=-24;c<=24;++c)value.delayAxis.push_back(c);
  for(int r=-8;r<=8;++r)value.dopplerAxis.push_back(r);
  value.reference.analysisSamples=samples;value.reference.bandwidthHz=64;value.spectrumBins=17;
  value.detector.integrationCpis=8;
  value.detector.integrationMotionBins=track_before_detect::encodeMotionBins(0,0,true);
  value.fusion={blah2::resident::FusionMode::coherentRegularPolygon,12,carrier,.2,0,-1.2566370614359172,-.75,6,{}, {}};
  rr::test::enable(value);value.replay.frequencyHz=carrier;
  auto request=experimentConfig();request.spatialCoefficients={1.,0.};request.migrationRates={0.};
  request.temporal.delayMotionBins=0;request.temporal.dopplerMotionBins=0;
  request.temporal.minimumCoherence=.99;
  cr::ExperimentReader reader(request);
  auto directConfig=request;directConfig.migrationRates.clear();
  directConfig.temporal.interpolateDelay=true;
  directConfig.temporal.delayDriftPerHz=track_before_detect::delayDriftPerHz(hop,carrier);
  Experiment direct(directConfig,true);
  for(uint64_t sequence=1;sequence<=8;++sequence) {
    auto snapshot=rr::test::fixture(value,1,{sequence,sequence,1000+sequence});populatePilot(snapshot);
    auto& bytes=snapshot.blocks.at(uint32_t(rr::BlockKind::channelMaps)-1).bytes;
    blah2::resident::wire::Writer writer{{bytes.data(),bytes.size()}};
    for(uint32_t r=0;r<rows;++r)for(uint32_t c=0;c<columns;++c) {
      const double hz=value.dopplerAxis[r], walk=hz*hop/carrier;
      const auto z=std::polar(1.,tau*(.125*(value.delayAxis[c]+walk*(sequence-1))+hz*hop*(sequence-1)/fsHz));
      const auto native=size_t(c)*rows+(r+rows/2+1)%rows;
      writer.f32(native*8,float(z.real()));writer.f32(native*8+4,float(z.imag()));
    }
    const auto path=directory/("fractional-overlap-"+std::to_string(sequence)+".vwrps");
    write(path,rr::encode(snapshot,value));
    auto source=sidecar(snapshot,value,9007199254741000ULL+(sequence-1)*hop);
    source.endSample=source.firstSample+samples;source.sampleRateHz=fsHz;source.tuningHz=uint64_t(carrier);
    cr::writeSidecarExclusive(path,source);const auto sealed=cr::loadValidatedSnapshot(path);
    const auto decoded=cr::channelMaps(sealed);
    const auto migrated=blah2::integration::RangeMigrationReplay::process(decoded[0],fsHz,64,{0.});
    Experiment::ComplexMap map(rows,migrated.columns),zero(rows,migrated.columns),power(rows,migrated.columns);
    map.delay.assign(value.delayAxis.begin()+migrated.firstColumn,value.delayAxis.begin()+migrated.firstColumn+migrated.columns);
    map.doppler.assign(value.dopplerAxis.begin(),value.dopplerAxis.end());
    zero.delay=power.delay=map.delay;zero.doppler=power.doppler=map.doppler;
    for(uint32_t r=0;r<rows;++r)for(uint32_t c=0;c<migrated.columns;++c) {
      map.data[r][c]=migrated.banks[0].cells[size_t(r)*migrated.columns+c];
      power.data[r][c]={std::norm(map.data[r][c]),0};
    }
    Experiment::Frame frame{source.captureEpoch,sequence,source.firstSample,source.endSample,
      source.tuningHz,source.gainCalibrationEpoch,fsHz,true,true};
    Experiment::Pilot pilot{frame,0,1.,1.};
    auto expected=direct.process({&map,&zero},{0,1},frame,pilot,power);
    const auto actual=reader.appendAll(sealed);const auto& rate=actual[0];
    check(rate.hopSamples==(sequence==1?0:hop)&&
      rate.delayDriftPerHz==(sequence==1?0:directConfig.temporal.delayDriftPerHz),
      "Fractional replay bound CPI span instead of raw hop");
    const auto cell=size_t(11)*migrated.columns+24-migrated.firstColumn;
    for(size_t b=0;b<3;++b)if(sequence>=(2u<<b)) {
      const auto a=rate.result.hybridAt(b,cell),e=expected.hybridAt(b,cell);
      check(a.coherent&&e.coherent&&std::abs(a.amplitude-e.amplitude)<1e-12,
        "Overlapping fractional CPU/replay complex paths differ");
      check(rate.result.banks[b].coherence[cell]>.9999&&
        std::abs(a.amplitude-std::sqrt(double(2u<<b))*map.data[11][cell%migrated.columns])<.005,
        "Fractional overlap did not follow .1 bin per hop rather than .2 per span");
      check(rate.result.noncoherent.banks[b+1].detectorPower[cell]==expected.noncoherent.banks[b+1].detectorPower[cell],
        "Overlap binding changed canonical nearest-cell power fallback");
    }
    if(sequence==8) {
      auto bad=sealed;bad.sidecar.identity.logicalFrame++;bad.sidecar.identity.generation++;
      bad.sidecar.identity.consumedSequence++;bad.sidecar.firstSample+=hop+1;bad.sidecar.endSample+=hop+1;
      rejects([&]{reader.appendAll(bad);},"Changed overlap hop entered immutable rate history");
    }
  }
}
void fractionalPhase() {
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  using Complex = Experiment::Complex;
  Experiment::Config config; config.channelIds={0};config.anchorChannelId=0;config.spatialCoefficients={1.};
  config.temporal.delayMotionBins=0;config.temporal.dopplerMotionBins=0;
  config.temporal.minimumCoherence=.99;config.temporal.refineDopplerPhase=true;
  Experiment refined(config,true);auto baselineConfig=config;baselineConfig.temporal.refineDopplerPhase=false;
  Experiment baseline(baselineConfig,true);Experiment::ComplexMap map(3,1),power(3,1);
  map.delay={0};map.doppler={-10.,0.,10.};power.delay=map.delay;power.doppler=map.doppler;
  Experiment::Result result,unrefined;
  constexpr uint64_t first=9007199254741000ULL;
  for(uint64_t sequence=1;sequence<=8;++sequence){
    const Experiment::Frame frame{3,sequence,first+(sequence-1)*8,first+sequence*8,509000000,1,80,true,true};
    map.data[1][0]=std::polar(1.,2*std::acos(-1.)*2.5*.1*double(sequence-1));power.data[1][0]=1.;
    const Experiment::Pilot pilot{frame,0,1.,1.};
    result=refined.process({&map},{0},frame,pilot,power);
    unrefined=baseline.process({&map},{0},frame,pilot,power);
  }
  check(result.declaredPerCellTrials==28,"Fractional phase hypotheses were not charged");
  for(size_t bank=0;bank<3;++bank){
    const auto& value=result.banks[bank];
    check(value.valid[1]&&std::abs(std::norm(value.map->data[1][0])-double(2u<<bank))<1e-11&&
      std::abs(value.dopplerOffsetHz[1]-2.5)<1e-12,"Off-grid 2/4/8 phase refinement lost coherent gain or frequency");
    check(!unrefined.banks[bank].valid[1]&&unrefined.hybridAt(bank,1).power==1.,
      "Off-grid baseline did not preserve noncoherent fallback");
    check(value.lineageAt(1).firstSamples[0]==first+56,"Fractional phase lost exact large sample counter");
  }
  config.temporal.minimumCoherence=0;baselineConfig.temporal.minimumCoherence=0;
  Experiment noiseRefined(config,true),noiseBaseline(baselineConfig,true);
  std::mt19937 random(991);std::normal_distribution<double> normal(0,1/std::sqrt(2.));
  double searched=0,fixed=0;
  for(unsigned trial=0;trial<128;++trial){
    noiseRefined.reset();noiseBaseline.reset();
    for(uint64_t sequence=1;sequence<=8;++sequence){
      const Experiment::Frame frame{3,sequence,first+(sequence-1)*8,first+sequence*8,509000000,1,80,true,true};
      map.data[1][0]=Complex(normal(random),normal(random));power.data[1][0]=std::norm(map.data[1][0]);
      const Experiment::Pilot pilot{frame,0,1.,1.};
      result=noiseRefined.process({&map},{0},frame,pilot,power);
      unrefined=noiseBaseline.process({&map},{0},frame,pilot,power);
    }
    const double a=std::norm(result.banks[2].map->data[1][0]),b=std::norm(unrefined.banks[2].map->data[1][0]);
    check(a+1e-12>=b,"Fractional phase bank dropped its zero-frequency hypothesis");searched+=a;fixed+=b;
  }
  check(searched>1.2*fixed,"Noise phase-search inflation control is insensitive");
}
void continuousTrajectoryOracle() {
  using Engine = blah2::integration::CoherentPathEvidence;
  using Complex = std::complex<double>;
  constexpr uint32_t rows = 17, columns = 65, captureRate = 2048, processedRate = 1088;
  constexpr uint64_t hopSamples = 512, spanSamples = 2048, first = 9007199254741001ULL;
  constexpr double hop = double(hopSamples) / captureRate, origin = 8. / 17;
  const double tau = 2 * std::acos(-1.);
  const auto sinc = [](double x) { return x == 0 ? 1. : std::sin(std::acos(-1.) * x) / (std::acos(-1.) * x); };
  const Engine::TrajectoryTrial trial{.125, .025, .375};
  check(Engine::validateTrajectoryTrials({{}, trial, {-.125, 0, -.375}}) == 8,
    "Trajectory trial accounting includes unidentifiable depth-two curvature");
  for (const auto bad : {Engine::TrajectoryTrial{.5, 0, 0}, {0, .08, 0}, {0, 0, .51},
      {std::numeric_limits<double>::quiet_NaN(), 0, 0}})
    rejects([&] { Engine::validateTrajectoryTrials({{}, bad}); }, "Invalid trajectory grid admitted");
  rejects([&] { Engine::validateTrajectoryTrials({{}, {}}); }, "Duplicate trajectory admitted");
  rejects([&] { Engine::validateTrajectoryTrials({trial}); }, "Trajectory grid omitted its zero control");
  for (int direction : {-1, 1}) for (int motion : {-1, 1}) {
    Engine::Config config; config.delayMotionBins = config.dopplerMotionBins = 1;
    config.minimumCoherence = 0; config.phaseDirection = direction;
    config.dyadicMinimumCoherence = .8;
    config.delaySampleRateHz = processedRate; config.localDftPhaseOriginTwiceSamples = 1024;
    config.interpolateDelay = true; config.delayDriftPerHz = -.031; config.heterodyneCenterHz = 137;
    Engine engine(config);
    std::array<std::vector<Complex>, 8> raw;
    std::mt19937 random(1803); std::normal_distribution<double> normal;
    for (uint32_t sequence = 1; sequence <= 8; ++sequence) {
      auto& time = raw[sequence - 1]; time.resize(rows * columns);
      for (auto& value : time) value = {normal(random), normal(random)};
      Map<Complex> map(rows, columns); map.delay.resize(columns); map.doppler.resize(rows);
      for (uint32_t column = 0; column < columns; ++column) map.delay[column] = int(column);
      for (uint32_t row = 0; row < rows; ++row) {
        map.doppler[row] = double(row) - 8;
        // Map initializes cells to one; a direct DFT accumulator starts at zero.
        std::fill(map.data[row].begin(), map.data[row].end(), Complex{});
        for (uint32_t column = 0; column < columns; ++column)
          for (uint32_t n = 0; n < rows; ++n)
            map.data[row][column] += time[column * rows + n] *
              std::polar(1. / rows, -tau * map.doppler[row] * n / rows);
      }
      const auto begin = first + (sequence - 1) * hopSamples;
      engine.process(map, 7, sequence, begin, captureRate, nullptr, begin + spanSamples,
        nullptr, nullptr, nullptr, nullptr, nullptr, true);
    }
    const uint64_t cell = uint64_t(motion > 0 ? 12 : 4) * columns + 32;
    for (uint32_t depth : {2u, 4u, 8u}) {
      auto tested = trial; if (depth == 2) tested.curvatureCyclesPerHopSquared = 0;
      const Engine::FixedHypothesis hypothesis{depth, 0, 0, {int8_t(motion), int8_t(motion)}};
      const auto result = engine.trajectoryReadout(hypothesis, cell, tested);
      check(result.valid && result.lineage.firstSamples[0] == first + 7 * hopSamples &&
        result.lineage.endSamples[depth - 1] == first + (8 - depth) * hopSamples + spanSamples,
        "Continuous trajectory lost exact overlapping source intervals");
      const double endpoint = double(cell / columns) - 8 + tested.frequencyCyclesPerHop / hop;
      const double rate = motion / hop + tested.curvatureCyclesPerHopSquared / (hop * hop);
      Complex sum{}; double power = 0;
      for (uint32_t age = 0; age < depth; ++age) {
        const double t = -double(age) * hop, frequency = endpoint + rate * t;
        const double range = 32 + (motion + tested.delayBinsPerHop) * t / hop +
          config.delayDriftPerHz * (endpoint * t + .5 * rate * t * t) / hop;
        const int lower = range == std::round(range) ? int(range) : int(std::floor(range)) - 7;
        const int upper = range == std::round(range) ? lower : lower + 15;
        Complex expected{}; double normalization = 0;
        // Independent direct DTFT of retained time-domain samples; no native
        // finite-DFT interpolation weights or production range kernel used.
        for (int column = lower; column <= upper; ++column) {
          const double weight = lower == upper ? 1 : sinc(range - column) * sinc((range - column) / 8);
          Complex frequencySample{};
          for (uint32_t n = 0; n < rows; ++n)
            frequencySample += raw[7 - age][uint32_t(column) * rows + n] *
              std::polar(1. / rows, -tau * frequency * n / rows);
          expected += weight * frequencySample *
            std::polar(1., -tau * config.heterodyneCenterHz * (column - 32.) / processedRate);
          normalization += weight;
        }
        expected /= normalization;
        expected *= std::polar(1., direction * tau * (-endpoint * t - .5 * rate * t * t + rate * t * origin));
        check(std::abs(expected - result.correctedSamples[age]) < 3e-12 &&
          std::abs(result.sourceRows[age] - (frequency + 8)) < 2e-12 &&
          std::abs(result.sourceColumns[age] - range) < 2e-12 &&
          result.firstColumns[age] == lower && result.lastColumns[age] == upper,
          "Continuous frequency/rate/range/gauge differs from independent time-domain oracle");
        sum += expected; power += std::norm(expected);
      }
      check(std::abs(result.amplitude - sum / std::sqrt(double(depth))) < 3e-12 &&
        std::abs(result.matchedNoncoherentPower - power / depth) < 3e-12 &&
        std::abs(result.coherence - std::norm(sum) / (depth * power)) < 3e-12,
        "Trajectory complex sum or amplitude-decorrelation denominator differs");
      const auto zero = engine.trajectoryReadout(hypothesis, cell, {});
      const auto fixed = engine.fixedHypothesisPatch(engine.fixedHypothesisIndex(hypothesis), cell, 1);
      check(zero.valid && zero.amplitude == fixed.map->data[1][1],
        "Zero trajectory changed canonical fixed-hypothesis arithmetic");
      blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::now()};
      rejects([&] { engine.trajectoryReadout(hypothesis, cell, tested, &expired); },
        "Trajectory ignored its exhausted deadline");
    }
    const auto unsupported = engine.trajectoryReadout({8, 0, 0, {}}, 0, {-.125, 0, 0});
    check(!unsupported.valid && unsupported.projectionWorkBound > 0 && unsupported.lineage.depth == 8,
      "Unsupported Doppler trajectory escaped trial/work charging or lost lineage");
    rejects([&] { engine.trajectoryReadout({2, 0, 0, {}}, cell, trial); },
      "Unidentifiable two-CPI curvature admitted");
    // Shared preparation must retain per-CUT support. The edge trajectory
    // loses its oldest range stencil while its shorter prefix remains valid.
    blah2::utility::FixedExecutor workers(2);
    blah2::integration::EvidenceWorkBudget budget{std::chrono::steady_clock::time_point::max(), nullptr, &workers};
    const Engine::FixedHypothesis adaptiveHypothesis{8, 0, 0, {int8_t(motion), int8_t(motion)}};
    std::vector<Engine::AdaptiveResult> requests(3);
    for (size_t index = 0; index < requests.size(); ++index) {
      auto& request = requests[index]; request.hypothesis = adaptiveHypothesis;
      request.cell = index == 0 ? cell : index == 1 ? cell + 1 :
        cell / columns * columns + (motion > 0 ? 10 : columns - 11);
      request.lineage = engine.trajectoryReadout(adaptiveHypothesis, request.cell, {}).lineage;
      request.sourceIntervalsAvailable = true; request.canonicalNoncoherentPower = 1;
    }
    engine.adaptiveReadouts(requests, budget);
    for (const auto& request : requests) for (uint32_t index = 0; index < 48; ++index) {
      auto hypothesis = adaptiveHypothesis; hypothesis.depth = 2u << (index / 16);
      const auto scalar = engine.trajectoryReadout(hypothesis, request.cell, Engine::adaptiveTrajectory(index % 16));
      const auto& grouped = request.trials[index];
      check(request.valid && request.evaluatedTrials == 48 && grouped.valid == scalar.valid &&
        grouped.power == std::norm(scalar.amplitude) && grouped.coherence == scalar.coherence &&
        grouped.matchedNoncoherentPower == scalar.matchedNoncoherentPower,
        "Grouped physical trajectory changed support, trial accounting, or scalar arithmetic");
    }
    check(requests.back().trials[0].valid && !requests.back().trials[32].valid,
      "Grouped support regression fixture lost its shallow-valid/deep-invalid control");
  }
}
void continuousTrajectoryGainAndAudit() {
  using Engine = blah2::integration::CoherentPathEvidence;
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  using Complex = std::complex<double>;
  const double tau = 2 * std::acos(-1.), hop = .25, origin = 8. / 17;
  const Engine::TrajectoryTrial trial{.125, .025, .375};
  Experiment::Config config; config.channelIds = {0}; config.spatialCoefficients = {1.};
  config.temporal.delayMotionBins = config.temporal.dopplerMotionBins = 0;
  config.temporal.minimumCoherence = 0; config.temporal.dyadicMinimumCoherence = .8;
  config.temporal.localDftPhaseOriginTwiceSamples = 1024;
  blah2::detection::CoherentCfarUnion::Config cfar; cfar.guard = 0; cfar.training = 1;
  config.fixedHypothesisCfar = cfar;
  constexpr uint64_t cell = 10 * 65 + 32;
  Experiment::Config::FixedAudit declared;
  declared.cells = {cell}; declared.sequence = 8;
  declared.snapshotSha256 = std::string(64, 'a'); declared.inputSha256 = std::string(64, 'b');
  declared.dyadicHypotheses = {{8, 0, 0, {}}};
  declared.trajectoryTrials = {{}, trial, {.125, 0, .375}};
  config.fixedHypothesisAudit = declared;
  auto altered = config; altered.fixedHypothesisAudit->trajectoryTrials[1].delayBinsPerHop = .25;
  check(Experiment::configurationSha256(config) != Experiment::configurationSha256(altered),
    "Trajectory grid was not bound to immutable producer identity");
  const auto execute = [&](bool fade) {
    Experiment engine(config, true); Experiment::Result before;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      const double t = (double(sequence) - 8) * hop, endpoint = 2 + trial.frequencyCyclesPerHop / hop;
      const double rate = trial.curvatureCyclesPerHopSquared / (hop * hop), hz = endpoint + rate * t;
      const double center = 32 + trial.delayBinsPerHop * t / hop;
      const double phaseAtCenter = endpoint * t + .5 * rate * t * t;
      const double amplitude = fade && sequence != 8 ? .01 : 1.;
      Map<Complex> map(17, 65), power(17, 65);
      map.delay.resize(65); map.doppler.resize(17);
      for (uint32_t column = 0; column < 65; ++column) map.delay[column] = int(column);
      for (uint32_t row = 0; row < 17; ++row) {
        map.doppler[row] = double(row) - 8;
        for (uint32_t column = 0; column < 65; ++column) {
          // A locally stationary finite aperture, centred on a globally
          // accelerating phase law, plus a fractional translating Gaussian.
          const double envelope = amplitude * std::exp(-.08 * std::pow(column - center, 2));
          map.data[row][column] = {};
          for (uint32_t n = 0; n < 17; ++n)
            map.data[row][column] += std::polar(envelope / 17,
              tau * (phaseAtCenter - hz * origin + (hz - map.doppler[row]) * n / 17));
          power.data[row][column] = std::norm(map.data[row][column]);
        }
      }
      power.delay = map.delay; power.doppler = map.doppler;
      const uint64_t begin = (sequence - 1) * 272;
      const Experiment::Frame frame{7, sequence, begin, begin + 1088, 509000000, 1, 1088, true, true};
      const Experiment::Pilot pilot{frame, 0, {1, 0}, 1};
      before = engine.process({&map}, {0}, frame, pilot, power);
    }
    const auto original = before.noncoherentAt(2, cell).power;
    blah2::integration::EvidenceWorkBudget budget{std::chrono::steady_clock::time_point::max()};
    const auto result = engine.trajectoryAudit(budget);
    check(result.declaredTrials == 8 && result.results.size() == 8 &&
      before.noncoherentAt(2, cell).power == original && !before.nullCalibrated,
      "Observation-only trajectory audit altered the NC product or trial count");
    const auto& matched = result.results[6]; // cell, depth, then declared trial order.
    check(matched.hypothesis.depth == 8 && matched.trial == trial && matched.valid,
      "Trajectory audit result ordering differs from its deterministic declaration");
    if (fade) check(matched.coherence < .2 && matched.samplePower[7] < .001 * matched.samplePower[0],
      "Motion correction concealed amplitude decorrelation");
    else check(matched.coherence > .999 && std::norm(matched.amplitude) > 7.9 &&
      matched.coherence > result.results[5].coherence + .1,
      "Matched continuous trajectory did not recover eight-CPI coherent gain");
    blah2::utility::FixedExecutor executor(2); budget.executor = &executor;
    const auto parallel = engine.trajectoryAudit(budget);
    check(parallel.projectionWorkBound == result.projectionWorkBound, "Parallel trajectory changed declared work");
    for (size_t index = 0; index < result.results.size(); ++index)
      check(parallel.results[index].amplitude == result.results[index].amplitude &&
        parallel.results[index].coherence == result.results[index].coherence,
        "Parallel trajectory changed deterministic numerical results");
  };
  execute(false); execute(true);
  // Admission charges the whole family before observing even unsupported
  // range paths. A wide explicit grid cannot recycle skipped/invalid work.
  config.temporal.localDftPhaseOriginTwiceSamples = 4096;
  auto& large = *config.fixedHypothesisAudit;
  large.cells.clear(); large.dyadicHypotheses.clear(); large.trajectoryTrials = {{}};
  for (uint32_t index = 0; index < 64; ++index) {
    large.cells.push_back(32 * 65 + index); large.dyadicHypotheses.push_back({8, 0, 0, {}});
  }
  for (uint32_t index = 1; index < 256; ++index)
    large.trajectoryTrials.push_back({.125, 0, double(index) / 512});
  Experiment bounded(config, true);
  Map<Complex> map(65, 65), power(65, 65);
  map.delay.resize(65); map.doppler.resize(65);
  for (uint32_t index = 0; index < 65; ++index) {
    map.delay[index] = int(index); map.doppler[index] = (double(index) - 32) * 17 / 65;
    std::fill(map.data[index].begin(), map.data[index].end(), Complex{1, 0});
  }
  power = map;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    const Experiment::Frame frame{7, sequence, (sequence - 1) * 272, (sequence - 1) * 272 + 1088,
      509000000, 1, 1088, true, true};
    bounded.process({&map}, {0}, frame, Experiment::Pilot{frame, 0, {1, 0}, 1}, power);
  }
  blah2::integration::EvidenceWorkBudget budget{std::chrono::steady_clock::time_point::max()};
  rejects([&] { bounded.trajectoryAudit(budget); }, "Large trajectory family admitted a serial fallback");
  blah2::utility::FixedExecutor executor(2); budget.executor = &executor;
  rejects([&] { bounded.trajectoryAudit(budget); }, "Trajectory family bypassed aggregate work capacity");
}
bool sameTrajectory(const blah2::integration::CoherentPathEvidence::TrajectoryResult& a,
    const blah2::integration::CoherentPathEvidence::TrajectoryResult& b) {
  const auto& x = a.lineage; const auto& y = b.lineage;
  return a.valid == b.valid && a.hypothesis.depth == b.hypothesis.depth &&
    a.hypothesis.beam == b.hypothesis.beam && a.hypothesis.phase == b.hypothesis.phase &&
    a.hypothesis.motion.delay == b.hypothesis.motion.delay && a.hypothesis.motion.doppler == b.hypothesis.motion.doppler &&
    a.trial == b.trial && a.cell == b.cell && a.projectionWorkBound == b.projectionWorkBound &&
    a.amplitude == b.amplitude && a.coherence == b.coherence && a.matchedNoncoherentPower == b.matchedNoncoherentPower &&
    a.endpointDopplerHz == b.endpointDopplerHz && a.rateHzPerSecond == b.rateHzPerSecond &&
    a.sourceRows == b.sourceRows && a.sourceColumns == b.sourceColumns && a.samplePower == b.samplePower &&
    a.firstColumns == b.firstColumns && a.lastColumns == b.lastColumns && a.correctedSamples == b.correctedSamples &&
    x.epoch == y.epoch && x.newestSequence == y.newestSequence && x.depth == y.depth &&
    x.delayMotion == y.delayMotion && x.dopplerMotion == y.dopplerMotion && x.sequences == y.sequences &&
    x.firstSamples == y.firstSamples && x.endSamples == y.endSamples;
}
void adaptiveReadoutContracts() {
  using Engine = blah2::integration::CoherentPathEvidence;
  using Budget = blah2::integration::EvidenceWorkBudget;
  using Complex = std::complex<double>;
  blah2::utility::FixedExecutor workers(2), otherWorkers(1);
  const uint32_t rows = 17, columns = 65;
  const uint32_t rate = rows * 64, hopSamples = rate / 4;
  const double tau = 2 * std::acos(-1.), hop = double(hopSamples) / rate;
  const double origin = double((rows - 1) * 64) / (2 * rate);
  for (const uint32_t expectedDepth : {8u, 4u, 2u, 0u}) {
    Engine::Config config; config.delayMotionBins = config.dopplerMotionBins = 0;
    config.minimumCoherence = 0; config.dyadicMinimumCoherence = .8;
    config.localDftPhaseOriginTwiceSamples = uint64_t(rows - 1) * 64;
    Engine engine(config), unqualified([&] { auto copy = config; copy.localDftPhaseOriginTwiceSamples = 0; return copy; }());
    Engine::Bank newest;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      Map<Complex> map(rows, columns); map.delay.resize(columns); map.doppler.resize(rows);
      for (uint32_t column = 0; column < columns; ++column) map.delay[column] = int(column);
      const double amplitude = 8 - sequence < std::max(1u, expectedDepth) ? 1. : .01;
      const double frequency = 2 + .125 / hop, t = (double(sequence) - 8) * hop;
      for (uint32_t row = 0; row < rows; ++row) {
        map.doppler[row] = double(row) - rows / 2; Complex value{};
        // Independent finite-aperture tone, with the producer's uncentred DFT
        // and exact aperture-centre timestamp. No fitted target phase input.
        for (uint32_t sample = 0; sample < rows; ++sample)
          value += std::polar(amplitude / rows, tau * (frequency * (t - origin) +
            (frequency - map.doppler[row]) * sample / rows));
        std::fill(map.data[row].begin(), map.data[row].end(), value);
      }
      const uint64_t begin = (sequence - 1) * hopSamples;
      auto banks = engine.process(map, 7, sequence, begin, rate, nullptr, begin + rate,
        nullptr, nullptr, nullptr, nullptr, nullptr, true);
      newest = std::move(banks[2]);
      unqualified.process(map, 7, sequence, begin, rate, nullptr, begin + rate,
        nullptr, nullptr, nullptr, nullptr, nullptr, true);
    }
    std::vector<Engine::AdaptiveResult> requests(5);
    for (size_t index = 0; index < requests.size(); ++index) {
      auto& request = requests[index]; request.hypothesis = {8, 0, 0, {}};
      // An unsorted contiguous group, another Doppler row, and a sparse
      // column exercise grouping, strip reuse, and original receipt order.
      const std::array<uint32_t, 5> offsets{1, 0, 2, 1, 10};
      request.cell = uint64_t(rows / 2 + (index == 3 ? 3 : 2)) * columns + columns / 2 + offsets[index];
      request.lineage = newest.window; request.sourceIntervalsAvailable = true;
      request.canonicalNoncoherentPower = 1.25;
    }
    const auto evaluate = [&](blah2::utility::FixedExecutor& executor) {
      auto results = requests;
      Budget budget{std::chrono::steady_clock::time_point::max(), nullptr, &executor};
      engine.adaptiveReadouts(results, budget);
      for (const auto& result : results) {
        check(result.valid && result.evaluatedTrials == 48 && result.validTrials == 48,
          "Adaptive readout did not complete its full declared family");
        check(result.selectedDepth == expectedDepth, "Adaptive readout failed deepest coherent 8/4/2/NC selection");
        check(result.lineage.sequences == requests[0].lineage.sequences,
          "Adaptive readout changed frozen NC8 lineage");
        if (expectedDepth) {
          const auto frequencyTrial = result.cell / columns == rows / 2 + 2 ? 10u : 7u;
          check(result.selectedTrial % 16 == frequencyTrial && result.selected.coherence > .999999 &&
            std::abs(result.score - expectedDepth) < 1e-10,
            "Adaptive physical frequency sampling failed coherent gain or deterministic selection");
          check(result.selected.lineage.depth == expectedDepth && result.selected.hypothesis.phase == 0,
            "Adaptive selected prefix lost exact lineage or injected a phase-only hypothesis");
          const auto scalar = engine.trajectoryReadout(result.selected.hypothesis, result.cell,
            Engine::adaptiveTrajectory(result.selectedTrial % 16));
          check(sameTrajectory(result.selected, scalar),
            "Adaptive selected prefix differs from scalar complex samples, metadata or zero tails");
        } else check(result.score == 1.25 && std::string(result.status) == "noncoherent_fallback",
          "Adaptive refusal changed the canonical NC8 fallback");
      }
      return results;
    };
    const auto parallel = evaluate(workers);
    const auto oneWorker = evaluate(otherWorkers);
    for (size_t cut = 0; cut < requests.size(); ++cut) for (uint32_t index = 0; index < 48; ++index) {
      const auto& a = parallel[cut].trials[index]; const auto& b = oneWorker[cut].trials[index];
      check(a.power == b.power && a.coherence == b.coherence && a.valid == b.valid,
        "Adaptive worker count changed numerical results");
      auto hypothesis = requests[cut].hypothesis; hypothesis.depth = 2u << (index / 16);
      const auto independent = engine.trajectoryReadout(hypothesis, requests[cut].cell, Engine::adaptiveTrajectory(index % 16));
      check(a.power == std::norm(independent.amplitude) && a.coherence == independent.coherence &&
        a.matchedNoncoherentPower == independent.matchedNoncoherentPower,
        "Adaptive prefix reuse changed the canonical physical sampler");
    }
    auto refused = requests;
    Budget expired{std::chrono::steady_clock::now(), nullptr, &workers};
    engine.adaptiveReadouts(refused, expired);
    check(!refused[0].valid && !refused[0].selectedDepth && refused[0].score == 1.25 &&
      refused[0].evaluatedTrials == 0 && refused[0].projectionWorkBound == parallel[0].projectionWorkBound,
      "Expired adaptive work exposed a coherent selection or discounted its declared work");
    for (const auto& trial : refused[0].trials)
      check(std::string(trial.status) == "deadline_or_execution_refused", "Adaptive omitted an unexecuted trial");
    Budget unlimited{std::chrono::steady_clock::time_point::max(), nullptr, &workers};
    std::vector<Engine::AdaptiveResult> empty;
    const auto refusedAs = [](const char* actual, const char* expected) {
      return actual && std::string_view(actual) == expected;
    };
    check(engine.adaptiveReadouts(empty, unlimited, nullptr, 2) == nullptr,
      "Adaptive empty qualified batch was refused");
    check(refusedAs(engine.adaptiveReadouts(empty, unlimited, nullptr, 4), "executor_plan_refused"),
      "Adaptive empty denominator bypassed immutable executor tier");
    check(refusedAs(engine.adaptiveReadouts(empty, expired, nullptr, 2), "deadline_or_execution_refused"),
      "Adaptive empty denominator bypassed its deadline");
    auto noExecutor = unlimited; noExecutor.executor = nullptr;
    check(refusedAs(engine.adaptiveReadouts(empty, noExecutor, nullptr, 2), "parallel_executor_unavailable"),
      "Adaptive empty denominator bypassed executor admission");
    refused = requests; engine.adaptiveReadouts(refused, unlimited, nullptr, 4);
    for (size_t cut = 0; cut < refused.size(); ++cut) {
      const auto& result = refused[cut];
      check(!result.valid && !result.selectedDepth && result.evaluatedTrials == 0 &&
        result.projectionWorkBound == parallel[cut].projectionWorkBound && result.score == result.canonicalNoncoherentPower &&
        std::string(result.status) == "executor_plan_refused", "Adaptive admitted a stale executor-capacity plan");
      for (const auto& trial : result.trials)
        check(std::string(trial.status) == "executor_plan_refused", "Executor-plan refusal omitted trial status");
    }
    refused = requests; unqualified.adaptiveReadouts(refused, unlimited);
    check(!refused[0].valid && !refused[0].selectedDepth && refused[0].score == 1.25 &&
      refused[0].evaluatedTrials == 0 && std::string(refused[0].status) == "native_dft_or_history_unqualified",
      "Adaptive readout silently substituted phase-only or rounded sampling");
    refused = requests; refused[0].lineage.firstSamples[0] += 1;
    engine.adaptiveReadouts(refused, unlimited);
    check(!refused[0].valid && std::string(refused[0].status) == "projection_or_lineage_refused",
      "Adaptive readout admitted stale raw interval lineage");
    for (uint32_t field = 0; field < 4; ++field) {
      refused = requests;
      if (field == 0) --refused[0].lineage.depth;
      if (field == 1) ++refused[0].lineage.newestSequence;
      if (field == 2) ++refused[0].lineage.delayMotion;
      if (field == 3) ++refused[0].lineage.dopplerMotion;
      engine.adaptiveReadouts(refused, unlimited);
      for (const auto& result : refused) {
        check(!result.valid && result.evaluatedTrials == 0 && result.score == result.canonicalNoncoherentPower &&
          std::string(result.status) == "projection_or_lineage_refused",
          "Adaptive admitted contradictory scalar NC8 lineage metadata");
        for (const auto& trial : result.trials)
          check(std::string(trial.status) == "projection_or_lineage_refused", "Lineage refusal omitted trial status");
      }
    }
    refused = requests; unlimited.executor = nullptr; engine.adaptiveReadouts(refused, unlimited);
    check(!refused[0].valid && std::string(refused[0].status) == "parallel_executor_unavailable",
      "Adaptive readout admitted a serial heavy fallback");
  }
}
void checkAdaptiveSourceSchedule(const blah2::integration::CoherentPathEvidence::AdaptiveTimings& timings) {
  check(timings.sourceGroups <= timings.sourceSchedule.size(), "Adaptive dispatch exceeds its bounded group count");
  for (size_t index = 1; index < timings.sourceGroups; ++index) {
    const auto& a = timings.sourceSchedule[index - 1]; const auto& b = timings.sourceSchedule[index];
    check(a.work > b.work || (a.work == b.work &&
      std::tie(a.age, a.beam, a.channels) < std::tie(b.age, b.beam, b.channels)),
      "Adaptive groups are not largest-work-first with canonical unique tie breaks");
  }
}
void adaptiveSourceSpanContracts() {
  using Engine = blah2::integration::CoherentPathEvidence;
  using Complex = std::complex<double>;
  rejects([] { (void)Engine::adaptiveSourceRowsPerBlock(0); }, "Empty source block was admitted");
  rejects([] { (void)Engine::adaptiveSourceRowsPerBlock(Engine::adaptiveMaximumReadouts * 64 + 1); },
    "Oversized source block was admitted");
  for (uint32_t width = 1; width <= Engine::adaptiveMaximumReadouts * 64; ++width) {
    const auto block = Engine::adaptiveSourceRowsPerBlock(width);
    const auto bytes = uint64_t(width) * block * sizeof(Complex);
    check(block == (width <= 1024 ? 16u : 8u) && bytes <= (256u << 10) &&
      (block == Engine::adaptiveSourceMaximumRowBlock || 2 * bytes > (256u << 10)),
      "Source row block did not maximize bounded 8/16-row capacity");
  }
  constexpr uint32_t rows = 17, columns = 257, rate = rows * 64, hop = rate / 4;
  Engine::Config config; config.minimumCoherence = 0; config.dyadicMinimumCoherence = .8;
  config.delayMotionBins = config.dopplerMotionBins = 0; config.beamCount = 3;
  config.interpolateDelay = true; config.delayDriftPerHz = -.03;
  config.localDftPhaseOriginTwiceSamples = (rows - 1) * 64;
  Engine engine(config); Engine::Bank newest;
  std::vector<uint32_t> beams(rows * columns, 1);
  blah2::integration::TemporalEvidence::Result guide;
  for (uint32_t sequence = 1; sequence <= 8; ++sequence) {
    Engine::SpatialInput spatial; spatial.beams = 3;
    spatial.weights = {{.625, -.125}, {-.25, .375}, {-.125, .5}, {.75, -.25}, {.375, .25}, {-.5, .125}};
    for (uint32_t channel = 0; channel < 2; ++channel) {
      auto map = std::make_shared<Map<Complex>>(rows, columns);
      for (uint32_t column = 0; column < columns; ++column) map->delay.push_back(int(column));
      for (uint32_t row = 0; row < rows; ++row) {
        map->doppler.push_back(int(row) - int(rows / 2));
        for (uint32_t column = 0; column < columns; ++column)
          map->data[row][column] = {
            double(int((column * 13 + row * 7 + sequence * 3 + channel) % 37) - 18) / 32,
            double(int((column * 5 + row * 11 + sequence + channel * 7) % 41) - 20) / 64};
      }
      spatial.channels.push_back(map.get()); spatial.owners.push_back(std::move(map));
    }
    const uint64_t first = uint64_t(sequence - 1) * hop;
    auto banks = engine.process(*spatial.channels.front(), 9, sequence, first, rate, &beams,
      first + rate, nullptr, nullptr, &spatial, &guide, nullptr, true);
    newest = std::move(banks[2]);
  }
  // Equal small beam groups arrive first; the heavy beam arrives last. Its
  // five separated four-CUT clusters retain sparse/overlap/64-tile coverage.
  // Beams 1 and 3 have identical geometry, forcing deterministic cost ties.
  std::vector<Engine::AdaptiveResult> requests;
  for (uint32_t beam : {1u, 3u, 2u}) for (uint32_t cluster = 0; cluster < (beam == 2 ? 5u : 1u); ++cluster)
      for (uint32_t offset = 0; offset < 4; ++offset) {
    Engine::AdaptiveResult request; request.hypothesis = {8, beam, 0, {}};
    request.cell = uint64_t(10) * columns + 24 + 44 * cluster + offset;
    request.lineage = newest.window; request.sourceIntervalsAvailable = true;
    request.canonicalNoncoherentPower = 1.25; requests.push_back(request);
  }
  blah2::utility::FixedExecutor workers(2);
  blah2::integration::EvidenceWorkBudget budget{std::chrono::steady_clock::time_point::max(), nullptr, &workers};
  Engine::AdaptiveTimings timings;
  auto results = requests;
  check(engine.adaptiveReadouts(results, budget, &timings, 2) == nullptr, "Adaptive source-span fixture refused");
  checkAdaptiveSourceSchedule(timings);
  check(timings.sourceGroups == 24 && timings.sourceSchedule[0].beam == 2,
    "Adaptive scheduling did not move the late heavy beam before small groups");
  check(timings.minimumSourceRowBlock == 16 && timings.maximumSourceRowBlock == 16 &&
    timings.sourceRowBlocks == 2 * timings.sourceGroups && timings.streamingSourceBytes <= (256u << 10),
    "Source fixture did not cover a 16-row block plus a one-row tail within its bound");
  for (uint32_t age = 0; age < 8; ++age) {
    size_t first = timings.sourceGroups, third = timings.sourceGroups;
    for (size_t index = 0; index < timings.sourceGroups; ++index) {
      const auto& task = timings.sourceSchedule[index];
      if (task.age == age && task.beam == 1) first = index;
      if (task.age == age && task.beam == 3) third = index;
    }
    check(first < third && third < timings.sourceGroups &&
      timings.sourceSchedule[first].work == timings.sourceSchedule[third].work,
      "Adaptive source scheduling lost equal-cost age/beam tie coverage");
  }
  check(timings.sourceSpans > timings.sourceGroups && timings.sourceSpanTileSplits > 0 &&
    timings.maximumSourceSpan > 1 && timings.maximumSourceSpan <= 64 && timings.sourceSpanBytes <= (6u << 10),
    "Adaptive source spans did not cover sparse, contiguous and 64-tile-boundary cases within their bound");
  for (const auto& result : results) {
    check(result.valid && result.evaluatedTrials == 48 && result.validTrials == 48,
      "Adaptive source-span fixture lost a declared trial");
    for (uint32_t index = 0; index < Engine::adaptiveTrials; ++index) {
      auto hypothesis = result.hypothesis; hypothesis.depth = 2u << (index / 16);
      const auto scalar = engine.trajectoryReadout(hypothesis, result.cell, Engine::adaptiveTrajectory(index % 16));
      const auto& trial = result.trials[index];
      check(trial.valid == scalar.valid && trial.power == std::norm(scalar.amplitude) &&
        trial.coherence == scalar.coherence && trial.matchedNoncoherentPower == scalar.matchedNoncoherentPower,
        "Contiguous source span changed exact scalar channel/tap/row accumulation");
      if (result.selectedDepth && result.selectedTrial == index)
        check(sameTrajectory(result.selected, scalar), "Contiguous source span changed selected samples or metadata");
    }
  }
  auto reversed = requests; std::reverse(reversed.begin(), reversed.end());
  blah2::utility::FixedExecutor otherWorkers(4); auto otherBudget = budget; otherBudget.executor = &otherWorkers;
  Engine::AdaptiveTimings otherTimings;
  check(engine.adaptiveReadouts(reversed, otherBudget, &otherTimings, 4) == nullptr,
    "Adaptive reordered source-group fixture refused");
  checkAdaptiveSourceSchedule(otherTimings);
  check(otherTimings.sourceGroups == timings.sourceGroups &&
    otherTimings.streamingSourceBytes == timings.streamingSourceBytes &&
    otherTimings.streamingAccumulatorBytes == timings.streamingAccumulatorBytes &&
    otherTimings.minimumSourceRowBlock == timings.minimumSourceRowBlock &&
    otherTimings.maximumSourceRowBlock == timings.maximumSourceRowBlock &&
    otherTimings.sourceRowBlocks == timings.sourceRowBlocks &&
    otherTimings.sourceSpanBytes == timings.sourceSpanBytes,
    "Adaptive scheduling changed source/accumulator/span metadata bounds");
  for (size_t index = 0; index < timings.sourceGroups; ++index) {
    const auto& a = timings.sourceSchedule[index]; const auto& b = otherTimings.sourceSchedule[index];
    check(a.work == b.work && a.age == b.age && a.beam == b.beam && a.channels == b.channels,
      "Adaptive dispatch order depends on request order or executor width");
  }
  for (size_t cut = 0; cut < results.size(); ++cut) {
    const auto& a = results[cut]; const auto& b = reversed[results.size() - 1 - cut];
    check(a.valid == b.valid && std::string_view(a.status) == b.status &&
      a.evaluatedTrials == b.evaluatedTrials && a.validTrials == b.validTrials &&
      a.projectionWorkBound == b.projectionWorkBound && a.selectedDepth == b.selectedDepth &&
      a.selectedTrial == b.selectedTrial && a.score == b.score && sameTrajectory(a.selected, b.selected),
      "Adaptive scheduling changed selection, exact samples or lineage");
    for (uint32_t index = 0; index < Engine::adaptiveTrials; ++index) {
      const auto& x = a.trials[index]; const auto& y = b.trials[index];
      check(x.valid == y.valid && std::string_view(x.status) == y.status && x.power == y.power &&
        x.coherence == y.coherence && x.matchedNoncoherentPower == y.matchedNoncoherentPower,
        "Adaptive scheduling changed a declared physical trial");
    }
  }
}
void adaptiveMixedReadoutPerformance(uint32_t workerCount = 2) {
  namespace fixture = adaptive_mixed_fixture;
  using Engine = blah2::integration::CoherentPathEvidence;
  using Budget = blah2::integration::EvidenceWorkBudget;
  using Complex = std::complex<double>;
  Engine::Config config; config.delayMotionBins = 2; config.dopplerMotionBins = 4;
  config.minimumCoherence = 0; config.dyadicMinimumCoherence = .8;
  config.beamCount = fixture::beams; config.interpolateDelay = true;
  config.delayDriftPerHz = fixture::delayDrift;
  config.localDftPhaseOriginTwiceSamples = fixture::phaseOriginTwiceSamples;
  config.delaySampleRateHz = fixture::sampleRate;
  Engine engine(config); Engine::Bank newest;
  std::vector<uint32_t> selectedBeams(uint64_t(fixture::rows) * fixture::columns, 1);
  blah2::integration::TemporalEvidence::Result guide;
  const double spacing = double(fixture::sampleRate) / (fixture::rows * fixture::correlation);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    Engine::SpatialInput spatial; spatial.beams = fixture::beams;
    for (uint32_t channel = 0; channel < fixture::channels; ++channel) {
      auto map = std::make_shared<Map<Complex>>(fixture::rows, fixture::columns);
      map->delay.resize(fixture::columns); map->doppler.resize(fixture::rows);
      for (uint32_t column = 0; column < fixture::columns; ++column) map->delay[column] = int(column);
      for (uint32_t row = 0; row < fixture::rows; ++row) {
        map->doppler[row] = (double(row) - fixture::rows / 2) * spacing;
        for (uint32_t column = 0; column < fixture::columns; ++column) {
          // Deterministic colored complex data exercise every spatial lane,
          // without a coherent tone that could suppress difficult paths.
          uint64_t hash = (sequence * 5 + channel) * 307111 + uint64_t(row) * fixture::columns + column;
          hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ULL;
          hash = (hash ^ (hash >> 27)) * 0x94d049bb133111ebULL;
          hash ^= hash >> 31;
          map->data[row][column] = {double(int32_t(hash)) / 2147483648.,
            double(int32_t(hash >> 32)) / 2147483648.};
        }
      }
      spatial.channels.push_back(map.get()); spatial.owners.push_back(std::move(map));
    }
    for (uint32_t beam = 0; beam < fixture::beams; ++beam)
      for (uint32_t channel = 0; channel < fixture::channels; ++channel)
        spatial.weights.push_back(std::polar(1 / std::sqrt(double(fixture::channels)),
          .17 * (beam + 1) * channel + .03 * sequence));
    const uint64_t first = (sequence - 1) * fixture::hopSamples;
    auto banks = engine.process(*spatial.channels.front(), 7, sequence, first, fixture::sampleRate,
      &selectedBeams, first + fixture::hopSamples, nullptr, nullptr, &spatial, &guide, nullptr, true);
    newest = std::move(banks[2]);
  }
  std::vector<Engine::AdaptiveResult> requests;
  for (const auto& cut : fixture::cuts) {
    Engine::AdaptiveResult request;
    request.hypothesis = {8, cut.beam, 0, {cut.delay, cut.doppler}};
    request.cell = uint64_t(cut.row) * fixture::columns + cut.column;
    request.lineage = newest.window; request.lineage.delayMotion = cut.delay;
    request.lineage.dopplerMotion = cut.doppler; request.sourceIntervalsAvailable = true;
    request.canonicalNoncoherentPower = 1.25; requests.push_back(request);
  }
  check(workerCount >= 2 && workerCount <= 8, "Mixed diagnostic permits two through eight workers");
  const bool lowerResource = !Engine::adaptiveHighCapacity(workerCount);
  const uint32_t hwCores = std::thread::hardware_concurrency();
  const bool hostedCiVm = std::getenv("CI") != nullptr || (hwCores > 0 && hwCores < workerCount);
  const uint32_t benchmarkDeadlineMs = hostedCiVm ?
    std::max<uint32_t>(Engine::adaptiveDeadlineForCapacity(workerCount), 500u) :
    Engine::adaptiveDeadlineForCapacity(workerCount);
  const char* tier = Engine::adaptiveCapacityTier(workerCount);
  blah2::utility::FixedExecutor workers(workerCount);
  Budget unlimited{std::chrono::steady_clock::time_point::max(), nullptr, &workers};
  auto expected = requests; Engine::AdaptiveTimings timings;
  const auto profiledStart = std::chrono::steady_clock::now();
  engine.adaptiveReadouts(expected, unlimited, &timings, workerCount);
  std::cout << "adaptive_mixed_profile workers=" << workerCount << " worker_override=" << (workerCount != 2) <<
    " runtime_tier=" << tier << " benchmark_deadline_ms=" << benchmarkDeadlineMs <<
    " production_deadline_ms=" << Engine::adaptiveDeadlineMilliseconds <<
    " wall_ms=" << std::chrono::duration<double, std::milli>(
    std::chrono::steady_clock::now() - profiledStart).count() <<
    " geometry_worker_ms=" << timings.geometryNs.load() / 1e6 <<
    " source_worker_ms=" << timings.sourceNs.load() / 1e6 <<
    " sampling_worker_ms=" << timings.samplingNs.load() / 1e6 <<
    " geometry_admitted_workers=" << timings.geometryWorkers <<
    " source_admitted_workers=" << timings.sourceWorkers <<
    " reduction_admitted_workers=" << timings.reductionWorkers <<
    " source_materialized_equivalent_bytes=" << timings.sourceEquivalentBytes <<
    " source_block_max_bytes=" << timings.streamingSourceBytes <<
    " source_row_block_min=" << timings.minimumSourceRowBlock <<
    " source_row_block_max=" << timings.maximumSourceRowBlock <<
    " source_row_blocks=" << timings.sourceRowBlocks <<
    " source_accumulator_bytes=" << timings.streamingAccumulatorBytes <<
    " source_spans=" << timings.sourceSpans <<
    " source_span_bytes=" << timings.sourceSpanBytes <<
    " source_span_tile_splits=" << timings.sourceSpanTileSplits <<
    " source_span_max_columns=" << timings.maximumSourceSpan <<
    " source_groups=" << timings.sourceGroups <<
    " source_schedule=largest-work-first" <<
    " source_first_work=" << timings.sourceSchedule.front().work <<
    " source_last_work=" << (timings.sourceGroups ? timings.sourceSchedule[timings.sourceGroups - 1].work : 0) <<
    " requested_source_columns=" << timings.requestedSourceColumns <<
    " unique_source_columns=" << timings.uniqueSourceColumns <<
    " source_intervals=" << timings.sourceIntervals <<
    " source_width_min=" << timings.minimumSourceWidth <<
    " source_width_max=" << timings.maximumSourceWidth << '\n';
  checkAdaptiveSourceSchedule(timings);
  check(timings.requestedSourceColumns == 3624 && timings.uniqueSourceColumns == 3294 &&
    timings.sourceGroups == 56 && timings.sourceEquivalentBytes == 31675104,
    "Mixed fixture sparse source union accounting changed");
  check(timings.streamingSourceBytes <= (256u << 10) &&
    timings.streamingAccumulatorBytes <= (128u << 10) && timings.sourceSpanBytes <= (6u << 10),
    "Mixed fixture streamed scratch exceeds its bounded contract");
  check(timings.minimumSourceRowBlock == 16 && timings.maximumSourceRowBlock == 16 &&
    timings.sourceRowBlocks == timings.sourceGroups * ((fixture::rows + 15) / 16),
    "Mixed fixture did not retain full rows under the larger bounded streaming block");
  check(timings.sourceSpans > timings.sourceGroups && timings.sourceSpanTileSplits > 0 &&
    timings.maximumSourceSpan <= 64, "Mixed fixture failed to exercise sparse source span/tile boundaries");
  const auto sameReadout = [&](const Engine::AdaptiveResult& actual, const Engine::AdaptiveResult& reference) {
    check(actual.valid == reference.valid && std::string_view(actual.status) == reference.status &&
      actual.evaluatedTrials == reference.evaluatedTrials && actual.validTrials == reference.validTrials &&
      actual.projectionWorkBound == reference.projectionWorkBound && actual.selectedDepth == reference.selectedDepth &&
      actual.selectedTrial == reference.selectedTrial && actual.score == reference.score &&
      sameTrajectory(actual.selected, reference.selected),
      "Mixed executor width or deadline changed selection, samples, lineage or metadata");
    for (uint32_t index = 0; index < Engine::adaptiveTrials; ++index) {
      const auto& a = actual.trials[index]; const auto& b = reference.trials[index];
      check(a.valid == b.valid && std::string_view(a.status) == b.status && a.power == b.power &&
        a.coherence == b.coherence && a.matchedNoncoherentPower == b.matchedNoncoherentPower,
        "Mixed executor width or deadline changed a canonical physical trial");
    }
  };
  // The profiled complete batch above is the sole warmup. Do not precondition
  // a live-cost measurement with seconds of test-only scalar oracle traffic.
  // Cleanup, kernel generation and all production work remain inside timing.
  std::vector<double> elapsedReadouts;
  for (uint32_t repeat = 0; repeat < 5; ++repeat) {
    auto results = requests;
    const auto started = std::chrono::steady_clock::now();
    Budget budget{started + std::chrono::milliseconds(benchmarkDeadlineMs), nullptr, &workers};
    engine.adaptiveReadouts(results, budget, nullptr, workerCount);
    const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    elapsedReadouts.push_back(elapsed);
    uint32_t evaluated = 0, valid = 0, complete = 0;
    for (const auto& result : results) {
      evaluated += result.evaluatedTrials; valid += result.validTrials; complete += result.valid;
    }
    std::cout << "adaptive_mixed_top32 rows=601 columns=511 channels=5 beams=12 groups=32 workers=" << workerCount <<
      " worker_override=" << (workerCount != 2) << " trials=1536 milliseconds=" << elapsed <<
      " repetition=" << repeat <<
      " runtime_tier=" << tier << " deadline_ms=" << benchmarkDeadlineMs <<
      " production40_met=" << (elapsed <= Engine::adaptiveDeadlineMilliseconds && complete == 32) <<
      " complete_cuts=" << complete << " evaluated_trials=" << evaluated << " valid_trials=" << valid <<
      " first_status=" << results.front().status << '\n';
    check(complete == 32 && evaluated == 1536 && elapsed <= benchmarkDeadlineMs,
      "Mixed adaptive readout did not complete its full family inside its declared runtime tier");
    for (size_t cut = 0; cut < results.size(); ++cut) sameReadout(results[cut], expected[cut]);
  }
  std::sort(elapsedReadouts.begin(), elapsedReadouts.end());
  std::cout << "adaptive_mixed_top32_summary workers=" << workerCount <<
    " worker_override=" << (workerCount != 2) << " repetitions=5 min_ms=" << elapsedReadouts.front() <<
    " median_ms=" << elapsedReadouts[2] << " max_ms=" << elapsedReadouts.back() <<
    " runtime_tier=" << tier << " median_limit_ms=" << (lowerResource ? 70 : benchmarkDeadlineMs) <<
    " optimization_target_ms=20 optimization_target_met=" << (elapsedReadouts[2] <= 20) <<
    " production40_met=" << (elapsedReadouts.back() <= Engine::adaptiveDeadlineMilliseconds) << '\n';
  if (lowerResource && !hostedCiVm) check(elapsedReadouts[2] <= 70,
    "Mixed lower-resource median exceeded its 70-ms cost regression limit");
  // Correctness remains mandatory, but follows the measured repetitions.
  // Repeated process-level acceptance still includes this sustained CPU load.
  for (size_t cut = 0; cut < expected.size(); ++cut) {
    check(expected[cut].valid && expected[cut].evaluatedTrials == 48,
      "Mixed adaptive fixture did not complete its declared family");
    for (uint32_t index = 0; index < Engine::adaptiveTrials; ++index) {
      auto hypothesis = requests[cut].hypothesis; hypothesis.depth = 2u << (index / 16);
      const auto scalar = engine.trajectoryReadout(hypothesis, requests[cut].cell,
        Engine::adaptiveTrajectory(index % 16));
      const auto& trial = expected[cut].trials[index];
      check(trial.valid == scalar.valid && trial.power == std::norm(scalar.amplitude) &&
        trial.coherence == scalar.coherence && trial.matchedNoncoherentPower == scalar.matchedNoncoherentPower,
        "Mixed batched readout differs from canonical scalar physical trial");
      if (expected[cut].selectedDepth && expected[cut].selectedTrial == index)
        check(sameTrajectory(expected[cut].selected, scalar),
          "Mixed selected readout differs from scalar complex samples, metadata or zero tails");
    }
  }
  for (const uint32_t width : {2u, 3u, 5u}) if (width != workerCount) {
    blah2::utility::FixedExecutor parityWorkers(width);
    Budget parityBudget{std::chrono::steady_clock::time_point::max(), nullptr, &parityWorkers};
    auto actual = requests;
    engine.adaptiveReadouts(actual, parityBudget, nullptr, width);
    for (size_t cut = 0; cut < actual.size(); ++cut) sameReadout(actual[cut], expected[cut]);
  }
}
void cachedPhaseParity(bool fractional=false,int direction=1) {
  using Engine=blah2::integration::CoherentPathEvidence;using Complex=std::complex<double>;
  Engine::Config config;config.delayMotionBins=1;config.dopplerMotionBins=1;
  config.delayDriftPerHz=-.02;config.minimumCoherence=.3;config.refineDopplerPhase=true;
  config.interpolateDelay=fractional;config.heterodyneCenterHz=3;
  config.phaseDirection=direction;
  const unsigned columns=fractional?41:17;
  Engine engine(config);Map<Complex> map(9,columns);map.delay.resize(columns);map.doppler.resize(9);
  for(unsigned c=0;c<columns;++c)map.delay[c]=c;
  for(unsigned r=0;r<9;++r)map.doppler[r]=(int(r)-4)*10.;
  std::mt19937 random(313);std::normal_distribution<double> normal;
  std::vector<std::vector<Complex>> history;std::array<Engine::Bank,3> banks;
  for(unsigned n=0;n<8;++n){
    history.emplace_back();for(auto& row:map.data)for(auto& z:row){z={normal(random),normal(random)};history.back().push_back(z);}
    banks=engine.process(map,1,n+1,100+n*8,80);
  }
  const double tau=2*std::acos(-1.);
  for(unsigned b=0;b<3;++b)for(unsigned r=0;r<9;++r)for(unsigned c=0;c<columns;++c){
    const auto depth=2u<<b;double best=-1;Complex expected{};
    for(int dr=-1;dr<=1;++dr)for(int dc=-1;dc<=1;++dc)for(unsigned trial=0;trial<2*depth;++trial){
      const int index=trial==0?0:trial<=depth?int(trial)-int(depth)-1:int(trial)-int(depth);
      const double offsetHz=double(index)/(2*depth*.1);
      Complex sum{};double power=0,cycles=0;bool usable=true;
      for(unsigned age=0;age<depth;++age){
        const int rr=int(r)-dr*int(age);if(rr<0||rr>=9){usable=false;break;}
        const int cc=track_before_detect::delayPathColumn(c,dc,age,config.delayDriftPerHz,map.doppler[r],map.doppler[rr]);
        if(cc<0||cc>=int(columns)){usable=false;break;}
        if(age)cycles+=.05*(map.doppler[rr+dr]+map.doppler[rr]);
        Complex z=history[7-age][rr*columns+cc];
        if(fractional){
          const double physical=-config.delayDriftPerHz*.5*(map.doppler[r]+map.doppler[rr])*age;
          const double shift=physical-dc*int(age),coordinate=c+shift;
          if(physical!=std::round(physical)){
            if(std::floor(coordinate)-7<0||std::floor(coordinate)+8>=columns){usable=false;break;}
            z=blah2::integration::RangeMigrationReplay::sampleProfile(history[7-age],columns,rr,coordinate,3,80);
          }else z=history[7-age][rr*columns+int(coordinate)];
          z*=std::polar(1.,-tau*3*shift/80);
        }else z*=std::polar(1.,-tau*3*(cc-int(c))/80);
        power+=std::norm(z);
        sum+=z*std::polar(1.,direction*tau*(cycles+offsetHz*.1*age));
      }
      const double score=std::norm(sum)/depth;
      if(usable&&score/(power)>config.minimumCoherence&&score>best){best=score;expected=sum/std::sqrt(double(depth));}
    }
    const auto cell=r*columns+c;check(bool(banks[b].valid[cell])==(best>=0),"Cached path validity differs from scalar oracle");
    if(best>=0)check(std::abs(banks[b].map->data[r][c]-expected)<1e-11,"Cached fractional phase differs from independent scalar oracle");
  }
}
void integerRangePhaseCanonicalIq() {
  using Engine = blah2::integration::CoherentPathEvidence;
  using Complex = std::complex<double>;
  constexpr uint32_t rate = 1088, samples = 1088, rows = 17, columns = 25;
  constexpr double tau = 6.283185307179586476925286766559;
  for (const int center : {-136, 136}) for (const int motion : {-1, 1})
    for (const bool refine : {false, true}) for (const uint32_t ratio : {1u, 2u}) {
      Engine::Config config; config.delayMotionBins = 1; config.dopplerMotionBins = 0;
      config.interpolateDelay = false; config.refineDopplerPhase = refine;
      config.heterodyneCenterHz = center; config.minimumCoherence = .99;
      config.delaySampleRateHz = rate;
      auto zeroConfig = config; zeroConfig.heterodyneCenterHz = 0;
      Engine engine(config), zeroEngine(zeroConfig);
      Ambiguity caf(0, columns - 1, center - 8, center + 8, rate, samples, true);
      Ambiguity zeroCaf(0, columns - 1, -8, 8, rate, samples, true);
      check(caf.get_n_corr() == 64 && caf.get_n_doppler_bins() == rows,
        "Integer IQ regression geometry differs");
      std::array<Engine::Bank, 3> banks, zeroBanks;
      Complex newest{};
      for (uint32_t cpi = 0; cpi < 8; ++cpi) {
        const int delay = (motion > 0 ? 4 : 20) + motion * int(cpi);
        std::deque<Complex> reference(samples);
        IqData target(samples), zeroTarget(samples);
        for (uint32_t n = 0; n < samples; ++n) {
          // One pulse per correlation block: every shifted pulse stays inside
          // its block, so both signed motion paths have exact constant gain.
          reference[n] = n % 64 == 16 ? Complex{1, 0} : Complex{};
          const bool echo = n % 64 == uint32_t(16 + delay);
          zeroTarget.push_back(echo ? Complex{1, 0} : Complex{});
          target.push_back(echo ? std::polar(1., tau * center * (double(cpi) + double(n) / rate)) : Complex{});
        }
        auto* map = caf.process(reference, &target);
        auto* zero = zeroCaf.process(reference, &zeroTarget);
        newest = map->data[rows / 2][delay];
        const uint64_t first = 9007199254741000ULL + uint64_t(cpi) * samples * ratio;
        banks = engine.process(*map, 7, cpi + 1, first, rate * ratio, nullptr, first + samples * ratio);
        zeroBanks = zeroEngine.process(*zero, 7, cpi + 1, first, rate * ratio, nullptr, first + samples * ratio);
      }
      const uint32_t delay = (motion > 0 ? 4 : 20) + motion * 7;
      const uint64_t cell = uint64_t(rows / 2) * columns + delay;
      const auto newestRangePhase = std::polar(1., tau * center * delay / rate);
      for (uint32_t index = 0; index < 3; ++index) {
        const uint32_t depth = 2u << index;
        const auto& bank = banks[index]; const auto& zero = zeroBanks[index];
        check(bank.valid[cell] && zero.valid[cell] && bank.coherence[cell] > 1 - 1e-12,
          "Integer heterodyne motion lost canonical IQ coherence");
        check(bank.sampleRateHz == rate * ratio && bank.motion[cell].delay == motion && bank.motion[cell].doppler == 0 &&
          bank.whiteRangeNoiseGain[cell] == 1., "Integer path changed motion or interpolation lineage");
        check(std::abs(bank.map->data[rows / 2][delay] - std::sqrt(double(depth)) * newest) < 1e-9 &&
          std::abs(bank.map->data[rows / 2][delay] / newestRangePhase - zero.map->data[rows / 2][delay]) < 1e-9,
          "Integer heterodyne path changed coherent gain or newest-coordinate phase");
        check(bank.dopplerOffsetHz[cell] == 0 && bank.dopplerOffsetHz[cell] == zero.dopplerOffsetHz[cell],
          "Phase refinement absorbed an uncorrected integer range ramp as residual Doppler");
        check(bank.lineageAt(cell).firstSamples[depth - 1] ==
          9007199254741000ULL + uint64_t(8 - depth) * samples * ratio,
          "Integer range motion lost exact large sample coordinates");
      }
    }
}
void phaseGridAndPowerControls() {
  using Engine=blah2::integration::CoherentPathEvidence;
  Engine::Config config;config.delayMotionBins=0;config.dopplerMotionBins=0;config.refineDopplerPhase=true;
  Map<std::complex<double>> map(1,1);map.delay={0};map.doppler={0};
  const double tau=2*std::acos(-1.);
  // Sweep all coarse bins AND half-between-bin worst cases. The grid is tied
  // to capture hop, including overlapping CPIs, not the fast-CAF bin spacing.
  std::array<double,3> minimumCoherence{1.,1.,1.};
  for(unsigned depth:{2u,4u,8u})for(unsigned index=0;index<4*depth;++index){
    config.maximumCpis=depth;Engine engine(config);std::array<Engine::Bank,3> result;
    const double hz=(double(index)-2*depth)/(4*depth*.1);
    for(unsigned n=0;n<depth;++n){map.data[0][0]=std::polar(1.,tau*hz*.1*n);result=engine.process(map,1,n+1,100+n*8,80,nullptr,120+n*8);}
    const auto& bank=result[depth==2?0:depth==4?1:2];
    minimumCoherence[depth==2?0:depth==4?1:2]=std::min(minimumCoherence[depth==2?0:depth==4?1:2],bank.coherence[0]);
    check(bank.phaseTrials==2*depth&&bank.valid[0]&&bank.coherence[0]>.81,
      "Twofold slow-time grid loses a half-bin echo or duplicates Nyquist");
    check(std::norm(bank.map->data[0][0])>double(depth)*.81,"Slow-time phase grid lost its worst-case gain bound");
    check(bank.lineageAt(0).endSamples[0]==120+(depth-1)*8,"Overlapping CPI ranges were lost by phase refinement");
  }
  // Noncoherent mean power retains signal/noise units; its benefit is lower
  // noise variance, not an invented N-fold reduction in mean noise power.
  blah2::integration::TemporalEvidence power({8,0,0});
  std::mt19937 random(575);std::normal_distribution<double> normal(0,1/std::sqrt(2.));
  std::array<double,4> sum{},squares{};constexpr unsigned trials=2048;
  for(unsigned trial=0;trial<trials;++trial){
    power.reset();blah2::integration::TemporalEvidence::Result result;
    for(unsigned n=0;n<8;++n){const std::complex<double> noise{normal(random),normal(random)};map.data[0][0]=std::norm(noise);result=power.process(map,1,n+1,nullptr,nullptr,blah2::integration::TemporalEvidence::Input::realPower);}
    const std::array<double,4> values{map.data[0][0].real(),result.banks[1].detectorPower[0],result.banks[2].detectorPower[0],result.banks[3].detectorPower[0]};
    for(unsigned b=0;b<4;++b){sum[b]+=values[b];squares[b]+=values[b]*values[b];}
  }
  for(unsigned b=0;b<4;++b){const double mean=sum[b]/trials,variance=squares[b]/trials-mean*mean;
    check(std::abs(mean-1)<.1&&std::abs(variance*double(1u<<b)-1)<.2,"Canonical noncoherent noise mean/variance changed");
    std::cout<<"noncoherent_noise depth="<<(1u<<b)<<" mean="<<mean<<" variance="<<variance<<'\n';}
  for(unsigned b=0;b<3;++b)std::cout<<"phase_grid depth="<<(2u<<b)<<" minimum_coherence="<<minimumCoherence[b]<<'\n';
}
void fractionalComplexRange() {
  using Engine=blah2::integration::CoherentPathEvidence;
  using Migration=blah2::integration::RangeMigrationReplay;
  const double tau=2*std::acos(-1.);
  for(double center:{0.,137.}) {
    Engine::Config config;config.delayMotionBins=0;config.dopplerMotionBins=0;
    config.delayDriftPerHz=-.01;config.interpolateDelay=true;config.heterodyneCenterHz=center;
    Engine engine(config);Map<std::complex<double>> map(1,64);map.delay.resize(64);map.doppler={20};
    for(unsigned c=0;c<64;++c)map.delay[c]=c;
    std::array<Engine::Bank,3> result;
    for(unsigned n=0;n<8;++n) {
      for(unsigned c=0;c<64;++c)map.data[0][c]=std::polar(1.,tau*(.125*(c+.2*n)+center*c/1000+20*.1*n));
      result=engine.process(map,1,n+1,100+n*100,1000,nullptr,200+n*100);
    }
    for(unsigned b=0;b<3;++b) {
      const auto depth=2u<<b;const auto& bank=result[b];double gain=1.;
      for(unsigned age=1;age<depth;++age)gain+=Migration::prepareProfile(.2*age,center,1000).whiteNoiseGain();
      check(bank.valid[32]&&bank.coherence[32]>.9999,"Fractional range path loses continuous echo phase");
      check(std::abs(bank.map->data[0][32]-std::sqrt(double(depth))*map.data[0][32])<.005,
        "Fractional range interpolation omits/doubles newest-coordinate center correction");
      check(std::abs(bank.whiteRangeNoiseGain[32]-gain/depth)<1e-12,
        "Fractional range path lost interpolation noise-gain lineage");
      check(!bank.valid[0]&&!bank.valid[63]&&bank.lineageAt(32).firstSamples[depth-1]==100+(8-depth)*100,
        "Fractional range path pads missing support or loses raw ranges");
    }
    config.beamCount=2;
    rejects([&]{Engine refused(config);std::vector<uint32_t> beams(64,1);
      refused.process(map,1,1,100,1000,&beams,200);},"Fractional range mixes selected-beam identities");
  }
}

void fractionalRangeSupport() {
  using Engine=blah2::integration::CoherentPathEvidence;
  // Boundary admission is determined by the actual 16 source taps. Exercise
  // both walk directions, all depths, an enabled source domain, and exact
  // zero/integer walks, which must continue to need only their single cell.
  for(const double hz:{-20.,0.,20.,100.})for(const int minimum:{0,5}) {
    Engine::Config config;config.delayMotionBins=0;config.dopplerMotionBins=0;
    config.delayDriftPerHz=-.01;config.interpolateDelay=true;
    config.minimumCoherence=0;config.sourceDomain={minimum!=0,minimum,0};
    Engine engine(config);Map<std::complex<double>> map(1,64);
    map.delay.resize(64);map.doppler={hz};
    for(unsigned c=0;c<64;++c){map.delay[c]=c;map.data[0][c]=1.;}
    std::array<Engine::Bank,3> banks;
    for(unsigned n=0;n<8;++n)banks=engine.process(map,1,n+1,100+n*100,1000);
    for(unsigned b=0;b<3;++b)for(unsigned c=0;c<64;++c) {
      const unsigned depth=2u<<b;bool supported=true;
      for(unsigned age=0;age<depth;++age) {
        const double coordinate=c+.01*hz*age;
        const int first=coordinate==std::round(coordinate)?int(coordinate):int(std::floor(coordinate))-7;
        const int last=coordinate==std::round(coordinate)?int(coordinate):int(std::floor(coordinate))+8;
        supported&=coordinate>=minimum&&first>=0&&last<64;
      }
      check(bool(banks[b].valid[c])==supported,"Fractional range dropped a supported tap boundary or padded an absent tap");
      if(supported)check(std::abs(banks[b].map->data[0][c]-std::sqrt(double(depth)))<1e-11,
        "Boundary admission changed the fixed coherent projection");
    }
  }
}

void sourceDomainPaths() {
  using NC = blah2::integration::TemporalEvidence;
  using Coherent = blah2::integration::CoherentPathEvidence;
  NC::Config nc; nc.delayMotionBins=1; nc.dopplerMotionBins=1;
  auto maskedNc=nc; maskedNc.sourceDomain={true,5,15};
  Coherent::Config coherent; coherent.delayMotionBins=1; coherent.dopplerMotionBins=1;
  coherent.minimumCoherence=0; coherent.refineDopplerPhase=true; coherent.cpiHopSeconds=.1;
  auto maskedCoherent=coherent; maskedCoherent.sourceDomain=maskedNc.sourceDomain;
  NC baseline(nc), bounded(maskedNc); Coherent original(coherent), boundedCoherent(maskedCoherent);
  Map<std::complex<double>> map(65,32);
  map.delay.clear(); map.doppler.clear();
  for(int c=0;c<32;++c)map.delay.push_back(c);
  for(int r=0;r<65;++r)map.doppler.push_back((r-32)*10.);
  for(auto& row:map.data)std::fill(row.begin(),row.end(),std::complex<double>{});
  map.data[32][12]=100; // Stationary clutter at excluded zero Doppler.
  map.data[36][0]=100;  // Excluded direct-path delay, searchable Doppler.
  map.data[40][24]=3;   // Independent in-domain stationary echo at80Hz.
  for(uint64_t sequence=1;sequence<=8;++sequence) {
    auto raw=baseline.process(map,1,sequence), safe=bounded.process(map,1,sequence);
    auto c=original.process(map,1,sequence,(sequence-1)*100,1000);
    auto s=boundedCoherent.process(map,1,sequence,(sequence-1)*100,1000);
    if(sequence!=4&&sequence!=8)continue;
    const size_t b=sequence==4?1:2, cell=34*32+12; // newest20Hz
    const auto path=baseline.auditPath(cell,uint32_t(sequence),1,0,false);
    check(path.valid&&path.mean==10000./sequence,
      "Zero-Doppler control no longer traverses20,10,0,-10Hz");
    check(!bounded.auditPath(cell,uint32_t(sequence),1,0,false).valid,
      "Historical excluded Doppler entered bounded NC path");
    check(raw.banks[b+1].detectorPower[cell]>=10000./sequence&&
      c[b].valid[cell]&&std::norm(c[b].map->data[34][12])>=10000./sequence-1e-9,
      "Default control unexpectedly changed canonical source-path eligibility");
    check(safe.banks[b+1].detectorPower[cell]==0&&!s[b].valid[cell],
      "Source-domain ablation pulled excluded clutter into a searchable output");
    const size_t echo=40*32+24;
    check(safe.banks[b+1].detectorPower[echo]==9&&s[b].valid[echo]&&
      std::abs(std::norm(s[b].map->data[40][24])-9*sequence)<1e-10,
      "Source-domain ablation removed valid stationary echo integration");
    if(sequence==8)check(raw.banks[3].detectorPower[36*32+7]>1000&&
      safe.banks[3].detectorPower[36*32+7]==0,
      "Historical excluded delay entered bounded NC path");
  }
  // The source domain constrains migrated centres.  Its interpolation halo
  // may use stored post-clutter CAF samples outside the CUT region, exactly
  // as the canonical noncoherent path does; it may never cross raw storage.
  maskedCoherent.interpolateDelay=true; maskedCoherent.delayDriftPerHz=-.01;
  maskedCoherent.delayMotionBins=maskedCoherent.dopplerMotionBins=0;
  auto unmaskedCoherent=maskedCoherent; unmaskedCoherent.sourceDomain.enabled=false;
  Coherent fractional(maskedCoherent), unmaskedFractional(unmaskedCoherent);
  std::fill(map.data[40].begin(),map.data[40].end(),std::complex<double>{1,0});
  for(uint64_t sequence=1;sequence<=2;++sequence) {
    auto result=fractional.process(map,1,sequence,(sequence-1)*100,1000);
    auto control=unmaskedFractional.process(map,1,sequence,(sequence-1)*100,1000);
    if(sequence==2)check(control[0].valid[40*32+8]&&result[0].valid[40*32+8]&&result[0].valid[40*32+16]&&
      !result[0].valid[40*32+4],
      "Fractional source support did not separate CUT-centre admission from the stored raw halo");
  }
  auto invalid=map; invalid.delay={0,31}; NC refused(maskedNc);
  rejects([&]{refused.process(invalid,1,1);},"Source-domain ablation accepted implicit delay axes");
}

void selectedProjectionOnlyParity() {
  using Experiment = blah2::integration::DirectPathCoherentExperiment;
  Experiment::Config selected;
  selected.channelIds = {7, 11}; selected.anchorChannelId = 7;
  selected.selectedBeamProjection = true; selected.declaredSpatialTrials = 2;
  selected.fallbackBeamCount = 2; selected.fallbackBeamTolerance = 0;
  selected.temporal.maximumCpis = 2; selected.temporal.beamCount = 2;
  selected.temporal.delayMotionBins = selected.temporal.dopplerMotionBins = 0;
  selected.temporal.minimumCoherence = .1; selected.temporal.cpiHopSeconds = .5;
  selected.temporal.sourceDomain = {true, 0, 0};
  Experiment::ComplexMap first(3, 4), second(3, 4), winner(3, 4), power(3, 4);
  for (auto* map : {&first, &second, &winner, &power}) {
    map->delay = {0, 1, 2, 3}; map->doppler = {-1, 0, 1};
  }
  std::vector<uint32_t> beams(12);
  for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 4; ++column) {
    const auto index = row * 4 + column;
    first.data[row][column] = {double(index + 1), .25 * index};
    second.data[row][column] = {-double(index + 2), -.5 * index};
    beams[index] = index % 2 + 1;
    winner.data[row][column] = beams[index] == 1 ? first.data[row][column] : second.data[row][column];
    power.data[row][column] = {std::norm(winner.data[row][column]), 0};
  }
  Experiment ordinary(selected, true), projectionOnly(selected, true);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    const Experiment::Frame frame{9, sequence, (sequence - 1) * 100, sequence * 100,
      509000000, 3, 200, true, true};
    const Experiment::Pilot pilot{frame, 7, {1, 0}, 1};
    auto ordinaryPower = power, selectedPower = power;
    const auto normal = ordinary.process({&first, &second}, {7, 11}, frame, pilot,
      ordinaryPower, &beams, nullptr, nullptr, &winner);
    const auto reduced = projectionOnly.process({}, {7, 11}, frame, pilot,
      selectedPower, &beams, nullptr, nullptr, &winner);
    check(normal.producer().perRateTrials == reduced.producer().perRateTrials &&
      normal.producer().combinedTrials == reduced.producer().combinedTrials &&
      normal.sourceCount == reduced.sourceCount, "Selected projection-only changed trial or source lineage");
    for (size_t bank = 0; bank < normal.banks.size(); ++bank) for (uint64_t cell = 0; cell < beams.size(); ++cell) {
      const auto a = normal.coherentAt(bank, cell), b = reduced.coherentAt(bank, cell);
      check(a.valid == b.valid && a.power == b.power && a.amplitude == b.amplitude &&
        a.lineage.supportSequences() == b.lineage.supportSequences(),
        "Selected projection-only changed coherent 2/4/8 evidence");
      const auto na = normal.noncoherentAt(bank, cell), nb = reduced.noncoherentAt(bank, cell);
      check(na.valid == nb.valid && na.power == nb.power &&
        na.lineage.supportSequences() == nb.lineage.supportSequences(),
        "Selected projection-only changed matched noncoherent evidence");
    }
  }
  auto nonselected = selected; nonselected.selectedBeamProjection = false;
  nonselected.spatialCoefficients = {{1, 0}, {0, 0}};
  nonselected.temporal.beamCount = 0;
  nonselected.fallbackBeamCount = 0; nonselected.fallbackBeamTolerance = UINT32_MAX;
  Experiment refusesEmpty(nonselected, true); auto fallback = power;
  const Experiment::Frame frame{9, 1, 0, 100, 509000000, 3, 200, true, true};
  const Experiment::Pilot pilot{frame, 7, {1, 0}, 1};
  check(refusesEmpty.process({}, {7, 11}, frame, pilot, fallback, nullptr).reason == "channel_identity",
    "Ordinary spatial replay accepted projection-only empty channel maps");
}
}

int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string(argv[1]) == "--adaptive-observation-performance") {
      adaptiveMixedReadoutPerformance(); return 0;
    }
    // Explicit test-only scaling diagnostic; CTest's acceptance path above
    // remains fixed at two workers and explicitly labels its cost-only tier.
    if (argc == 3 && std::string(argv[1]) == "--adaptive-observation-performance-workers") {
      const std::string count = argv[2];
      check(count.size() == 1 && count[0] >= '2' && count[0] <= '8',
        "Mixed worker diagnostic requires an integer from 2 through 8");
      adaptiveMixedReadoutPerformance(uint32_t(count[0] - '0')); return 0;
    }
    adaptiveReadoutContracts();
    adaptiveSourceSpanContracts();
    recordedCpiMemoryAdmissionContracts();
    retainedAdmissionContracts();
    canonicalRetainedReader(); selectedProjectionOnlyCanonicalReader();
    const auto value=config(); auto first=rr::test::fixture(value,1,{1,101,1001}); auto second=rr::test::fixture(value,1,{2,102,1002}); auto third=rr::test::fixture(value,1,{3,103,1003}); populatePilot(first); populatePilot(second); populatePilot(third);
    {
      auto& power=first.blocks.at(uint32_t(rr::BlockKind::currentPower)-1).bytes;
      blah2::resident::wire::Writer{{power.data(),power.size()}}.f64(0,9.25);
    }
    const auto firstBytes=rr::encode(first,value), secondBytes=rr::encode(second,value), thirdBytes=rr::encode(third,value); const auto firstSidecar=sidecar(first,value,100);
    const auto encoded=cr::encodeSidecar(firstSidecar,firstBytes.data(),firstBytes.size());
    check(cr::decodeSidecar(encoded.data(),encoded.size(),firstBytes.data(),firstBytes.size()).firstSample==100, "sidecar round trip differs");
    const auto pinned = cr::decodeValidatedSnapshot(firstBytes.data(), firstBytes.size(), encoded.data(), encoded.size());
    check(pinned.sidecar.firstSample == 100 && pinned.snapshot.blocks.at(uint32_t(rr::BlockKind::rawIq)-1).bytes ==
      first.blocks.at(uint32_t(rr::BlockKind::rawIq)-1).bytes, "Pinned-byte decoder changed authenticated raw IQ");
    rejects([&] { cr::decodeValidatedSnapshot(secondBytes.data(), secondBytes.size(), encoded.data(), encoded.size()); },
      "Pinned-byte decoder accepted a different snapshot");
    rejects([&] { cr::decodeValidatedSnapshot(nullptr, firstBytes.size(), encoded.data(), encoded.size()); },
      "Pinned-byte decoder accepted missing snapshot bytes");
    const auto zeroSource=sidecar(first,value,0,0);
    const auto zeroEncoded=cr::encodeSidecar(zeroSource,firstBytes.data(),firstBytes.size());
    const auto zeroDecoded=cr::decodeSidecar(zeroEncoded.data(),zeroEncoded.size(),firstBytes.data(),firstBytes.size());
    check(zeroDecoded.captureEpoch==0&&zeroDecoded.firstSample==0&&
      zeroDecoded.identity.epoch==first.identity.epoch,
      "Source epoch zero was rejected or confused with resident session identity");
    auto missingSession=zeroSource;missingSession.identity.epoch=0;
    rejects([&]{cr::encodeSidecar(missingSession,firstBytes.data(),firstBytes.size());},
      "Missing resident session was accepted alongside valid source epoch zero");
    auto tampered=encoded; tampered[120]^=1; rejects([&]{cr::decodeSidecar(tampered.data(),tampered.size(),firstBytes.data(),firstBytes.size());}, "tampered sidecar accepted");
    rejects([&]{cr::decodeSidecar(encoded.data(),encoded.size(),secondBytes.data(),secondBytes.size());}, "sidecar snapshot swap accepted");
    std::string tempPattern=(fs::temp_directory_path()/"direct-path-coherent-replay-contract-XXXXXX").string();
    char* createdDirectory=::mkdtemp(tempPattern.data()); check(createdDirectory!=nullptr,"Cannot create isolated replay contract directory");
    const fs::path directory(createdDirectory);
    struct TempDirCleanup{fs::path dir;~TempDirCleanup(){std::error_code ignored;fs::remove_all(dir,ignored);}} directoryCleanup{directory};
    fractionalMaps(directory);
    hybridReplay(directory);
    composedMigration(directory);
    overlappingFractionalReader(directory);fractionalPhase();continuousTrajectoryOracle();continuousTrajectoryGainAndAudit();cachedPhaseParity();cachedPhaseParity(true);cachedPhaseParity(true,-1);integerRangePhaseCanonicalIq();phaseGridAndPowerControls();fractionalComplexRange();fractionalRangeSupport();sourceDomainPaths();selectedProjectionOnlyParity();
    const auto one=directory/"one.vwrps", two=directory/"two.vwrps", three=directory/"three.vwrps"; write(one,firstBytes); write(two,secondBytes); write(three,thirdBytes);
    rejects([&]{cr::readSidecar(one);}, "missing sidecar accepted");
    cr::writeSidecarExclusive(one,firstSidecar);
    const auto validated = cr::loadValidatedSnapshot(one);
    check(validated.sidecar.identity.logicalFrame == first.identity.logicalFrame &&
      validated.sidecar.identity.rawIqHash == first.identity.rawIqHash &&
      validated.config.geometry.clutterSamples == value.geometry.clutterSamples &&
      validated.snapshot.blocks.at(uint32_t(rr::BlockKind::rawIq)-1).bytes ==
        first.blocks.at(uint32_t(rr::BlockKind::rawIq)-1).bytes,
      "Validated snapshot parser changed sealed IQ/configuration data");
    // Validly encoded but incompatible metadata must fail before experiment input.
    auto changedTune=sidecar(second,value,164,3,538000000); cr::writeSidecarExclusive(two,changedTune);
    cr::ExperimentReader reader(experimentConfig()); const auto fallback=reader.append(one); check(fallback.powerFallback != nullptr, "fallback map missing");
    check(fallback.powerFallback->data[0][0] == blah2::integration::DirectPathCoherentExperiment::Complex(9.25,0),
      "fallback did not retain accepted current-power map");
    auto matchedConfig = experimentConfig(); matchedConfig.spatialCoefficients = {{1, 0}, {0, 0}};
    matchedConfig.matchedProjectionPower = true;
    cr::ExperimentReader matchedReader(matchedConfig); const auto matched = matchedReader.append(one);
    const auto retainedMaps = cr::channelMaps(validated);
    check(matched.powerFallback->data[0][0] == blah2::integration::DirectPathCoherentExperiment::Complex(
      std::norm(retainedMaps[0].data[0][0]), 0),
      "paired coherent replay did not use matched fixed-projection power");
    rejects([&]{reader.append(two);}, "changed tuning sidecar accepted");
    fs::remove(cr::sidecarPath(two)); auto changedGain=sidecar(second,value,164); changedGain.actualGainDb[0] += 1; cr::writeSidecarExclusive(two,changedGain);
    rejects([&]{reader.append(two);}, "changed gain sidecar accepted");
    fs::remove(cr::sidecarPath(two)); auto changedEpoch=sidecar(second,value,164,4); cr::writeSidecarExclusive(two,changedEpoch);
    rejects([&]{reader.append(two);}, "changed capture epoch sidecar accepted");
    fs::remove(cr::sidecarPath(two)); cr::writeSidecarExclusive(two,sidecar(second,value,164));
    const auto paired = reader.append(two);
    check(paired.hybridAt(0,0).valid && !paired.hybridAt(0,0).coherent &&
      paired.hybridAt(0,0).power == 4.625,
      "Hybrid fallback squared the recorded current-power map");
    auto changedHop=sidecar(third,value,356); cr::writeSidecarExclusive(three,changedHop);
    rejects([&]{reader.append(three);}, "Changed hop silently rebound immutable replay drift");
    fs::remove(cr::sidecarPath(three));cr::writeSidecarExclusive(three,sidecar(third,value,228));
    check(reader.append(three).hybridAt(0,0).valid,"Rejected hop poisoned the retained valid history");
    // A reordered logical frame is also rejected, independently of filenames.
    fs::remove(cr::sidecarPath(two)); auto reordered=sidecar(second,value,164); reordered.identity.logicalFrame=1; cr::writeSidecarExclusive(two,reordered);
    rejects([&]{reader.append(two);}, "reordered sidecar accepted");
    // A complete, internally valid frame from a different build/configuration
    // cannot bridge coherent history merely because RF/capture fields match.
    fs::remove(cr::sidecarPath(two)); auto changedModule=sidecar(second,value,164);
    changedModule.identity.moduleHash[0]^=1; cr::writeSidecarExclusive(two,changedModule);
    rejects([&]{reader.append(two);}, "changed module provenance bridged coherent history");
    fs::remove_all(directory,ignored);
    std::cout << "COMPLETE direct-path coherent replay CPU contract gpu_execution=0 detector_mutation=0\n"; return 0;
  } catch (const std::exception& error) { std::cerr << "FAIL direct-path coherent replay: " << error.what() << '\n'; return 1; }
}
