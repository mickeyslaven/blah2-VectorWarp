#ifndef CANONICAL_RADAR_H
#define CANONICAL_RADAR_H

#include "process/pipeline/RawIqStages.h"
#include "process/pipeline/RadarPipeline.h"
#include "process/clutter/SlidingEca.h"
#include "process/analysis/MultiIlluminatorHealth.h"
#include "process/ambiguity/Acceleration.h"
#include "data/CanonicalSignal.h"
#include "process/conditioning/AtscFullRemodulator.h"
#include "process/conditioning/AtscPilotQuality.h"
#include "process/conditioning/AtscPilotProjector.h"
#include "process/detection/Centroid.h"
#include "process/detection/CfarDetector1D.h"
#include "process/detection/Interpolate.h"
#include "process/detection/DetectorIntegration.h"
#include "process/fusion/Noncoherent.h"
#include "process/fusion/CoherentBeamBank.h"
#include "process/integration/MultiChannelCoherentCombiner.h"
#include "process/ambiguity/GpuResidentCoordinator.h"
#include "process/ambiguity/GpuResidentEvidenceLayout.h"
#include "process/analysis/ReplayCoherentObserver.h"
#include "process/ambiguity/BearingManifold.h"
#include "process/tracker/Tracker.h"
#include "process/utility/FixedExecutor.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <deque>
#include <functional>
#include <memory>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace blah2 { struct LiveAcquisitionIdentity; }
namespace blah2::resident { class SharedSource; }
namespace blah2::pipeline
{
using multi_illuminator::LaneHealthStatus;

inline uint32_t resolveCpiSamples(uint32_t rateHz, double seconds)
{
  const double samples = double(rateHz) * seconds;
  if (!rateHz || !std::isfinite(seconds) || seconds <= 0 ||
      !std::isfinite(samples) || samples < 1 ||
      samples > double(std::numeric_limits<uint32_t>::max()))
    throw std::invalid_argument("Invalid CPI sample geometry");
  return uint32_t(std::llround(samples));
}

inline double resolveReferenceSpectrumBandwidth(
    const std::optional<double>& configured, uint32_t outputRateHz)
{
  return configured.value_or(double(outputRateHz));
}

inline uint32_t resolveReferenceSpectrumBins(uint32_t samples,
    uint32_t outputRateHz, double bandwidthHz)
{
  const double resolution = double(outputRateHz) / samples;
  const uint32_t stride = uint32_t(std::min<double>(samples,
    std::max(1.0, std::ceil(bandwidthHz / resolution))));
  return 1 + (samples - 1) / stride;
}

// Shared advanced behavior and remaining resident-only capabilities. Callers
// pass effective values so a lane cannot silently ignore configured behavior.
struct AdvancedFeatureConfig
{
  std::string surveillanceFusionMode = "noncoherent";
  CoherentBeamBank::MvdrConfig lcmv;
  uint32_t detectorIntegrationCpis = 1;
  uint32_t detectorIntegrationMotionBins = 0;
  bool trackBeforeDetect = false;
  detection::CoherentIntegrationConfig coherentIntegration;
  bool trackerEnabled = true;
  bool trackerBeamToleranceConfigured = false;
  bool trackerGpuCapacityConfigured = false;
  // Resolved normalized tracking policy; independent of ingress arrangement.
  std::string trackerAccelerationModel = "adaptive_gate";
  bool stationaryClutter = false;
  bool bearing = false;
  bool bearingManifoldRecorder = false;
  bool residentDiagnostics = false;
};

// Throws with a feature-specific diagnostic if a configured algorithm would
// otherwise be ignored by the canonical CPU products.
void validateAdvancedFeatures(const AdvancedFeatureConfig& config);

inline bool requiresResidentProducts(const AdvancedFeatureConfig& config)
{
  return config.surveillanceFusionMode == "noise_whitened_beam_bank" ||
    config.bearing || (config.trackerEnabled && config.trackerBeamToleranceConfigured) ||
    config.residentDiagnostics;
}

// The causal policy has one detector/tracker owner even with phase disabled:
// its power control must exercise the same products as its continuation arm.
inline bool usesCanonicalProductOwner(const AdvancedFeatureConfig& config)
{
  return config.coherentIntegration.enabled || config.coherentIntegration.policy ==
    detection::CoherentResearchPolicy::causalContinuationV2;
}

inline void configureResidentProductOwner(resident::Config& frontend,
    const AdvancedFeatureConfig& config)
{
  if (frontend.coherent.enabled || !usesCanonicalProductOwner(config)) return;
  // Bearing publication currently requires the resident private tracker.
  // Never silently discard it when choosing the canonical host tracker.
  if (config.bearing || frontend.bearing.enabled)
    throw std::invalid_argument("Canonical coherent products do not yet support resident tracker bearing publication");
  frontend.detector = {};
  frontend.tracker = {};
}

// AUTO chooses an implementation without changing configured radar features.
// Required resident products cannot fall back to different host algorithms.
inline bool selectRequiredResidentRoute(const std::string& mode, bool required)
{
  if (required && mode != "auto" && mode != "gpu-resident")
    throw std::invalid_argument("Selected radar features require a qualified resident backend; select auto or gpu-resident");
  return mode == "gpu-resident" || (mode == "auto" && required);
}

// Pure route selector kept public for deterministic regression coverage. A
// host-conditioned reference remains GPU-capable through the portable worker,
// but cannot enter the resident frontend until that input contract exists.
inline bool shouldAttemptResidentFrontend(const std::string& accelerationMode,
  bool residentSelectable, bool residentReferenceCompatible, bool residentBuilt = true)
{
  return residentReferenceCompatible &&
    (accelerationMode == "gpu-resident" ||
     (accelerationMode == "auto" && residentSelectable && residentBuilt));
}

inline bool shouldAttemptPortableFrontend(const std::string& accelerationMode,
  bool residentActive, bool residentRequired)
{
  return !residentActive && !residentRequired &&
    (accelerationMode == "auto" || accelerationMode == "gpu");
}

// The isolated portable worker must return a full filtered CPI to the host
// before the same samples are uploaded again for CAF.  AUTO therefore keeps
// clutter on the host and uses the portable worker for CAF only; this removes
// a topology-imposed round trip without disabling GPU acceleration.  Explicit
// GPU mode remains available for qualification and controlled comparisons.
inline bool shouldOfferPortableGpuClutter(const std::string& accelerationMode,
  bool clutterEnabled)
{
  return clutterEnabled && accelerationMode == "gpu";
}

inline bool shouldAttemptTemporalProducts(const std::string& mode,
  bool fp64Selectable, bool coherent, bool detection, uint32_t depth,
  bool portableClutterRequired = false, const blah2::detection::CoherentIntegrationConfig& phaseCoherent = {})
{
  return (mode == "auto" || mode == "gpu" || mode == "gpu-resident") &&
    fp64Selectable && !coherent && pipeline::temporalPowerBackendCompatible(phaseCoherent) &&
    detection && !portableClutterRequired &&
    (depth == 2 || depth == 4 || depth == 8);
}

// Sparse causal projections execute on their bounded host pool; the dense
// coherent worker cannot consume that contract. Frontend acceleration remains
// independently selected above, including resident reference/clutter/CAF.
inline bool shouldAttemptCoherentReduction(const std::string& mode,
    const detection::CoherentIntegrationConfig& config)
{
  return config.enabled &&
    config.policy != detection::CoherentResearchPolicy::causalContinuationV2 &&
    (mode != "cpu" || config.requireGpuReduction);
}

struct RadarConfig
{
  pipeline::Stages stages;
  double cpiSeconds = .5;
  int32_t delayMin = -10, delayMax = 100;
  int32_t dopplerMin = -200, dopplerMax = 200;
  int32_t clutterDelayMin = -10, clutterDelayMax = 101;
  clutter::SlidingEcaConfig slidingEca;
  clutter::SparseEcaCdConfig sparseEcaCd{};
  resident::OfdmReferenceConfig ofdmReference{};
  resident::FmHdReferenceConfig fmHdReference{};
  // When present, saved delay bins describe this reference rate and are
  // projected independently into each lane's output sample rate.
  std::optional<uint32_t> delayReferenceRateHz;
  bool clutterFollowsAmbiguity = false;
  // Effective per-pass PFA, including the common contract's motion-trial
  // correction (nine trials for two-CPI one-bin motion).
  double pfa = 1e-5;
  int8_t guardCells = 2, trainingCells = 6;
  int32_t minimumDelay = 1;
  double minimumDopplerHz = 15;
  uint16_t centroidRadius = 6;
  // Unscaled Doppler bins. Empty inherits centroidRadius before delay-rate
  // projection, retaining the historical single-radius configuration.
  std::optional<uint16_t> centroidDopplerRadius;
  uint32_t trackerM = 3, trackerN = 6, trackerDelete = 10;
  double trackerMaximumAcceleration = 10;
  double trackerMinimumSnrDb = 5;
  uint32_t trackerBeamTolerance = UINT32_MAX;
  bool trackerNormalizedInnovationGate = true;
  TrackerRecoveryConfig trackerRecovery;
  // Explicit per-statistic calibration overrides for tracker birth only.
  // Missing lanes inherit the global threshold; detector PFA is unchanged.
  std::unordered_map<std::string, double> trackerMinimumSnrDbByIlluminator;
  // Existing canonical capacity only; its owner must outlive this bank.
  utility::FixedExecutor* observationExecutor = nullptr;
  DopplerRidgeConfig trackerDopplerRidge;
  std::size_t workers = 1;
  // Zero uses the bounded automatic lane executor. Benchmarks and constrained
  // deployments may lower this to trade latency for cache/RSS pressure.
  std::size_t laneWorkers = 0;
  // Qualified hardware acceleration is optional per lane. Auto falls back to
  // the identical CPU algorithm when the OS or device cannot support it.
  std::string accelerationMode = "cpu";
  std::string accelerationDevice = "auto";
  // Qualified execution capability, never a detector policy or plan override.
  std::shared_ptr<integration::CoherentReduction::Backend> coherentReductionBackend;
  // Aggregate resident frontend ceilings, shared across configured lanes.
  uint32_t residentMaximumSessions = 8;
  // Shared lane ceiling; each worker still clamps allocations to the selected
  // device and heap policy (retaining the 25% physical VRAM reserve).
  uint64_t residentMemoryMaximumBytes = 64ULL << 30;
  // Empty selects the production topology policy. Tests may force either
  // mathematically equivalent full-quality Wiener-Hopf workspace.
  std::optional<bool> borrowedClutter;
  // Experimental sample masking changes radar sensitivity. Never infer it
  // from a waveform label; explicit admission is identical live and replay.
  bool experimentalFmReferenceQualityFilter = false;
  // ATSC remodulation clutter-vs-CAF reference control:
  // "remod" (default production: remod conditionedReference -> Wiener-Hopf ECA),
  // "raw" (raw reference -> Wiener-Hopf ECA, remod -> CAF), or
  // "auto" (strictly causal per-lane whCCR hysteresis guard selecting remod vs raw ECA).
  std::string atscRemodClutterReference = "remod";
  bool atscRemodClutterUseRaw = false;
  bool atscRemodCafUseRaw = false;
  bool atscRemodBlankSyncs = false;
  bool atscRemodWhiten = false;
  double atscRemodWhiteningReg = 0.05;
  bool offlineReplay = false;
  bool replayPrimaryParity = false;
  // Offline coherent-evidence adapter only.  It permits a resident selected
  // beam observer to retain the canonical winner/phaser/power products
  // without copying every per-channel CAF back through host product stages.
  // Construction and observer admission fail unless detector/tracker and
  // every other map consumer are disabled; this never changes a live radar
  // product route.
  bool nativeCafSelectedProjectionOnly = false;
  std::shared_ptr<resident::SharedSource> sharedCaptureSource;
  std::optional<uint64_t> fixedPublicationSourceEpoch; // Explicit capture.replay publication plan.
  bool liveCanonicalResidentEligible = true;
  bool arrayReference = false;
  uint32_t referenceChannel = 0;
  std::vector<uint32_t> referenceChannels;
  std::vector<uint32_t> surveillanceChannels{1};
  ArrayReferenceSynthesizer::Config reference;
  std::optional<CoherentBeamBank::Config> coherentFusion;
  bearing_manifold::Identity manifoldIdentity;
  std::string detectionManifoldFile, bearingManifoldFile;
  std::optional<resident::Config> residentProductTemplate;
  gpu_result_json::BearingConfig bearingPublication;
  // Optional publication diagnostics share the canonical reference and maps.
  std::optional<double> referenceSpectrumBandwidthHz;
  resident::BearingConfig manifoldEvidence;
  AdvancedFeatureConfig advanced;
  struct MultiChannelCoherentConfig {
    bool enabled = false;
    bool feedTracker = false;
    bool causalContinuationHybrid = false;
    bool crossLaneCoherent = false;
    uint32_t crossLanePhaseSteps = 1; // 1 = 0-DOF causal prior phasing, 4 = calibrated 4-phase search
    std::string hybridSegmentMode = "4x2_fsearch"; // "1x8", "2x4", "4x2", "8x1", "4x2_fsearch", "2x4_fsearch", "adaptive_coh", "4x2_chirp", "2x4_chirp", "union_4x2_8x1", or "mi_xcoh_4x2_chirp"
    bool censorDegradedCpis = true;
    bool allowSparseGaps = true;
    bool perSegmentStudentized = false;
    bool allowUncalibratedSelectedBeam = false;
    uint32_t priorDepth = 8; // 4 or 8 CPIs for measured-prior fitting
    bool colocatedCueing = true;
    bool crossTower3dCueing = false;
    double crossTower3dCueingPfaFraction = 0.05;
    double crossTower3dGateDelayKm = 0.5;
    double crossTower3dGateDopplerHz = 6.0;
    bool crossTowerTwoTowerBearingCueing = false;
    bool crossTowerTwoTowerTmaCueing = false;
    double crossTowerStripGateDelayKm = 2.5;
    double crossTowerStripGateDopplerHz = 20.0;
    uint32_t crossTowerStripMaxCells = 256;
    std::string externalBearingCueFile;
    uint32_t integrationDepth = 2; // 2, 4, or 8 CPIs
    double coLocationRadiusM = 100.0;
    double minimumPilotCoherence = 0.25;
    double minimumPriorLaneSnrLinear = 3.0;
    uint32_t maximumSubthresholdCandidates = 32;
    double minimumSubthresholdSnrLinear = 3.0;
    uint32_t maxScanCells = 65536;
  } multiChannelCoherent;
};

// Live and interactive UI file-replay gpu-resident/auto runs use the exact same
// zero-spill full-GPU canonical pipeline as offline fixed-publication replay
// whenever the configured stages match the resident canonical contract (strict
// qualification/parity/observer runs keep liveCanonicalResidentEligible=false
// or set fixedPublicationSourceEpoch).
inline bool residentCanonicalShapeEligible(const RadarConfig& config)
{
  const auto& phase = config.advanced.coherentIntegration;
  return config.liveCanonicalResidentEligible &&
    (config.residentProductTemplate.has_value() || config.advanced.trackerGpuCapacityConfigured) &&
    config.advanced.surveillanceFusionMode != "lcmv_beam_bank" &&
    config.stages.clutter && config.stages.detection && config.stages.tracking &&
    config.advanced.detectorIntegrationCpis == 8 &&
    !phase.requireGpuReduction &&
    !config.replayPrimaryParity && !config.advanced.residentDiagnostics &&
    !config.nativeCafSelectedProjectionOnly &&
    !config.multiChannelCoherent.enabled &&
    !config.advanced.bearingManifoldRecorder && !config.advanced.bearing;
}

inline bool residentCanonicalCoreEligible(const RadarConfig& config)
{
  return config.residentProductTemplate.has_value() && residentCanonicalShapeEligible(config);
}

inline bool residentCausalHybridEligible(const RadarConfig& config)
{
  const auto& phase = config.advanced.coherentIntegration;
  return config.accelerationMode == "auto" &&
    config.advanced.surveillanceFusionMode == "noise_whitened_beam_bank" &&
    phase.enabled && phase.policy == detection::CoherentResearchPolicy::causalContinuationV2 &&
    !config.advanced.bearing &&
    !(config.advanced.trackerEnabled && config.advanced.trackerBeamToleranceConfigured) &&
    !config.advanced.residentDiagnostics;
}

inline void validateResidentCanonicalCoherentPolicy(const RadarConfig& config)
{
  const auto& phase = config.advanced.coherentIntegration;
  const bool resident = config.accelerationMode == "gpu-resident" ||
    (config.accelerationMode == "auto" && requiresResidentProducts(config.advanced) &&
     !residentCausalHybridEligible(config));
  if (!config.fixedPublicationSourceEpoch && resident && residentCanonicalCoreEligible(config) &&
      phase.enabled && phase.policy == detection::CoherentResearchPolicy::causalContinuationV2)
    throw std::invalid_argument(
      "Resident full-GPU coherent pipeline implements coherent_fixed_hypothesis_publication_research_v1 "
      "and cannot execute requested coherent_causal_measured_prior_hybrid_research_v2; "
      "select coherent_fixed_hypothesis_publication_research_v1 for resident GPU, "
      "disable phase_coherent, or select cpu acceleration");
}

inline bool canUseFullResidentCanonicalPipeline(const RadarConfig& config)
{
  if (config.fixedPublicationSourceEpoch) return true;
  const auto& phase = config.advanced.coherentIntegration;
  const bool residentRoute = config.accelerationMode == "gpu-resident" ||
    config.accelerationMode == "auto";
  const bool phaseCompatible = !phase.enabled ||
    phase.policy == detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;
  return residentRoute && phaseCompatible && residentCanonicalShapeEligible(config);
}

inline bool usesFullResidentCanonicalPipeline(const RadarConfig& config)
{
  if (config.fixedPublicationSourceEpoch) return true;
  return config.residentProductTemplate.has_value() && canUseFullResidentCanonicalPipeline(config);
}

// Portable shared-source ingress eligibility for non-canonical MCC gpu-resident
// runs: enabled both online and on portable file replay with exact sample
// provenance, while excluding fixed-epoch, diagnostic, qualification, parity,
// observer, export, and coherent-array routes.
inline bool mccSharedSourceEligible(
  const RadarConfig& config,
  bool offlineReplay,
  bool replaySamplePositionAvailable,
  bool replayQualificationActive,
  bool saveMapRequested,
  bool complexCutoutRequested) noexcept
{
  const auto& phase = config.advanced.coherentIntegration;
  return config.accelerationMode == "gpu-resident" &&
    config.multiChannelCoherent.enabled &&
    (!offlineReplay || replaySamplePositionAvailable) &&
    !config.fixedPublicationSourceEpoch &&
    !config.coherentFusion.has_value() &&
    config.advanced.surveillanceFusionMode == "noncoherent" &&
    !phase.requireGpuReduction &&
    !replayQualificationActive &&
    !config.replayPrimaryParity &&
    !config.advanced.residentDiagnostics &&
    !config.nativeCafSelectedProjectionOnly &&
    !config.advanced.bearingManifoldRecorder &&
    !config.advanced.bearing &&
    !saveMapRequested &&
    !complexCutoutRequested &&
    bool(config.residentMemoryMaximumBytes);
}

// When hybrid MCC is active and eligible alongside single-lane causalV2
// (without dyadic observation or pinned GPU reduction), MCC owns the single
// 25% continuation share across every lane (co-located and standalone).
// Superseding single-lane causalV2 on laneConfig avoids double-spending the
// continuation budget on CPU/non-shortcut paths and aligns GPU/CPU parity.
inline bool mccHybridSupersedesSingleLaneCausalV2(
  const RadarConfig& config,
  bool multiChannelInputEligible) noexcept
{
  const auto& phase = config.advanced.coherentIntegration;
  return multiChannelInputEligible &&
    config.multiChannelCoherent.causalContinuationHybrid &&
    phase.enabled &&
    phase.policy == detection::CoherentResearchPolicy::causalContinuationV2 &&
    !phase.dyadicExpiryObservation &&
    !phase.requireGpuReduction;
}

// Unified predicate shared by both GPU ordinary-CFAR shortcut sites in
// CanonicalRadar.cpp. Requires laneConfig.advanced.coherentIntegration.enabled
// to be false (either unrequested or already explicitly superseded by hybrid
// MCC) so replay-only or non-delegable coherent policies are never bypassed.
inline bool usesGpuOrdinaryForMcc(
  const RadarConfig& config,
  bool hasCoherentFusion,
  bool hasQualificationObserver) noexcept
{
  return bool(config.sharedCaptureSource) &&
    config.multiChannelCoherent.enabled &&
    config.multiChannelCoherent.causalContinuationHybrid &&
    !hasCoherentFusion &&
    config.stages.detection &&
    !config.replayPrimaryParity &&
    !hasQualificationObserver &&
    !config.advanced.coherentIntegration.enabled;
}

// Steady-state eligibility for overlapping the previous CPI's immutable
// completed products' finalizeCompletedProducts (MCC + host tracker) with the
// current CPI's shared-GPU frontend within the same processImpl call.
// Preserves exact publication lag, zero extra buffering, and exact chronology.
struct OverlapFinalizeBankState {
  bool deferProducts = false;
  bool multiChannelInputEligible = false;
  bool hasCombinerGroups = false;
  bool causalContinuationHybrid = false;
  bool hasProductExecutor = false;
  std::size_t mccExecutorWorkers = 0;
  std::size_t laneCount = 0;
};

struct OverlapFinalizeLaneState {
  bool hasSharedDeviceSource = false;
  bool fullResidentCanonical = false;
  bool hasCoherentFusion = false;
  bool hasNativeObserver = false;
  bool hasQualificationObserver = false;
  bool replayPrimaryParity = false;
  bool residentDiagnostics = false;
  bool bearingManifoldRecorder = false;
  bool hasManifoldCalibration = false;
  bool readyProductsEmpty = false;
  bool pendingProductValid = false;
  bool pendingProductReady = false;
  bool completedProductPresent = false;
  bool identityCompatible = false;
  bool contiguousCompleteDeviceInterval = false;
  bool previousEcaReadyIfRequired = false;
};

inline bool canOverlapPriorFinalize(
  const OverlapFinalizeBankState& bank,
  const std::vector<OverlapFinalizeLaneState>& lanes) noexcept
{
  if (!bank.deferProducts ||
      !bank.multiChannelInputEligible ||
      !bank.hasCombinerGroups ||
      !bank.causalContinuationHybrid ||
      !bank.hasProductExecutor ||
      bank.mccExecutorWorkers < 2u ||
      bank.laneCount == 0u ||
      lanes.size() != bank.laneCount) {
    return false;
  }
  for (const auto& lane : lanes) {
    if (!lane.hasSharedDeviceSource ||
        lane.fullResidentCanonical ||
        lane.hasCoherentFusion ||
        lane.hasNativeObserver ||
        lane.hasQualificationObserver ||
        lane.replayPrimaryParity ||
        lane.residentDiagnostics ||
        lane.bearingManifoldRecorder ||
        lane.hasManifoldCalibration ||
        !lane.readyProductsEmpty ||
        !lane.pendingProductValid ||
        !lane.pendingProductReady ||
        !lane.completedProductPresent ||
        !lane.identityCompatible ||
        !lane.contiguousCompleteDeviceInterval ||
        !lane.previousEcaReadyIfRequired) {
      return false;
    }
  }
  return true;
}

// Supply an already-authorized receiver site (live location.rx or externally
// authenticated replay sites.rx) to non-array MCC independently of array fusion.
// Never overwrites coherentFusion manifold identity and leaves non-MCC untouched.
inline void bindAuthorizedMccReceiverLocation(
  RadarConfig& config,
  const std::optional<std::array<double, 3>>& authorizedGeographicRx) noexcept
{
  if (!config.coherentFusion.has_value() &&
      config.multiChannelCoherent.enabled &&
      authorizedGeographicRx.has_value()) {
    config.manifoldIdentity.receiverLocation = *authorizedGeographicRx;
  }
}

// Public for deterministic native contract tests and replay tooling. Throws
// if a projection cannot be represented by the processor's bounded types.
RadarConfig scaleRadarConfigForLane(RadarConfig config,
  uint32_t laneSampleRateHz);
RadarConfig applyLaneTopology(RadarConfig config, const iq::SignalDefinition& definition);
// One exact regular-polygon representation adapter for runtime and retained-IQ
// replay. Rejects arrays/order that the resident ABI cannot represent.
resident::FusionConfig resolveResidentFusion(const CoherentBeamBank::Config& geometry,
  resident::FusionMode mode);

// Resolve physical units once, after canonical ambiguity geometry is known.
// CPU, portable GPU, resident GPU and startup oracles consume this same plan.
// Spatial metadata is a qualified product capability; an unavailable requested
// association gate is refused, never removed from the configured policy.
RadarPlan resolveRadarPlan(const RadarConfig& config, const Ambiguity& ambiguity,
  uint32_t sampleRateHz, uint64_t frequencyHz, uint32_t samples,
  bool spatialEvidence = false, uint32_t observationExecutorCapacity = 2);

// Owned facts from the canonical pre-temporal CAF. Storage/backend facts stay
// separate from the two immutable plans; an absent measurement stays absent.
struct NativeCafIdentity {
  std::string illuminatorId, resolvedProductPlan, resolvedFrontendPlan;
  std::string referenceConditioningIdentity, referenceGaugeIdentity;
  std::string processingBackendIdentity;
  uint64_t publicationSequence = 0;
  uint64_t frequencyHz = 0;
  uint32_t sampleRateHz = 0, occupiedBandwidthHz = 0, samples = 0, correlationSamples = 0;
  // Canonical uncentred-local-DFT phase convention:
  // 2*c_D*sampleRateHz = (dopplerRows-1)*correlationSamples.
  uint64_t localDftPhaseOriginTwiceSamples = 0;
  uint64_t firstInputSample = 0, endInputSample = 0;
  uint32_t inputSamplesPerOutput = 1;
  std::vector<uint32_t> channelIds, referenceChannelIds;
  bool arrayReference = false, samplePositionAvailable = false;
  uint64_t captureEpoch = 0, captureFirstSample = 0, captureEndSample = 0;
  uint32_t captureSampleRateHz = 0;
  double referenceConditioningBandwidthHz = 0;
  uint32_t integrationMotionBins = 0, integrationBeamTolerance = UINT32_MAX, beamCount = 0;
  std::optional<std::complex<double>> directPathPilot;
  std::optional<uint32_t> pilotAnchorChannel;
  std::shared_ptr<const LiveAcquisitionIdentity> liveAcquisition;
};

struct RadarFrame
{
  using DetectorIntegrationMetrics = detection::IntegrationMetrics;
  struct InputProcessingMetrics {
    // Diagnostic wall intervals and acknowledged device timestamps, never
    // radar-plan identity or inference input. Worker intervals are inclusive
    // (nested labels must not be summed with their parents).
    struct ResidentTiming {
      bool available = false;
      double referenceReadyMs = 0, pilotMs = 0, preparedWaitMs = 0, mapImportMs = 0, commitMs = 0;
      double workerEnvelopeMs = 0, workerUnaccountedMs = 0;
      std::array<double, 26> workerHostMs{};
      std::array<double, 4> referenceGpuMs{};
      std::array<double, 3> clutterReferenceGpuMs{};
      std::array<double, 9> clutterBatchGpuMs{};
      std::array<double, 14> productGpuMs{};
      double packGpuMs = 0, subtractPackGpuMs = 0;
      uint32_t batchCount = 0, batchCapacity = 0;
      uint64_t mapImportBytes = 0;
    } resident;
    std::string path = "loaded_double";
    uint64_t widenedSamples = 0, copiedSamples = 0;
    uint64_t contiguousSamples = 0, contiguousAllocations = 0;
    uint64_t dequeMaterializations = 0, materializedSamples = 0;
    double materializationMs = 0;
    double ingestionMs = 0, slidingEcaMs = 0, pilotQualityMs = 0, pilotProjectionMs = 0, pilotAnchorMs = 0;
    RawIqStages::ReferenceClutterTiming referenceClutter;
    double nativeObserverMs = 0, nativeStagingMs = 0;
    uint64_t nativeMetricRefreshCells = 0;
    // Queue and join intervals overlap the task and next CPI's frontend.
    // productTaskMs includes all ordered product work and local destruction;
    // integration/coherent timers are nested subsets, not the complete cost.
    double productQueueMs = 0, productTaskMs = 0, productStagesMs = 0, productJoinMs = 0;
    // One bounded diagnostic schema for live products and offline receipts.
    // Inclusive worker intervals and GPU timestamps must not be added together.
    template<class Writer> void writeJson(Writer& w) const {
      w.StartObject();
      const auto scalar = [&](const char* key, double ms) { w.Key(key); w.Double(ms); };
      const auto count = [&](const char* key, uint64_t value) { w.Key(key); w.Uint64(value); };
      w.Key("path"); w.String(path.c_str());
      count("staging_widened_samples", widenedSamples); count("staging_copied_samples", copiedSamples);
      count("contiguous_fp64_samples", contiguousSamples);
      count("contiguous_fp64_bytes_written", contiguousSamples * sizeof(std::complex<double>));
      count("contiguous_allocations", contiguousAllocations);
      count("deque_materializations", dequeMaterializations);
      count("deque_materialized_bytes", materializedSamples * sizeof(std::complex<double>));
      scalar("deque_materialization_ms", materializationMs); scalar("ingestion_ms", ingestionMs);
      scalar("sliding_eca_ms", slidingEcaMs);
      scalar("pilot_quality_ms", pilotQualityMs); scalar("pilot_projection_ms", pilotProjectionMs);
      scalar("pilot_anchor_ms", pilotAnchorMs);
      scalar("cpu_clutter_ms", referenceClutter.clutterMs);
      scalar("reference_preparation_ms", referenceClutter.referenceMs);
      scalar("reference_clutter_join_wait_ms", referenceClutter.waitMs);
      scalar("reference_clutter_overlap_ms", referenceClutter.overlapMs);
      w.Key("reference_clutter_available"); w.Bool(referenceClutter.available);
      w.Key("reference_clutter_concurrent"); w.Bool(referenceClutter.concurrent);
      scalar("native_staging_ms", nativeStagingMs); scalar("native_observer_ms", nativeObserverMs);
      count("native_metric_refresh_cells", nativeMetricRefreshCells);
      scalar("product_queue_ms", productQueueMs); scalar("product_task_ms", productTaskMs);
      scalar("product_stages_ms", productStagesMs);
      scalar("product_join_ms", productJoinMs);
      w.Key("resident_available"); w.Bool(resident.available);
      scalar("reference_ready_ms", resident.referenceReadyMs); scalar("pilot_ms", resident.pilotMs);
      scalar("prepared_wait_ms", resident.preparedWaitMs); scalar("map_import_ms", resident.mapImportMs);
      scalar("commit_ms", resident.commitMs); scalar("worker_envelope_ms", resident.workerEnvelopeMs);
      scalar("worker_unaccounted_ms", resident.workerUnaccountedMs);
      count("map_import_bytes", resident.mapImportBytes);
      count("batch_count", resident.batchCount); count("batch_capacity", resident.batchCapacity);
      const auto stages = [&](const char* key, const auto& names, const auto& times, size_t first = 0) {
        w.Key(key); w.StartObject();
        for (size_t i = first; i < times.size(); ++i) scalar(names[i], times[i]);
        w.EndObject();
      };
      stages("worker_inclusive_host_ms", blah2::resident::evidence::labels, resident.workerHostMs, 1);
      stages("reference_gpu_ms", std::array<const char*, 4>{"analysis", "combine_scale", "spectrum", "pack"}, resident.referenceGpuMs);
      stages("clutter_reference_gpu_ms", std::array<const char*, 3>{"reference", "correlation", "factor"}, resident.clutterReferenceGpuMs);
      stages("clutter_batch_gpu_ms", std::array<const char*, 9>{"initial_correlation", "initial_solve", "baseline", "residual",
        "residual_correlation", "correction_solve", "correction_fir", "merge", "readback"}, resident.clutterBatchGpuMs);
      stages("product_gpu_ms", std::array<const char*, 14>{"ambiguity", "fusion_readback", "map", "cfar", "centroid", "interpolation",
        "compact", "display", "tracker_phase0", "tracker_phase1", "tracker_phase2", "tracker_phase3", "tracker_phase4", "tracker_phase5"}, resident.productGpuMs);
      scalar("pack_gpu_ms", resident.packGpuMs); scalar("subtract_pack_gpu_ms", resident.subtractPackGpuMs);
      w.EndObject();
    }
  };
  std::string illuminatorId, resolvedProductPlan, resolvedFrontendPlan;
  uint64_t frequencyHz = 0;
  std::optional<std::array<double, 3>> transmitterLocation;
  std::optional<double> directPathAzimuthRad;
  uint64_t firstInputSample = 0, endInputSample = 0;
  // Opaque publication binding supplied by the caller; never a radar feature.
  uint64_t publicationSequence = 0;
  uint32_t inputSamplesPerOutput = 1;
  std::vector<uint32_t> channelIds, referenceChannelIds;
  uint32_t sampleRateHz = 0;
  std::string atscReferenceRequested = "raw";
  std::string atscReferenceEffective = "raw";
  std::string atscReferenceReason = "raw_configured";
  std::optional<conditioning::AtscPilotQuality::Metrics> atscPilot;
  std::optional<conditioning::AtscPilotProjector::Metrics> atscPilotProjection;
  std::optional<conditioning::AtscFullRemodulator::Metrics> atscRemodulation;
  bool atscRemodClutterGuardUsedRaw = false;
  std::optional<double> atscRemodClutterDeltaCcrDb;
  struct FmHdReferenceTelemetry {
    bool configured = false;
    std::optional<bool> applied;
    bool hdEnabled = false;
    bool hdRateEligible = false;
    bool remodulateEca = false;
    uint32_t blockFftSize = 4096;
    double maxHdBoostDb = 6.0;
    std::string backend = "none";
    std::string status = "inactive";
    bool detailedMetrics = false;
    uint32_t hdActiveSubbandMask = 0;
    uint32_t hdActiveSubbands = 0;
    double analogAmVarBefore = 0.0;
    double analogAmVarAfter = 0.0;
    double hdPeakSnrDb = 0.0;
  };
  std::optional<FmHdReferenceTelemetry> fmHdReference;
  std::optional<DetectorIntegrationMetrics> detectorIntegration;
  InputProcessingMetrics inputProcessing;
  std::string primaryParityJson;
  std::shared_ptr<Map<std::complex<double>>> map;
  bool detectionEnabled = true, trackingEnabled = true;
  std::unique_ptr<Detection> detections;
  std::unique_ptr<Track> tracks;
  // Immutable native products from the same admitted resident algorithm.
  // They retain the lane's private temporal/tracker state; no host adapter
  // reconstructs or mixes another lane's tracker history.
  std::optional<resident::Coordinator::Publication> residentProducts;
  std::string referenceSpectrum, manifoldEvidence;
  struct ResidentDiagnostics {
    std::shared_ptr<const resident::Config> config;
    uint64_t logical = 0, consumed = 0;
    std::vector<uint32_t> causalTrace;
    std::array<uint8_t, 32> moduleHash{};
    std::vector<uint8_t> snapshot;
    std::optional<NativeCafIdentity> retainedCaf;
    ResidentDiagnostics(std::shared_ptr<const resident::Config> configuration,
        uint64_t logicalId, uint64_t consumedSequence, const resident::OutputViews& prepared)
      : config(std::move(configuration)), logical(logicalId), consumed(consumedSequence) {
      if (prepared.causalTrace.size)
        causalTrace.assign(prepared.causalTrace.data, prepared.causalTrace.data + prepared.causalTrace.size);
      if (prepared.preparedEvidence.size >= 192)
        std::copy_n(prepared.preparedEvidence.data + 160, moduleHash.size(), moduleHash.begin());
    }
  };
  // These values own their bytes. No prepared/shared GPU view escapes staging;
  // releasing the device means transfer to this frame, not transport success.
  std::optional<ResidentDiagnostics> residentDiagnostics;
  bool residentFusionExecuted = false;
  bool residentTemporalExecuted = false;
  std::string temporalDevice;
  TrackerFrameDiagnostics trackerDiagnostics;
  double trackerMinimumSnrDb = 0;
  bool trackerMinimumSnrOverridden = false;
  AccelerationStatus acceleration;
  AccelerationStatus clutterAcceleration;
  struct ClutterCancellationMetrics {
    bool available = false;
    bool referenceAvailable = false;
    double ccrDb = 0;
    double prePowerDb = 0;
    double postPowerDb = 0;
    double referencePowerDb = 0;
    double directPathIsolationDb = 0;
    uint32_t channelCount = 0;
  };
  ClutterCancellationMetrics clutterMetrics;
  std::optional<clutter::SlidingEcaMetrics> slidingEcaMetrics;
  bool clutterGpuExecuted = false;
  bool clutterCpuExecuted = true;
  bool ambiguityGpuExecuted = false;
  bool ambiguityCpuExecuted = true;
  std::vector<integration::MultiChannelCoherentCombiner::SubthresholdCandidate> coLocatedCoherentDetections;
  std::vector<integration::MultiChannelCoherentCombiner::SubthresholdCandidate> subthresholdCoherentCandidates;
  uint64_t coherentSearchSpaceCells = 0;
  // True when multi-channel coherent snapshots came from per-cell max-power
  // spatial beam selection rather than a fixed physical beam projection.
  // Exact F-distribution null calibration does not apply to per-cell winner
  // selected beams (Astra #11).
  bool coherentInputSelectedBeamNotExactF = false;
  // Pre-CAF external RFI gate telemetry forwarded into MultiChannelCoherentCombiner::LaneFrame.
  bool coherentExternalRfiFlagAvailable = false;
  bool coherentExternalRfiCensored = false;
};

// Resident publication can own private detector/tracker bytes without host
// objects. Preserve its acknowledged temporal state independently of that
// optional handoff; empty host placeholders are never exact parity evidence.
inline Products takeResidentHostProducts(RadarFrame& frame)
{
  Products result;
  result.integration = std::move(frame.detectorIntegration);
  result.detections = std::move(frame.detections);
  return result;
}

// Synchronous read-only native CAF view; pointers are valid only during the
// observer call, before temporal processing; channel phase remains intact.
// The fused amplitude is the canonical fallback, never a reconstructed sum.
struct NativeCafView : NativeCafIdentity {
  std::vector<const Map<std::complex<double>>*> maps;
  const Map<std::complex<double>>* fused = nullptr;
  // Available only when the canonical fusion implementation retained its
  // winning phasor in the same selection loop. Never reconstruct from power.
  const Map<std::complex<double>>* selectedComplex = nullptr;
  std::vector<uint32_t> beamIds; // Actual canonical selected beams, 1-based; empty for noncoherent fusion.
  std::vector<std::complex<double>> referenceWeights;
  std::vector<std::complex<double>> referenceCovariance;
  // Set only by the offline resident selected-beam adapter.  In this one
  // route maps is intentionally empty: selectedComplex, beamIds and fused
  // are the exact winner/fallback inputs and the reader must not recover or
  // substitute per-channel CAFs.
  bool selectedProjectionOnly = false;
};
using NativeCafObserver = std::function<void(const NativeCafView&)>;

// Identity of the captured batch used for live evidence and publication. No
// external truth enters the radar; timestamp matches its native frame product.
struct LiveTemporalIdentity {
  uint64_t timestampMs = 0, captureEpoch = 0;
  bool samplePositionAvailable = false;
  std::vector<double> inputGainDb;
  uint64_t publicationSequence = 0;
  // Monotonic input progress, separate from the publication/event timestamp.
  std::optional<uint64_t> signalTimestampMs;
  // Authenticated raw capture CPI, not the decimated output-sample grid.
  // Kept optional for standalone canonical-signal consumers without capture.
  std::optional<std::array<uint64_t, 2>> captureSamples;
  std::shared_ptr<const LiveAcquisitionIdentity> liveAcquisition;
};

// Resolved PFA budget shares across ordinary per-cell detection, continuation
// cohorts, co-located partner cues, and cross-tower 3D search-gate cues.
//
// Scope note: `ordinary` scales the per-cell ordinary CFAR PFA (applied via
// `detectorPfaScale`), whereas `primaryContinuation`, `colocatedCue`, and
// `crossTower3dCue` are per-cohort / per-reference-group family allocations
// (each Bonferroni/union-bound divided across its planned trials). All shares
// are resolved once so their declared sum never exceeds 1.0.
struct MultiIlluminatorPfaShares {
  double ordinary = 1.0;
  double continuationTotal = 0.0;
  double primaryContinuation = 0.0;
  double colocatedCue = 0.0;
  double crossTower3dCue = 0.0;
  // Multiplier applied to nominal config.pfa when configuring the lane detector.
  // When causalV2Enabled is true, the underlying detector internally multiplies
  // its configured PFA by ordinaryFraction (0.75), so detectorPfaScale pre-scales
  // by ordinary / 0.75 to achieve effective ordinary cell PFA == ordinary * pfa.
  double detectorPfaScale = 1.0;

  double totalDeclaredFraction() const noexcept {
    const double singleLaneCont =
      (primaryContinuation == 0.0 && colocatedCue == 0.0) ? continuationTotal : 0.0;
    return ordinary + primaryContinuation + colocatedCue + singleLaneCont + crossTower3dCue;
  }
};

inline MultiIlluminatorPfaShares resolveMultiIlluminatorPfaShares(
  bool causalV2Enabled,
  bool hybridEnabled,
  bool hasColocatedCueing,
  bool has3dCueing,
  double configured3dFraction) noexcept
{
  MultiIlluminatorPfaShares s;
  const double raw3d = std::isfinite(configured3dFraction) ? configured3dFraction : 0.0;
  s.crossTower3dCue = has3dCueing ? std::clamp(raw3d, 0.0, 0.20) : 0.0;
  s.continuationTotal = (hybridEnabled || causalV2Enabled)
    ? integration::CausalContinuationCohort::continuationFraction
    : 0.0;
  s.primaryContinuation = hybridEnabled
    ? (hasColocatedCueing ? 0.20 : integration::CausalContinuationCohort::continuationFraction)
    : 0.0;
  s.colocatedCue = (hybridEnabled && hasColocatedCueing) ? 0.05 : 0.0;
  s.ordinary = std::max(0.05, 1.0 - s.continuationTotal - s.crossTower3dCue);
  s.detectorPfaScale = causalV2Enabled
    ? (s.ordinary / integration::CausalContinuationCohort::ordinaryFraction)
    : s.ordinary;
  return s;
}

// Build canonical multi-CPI evidence for a cue detection covering [seq - totalDepth + 1 .. seq].
Detection::Evidence makeCueEvidence(uint64_t epoch, uint64_t seq, uint32_t totalDepth);

// Build truthful multi-CPI evidence strictly from actual active contributing
// sequences (newest-first, strictly descending). Requires hasAgeZeroSupport==true
// and contributingDepth>=1 with contributingSequences[0]==curSeq; never fabricates
// censored frames or grants fresh measurement credit when age 0 was censored.
std::optional<Detection::Evidence> makeContributingEvidence(
  uint64_t epoch, uint64_t curSeq, uint32_t nominalDepth,
  bool hasAgeZeroSupport, uint32_t contributingDepth,
  const std::array<uint64_t, 8>& contributingSequences);

// Shared causal continuation seed selection & cohort reservation matching replay
// and single-lane CausalContinuationCohort (credited, measured, ordinary-source
// tracks with current-epoch/sequence freshness; excludes COASTING & coherent-only).
struct ContinuationSeedPlan {
  std::vector<Tracker::ContinuationSeed> seeds;
  std::shared_ptr<integration::CausalContinuationCohort> cohort;
};

ContinuationSeedPlan planCausalContinuationCohort(
  Tracker& tracker,
  uint64_t curEpoch,
  uint64_t curSeq,
  uint64_t spanSamples,
  uint64_t hopSamples,
  double familyPfa);

// Shared duplicate-cue merge tolerances between live RadarBank::injectCueDetections
// and offline MultiIlluminatorCausalHybridEval replay.
inline constexpr double kCueDuplicateDelayTolBins = 2.0;
inline constexpr double kCueDuplicateDopplerTolBins = 3.0;
inline constexpr double kCueDuplicateDefaultDopplerTolHz = 6.0;

inline double resolveCueDuplicateDopplerTolHz(double dopStepHz) noexcept
{
  return (std::isfinite(dopStepHz) && dopStepHz > 0.0)
    ? (kCueDuplicateDopplerTolBins * dopStepHz)
    : kCueDuplicateDefaultDopplerTolHz;
}

inline bool isCueDuplicateOfDetection(
  double existingDelayBins, double existingDopplerHz,
  double cueDelayBins, double cueDopplerHz,
  double dopStepHz = 0.0) noexcept
{
  const double dopTolHz = resolveCueDuplicateDopplerTolHz(dopStepHz);
  return std::abs(existingDelayBins - cueDelayBins) <= kCueDuplicateDelayTolBins &&
         std::abs(existingDopplerHz - cueDopplerHz) <= dopTolHz;
}

// Nominal future 3D cue scheduling cadence. Never treats a transient dropped-CPI
// inter-frame gap (latestHopSamples > spanSamples) as the future CPI cadence.
struct Future3dCueSchedule {
  uint64_t nominalHopSamples = 0;
  uint64_t freshCpis = 1;
  uint64_t dueOffsetCpis = 0;
  double leadSec = 0.0;
};

inline Future3dCueSchedule resolveFuture3dCueSchedule(
  uint64_t spanSamples,
  uint64_t latestHopSamples,
  uint32_t captureRateHz,
  double cpiSeconds,
  uint32_t hybTotalDepth) noexcept
{
  Future3dCueSchedule out;
  const double rawCfg = (std::isfinite(cpiSeconds) && cpiSeconds > 0.0 && captureRateHz > 0u)
    ? (cpiSeconds * double(captureRateHz)) : 0.0;
  const uint64_t configuredHop = (std::isfinite(rawCfg) && rawCfg >= 1.0)
    ? uint64_t(std::llround(rawCfg)) : 0u;
  const uint64_t nominalCadence = (configuredHop > 0u && configuredHop <= spanSamples)
    ? configuredHop : spanSamples;
  out.nominalHopSamples =
    (latestHopSamples > 0u && latestHopSamples <= spanSamples)
      ? latestHopSamples : nominalCadence;
  out.freshCpis = out.nominalHopSamples
    ? (spanSamples / out.nominalHopSamples + uint64_t((spanSamples % out.nominalHopSamples) != 0u))
    : 1u;
  out.dueOffsetCpis = out.freshCpis + uint64_t(hybTotalDepth) - 1u;
  const double hopSec = (captureRateHz > 0u)
    ? (double(out.nominalHopSamples) / double(captureRateHz)) : 0.0;
  out.leadSec = double(out.dueOffsetCpis) * hopSec;
  return out;
}

// Strictly pre-CAF, non-CUT external RFI / quality monitor for multi-channel
// coherent CPI censoring. Consumes ONLY time-domain pre-CAF surveillance input
// power and pre-CAF ATSC remodulation lock/MER telemetry (zero CAF CUT or
// training-cell reads).
class PreCafExternalRfiMonitor
{
public:
  static constexpr std::size_t kHistoryCapacity = 8u;
  static constexpr std::size_t kMinimumBaselineCpis = 3u;
  static constexpr double kDefaultPowerSpikeRatio = 6.0;
  static constexpr uint32_t kSustainedStepConfirmCpis = 3u;
  static constexpr double kAtscMinHoldMerDb = 11.5;

  struct Telemetry
  {
    bool hasPrePower = false;
    double prePowerLinear = 0.0;
    bool atscRemodRequested = false;
    bool atscRemodObserved = false;
    bool atscRemodApplied = false;
    bool atscRemodLocked = false;
    double atscRemodMerDb = 0.0;
  };

  struct Decision
  {
    bool hasExternalRfiFlag = false;
    bool externalRfiCensored = false;
  };

  void reset() noexcept
  {
    cleanPrePowerHistory_.clear();
    consecutivePowerSpikes_ = 0u;
    everAtscRemodLocked_ = false;
  }

  Decision observe(const Telemetry& t, double spikeRatio = kDefaultPowerSpikeRatio)
  {
    Decision out;
    const bool validPower = t.hasPrePower && std::isfinite(t.prePowerLinear) && t.prePowerLinear > 1e-30;
    const bool validAtsc = t.atscRemodRequested && t.atscRemodObserved;
    if (!validPower && !validAtsc) return out;

    bool powerCensored = false;
    if (validPower) {
      if (cleanPrePowerHistory_.size() >= kMinimumBaselineCpis &&
          std::isfinite(spikeRatio) && spikeRatio > 1.0) {
        std::array<double, kHistoryCapacity> sorted{};
        const std::size_t n = cleanPrePowerHistory_.size();
        for (std::size_t i = 0; i < n; ++i) sorted[i] = cleanPrePowerHistory_[i];
        const auto mid = sorted.begin() + std::ptrdiff_t(n / 2u);
        std::nth_element(sorted.begin(), mid, sorted.begin() + std::ptrdiff_t(n));
        const double baselineMed = *mid;
        if (baselineMed > 1e-30 && t.prePowerLinear > baselineMed * spikeRatio) {
          ++consecutivePowerSpikes_;
          if (consecutivePowerSpikes_ > kSustainedStepConfirmCpis) {
            // Sustained gain/power shift confirmed: admit new regime and reset
            // baseline so the monitor never censors indefinitely.
            cleanPrePowerHistory_.clear();
            consecutivePowerSpikes_ = 0u;
            powerCensored = false;
          } else {
            powerCensored = true;
          }
        } else {
          consecutivePowerSpikes_ = 0u;
        }
      } else {
        consecutivePowerSpikes_ = 0u;
      }

      if (!powerCensored) {
        if (cleanPrePowerHistory_.size() >= kHistoryCapacity)
          cleanPrePowerHistory_.pop_front();
        cleanPrePowerHistory_.push_back(t.prePowerLinear);
      }
    }

    bool atscDropout = false;
    if (validAtsc) {
      if (t.atscRemodApplied && t.atscRemodLocked) {
        everAtscRemodLocked_ = true;
      } else if (everAtscRemodLocked_) {
        const bool lowMer = std::isfinite(t.atscRemodMerDb) &&
          t.atscRemodMerDb > 0.0 && t.atscRemodMerDb < kAtscMinHoldMerDb;
        if (!t.atscRemodApplied || lowMer) {
          atscDropout = true;
        }
      }
    }

    // Only assert complete external RFI monitoring when pre-CAF surveillance power
    // telemetry is actually present OR an ATSC remodulation dropout triggered.
    // Without pre-CAF power (e.g., legacy v1 cafcache), a still-locked ATSC demod
    // cannot observe surveillance-channel RFI bursts on its own.
    if (validPower || atscDropout) {
      out.hasExternalRfiFlag = true;
      out.externalRfiCensored = powerCensored || atscDropout;
    }
    return out;
  }

private:
  std::deque<double> cleanPrePowerHistory_;
  uint32_t consecutivePowerSpikes_ = 0u;
  bool everAtscRemodLocked_ = false;
};

// Additively inject accepted cue detections into a RadarFrame before tracking,
// preserving exact per-detection evidence lineage even when ordinary detections are empty.
void injectCueDetections(
  RadarFrame& frame, uint64_t curEpoch, uint64_t curSeq,
  const std::vector<std::tuple<double, double, double, Detection::Evidence>>& cues);

// One adaptive context per canonical signal. Ingress adapters assemble exact
// coherent blocks; normal processing uses RadarPipeline regardless of origin.
// The object owns no receiver, channelizer or publication transport.
class RadarBank
{
public:
  RadarBank(uint32_t captureRateHz, std::size_t channelCount,
    const std::vector<iq::SignalDefinition>& illuminators,
    RadarConfig config, Acceleration::BackendFactory backendFactory = {});
  ~RadarBank();

  // Complete lane DSP qualification without capturing or publishing samples.
  // Must be called before process(); a repeated pre-input call is harmless.
  void prepareStartup();
  bool tryBindAutomaticInputRoles(const std::vector<iq::SignalDefinition>& illuminators);
  // Install before input. Absent observers perform no allocation or copying.
  void setNativeCafObserver(NativeCafObserver observer);
  void setQualificationObserver(std::shared_ptr<qualification_observer::Observer> observer);

  std::vector<RadarFrame> process(
    std::vector<iq::SignalBlock> input,
    std::optional<LiveTemporalIdentity> liveIdentity = std::nullopt);
  // One owned product CPI may remain per lane. The next frontend overlaps it;
  // temporal/detector/tracker products remain ordered per lane. drain() completes EOF.
  std::vector<RadarFrame> processPipelined(
    std::vector<iq::SignalBlock> input,
    std::optional<LiveTemporalIdentity> liveIdentity = std::nullopt);
  std::vector<RadarFrame> drain();
  std::vector<uint64_t> pendingPublicationSequences() const;
  // Snapshot after process() returns. Counters include rejected CPIs, which do
  // not produce RadarFrame objects and therefore cannot be inferred from the
  // aggregate acceleration status.
  std::vector<LaneHealthStatus> laneHealth() const;
  // Exact host-owned renewed qualification attempts; survives input resets.
  uint64_t requalificationCount() const noexcept;
  // Wall-clock duration (ms) of the most recent multi-channel coherent (MCC) step.
  double lastMccMs() const noexcept { return lastMccMs_; }
  // Read-only diagnostics for multi-channel coherent combiner groups.
  struct Pending3dCueSummary {
    uint64_t captureEpoch = 0;
    uint64_t frozenEndSample = 0;
    uint64_t dueSequence = 0;
    double centerExcessKm = 0.0;
    double centerRangeRateKmS = 0.0;
    double gateDelayHalfKm = 0.0;
    double gateDopplerHalfHz = 0.0;
  };
  std::vector<uint32_t> combinerAvailableCpis() const;
  std::vector<std::size_t> pending3dCueCounts() const;
  std::vector<std::vector<Pending3dCueSummary>> pending3dCues() const;
  bool crossTower3dCueingActive() const noexcept { return crossTower3dCueingActive_; }
  // Concise single-line MCC configuration receipt (no coordinates). Empty when MCC is disabled.
  std::string mccConfigReceipt() const;
  // Live ingress may retain the receiver's native FP32 representation when
  // every direct consumer has a qualified resident frontend. Receiver and OS
  // identity are deliberately absent from this capability query.
  bool prefersNativeFloatCapture() const;
  void reset();

private:
  struct Context;
  struct CompletedProduct;
  std::vector<RadarFrame> processImpl(std::vector<iq::SignalBlock> input,
    std::optional<LiveTemporalIdentity> liveIdentity, bool deferProducts);
  std::vector<RadarFrame> finalizeCompletedProducts(
    std::vector<std::vector<CompletedProduct>>& perContext);
  uint32_t captureRateHz_ = 0;
  std::size_t channelCount_ = 0;
  const RadarConfig config_;
  // Executors must outlive contexts_ so GPU workers spawned on executor threads
  // shut down cleanly via Op::quit before worker threads exit (Linux PDEATHSIG).
  std::unique_ptr<utility::FixedExecutor> executor_;
  std::unique_ptr<utility::FixedExecutor> productExecutor_;
  std::unique_ptr<utility::FixedExecutor> mccExecutor_;
  std::vector<std::unique_ptr<Context>> contexts_;
  struct CoLocatedCombinerGroup;
  std::vector<CoLocatedCombinerGroup> coLocatedCombiners_;
  integration::ConfirmedMultisiteCueTracker multisiteCueTracker_;
  bool multiChannelInputEligible_ = false;
  bool crossTower3dCueingActive_ = false;
  double crossTower3dPfaFraction_ = 0.0;
  uint64_t lastMultisiteTimestampMs_ = 0;
  struct CachedExternalBearing
  {
    integration::ConfirmedMultisiteCueTracker::BearingObs obs;
    uint64_t acquisitionTimestampMs = 0;
  };
  int64_t lastExternalBearingMtimeNs_ = 0;
  std::vector<CachedExternalBearing> cachedExternalBearings_;
  uint64_t cueStatsCpis_ = 0;
  uint64_t cueStatsExtBearingsRead_ = 0;
  uint64_t cueStatsTracks3d_ = 0;
  uint64_t cueStatsTracks2tBearing_ = 0;
  uint64_t cueStatsTracks2tTma_ = 0;
  uint64_t cueStatsGates3d_ = 0;
  uint64_t cueStatsGates2tBearing_ = 0;
  uint64_t cueStatsGates2tTma_ = 0;
  bool cueStatsFirstTwoTowerLogged_ = false;
  bool startupPrepared_ = false;
  bool overlapLogged_ = false;
  bool inputStarted_ = false;
  double lastMccMs_ = 0.0;
};

} // namespace blah2::pipeline

#endif
