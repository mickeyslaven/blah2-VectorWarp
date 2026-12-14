#pragma once

#include "process/pipeline/RawIqStages.h"
#include "process/ambiguity/Acceleration.h"
#include "process/ambiguity/GpuResidentBackend.h"
#include "process/ambiguity/GpuResultJson.private.h"
#include "data/meta/StreamProfile.h"
#include "process/detection/DetectorIntegration.h"
#include "process/fusion/CoherentBeamBank.h"
#include "process/fusion/Noncoherent.h"

#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <iostream>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace blah2::pipeline {

// Canonical DSP stages, independent of receiver, OS and ingress.
struct Stages {
  bool clutter = true, detection = true, tracking = true;
  void validate() const {
    if (tracking && !detection)
      throw std::invalid_argument("Tracking requires detection");
  }
};

struct Position {
  uint64_t epoch = 0, first = 0, end = 0, timestampMs = 0;
  bool available = false;
};

inline std::unique_ptr<Ambiguity> makeAmbiguity(int32_t delayMin,
    int32_t delayMax, int32_t dopplerMin, int32_t dopplerMax,
    uint32_t sampleRate, uint32_t samples, bool roundHamming) {
  return std::make_unique<Ambiguity>(delayMin, delayMax, dopplerMin,
    dopplerMax, sampleRate, samples, roundHamming);
}

struct ProductConfig {
  Stages stages;
  double pfa = 1e-5;
  int8_t guard = 2, train = 6;
  int32_t minimumDelay = 1;
  double minimumDoppler = 15, cpiSeconds = .5;
  uint16_t centroidDelay = 6, centroidDoppler = 6;
  uint32_t integrationCpis = 1, integrationMotion = 0;
  detection::CoherentIntegrationConfig coherentIntegration;
  uint32_t beamCount = 0, beamTolerance = UINT32_MAX, fineBeamFactor = 1;
  double delayDriftPerHz = 0, heterodyneCenterHz = 0;
  uint32_t delaySampleRateHz = 0;
  uint64_t localDftPhaseOriginTwiceSamples = 0;
  uint32_t trackerM = 3, trackerN = 6, trackerDelete = 10;
  double maximumAcceleration = 10, rangeResolution = 1, wavelength = 1,
    minimumSnr = 5;
  bool adaptiveGate = true, normalizedInnovation = true;
  DopplerRidgeConfig ridgeBirth;
  TrackerRecoveryConfig recovery;
};

// Resolved policy: adapters translate this snapshot without retuning it.
class RadarPlan {
  const ProductConfig products_;
  const std::string identity_;
  static std::string serialize(const ProductConfig& p) {
    // Ordered, locale-independent doubles identify the resolved policy.
    rapidjson::StringBuffer b; rapidjson::Writer<rapidjson::StringBuffer> w(b);
    w.StartObject(); w.Key("schema"); w.String("vectorwarp-resolved-products-v1");
    w.Key("tracker_policy"); w.String(tracker_policy::identity);
    const auto field = [&](const char* name, auto value) {
      w.Key(name);
      using T = decltype(value);
      if constexpr (std::is_same_v<T, bool>) w.Bool(value);
      else if constexpr (std::is_floating_point_v<T>) w.Double(value);
      else if constexpr (std::is_signed_v<T>) w.Int64(value);
      else w.Uint64(value);
    };
#define PLAN_FIELD(name) field(#name, p.name)
    PLAN_FIELD(stages.clutter); PLAN_FIELD(stages.detection); PLAN_FIELD(stages.tracking);
    PLAN_FIELD(pfa); PLAN_FIELD(guard); PLAN_FIELD(train); PLAN_FIELD(minimumDelay);
    PLAN_FIELD(minimumDoppler); PLAN_FIELD(cpiSeconds); PLAN_FIELD(centroidDelay);
    PLAN_FIELD(centroidDoppler); PLAN_FIELD(integrationCpis); PLAN_FIELD(integrationMotion);
    PLAN_FIELD(delayDriftPerHz); PLAN_FIELD(heterodyneCenterHz);
    PLAN_FIELD(localDftPhaseOriginTwiceSamples); PLAN_FIELD(delaySampleRateHz);
    // This is a property of the canonical CAF, not of whether the optional
    // coherent observer is enabled.  Emit it in every resolved product plan
    // so paired power/coherent execution retains one immutable frontend math
    // identity.
    w.Key("coherent_local_dft_phase_convention");
    w.String("uncentred-block-dft-relative-newest-caf-v1");
    w.Key("coherent_supported_motion_guide_policy");
    w.String(blah2::integration::CoherentPathEvidence::supportedGuidePolicy);
    if (p.coherentIntegration.enabled) {
      w.Key("temporal_statistic_policy"); w.String(detection::coherentResearchPolicyName(p.coherentIntegration.policy));
      PLAN_FIELD(coherentIntegration.enabled); PLAN_FIELD(coherentIntegration.minimumCoherence);
      PLAN_FIELD(coherentIntegration.minimumPilotCoherence); PLAN_FIELD(coherentIntegration.refineDopplerPhase);
      PLAN_FIELD(coherentIntegration.upstreamSpatialTrials);
      if(p.coherentIntegration.policy==detection::CoherentResearchPolicy::causalContinuationV2) {
        w.Key("joint_budget_policy"); w.String(integration::CausalContinuationCohort::jointPolicy);
        w.Key("ordinary_pfa_fraction"); w.Double(detection::ordinaryPfaFraction(p.coherentIntegration));
        w.Key("continuation_pfa_fraction"); w.Double(integration::CausalContinuationCohort::continuationFraction);
      }
      if (p.coherentIntegration.dyadicExpiryObservation) {
        PLAN_FIELD(coherentIntegration.dyadicExpiryObservation);
        w.Key("dyadic_adaptive_policy"); w.String(blah2::integration::CoherentPathEvidence::adaptivePolicy);
        w.Key("dyadic_trials_per_cut"); w.Uint(blah2::integration::CoherentPathEvidence::adaptiveTrials);
        w.Key("dyadic_projection_work_capacity"); w.Uint64(blah2::integration::CoherentPathEvidence::adaptiveMaximumWork);
        w.Key("dyadic_minimum_coherence"); w.Double(detection::CoherentIntegrationConfig::dyadicMinimumCoherence);
        w.Key("dyadic_selection_policy"); w.String(detection::CoherentIntegrationMetrics::dyadicSelectionPolicy);
        w.Key("dyadic_support_policy"); w.String(detection::CoherentIntegrationMetrics::dyadicSupportPolicy);
        w.Key("dyadic_support_deadline_ms"); w.Uint(detection::CoherentIntegrationMetrics::dyadicSupportDeadlineMs);
        w.Key("dyadic_capacity_policy"); w.String(blah2::integration::CoherentPathEvidence::adaptiveCapacityPolicy);
        w.Key("dyadic_worker_tier"); w.String(blah2::integration::CoherentPathEvidence::adaptiveCapacityTier(
          p.coherentIntegration.dyadicExecutorCapacity));
        w.Key("dyadic_readout_deadline_ms"); w.Uint(blah2::integration::CoherentPathEvidence::adaptiveDeadlineForCapacity(
          p.coherentIntegration.dyadicExecutorCapacity));
      }
      if (p.coherentIntegration.requireGpuReduction) {
        PLAN_FIELD(coherentIntegration.requireGpuReduction); PLAN_FIELD(coherentIntegration.gpuDeadlineMs);
        w.Key("coherentIntegration.backend"); w.String("vulkan-fp64-v1");
#define COHERENT_PIN(name) w.Key("coherentIntegration." #name); w.String(p.coherentIntegration.name.c_str())
        COHERENT_PIN(gpuDevice); COHERENT_PIN(gpuProcessorSha256); COHERENT_PIN(gpuWorkerSha256);
        COHERENT_PIN(gpuModuleSha256); COHERENT_PIN(gpuDriverSha256); COHERENT_PIN(gpuSearchPolicy);
#undef COHERENT_PIN
      }
    }
    PLAN_FIELD(beamCount); PLAN_FIELD(beamTolerance); PLAN_FIELD(fineBeamFactor);
    PLAN_FIELD(delayDriftPerHz); PLAN_FIELD(trackerM); PLAN_FIELD(trackerN);
    PLAN_FIELD(trackerDelete); PLAN_FIELD(maximumAcceleration); PLAN_FIELD(rangeResolution);
    PLAN_FIELD(wavelength); PLAN_FIELD(minimumSnr); PLAN_FIELD(adaptiveGate);
    PLAN_FIELD(normalizedInnovation); PLAN_FIELD(ridgeBirth.enabled);
    PLAN_FIELD(ridgeBirth.persistenceCpis); PLAN_FIELD(ridgeBirth.toleranceHz);
    PLAN_FIELD(ridgeBirth.minimumDelaySeparationKm); PLAN_FIELD(recovery.stationaryClutter);
    PLAN_FIELD(recovery.persistenceCpis); PLAN_FIELD(recovery.maximumDopplerHz);
    PLAN_FIELD(recovery.maximumStationaryCells);
#undef PLAN_FIELD
    w.EndObject(); return {b.GetString(), b.GetSize()};
  }
public:
  explicit RadarPlan(ProductConfig products)
    : products_(std::move(products)), identity_(serialize(products_)) {
    const auto& p = products_;
    p.stages.validate();
    if (!std::isfinite(p.cpiSeconds) || p.cpiSeconds <= 0 || p.guard < 0 || p.train < 1 ||
        !std::isfinite(p.minimumDoppler) || p.minimumDoppler < 0 ||
        !std::isfinite(p.pfa) || p.pfa <= 0 || p.pfa >= 1 ||
        !p.integrationCpis || !p.trackerM || p.trackerM > p.trackerN || !p.trackerDelete ||
        !std::isfinite(p.maximumAcceleration) || p.maximumAcceleration < 0 ||
        !std::isfinite(p.rangeResolution) || p.rangeResolution <= 0 ||
        !std::isfinite(p.wavelength) || p.wavelength <= 0 || !std::isfinite(p.minimumSnr) ||
        (p.recovery.stationaryClutter &&
         (p.recovery.persistenceCpis < 2 || p.recovery.persistenceCpis > 65535)) ||
        !std::isfinite(p.recovery.maximumDopplerHz) || p.recovery.maximumDopplerHz < 0)
      throw std::invalid_argument("Resolved radar plan is invalid");
    if (p.stages.tracking)
      tracker_confirmation::validate(p.trackerM, p.trackerN, p.trackerDelete, p.integrationCpis);
    if (p.coherentIntegration.enabled && (!p.stages.detection ||
        !track_before_detect::validMaximum(p.integrationCpis)))
      throw std::invalid_argument("Phase-coherent qualification requires configured four/eight-CPI temporal detection");
    if (p.coherentIntegration.dyadicExpiryObservation && (!p.coherentIntegration.enabled ||
        p.coherentIntegration.policy != detection::CoherentResearchPolicy::causalContinuationV2 ||
        p.integrationCpis != 8 || !p.stages.tracking))
      throw std::invalid_argument("Dyadic observation requires enabled eight-CPI causal continuation and tracking");
  }
  const ProductConfig& products() const { return products_; }
  const std::string& identity() const { return identity_; }
  static double currentCpiPreferenceSnr(const ProductConfig& p) {
    return p.stages.tracking && p.integrationCpis > 2 ?
      std::max(tracker_weak_birth::strongBirthSnr(), p.minimumSnr) : 0;
  }
  resident::DetectorConfig residentDetector(bool fullResidentCoherent = false) const {
    const auto& p = products_;
    // A disabled detector executes no temporal bank. Preserve its immutable
    // plan for observers, but do not allocate or admit a dormant resident TBD.
    if (!p.stages.detection) return {};
    const double effectivePfa = fullResidentCoherent ?
      p.pfa : p.pfa * detection::ordinaryPfaFraction(p.coherentIntegration);
    return {p.stages.detection, true, true, p.guard, p.train, p.minimumDelay,
      p.centroidDelay, p.centroidDoppler, effectivePfa, p.minimumDoppler, 1 / p.cpiSeconds,
      p.integrationCpis, p.integrationMotion, p.beamTolerance, currentCpiPreferenceSnr(p)};
  }
  resident::TrackerConfig residentTracker(uint32_t capacity) const {
    const auto& p = products_;
    // A disabled tracker must serialize the resident ABI's canonical empty
    // descriptor.  Retain tracker intent in the immutable radar plan only;
    // carrying dormant tuning fields makes the backend correctly refuse it.
    if (!p.stages.tracking) return {};
    if(p.stages.tracking && p.recovery.stationaryClutter &&
       p.recovery.maximumStationaryCells!=tracker_policy::residentStationaryCapacity)
      throw std::invalid_argument("Resident stationary capacity is unsupported; configured host capacity is preserved");
    return {p.stages.tracking, capacity, p.trackerM, p.trackerN, p.trackerDelete,
      p.adaptiveGate ? resident::TrackerInitiationMode::adaptiveGate :
        resident::TrackerInitiationMode::hypothesisBank,
      p.cpiSeconds, p.maximumAcceleration, p.rangeResolution, p.wavelength, p.minimumSnr,
      p.recovery.stationaryClutter, p.recovery.persistenceCpis, p.recovery.maximumDopplerHz,
      {}, p.normalizedInnovation, 0};
  }
  static double detectorPfa(double configured, double beamTrials,
      uint32_t depth, uint32_t motion) {
    // Four/eight-CPI motion-bank correction belongs to temporal detection;
    // the two-CPI policy applies its nine trials before either backend runs.
    return configured / (beamTrials * (depth == 2 && motion ? 9.0 : 1.0));
  }
};

struct Products {
  std::unique_ptr<Detection> detections;
  std::unique_ptr<Track> tracks;
  std::optional<detection::IntegrationMetrics> integration;
};

inline bool temporalPowerBackendCompatible(const detection::CoherentIntegrationConfig& config) {
  return !config.enabled || (config.policy == detection::CoherentResearchPolicy::causalContinuationV2 &&
    !config.dyadicExpiryObservation && !config.requireGpuReduction);
}

// Own one history per canonical signal, independent of how its samples arrived.
// This is also the factory for startup oracles.
class ProductStages {
  const ProductConfig config_;
  const std::string planIdentity_;
  const bool offlineQualification_;
  detection::DetectorEvidenceClock singleCpiEvidence_;
  detection::DetectorEvidenceClock temporalClock_;
  temporal_gpu::Config temporalConfig_;
  std::unique_ptr<temporal_gpu::Session> temporal_;
  uint64_t temporalSubmitted_ = 0;
  uint32_t temporalAvailable_ = 0;
  bool temporalQualifying_ = false;
  stream_profile::Worker temporalProfile_{"temporal-products"};
  template <typename MapOwner>
  Products temporalProducts(MapOwner& map, Position position, CfarDetector1D::Trials* trials,
      const detection::CoherentIntegrationInput* coherentInput = nullptr) {
    if (!map || map->delay.size() != temporalConfig_.delayAxis.size() ||
        map->doppler.size() != temporalConfig_.dopplerAxis.size() ||
        !std::equal(map->delay.begin(), map->delay.end(), temporalConfig_.delayAxis.begin()) ||
        !std::equal(map->doppler.begin(), map->doppler.end(), temporalConfig_.dopplerAxis.begin()))
      throw std::invalid_argument("Temporal GPU canonical map geometry changed");
    Products result; detection::IntegrationMetrics metrics;
    metrics.cpis = config_.integrationCpis; metrics.motionBins = config_.integrationMotion;
    metrics.ordinaryPfaFraction = detection::ordinaryPfaFraction(config_.coherentIntegration);
    const auto motion = track_before_detect::decodeMotionBins(config_.integrationMotion);
    metrics.delayMotionBins = motion.delay; metrics.dopplerMotionBins = motion.doppler;
    metrics.delayDriftPerHz = config_.delayDriftPerHz; metrics.captureEpoch = position.epoch;
    metrics.backend = "vulkan-temporal";
    metrics.powerDetectorObserved = config_.coherentIntegration.policy ==
      detection::CoherentResearchPolicy::causalContinuationV2;
    const auto budget = detection::temporalIntegrationBudget(map->get_nRows(), map->get_nCols(),
      config_.integrationCpis, config_.integrationMotion);
    metrics.workingBytesBound = budget.workingBytes; metrics.pathSamplesBound = budget.pathSamples;
    const bool available = temporalClock_.observe(position.epoch, position.first, position.end,
      position.available, metrics.historyReset);
    metrics.rawSupportResetReason = temporalClock_.resetReason();
    if (metrics.historyReset) {
      temporal_->reset(); temporalAvailable_ = 0;
      // The dormant CPU owner must advance its reset generation too, so a
      // later fallback cannot reuse an earlier GPU evidence namespace.
      // Qualification below publishes the old tokens' terminal dispositions;
      // preserve them across this reset, never into a new inference window.
      if (integration) integration->reset(/*retainPendingDispositions=*/true);
      resetTracker();
    }
    if (!available) {
      if (config_.coherentIntegration.enabled)
        qualifyCoherent(metrics, coherentInput, position.first, *map);
      result.integration = metrics;
      result.detections = std::make_unique<Detection>(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
      return result;
    }
    stream_profile::WorkScope profile(temporalProfile_, temporalSubmitted_ + 1, position.epoch, 0, false, !temporalQualifying_);
    auto* input = temporal_->input(); size_t offset = 0;
    for (const auto& row : map->data) { std::copy(row.begin(), row.end(), input + offset); offset += row.size(); }
    profile.mark(1);
    const auto& output = temporal_->process(++temporalSubmitted_);
    profile.mark(2);
    temporalAvailable_ = std::min(temporalAvailable_ + 1, config_.integrationCpis);
    if (output.metrics.available != temporalAvailable_)
      throw std::runtime_error("Temporal GPU acknowledged history depth differs");
    const auto identity = temporalClock_.current();
    std::array<uint64_t,8> sequences{};
    for (uint32_t i = 0; i < temporalAvailable_; ++i)
      sequences[i] = identity.newestSequence - temporalAvailable_ + i + 1;
    result.detections = std::make_unique<Detection>(gpu_result_json::hostDetections(
      gpu_result_json::View<temporal_gpu::Record>{output.records, output.metrics.count},
      {output.flags, offset}, {output.cells, output.metrics.count}, identity.epoch,
      {sequences.data(), temporalAvailable_}, config_.integrationCpis));
    metrics.availableCpis = temporalAvailable_; metrics.ready = config_.integrationCpis > 2 || temporalAvailable_ >= 2;
    const uint64_t span = position.end - position.first;
    if (temporalAvailable_ > 1 && span > position.first / (temporalAvailable_ - 1))
      throw std::runtime_error("Temporal GPU support precedes capture origin");
    metrics.firstInputSample = position.first - uint64_t(temporalAvailable_ - 1) * span;
    metrics.endInputSample = position.end; metrics.window.epoch = identity.epoch;
    metrics.window.newestSequence = identity.newestSequence; metrics.window.depth = temporalAvailable_ >= 2 ? 2 : 1;
    for (uint32_t age = 0; age < metrics.window.depth; ++age)
      metrics.window.sequences[age] = identity.newestSequence - age;
    metrics.processingMs = output.metrics.uploadMs + output.metrics.executeMs + output.metrics.readbackMs;
    if (config_.coherentIntegration.enabled) {
      // The original FP64 map, not the display maximum, feeds the same
      // sparse prior and complex-history owners as the CPU detector path.
      const auto started = std::chrono::steady_clock::now();
      integration->retainPowerPrior(*map, metrics);
      metrics.processingMs += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
      qualifyCoherent(metrics, coherentInput, position.first, *map);
    }
    if (config_.coherentIntegration.policy == detection::CoherentResearchPolicy::causalContinuationV2) {
      metrics.powerDetectorObserved = true;
      metrics.powerDetectorPasses = config_.integrationCpis == 2 ? uint64_t(metrics.ready) :
        1u + 2u * uint64_t(temporalAvailable_ >= 2) + uint64_t(temporalAvailable_ >= 4) +
        uint64_t(config_.integrationCpis >= 8 && temporalAvailable_ >= 8);
      metrics.powerEvaluatedCells = output.metrics.evaluated;
      metrics.powerAcceptedCells = output.metrics.cfar;
    }
    auto integrated = std::make_unique<Map<std::complex<double>>>(map->get_nRows(), map->get_nCols());
    integrated->delay = map->delay; integrated->doppler = map->doppler;
    offset = 0;
    for (auto& row : integrated->data) for (auto& value : row) value = {output.display[offset++], 0};
    integrated->noisePower = output.metrics.noise; integrated->maxPower = output.metrics.maximum;
    map = std::move(integrated); result.integration = metrics;
    if (trials) { trials->evaluated = output.metrics.evaluated; trials->accepted = output.metrics.cfar; }
    profile.record.stages = {output.metrics.uploadMs, output.metrics.executeMs, output.metrics.readbackMs};
    profile.record.temporalStages = true; profile.record.gpuStages = output.metrics.gpuMs;
    profile.completed();
    return result;
  }
  Tracker makeTracker() const {
    Tracker result(config_.trackerM, config_.trackerN, config_.trackerDelete,
      config_.cpiSeconds, config_.maximumAcceleration, config_.rangeResolution,
      config_.wavelength, config_.minimumSnr, config_.adaptiveGate,
      config_.ridgeBirth, config_.normalizedInnovation);
    result.configureRecovery(config_.recovery);
    result.configureMaximumEvidenceDepth(config_.integrationCpis);
    result.configureSpatialAssociation(config_.beamCount, config_.fineBeamFactor,
      config_.beamTolerance);
    return result;
  }
public:
  CfarDetector1D detector;
  Centroid centroid;
  Interpolate interpolate{true, true};
  Tracker tracker;
  std::unique_ptr<detection::DetectorIntegration> integration;

  explicit ProductStages(const RadarPlan& plan, bool offlineQualification = false,
      std::shared_ptr<blah2::integration::CoherentReduction::Backend> coherentReduction = {})
    : config_(plan.products()), planIdentity_(plan.identity()), offlineQualification_(offlineQualification),
      detector(config_.pfa, config_.guard, config_.train, config_.minimumDelay,
        config_.minimumDoppler, config_.integrationCpis),
      centroid(config_.centroidDelay, config_.centroidDoppler, 1 / config_.cpiSeconds),
      tracker(makeTracker()) {
    detection::validateCoherentResearchAdmission(config_.coherentIntegration, offlineQualification_);
    if (config_.coherentIntegration.enabled && !offlineQualification_ && !config_.stages.tracking &&
        config_.coherentIntegration.policy == detection::CoherentResearchPolicy::causalContinuationV2)
      throw std::invalid_argument("Live causal continuation requires the canonical tracker owner");
    if (config_.coherentIntegration.enabled && !config_.stages.detection)
      throw std::invalid_argument("Phase-coherent qualification requires the canonical temporal detector owner");
    if (config_.stages.detection && config_.integrationCpis > 1)
      integration = std::make_unique<detection::DetectorIntegration>(
        config_.integrationCpis, config_.integrationMotion, config_.delayDriftPerHz,
        config_.beamCount, config_.beamTolerance, config_.coherentIntegration, std::move(coherentReduction),
        blah2::integration::EvidenceSourceDomain{true, config_.minimumDelay, config_.minimumDoppler},
        config_.heterodyneCenterHz, config_.delaySampleRateHz,
        config_.localDftPhaseOriginTwiceSamples);
  }
  const ProductConfig& config() const { return config_; }
  Detection::Evidence singleCpiEvidence() const { return singleCpiEvidence_.current(); }
  const std::string& planIdentity() const { return planIdentity_; }
  void preflightCoherent(uint32_t rows, uint32_t columns, uint32_t spatialChannels = 0) const {
    if (integration) integration->preflightCoherent(rows, columns, spatialChannels);
  }
  void qualifyCoherent(detection::IntegrationMetrics& metrics,
      const detection::CoherentIntegrationInput* input, uint64_t newestFirst,
      const Map<std::complex<double>>& powerMap) {
    if (integration) integration->qualifyCoherent(metrics, input, newestFirst, powerMap, &detector);
    if (metrics.coherent) metrics.coherent->offlineReplay = offlineQualification_;
  }
  bool temporalAccelerated() const { return bool(temporal_); }
  const std::string& temporalDevice() const { return temporalConfig_.device; }
  // Before capture, compare CPU/GPU products on the same bounded maps,
  // then clear private history. No runtime shadow detector.
  void prepareTemporal(temporal_gpu::Config config, const GpuProcessOptions& options,
      const std::function<std::unique_ptr<temporal_gpu::Session>(
        const temporal_gpu::Config&, const GpuProcessOptions&)>& factory = temporal_gpu::createProcess) {
    // Causal continuation consumes compact prior support and sparse retained
    // complex samples. Other coherent policies still require dense depth maps
    // or NC8 observation cuts that the temporal ABI does not publish.
    if (!temporalPowerBackendCompatible(config_.coherentIntegration))
      throw std::invalid_argument("Temporal GPU products require sparse causal continuation without dyadic observation");
    if (!integration || config_.beamCount || temporal_)
      throw std::invalid_argument("Temporal GPU product admission invalid");
    config.detector = RadarPlan(config_).residentDetector();
    config.delayDriftPerHz = config_.delayDriftPerHz;
    temporal_gpu::validate(config);
    // Synthetic qualification uses private clocks; transfer only a reset worker.
    ProductStages candidate{RadarPlan(config_), offlineQualification_};
    candidate.temporalConfig_ = std::move(config);
    candidate.temporal_ = factory(candidate.temporalConfig_, options);
    if (!candidate.temporal_) throw std::runtime_error("Temporal GPU session unavailable");
    candidate.temporalQualifying_ = true;
    {
      ProductStages oracle{RadarPlan(config_), offlineQualification_};
      const auto rows = uint32_t(candidate.temporalConfig_.dopplerAxis.size()), columns = uint32_t(candidate.temporalConfig_.delayAxis.size());
      for (uint32_t frame = 0; frame < config_.integrationCpis + 2; ++frame) {
        auto raw = std::make_unique<Map<std::complex<double>>>(rows, columns);
        raw->delay.assign(candidate.temporalConfig_.delayAxis.begin(), candidate.temporalConfig_.delayAxis.end());
        raw->doppler.assign(candidate.temporalConfig_.dopplerAxis.begin(), candidate.temporalConfig_.dopplerAxis.end());
        for (uint32_t r = 0; r < rows; ++r) for (uint32_t c = 0; c < columns; ++c) {
          const double background = 1.0 + double((frame * 13u + r * 7u + c * 3u) % 11u) / 16.0;
          raw->data[r][c] = {r == rows * 3 / 4 && c == columns / 2 + frame % 5 ? 1000.0 : background, 0};
        }
        raw->set_metrics(); auto cpu = std::make_unique<Map<std::complex<double>>>(*raw);
        const Position position{1, uint64_t(frame) * 1000, uint64_t(frame + 1) * 1000, uint64_t(frame + 1) * 500, true};
        const auto expected = oracle.process(cpu, position);
        auto actual = candidate.temporalProducts(raw, position, nullptr);
        actual = candidate.track(raw, position, std::move(actual));
        gpu_result_json::compareOracleJson(expected.detections->to_json(position.timestampMs),
          actual.detections->to_json(position.timestampMs), "Temporal map startup detector");
        if (expected.tracks) gpu_result_json::compareOracleJson(expected.tracks->to_json(position.timestampMs),
          actual.tracks->to_json(position.timestampMs), "Temporal map startup tracker");
      }
      candidate.reset("temporal_startup_complete");
      if (!candidate.temporal_) throw std::runtime_error("Temporal GPU startup reset was not acknowledged");
    }
    temporalConfig_ = std::move(candidate.temporalConfig_);
    temporalSubmitted_ = candidate.temporalSubmitted_; // Worker transport sequence remains monotonic.
    temporal_ = std::move(candidate.temporal_);
  }
  void resetTracker() {
    const bool observeBirths = tracker.replayBirthReceiptsEnabled();
    tracker = makeTracker();
    tracker.setReplayBirthReceipts(observeBirths);
  }
  void advanceSingleCpiEvidence() {
    if (!singleCpiEvidence_.current().depth) singleCpiEvidence_.reset();
  }
  void reset(const char* = "explicit_reset") {
    if (integration) integration->reset();
    if (singleCpiEvidence_.current().depth) singleCpiEvidence_.reset();
    temporalClock_.reset(); temporalAvailable_ = 0;
    if (temporal_) try { temporal_->reset(); }
    catch (const std::exception& error) {
      std::cerr << "GPU temporal fallback phase=reset reason=" << gpuDiagnosticString(error.what()) << '\n';
      temporal_.reset();
    }
    resetTracker();
  }
  template <typename MapOwner>
  Products process(MapOwner& map, Position position, bool integrate = true,
      const std::function<void()>& detected = {},
      const std::vector<uint32_t>* beams = nullptr,
      const std::function<uint32_t(uint32_t, uint32_t)>& spatialAt = {},
      CfarDetector1D::Trials* trials = nullptr,
      utility::FixedExecutor* executor = nullptr,
      const detection::CoherentIntegrationInput* coherentInput = nullptr,
      bool runTracker = true) {
    Products output;
    if (trials) *trials = {};
    if (integration && !integrate)
      throw std::logic_error("Configured temporal detection cannot bypass canonical integration");
    if (temporal_) {
      try {
        output = temporalProducts(map, position, trials, coherentInput);
      } catch (const std::exception& error) {
        std::cerr << "GPU temporal fallback reason=" << gpuDiagnosticString(error.what()) << '\n';
        temporal_.reset(); reset("temporal_worker_failed");
      }
      if (temporal_) {
        if (detected) detected();
        return runTracker ? track(map, position, std::move(output)) : std::move(output);
      }
    }
    if (integration && integrate)
      output.integration = integration->process(map, position.epoch,
        position.first, position.end, position.available, beams, executor);
    if (output.integration) qualifyCoherent(*output.integration, coherentInput, position.first, *map);
    if (integration && output.integration)
      integration->prepareDyadicObservation(*output.integration, coherentInput, executor);
    const bool causalPair = config_.coherentIntegration.policy == detection::CoherentResearchPolicy::causalContinuationV2;
    CfarDetector1D::Trials causalPowerTrials;
    uint64_t powerPasses = 0;
    auto* observedPower = trials ? trials : causalPair ? &causalPowerTrials : nullptr;
    const auto detect = [&](const std::vector<std::vector<double>>* background,
        CfarDetector1D::Trials* observed) {
      return detection::detectProducts(*map, detector, centroid, interpolate,
        output.integration, background, spatialAt, observed, RadarPlan::currentCpiPreferenceSnr(config_),
        causalPair ? &powerPasses : nullptr, executor);
    };
    if (!config_.stages.detection) return output;
    output.detections = detect(nullptr, observedPower);
    if (integration && output.integration)
      integration->observeDyadic(*output.integration, coherentInput, executor);
    if (causalPair && output.integration) {
      output.integration->powerDetectorObserved = true;
      output.integration->powerDetectorPasses = powerPasses;
      output.integration->powerEvaluatedCells = observedPower->evaluated;
      output.integration->powerAcceptedCells = observedPower->accepted;
      output.integration->powerNonfiniteCells = observedPower->nonfinite;
    }
    if (!integration) {
      bool changed = false;
      if (singleCpiEvidence_.observe(position.epoch, position.first, position.end, position.available, changed, true)) {
        const auto identity=singleCpiEvidence_.current();
        output.detections->set_evidence(std::vector<Detection::Evidence>(
          output.detections->get_nDetections(), identity));
        output.detections->set_evidence_identity(identity.epoch,identity.newestSequence);
        if (changed) resetTracker();
      }
    } else if (output.integration) {
      output.detections->set_evidence_identity(output.integration->window.epoch,
        output.integration->window.newestSequence);
    }
    if (detected) detected();
    return runTracker ? track(map, position, std::move(output)) : std::move(output);
  }
  // Qualified detector implementations converge here. Ridge births, recovery,
  // grid association and reset policy remain owned by the same host tracker.
  template <typename MapOwner>
  Products track(MapOwner& map, Position position, Products output,
      Tracker::Remeasure extraRemeasure = {}) {
    if (config_.stages.tracking) {
      if (!output.detections) throw std::logic_error("Tracking requires detector products");
      tracker.configureGrid(map->delay,map->doppler);
      Tracker::Remeasure remeasure;
      if (extraRemeasure) {
        remeasure = std::move(extraRemeasure);
      } else if (integration && output.integration && config_.coherentIntegration.policy ==
          detection::CoherentResearchPolicy::causalContinuationV2) {
        // Decorate single-lane continuations inside track() using our owned
        // output.integration (zero moved-from capture risk), and only mark
        // hasCoherentDopplerRate=true when a chirp rate was genuinely measured
        // (nonzero row walk or fitted residual curvature, never constrained-zero).
        const double dopplerSpacingHz = (map && map->doppler.size() >= 2)
          ? std::abs(map->doppler[1] - map->doppler[0])
          : (1.0 / config_.cpiSeconds);
        remeasure = [&, dopplerSpacingHz](const std::string& id) {
          auto conts = integration->continuationsFor(id, position.timestampMs, *output.integration);
          for (auto& c : conts) {
            if (c.hasCoherentDopplerRate || c.measurement.get_evidence().empty()) continue;
            const auto& ev = c.measurement.get_evidence().front();
            if (ev.depth < 2u) continue;
            const bool measuredChirp = (c.residualDopplerRate != 0.0 || ev.dopplerMotion != 0);
            if (!measuredChirp) continue;
            const double hopSec = (c.cohort && c.cohort->hopSamples > 0 && c.cohort->spanSamples > 0)
              ? (config_.cpiSeconds * (double(c.cohort->hopSamples) / double(c.cohort->spanSamples)))
              : config_.cpiSeconds;
            const double coherentRateHzS =
              (hopSec > 0.0 ? (double(ev.dopplerMotion) * dopplerSpacingHz / hopSec) : 0.0) +
              c.residualDopplerRate;
            if (std::isfinite(coherentRateHzS)) {
              c.hasCoherentDopplerRate = true;
              c.coherentDopplerRateHzS = coherentRateHzS;
            }
          }
          return conts;
        };
      }
      output.tracks = detection::trackProducts(*output.detections, tracker,
        position.timestampMs, output.integration, remeasure);
      if (output.integration && output.integration->coherent) {
        auto& coherent = *output.integration->coherent;
        coherent.causalConsumed = tracker.consumedContinuations();
        if (coherent.policy == detection::CoherentResearchPolicy::causalContinuationV2 &&
            coherent.causalReady) {
          const auto states = tracker.qualificationState();
          for (auto& accepted : coherent.causalMeasurements) {
            const auto exact = std::find_if(coherent.causalConsumed.begin(), coherent.causalConsumed.end(),
              [&](const auto& value) { return value.id == accepted.trackId &&
                value.frozenSequence == accepted.frozenSequence &&
                value.cell == accepted.cell && value.endpointModel == accepted.endpointModel &&
                value.evidence.newestSequence == accepted.evidence.newestSequence; });
            if (exact != coherent.causalConsumed.end()) { accepted.fate = "consumed"; continue; }
            const bool sameTrackConsumed = std::any_of(coherent.causalConsumed.begin(),
              coherent.causalConsumed.end(), [&](const auto& value) { return value.id == accepted.trackId; });
            if (sameTrackConsumed) { accepted.fate = "alternate_not_selected"; ++coherent.causalAlternateNotSelected; continue; }
            const auto state = std::find_if(states.begin(), states.end(),
              [&](const auto& value) { return value.id == accepted.trackId; });
            if (state == states.end()) { accepted.fate = "track_unavailable"; ++coherent.causalTrackUnavailable; continue; }
            if (state->source == uint32_t(Track::Source::detector) && state->lineageKnown &&
                state->measurementEvidence.bank < 5 &&
                state->measurementEvidence.newestSequence == accepted.evidence.newestSequence) {
              accepted.fate = "ordinary_preferred"; ++coherent.causalOrdinaryPreferred; continue;
            }
            accepted.fate = "tracker_rejected"; ++coherent.causalTrackerGateRejected;
          }
          coherent.reason = !coherent.causalConsumed.empty() ? "causal_continuation_consumed" :
            coherent.causalAccepted && coherent.causalOrdinaryPreferred == coherent.causalAccepted ?
              "causal_continuation_ordinary_measurement_preferred" :
            coherent.causalAccepted ? "causal_continuation_not_consumed" :
              !coherent.causalObservations.empty() ? "causal_continuation_ready_no_threshold_pass" :
                coherent.causalDue ? "causal_continuation_due_excluded" :
                  "causal_continuation_waiting_no_due_hypotheses";
        }
      }
      if (integration && output.integration) integration->freezeContinuations(tracker, *output.integration);
    }
    return output;
  }
};

// One order for CPU and portable accelerator stages. Hooks observe accepted
// boundaries; they do not choose another algorithm or own adaptive DSP state.
inline bool processFrontend(pipeline::RawIqStages& stages,
    Acceleration* acceleration, IqData& reference,
    const std::vector<IqData*>& surveillance, const std::vector<Ambiguity*>& ambiguity,
    bool clutterEnabled, bool preserveSurveillance,
    const std::function<void()>& filtered = {},
    const std::function<void()>& borrowedAmbiguity = {},
    IqData* qualifiedReference = nullptr,
    const std::function<IqData*()>& prepareAmbiguityReference = {}) {
  const auto prepareReference = [&] {
    if (prepareAmbiguityReference) qualifiedReference = prepareAmbiguityReference();
  };
  if (clutterEnabled) {
    const auto clutter = [&] {
      return stages.clutter(reference, surveillance);
    };
    if (acceleration) {
      if (!acceleration->processClutter(reference, surveillance, clutter,
          prepareAmbiguityReference ? prepareReference : std::function<void()>{})) return false;
    } else {
      prepareReference();
      if (!clutter()) return false;
    }
  } else prepareReference();
  if (filtered) filtered();
  if (borrowedAmbiguity) borrowedAmbiguity();
  else {
    const auto& selected = qualifiedReference ? *qualifiedReference : reference;
    const auto calculate = [&] {
      stages.ambiguity(selected, surveillance, ambiguity, preserveSurveillance);
    };
    if (acceleration) acceleration->process(selected.sample_view(), surveillance, ambiguity, calculate);
    else calculate();
  }
  return true;
}

template <typename MapOwner>
void fuseMaps(const std::vector<Map<std::complex<double>>*>& maps,
    Noncoherent& noncoherent, CoherentBeamBank* coherent, MapOwner& output,
    std::vector<uint32_t>* selectedBeams = nullptr,
    Map<std::complex<double>>* selectedComplex = nullptr,
    const CoherentBeamBank::MvdrConfig* mvdr = nullptr) {
  if (maps.empty() || !maps.front())
    throw std::invalid_argument("At least one ambiguity map is required");
  if (!output || output->get_nRows() != maps.front()->get_nRows() ||
      output->get_nCols() != maps.front()->get_nCols())
    output = std::make_unique<Map<std::complex<double>>>(
      maps.front()->get_nRows(), maps.front()->get_nCols());
  if (coherent) {
    if (mvdr) coherent->process_mvdr_coherent_into(maps, *mvdr, *output, selectedBeams, selectedComplex, false);
    else coherent->process_into(maps, *output, selectedBeams, selectedComplex);
  } else noncoherent.process_into(maps, *output);
  output->set_metrics();
}
// Retained frames are immutable snapshots. Only the sole owner can reuse its
// matrix, for either fusion statistic; direct processing uses unique ownership.
inline void fuseMaps(const std::vector<Map<std::complex<double>>*>& maps,
    Noncoherent& noncoherent, CoherentBeamBank* coherent,
    std::shared_ptr<Map<std::complex<double>>>& output,
    std::vector<uint32_t>* selectedBeams = nullptr,
    Map<std::complex<double>>* selectedComplex = nullptr,
    const CoherentBeamBank::MvdrConfig* mvdr = nullptr) {
  if (maps.empty() || !maps.front())
    throw std::invalid_argument("At least one ambiguity map is required");
  if (!output || output.use_count() != 1 ||
      output->get_nRows() != maps.front()->get_nRows() ||
      output->get_nCols() != maps.front()->get_nCols())
    output = std::make_shared<Map<std::complex<double>>>(
      maps.front()->get_nRows(), maps.front()->get_nCols());
  if (coherent) {
    if (mvdr) coherent->process_mvdr_coherent_into(maps, *mvdr, *output, selectedBeams, selectedComplex, false);
    else coherent->process_into(maps, *output, selectedBeams, selectedComplex);
  } else noncoherent.process_into(maps, *output);
  output->set_metrics();
}

} // namespace blah2::pipeline
