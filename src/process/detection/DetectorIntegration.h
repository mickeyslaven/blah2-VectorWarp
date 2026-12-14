#pragma once

#include "process/integration/TemporalEvidence.h"
#include "process/integration/CoherentPathEvidence.h"
#include "process/detection/CfarDetector1D.h"
#include "process/detection/CoherentCfarUnion.h"
#include "process/detection/Centroid.h"
#include "process/detection/Interpolate.h"
#include "process/tracker/Tracker.h"
#include "process/tracker/SignalProgressClock.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include <optional>
#include <cstdio>
#include <chrono>
#include <deque>
#include <exception>
#include <map>
#include <functional>
#include <initializer_list>
#include <string>

namespace blah2::detection {

using tracker_clock::signalTimeMilliseconds;
using tracker_clock::SignalProgressClock;

struct IntegrationBudget { uint64_t workingBytes, pathSamples; };
// A coherent bank is normalized by sqrt(L), so fixed-phase complex Gaussian
// noise remains a one-sample exponential-power statistic. Replay research
// charges every depth, motion and residual-phase trial separately.
// Observation policies preserve primary power decisions. The explicit offline
// publication policy reserves half the PFA for all fixed hypotheses. Native
// geometry may evaluate only explicitly reported radar-selected CUTs.
enum class CoherentResearchPolicy { integerObservationV4, fractionalObservationV1, fixedHypothesisPublicationV1, causalContinuationV2 };
inline const char* coherentResearchPolicyName(CoherentResearchPolicy policy) {
  switch (policy) {
    case CoherentResearchPolicy::integerObservationV4:
      return "coherent_observation_only_cut_matched_reinforcement_v4";
    case CoherentResearchPolicy::fractionalObservationV1:
      return "coherent_fractional_observation_only_cut_matched_reinforcement_research_v1";
    case CoherentResearchPolicy::fixedHypothesisPublicationV1:
      return "coherent_fixed_hypothesis_publication_research_v1";
    case CoherentResearchPolicy::causalContinuationV2:
      return "coherent_causal_measured_prior_hybrid_research_v2";
  }
  throw std::invalid_argument("Unknown phase-coherent research policy");
}
inline CoherentResearchPolicy parseCoherentResearchPolicy(const std::string& name) {
  for (const auto policy : {CoherentResearchPolicy::integerObservationV4,
      CoherentResearchPolicy::fractionalObservationV1, CoherentResearchPolicy::fixedHypothesisPublicationV1,
      CoherentResearchPolicy::causalContinuationV2})
    if (name == coherentResearchPolicyName(policy)) return policy;
  throw std::invalid_argument("Unknown phase-coherent research policy");
}
struct CoherentIntegrationConfig {
  // Versioned experimental policy; never fitted from prospective samples.
  static constexpr double dyadicMinimumCoherence = .8;
  bool enabled = false;
  // Observation composes with the existing causal policy and shared history;
  // it never selects or replaces detector/tracker behavior.
  bool dyadicExpiryObservation = false;
  // Resolved by the existing lane executor planner, not a receiver/site knob.
  // The immutable product plan binds its capacity tier, not transient idleness.
  uint32_t dyadicExecutorCapacity = 2;
  // Research CFAR must observe the complete null population. A positive
  // cellwise coherence gate would condition both CUTs and training cells and
  // invalidate the analytic threshold; pilot quality is gated independently.
  double minimumCoherence = 0, minimumPilotCoherence = .25;
  // Immutable provenance of the spatial divisor already applied to the
  // canonical power detector. This is resolved by ingress, never fitted from
  // coherent data or inferred from the physical beam count.
  double upstreamSpatialTrials = 1;
  bool refineDopplerPhase = true;
  CoherentResearchPolicy policy = CoherentResearchPolicy::integerObservationV4;
  // Set only by an artifact-bound offline replay request. Ordinary products
  // keep their canonical CPU owners; these pins describe the observer alone.
  bool requireGpuReduction = false;
  std::string gpuDevice, gpuProcessorSha256, gpuWorkerSha256, gpuModuleSha256,
    gpuDriverSha256, gpuSearchPolicy;
  uint32_t gpuDeadlineMs = 0;
};
inline double ordinaryPfaFraction(const CoherentIntegrationConfig& config) {
  return config.enabled && config.policy == CoherentResearchPolicy::causalContinuationV2 ?
    integration::CausalContinuationCohort::ordinaryFraction : 1.;
}
inline void validateCoherentResearchAdmission(const CoherentIntegrationConfig& config, bool offlineReplay,
    bool fullResidentGpu = false) {
  (void)coherentResearchPolicyName(config.policy);
  if (!std::isfinite(config.upstreamSpatialTrials) || config.upstreamSpatialTrials < 1 ||
      config.upstreamSpatialTrials > 360)
    throw std::invalid_argument("Coherent research requires explicit valid upstream spatial PFA provenance");
  if (config.enabled && !offlineReplay &&
      config.policy != CoherentResearchPolicy::causalContinuationV2 &&
      !(fullResidentGpu && config.policy == CoherentResearchPolicy::fixedHypothesisPublicationV1))
    throw std::invalid_argument("Live phase-coherent integration requires the measured-prior hybrid policy");
  if (config.dyadicExpiryObservation && (!config.enabled ||
      config.policy != CoherentResearchPolicy::causalContinuationV2))
    throw std::invalid_argument("Dyadic observation requires enabled causal continuation");
  if (config.dyadicExpiryObservation)
    (void)integration::CoherentPathEvidence::adaptiveDeadlineForCapacity(config.dyadicExecutorCapacity);
  if (config.enabled && (config.policy == CoherentResearchPolicy::fixedHypothesisPublicationV1 ||
      config.policy == CoherentResearchPolicy::causalContinuationV2) &&
      config.minimumCoherence != 0)
    throw std::invalid_argument("Fixed-hypothesis evaluation requires ungated CUT and training samples");
  if (config.requireGpuReduction) {
    const auto hash = [](const std::string& value) { return value.size() == 64 &&
      value.find_first_not_of("0123456789abcdef") == std::string::npos; };
    if (!config.enabled || !offlineReplay || config.gpuDevice.empty() || config.gpuDevice == "auto" ||
        config.gpuDevice.size() >= 96 || config.gpuDevice.find('\0') != std::string::npos ||
        !hash(config.gpuProcessorSha256) || !hash(config.gpuWorkerSha256) ||
        !hash(config.gpuModuleSha256) || !hash(config.gpuDriverSha256) ||
        !config.gpuDeadlineMs || config.gpuDeadlineMs > 30000 ||
        (config.gpuSearchPolicy != integration::CoherentPathEvidence::supportedGuidePolicy &&
         config.gpuSearchPolicy != "direct-full-motion-bank-v1"))
      throw std::invalid_argument("Coherent GPU replay requires complete immutable execution pins");
  }
}
struct CoherentIntegrationInput {
  const Map<std::complex<double>>* complex = nullptr;
  const std::vector<uint32_t>* beams = nullptr;
  std::optional<std::complex<double>> pilot;
  uint32_t captureSampleRateHz = 0;
  // For causal continuation this binds the source-only normalized direct-path
  // correlation recipe, physical anchor and reference conditioning. It cannot
  // certify an independently distributed null or a target-fitted phase.
  std::string referenceConditioningIdentity;
  // Array lanes retain the canonical per-element CAFs and the exact
  // calibrated beam bank for this CPI. These are consumed as one immutable
  // spatial snapshot; no external truth participates in projection choice.
  const std::vector<std::shared_ptr<Map<std::complex<double>>>>* channelMaps = nullptr;
  const integration::caf_ring_trial::imported::Proof* importedCaf = nullptr;
  const std::vector<std::complex<double>>* spatialWeights = nullptr;
  uint32_t spatialBeams = 0, spatialChannels = 0;
  // Immutable staged direct CAF, retained by causal history without flattening.
  std::shared_ptr<const Map<std::complex<double>>> complexOwner;
};
struct CoherentIntegrationMetrics {
  // One bounded readout from the existing NC8 pass; no additional CFAR scan,
  // dense coherent bank, queue, worker pool or detector/tracker consumer.
  static constexpr uint32_t dyadicMaximumReadouts = 32;
  static constexpr uint32_t dyadicSupportDeadlineMs = 20;
  static constexpr const char* dyadicSelectionPolicy = "nc8-shared-support-top32-cfar-ratio-fixed-motion-beam-adaptive-frequency16-v3";
  static constexpr const char* dyadicSupportPolicy = "same-history-fixed-nc8-motion-physical-beam-complete-range-stencil-v1";
  bool dyadicEnabled = false;
  const char* dyadicReason = "disabled";
  double dyadicProcessingMs = 0;
  double dyadicSupportProcessingMs = 0;
  uint32_t dyadicSupportExecutorWorkers = 0, dyadicReadoutExecutorWorkers = 0;
  uint32_t dyadicPlannedExecutorCapacity = 2, dyadicReadoutDeadlineMs = 0;
  bool dyadicReadoutComplete = false;
  const char* dyadicSupportReason = "warmup";
  bool dyadicSupportComplete = false;
  std::vector<uint8_t> dyadicObservationMask;
  uint64_t dyadicSupportEligibleCells = 0, dyadicEligibleCfarCells = 0, dyadicSupportWorkBound = 0;
  std::vector<CfarDetector1D::Observation> dyadicCuts;
  std::vector<integration::CoherentPathEvidence::AdaptiveResult> dyadic;
  std::vector<const char*> dyadicCutStatus;
  integration::EvidenceLineage dyadicSelectionWindow;
  uint64_t dyadicEvaluatedCells = 0, dyadicHistoryBytes = 0, dyadicProjectionWorkBound = 0;
  uint32_t dyadicSampleRateHz = 0;
  std::string dyadicConditioningIdentity;
  using CausalCohort = integration::CausalContinuationCohort;
  // Set by the canonical product owner; direct numerical fixtures are offline.
  bool offlineReplay = true;
  std::shared_ptr<const CausalCohort> causalFrozenCohort;
  static constexpr uint32_t causalMaximumPriorJobs = 32 * 3;
  static constexpr uint32_t causalEndpointModels = Tracker::maximumContinuationAlternatives;
  static constexpr uint32_t causalEndpointCapacity = causalMaximumPriorJobs * causalEndpointModels;
  // One frame of terminal diagnostics only. Contiguous raw CPI admission has
  // H=1: at most 32 identities x 2 endpoints x (2+4+8) pending tokens.
  static constexpr uint32_t causalCancellationCapacity = 32 * causalEndpointModels * (2+4+8);
  // Full native finite-DFT charges must admit bounded deep apertures and
  // co-maturing tokens. The endpoint cap and shared two-worker pool still
  // bound queued and concurrent work; over-capacity batches fail as a whole.
  static constexpr uint64_t causalProjectionWorkCapacity = uint64_t(1) << 23;
  static constexpr uint64_t causalPriorWorkCapacity = uint64_t(1) << 23;
  static constexpr uint32_t causalMaximumScaledChannels = 8;
  static constexpr uint64_t causalProjectionWorkCapacityForChannels(uint32_t channels) noexcept {
    const uint64_t effective = channels > 1 ? uint64_t(channels) : uint64_t(1);
    const uint64_t capped = effective > causalMaximumScaledChannels ? uint64_t(causalMaximumScaledChannels) : effective;
    // Projection strip work scales with (channels + 1) relative to single-channel (2).
    return (causalProjectionWorkCapacity * (capped + 1)) / 2;
  }
  static constexpr uint64_t causalPriorWorkCapacityForChannels(uint32_t channels) noexcept {
    const uint64_t effective = channels > 1 ? uint64_t(channels) : uint64_t(1);
    const uint64_t capped = effective > causalMaximumScaledChannels ? uint64_t(causalMaximumScaledChannels) : effective;
    // Prior selection work scales with spatial channels alongside projection capacity.
    return (causalPriorWorkCapacity * (capped + 1)) / 2;
  }
  static constexpr uint32_t causalWorkers = 2;
  static uint64_t causalPendingCapacity(uint64_t span, uint64_t hop) {
    if (!span || !hop) return 0;
    const uint64_t firstFreshHop = span / hop + uint64_t(span % hop != 0);
    // 32 identities x 2 models x sum(H + depth - 1), depths={2,4,8}.
    constexpr uint64_t perDepth = 32 * causalEndpointModels;
    if (firstFreshHop > (UINT64_MAX / perDepth - 11) / 3) return 0;
    return perDepth * (3 * firstFreshHop + 11);
  }
  struct CandidateFate {
    uint32_t row = 0, column = 0, competingBank = 0, beam = 0;
    double delay = 0, doppler = 0, power = 0, threshold = 0, ratio = 0;
    double finalDelay = 0, finalDoppler = 0;
    bool overlap = false;
    const char* fate = "cfar_rejected";
  };
  std::array<integration::CoherentPathEvidence::Bank, 3> banks;
  uint64_t declaredCoherentTrials = 0, declaredNoncoherentTrials = 0;
  double processingMs = 0, pilotCoherence = 0;
  std::array<uint64_t, 3> evaluatedCells{}, acceptedCells{};
  std::array<double, 3> maximumCutToThreshold{};
  std::array<uint64_t, 3> publishedDetections{};
  std::array<uint64_t, 3> publicationKeyRejected{}, publicationCentroidRejected{}, publicationPowerOverlapRejected{};
  std::array<uint64_t, 3> reinforcedCurrentDetections{};
  std::array<std::vector<CfarDetector1D::Training>, 3> matchedTraining;
  std::array<std::vector<uint8_t>, 3> matchedValid;
  std::array<uint64_t, 3> rankedCells{}, matchedCandidates{}, matchedSamples{}, matchedWorkBound{};
  std::array<double, 3> matchedMilliseconds{};
  std::array<std::vector<CandidateFate>, 3> candidateFates;
  std::optional<CoherentCfarUnion::Result> publication;
  struct CausalMeasurement {
    std::string trackId;
    uint64_t frozenSequence = 0, cell = 0;
    Detection::Evidence evidence;
    uint32_t spatial = 0, endpointModel = 0;
    double delay = 0, doppler = 0, snr = 0;
    std::shared_ptr<const CausalCohort> cohort;
    double residualDopplerRate = 0, residualFrequencyShift = 0;
    const char* fate = "tracker_outcome_unavailable";
  };
  std::vector<CausalMeasurement> causalMeasurements;
  std::vector<TrackerConsumedContinuation> causalConsumed;
  // Candidate fates are assigned after the canonical tracker has had first
  // refusal.  A coherent endpoint which passes its frozen threshold is not a
  // recovery when the ordinary detector already measured that track, and an
  // unselected endpoint alternative must not be reported as a tracker loss.
  bool causalReady = false;
  uint64_t causalOrdinaryPreferred = 0, causalAlternateNotSelected = 0;
  uint64_t causalTrackerGateRejected = 0, causalTrackUnavailable = 0;
  Tracker::ContinuationSeedDiagnostics causalSeedDiagnostics;
  uint64_t causalSeedLineageRejected = 0, causalSeedIdentityRejected = 0;
  struct CausalObservation {
    std::string trackId;
    uint64_t frozenSequence = 0, frozenEndSample = 0;
    integration::EvidenceLineage support;
    uint64_t cell = 0;
    double power = 0, trainingSum = 0, fullAuditThreshold = 0, frozenTestThreshold = 0;
    uint32_t trainingCount = 0, endpointModel = 0;
    std::shared_ptr<const CausalCohort> cohort;
    double residualDopplerRate = 0, residualFrequencyShift = 0;
    struct PatchPeak {
      double power = 0;
      int delayOffset = 0, dopplerOffset = 0;
      uint32_t samples = 0;
    };
    PatchPeak patchPeak{}, localPeak{};
    // Read the existing cross only (<=511 samples), never project a new
    // hypothesis or feed its maximum back into admission. Neighboring CUTs
    // lack their own matched training, so these are not CFAR decisions.
    void inspectPatch(const integration::CoherentPathEvidence::FixedMap& fixed,
        uint32_t row, uint32_t column) {
      patchPeak = localPeak = {power, 0, 0, 0}; // Center wins exact ties.
      const auto visit = [&](uint32_t atRow, uint32_t atColumn) {
        if (!fixed.valid[uint64_t(atRow) * fixed.map->cols() + atColumn]) return;
        const double value = std::norm(fixed.map->data[atRow][atColumn]);
        if (!std::isfinite(value)) return;
        const int dc = int(atColumn) - int(column), dr = int(atRow) - int(row);
        const auto update = [&](PatchPeak& peak) {
          ++peak.samples;
          if (value > peak.power) { peak.power = value; peak.delayOffset = dc; peak.dopplerOffset = dr; }
        };
        update(patchPeak);
        if (std::abs(dc) <= 2 && std::abs(dr) <= 1) update(localPeak);
      };
      for (uint32_t atColumn = 0; atColumn < fixed.map->cols(); ++atColumn) visit(row, atColumn);
      for (uint32_t atRow = 0; atRow < fixed.map->rows(); ++atRow)
        if (atRow != row) visit(atRow, column);
    }
  };
  std::vector<CausalObservation> causalObservations;
  struct CausalExclusion {
    std::string trackId;
    uint64_t epoch=0, frozenSequence=0, dueSequence=0, cell=0;
    uint32_t depth=0, endpointModel=0;
    const char* reason="causal_disposition_unavailable";
    bool attempted=false;
  };
  std::vector<CausalExclusion> causalDueExclusions, causalCancelledTokens;
  uint64_t causalDue=0, causalDueExclusionsOmitted=0, causalCancelled=0, causalCancelledOmitted=0;
  struct CausalIssuance {
    std::string trackId;
    integration::EvidenceLineage prior;
    uint64_t sourceCell = 0, futureCell = 0, hypothesis = 0, dueSequence = 0;
    uint32_t beam = 0, phase = 0, endpointModel = 0;
    double delay = 0, doppler = 0;
    std::shared_ptr<const CausalCohort> cohort;
    double residualDopplerRate = 0, residualFrequencyShift = 0;
  };
  std::vector<CausalIssuance> causalIssuances;
  struct CausalPriorRefusal {
    std::string trackId, reason, detail;
    uint64_t sourceCell = 0, futureCell = 0;
    uint32_t depth = 0, beam = 0, evaluatedPhases = 0, validPhaseCuts = 0;
    integration::EvidenceMotion motion;
  };
  std::vector<CausalPriorRefusal> causalPriorRefusals; // At most one record per reserved identity/depth (<=96).
  uint64_t causalFrozen = 0, causalEvaluated = 0, causalAccepted = 0, causalRefused = 0;
  void excludeDue(CausalExclusion token) {
    ++causalRefused;
    if(causalDueExclusions.size()<causalEndpointCapacity)causalDueExclusions.push_back(std::move(token));
    else ++causalDueExclusionsOmitted;
  }
  void cancelToken(CausalExclusion token) {
    ++causalCancelled;
    if(causalCancelledTokens.size()<causalCancellationCapacity)causalCancelledTokens.push_back(std::move(token));
    else ++causalCancelledOmitted;
  }
  bool dueDispositionComplete() const {
    uint64_t attempted=0;
    for(const auto& token:causalDueExclusions)attempted+=token.attempted;
    return !causalDueExclusionsOmitted&&!causalCancelledOmitted&&
      causalRefused==causalDueExclusions.size()&&causalCancelled==causalCancelledTokens.size()&&
      causalDue==causalObservations.size()+causalDueExclusions.size()&&
      causalEvaluated==causalObservations.size()+attempted;
  }
  uint64_t causalPendingTrialCapacity = 0;
  std::array<uint32_t, 3> causalIssuedByDepth{};
  std::array<uint32_t, 3> causalIssuedIdentitiesByDepth{};
  uint64_t causalChargedTrials = 0, causalFullFamilyAuditTrials = 0, causalWorkBound = 0;
  uint64_t causalWorkCapacity = causalProjectionWorkCapacity;
  uint64_t causalPriorSelectionWorkCapacity = causalPriorWorkCapacity;
  uint64_t causalEndpointPlannedTrials = 0;
  double causalEndpointPlannedPfa = 0;
  uint64_t causalHistoryBytes = 0, causalPriorCells = 0, causalPriorPhaseTrials = 0, causalPriorWorkBound = 0;
  uint64_t causalPriorEvaluatedPhases = 0, causalPriorValidPhaseCuts = 0;
  uint64_t causalPriorMotionTrials = 0, causalPriorEvaluatedMotions = 0,
    causalPriorSupportedMotions = 0, causalPriorReselectedMotions = 0;
  uint64_t causalPriorEndpointPreviewTrials = 0, causalPriorEvaluatedEndpointPreviews = 0;
  bool causalCapacityExhausted = false;
  uint64_t causalWorkCapacityExceededFrames = 0, causalPriorWorkCapacityExceededFrames = 0;
  double nominalPfa = 0, upstreamSpatialTrials = 1;
  bool coherentHistoryReset = false;
  const char* coherentResetReason = "none";
  const char* reason = "phase_unavailable";
  CoherentResearchPolicy policy = CoherentResearchPolicy::integerObservationV4;
};
// Admission and execution share native map dimensions, never display decimation.
inline IntegrationBudget temporalIntegrationBudget(uint32_t rows, uint32_t columns,
    uint32_t maximumCpis, uint32_t motionBins) {
  if (maximumCpis != 2 && maximumCpis != 4 && maximumCpis != 8)
    throw std::invalid_argument("Temporal detector depth must be two, four or eight CPIs");
  const auto motion = track_before_detect::decodeMotionBins(motionBins);
  if (maximumCpis == 2 && motionBins > 1)
    throw std::invalid_argument("Two-CPI integration motion must be zero or one bin");
  const uint64_t cells = uint64_t(rows) * columns;
  if (!cells || cells > (1ULL << 20))
    throw std::invalid_argument("Temporal detector exceeds the 1048576-cell CPU contract");
  const uint64_t powerBanks = maximumCpis == 8 ? 4 : maximumCpis == 4 ? 3 : 2;
  const uint64_t depths = maximumCpis == 8 ? 14 : maximumCpis == 4 ? 6 : 2;
  const IntegrationBudget budget{cells * (maximumCpis * 8 + 192 + powerBanks * 8 + (maximumCpis > 2 ? 16 : 0)),
    cells * (2 * motion.delay + 1) * (2 * motion.doppler + 1) * depths};
  if (budget.workingBytes > (256ULL << 20) || budget.pathSamples > (256ULL << 20))
    throw std::invalid_argument("Temporal detector exceeds its 256-MiB/268435456-path-sample contract; reduce explicit geometry or motion bounds");
  return budget;
}

struct IntegrationMetrics {
  uint32_t cpis = 1, motionBins = 0, availableCpis = 0;
  uint32_t delayMotionBins = 0, dopplerMotionBins = 0;
  double delayDriftPerHz = 0, processingMs = 0, ordinaryPfaFraction = 1;
  uint64_t workingBytesBound = 0, pathSamplesBound = 0;
  bool ready = false, historyReset = false;
  bool powerDetectorObserved = false;
  uint64_t powerDetectorPasses = 0, powerEvaluatedCells = 0, powerAcceptedCells = 0, powerNonfiniteCells = 0;
  uint64_t captureEpoch = 0;
  uint64_t firstInputSample = 0, endInputSample = 0;
  const char* rawSupportResetReason = "none";
  integration::EvidenceLineage window;
  const char* backend = "cpu";
  std::shared_ptr<integration::TemporalEvidence::Result> evidence;
  std::optional<integration::TemporalEvidence::PriorGuide> powerPrior;
  std::shared_ptr<CoherentIntegrationMetrics> coherent;
};

inline bool coherentFamilyAvailable(const CoherentIntegrationMetrics* metrics) {
  if (!metrics) return false;
  if (metrics->policy == CoherentResearchPolicy::causalContinuationV2) return false;
  if (metrics->policy == CoherentResearchPolicy::fixedHypothesisPublicationV1)
    return metrics->publication && metrics->publication->available;
  for (size_t index = 0; index < metrics->banks.size(); ++index) {
    const auto& bank = metrics->banks[index];
    const auto& valid = metrics->matchedValid[index];
    if (!bank.ready || !bank.map || valid.size() != bank.valid.size() ||
        metrics->matchedTraining[index].size() != valid.size()) continue;
    for (size_t cell = 0; cell < valid.size(); ++cell)
      if (valid[cell] && bank.valid[cell]) return true;
  }
  return false;
}

// Canonical CPI identity for every detector depth. Sample positions validate
// continuity; they are never substituted for the logical CPI sequence.
class DetectorEvidenceClock {
  uint64_t generation_ = 1, sequence_ = 0, captureEpoch_ = 0, firstSample_ = 0, nextSample_ = 0;
  bool positioned_ = false;
  const char* resetReason_ = "none";
public:
  const char* resetReason() const { return resetReason_; }
  void reset() {
    sequence_ = 0; positioned_ = false;
    if (++generation_ == 0) throw std::overflow_error("Detector evidence generation exhausted");
  }
  bool observe(uint64_t epoch, uint64_t first, uint64_t end, bool available, bool& changed,
      bool reuseDuplicate = false) {
    if (reuseDuplicate && available && positioned_ && epoch == captureEpoch_ &&
        first == firstSample_ && end == nextSample_) { changed = false; resetReason_="none"; return true; }
    resetReason_ = !available ? "raw_position_unavailable" : end <= first ? "raw_interval_invalid" :
      !positioned_ ? "none" : epoch != captureEpoch_ ? "capture_epoch_changed" :
      first < nextSample_ ? "raw_cpi_overlap" : first > nextSample_ ? "raw_cpi_gap" : "none";
    changed = !available || end <= first ||
      (positioned_ && (epoch != captureEpoch_ || first != nextSample_));
    if (changed) reset();
    if (!available || end <= first) return false;
    captureEpoch_ = epoch; firstSample_ = first; nextSample_ = end; positioned_ = true;
    if (sequence_ == UINT64_MAX) throw std::overflow_error("Detector evidence sequence exhausted");
    ++sequence_; return true;
  }
  Detection::Evidence current() const {
    Detection::Evidence result; result.epoch = generation_; result.newestSequence = sequence_;
    result.depth = sequence_ ? 1 : 0; result.sequences[0] = sequence_; return result;
  }
};

// The same power integration and Gamma-CFAR warm-up contract is used after
// CPU or portable-GPU CAFs, regardless of channelization or receiver. Capture
// intervals are half-open and expressed in original input sample units.
class DetectorIntegration {
  const uint32_t maximumCpis_, motionBins_;
  const track_before_detect::MotionBins motion_;
  const double delayDriftPerHz_;
  integration::TemporalEvidence evidence_;
  DetectorEvidenceClock clock_;
  uint64_t previousFirst_ = 0;
  std::deque<uint64_t> firstSamples_;
  CoherentIntegrationConfig coherentConfig_;
  std::unique_ptr<integration::CoherentPathEvidence> coherent_;
  std::unique_ptr<CoherentCfarUnion> publication_;
  std::string coherentConditioningIdentity_;
  bool coherentConditioningBound_ = false;
  struct CausalCandidate {
    std::string trackId;
    integration::CoherentPathEvidence::FrozenHypothesis frozen;
    uint32_t spatial, endpointModel, depth;
    // Private issuance token: never modified or refunded after cancellation.
    std::shared_ptr<const CoherentIntegrationMetrics::CausalCohort> cohort;
  };
  std::vector<CausalCandidate> causalCandidates_;
  uint64_t causalTimingEpoch_ = 0, causalSpan_ = 0, causalHop_ = 0;
  bool causalTimingFault_ = false;
  uint64_t causalWorkCapacityExceededFrames_ = 0, causalPriorWorkCapacityExceededFrames_ = 0;
  std::unique_ptr<utility::FixedExecutor> causalExecutor_;
  static bool shouldLogCapacityExhaustion(uint64_t count) noexcept {
    return count > 0 && (count & (count - 1)) == 0;
  }
public:
  const integration::TemporalEvidence& diagnosticEvidence() const noexcept { return evidence_; }
  // Two explicit prior models share canonical kinematics. The first protects
  // against a noisy acceleration estimate; neither model sees future samples.
  static std::array<Detection, CoherentIntegrationMetrics::causalEndpointModels>
      continuationPredictions(Tracker& tracker, const Tracker::ContinuationSeed& seed, double horizon) {
    const Detection current(seed.delay, seed.doppler, 0);
    return {tracker.predict(current, 0, horizon), tracker.predict(current, seed.acceleration, horizon)};
  }
  explicit DetectorIntegration(uint32_t motionBins)
    : DetectorIntegration(2, motionBins) {}
  DetectorIntegration(uint32_t maximumCpis, uint32_t motionBins,
      double delayDriftPerHz = 0, uint32_t beamCount = 0,
      uint32_t beamTolerance = UINT32_MAX,
      CoherentIntegrationConfig coherent = {},
      std::shared_ptr<integration::CoherentReduction::Backend> reduction = {},
      integration::EvidenceSourceDomain sourceDomain = {}, double heterodyneCenterHz = 0,
      uint32_t delaySampleRateHz = 0, uint64_t localDftPhaseOriginTwiceSamples = 0)
    : maximumCpis_(maximumCpis), motionBins_(motionBins),
      motion_(track_before_detect::decodeMotionBins(motionBins)),
      delayDriftPerHz_(motion_.fractionalDelay ? delayDriftPerHz : 0),
      evidence_({maximumCpis, motion_.delay, motion_.doppler, delayDriftPerHz_,
        beamCount, beamTolerance}), coherentConfig_(coherent) {
    if (maximumCpis == 2 && motionBins > 1)
      throw std::invalid_argument("Two-CPI integration motion must be zero or one bin");
    if (motion_.fractionalDelay && !(delayDriftPerHz_ < 0))
      throw std::invalid_argument("Fractional temporal integration requires sample/carrier geometry");
    if (coherent.dyadicExpiryObservation) validateCoherentResearchAdmission(coherent, true);
    if (coherent.enabled) {
      validateCoherentResearchAdmission(coherent, true);
      if (coherent.dyadicExpiryObservation && maximumCpis != 8)
        throw std::invalid_argument("Dyadic observation requires eight-CPI temporal detection");
      if (coherent.upstreamSpatialTrials > std::max(1u, beamCount))
        throw std::invalid_argument("Upstream spatial PFA divisor exceeds the declared physical beam bank");
      if (!track_before_detect::validMaximum(maximumCpis) ||
          !std::isfinite(coherent.minimumPilotCoherence) || coherent.minimumPilotCoherence <= 0 ||
          coherent.minimumPilotCoherence > 1)
        throw std::invalid_argument("Coherent integration requires 2/4/8 paths and a positive pilot quality floor");
      integration::CoherentPathEvidence::Config phase;
      phase.maximumCpis = maximumCpis; phase.delayMotionBins = motion_.delay;
      phase.dopplerMotionBins = motion_.doppler;
      phase.beamCount = beamCount;
      // Publication and its matched training must honor the immutable physical
      // range-walk contract. The integer observation policy alone retains its
      // historical rounded-coordinate ablation.
      phase.interpolateDelay = coherent.policy == CoherentResearchPolicy::fractionalObservationV1 ||
        ((coherent.policy == CoherentResearchPolicy::fixedHypothesisPublicationV1 ||
          coherent.policy == CoherentResearchPolicy::causalContinuationV2) && motion_.fractionalDelay);
      phase.delayDriftPerHz = phase.interpolateDelay ? delayDriftPerHz : delayDriftPerHz_;
      if (phase.interpolateDelay && (!std::isfinite(phase.delayDriftPerHz) || phase.delayDriftPerHz >= 0))
        throw std::invalid_argument("Fractional coherent replay requires explicit sample/carrier geometry");
      phase.heterodyneCenterHz = heterodyneCenterHz;
      phase.delaySampleRateHz = delaySampleRateHz;
      phase.localDftPhaseOriginTwiceSamples = localDftPhaseOriginTwiceSamples;
      phase.minimumCoherence = coherent.minimumCoherence;
      phase.refineDopplerPhase = coherent.refineDopplerPhase;
      if (coherent.dyadicExpiryObservation) {
        phase.dyadicMinimumCoherence = CoherentIntegrationConfig::dyadicMinimumCoherence;
      }
      // Per-bank timing is part of the replay research receipt. It
      // makes coherent deadline regressions diagnosable without a profiler or
      // a second, behaviorally different replay binary.
      phase.measureTiming = true;
      phase.requireGpuReduction = coherent.requireGpuReduction;
      phase.sourceDomain = sourceDomain;
      coherent_ = std::make_unique<integration::CoherentPathEvidence>(phase, std::move(reduction));
      if (coherent.policy == CoherentResearchPolicy::causalContinuationV2)
        causalExecutor_ = std::make_unique<utility::FixedExecutor>(CoherentIntegrationMetrics::causalWorkers);
    }
  }
  void reset(bool retainPendingDispositions = false) {
    evidence_.reset(); clock_.reset();
    firstSamples_.clear();
    if (coherent_) coherent_->reset();
    coherentConditioningIdentity_.clear();
    coherentConditioningBound_ = false;
    if (!retainPendingDispositions) causalCandidates_.clear();
    causalTimingEpoch_ = causalSpan_ = causalHop_ = 0; causalTimingFault_ = false;
    causalWorkCapacityExceededFrames_ = causalPriorWorkCapacityExceededFrames_ = 0;
  }
  void preflightCoherent(uint32_t rows, uint32_t columns, uint32_t spatialChannels = 0) const {
    if (coherent_) {
      if (causalExecutor_) (void)coherent_->historyAdmission(rows, columns, spatialChannels);
      else (void)coherent_->executionAdmission(rows, columns, 0, spatialChannels, 0, spatialChannels != 0);
    }
  }
  // An acknowledged GPU detector owns the dense banks. Preserve its exact
  // native input history only for sparse prior-motion diagnostics; never
  // manufacture CPU bank maps from the GPU display or candidate flags.
  void retainPowerPrior(const Map<std::complex<double>>& map, IntegrationMetrics& metrics) {
    if (!causalExecutor_ || coherentConfig_.dyadicExpiryObservation || metrics.evidence)
      throw std::invalid_argument("Sparse power prior requires the causal GPU detector contract");
    const integration::EvidenceWorkBudget work{
      std::chrono::steady_clock::time_point::max(), nullptr, causalExecutor_.get()};
    evidence_.retain(map, metrics.window.epoch, metrics.window.newestSequence, &work);
    metrics.powerPrior = evidence_.priorGuide();
    if (metrics.powerPrior->availableCpis != metrics.availableCpis)
      throw std::invalid_argument("Sparse power prior differs from acknowledged GPU history");
  }
  // Called after this CPI's canonical track stage. All coordinates and phase,
  // motion and physical beam choices are fixed from radar data already seen.
  // At most 32 credited ordinary-power priors retain three future apertures,
  // each with constant-Doppler and tracker-acceleration endpoints.
  void freezeContinuations(Tracker& tracker, const IntegrationMetrics& metrics) {
    if (!causalExecutor_ || !metrics.coherent || !metrics.powerPrior || !coherent_) return;
    const auto& guide = *metrics.powerPrior;
    const auto retainedGuide = evidence_.priorGuide();
    auto& result = *metrics.coherent;
    if (result.causalFrozenCohort) return; // Exactly one immutable cohort per lane/CPI.
    const uint64_t sequence = metrics.window.newestSequence;
    // Membership is selected before depth, geometry, phase, deduplication or
    // work-capacity eligibility. Every selected identity reserves all six slots.
    std::vector<Tracker::ContinuationSeed> seeds;
    auto reservation = std::make_shared<CoherentIntegrationMetrics::CausalCohort>();
    reservation->epoch = metrics.window.epoch; reservation->frozenSequence = sequence;
    reservation->familyPfa = result.nominalPfa / 4.;
    for (const auto& seed : tracker.continuationSeeds(&result.causalSeedDiagnostics)) {
      if (seed.evidence.epoch != metrics.window.epoch || seed.evidence.newestSequence != sequence) {
        ++result.causalSeedLineageRejected; continue;
      }
      if (seed.id.empty() || std::find(reservation->plannedTrackIds.begin(), reservation->plannedTrackIds.end(),
          seed.id) != reservation->plannedTrackIds.end()) { ++result.causalSeedIdentityRejected; continue; }
      if (seeds.size() == CoherentIntegrationMetrics::CausalCohort::maximumIdentities) break;
      seeds.push_back(seed); reservation->plannedTrackIds.push_back(seed.id);
    }
    const auto timing = coherent_->causalSamplingContract();
    if (causalTimingEpoch_ != metrics.window.epoch) {
      causalTimingEpoch_ = metrics.window.epoch; causalSpan_ = causalHop_ = 0; causalTimingFault_ = false;
    }
    if (timing.first && timing.second) {
      if (causalSpan_ && (causalSpan_ != timing.first || causalHop_ != timing.second)) causalTimingFault_ = true;
      if (!causalSpan_) { causalSpan_ = timing.first; causalHop_ = timing.second; }
      if (!causalTimingFault_) {
        reservation->spanSamples = timing.first; reservation->hopSamples = timing.second;
      }
    }
    reservation->reserve();
    const std::shared_ptr<const CoherentIntegrationMetrics::CausalCohort> cohort = reservation;
    result.causalFrozenCohort = cohort;
    const auto refuse = [&](const std::string& id, uint32_t depth, const char* reason,
        uint64_t source = UINT64_MAX, uint64_t future = UINT64_MAX,
        uint32_t beam = 0, const std::string& detail = std::string{}) {
      result.causalPriorRefusals.push_back({id, reason, detail.substr(0, 192), source, future,
        depth, beam, 0, 0, {}});
    };
    const auto refuseCohort = [&](const char* reason) {
      for (const auto& seed : seeds)
        for (const auto depth : CoherentIntegrationMetrics::CausalCohort::depths)
          refuse(seed.id, depth, reason);
    };
    causalCandidates_.erase(std::remove_if(causalCandidates_.begin(), causalCandidates_.end(),
      [&](const auto& candidate) { return candidate.frozen.epoch() != metrics.window.epoch ||
        candidate.frozen.dueSequence() <= sequence; }), causalCandidates_.end());
    result.causalFrozen = causalCandidates_.size();
    result.causalPendingTrialCapacity = CoherentIntegrationMetrics::causalPendingCapacity(
      cohort->spanSamples, cohort->hopSamples);
    const auto plan = coherent_->fixedHypothesisPlan();
    result.causalWorkCapacity =
      CoherentIntegrationMetrics::causalProjectionWorkCapacityForChannels(plan.channels);
    result.causalPriorSelectionWorkCapacity =
      CoherentIntegrationMetrics::causalPriorWorkCapacityForChannels(plan.channels);
    if (causalTimingFault_ || !cohort->valid() || !cohort->spanSamples || plan.refusal || !plan.readyTrials) {
      if (causalTimingFault_) result.reason = "causal_epoch_sampling_contract_changed";
      refuseCohort(causalTimingFault_ ? result.reason : !cohort->valid() ? "causal_cohort_invalid" :
        !cohort->spanSamples ? "causal_sampling_contract_unavailable" :
        plan.refusal ? plan.refusal : "coherent_prior_history_unavailable");
      return;
    }
    if (!result.causalPendingTrialCapacity) {
      refuseCohort("causal_pending_capacity_overflow");
      result.reason = "causal_pending_capacity_overflow"; return;
    }
    // Ordinary power supplies the credited identity and prior cell. Select the
    // best supported coherent motion/phase using past samples only; an NC
    // maximum need not retain phase across the aperture. Both future CUTs
    // remain frozen before fresh samples exist, and dense power is unchanged.
    struct Job {
      std::string id;
      uint32_t spatial = 0, depth = 0, beam = 0, phases = 0;
      size_t bankIndex = 0;
      uint64_t source = 0;
      std::array<uint64_t, CoherentIntegrationMetrics::causalEndpointModels> future{UINT64_MAX, UINT64_MAX};
      integration::EvidenceLineage powerWindow;
    };
    std::vector<Job> jobs;
    // Ordinary refreshes add a new immutable cohort; they never cancel older
    // pre-future tokens. Fixed raw timing bounds both pending storage and dues.
    for (const auto& seed : seeds) {
      if (causalCandidates_.size() > result.causalPendingTrialCapacity ||
          (jobs.size() + 3) * CoherentIntegrationMetrics::causalEndpointModels >
            result.causalPendingTrialCapacity - causalCandidates_.size()) {
        result.reason = "causal_pending_capacity_exceeded";
        for (const auto depth : CoherentIntegrationMetrics::CausalCohort::depths)
          refuse(seed.id, depth, result.reason);
        continue;
      }
      for (size_t bankIndex = 0; bankIndex < 3; ++bankIndex) {
        const uint32_t depth = 2u << bankIndex;
        const auto& window = guide.windows[bankIndex];
        const auto& coherentBank = result.banks[bankIndex];
        if (!window.depth || !coherentBank.ready) {
          refuse(seed.id, depth, !window.depth ? "power_prior_depth_unavailable" :
            "coherent_prior_depth_unavailable");
          continue;
        }
        if (window.depth != depth || coherentBank.window.depth != depth ||
            window.epoch != metrics.window.epoch || coherentBank.window.epoch != metrics.window.epoch ||
            window.newestSequence != sequence || coherentBank.window.newestSequence != sequence ||
            window.sequences != coherentBank.window.sequences ||
            guide.availableCpis != metrics.availableCpis || guide.availableCpis != retainedGuide.availableCpis ||
            depth > guide.availableCpis ||
            guide.rows != plan.rows || guide.columns != plan.columns ||
            guide.doppler.size() != plan.rows || guide.delay.size() != plan.columns ||
            guide.delay != retainedGuide.delay || guide.doppler != retainedGuide.doppler ||
            window.sequences != retainedGuide.windows[bankIndex].sequences) {
          refuse(seed.id, depth, "prior_native_history_contract_invalid"); continue;
        }
        if (!std::isfinite(seed.delay) || !std::isfinite(seed.doppler) ||
            seed.delay < guide.delay.front() || seed.delay > guide.delay.back() ||
            seed.doppler < guide.doppler.front() || seed.doppler > guide.doppler.back()) {
          refuse(seed.id, depth, "prior_source_outside_native_geometry"); continue;
        }
        const auto nearest = [](const auto& axis, double value) {
          return size_t(std::min_element(axis.begin(), axis.end(), [&](auto a, auto b) {
            return std::abs(double(a) - value) < std::abs(double(b) - value);
          }) - axis.begin());
        };
        const uint64_t source = nearest(guide.doppler, seed.doppler) * plan.columns +
          nearest(guide.delay, seed.delay);
        // NC validity includes historical winning-beam compatibility. A fixed
        // physical beam projects retained channels independently of those
        // winners; its finite samples, native support and lineage are checked
        // by the coherent owner for every prior motion below.
        try {
          const uint32_t beamCode = seed.spatial & 511u;
          if ((seed.spatial & 0x80000000u) ||
              (plan.channels && (!beamCode || beamCode > plan.beams)) || (!plan.channels && seed.spatial)) {
            refuse(seed.id, depth, "prior_physical_beam_unavailable", source, UINT64_MAX, beamCode);
            continue;
          }
          Job job{seed.id, seed.spatial, depth, plan.channels ? beamCode : 0,
            metrics.coherent->banks[bankIndex].phaseTrials, bankIndex, source,
            {UINT64_MAX, UINT64_MAX}, window};
          auto predictions = continuationPredictions(tracker, seed, coherent_->causalHorizonSeconds(depth));
          for (uint32_t model = 0; model < predictions.size(); ++model) {
            auto& prediction = predictions[model];
            const double delay = prediction.get_delay().front(), doppler = prediction.get_doppler().front();
            if (!std::isfinite(delay) || !std::isfinite(doppler) || delay < guide.delay.front() ||
                delay > guide.delay.back()) continue;
            // The measured prior tangent, not a second tracker frequency,
            // owns the physical Doppler endpoint. This temporary row is only
            // an anchor; freeze reanchors it after the exact prior fit.
            const uint64_t cell = source / plan.columns * plan.columns + nearest(guide.delay, delay);
            // Equal quantized endpoints are one computation, never an alpha refund.
            if (!model || cell != job.future[0]) job.future[model] = cell;
          }
          if (job.future[0] != UINT64_MAX || job.future[1] != UINT64_MAX) jobs.push_back(std::move(job));
          else refuse(seed.id, depth, "prior_range_endpoints_outside_native_geometry", source, UINT64_MAX, job.beam);
        } catch (const std::invalid_argument& error) {
          refuse(seed.id, depth, "prior_endpoint_contract_invalid", source, UINT64_MAX, 0, error.what());
        }
      }
    }
    const uint64_t taps = motion_.fractionalDelay ? 2 * integration::RangeMigrationReplay::radius : 1;
    const uint64_t pointWork = plan.channels + 4 + std::max(1u, plan.channels) * (taps - 1);
    const uint64_t motions = uint64_t(2 * motion_.delay + 1) * (2 * motion_.doppler + 1);
    if (!jobs.empty()) result.causalPriorWorkBound += plan.axisValidationWork;
    for (const auto& job : jobs) {
      const auto endpoints = std::count_if(job.future.begin(), job.future.end(),
        [](uint64_t cell) { return cell != UINT64_MAX; });
      result.causalPriorPhaseTrials += motions * job.phases;
      result.causalPriorMotionTrials += motions;
      result.causalPriorEndpointPreviewTrials += endpoints * motions;
      // Charge every configured motion's prior fit and geometry preview.
      // Both source and future geometry are checked without future samples.
      // Include the exact sparse NC-motion oracle (32 units per source tap).
      result.causalPriorWorkBound += motions * job.depth * (112 + 8 * taps);
      // Freeze checks the exact future coordinates and range halo without
      // materializing native-DFT coefficients. Due projection retains their
      // complete charge; no work or false-alarm trials are refunded here.
      result.causalPriorWorkBound += endpoints * motions * coherent_->causalFreezePreviewWorkBound(job.depth);
      // The canonical minimum radius is one: at most five cross points and
      // three rows. Only the central prior CUT selects the future hypothesis.
      // Count every phase without credit for the canonical phase-family cache.
      // Both endpoint models share the same already-seen source CUT. Fit and
      // score it once per motion; only future geometry depends on the model.
      // This removes actual duplicate computation, never a future trial.
      result.causalPriorWorkBound += motions * job.depth * (pointWork + 128); // One prior fit per motion, never a rate bank.
      result.causalPriorWorkBound += motions * uint64_t(job.phases) * job.depth * (5 * pointWork + 3 * 64);
    }
    result.causalPriorCells = jobs.size();
    if (jobs.size() > CoherentIntegrationMetrics::causalMaximumPriorJobs ||
        result.causalPriorWorkBound > result.causalPriorSelectionWorkCapacity) {
      result.reason = "causal_prior_work_capacity_exceeded";
      result.causalCapacityExhausted = true;
      result.causalPriorWorkCapacityExceededFrames = ++causalPriorWorkCapacityExceededFrames_;
      result.causalWorkCapacityExceededFrames = causalWorkCapacityExceededFrames_;
      if (shouldLogCapacityExhaustion(causalPriorWorkCapacityExceededFrames_)) {
        std::fprintf(stderr,
          "[CoherentCausal] capacity_exhausted reason=%s prior_jobs=%zu prior_job_capacity=%u "
          "prior_work_bound=%llu prior_work_capacity=%llu channels=%u work_exceeded_frames=%llu prior_exceeded_frames=%llu\n",
          result.reason, jobs.size(), CoherentIntegrationMetrics::causalMaximumPriorJobs,
          static_cast<unsigned long long>(result.causalPriorWorkBound),
          static_cast<unsigned long long>(result.causalPriorSelectionWorkCapacity),
          plan.channels,
          static_cast<unsigned long long>(causalWorkCapacityExceededFrames_),
          static_cast<unsigned long long>(causalPriorWorkCapacityExceededFrames_));
      }
      for (const auto& job : jobs) refuse(job.id, job.depth, result.reason, job.source,
        job.future[0] == UINT64_MAX ? job.future[1] : job.future[0], job.beam);
      result.causalFrozen = causalCandidates_.size(); return;
    }
    struct Outcome {
      std::array<std::optional<CausalCandidate>, CoherentIntegrationMetrics::causalEndpointModels> candidates;
      std::array<CoherentIntegrationMetrics::CausalIssuance, CoherentIntegrationMetrics::causalEndpointModels> issued;
      uint32_t evaluatedPhases = 0, validPhaseCuts = 0;
      uint32_t evaluatedMotions = 0, supportedMotions = 0, evaluatedEndpointPreviews = 0;
      integration::EvidenceMotion motion;
      uint32_t reselectedMotions = 0;
      const char* refusal = "hypothesis_contract_invalid";
      std::string detail;
    };
    std::vector<Outcome> outcomes(jobs.size());
    causalExecutor_->parallel_for(jobs.size(), [&](size_t at) {
      const auto& job = jobs[at];
      auto& outcome = outcomes[at];
      integration::EvidenceMotion powerMotion;
      struct Choice {
        uint64_t first = 0, winner = 0;
        double power = -1;
        integration::EvidenceLineage prior;
        integration::EvidenceMotion motion;
        std::optional<integration::CoherentPathEvidence::FrozenHypothesis> frozen;
      };
      std::array<Choice, CoherentIntegrationMetrics::causalEndpointModels> choices;
      try {
        powerMotion = evidence_.supportedMotion(job.source, job.powerWindow,
          [](const auto&) { return true; }).value_or(integration::EvidenceMotion{});
        const uint32_t row = job.source / plan.columns ? 1 : 0;
        const uint32_t column = job.source % plan.columns ? 1 : 0;
        const auto fit = [&](integration::EvidenceMotion motion) {
          ++outcome.evaluatedMotions;
          const auto phaseFirst = coherent_->fixedHypothesisIndex({job.depth, job.beam, 0, motion});
          const double rate = coherent_->priorResidualDopplerRate(phaseFirst, job.source);
          double best = -1; uint64_t phaseWinner = phaseFirst;
          integration::EvidenceLineage phasePrior;
          outcome.refusal = "prior_projection_invalid";
          coherent_->forEachFixedPhasePatch(phaseFirst, job.source, 1,
            [&](uint64_t index, const auto&, const auto& patch) {
              ++outcome.evaluatedPhases;
              if (!patch.valid[uint64_t(row) * patch.map->cols() + column]) return;
              ++outcome.validPhaseCuts;
              const double power = std::norm(patch.map->data[row][column]);
              if (std::isfinite(power) && power > best) { best = power; phaseWinner = index; phasePrior = patch.lineage; }
            }, nullptr, rate);
          if (best < 0) { outcome.refusal = "prior_cut_lacks_geometric_support"; return; }
          outcome.refusal = "frozen_token_contract_invalid";
          bool supported = false;
          for (uint32_t model = 0; model < job.future.size(); ++model) if (job.future[model] != UINT64_MAX) {
            ++outcome.evaluatedEndpointPreviews;
            try {
              // The backward operator reads c - dc*age. Its forward endpoint
              // must therefore include +dc*hops in addition to physical range
              // drift. Keep this per-motion translation prior-only and check
              // native bounds before forming an unsigned cell or freezing it.
              const uint64_t hops = cohort->dueSequences[job.bankIndex] - sequence;
              if (motion.delay && hops > plan.columns)
                throw std::invalid_argument("Causal residual range endpoint leaves native delay support");
              const int64_t endpointColumn = int64_t(job.future[model] % plan.columns) +
                (motion.delay ? int64_t(motion.delay) * int64_t(hops) : 0);
              if (endpointColumn < 0 || endpointColumn >= plan.columns)
                throw std::invalid_argument("Causal residual range endpoint leaves native delay support");
              const uint64_t future = job.future[model] / plan.columns * plan.columns + uint64_t(endpointColumn);
              auto frozen = coherent_->freezeFixedHypothesis(phaseWinner, future, rate, job.source);
              supported = true;
              auto& choice = choices[model];
              // Endpoint support is independent; a model's infeasible best
              // motion cannot hide its next supported prior choice. Exact
              // ties retain the same dr-major/dc-minor/phase order as before.
              if (best > choice.power) choice = {phaseFirst, phaseWinner, best, phasePrior, motion, std::move(frozen)};
            } catch (const std::invalid_argument& error) {
              outcome.detail = std::string(error.what()).substr(0, 192);
            }
          }
          outcome.supportedMotions += supported;
        };
        for (int dr = -int(motion_.doppler); dr <= int(motion_.doppler); ++dr)
          for (int dc = -int(motion_.delay); dc <= int(motion_.delay); ++dc)
            fit({int8_t(dc), int8_t(dr)});
      } catch (const std::invalid_argument& error) {
        outcome.detail = std::string(error.what()).substr(0, 192); return;
      }
      for (uint32_t model = 0; model < choices.size(); ++model) if (choices[model].frozen) try {
        auto& choice = choices[model];
        const auto first = choice.first, winner = choice.winner;
        const auto& prior = choice.prior;
        outcome.motion = choice.motion;
        if (outcome.motion.delay != powerMotion.delay || outcome.motion.doppler != powerMotion.doppler)
          ++outcome.reselectedMotions;
        auto frozen = std::move(*choice.frozen);
        if (!cohort->permitsToken(job.id, frozen.epoch(), frozen.frozenSequence(),
            frozen.dueSequence(), job.depth, model, result.nominalPfa / 4.) ||
            frozen.spanSamples() != cohort->spanSamples || frozen.hopSamples() != cohort->hopSamples)
          throw std::invalid_argument("Causal cohort does not authorize frozen token");
        // Distinct tracker endpoint labels may transport to the same physical
        // prior-frozen trajectory. Reuse that computation without refunding
        // either model's pre-reserved cohort charge.
        if (model && outcome.candidates[0] && outcome.issued[0].hypothesis == winner &&
            outcome.candidates[0]->frozen.cell() == frozen.cell() &&
            outcome.candidates[0]->frozen.endpointDopplerHz() == frozen.endpointDopplerHz() &&
            outcome.candidates[0]->frozen.residualDopplerRateHzPerSecond() == frozen.residualDopplerRateHzPerSecond())
          continue;
        outcome.issued[model] = {job.id, prior, job.source, frozen.cell(), winner,
          frozen.dueSequence(), job.beam, uint32_t(winner - first), model,
          double(guide.delay[frozen.cell() % plan.columns]), frozen.endpointDopplerHz(), cohort,
          frozen.residualDopplerRateHzPerSecond(), frozen.residualFrequencyShiftHz()};
        outcome.candidates[model] = CausalCandidate{job.id, std::move(frozen), job.spatial, model, job.depth,
          cohort};
      } catch (const std::invalid_argument& error) {
        outcomes[at].detail = std::string(error.what()).substr(0, 192);
      }
    });
    for (size_t at = 0; at < outcomes.size(); ++at) {
      auto& outcome = outcomes[at]; const auto& job = jobs[at];
      result.causalPriorEvaluatedPhases += outcome.evaluatedPhases;
      result.causalPriorValidPhaseCuts += outcome.validPhaseCuts;
      result.causalPriorEvaluatedMotions += outcome.evaluatedMotions;
      result.causalPriorSupportedMotions += outcome.supportedMotions;
      result.causalPriorEvaluatedEndpointPreviews += outcome.evaluatedEndpointPreviews;
      result.causalPriorReselectedMotions += outcome.reselectedMotions;
      bool issued = false;
      for (uint32_t model = 0; model < outcome.candidates.size(); ++model) if (outcome.candidates[model]) {
        causalCandidates_.push_back(std::move(*outcome.candidates[model]));
        result.causalIssuances.push_back(std::move(outcome.issued[model]));
        ++result.causalIssuedByDepth[job.bankIndex]; issued = true;
      }
      if (issued) ++result.causalIssuedIdentitiesByDepth[job.bankIndex];
      else result.causalPriorRefusals.push_back({job.id, outcome.refusal, std::move(outcome.detail),
        job.source, job.future[0] == UINT64_MAX ? job.future[1] : job.future[0],
        job.depth, job.beam, outcome.evaluatedPhases, outcome.validPhaseCuts, outcome.motion});
    }
    metrics.coherent->causalFrozen = causalCandidates_.size();
  }
  std::vector<Tracker::Continuation> continuationsFor(const std::string& id,
      uint64_t timestampMs, const IntegrationMetrics& metrics) const {
    std::vector<Tracker::Continuation> result;
    if (!causalExecutor_ || !metrics.coherent) return result;
    for (const auto& accepted : metrics.coherent->causalMeasurements) if (accepted.trackId == id) {
      Detection measurement(accepted.delay, accepted.doppler, accepted.snr);
      measurement.set_evidence({accepted.evidence});
      result.push_back({std::move(measurement), accepted.frozenSequence, timestampMs,
        accepted.spatial, accepted.cell, accepted.endpointModel, accepted.cohort,
        accepted.residualDopplerRate, accepted.residualFrequencyShift});
    }
    return result;
  }
private:
  static CoherentIntegrationMetrics::CausalExclusion exclusion(const CausalCandidate& candidate,
      const char* reason,bool attempted) {
    return {candidate.trackId,candidate.frozen.epoch(),candidate.frozen.frozenSequence(),
      candidate.frozen.dueSequence(),candidate.frozen.cell(),candidate.depth,
      candidate.endpointModel,reason,attempted};
  }
  static const char* chargeDueContinuations(CoherentIntegrationMetrics& result,
      const std::vector<const CausalCandidate*>& due,uint64_t epoch,uint64_t sequence) {
    std::array<const CoherentIntegrationMetrics::CausalCohort*,3> depthCohorts{};
    std::array<uint64_t,3> endpointMasks{};
    for(const auto* candidate:due)
      if(const auto* refusal=CoherentIntegrationMetrics::CausalCohort::admitEndpoint(
          depthCohorts,endpointMasks,candidate->cohort.get(),candidate->depth,
          candidate->trackId,candidate->endpointModel))return refusal;
    double charge=0;uint64_t trials=0;
    if(!CoherentIntegrationMetrics::CausalCohort::endpointCharge(depthCohorts,epoch,sequence,
        result.nominalPfa*integration::CausalContinuationCohort::continuationFraction,charge,trials))
      return "causal_endpoint_family_budget_exceeded";
    // Qualification may already have excluded and cleared today's due tokens.
    // Empty evaluation must not erase that full, nonrefundable reservation.
    if(!due.empty()) {
      result.causalEndpointPlannedPfa=charge;result.causalEndpointPlannedTrials=trials;
    }
    return nullptr;
  }
  void cancelContinuations(CoherentIntegrationMetrics& result,uint64_t epoch,
      uint64_t sequence,const char* reason) {
    std::vector<const CausalCandidate*> due;
    for(const auto& candidate:causalCandidates_)
      if(candidate.frozen.epoch()==epoch&&candidate.frozen.dueSequence()==sequence)due.push_back(&candidate);
    // The scorer separately rejects invalid cohorts; keep the qualification
    // refusal reason and all token dispositions without inventing a charge.
    chargeDueContinuations(result,due,epoch,sequence);
    for(const auto& candidate:causalCandidates_) {
      auto token=exclusion(candidate,reason,false);
      if(token.epoch==epoch&&token.dueSequence==sequence) {
        ++result.causalDue;result.excludeDue(std::move(token));
      } else result.cancelToken(std::move(token));
    }
    causalCandidates_.clear();
  }
  void evaluateContinuations(CoherentIntegrationMetrics& result, const CfarDetector1D& detector,
      uint64_t epoch, uint64_t sequence) {
    const auto plan = coherent_->fixedHypothesisPlan();
    result.causalWorkCapacity =
      CoherentIntegrationMetrics::causalProjectionWorkCapacityForChannels(plan.channels);
    result.causalPriorSelectionWorkCapacity =
      CoherentIntegrationMetrics::causalPriorWorkCapacityForChannels(plan.channels);
    std::vector<const CausalCandidate*> due;
    for (const auto& candidate : causalCandidates_)
      if (candidate.frozen.dueSequence() == sequence) due.push_back(&candidate);
    const char* chargeRefusal=chargeDueContinuations(result,due,epoch,sequence);
    const auto refuseDue=[&](const char* reason) {
      result.causalDue+=due.size();
      for(const auto* candidate:due)result.excludeDue(exclusion(*candidate,reason,false));
      result.reason=reason;
    };
    if(plan.refusal){refuseDue(plan.refusal);return;}
    // Each prior cohort reserves N x three depths x two models before any
    // availability decision. Fixed span/hop makes at most one cohort per depth
    // mature at this endpoint, each spending at most one third of family alpha.
    // Mixed cohorts may have different N; cancellation never changes token PFA.
    // This endpoint bound is not a lifetime familywise-error claim.
    // The unused global search family is retained only as an audit.
    // This offline experiment does not calibrate a colored/misspecified null;
    // independent negative/prospective qualification still gates promotion.
    const uint32_t radius = detector.guardCells() + detector.trainingCells();
    result.causalWorkBound = 0;
    for (const auto* candidate : due)
      result.causalWorkBound += coherent_->causalProjectionWorkBound(candidate->frozen, radius);
    if (due.size() > CoherentIntegrationMetrics::causalEndpointCapacity ||
        result.causalWorkBound > result.causalWorkCapacity) {
      result.causalCapacityExhausted = true;
      result.causalWorkCapacityExceededFrames = ++causalWorkCapacityExceededFrames_;
      result.causalPriorWorkCapacityExceededFrames = causalPriorWorkCapacityExceededFrames_;
      if (shouldLogCapacityExhaustion(causalWorkCapacityExceededFrames_)) {
        std::fprintf(stderr,
          "[CoherentCausal] capacity_exhausted reason=causal_work_capacity_exceeded due=%zu endpoint_capacity=%u "
          "work_bound=%llu work_capacity=%llu channels=%u work_exceeded_frames=%llu prior_exceeded_frames=%llu\n",
          due.size(), CoherentIntegrationMetrics::causalEndpointCapacity,
          static_cast<unsigned long long>(result.causalWorkBound),
          static_cast<unsigned long long>(result.causalWorkCapacity),
          plan.channels,
          static_cast<unsigned long long>(causalWorkCapacityExceededFrames_),
          static_cast<unsigned long long>(causalPriorWorkCapacityExceededFrames_));
      }
      refuseDue("causal_work_capacity_exceeded"); return;
    }
    if(chargeRefusal){refuseDue(chargeRefusal);return;}
    std::vector<const CoherentIntegrationMetrics::CausalCohort*> charged;
    for (const auto* candidate : due) if (candidate->cohort &&
        std::find(charged.begin(), charged.end(), candidate->cohort.get()) == charged.end()) {
      charged.push_back(candidate->cohort.get());
      result.causalChargedTrials += candidate->cohort->reservedTrials;
    } // Diagnostic only; every admission uses its own immutable cohort below.
    result.causalFullFamilyAuditTrials = plan.declaredTrials * due.size();
    struct Outcome {
      std::optional<CoherentIntegrationMetrics::CausalMeasurement> accepted;
      std::optional<CoherentIntegrationMetrics::CausalObservation> observed;
      const char* refusal = nullptr;
    };
    std::vector<Outcome> outcomes(due.size());
    // Co-maturing tokens occupy the bounded pool at the outer level. Their
    // inner strips run serially on those workers, without recursive borrowing
    // or additional threads. A single token instead borrows the same pool.
    const integration::EvidenceWorkBudget work{
      std::chrono::steady_clock::time_point::max(), nullptr, due.size() == 1 ? causalExecutor_.get() : nullptr};
    causalExecutor_->parallel_for(due.size(), [&](size_t at) {
      const auto& candidate = *due[at];
      try {
        if (!candidate.cohort || !candidate.cohort->permitsToken(candidate.trackId,
            candidate.frozen.epoch(), candidate.frozen.frozenSequence(), candidate.frozen.dueSequence(),
            candidate.depth, candidate.endpointModel, result.nominalPfa / 4.) ||
            candidate.frozen.spanSamples() != candidate.cohort->spanSamples ||
            candidate.frozen.hopSamples() != candidate.cohort->hopSamples) {
          outcomes[at].refusal = "causal_token_cohort_or_geometry_invalid"; return;
        }
        const auto fixed = coherent_->causalHypothesisPatch(candidate.frozen, radius, &work);
        const uint32_t nativeRow = uint32_t(candidate.frozen.cell() / plan.columns);
        const uint32_t nativeColumn = uint32_t(candidate.frozen.cell() % plan.columns);
        const uint32_t row = nativeRow ? 1 : 0;
        const uint32_t column = std::min(nativeColumn, uint32_t(detector.guardCells() + detector.trainingCells()));
        if(fixed.lineage.depth!=candidate.depth) {
          outcomes[at].refusal="causal_projected_support_depth_mismatch";return;
        }
        if(!fixed.valid[uint64_t(row)*fixed.map->cols()+column]) {
          outcomes[at].refusal="causal_projected_support_unavailable";return;
        }
        if(fixed.map->delay[column]<detector.minimumDelay()) {
          outcomes[at].refusal="causal_projected_delay_excluded";return;
        }
        if(std::abs(fixed.map->doppler[row])<detector.minimumAbsDoppler()) {
          outcomes[at].refusal="causal_projected_doppler_excluded";return;
        }
        const auto training = CoherentCfarUnion::orderedPatchTraining(fixed, row, column, detector.guardCells());
        if (!training.count || !(training.sum > 0) || !std::isfinite(training.sum)) {
          outcomes[at].refusal = !training.count ? "causal_training_unavailable" :
            "causal_training_nonpositive_or_nonfinite"; return;
        }
        // The separate continuation budget cannot alter canonical power-family
        // allocation or detector pass counts in live or replay execution.
        CfarDetector1D threshold(result.nominalPfa / (4. * result.causalFullFamilyAuditTrials),
          detector.guardCells(), detector.trainingCells(), detector.minimumDelay(), detector.minimumAbsDoppler());
        const double power = std::norm(fixed.map->data[row][column]);
        if (!std::isfinite(power)) { outcomes[at].refusal="causal_cut_power_nonfinite"; return; }
        CfarDetector1D frozenThreshold(candidate.cohort->testPfa,
          detector.guardCells(), detector.trainingCells(), detector.minimumDelay(), detector.minimumAbsDoppler());
        const double fullThreshold = threshold.matchedThreshold(training);
        const double fixedThreshold = frozenThreshold.matchedThreshold(training);
        if(!(fullThreshold>0)||!std::isfinite(fullThreshold)) {
          outcomes[at].refusal="causal_audit_threshold_invalid";return;
        }
        if(!(fixedThreshold>0)||!std::isfinite(fixedThreshold)) {
          outcomes[at].refusal="causal_frozen_threshold_invalid";return;
        }
        outcomes[at].observed = CoherentIntegrationMetrics::CausalObservation{candidate.trackId,
          candidate.frozen.frozenSequence(), candidate.frozen.frozenEndSample(), fixed.lineage,
          candidate.frozen.cell(), power, training.sum, fullThreshold,
          fixedThreshold, training.count, candidate.endpointModel, candidate.cohort,
          candidate.frozen.residualDopplerRateHzPerSecond(), candidate.frozen.residualFrequencyShiftHz()};
        outcomes[at].observed->inspectPatch(fixed, row, column);
        if (power <= fixedThreshold) return;
        const auto& lineage = fixed.lineage;
        const uint8_t bank = lineage.depth == 2 ? 5 : lineage.depth == 4 ? 6 : 7;
        CoherentIntegrationMetrics::CausalMeasurement measurement;
        measurement.trackId = candidate.trackId; measurement.frozenSequence = candidate.frozen.frozenSequence();
        measurement.cell = candidate.frozen.cell(); measurement.endpointModel = candidate.endpointModel;
        measurement.cohort = candidate.cohort;
        measurement.residualDopplerRate = candidate.frozen.residualDopplerRateHzPerSecond();
        measurement.residualFrequencyShift = candidate.frozen.residualFrequencyShiftHz();
        measurement.evidence = {lineage.epoch, lineage.newestSequence, lineage.depth, bank,
          lineage.delayMotion, lineage.dopplerMotion, lineage.sequences, {}};
        measurement.spatial = candidate.spatial; measurement.delay = fixed.map->delay[column];
        measurement.doppler = fixed.map->doppler[row];
        measurement.snr = 10 * (std::log10(power) - std::log10(training.sum / training.count));
        outcomes[at].accepted = std::move(measurement);
      } catch (const std::invalid_argument&) { outcomes[at].refusal="causal_evaluation_invalid_argument"; }
    });
    result.causalDue+=due.size();
    result.causalEvaluated += due.size(); // Legacy attempted dispatch count, not tested observations.
    for (size_t at=0;at<outcomes.size();++at) {
      auto& outcome=outcomes[at];
      if(!outcome.observed)result.excludeDue(exclusion(*due[at],outcome.refusal ?
        outcome.refusal : "causal_evaluation_disposition_missing",true));
      if (outcome.observed) result.causalObservations.push_back(std::move(*outcome.observed));
      if (outcome.accepted) result.causalMeasurements.push_back(std::move(*outcome.accepted));
    }
    result.causalAccepted = result.causalMeasurements.size();
    result.causalReady = true;
    result.reason = result.causalAccepted ? "causal_continuation_accepted_pending_tracker" :
      !result.causalObservations.empty() ? "causal_continuation_ready_no_threshold_pass" :
        result.causalDue ? "causal_continuation_due_excluded" : "causal_continuation_waiting_no_due_hypotheses";
  }
public:
  // Runs only inside the ordered ProductStages task. It consumes the exact
  // same CPI identity as the CPU or resident power banks and reuses canonical
  // CFAR/publication owners. Missing phase leaves ordinary power evidence
  // usable and clears only phase history.
  void qualifyCoherent(IntegrationMetrics& metrics, const CoherentIntegrationInput* input,
      uint64_t newestFirst, const Map<std::complex<double>>& powerMap,
      const CfarDetector1D* detector = nullptr) {
    if (!coherent_) return;
    const bool dyadic = coherentConfig_.dyadicExpiryObservation;
    auto result = std::make_shared<CoherentIntegrationMetrics>();
    result->policy = coherentConfig_.policy;
    const uint32_t capacityChannels = input ? input->spatialChannels : 0u;
    result->causalWorkCapacity =
      CoherentIntegrationMetrics::causalProjectionWorkCapacityForChannels(capacityChannels);
    result->causalPriorSelectionWorkCapacity =
      CoherentIntegrationMetrics::causalPriorWorkCapacityForChannels(capacityChannels);
    result->causalWorkCapacityExceededFrames = causalWorkCapacityExceededFrames_;
    result->causalPriorWorkCapacityExceededFrames = causalPriorWorkCapacityExceededFrames_;
    result->dyadicEnabled = dyadic;
    if (dyadic) {
      result->dyadicReason = "warmup";
      result->dyadicPlannedExecutorCapacity = coherentConfig_.dyadicExecutorCapacity;
      result->dyadicReadoutDeadlineMs = integration::CoherentPathEvidence::adaptiveDeadlineForCapacity(
        coherentConfig_.dyadicExecutorCapacity);
    }
    result->upstreamSpatialTrials = coherentConfig_.upstreamSpatialTrials;
    result->nominalPfa = detector ? detector->falseAlarmProbability() * result->upstreamSpatialTrials : 0;
    if (detector && (!std::isfinite(result->nominalPfa) || result->nominalPfa <= 0 || result->nominalPfa >= 1))
      throw std::invalid_argument("Coherent configured family PFA is invalid after restoring its spatial divisor");
    metrics.coherent = result;
    for (uint32_t index = 0; index < result->banks.size(); ++index)
      result->banks[index].depth = 2u << index;
    const uint64_t paths = uint64_t(2 * motion_.delay + 1) * (2 * motion_.doppler + 1);
    for (uint32_t depth : {2u, 4u, 8u}) if (depth <= maximumCpis_) {
      // Spatial trials were already charged when RadarPlan derived the
      // detector PFA for coherent fusion. Do not charge them twice here.
      result->declaredCoherentTrials += paths *
        integration::CoherentPathEvidence::phaseTrials(depth, coherentConfig_.refineDopplerPhase);
      result->declaredNoncoherentTrials += paths;
    }
    if (metrics.historyReset) {
      result->coherentHistoryReset = true;
      result->coherentResetReason = "causal_history_reset";
      coherent_->reset();cancelContinuations(*result,metrics.window.epoch,
        metrics.window.newestSequence,"causal_history_reset");
    }
    const auto fail = [&](const char* reason) {
      result->coherentHistoryReset = true;
      result->coherentResetReason = reason;
      coherent_->reset();cancelContinuations(*result,metrics.window.epoch,metrics.window.newestSequence,reason);
      result->causalMeasurements.clear(); result->reason = reason;
      if (dyadic) result->dyadicReason = reason;
      for (size_t index = 0; index < result->banks.size(); ++index) {
        result->banks[index] = {}; result->banks[index].depth = 2u << index;
        result->matchedTraining[index].clear(); result->matchedValid[index].clear();
      }
    };
    if (!input || !input->complex || !input->captureSampleRateHz || !input->pilot ||
        !metrics.window.newestSequence || metrics.endInputSample <= newestFirst) {
      fail("phase_or_lineage_unavailable"); return;
    }
    if (causalExecutor_ && input->referenceConditioningIdentity.empty()) {
      fail("causal_conditioning_identity_unavailable"); return;
    }
    if (input->complex->rows() != powerMap.rows() || input->complex->cols() != powerMap.cols() ||
        input->complex->delay != powerMap.delay || input->complex->doppler != powerMap.doppler) {
      fail("phase_power_geometry_mismatch"); return;
    }
    if (!coherentConditioningBound_) {
      coherent_->reset();
      coherentConditioningIdentity_ = input->referenceConditioningIdentity;
      coherentConditioningBound_ = true;
      if (!result->coherentHistoryReset) {
        result->coherentHistoryReset = false;
        result->coherentResetReason = "initial_conditioning_bind";
      }
    } else if (coherentConditioningIdentity_ != input->referenceConditioningIdentity) {
      // A valid pilot measures today's reference phase, but cannot certify
      // that a changed conditioning transfer function shares yesterday's CAF.
      // Keep NC history and admit this measured CPI as the new phase warmup.
      result->coherentHistoryReset = true;
      result->coherentResetReason = "causal_conditioning_identity_changed";
      coherent_->reset();
      cancelContinuations(*result,metrics.window.epoch,metrics.window.newestSequence,
        "causal_conditioning_identity_changed");
      coherentConditioningIdentity_ = input->referenceConditioningIdentity;
    }
    const auto correction = integration::CoherentPathEvidence::pilotCorrection(
      *input->pilot, coherentConfig_.minimumPilotCoherence);
    if (!correction) {
      fail("pilot_quality"); return;
    }
    result->pilotCoherence = std::norm(*input->pilot);
    const auto started = std::chrono::steady_clock::now();
    try {
      std::optional<integration::CoherentPathEvidence::SpatialInput> spatial;
      std::vector<std::complex<double>> correctedWeights;
      // Array search reprojects retained per-element maps with each age's
      // calibrated weights and pilot correction. Causal tokens instead freeze
      // the prior numeric weights and bind this source-only pilot recipe.
      // A per-cell winning
      // complex product cannot stand in for a fixed physical beam history.
      // A receiver without an array has no beam identities and still owns a
      // perfectly valid selected complex CAF.  Enter the array reprojection
      // route only when an explicit spatial plan was supplied; incidental
      // per-channel maps must not turn B210/direct coherent processing into
      // an incomplete-array refusal.
      const bool spatialRequested = input->spatialBeams || input->spatialChannels ||
        input->spatialWeights;
      const Map<std::complex<double>>* coherentMap = input->complex;
      std::optional<Map<std::complex<double>>> correctedMap;
      if (spatialRequested) {
        if (!input->channelMaps || !input->spatialWeights || !input->spatialBeams ||
            input->spatialChannels != input->channelMaps->size() ||
            input->spatialWeights->size() !=
              uint64_t(input->spatialBeams) * input->spatialChannels || !metrics.evidence) {
          fail("spatial_phase_input_incomplete"); return;
        }
        correctedWeights = *input->spatialWeights;
        for (auto& value : correctedWeights) value *= *correction;
        spatial.emplace(); spatial->beams = input->spatialBeams;
        spatial->motionGuideOwner = &evidence_;
        spatial->weights = std::move(correctedWeights);
        spatial->channels.reserve(input->channelMaps->size());
        spatial->owners = *input->channelMaps;
        spatial->importedCaf = input->importedCaf;
        for (const auto& map : spatial->owners) spatial->channels.push_back(map.get());
      } else if (!causalExecutor_) {
        correctedMap.emplace(*input->complex);
        for (auto& row : correctedMap->data)
          for (auto& value : row) value *= *correction;
        coherentMap = &*correctedMap;
      }
      // The input interval is the newest CPI, not the accumulated window.
      const integration::CoherentPathEvidence::SourcePilot sourcePilot{
        input->referenceConditioningIdentity, *correction};
      if (causalExecutor_)
        result->causalHistoryBytes = coherent_->historyAdmission(coherentMap->rows(), coherentMap->cols(),
          spatial ? uint32_t(spatial->channels.size()) : 0).cpuBytes;
      result->banks = coherent_->process(*coherentMap, metrics.window.epoch,
        metrics.window.newestSequence, newestFirst, input->captureSampleRateHz,
        input->beams, metrics.endInputSample, nullptr, nullptr,
        spatial ? &*spatial : nullptr, metrics.evidence.get(),
        causalExecutor_ ? &sourcePilot : nullptr, bool(causalExecutor_),
        causalExecutor_ && !spatial ? input->complexOwner : nullptr);
      if (coherentConfig_.requireGpuReduction)
        for (const auto& bank : result->banks)
          if (bank.ready && (bank.searchPolicy != coherentConfig_.gpuSearchPolicy ||
              !bank.gpuReductionExecuted || bank.spatialCpuExecuted))
            throw std::runtime_error("Coherent GPU replay execution or search policy drifted");
      if (dyadic) {
        result->dyadicHistoryBytes = result->causalHistoryBytes;
        result->dyadicSampleRateHz = input->captureSampleRateHz;
        if (input->referenceConditioningIdentity.size() <= 512) {
          result->dyadicConditioningIdentity = input->referenceConditioningIdentity;
          result->dyadicReason = result->banks[2].ready ? "dyadic_waiting_for_nc8_observations" : "warmup";
        } else result->dyadicReason = "dyadic_conditioning_identity_too_long";
      }
      if (detector && causalExecutor_) {
        evaluateContinuations(*result, *detector, metrics.window.epoch, metrics.window.newestSequence);
      } else if (detector && coherentConfig_.policy == CoherentResearchPolicy::fixedHypothesisPublicationV1) {
        if (!publication_) {
          CoherentCfarUnion::Config config;
          config.pfa = result->nominalPfa; config.familyPfaFraction = .5;
          config.guard = detector->guardCells(); config.training = detector->trainingCells();
          config.minimumDelay = detector->minimumDelay(); config.minimumAbsDopplerHz = detector->minimumAbsDoppler();
          // Restore only the recorded upstream spatial divisor; the fixed
          // union charges every physical beam, motion and phase exactly once.
          // Warmup and selected-CUT omissions never reduce that full charge.
          config.spatialTrials = coherent_->fixedHypothesisPlan().beams;
          // Explicit artifact-bound offline efficacy breadth. The canonical
          // live admission above still forbids this entire research policy.
          config.selectedCandidateLimit = 4096; config.maximumWork = uint64_t(1) << 31;
          config.workers = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
          publication_ = std::make_unique<CoherentCfarUnion>(config);
        }
        result->publication = publication_->process(*coherent_, result->banks);
      } else if (detector && metrics.evidence && maximumCpis_ > 2 && coherentConfig_.minimumCoherence == 0) {
        auto ranker = detector->forIntegration(1, 4.0 * result->declaredCoherentTrials);
        for (size_t index = 0; index < result->banks.size(); ++index) {
          const auto& bank = result->banks[index];
          const auto& aperture = metrics.evidence->banks[index + 1];
          if (!bank.ready || !bank.map || !aperture.ready || !aperture.map) continue;
          // This is routing only, not an acceptance test. The old aperture
          // envelope ratio is a cheap, deterministic top-256 work bound.
          CfarDetector1D::Trials ranked; ranked.maximumObservations = 256;
          ranker->process(bank.map.get(), bank.valid, nullptr, nullptr, 1, nullptr,
            &ranked, nullptr, &aperture.detectorPower);
          result->rankedCells[index] = ranked.evaluated;
          if (ranked.strongest.empty()) continue;
          std::vector<uint64_t> terminals;
          for (const auto& cell : ranked.strongest)
            terminals.push_back(uint64_t(cell.row) * bank.map->cols() + cell.column);
          std::sort(terminals.begin(), terminals.end());
          const auto matched = coherent_->matchedPowerTraining(bank, terminals,
            detector->guardCells(), detector->trainingCells());
          if (!matched.available) continue;
          const uint64_t cells = uint64_t(bank.map->rows()) * bank.map->cols();
          result->matchedTraining[index].resize(cells);
          result->matchedValid[index].assign(cells, 0);
          for (const auto& cell : matched.cells) {
            result->matchedTraining[index][cell.cell] = {cell.sum, cell.count};
            result->matchedValid[index][cell.cell] = cell.count != 0;
          }
          result->matchedCandidates[index] = matched.cells.size();
          result->matchedSamples[index] = matched.projectedSamples;
          result->matchedWorkBound[index] = matched.workBound;
          result->matchedMilliseconds[index] = matched.milliseconds;
        }
      }
      if (!causalExecutor_) result->reason = result->publication ? (result->publication->available ?
        "offline_fixed_hypothesis_publication" : "fixed_union_unavailable") :
        !result->banks[0].ready ? "warmup" : coherentFamilyAvailable(result.get()) ?
          "observation_only_scores" : "matched_training_unavailable";
    } catch (const std::invalid_argument&) { fail("coherent_input_or_lineage_rejected"); }
    result->processingMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    if (coherentConfig_.requireGpuReduction && result->processingMs > coherentConfig_.gpuDeadlineMs)
      throw std::runtime_error("Coherent GPU replay observer deadline exceeded");
  }
  // Build only the observation routing domain, before the canonical CFAR pass.
  // Each row caches at most 5x33 motion domains; borrowed workers fill disjoint
  // mask rows. No complex reads, detector decisions or trial counts are changed.
  void prepareDyadicObservation(IntegrationMetrics& metrics, const CoherentIntegrationInput* input,
      utility::FixedExecutor* executor = nullptr) const {
    if (!metrics.coherent || !metrics.coherent->dyadicEnabled || !metrics.evidence) return;
    auto& result = *metrics.coherent;
    const auto* selectedExecutor = executor ? executor : causalExecutor_.get();
    result.dyadicSupportExecutorWorkers = selectedExecutor ? uint32_t(selectedExecutor->size()) : 0;
    result.dyadicSupportComplete = false; result.dyadicSupportEligibleCells = 0;
    result.dyadicEligibleCfarCells = 0;
    const auto& bank = metrics.evidence->banks[3];
    if (!bank.ready || !bank.map) return;
    const uint32_t rows = bank.map->rows(), columns = bank.map->cols();
    const uint64_t cells = uint64_t(rows) * columns;
    if (cells > (1u << 20)) { result.dyadicSupportReason = "support_capacity_refused"; return; }
    result.dyadicObservationMask.assign(cells, 0);
    if (!result.banks[2].ready || result.dyadicConditioningIdentity.empty() || !input) {
      result.dyadicSupportReason = result.dyadicReason; return;
    }
    const auto plan = coherent_->fixedHypothesisPlan();
    if (plan.refusal || plan.rows != rows || plan.columns != columns || bank.motion.size() != cells ||
        (plan.channels && (!input->beams || input->beams->size() != cells)) ||
        result.banks[2].window.epoch != bank.window.epoch ||
        result.banks[2].window.sequences != bank.window.sequences) {
      result.dyadicSupportReason = "support_history_or_lineage_refused"; return;
    }
    const auto started = std::chrono::steady_clock::now();
    integration::EvidenceWorkBudget budget{started +
      std::chrono::milliseconds(CoherentIntegrationMetrics::dyadicSupportDeadlineMs), nullptr,
      executor ? executor : causalExecutor_.get()};
    const uint32_t width = 2 * plan.delayMotionBins + 1;
    result.dyadicSupportWorkBound = cells + uint64_t(rows) * width * (2 * plan.dopplerMotionBins + 1) * 8;
    std::atomic<uint64_t> eligible{0};
    const auto work = [&](size_t row) {
      std::array<std::optional<std::pair<int, int>>, 5 * 33> domains{};
      uint64_t count = 0;
      for (uint32_t column = 0; column < columns; ++column) {
        if (!(column % 64)) budget.check();
        const auto cell = row * columns + column;
        if ((!bank.validCells.empty() && !bank.validCells[cell]) ||
            (plan.channels && (!input->beams->at(cell) || input->beams->at(cell) > plan.beams))) continue;
        const auto motion = bank.motion[cell];
        if (std::abs(int(motion.delay)) > int(plan.delayMotionBins) ||
            std::abs(int(motion.doppler)) > int(plan.dopplerMotionBins)) continue;
        const auto index = (int(motion.doppler) + int(plan.dopplerMotionBins)) * width +
          int(motion.delay) + int(plan.delayMotionBins);
        auto& domain = domains[index];
        if (!domain) domain = coherent_->dyadicColumnDomain(uint32_t(row), motion);
        if (int(column) >= domain->first && int(column) < domain->second) {
          result.dyadicObservationMask[cell] = 1; ++count;
        }
      }
      eligible.fetch_add(count, std::memory_order_relaxed);
    };
    try {
      budget.forEach(rows, work); budget.check();
      result.dyadicSupportEligibleCells = eligible.load(std::memory_order_relaxed);
      result.dyadicSupportComplete = true; result.dyadicSupportReason = "shared_projection_support";
    } catch (...) {
      // Never route a timing-dependent partial population into top-K.
      std::fill(result.dyadicObservationMask.begin(), result.dyadicObservationMask.end(), 0);
      result.dyadicSupportEligibleCells = 0;
      result.dyadicSupportReason = "support_deadline_or_execution_refused";
    }
    result.dyadicSupportProcessingMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
  }
  // Called after the one canonical detector pass. Its bounded NC8 observations
  // freeze the eight-CPI motion and beam before the physical frequency family.
  // Borrow lane workers when available, and keep deterministic receipt order.
  void observeDyadic(IntegrationMetrics& metrics, const CoherentIntegrationInput* input,
      utility::FixedExecutor* executor = nullptr) const {
    if (!metrics.coherent || !metrics.coherent->dyadicEnabled || !metrics.evidence) return;
    auto& result = *metrics.coherent;
    auto* selectedExecutor = executor ? executor : causalExecutor_.get();
    result.dyadicReadoutExecutorWorkers = selectedExecutor ? uint32_t(selectedExecutor->size()) : 0;
    result.dyadicPlannedExecutorCapacity = coherentConfig_.dyadicExecutorCapacity;
    result.dyadicReadoutDeadlineMs = integration::CoherentPathEvidence::adaptiveDeadlineForCapacity(
      result.dyadicPlannedExecutorCapacity);
    result.dyadicReadoutComplete = false;
    result.dyadicProjectionWorkBound = 0;
    const auto started = std::chrono::steady_clock::now();
    integration::EvidenceWorkBudget budget{started +
      std::chrono::milliseconds(result.dyadicReadoutDeadlineMs), nullptr, selectedExecutor};
    struct FinishReadout {
      CoherentIntegrationMetrics& result;
      std::chrono::steady_clock::time_point started, deadline;
      ~FinishReadout() {
        for (size_t cut = 0; cut < result.dyadic.size(); ++cut) if (!result.dyadic[cut].valid) {
          auto& score = result.dyadic[cut];
          if (std::string_view(score.status) == "not_evaluated") score.status = result.dyadicReason;
          if (cut < result.dyadicCutStatus.size()) result.dyadicCutStatus[cut] = score.status;
          for (auto& trial : score.trials)
            if (std::string_view(trial.status) == "not_evaluated") trial.status = score.status;
        }
        // One completion timestamp both decides and reports deadline success;
        // scheduler preemption between two clock reads cannot yield a receipt
        // claiming complete work with elapsed time beyond its selected limit.
        const auto completed = std::chrono::steady_clock::now();
        result.dyadicProcessingMs = std::chrono::duration<double, std::milli>(completed - started).count();
        if (result.dyadicReadoutComplete && completed >= deadline) {
          result.dyadicReadoutComplete = false;
          result.dyadicReason = "dyadic_deadline_or_execution_refused";
          for (size_t cut = 0; cut < result.dyadic.size(); ++cut) {
            auto& score = result.dyadic[cut];
            score.valid = false; score.selected = {}; score.selectedDepth = score.selectedTrial = 0;
            score.score = score.canonicalNoncoherentPower;
            score.status = result.dyadicCutStatus[cut] = "deadline_or_execution_refused";
          }
          result.dyadicProcessingMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        }
      }
    } finish{result, started, budget.deadline};
    const auto& bank = metrics.evidence->banks[3];
    if (result.dyadicCuts.size() > CoherentIntegrationMetrics::dyadicMaximumReadouts) {
      result.dyadicReason = "dyadic_history_or_capacity_refused"; return;
    }
    // Freeze the selected denominator before any history, queue or projection
    // refusal. Even an unexecuted cut retains its original NC8 hypothesis and
    // source sequences; exact raw intervals are supplied only by matched CAF history.
    result.dyadic.assign(result.dyadicCuts.size(), {});
    result.dyadicCutStatus.assign(result.dyadicCuts.size(), result.dyadicReason);
    for (size_t index = 0; index < result.dyadicCuts.size(); ++index) {
      const auto& cut = result.dyadicCuts[index]; auto& frozen = result.dyadic[index];
      frozen.cell = uint64_t(cut.row) * (bank.map ? bank.map->cols() : 0) + cut.column;
      frozen.lineage = bank.lineageAt(frozen.cell);
      frozen.hypothesis = {8, input && input->spatialChannels && input->beams &&
        frozen.cell < input->beams->size() ? input->beams->at(frozen.cell) : 0, 0,
        {frozen.lineage.delayMotion, frozen.lineage.dopplerMotion}};
      frozen.canonicalNoncoherentPower = frozen.score = cut.power;
      const auto& complex = result.banks[2];
      if (complex.ready && complex.window.epoch == frozen.lineage.epoch &&
          complex.window.sequences == frozen.lineage.sequences) {
        frozen.lineage.firstSamples = complex.window.firstSamples;
        frozen.lineage.endSamples = complex.window.endSamples;
        frozen.sourceIntervalsAvailable = true;
      }
    }
    if (!result.banks[2].ready || result.dyadicConditioningIdentity.empty() || !input) return;
    if (!result.dyadicSupportComplete) { result.dyadicReason = result.dyadicSupportReason; return; }
    const auto plan = coherent_->fixedHypothesisPlan();
    if (!bank.ready || !bank.map || plan.refusal) {
      result.dyadicReason = "dyadic_history_or_capacity_refused";
      std::fill(result.dyadicCutStatus.begin(), result.dyadicCutStatus.end(), result.dyadicReason); return;
    }
    const auto* refusal = coherent_->adaptiveReadouts(result.dyadic, budget, nullptr, result.dyadicPlannedExecutorCapacity);
    for (size_t index = 0; index < result.dyadic.size(); ++index) {
      result.dyadicProjectionWorkBound += result.dyadic[index].projectionWorkBound;
      result.dyadicCutStatus[index] = result.dyadic[index].status;
    }
    if (refusal && std::string_view(refusal) == "deadline_or_execution_refused") {
      result.dyadicReason = "dyadic_deadline_or_execution_refused";
    } else if (refusal && std::string_view(refusal) == "executor_plan_refused") {
      result.dyadicReason = "dyadic_executor_plan_refused";
    } else if (refusal) {
      result.dyadicReason = "dyadic_projection_or_lineage_refused";
    } else {
      result.dyadicReadoutComplete = true;
      result.dyadicReason = result.dyadic.empty() ? "dyadic_no_nc8_observations" : "dyadic_observation_only_scores";
    }
  }
  template <typename MapOwner>
  IntegrationMetrics process(MapOwner& map,
      uint64_t captureEpoch, uint64_t first, uint64_t end, bool positionAvailable,
      const std::vector<uint32_t>* beams = nullptr,
      utility::FixedExecutor* executor = nullptr) {
    IntegrationMetrics metrics;
    metrics.cpis = maximumCpis_; metrics.motionBins = motionBins_;
    metrics.ordinaryPfaFraction = ordinaryPfaFraction(coherentConfig_);
    metrics.delayMotionBins = motion_.delay;
    metrics.dopplerMotionBins = motion_.doppler;
    metrics.delayDriftPerHz = delayDriftPerHz_;
    metrics.captureEpoch = captureEpoch;
    if (!map) throw std::invalid_argument("Detector integration requires a map");
    // Deterministic pre-admission bounds, independent of OS/receiver/backend.
    // FP64 histories and power maps are never silently downsampled or narrowed.
    const auto budget = temporalIntegrationBudget(map->get_nRows(), map->get_nCols(),
      maximumCpis_, motionBins_);
    metrics.workingBytesBound = budget.workingBytes;
    metrics.pathSamplesBound = budget.pathSamples;
    const bool available = clock_.observe(captureEpoch, first, end, positionAvailable, metrics.historyReset);
    metrics.rawSupportResetReason = clock_.resetReason();
    if (metrics.historyReset) { evidence_.reset(); firstSamples_.clear(); }
    if (!available) return metrics;
    const auto identity = clock_.current();
    const auto started = std::chrono::steady_clock::now();
    const integration::EvidenceWorkBudget work{
      std::chrono::steady_clock::time_point::max(), nullptr, executor};
    auto integrated = std::make_shared<integration::TemporalEvidence::Result>(
      evidence_.process(*map, identity.epoch, identity.newestSequence,
        executor && executor->size() > 1 ? &work : nullptr, beams));
    metrics.processingMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    metrics.availableCpis = integrated->availableCpis;
    if (causalExecutor_) metrics.powerPrior = evidence_.priorGuide();
    firstSamples_.push_back(first);
    while (firstSamples_.size() > maximumCpis_) firstSamples_.pop_front();
    auto& bank = integrated->banks[maximumCpis_ > 2 ? 0u : motionBins_ ? 1u : 0u];
    metrics.ready = maximumCpis_ > 2 || bank.ready;
    metrics.firstInputSample = maximumCpis_ > 2 ? firstSamples_.front() :
      bank.ready ? previousFirst_ : first;
    metrics.endInputSample = end;
    previousFirst_ = first;
    metrics.window = bank.ready ? bank.window : integrated->lineageAt(0);
    if (maximumCpis_ > 2) {
      integrated->currentMap = std::move(map);
      map = std::move(integrated->map);
      metrics.evidence = std::move(integrated);
    } else if (bank.ready) {
      map = std::move(bank.map);
      // Keep selected per-cell motion even though this single configured
      // family does not use the multi-bank detector/threshold branch.
      integrated->map.reset();
      for (auto& unused : integrated->banks) {
        unused.map.reset();
        if (&unused != &bank) unused.detectorPower.clear();
      }
      metrics.evidence = std::move(integrated);
    }
    return metrics;
  }
};

inline std::unique_ptr<Detection> detectProducts(Map<std::complex<double>>& map,
    CfarDetector1D& detector, Centroid& centroid, Interpolate& interpolate,
    const std::optional<IntegrationMetrics>& integration,
    const std::vector<std::vector<double>>* background = nullptr,
    const std::function<uint32_t(uint32_t, uint32_t)>& spatialAt = {},
    CfarDetector1D::Trials* trials = nullptr, double currentCpiPreferenceSnr = 0,
    uint64_t* powerPasses = nullptr, utility::FixedExecutor* executor = nullptr) {
  if (powerPasses) *powerPasses = 0;
  track_before_detect::validateCurrentPreference(currentCpiPreferenceSnr);
  // Never apply a two-CPI threshold to an unintegrated startup/reset map.
  if (integration && !integration->ready)
    return std::make_unique<Detection>(std::vector<double>{},
      std::vector<double>{}, std::vector<double>{});
  const auto locate = [](const auto& source, double delay, double doppler) {
    const auto column = std::find(source.delay.begin(), source.delay.end(), delay);
    const auto row = std::find(source.doppler.begin(), source.doppler.end(), doppler);
    if (column == source.delay.end() || row == source.doppler.end())
      throw std::logic_error("Detector candidate left its native grid");
    return std::make_pair(uint32_t(row - source.doppler.begin()), uint32_t(column - source.delay.begin()));
  };
  if (integration && integration->cpis > 2 && integration->evidence) {
    // Separate depth-specific Gamma passes; never threshold the maximum of
    // different depths as if it were one Gamma-distributed observation.
    const auto& metrics = *integration;
    if(metrics.ordinaryPfaFraction!=1. &&
        metrics.ordinaryPfaFraction!=integration::CausalContinuationCohort::ordinaryFraction)
      throw std::invalid_argument("Ordinary detector family reservation is invalid");
    struct Candidate { double delay, doppler, snr; Detection::Evidence lineage; uint32_t spatial;
      std::array<uint64_t, 3> reinforcingCells{UINT64_MAX, UINT64_MAX, UINT64_MAX};
      uint64_t selectedCut = UINT64_MAX; };
    std::map<std::pair<double, double>, Candidate> uniqueCells;
    const std::vector<uint8_t> validCurrent;
    const uint32_t count = track_before_detect::detectorPassCount(metrics.cpis);
    const bool coherentReady = coherentFamilyAvailable(metrics.coherent.get());
    const bool publication = metrics.coherent &&
      metrics.coherent->policy == CoherentResearchPolicy::fixedHypothesisPublicationV1;
    const bool dyadic = metrics.coherent && metrics.coherent->dyadicEnabled;
    if (metrics.coherent) {
      metrics.coherent->evaluatedCells.fill(0); metrics.coherent->acceptedCells.fill(0);
      metrics.coherent->maximumCutToThreshold.fill(0); metrics.coherent->publishedDetections.fill(0);
      metrics.coherent->reinforcedCurrentDetections.fill(0);
      metrics.coherent->publicationKeyRejected.fill(0); metrics.coherent->publicationCentroidRejected.fill(0);
      metrics.coherent->publicationPowerOverlapRejected.fill(0);
      for (auto& values : metrics.coherent->candidateFates) values.clear();
    }
    const auto fateAt = [&](size_t index, uint64_t cell) -> CoherentIntegrationMetrics::CandidateFate* {
      auto& values = metrics.coherent->candidateFates[index];
      const auto columns = metrics.coherent->banks[index].map->cols();
      const auto found = std::find_if(values.begin(), values.end(), [&](const auto& value) {
        return uint64_t(value.row) * columns + value.column == cell;
      });
      return found == values.end() ? nullptr : &*found;
    };
    const auto reinforce = [&](Candidate& primary) {
      for (size_t index = 0; index < 3; ++index) {
        const auto cell = primary.reinforcingCells[index];
        if (cell == UINT64_MAX) continue;
        const auto& bank = metrics.coherent->banks[index];
        auto* observed = fateAt(index, cell);
        if (!observed) continue;
        if (cell >= bank.phaseTrial.size() || bank.phaseTrial[cell] >= bank.phaseTrials) {
          observed->fate = "observation_phase_unavailable"; continue;
        }
        const auto source = bank.lineageAt(cell);
        const Detection::Evidence lineage{source.epoch, source.newestSequence, source.depth,
          uint8_t(5 + index), source.delayMotion, source.dopplerMotion, source.sequences};
        observed->fate = Detection::reinforce_current(primary.lineage, lineage, observed->ratio,
          observed->row, observed->column, primary.spatial, bank.phaseTrial[cell]) ?
          "observation_pending_current" : "observation_lineage_invalid";
      }
    };
    // Publication reserves its PFA even on warmup/refusal. Recycling it based
    // on the observed union would make fallback a data-dependent trial.
    // Observation-only/disabled policies preserve exact original thresholds.
    struct PowerPass {
      std::unique_ptr<Detection> candidates;
      CfarDetector1D::Trials trials;
      std::exception_ptr error;
      bool started = false;
    };
    std::vector<PowerPass> passes(count);
    const auto evaluate = [&](size_t index) {
      auto& result = passes[index];
      try {
        const bool current = index + 1 == count;
        const auto* bank = current ? nullptr : &metrics.evidence->banks[index];
        if (bank && !bank->ready) return;
        auto* source = current ? metrics.evidence->currentMap.get() : bank->map.get();
        if (!source) throw std::logic_error("Temporal detector source map missing");
        auto pass = detector.forIntegration(track_before_detect::passDepth(metrics.cpis, uint32_t(index)),
          track_before_detect::passTrials(metrics.cpis,
            metrics.delayMotionBins, metrics.dopplerMotionBins, uint32_t(index)) *
            (publication ? 2.0 : 1.0) / metrics.ordinaryPfaFraction);
        result.started = true;
        if (trials) {
          result.trials.maximumObservations = trials->maximumObservations;
          result.trials.observationCells = trials->observationCells;
          result.trials.maximumCutToThreshold = trials->maximumCutToThreshold;
        }
        const bool observeDyadic = dyadic && bank && bank->depth == 8;
        if (observeDyadic) {
          const bool supported = metrics.coherent->dyadicSupportComplete &&
            metrics.coherent->dyadicObservationMask.size() == uint64_t(source->rows()) * source->cols();
          result.trials.maximumObservations = supported ? CoherentIntegrationMetrics::dyadicMaximumReadouts : 0;
          result.trials.observationCells = supported ? &metrics.coherent->dyadicObservationMask : nullptr;
        }
        result.candidates = pass->process(source, current ? validCurrent : bank->validCells, background,
          nullptr, std::numeric_limits<std::size_t>::max(), nullptr, trials || observeDyadic ? &result.trials : nullptr,
          current ? nullptr : &bank->detectorPower);
      } catch (...) { result.error = std::current_exception(); }
    };
    // Borrow the existing lane workers behind queued frontend work. Each CFAR
    // keeps its original arithmetic; callbacks and all publication mutations
    // remain ordered below. No extra pool or map-sized scratch is allocated.
    const bool parallel = executor && executor->size() > 1;
    if (parallel) executor->borrow(count, evaluate, [] {});
    for (uint8_t index = 0; index < count; ++index) {
      if (!parallel) evaluate(index);
      auto& result = passes[index];
      if (result.started) {
        if (dyadic && index == 3) {
          metrics.coherent->dyadicCuts = result.trials.strongest;
          metrics.coherent->dyadicEvaluatedCells = result.trials.evaluated;
          metrics.coherent->dyadicEligibleCfarCells = result.trials.observationEligible;
          metrics.coherent->dyadicSelectionWindow = metrics.evidence->banks[3].window;
        }
        if (powerPasses) ++*powerPasses;
        if (trials) {
          trials->evaluated += result.trials.evaluated;
          trials->accepted += result.trials.accepted;
          trials->nonfinite += result.trials.nonfinite;
          trials->maximumCutToThreshold = std::max(trials->maximumCutToThreshold,
            result.trials.maximumCutToThreshold);
          // CFAR resets this diagnostic per pass; it is not a cross-bank top-K.
          if (trials->maximumObservations) trials->strongest = std::move(result.trials.strongest);
        }
      }
      if (result.error) std::rethrow_exception(result.error);
      if (!result.started) continue;
      const bool current = uint32_t(index) + 1u == count;
      const auto* bank = current ? nullptr : &metrics.evidence->banks[index];
      auto* source = current ? metrics.evidence->currentMap.get() : bank->map.get();
      auto candidates = std::move(result.candidates);
      const auto ds = candidates->get_delay(), fs = candidates->get_doppler();
      std::vector<Detection::Evidence> candidateLineage;
      std::vector<uint32_t> candidateSpatial;
      for (std::size_t candidate = 0; candidate < ds.size(); ++candidate) {
        const auto [row, column] = locate(*source, ds[candidate], fs[candidate]);
        const auto lineage = current ? integration::EvidenceLineage{metrics.evidence->epoch,
          metrics.evidence->sequence, 1, 0, 0, {metrics.evidence->sequence}} :
          bank->lineageAt(uint64_t(row) * source->get_nCols() + column);
        candidateLineage.push_back({lineage.epoch, lineage.newestSequence,
          lineage.depth, uint8_t(current ? 0 : index + 1), lineage.delayMotion,
          lineage.dopplerMotion, lineage.sequences});
        if (spatialAt) candidateSpatial.push_back(spatialAt(row, column));
      }
      candidates->set_evidence(std::move(candidateLineage));
      if (spatialAt) candidates->set_spatial(std::move(candidateSpatial));
      auto centered = centroid.process(candidates.get());
      // Interpolation must use the same bank that passed CFAR, never the
      // display maximum across depths (which carries a different statistic).
      auto finalized = interpolate.process(centered.get(), source);
      const auto finalDelay = finalized->get_delay(), finalDoppler = finalized->get_doppler(),
        finalSnr = finalized->get_snr();
      for (std::size_t candidate = 0; candidate < finalDelay.size(); ++candidate) {
        const auto nearest = std::min_element(source->doppler.begin(), source->doppler.end(),
          [&](double left, double right) {
            return std::abs(left - finalDoppler[candidate]) < std::abs(right - finalDoppler[candidate]);
          });
        const auto key = std::make_pair(*nearest, double(std::llround(finalDelay[candidate])));
        const auto found = uniqueCells.find(key);
        if (found == uniqueCells.end() || integrated_cfar::temporalCandidateBetter(current,
            finalSnr[candidate], found->second.lineage.depth == 1, found->second.snr,
            currentCpiPreferenceSnr, false))
          uniqueCells.insert_or_assign(key, Candidate{finalDelay[candidate], finalDoppler[candidate],
            finalSnr[candidate], finalized->get_evidence()[candidate],
            spatialAt ? finalized->get_spatial()[candidate] : 0});
      }
    }
    if (publication && coherentReady) {
      auto& fixed = *metrics.coherent->publication;
      metrics.coherent->acceptedCells = fixed.acceptedCells;
      metrics.coherent->evaluatedCells = fixed.evaluatedCells;
      metrics.coherent->maximumCutToThreshold = fixed.maximumCutToThreshold;
      if (trials) {
        trials->evaluated += fixed.evaluated; trials->accepted += fixed.acceptedEvents;
        for (double ratio : fixed.maximumCutToThreshold)
          trials->maximumCutToThreshold = std::max(trials->maximumCutToThreshold, ratio);
      }
      for (const auto& value : fixed.candidates) {
        const auto selected = std::lower_bound(fixed.selectedCuts.begin(), fixed.selectedCuts.end(),
          std::make_pair(value.fixed.depth, value.cell), [](const auto& cut, const auto& key) {
            return std::make_pair(cut.depth, cut.cell) < key;
          });
        const uint64_t selectedIndex = selected != fixed.selectedCuts.end() &&
            selected->depth == value.fixed.depth && selected->cell == value.cell ?
          uint64_t(selected - fixed.selectedCuts.begin()) : UINT64_MAX;
        const size_t index = value.fixed.depth == 2 ? 0 : value.fixed.depth == 4 ? 1 : 2;
        // A coherent statistic has no calibrated rank equivalence to power
        // SNR. Preserve every canonical power candidate before final centroid
        // suppression, even one another power candidate will later suppress.
        // The same open rectangle is owned by Centroid; ties also remain power.
        const bool redundant = std::any_of(uniqueCells.begin(), uniqueCells.end(), [&](const auto& cell) {
          const auto& power = cell.second;
          return power.lineage.bank < 5 && centroid.inSuppressionNeighborhood(
            power.delay, power.doppler, value.delay, value.doppler);
        });
        if (redundant) {
          ++metrics.coherent->publicationPowerOverlapRejected[index];
          if (selectedIndex != UINT64_MAX) fixed.selectedCuts[selectedIndex].fate = "redundant_power_overlap";
          continue;
        }
        const auto& bank = metrics.coherent->banks[index];
        const auto& window = fixed.windows[index];
        const auto nearest = std::min_element(bank.map->doppler.begin(), bank.map->doppler.end(),
          [&](double left, double right) { return std::abs(left - value.doppler) < std::abs(right - value.doppler); });
        const auto key = std::make_pair(*nearest, double(std::llround(value.delay)));
        const auto found = uniqueCells.find(key);
        // A zero-sized suppression dimension still cannot authorize replacing
        // an existing power candidate at the identical canonical grid key.
        if (found != uniqueCells.end() && found->second.lineage.bank < 5) {
          ++metrics.coherent->publicationPowerOverlapRejected[index];
          if (selectedIndex != UINT64_MAX) fixed.selectedCuts[selectedIndex].fate = "redundant_power_overlap";
          continue;
        }
        if (found == uniqueCells.end() || integrated_cfar::temporalCandidateBetter(false, value.snr,
            found->second.lineage.depth == 1, found->second.snr, currentCpiPreferenceSnr, false)) {
          if (found != uniqueCells.end() && found->second.lineage.bank >= 5 && found->second.lineage.bank <= 7) {
            ++metrics.coherent->publicationKeyRejected[found->second.lineage.bank - 5];
            if (found->second.selectedCut != UINT64_MAX)
              fixed.selectedCuts.at(found->second.selectedCut).fate = "key_competition";
          }
          Candidate admitted{value.delay, value.doppler, value.snr,
            {window.epoch, window.newestSequence, uint8_t(value.fixed.depth), uint8_t(5 + index),
              value.fixed.motion.delay, value.fixed.motion.doppler, window.sequences}, value.fixed.beam};
          admitted.selectedCut = selectedIndex; uniqueCells.insert_or_assign(key, std::move(admitted));
        } else {
          ++metrics.coherent->publicationKeyRejected[index];
          if (selectedIndex != UINT64_MAX) fixed.selectedCuts[selectedIndex].fate = "key_competition";
        }
      }
    }
    if (!publication && coherentReady && metrics.coherent->declaredCoherentTrials) {
      // sqrt(L)-normalized complex sums retain a one-CPI exponential-power
      // null. Bonferroni charges the complete depth/motion/phase search and
      // the factor of four retained for conservative supporting observations.
      // This is not a primary PFA allocation or permission to publish/birth.
      auto pass = detector.forIntegration(1,
        4.0 * double(metrics.coherent->declaredCoherentTrials));
      for (uint8_t index = 0; index < metrics.coherent->banks.size(); ++index) {
        const auto& bank = metrics.coherent->banks[index];
        if (!bank.ready || !bank.map) continue;
        const auto& aperture = metrics.evidence->banks[index + 1];
        const uint64_t cells = uint64_t(bank.map->rows()) * bank.map->cols();
        if (!aperture.ready || !aperture.map || aperture.depth != bank.depth ||
            aperture.map->delay != bank.map->delay || aperture.map->doppler != bank.map->doppler ||
            bank.map->doppler.size() != bank.map->rows() ||
            aperture.window.epoch != bank.window.epoch ||
            aperture.window.newestSequence != bank.window.newestSequence ||
            aperture.window.sequences != bank.window.sequences ||
            aperture.detectorPower.size() != cells || bank.valid.size() != cells ||
            (!aperture.validCells.empty() && aperture.validCells.size() != cells))
        {
          metrics.coherent->reason = "observation_aperture_invalid"; continue;
        }
        if (metrics.coherent->matchedTraining[index].empty()) continue;
        auto valid = metrics.coherent->matchedValid[index];
        if (valid.size() != bank.valid.size() || metrics.coherent->matchedTraining[index].size() != cells) {
          metrics.coherent->reason = "observation_training_invalid"; continue;
        }
        for (size_t cell = 0; cell < valid.size(); ++cell) valid[cell] &= bank.valid[cell];
        // Every fixed beam/motion/residual-phase hypothesis is a complex
        // linear form. Apply exactly that form to every geometric training
        // neighbor, then square. Arbitrary temporal covariance shares the
        // same scale in CUT and training; the exponential CA-CFAR bound and
        // full hypothesis union apply. Neighbor winner masks never gate it.
        // Adaptive same-CPI beam weights still need held-out null calibration;
        // these supporting observations cannot change primary decisions.
        CfarDetector1D::Trials coherentTrials; coherentTrials.maximumObservations = 256;
        auto candidates = pass->process(bank.map.get(), valid, nullptr,
          nullptr, std::numeric_limits<std::size_t>::max(), nullptr, &coherentTrials,
          nullptr, nullptr, &metrics.coherent->matchedTraining[index]);
        metrics.coherent->evaluatedCells[index] = coherentTrials.evaluated;
        metrics.coherent->acceptedCells[index] = coherentTrials.accepted;
        metrics.coherent->maximumCutToThreshold[index] = coherentTrials.maximumCutToThreshold;
        for (const auto& cell : coherentTrials.strongest) {
          if (cell.power <= cell.threshold && metrics.coherent->candidateFates[index].size() >= 32) continue;
          CoherentIntegrationMetrics::CandidateFate observed;
          observed.row = cell.row; observed.column = cell.column;
          observed.delay = bank.map->delay[cell.column]; observed.doppler = bank.map->doppler[cell.row];
          observed.finalDelay = observed.delay; observed.finalDoppler = observed.doppler;
          observed.power = cell.power; observed.threshold = cell.threshold; observed.ratio = cell.ratio;
          if (spatialAt) observed.beam = spatialAt(cell.row, cell.column);
          observed.fate = cell.power > cell.threshold ? "bank_centroid_rejected" : "cfar_rejected";
          metrics.coherent->candidateFates[index].push_back(observed);
        }
        // Coherent qualification is separate from the primary detector's
        // evaluated/accepted population; it never changes primary Trials.
        const auto ds = candidates->get_delay(), fs = candidates->get_doppler();
        std::vector<Detection::Evidence> candidateLineage;
        std::vector<uint32_t> candidateSpatial;
        for (std::size_t candidate = 0; candidate < ds.size(); ++candidate) {
          const auto [row, column] = locate(*bank.map, ds[candidate], fs[candidate]);
          const auto lineage = bank.lineageAt(uint64_t(row) * bank.map->get_nCols() + column);
          candidateLineage.push_back({lineage.epoch, lineage.newestSequence,
            lineage.depth, uint8_t(5 + index), lineage.delayMotion,
            lineage.dopplerMotion, lineage.sequences});
          if (spatialAt) candidateSpatial.push_back(spatialAt(row, column));
        }
        candidates->set_evidence(std::move(candidateLineage));
        if (spatialAt) candidates->set_spatial(std::move(candidateSpatial));
        auto centered = centroid.process(candidates.get());
        const auto centeredDelay = centered->get_delay(), centeredDoppler = centered->get_doppler();
        std::vector<uint64_t> centeredCells;
        for (size_t candidate = 0; candidate < centeredDelay.size(); ++candidate) {
          const auto [row, column] = locate(*bank.map, centeredDelay[candidate], centeredDoppler[candidate]);
          const auto cell = uint64_t(row) * bank.map->cols() + column; centeredCells.push_back(cell);
          if (auto* fate = fateAt(index, cell)) fate->fate = "interpolation_rejected";
        }
        std::vector<size_t> sourceIndices;
        auto finalized = interpolate.process(centered.get(), bank.map.get(), &sourceIndices);
        const auto finalDelay = finalized->get_delay(), finalDoppler = finalized->get_doppler();
        for (std::size_t candidate = 0; candidate < finalDelay.size(); ++candidate) {
          const auto nearest = std::min_element(bank.map->doppler.begin(), bank.map->doppler.end(),
            [&](double left, double right) {
              return std::abs(left - finalDoppler[candidate]) < std::abs(right - finalDoppler[candidate]);
            });
          const auto key = std::make_pair(*nearest, double(std::llround(finalDelay[candidate])));
          const auto found = uniqueCells.find(key);
          const auto cell = centeredCells.at(sourceIndices.at(candidate));
          auto* fate = fateAt(index, cell);
          if (fate) {
            fate->finalDelay = finalDelay[candidate]; fate->finalDoppler = finalDoppler[candidate];
            fate->fate = "observation_no_current_primary";
            if (found != uniqueCells.end()) { fate->overlap = true; fate->competingBank = found->second.lineage.bank; }
          }
          // Never insert, replace or centroid a primary candidate. Only the
          // exact same canonical key and beam of a current-CPI winner may
          // retain this observation; final NC centroiding still owns survival.
          if (!fate || found == uniqueCells.end() || found->second.lineage.bank != 0) continue;
          if (found->second.spatial != (spatialAt ? finalized->get_spatial()[candidate] : 0)) {
            fate->fate = "observation_beam_mismatch"; continue;
          }
          auto& selected = found->second.reinforcingCells[index];
          auto* prior = selected == UINT64_MAX ? nullptr : fateAt(index, selected);
          if (prior && prior->ratio >= fate->ratio) {
            fate->fate = "observation_weaker_same_family"; continue;
          }
          if (prior) prior->fate = "observation_weaker_same_family";
          selected = cell;
        }
      }
    }
    // Canonical row-major grid-key order matches resident stable compaction.
    std::vector<double> orderedDelays, orderedDopplers, orderedSnrs;
    std::vector<Detection::Evidence> orderedLineages;
    std::vector<uint32_t> orderedSpatial;
    std::vector<const Candidate*> orderedCandidates;
    for (auto& cell : uniqueCells) {
      auto& value = cell.second;
      reinforce(value);
      orderedDelays.push_back(value.delay); orderedDopplers.push_back(value.doppler);
      orderedSnrs.push_back(value.snr); orderedLineages.push_back(value.lineage);
      orderedCandidates.push_back(&value);
      if (spatialAt) orderedSpatial.push_back(value.spatial);
    }
    Detection combined(std::move(orderedDelays), std::move(orderedDopplers), std::move(orderedSnrs));
    combined.set_evidence(std::move(orderedLineages));
    if (spatialAt) combined.set_spatial(std::move(orderedSpatial));
    std::vector<size_t> suppressedBy;
    auto result = centroid.process(&combined, currentCpiPreferenceSnr, &suppressedBy);
    if (metrics.coherent) {
      for (size_t index = 0; index < orderedCandidates.size(); ++index) {
        const auto& candidate = *orderedCandidates[index];
        if (publication && candidate.lineage.bank >= 5 && candidate.lineage.bank <= 7 && suppressedBy[index] != SIZE_MAX)
          ++metrics.coherent->publicationCentroidRejected[candidate.lineage.bank - 5];
        if (publication && candidate.selectedCut != UINT64_MAX)
          metrics.coherent->publication->selectedCuts.at(candidate.selectedCut).fate =
            suppressedBy[index] == SIZE_MAX ? "published" : "centroid_competition";
        for (size_t family = 0; family < 3; ++family)
          if (candidate.reinforcingCells[family] != UINT64_MAX)
            if (auto* fate = fateAt(family, candidate.reinforcingCells[family]);
                fate && std::string(fate->fate) == "observation_pending_current")
              fate->fate = suppressedBy[index] == SIZE_MAX ?
                "reinforced_current" : "observation_primary_suppressed";
      }
      for (const auto& lineage : result->get_evidence()) {
        if (publication && lineage.bank >= 5 && lineage.bank <= 7)
          ++metrics.coherent->publishedDetections[lineage.bank - 5];
        if (Detection::valid_coherent_reinforcement(lineage))
          for (size_t index = 0; index < 3; ++index)
            if (lineage.coherentReinforcement->families[index].lineage.depth)
              ++metrics.coherent->reinforcedCurrentDetections[index];
      }
    }
    return result;
  }
  const auto* bank = integration && integration->evidence ?
    &integration->evidence->banks[integration->motionBins ? 1u : 0u] : nullptr;
  if (powerPasses) ++*powerPasses;
  auto first = bank ? detector.process(&map, bank->validCells, background, nullptr,
    std::numeric_limits<std::size_t>::max(), nullptr, trials, &bank->detectorPower) :
    detector.process(&map, background, nullptr,
      std::numeric_limits<std::size_t>::max(), nullptr, trials);
  if (spatialAt) {
    std::vector<uint32_t> spatial;
    const auto delays = first->get_delay(), dopplers = first->get_doppler();
    for (size_t candidate = 0; candidate < delays.size(); ++candidate) {
      const auto [row, column] = locate(map, delays[candidate], dopplers[candidate]);
      spatial.push_back(spatialAt(row, column));
    }
    first->set_spatial(std::move(spatial));
  }
  if (integration) {
    const auto& window = integration->window;
    Detection::Evidence evidence{window.epoch, window.newestSequence,
      window.depth, uint8_t(integration->motionBins ? 2 : 1),
      window.delayMotion, window.dopplerMotion, window.sequences};
    std::vector<Detection::Evidence> lineages(first->get_nDetections(), evidence);
    if (integration->evidence) {
      const uint8_t index = integration->motionBins ? 1u : 0u;
      const auto& bank = integration->evidence->banks[index];
      const auto delays = first->get_delay(), dopplers = first->get_doppler();
      for (size_t candidate = 0; candidate < lineages.size(); ++candidate) {
        const auto [row, column] = locate(map, delays[candidate], dopplers[candidate]);
        const auto lineage = bank.lineageAt(uint64_t(row) * map.get_nCols() + column);
        if (lineage.depth != 2)
          throw std::logic_error("Two-CPI detector selected unavailable source lineage");
        lineages[candidate] = {lineage.epoch, lineage.newestSequence, lineage.depth,
          uint8_t(index + 1), lineage.delayMotion, lineage.dopplerMotion, lineage.sequences};
      }
    }
    first->set_evidence(std::move(lineages));
  }
  auto centered = centroid.process(first.get());
  return interpolate.process(centered.get(), &map);
}

inline std::unique_ptr<Track> trackProducts(Detection& detections,
    Tracker& tracker, uint64_t signalTimeMs,
    const std::optional<IntegrationMetrics>& integration, const Tracker::Remeasure& remeasure = {}) {
  if (integration && integration->historyReset) tracker.reset(true);
  return tracker.process(&detections, signalTimeMs, remeasure);
}

template <typename Writer>
void writeDyadicObservation(Writer& writer, const CoherentIntegrationMetrics& metrics) {
  writer.StartObject();
  using Owner = integration::CoherentPathEvidence;
  writer.Key("schema"); writer.String("vectorwarp-canonical-dyadic-observation-v3");
  writer.Key("adaptive_policy"); writer.String(Owner::adaptivePolicy);
  writer.Key("execution"); writer.String("canonical-finite-dft-fp64-borrowed-cpu-executor");
  writer.Key("support_executor_workers"); writer.Uint(metrics.dyadicSupportExecutorWorkers);
  writer.Key("readout_executor_workers"); writer.Uint(metrics.dyadicReadoutExecutorWorkers);
  writer.Key("executor_worker_scope"); writer.String("pool-capacity-not-admitted-concurrency");
  writer.Key("capacity_policy"); writer.String(Owner::adaptiveCapacityPolicy);
  writer.Key("worker_tier"); writer.String(Owner::adaptiveCapacityTier(metrics.dyadicPlannedExecutorCapacity));
  writer.Key("readout_complete"); writer.Bool(metrics.dyadicReadoutComplete);
  writer.Key("elapsed_ms"); writer.Double(metrics.dyadicProcessingMs);
  writer.Key("production40_met"); writer.Bool(metrics.dyadicReadoutComplete &&
    metrics.dyadicProcessingMs <= Owner::adaptiveDeadlineMilliseconds);
  writer.Key("selection_policy"); writer.String(CoherentIntegrationMetrics::dyadicSelectionPolicy);
  writer.Key("support_policy"); writer.String(CoherentIntegrationMetrics::dyadicSupportPolicy);
  writer.Key("support_reason"); writer.String(metrics.dyadicSupportReason);
  writer.Key("support_complete"); writer.Bool(metrics.dyadicSupportComplete);
  writer.Key("support_eligible_cells"); writer.Uint64(metrics.dyadicSupportEligibleCells);
  writer.Key("support_eligible_cfar_cells"); writer.Uint64(metrics.dyadicEligibleCfarCells);
  writer.Key("support_mask_bytes"); writer.Uint64(metrics.dyadicObservationMask.size());
  writer.Key("support_work_bound"); writer.Uint64(metrics.dyadicSupportWorkBound);
  writer.Key("support_deadline_ms"); writer.Uint(CoherentIntegrationMetrics::dyadicSupportDeadlineMs);
  writer.Key("reason"); writer.String(metrics.dyadicReason);
  writer.Key("minimum_coherence"); writer.Double(CoherentIntegrationConfig::dyadicMinimumCoherence);
  writer.Key("null_calibrated"); writer.Bool(false);
  writer.Key("changes_decisions"); writer.Bool(false);
  writer.Key("trial_order"); writer.String("depth-2-4-8-then-declared-frequency-order");
  writer.Key("frequency_cycles_per_hop"); writer.StartArray();
  for (uint32_t trial = 0; trial < Owner::adaptiveFrequencyTrials; ++trial)
    writer.Double(Owner::adaptiveTrajectory(trial).frequencyCyclesPerHop);
  writer.EndArray();
  writer.Key("sample_rate_hz"); writer.Uint(metrics.dyadicSampleRateHz);
  writer.Key("conditioning_identity"); writer.String(metrics.dyadicConditioningIdentity.c_str());
  writer.Key("nc8_evaluated_cells"); writer.Uint64(metrics.dyadicEvaluatedCells);
  writer.Key("selection_history_epoch_exact"); writer.String(std::to_string(metrics.dyadicSelectionWindow.epoch).c_str());
  writer.Key("selection_newest_sequence_exact"); writer.String(std::to_string(metrics.dyadicSelectionWindow.newestSequence).c_str());
  writer.Key("selection_support_sequences_exact"); writer.StartArray();
  for (uint32_t age = 0; age < metrics.dyadicSelectionWindow.depth; ++age)
    writer.String(std::to_string(metrics.dyadicSelectionWindow.sequences[age]).c_str());
  writer.EndArray();
  writer.Key("maximum_readouts"); writer.Uint(CoherentIntegrationMetrics::dyadicMaximumReadouts);
  writer.Key("declared_trials"); writer.Uint64(metrics.dyadicCuts.size() * Owner::adaptiveTrials);
  writer.Key("trials_per_cut"); writer.Uint(Owner::adaptiveTrials);
  writer.Key("maximum_projected_samples"); writer.Uint(Owner::adaptiveMaximumReadouts * Owner::adaptiveFrequencyTrials * 14);
  writer.Key("projection_work_capacity"); writer.Uint64(Owner::adaptiveMaximumWork);
  writer.Key("readout_deadline_ms"); writer.Uint(metrics.dyadicReadoutDeadlineMs);
  writer.Key("history_bytes_bound"); writer.Uint64(metrics.dyadicHistoryBytes);
  writer.Key("projection_work_bound"); writer.Uint64(metrics.dyadicProjectionWorkBound);
  const uint64_t measured = std::count_if(metrics.dyadic.begin(), metrics.dyadic.end(),
    [](const auto& score) { return score.valid; });
  writer.Key("selected_cuts"); writer.Uint64(metrics.dyadicCuts.size());
  writer.Key("measured_cuts"); writer.Uint64(measured);
  writer.Key("refused_cuts"); writer.Uint64(metrics.dyadicCuts.size() - measured);
  uint64_t evaluatedTrials = 0, validTrials = 0;
  for (const auto& score : metrics.dyadic) {
    evaluatedTrials += score.evaluatedTrials; validTrials += score.validTrials;
  }
  const uint64_t declaredTrials = metrics.dyadicCuts.size() * Owner::adaptiveTrials;
  writer.Key("evaluated_trials"); writer.Uint64(evaluatedTrials);
  writer.Key("valid_trials"); writer.Uint64(validTrials);
  writer.Key("refused_trials"); writer.Uint64(declaredTrials - validTrials);
  writer.Key("unevaluated_trials"); writer.Uint64(declaredTrials - evaluatedTrials);
  writer.Key("readouts"); writer.StartArray();
  for (size_t index = 0; index < metrics.dyadicCuts.size(); ++index) {
    const auto& cut = metrics.dyadicCuts[index];
    const auto* result = index < metrics.dyadic.size() ? &metrics.dyadic[index] : nullptr;
    writer.StartObject();
    writer.Key("row"); writer.Uint(cut.row); writer.Key("column"); writer.Uint(cut.column);
    writer.Key("status"); writer.String(index < metrics.dyadicCutStatus.size() && metrics.dyadicCutStatus[index] ?
      metrics.dyadicCutStatus[index] : metrics.dyadicReason);
    writer.Key("canonical_nc8_power"); writer.Double(cut.power);
    writer.Key("canonical_nc8_ratio"); writer.Double(cut.ratio);
    writer.Key("valid"); writer.Bool(result && result->valid);
    writer.Key("score");
    if (result && result->valid) writer.Double(result->score); else writer.Null();
    if (!result) { writer.EndObject(); continue; }
    writer.Key("cell"); writer.Uint64(result->cell);
    writer.Key("beam"); writer.Uint(result->hypothesis.beam);
    writer.Key("phase_trial"); writer.Uint(result->hypothesis.phase);
    writer.Key("delay_motion"); writer.Int(result->hypothesis.motion.delay);
    writer.Key("doppler_motion"); writer.Int(result->hypothesis.motion.doppler);
    writer.Key("fallback_power"); writer.Double(result->canonicalNoncoherentPower);
    writer.Key("selected_depth"); writer.Uint(result->selectedDepth);
    writer.Key("selected_trial");
    if (result->selectedDepth) writer.Uint(result->selectedTrial); else writer.Null();
    writer.Key("canonical_nc_comparable"); writer.Bool(result->valid && !result->selectedDepth);
    writer.Key("declared_trials"); writer.Uint(Owner::adaptiveTrials);
    writer.Key("evaluated_trials"); writer.Uint(result->evaluatedTrials);
    writer.Key("valid_trials"); writer.Uint(result->validTrials);
    writer.Key("projection_work_bound"); writer.Uint64(result->projectionWorkBound);
    writer.Key("history_epoch_exact"); writer.String(std::to_string(result->lineage.epoch).c_str());
    writer.Key("newest_sequence_exact"); writer.String(std::to_string(result->lineage.newestSequence).c_str());
    const auto exact = [&](const char* name, const std::array<uint64_t, 8>& values) {
      writer.Key(name); writer.StartArray();
      for (const auto value : values) writer.String(std::to_string(value).c_str());
      writer.EndArray();
    };
    exact("support_sequences_exact", result->lineage.sequences);
    writer.Key("source_intervals_available"); writer.Bool(result->sourceIntervalsAvailable);
    if (result->sourceIntervalsAvailable) {
      exact("first_samples_exact", result->lineage.firstSamples);
      exact("end_samples_exact", result->lineage.endSamples);
    }
    const auto& selected = result->selected;
    writer.Key("sampling_support"); writer.StartObject();
    writer.Key("status"); writer.String(result->selectedDepth ? "supported" : "not_selected");
    if (result->selectedDepth) {
      writer.Key("frequency_cycles_per_hop"); writer.Double(selected.trial.frequencyCyclesPerHop);
      writer.Key("endpoint_doppler_hz"); writer.Double(selected.endpointDopplerHz);
      writer.Key("coherence"); writer.Double(selected.coherence);
      writer.Key("matched_projection_noncoherent_power"); writer.Double(selected.matchedNoncoherentPower);
      writer.Key("source_rows"); writer.StartArray();
      for (uint32_t age = 0; age < result->selectedDepth; ++age) writer.Double(selected.sourceRows[age]);
      writer.EndArray();
      writer.Key("source_columns"); writer.StartArray();
      for (uint32_t age = 0; age < result->selectedDepth; ++age) writer.Double(selected.sourceColumns[age]);
      writer.EndArray();
      writer.Key("first_source_columns"); writer.StartArray();
      for (uint32_t age = 0; age < result->selectedDepth; ++age) writer.Int(selected.firstColumns[age]);
      writer.EndArray();
      writer.Key("last_source_columns"); writer.StartArray();
      for (uint32_t age = 0; age < result->selectedDepth; ++age) writer.Int(selected.lastColumns[age]);
      writer.EndArray();
    }
    writer.EndObject();
    writer.Key("trials"); writer.StartArray();
    for (const auto& trial : result->trials) {
      writer.StartObject(); writer.Key("status"); writer.String(trial.status);
      writer.Key("valid"); writer.Bool(trial.valid);
      if (trial.valid) {
        writer.Key("coherence"); writer.Double(trial.coherence);
        writer.Key("power"); writer.Double(trial.power);
        writer.Key("matched_noncoherent_power"); writer.Double(trial.matchedNoncoherentPower);
      }
      writer.EndObject();
    }
    writer.EndArray(); writer.EndObject();
  }
  writer.EndArray(); writer.EndObject();
}

template <typename Writer>
void writeIntegration(Writer& writer, const IntegrationMetrics& metrics) {
  writer.StartObject();
  writer.Key("cpis"); writer.Uint(metrics.cpis);
  writer.Key("motion_bins"); writer.Uint(metrics.motionBins);
  writer.Key("delay_motion_bins"); writer.Uint(metrics.delayMotionBins);
  writer.Key("doppler_motion_bins"); writer.Uint(metrics.dopplerMotionBins);
  writer.Key("delay_drift_bins_per_hz"); writer.Double(metrics.delayDriftPerHz);
  writer.Key("arithmetic"); writer.String("fp64");
  writer.Key("backend"); writer.String(metrics.backend);
  const bool coherentReady = metrics.coherent &&
    metrics.coherent->policy == CoherentResearchPolicy::causalContinuationV2 ?
    metrics.coherent->causalReady : coherentFamilyAvailable(metrics.coherent.get());
  const bool publication = metrics.coherent &&
    metrics.coherent->policy == CoherentResearchPolicy::fixedHypothesisPublicationV1;
  writer.Key("temporal_statistic"); writer.String(publication ? "temporal_power_and_fixed_coherent_union" : "temporal_power");
  writer.Key("pfa_allocation"); writer.String(publication ? "half_power_half_all_fixed_coherent_hypotheses_no_recycling" : metrics.cpis > 2 ?
    "half_current_quarter_baseline_quarter_all_configured_motion_paths" : "single_configured_family");
  writer.Key("processing_ms"); writer.Double(metrics.processingMs);
  if (metrics.powerDetectorObserved) {
    writer.Key("power_detector"); writer.StartObject();
    writer.Key("passes"); writer.Uint64(metrics.powerDetectorPasses);
    writer.Key("evaluated_cells"); writer.Uint64(metrics.powerEvaluatedCells);
    writer.Key("accepted_cells"); writer.Uint64(metrics.powerAcceptedCells);
    writer.Key("nonfinite_cells"); writer.Uint64(metrics.powerNonfiniteCells);
    writer.EndObject();
  }
  writer.Key("working_bytes_bound"); writer.Uint64(metrics.workingBytesBound);
  writer.Key("path_samples_bound"); writer.Uint64(metrics.pathSamplesBound);
  writer.Key("bank_ready"); writer.StartArray();
  if (metrics.evidence)
    for (const auto& bank : metrics.evidence->banks) writer.Bool(bank.ready);
  else if (metrics.availableCpis)
    for (const uint32_t depth : {2u, 2u, 4u, 8u})
      writer.Bool(depth <= metrics.cpis && depth <= metrics.availableCpis);
  writer.EndArray();
  writer.Key("available_cpis"); writer.Uint(metrics.availableCpis);
  writer.Key("ready"); writer.Bool(metrics.ready);
  writer.Key("history_reset"); writer.Bool(metrics.historyReset);
  writer.Key("capture_epoch"); writer.Uint64(metrics.captureEpoch);
  writer.Key("history_epoch"); writer.Uint64(metrics.window.epoch);
  writer.Key("sequence"); writer.Uint64(metrics.window.newestSequence);
  writer.Key("capture_epoch_exact"); writer.String(std::to_string(metrics.captureEpoch).c_str());
  writer.Key("history_epoch_exact"); writer.String(std::to_string(metrics.window.epoch).c_str());
  writer.Key("sequence_exact"); writer.String(std::to_string(metrics.window.newestSequence).c_str());
  writer.Key("sample_interval"); writer.String("half-open");
  writer.Key("raw_support_policy"); writer.String("contiguous_cpis_only_reset_on_overlap_or_gap");
  writer.Key("raw_support_reset_reason"); writer.String(metrics.rawSupportResetReason);
  writer.Key("ordinary_pfa_fraction"); writer.Double(metrics.ordinaryPfaFraction);
  writer.Key("first_input_sample_exact");
  writer.String(std::to_string(metrics.firstInputSample).c_str());
  writer.Key("end_input_sample_exact");
  writer.String(std::to_string(metrics.endInputSample).c_str());
  writer.Key("support_sequences"); writer.StartArray();
  for (const auto sequence : metrics.window.supportSequences()) writer.Uint64(sequence);
  writer.EndArray();
  if (metrics.coherent) {
    writer.Key("coherent_qualification"); writer.StartObject();
    const bool causal = metrics.coherent->policy == CoherentResearchPolicy::causalContinuationV2;
    const bool dyadic = metrics.coherent->dyadicEnabled;
    writer.Key("mode"); writer.String(causal ? (metrics.coherent->offlineReplay ?
      "offline_causal_measured_prior_hybrid" : "live_causal_measured_prior_hybrid") :
      publication ? "offline_fixed_hypothesis_publication" : "observation_only_current_cpi_reinforcement");
    writer.Key("execution_scope"); writer.String(metrics.coherent->offlineReplay ? "offline_replay" : "live");
    writer.Key("live_admission_allowed"); writer.Bool(causal);
    const char* policyName = coherentResearchPolicyName(metrics.coherent->policy);
    writer.Key("research_policy"); writer.String(policyName);
    writer.Key("requested_policy"); writer.String(policyName);
    writer.Key("executed_policy"); writer.String(policyName);
    writer.Key("capacity_exhausted"); writer.Bool(metrics.coherent->causalCapacityExhausted);
    writer.Key("production_qualified"); writer.Bool(false);
    writer.Key("available"); writer.Bool(coherentReady);
    writer.Key("reason"); writer.String(metrics.coherent->reason);
    writer.Key("coherent_history_reset"); writer.Bool(metrics.coherent->coherentHistoryReset);
    writer.Key("coherent_reset_reason"); writer.String(metrics.coherent->coherentResetReason);
    writer.Key("calibrated"); writer.Bool(false);
    writer.Key("processing_ms"); writer.Double(metrics.coherent->processingMs);
    writer.Key("pilot_coherence"); writer.Double(metrics.coherent->pilotCoherence);
    writer.Key("declared_coherent_trials"); writer.Uint64(metrics.coherent->declaredCoherentTrials);
    writer.Key("declared_noncoherent_trials"); writer.Uint64(metrics.coherent->declaredNoncoherentTrials);
    if (dyadic) {
      writer.Key("dyadic_processing_ms"); writer.Double(metrics.coherent->dyadicProcessingMs);
      writer.Key("dyadic_support_processing_ms"); writer.Double(metrics.coherent->dyadicSupportProcessingMs);
      writer.Key("dyadic_expiry"); writeDyadicObservation(writer, *metrics.coherent);
    }
    if (causal) {
      writer.Key("causal_continuation"); writer.StartObject();
      writer.Key("frozen_hypotheses"); writer.Uint64(metrics.coherent->causalFrozen);
      writer.Key("pending_trial_capacity"); writer.Uint64(metrics.coherent->causalPendingTrialCapacity);
      writer.Key("pending_retention_policy"); writer.String("rolling_prior_frozen_until_due_or_reset_v1");
      writer.Key("disposition_schema"); writer.String("causal-due-dispositions-v1");
      writer.Key("due_frozen_candidates"); writer.Uint64(metrics.coherent->causalDue);
      writer.Key("tested_frozen_candidates"); writer.Uint64(metrics.coherent->causalObservations.size());
      writer.Key("evaluated_frozen_candidates"); writer.Uint64(metrics.coherent->causalEvaluated);
      writer.Key("evaluated_frozen_candidates_semantics"); writer.String("attempted_token_dispatch_including_refused");
      writer.Key("due_disposition_complete"); writer.Bool(metrics.coherent->dueDispositionComplete());
      writer.Key("due_exclusion_capacity"); writer.Uint(CoherentIntegrationMetrics::causalEndpointCapacity);
      writer.Key("due_exclusions_omitted"); writer.Uint64(metrics.coherent->causalDueExclusionsOmitted);
      writer.Key("cancelled_token_capacity"); writer.Uint(CoherentIntegrationMetrics::causalCancellationCapacity);
      writer.Key("cancelled_frozen_candidates"); writer.Uint64(metrics.coherent->causalCancelled);
      writer.Key("cancelled_tokens_omitted"); writer.Uint64(metrics.coherent->causalCancelledOmitted);
      const auto terminalTokens=[&](const char* name,const auto& tokens) {
        writer.Key(name);writer.StartArray();
        for(const auto& token:tokens) {
          writer.StartObject();writer.Key("track_id");writer.String(token.trackId.c_str());
          writer.Key("epoch_exact");writer.String(std::to_string(token.epoch).c_str());
          writer.Key("frozen_sequence_exact");writer.String(std::to_string(token.frozenSequence).c_str());
          writer.Key("due_sequence_exact");writer.String(std::to_string(token.dueSequence).c_str());
          writer.Key("depth");writer.Uint(token.depth);writer.Key("cell");writer.Uint64(token.cell);
          writer.Key("endpoint_model");writer.Uint(token.endpointModel);
          writer.Key("reason");writer.String(token.reason);writer.Key("attempted");writer.Bool(token.attempted);
          writer.EndObject();
        }
        writer.EndArray();
      };
      terminalTokens("due_exclusions",metrics.coherent->causalDueExclusions);
      terminalTokens("cancelled_tokens",metrics.coherent->causalCancelledTokens);
      writer.Key("accepted_frozen_candidates"); writer.Uint64(metrics.coherent->causalAccepted);
      writer.Key("consumed_frozen_candidates"); writer.Uint64(metrics.coherent->causalConsumed.size());
      writer.Key("ordinary_measurement_preferred_candidates");
      writer.Uint64(metrics.coherent->causalOrdinaryPreferred);
      writer.Key("alternate_endpoint_not_selected_candidates");
      writer.Uint64(metrics.coherent->causalAlternateNotSelected);
      writer.Key("tracker_gate_rejected_candidates");
      writer.Uint64(metrics.coherent->causalTrackerGateRejected);
      writer.Key("track_unavailable_candidates");
      writer.Uint64(metrics.coherent->causalTrackUnavailable);
      writer.Key("refused_frozen_candidates"); writer.Uint64(metrics.coherent->causalRefused);
      writer.Key("charged_trials"); writer.Uint64(metrics.coherent->causalChargedTrials);
      writer.Key("charged_trials_authoritative"); writer.Bool(false);
      writer.Key("endpoint_trial_capacity"); writer.Uint(CoherentIntegrationMetrics::causalEndpointCapacity);
      writer.Key("charge_policy"); writer.String("frozen_all_depth_cohort_capacity_v1");
      writer.Key("maximum_issued_identities_per_depth_per_freeze"); writer.Uint(32);
      writer.Key("endpoint_policy"); writer.String("prior_constant_doppler_and_acceleration_v1");
      writer.Key("phase_prediction_policy"); writer.String("prior_single_residual_curvature_with_frozen_frequency_transport_v1");
      writer.Key("additional_future_rate_trials"); writer.Uint(0);
      writer.Key("maximum_endpoint_models_per_identity_depth"); writer.Uint(CoherentIntegrationMetrics::causalEndpointModels);
      writer.Key("continuation_family_pfa"); writer.Double(metrics.coherent->nominalPfa / 4.);
      writer.Key("joint_budget_policy"); writer.String(integration::CausalContinuationCohort::jointPolicy);
      writer.Key("endpoint_planned_trials"); writer.Uint64(metrics.coherent->causalEndpointPlannedTrials);
      writer.Key("endpoint_planned_pfa"); writer.Double(metrics.coherent->causalEndpointPlannedPfa);
      writer.Key("ordinary_pfa_fraction"); writer.Double(metrics.ordinaryPfaFraction);
      writer.Key("continuation_pfa_fraction"); writer.Double(integration::CausalContinuationCohort::continuationFraction);
      writer.Key("issued_by_depth"); writer.StartArray();
      for (const auto count : metrics.coherent->causalIssuedByDepth) writer.Uint(count);
      writer.EndArray();
      writer.Key("issued_identities_by_depth"); writer.StartArray();
      for (const auto count : metrics.coherent->causalIssuedIdentitiesByDepth) writer.Uint(count);
      writer.EndArray();
      writer.Key("depths"); writer.StartArray();
      for (const auto depth : {2u, 4u, 8u}) writer.Uint(depth);
      writer.EndArray();
      writer.Key("cancelled_trials_refunded"); writer.Bool(false);
      writer.Key("deduplicated_trials_refunded"); writer.Bool(false);
      writer.Key("refused_trials_refunded"); writer.Bool(false);
      writer.Key("error_control_scope"); writer.String("per_endpoint_only_no_lifetime_fwer_claim");
      writer.Key("ordinary_power_budget_scope"); writer.String("per_cut_all_power_families");
      writer.Key("continuation_budget_scope"); writer.String("reserved_endpoint_family_union_with_each_ordinary_cut_not_map_or_lifetime_fwer");
      writer.Key("null_calibration"); writer.String("conditional_valid_null_required_empirical_calibration_not_claimed");
      writer.Key("full_family_audit_trials"); writer.Uint64(metrics.coherent->causalFullFamilyAuditTrials);
      writer.Key("charge_reason"); writer.String("frozen_cohort_seed_depth_model_reservation_no_refunds_uncalibrated");
      writer.Key("admission_threshold"); writer.String("frozen_test_threshold");
      writer.Key("work_bound"); writer.Uint64(metrics.coherent->causalWorkBound);
      writer.Key("work_capacity"); writer.Uint64(metrics.coherent->causalWorkCapacity);
      writer.Key("work_capacity_exceeded_frames"); writer.Uint64(metrics.coherent->causalWorkCapacityExceededFrames);
      writer.Key("prior_work_capacity_exceeded_frames"); writer.Uint64(metrics.coherent->causalPriorWorkCapacityExceededFrames);
      writer.Key("projection_workers"); writer.Uint(CoherentIntegrationMetrics::causalWorkers);
      writer.Key("selection_policy"); writer.String("causal-sparse-prior-fixed-beam-coherent-motion-phase-max-v4");
      writer.Key("dense_reduction_cells"); writer.Uint64(0);
      writer.Key("retained_history_bytes_bound"); writer.Uint64(metrics.coherent->causalHistoryBytes);
      writer.Key("prior_selection_cells"); writer.Uint64(metrics.coherent->causalPriorCells);
      writer.Key("prior_score_reuse"); writer.String("shared_identity_depth_motion_before_endpoint_preview_v1");
      writer.Key("prior_phase_trials"); writer.Uint64(metrics.coherent->causalPriorPhaseTrials);
      writer.Key("prior_evaluated_phases"); writer.Uint64(metrics.coherent->causalPriorEvaluatedPhases);
      writer.Key("prior_valid_phase_cuts"); writer.Uint64(metrics.coherent->causalPriorValidPhaseCuts);
      writer.Key("prior_motion_trials"); writer.Uint64(metrics.coherent->causalPriorMotionTrials);
      writer.Key("prior_evaluated_motions"); writer.Uint64(metrics.coherent->causalPriorEvaluatedMotions);
      writer.Key("prior_supported_motions"); writer.Uint64(metrics.coherent->causalPriorSupportedMotions);
      writer.Key("prior_endpoint_preview_trials"); writer.Uint64(metrics.coherent->causalPriorEndpointPreviewTrials);
      writer.Key("prior_evaluated_endpoint_previews"); writer.Uint64(metrics.coherent->causalPriorEvaluatedEndpointPreviews);
      writer.Key("prior_reselected_motions"); writer.Uint64(metrics.coherent->causalPriorReselectedMotions);
      writer.Key("prior_refused_jobs"); writer.Uint64(metrics.coherent->causalPriorRefusals.size());
      writer.Key("prior_selection_work_bound"); writer.Uint64(metrics.coherent->causalPriorWorkBound);
      writer.Key("prior_selection_work_capacity"); writer.Uint64(metrics.coherent->causalPriorSelectionWorkCapacity);
      writer.Key("selection_workers"); writer.Uint(CoherentIntegrationMetrics::causalWorkers);
      writer.Key("births_allowed"); writer.Bool(false);
      writer.Key("confirmation_credit_allowed"); writer.Bool(true);
      writer.Key("confirmation_credit_policy"); writer.String("canonical_disjoint_support_m_of_n_no_forced_promotion");
      writer.Key("reduced_charge_calibrated"); writer.Bool(false);
      const auto evidence = [&](const Detection::Evidence& support) {
        rapidjson::Document document;
        auto value = Detection::evidence_json(support, document.GetAllocator()); value.Accept(writer);
      };
      const auto cohortId = [&](const integration::CausalContinuationCohort& cohort) {
        writer.Key("cohort_id"); writer.StartObject();
        writer.Key("epoch_exact"); writer.String(std::to_string(cohort.epoch).c_str());
        writer.Key("frozen_sequence_exact"); writer.String(std::to_string(cohort.frozenSequence).c_str());
        writer.EndObject();
      };
      const auto charge = [&](const auto& cohort) {
        if (!cohort) throw std::logic_error("Causal receipt lacks immutable cohort");
        cohortId(*cohort);
        writer.Key("frozen_trial_charge"); writer.Uint(cohort->reservedTrials);
        writer.Key("frozen_test_pfa"); writer.Double(cohort->testPfa);
      };
      const auto phasePrediction = [&](const auto& value) {
        writer.Key("residual_doppler_rate_hz_per_second"); writer.Double(value.residualDopplerRate);
        writer.Key("future_residual_frequency_shift_hz"); writer.Double(value.residualFrequencyShift);
      };
      writer.Key("seed_funnel"); writer.StartObject();
      const auto& seeds=metrics.coherent->causalSeedDiagnostics;
      writer.Key("available"); writer.Bool(seeds.available);
      writer.Key("scope"); writer.String("post_tracker_pre_freeze_population");
      writer.Key("sample_capacity"); writer.Uint(32);
      writer.Key("samples_truncated"); writer.Bool(seeds.tracks>seeds.samples.size());
      for(const auto& field:std::initializer_list<std::pair<const char*,uint64_t>>{
          {"tracks",seeds.tracks},{"eligible",seeds.eligible},{"state_not_seed_eligible",seeds.stateRejected},
          {"credited_ordinary_prior_unavailable",seeds.confirmationRejected},{"current_not_measured",seeds.sourceRejected},
          {"evidence_invalid_or_unavailable",seeds.evidenceRejected},{"not_ordinary_power",seeds.coherentSourceRejected},
          {"seed_capacity",seeds.capacityRejected},{"current_lineage_mismatch",metrics.coherent->causalSeedLineageRejected},
          {"identity_rejected",metrics.coherent->causalSeedIdentityRejected},
          {"minimum_credits",seeds.minimumCredits},{"maximum_updates",seeds.maximumUpdates},
          {"deletion_misses",seeds.deletionMisses},{"tentative_expired",seeds.tentativeExpired},
          {"inactivity_deleted",seeds.inactivityDeleted}}) {
        writer.Key(field.first); writer.Uint64(field.second);
      }
      writer.Key("samples"); writer.StartArray();
      for(const auto& sample:seeds.samples) {
        writer.StartObject(); writer.Key("track_id"); writer.String(sample.id.c_str());
        writer.Key("state"); writer.String(sample.state.c_str());
        writer.Key("exclusion"); writer.String(sample.exclusion);
        writer.Key("ever_confirmed"); writer.Bool(sample.everConfirmed);
        writer.Key("measured"); writer.Bool(sample.measured);
        writer.Key("lineage_known"); writer.Bool(sample.lineageKnown);
        writer.Key("updates"); writer.Uint64(sample.updates);
        writer.Key("measurements"); writer.Uint64(sample.measurements);
        writer.Key("independent_credits_in_window"); writer.Uint64(sample.credits);
        writer.Key("remaining_tentative_updates"); writer.Uint64(sample.remainingUpdates);
        writer.Key("credit_high_water_sequence_exact"); writer.String(std::to_string(sample.highWaterSequence).c_str());
        writer.Key("credit_age_cpis_exact"); writer.String(std::to_string(sample.creditAgeCpis).c_str());
        writer.Key("measurement_depth"); writer.Uint(sample.evidenceDepth); writer.EndObject();
      }
      writer.EndArray(); writer.EndObject();
      writer.Key("frozen_cohort");
      if (!metrics.coherent->causalFrozenCohort) writer.Null();
      else {
        const auto& cohort = *metrics.coherent->causalFrozenCohort;
        writer.StartObject(); cohortId(cohort);
        writer.Key("planned_track_ids"); writer.StartArray();
        for (const auto& id : cohort.plannedTrackIds) writer.String(id.c_str());
        writer.EndArray();
        writer.Key("planned_identity_count"); writer.Uint(cohort.plannedTrackIds.size());
        writer.Key("reserved_depths"); writer.StartArray();
        for (const auto depth : integration::CausalContinuationCohort::depths) writer.Uint(depth);
        writer.EndArray();
        writer.Key("reserved_endpoint_models"); writer.StartArray();
        for (uint32_t model = 0; model < integration::CausalContinuationCohort::endpointModels; ++model) writer.Uint(model);
        writer.EndArray();
        writer.Key("reserved_trials"); writer.Uint(cohort.reservedTrials);
        writer.Key("continuation_family_pfa"); writer.Double(cohort.familyPfa);
        writer.Key("frozen_test_pfa"); writer.Double(cohort.testPfa);
        writer.Key("span_samples_exact"); writer.String(std::to_string(cohort.spanSamples).c_str());
        writer.Key("hop_samples_exact"); writer.String(std::to_string(cohort.hopSamples).c_str());
        writer.Key("due_sequences_exact"); writer.StartArray();
        if (cohort.spanSamples && cohort.hopSamples)
          for (const auto due : cohort.dueSequences) writer.String(std::to_string(due).c_str());
        writer.EndArray(); writer.EndObject();
      }
      writer.Key("issued_hypotheses"); writer.StartArray();
      for (const auto& issued : metrics.coherent->causalIssuances) {
        writer.StartObject(); writer.Key("track_id"); writer.String(issued.trackId.c_str());
        charge(issued.cohort);
        phasePrediction(issued);
        writer.Key("source_cell"); writer.Uint64(issued.sourceCell);
        writer.Key("future_cell"); writer.Uint64(issued.futureCell);
        writer.Key("endpoint_model"); writer.Uint(issued.endpointModel);
        writer.Key("measurement_delay_bins"); writer.Double(issued.delay);
        writer.Key("measurement_doppler_hz"); writer.Double(issued.doppler);
        writer.Key("hypothesis"); writer.Uint64(issued.hypothesis);
        writer.Key("physical_beam"); writer.Uint(issued.beam);
        writer.Key("residual_phase_trial"); writer.Uint(issued.phase);
        writer.Key("depth"); writer.Uint(issued.prior.depth);
        writer.Key("delay_motion"); writer.Int(issued.prior.delayMotion);
        writer.Key("doppler_motion"); writer.Int(issued.prior.dopplerMotion);
        writer.Key("epoch_exact"); writer.String(std::to_string(issued.prior.epoch).c_str());
        writer.Key("frozen_sequence_exact"); writer.String(std::to_string(issued.prior.newestSequence).c_str());
        writer.Key("frozen_end_sample_exact"); writer.String(std::to_string(issued.prior.endSamples[0]).c_str());
        writer.Key("due_sequence_exact"); writer.String(std::to_string(issued.dueSequence).c_str());
        writer.Key("raw_fresh_latency_cpis"); writer.Uint64(issued.dueSequence - issued.prior.newestSequence);
        const auto exact = [&](const char* name, const auto& values) {
          writer.Key(name); writer.StartArray();
          for (uint32_t age = 0; age < issued.prior.depth; ++age)
            writer.String(std::to_string(values[age]).c_str());
          writer.EndArray();
        };
        exact("prior_support_sequences_exact", issued.prior.sequences);
        exact("prior_support_first_samples_exact", issued.prior.firstSamples);
        exact("prior_support_end_samples_exact", issued.prior.endSamples);
        writer.EndObject();
      }
      writer.EndArray();
      writer.Key("prior_refusals"); writer.StartArray();
      for (const auto& refused : metrics.coherent->causalPriorRefusals) {
        writer.StartObject(); writer.Key("track_id"); writer.String(refused.trackId.c_str());
        writer.Key("reason"); writer.String(refused.reason.c_str());
        writer.Key("detail"); writer.String(refused.detail.c_str());
        writer.Key("source_cell"); writer.Uint64(refused.sourceCell);
        writer.Key("future_cell"); writer.Uint64(refused.futureCell);
        writer.Key("depth"); writer.Uint(refused.depth);
        writer.Key("physical_beam"); writer.Uint(refused.beam);
        writer.Key("delay_motion"); writer.Int(refused.motion.delay);
        writer.Key("doppler_motion"); writer.Int(refused.motion.doppler);
        writer.Key("evaluated_phases"); writer.Uint(refused.evaluatedPhases);
        writer.Key("valid_phase_cuts"); writer.Uint(refused.validPhaseCuts);
        writer.EndObject();
      }
      writer.EndArray();
      writer.Key("accepted_continuations"); writer.StartArray();
      for (const auto& accepted : metrics.coherent->causalMeasurements) {
        writer.StartObject(); writer.Key("track_id"); writer.String(accepted.trackId.c_str());
        writer.Key("fate"); writer.String(accepted.fate);
        charge(accepted.cohort);
        phasePrediction(accepted);
        writer.Key("frozen_sequence_exact"); writer.String(std::to_string(accepted.frozenSequence).c_str());
        writer.Key("cell"); writer.Uint64(accepted.cell);
        writer.Key("endpoint_model"); writer.Uint(accepted.endpointModel);
        writer.Key("measurement_delay_bins"); writer.Double(accepted.delay);
        writer.Key("measurement_doppler_hz"); writer.Double(accepted.doppler);
        writer.Key("measurement_evidence"); evidence(accepted.evidence); writer.EndObject();
      }
      writer.EndArray();
      writer.Key("consumed_continuations"); writer.StartArray();
      for (const auto& consumed : metrics.coherent->causalConsumed) {
        writer.StartObject(); writer.Key("track_id"); writer.String(consumed.id.c_str());
        charge(consumed.cohort);
        phasePrediction(consumed);
        writer.Key("frozen_sequence_exact"); writer.String(std::to_string(consumed.frozenSequence).c_str());
        writer.Key("cell"); writer.Uint64(consumed.cell);
        writer.Key("endpoint_model"); writer.Uint(consumed.endpointModel);
        writer.Key("measurement_delay_bins"); writer.Double(consumed.delay);
        writer.Key("measurement_doppler_hz"); writer.Double(consumed.doppler);
        writer.Key("timestamp"); writer.Uint64(consumed.timestampMs);
        writer.Key("previous_state"); writer.String(consumed.previousState.c_str());
        writer.Key("state"); writer.String(consumed.state.c_str());
        writer.Key("independent_confirmation_credit"); writer.Bool(consumed.independentCredit);
        writer.Key("retained_after_update"); writer.Bool(consumed.retained);
        writer.Key("measurement_evidence"); evidence(consumed.evidence); writer.EndObject();
      }
      writer.EndArray();
      writer.Key("observations"); writer.StartArray();
      for (const auto& observed : metrics.coherent->causalObservations) {
        writer.StartObject(); writer.Key("track_id"); writer.String(observed.trackId.c_str());
        charge(observed.cohort);
        phasePrediction(observed);
        writer.Key("frozen_sequence"); writer.Uint64(observed.frozenSequence);
        writer.Key("frozen_sequence_exact"); writer.String(std::to_string(observed.frozenSequence).c_str());
        writer.Key("frozen_end_sample_exact"); writer.String(std::to_string(observed.frozenEndSample).c_str());
        writer.Key("epoch"); writer.Uint64(observed.support.epoch);
        writer.Key("epoch_exact"); writer.String(std::to_string(observed.support.epoch).c_str());
        writer.Key("newest_sequence_exact"); writer.String(std::to_string(observed.support.newestSequence).c_str());
        writer.Key("depth"); writer.Uint(observed.support.depth);
        writer.Key("cell"); writer.Uint64(observed.cell);
        writer.Key("endpoint_model"); writer.Uint(observed.endpointModel);
        const auto exact = [&](const char* name, const auto& values) {
          writer.Key(name); writer.StartArray();
          for (uint32_t age = 0; age < observed.support.depth; ++age)
            writer.String(std::to_string(values[age]).c_str());
          writer.EndArray();
        };
        exact("support_sequences_exact", observed.support.sequences);
        exact("support_first_samples_exact", observed.support.firstSamples);
        exact("support_end_samples_exact", observed.support.endSamples);
        writer.Key("cut_power"); writer.Double(observed.power);
        writer.Key("training_sum"); writer.Double(observed.trainingSum);
        writer.Key("training_count"); writer.Uint(observed.trainingCount);
        writer.Key("cfar_passed"); writer.Bool(observed.power > observed.frozenTestThreshold);
        writer.Key("full_audit_threshold"); writer.Double(observed.fullAuditThreshold);
        writer.Key("frozen_test_threshold"); writer.Double(observed.frozenTestThreshold);
        writer.Key("full_audit_ratio"); writer.Double(std::min(std::numeric_limits<double>::max(), observed.power / observed.fullAuditThreshold));
        writer.Key("frozen_test_ratio"); writer.Double(std::min(std::numeric_limits<double>::max(), observed.power / observed.frozenTestThreshold));
        writer.Key("neighbor_diagnostics"); writer.StartObject();
        writer.Key("diagnostic_only"); writer.Bool(true);
        writer.Key("statistic"); writer.String("fixed_operator_power_over_center_threshold_not_neighbor_cfar");
        writer.Key("geometry"); writer.String("existing_range_row_and_doppler_column_cross");
        writer.Key("local_delay_radius"); writer.Uint(2);
        writer.Key("local_doppler_radius"); writer.Uint(1);
        const auto peak = [&](const char* name, const auto& value) {
          writer.Key(name); writer.StartObject();
          writer.Key("valid_samples"); writer.Uint(value.samples);
          writer.Key("delay_offset_bins"); writer.Int(value.delayOffset);
          writer.Key("doppler_offset_rows"); writer.Int(value.dopplerOffset);
          writer.Key("power"); writer.Double(value.power);
          writer.Key("center_threshold_ratio"); writer.Double(std::min(
            std::numeric_limits<double>::max(), value.power / observed.frozenTestThreshold));
          writer.EndObject();
        };
        peak("patch_peak", observed.patchPeak); peak("local_peak", observed.localPeak);
        writer.EndObject();
        writer.EndObject();
      }
      writer.EndArray();
      writer.EndObject();
    }
    if (publication) {
      writer.Key("nominal_pfa"); writer.Double(metrics.coherent->nominalPfa);
      writer.Key("upstream_spatial_trials"); writer.Double(metrics.coherent->upstreamSpatialTrials);
      writer.Key("power_family_pfa"); writer.Double(metrics.coherent->nominalPfa * .5);
      writer.Key("power_family_per_spatial_trial_pfa");
      writer.Double(metrics.coherent->nominalPfa * .5 / metrics.coherent->upstreamSpatialTrials);
      writer.Key("coherent_family_pfa"); writer.Double(metrics.coherent->nominalPfa * .5);
      writer.Key("fixed_union");
      if (!metrics.coherent->publication) writer.Null();
      else {
        const auto& fixed = *metrics.coherent->publication;
        writer.StartObject();
        writer.Key("reason"); writer.String(fixed.reason.c_str());
        writer.Key("complete"); writer.Bool(fixed.complete);
        writer.Key("selection_policy"); writer.String(fixed.selectionPolicy);
        writer.Key("pfa_scope"); writer.String("per_native_cut_hypothesis_family_not_map_fwer");
        writer.Key("declared_hypotheses"); writer.Uint64(fixed.declaredTrials);
        writer.Key("declared_search_trials"); writer.Uint64(fixed.declaredSearchTrials);
        writer.Key("selected_cells"); writer.Uint64(fixed.selectedCells);
        writer.Key("omitted_cells"); writer.Uint64(fixed.omittedCells);
        writer.Key("selected_search_trials"); writer.Uint64(fixed.selectedSearchTrials);
        writer.Key("omitted_search_trials"); writer.Uint64(fixed.omittedSearchTrials);
        writer.Key("projected_hypotheses"); writer.Uint64(fixed.projectedHypotheses);
        writer.Key("gpu_ranked_banks"); writer.Uint(fixed.gpuRankedBanks);
        writer.Key("matched_gpu_families"); writer.Uint64(fixed.matchedGpuFamilies);
        writer.Key("matched_gpu_phases"); writer.Uint64(fixed.matchedGpuPhases);
        writer.Key("matched_cpu_families"); writer.Uint64(fixed.matchedCpuFamilies);
        writer.Key("candidate_capacity"); writer.Uint64(fixed.candidateCapacity);
        writer.Key("selected_bank_cells"); writer.StartArray();
        for (auto count : fixed.selectedBankCells) writer.Uint64(count);
        writer.EndArray();
        writer.Key("omitted_bank_cells"); writer.StartArray();
        for (auto count : fixed.omittedBankCells) writer.Uint64(count);
        writer.EndArray();
        writer.Key("selected_subthreshold_bank_cells"); writer.StartArray();
        for (auto count : fixed.selectedSubthresholdBankCells) writer.Uint64(count);
        writer.EndArray();
        writer.Key("hypothesis_pfa"); writer.Double(fixed.hypothesisPfa);
        writer.Key("evaluated"); writer.Uint64(fixed.evaluated);
        writer.Key("accepted_events"); writer.Uint64(fixed.acceptedEvents);
        writer.Key("interpolated_events"); writer.StartArray();
        for (auto count : fixed.interpolatedEvents) writer.Uint64(count);
        writer.EndArray();
        writer.Key("interpolation_rejected"); writer.StartArray();
        for (auto count : fixed.interpolationRejected) writer.Uint64(count);
        writer.EndArray();
        writer.Key("candidate_bank_cells"); writer.StartArray();
        for (auto count : fixed.candidateBankCells) writer.Uint64(count);
        writer.EndArray();
        writer.Key("work_bound"); writer.Uint64(fixed.workBound);
        writer.Key("byte_bound"); writer.Uint64(fixed.byteBound);
        writer.Key("milliseconds"); writer.Double(fixed.milliseconds);
        writer.Key("routing_peak_diagnostics"); writer.StartObject();
        writer.Key("available"); writer.Bool(fixed.routingPeakDiagnosticsAvailable);
        writer.Key("reason"); writer.String(fixed.routingPeakDiagnosticsReason);
        writer.Key("limit_per_depth"); writer.Uint(4096);
        writer.Key("statistic"); writer.String("uncalibrated_coherent_maximum_cfar_ratio");
        writer.Key("banks"); writer.StartArray();
        for (size_t index = 0; index < 3; ++index) {
          const auto& bank = metrics.coherent->banks[index];
          writer.StartObject(); writer.Key("depth"); writer.Uint(2u << index);
          writer.Key("total_nominations"); writer.Uint64(fixed.routingPeakTotals[index]);
          writer.Key("peaks"); writer.StartArray();
          for (size_t rank = 0; rank < fixed.routingPeaks[index].size(); ++rank) {
            const auto& peak = fixed.routingPeaks[index][rank];
            const auto row = peak.cell / bank.map->cols(), column = peak.cell % bank.map->cols();
            writer.StartObject(); writer.Key("rank"); writer.Uint64(rank + 1);
            writer.Key("row"); writer.Uint64(row); writer.Key("column"); writer.Uint64(column);
            writer.Key("delay"); writer.Double(bank.map->delay[column]);
            writer.Key("doppler"); writer.Double(bank.map->doppler[row]);
            writer.Key("routing_score"); writer.Double(peak.ratio); writer.EndObject();
          }
          writer.EndArray(); writer.EndObject();
        }
        writer.EndArray(); writer.EndObject();
        writer.Key("selected_cut_diagnostics"); writer.StartArray();
        const auto columns = metrics.coherent->banks[0].map ? metrics.coherent->banks[0].map->cols() : 0;
        for (const auto& cut : fixed.selectedCuts) {
          writer.StartObject();
          writer.Key("row"); writer.Uint64(columns ? cut.cell / columns : 0);
          writer.Key("column"); writer.Uint64(columns ? cut.cell % columns : 0);
          writer.Key("depth"); writer.Uint(cut.depth);
          writer.Key("delay"); writer.Double(cut.delay);
          writer.Key("doppler"); writer.Double(cut.doppler);
          writer.Key("selection_ratio"); writer.Double(cut.selectionRatio);
          writer.Key("selection_statistic"); writer.String("uncalibrated_coherent_maximum_cfar_ratio");
          writer.Key("beam"); writer.Uint(cut.beam);
          writer.Key("delay_motion"); writer.Int(cut.family.motion.delay);
          writer.Key("doppler_motion"); writer.Int(cut.family.motion.doppler);
          writer.Key("phase_count"); writer.Uint(cut.phases);
          writer.Key("evaluated_phases"); writer.Uint(cut.evaluatedPhases);
          writer.Key("best_phase"); if (cut.bestPhase == UINT32_MAX) writer.Null(); else writer.Uint(cut.bestPhase);
          writer.Key("candidate_phase"); if (cut.candidatePhase == UINT32_MAX) writer.Null(); else writer.Uint(cut.candidatePhase);
          writer.Key("coherent_ratio"); writer.Double(cut.coherentRatio);
          writer.Key("coherent_power"); writer.Double(cut.coherentPower);
          writer.Key("training_sum"); writer.Double(cut.trainingSum);
          writer.Key("training_cells"); writer.Uint(cut.trainingCells);
          writer.Key("fate"); writer.String(cut.fate);
          writer.EndObject();
        }
        writer.EndArray();
        writer.EndObject();
      }
    }
    writer.Key("banks"); writer.StartArray();
    for (std::size_t index = 0; index < metrics.coherent->banks.size(); ++index) {
      const auto& bank = metrics.coherent->banks[index];
      writer.StartObject(); writer.Key("depth"); writer.Uint(bank.depth);
      writer.Key("search_policy"); writer.String(bank.searchPolicy);
      writer.Key("ready"); writer.Bool(bank.ready);
      writer.Key("valid_cells"); writer.Uint64(std::count(bank.valid.begin(), bank.valid.end(), uint8_t(1)));
      writer.Key("evaluated_cells"); writer.Uint64(metrics.coherent->evaluatedCells[index]);
      writer.Key("accepted_cells"); writer.Uint64(metrics.coherent->acceptedCells[index]);
      writer.Key("maximum_cut_to_threshold"); writer.Double(metrics.coherent->maximumCutToThreshold[index]);
      writer.Key("published_detections"); writer.Uint64(metrics.coherent->publishedDetections[index]);
      writer.Key("publication_key_rejected"); writer.Uint64(metrics.coherent->publicationKeyRejected[index]);
      writer.Key("publication_power_overlap_rejected"); writer.Uint64(metrics.coherent->publicationPowerOverlapRejected[index]);
      writer.Key("publication_centroid_rejected"); writer.Uint64(metrics.coherent->publicationCentroidRejected[index]);
      writer.Key("reinforced_current_detections"); writer.Uint64(metrics.coherent->reinforcedCurrentDetections[index]);
      writer.Key("training_statistic"); writer.String(publication && coherentReady && bank.ready ? "all_fixed_beam_motion_phase_complex_sums" : metrics.coherent->matchedTraining[index].empty() ?
        "unavailable_nc_fallback" : "cut_fixed_beam_motion_phase_complex_sum");
      writer.Key("ranked_cells"); writer.Uint64(metrics.coherent->rankedCells[index]);
      writer.Key("matched_candidates"); writer.Uint64(metrics.coherent->matchedCandidates[index]);
      writer.Key("matched_samples"); writer.Uint64(metrics.coherent->matchedSamples[index]);
      writer.Key("matched_work_bound"); writer.Uint64(metrics.coherent->matchedWorkBound[index]);
      writer.Key("matched_training_ms"); writer.Double(metrics.coherent->matchedMilliseconds[index]);
      writer.Key("candidate_fates"); writer.StartArray();
      for (const auto& candidate : metrics.coherent->candidateFates[index]) {
        const auto cell = uint64_t(candidate.row) * bank.map->cols() + candidate.column;
        writer.StartObject();
        writer.Key("row"); writer.Uint(candidate.row); writer.Key("column"); writer.Uint(candidate.column);
        writer.Key("delay"); writer.Double(candidate.delay); writer.Key("doppler_hz"); writer.Double(candidate.doppler);
        writer.Key("beam"); writer.Uint(candidate.beam);
        writer.Key("delay_motion"); writer.Int(bank.motion[cell].delay);
        writer.Key("doppler_motion"); writer.Int(bank.motion[cell].doppler);
        writer.Key("phase_trial");
        if (cell < bank.phaseTrial.size()) writer.Uint(bank.phaseTrial[cell]); else writer.Null();
        // Existing bounded candidates only: never add a truth-selected cell or
        // revisit the detector. Missing numerical diagnostics remain explicit.
        writer.Key("coherence");
        if (cell < bank.coherence.size() && std::isfinite(bank.coherence[cell])) writer.Double(bank.coherence[cell]);
        else writer.Null();
        writer.Key("white_range_noise_gain");
        if (cell < bank.whiteRangeNoiseGain.size() && std::isfinite(bank.whiteRangeNoiseGain[cell]))
          writer.Double(bank.whiteRangeNoiseGain[cell]);
        else writer.Null();
        const auto lineage = bank.lineageAt(cell);
        writer.Key("lineage"); writer.StartObject();
        writer.Key("history_epoch_exact"); writer.String(std::to_string(lineage.epoch).c_str());
        writer.Key("newest_sequence_exact"); writer.String(std::to_string(lineage.newestSequence).c_str());
        writer.Key("depth"); writer.Uint(lineage.depth);
        writer.Key("sample_rate_hz"); writer.Uint(bank.sampleRateHz);
        const auto exactSupport = [&](const char* name, const std::array<uint64_t, 8>& values) {
          writer.Key(name); writer.StartArray();
          for (uint32_t age = 0; age < lineage.depth; ++age)
            writer.String(std::to_string(values[age]).c_str());
          writer.EndArray();
        };
        exactSupport("support_sequences_exact", lineage.sequences);
        exactSupport("support_first_samples_exact", lineage.firstSamples);
        exactSupport("support_end_samples_exact", lineage.endSamples);
        writer.EndObject();
        writer.Key("cut_power"); writer.Double(candidate.power);
        writer.Key("threshold"); writer.Double(candidate.threshold);
        writer.Key("cut_to_threshold"); writer.Double(candidate.ratio);
        writer.Key("fate"); writer.String(candidate.fate);
        writer.Key("overlap"); writer.Bool(candidate.overlap);
        writer.Key("competing_bank");
        if (candidate.overlap) writer.Uint(candidate.competingBank); else writer.Null();
        writer.Key("final_delay"); writer.Double(candidate.finalDelay);
        writer.Key("final_doppler_hz"); writer.Double(candidate.finalDoppler);
        writer.EndObject();
      }
      writer.EndArray();
      if (bank.map) {
        writer.Key("noise_level_db"); writer.Double(bank.map->noisePower);
        writer.Key("peak_above_mean_db"); writer.Double(bank.map->maxPower);
        const auto maximum = bank.coherence.empty() ? 0.0 :
          *std::max_element(bank.coherence.begin(), bank.coherence.end());
        writer.Key("maximum_coherence"); writer.Double(maximum);
      }
      writer.Key("gpu_reduction"); writer.Bool(bank.gpuReductionExecuted);
      writer.Key("direct_fir_resident_tiles"); writer.Uint64(bank.directFirResidentTiles);
      writer.Key("direct_fir_attempted_tiles"); writer.Uint64(bank.directFirAttemptedTiles);
      writer.Key("direct_fir_host_prepared_tiles"); writer.Uint64(bank.directFirHostPreparedTiles);
      writer.Key("direct_fir_last_generation_exact"); writer.String(std::to_string(bank.directFirLastGeneration).c_str());
      writer.Key("direct_fir_host_repair_profiles"); writer.Uint64(bank.directFirHostRepairProfiles);
      // The producer attributes each fenced batch's transfer payload to one bank.
      writer.Key("direct_fir_input_bytes"); writer.Uint64(bank.directFirInputBytes);
      writer.Key("direct_fir_reduced_readback_bytes"); writer.Uint64(bank.directFirReducedReadbackBytes);
      writer.Key("spatial_cpu"); writer.Bool(bank.spatialCpuExecuted);
      writer.Key("gpu_status"); writer.Uint(uint32_t(bank.gpuReductionStatus));
      writer.Key("request_bytes"); writer.Uint64(bank.reductionRequestBytes);
      writer.Key("request_paths"); writer.Uint64(bank.reductionRequestPaths);
      writer.Key("request_samples"); writer.Uint64(bank.reductionRequestSamples);
      writer.Key("reduction_failure"); writer.String(bank.reductionFailure.c_str());
      writer.Key("guided_beam_cells"); writer.Uint64(bank.guidedBeamCells);
      writer.Key("guided_motion_cells"); writer.Uint64(bank.guidedMotionCells);
      writer.Key("guided_supported_cells"); writer.Uint64(bank.guidedSupportedCells);
      writer.Key("guided_reselected_motion_cells"); writer.Uint64(bank.guidedReselectedMotionCells);
      writer.Key("guided_interpolation_computed"); writer.Uint64(bank.guidedInterpolationComputed);
      writer.Key("guided_interpolation_reused"); writer.Uint64(bank.guidedInterpolationReused);
      writer.Key("guided_interpolation_scratch_bytes"); writer.Uint64(bank.guidedInterpolationScratchBytes);
      writer.Key("gpu_projection_executed"); writer.Bool(bank.gpuProjectionExecuted);
      writer.Key("gpu_projection_requested_tiles"); writer.Uint64(bank.gpuProjectionRequestedTiles);
      writer.Key("gpu_projection_requested_points"); writer.Uint64(bank.gpuProjectionRequestedPoints);
      writer.Key("gpu_projection_fallback_tiles"); writer.Uint64(bank.gpuProjectionFallbackTiles);
      writer.Key("gpu_projection_fallback_points"); writer.Uint64(bank.gpuProjectionFallbackPoints);
      writer.Key("gpu_projection_tiles"); writer.Uint64(bank.gpuProjectionTiles);
      writer.Key("gpu_projection_points"); writer.Uint64(bank.gpuProjectionPoints);
      writer.Key("gpu_projection_repairs"); writer.Uint64(bank.gpuProjectionRepairs);
      writer.Key("gpu_projection_input_bytes"); writer.Uint64(bank.gpuProjectionInputBytes);
      writer.Key("gpu_projection_output_bytes"); writer.Uint64(bank.gpuProjectionOutputBytes);
      writer.Key("gpu_projection_maximum_request_bytes"); writer.Uint64(bank.gpuProjectionMaximumRequestBytes);
      writer.Key("gpu_projection_source_uploaded_bytes"); writer.Uint64(bank.gpuProjectionSourceUploadedBytes);
      writer.Key("gpu_projection_source_reused_bytes"); writer.Uint64(bank.gpuProjectionSourceReusedBytes);
      writer.Key("gpu_projection_source_resident_bytes"); writer.Uint64(bank.gpuProjectionSourceResidentBytes);
      writer.Key("gpu_projection_source_ipc_bytes"); writer.Uint64(bank.gpuProjectionSourceIpcBytes);
      writer.Key("gpu_projection_source_snapshot_bytes"); writer.Uint64(bank.gpuProjectionSourceSnapshotBytes);
      writer.Key("gpu_projection_source_retries"); writer.Uint64(bank.gpuProjectionSourceRetries);
      writer.Key("gpu_projection_source_accounted_tiles"); writer.Uint64(bank.gpuProjectionSourceAccountedTiles);
      writer.Key("gpu_projection_source_verification_bytes"); writer.Uint64(bank.gpuProjectionSourceVerificationBytes);
      writer.Key("gpu_projection_source_parent_verification_bytes"); writer.Uint64(bank.gpuProjectionSourceParentVerificationBytes);
      writer.Key("gpu_projection_source_snapshot_copied_bytes"); writer.Uint64(bank.gpuProjectionSourceSnapshotCopiedBytes);
      writer.Key("gpu_projection_source_logical_bytes"); writer.Uint64(bank.gpuProjectionSourceLogicalBytes);
      writer.Key("gpu_projection_ms"); writer.Double(bank.gpuProjectionMilliseconds);
      writer.Key("gpu_projection_packing_ms"); writer.Double(bank.gpuProjectionPackingMilliseconds);
      writer.Key("preparation_ms"); writer.Double(bank.preparationMilliseconds);
      writer.Key("guided_preparation_measured"); writer.Bool(bank.guidedPreparationMeasured);
      if (bank.guidedPreparationMeasured) {
        writer.Key("guided_preparation_setup_ms"); writer.Double(bank.guidedSetupMilliseconds);
        writer.Key("guided_preparation_rows_ms"); writer.Double(bank.guidedRowsMilliseconds);
        writer.Key("guided_preparation_gather_validate_ms"); writer.Double(bank.guidedGatherMilliseconds);
        writer.Key("guided_preparation_bank_mask"); writer.Uint(bank.guidedPreparationBankMask);
        writer.Key("guided_preparation_rows"); writer.Uint(bank.guidedPreparationRows);
        writer.Key("guided_preparation_admitted_workers"); writer.Uint64(bank.guidedPreparationAdmittedWorkers);
      }
      writer.Key("reduction_ms"); writer.Double(bank.reductionMilliseconds);
      writer.Key("admission_ms"); writer.Double(bank.admissionMilliseconds);
      writer.Key("commit_ms"); writer.Double(bank.commitMilliseconds);
      writer.EndObject();
    }
    writer.EndArray(); writer.EndObject();
  }
  writer.EndObject();
}

inline std::string annotateIntegration(std::string json,
    const std::optional<IntegrationMetrics>& integration) {
  if (!integration) return json;
  if (json.size() < 2 || json.front() != '{' || json.back() != '}')
    throw std::invalid_argument("Detector product must be a JSON object");
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writeIntegration(writer, *integration);
  json.pop_back();
  if (json.back() != '{') json += ',';
  json += "\"detector_integration\":";
  json.append(buffer.GetString(), buffer.GetSize());
  json += '}';
  return json;
}
}
