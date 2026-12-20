#ifndef MULTI_CHANNEL_COHERENT_COMBINER_H
#define MULTI_CHANNEL_COHERENT_COMBINER_H

#include "data/Map.h"
#include "data/PhaseSnapshot.h"
#include "process/detection/IntegratedCfar.h"
#include "process/integration/CoherentPathEvidence.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace blah2::integration
{

// Topology-independent, FP64 multi-channel phase-coherent combiner for
// co-located illuminator lanes sharing one coherent capture sample clock.
//
// Combines 2/4/8-CPI phase-coherent complex integration across K <= 8
// co-located RF carriers in three explicit, statistically distinct modes:
//   1. Pre-CFAR Coherent-Per-Lane GLRT (detection & track birth):
//      Computes 2/4/8-CPI phase-coherent complex sums Z_k along a shared
//      physical kinematic trajectory (excess_km, range_rate_km_s, accel_km_s2),
//      normalizes each lane by its matched range-training noise variance
//      sigma^2_{w,k}, and thresholds T_K = sum_k |Z_k|^2 / sigma^2_{w,k} with
//      the exact survival distribution of the sum of independent per-lane
//      CA-CFAR F(2, 2*M_k) (Lomax) ratios.
//   2. Causal Cross-Channel Phase-Locked Continuation (track power):
//      Freezes relative inter-channel scattering+hardware phase and causal
//      prior-frozen weights strictly from prior non-overlapping CPIs, propagates
//      deterministic beat kinematic phase -phaseDir * 2*pi*(f_k - f_0)/c * delta_rho,
//      and sums Z_k phase-coherently across BOTH time and RF channels via a unified
//      voltage CUT/training ratio (exact F(2, 2M) under independent proper complex
//      Gaussian projected samples with common variance).
//   3. Synthetic-Wideband Coherent Stepped-Frequency Focusing (adjacent lanes):
//      With calibrated direct-path inter-channel phase, searches a declared
//      sub-bin range grid delta_rho to coherently combine closely spaced
//      co-located carriers and sharpen range localization (with explicit
//      trial-factor accounting).
//
// Also exports bounded pre-CFAR / sub-threshold coherent candidates for
// downstream multi-site and multi-node fusion without mutating single-lane
// operational CFAR decisions.
class MultiChannelCoherentCombiner
{
  using WideMap = Map<std::complex<double>>;

  struct CafView {
    const WideMap* wide = nullptr;
    const PhaseSnapshot* compact = nullptr;

    uint32_t rows() const noexcept { return wide ? wide->rows() : compact->rows(); }
    uint32_t cols() const noexcept { return wide ? wide->cols() : compact->cols(); }
    const auto& delay() const noexcept { return wide ? wide->delay : compact->delay; }
    const auto& doppler() const noexcept { return wide ? wide->doppler : compact->doppler; }

    struct Row {
      const std::complex<double>* wide = nullptr;
      const std::complex<float>* compact = nullptr;
      std::complex<double> operator[](uint32_t col) const noexcept {
        return wide ? wide[col] : std::complex<double>(compact[col]);
      }
    };

    Row row(uint32_t r) const noexcept {
      return wide ? Row{wide->data[r].data(), nullptr} : Row{nullptr, compact->data[r].data()};
    }

    template<class Fn>
    void visitRows(Fn&& fn) const {
      if (wide) fn(wide->data); else fn(compact->data);
    }
  };

public:
  static constexpr double kSpeedOfLightKmS = 299792.458;
  static constexpr double kPi = 3.14159265358979323846;
  static constexpr uint32_t kMaximumLanes = 8;
  static constexpr uint32_t kMaximumDepth = 8;
  static constexpr uint32_t kMaximumSubthresholdCandidates = 64;

  struct TransmitterSite
  {
    double latitudeDeg = 0;
    double longitudeDeg = 0;
    double altitudeM = 0;
    std::string siteId;
    bool valid = false;
  };

  struct LaneDescriptor
  {
    std::string laneId;
    uint64_t frequencyHz = 0;
    uint32_t sampleRateHz = 0;
    TransmitterSite transmitter;
    // Optional calibrated static direct-path phase offset relative to lane 0
    // for synthetic-wideband stepped-frequency focusing (radians).
    double calibratedDirectPhaseRad = 0;
    // Optional calibrated static excess-path bias relative to lane 0 (km),
    // e.g. from antenna mounting height or waveform group-delay offset.
    double calibratedDelayBiasKm = 0;
  };

  enum class CausalBranchPolicy
  {
    // Evaluate both coherent and GLRT branches on the current window, applying
    // a dependence-safe Bonferroni split (p / 2, effectiveBranchTrials = 2) so
    // the combined false-alarm rate never exceeds the requested PFA even though
    // both branches share the same evaluation data.
    AdaptiveDualBranch,
    // Single fixed Causal Disjoint GLRT branch (full PFA, effectiveBranchTrials = 1).
    FixedGlrt,
    // Single fixed phase-locked coherent branch (full PFA, effectiveBranchTrials = 1).
    FixedCoherent,
    // Select coherent vs GLRT strictly from frozen prior metadata (zero peeking
    // at the current evaluation window; full PFA, effectiveBranchTrials = 1).
    PriorSelected
  };

  enum class RateProvenance : uint8_t
  {
    None = 0,
    ConstrainedZero = 1,
    InheritedPrior = 2,
    MeasuredFit = 3
  };

  struct Config
  {
    uint32_t maximumCpis = 8;
    uint32_t delayMotionBins = 1;
    uint32_t dopplerMotionBins = 2;
    int phaseDirection = 1;
    double minimumPilotCoherence = 0.25;
    double pfa = 1e-5;
    uint32_t guardCells = 2;
    // Minimum physical range guard radius (km); 0.0 keeps raw guardCells.
    // When > 0 (e.g. 0.25 km in production), each lane's guard radius is scaled
    // to at least ceil(minimumGuardRangeKm * sampleRateHz / (c * delayStep))
    // so wideband (6.144 MSPS) range sidelobes stay out of CFAR training cells.
    double minimumGuardRangeKm = 0.0;
    uint32_t trainingCells = 6;
    int32_t minimumDelayBin = 1;
    double minimumAbsDopplerHz = 15.0;
    double coLocationRadiusM = 100.0;
    // Minimum cross-channel phase consistency (0..1) for causal coherent
    // continuation to prefer the phase-locked score over its GLRT fallback.
    double minimumCrossChannelCoherence = 0.35;
    // When true, overrides causalBranchPolicy to FixedGlrt (single-point
    // Coherent-Per-Lane GLRT with full PFA and zero selection penalty).
    bool preferCausalGlrt = false;
    // Explicit multiple-testing calibration policy for causal cross-channel evaluation.
    CausalBranchPolicy causalBranchPolicy = CausalBranchPolicy::AdaptiveDualBranch;
    // True when CAF Doppler rows come from an uncentered B-point DFT starting at
    // batch 0 (matching Ambiguity.cpp, phase origin (B-1)/2). Set false for
    // already phase-centered/phase-neutral DFT maps.
    bool uncenteredDopplerDft = true;
    // Bounded sub-threshold coherent candidate export (<= 64).
    uint32_t maximumSubthresholdCandidates = 32;
    double minimumSubthresholdSnrLinear = 3.0;
    // Sub-bin delay trials for synthetic-wideband coherent focusing (odd >= 1).
    uint32_t syntheticWidebandSubBins = 5;
    // Optional bounded delay alignment search (+/- bins) on secondary co-located
    // lanes (accounted in GLRT declaredTrials and causally frozen in prior).
    uint32_t interLaneDelayAlignmentBins = 0;
    // Preserve normal coherent accumulator compensation in production scanReferenceGrid:
    // residual fine-Doppler refinement (twofold zero-padded bank: 4/8/16 at D2/D4/D8),
    // physical acceleration search (charged in Bonferroni FA calibration), and noncoherent
    // fallback when physical temporal coherence deteriorates.
    bool enableResidualDopplerRefinement = true;
    bool enableAccelerationSearch = true;
    bool enableNoncoherentFallback = false;
    // Maximum acceleration searched by scanReferenceGrid at D4/D8 (km/s^2; 0.004 = 4 m/s^2).
    double maxSearchAccelerationKmS2 = 0.004;
    // Measured-prior causal continuation settings (matching CausalContinuationCohort 75% / 25% hybrid):
    // Secondary co-located lanes whose prior-window SNR falls below minimumPriorLaneSnrLinear
    // are dropped strictly from the prior so quiet/faded lanes never dilute a strong lane.
    double minimumPriorLaneSnrLinear = 3.0;
    double minimumPriorLaneWeight = 0.05;
    double ordinarySingleLaneFraction = 0.75;
    double continuationBudgetFraction = 0.25;
    // Ablation toggle: when true, freezeMultiLaneContinuationPrior uses the legacy
    // coarse grid (0.25 Hz over +/-1.0 Hz and 0.5 m/s^2 over +/-2.0 m/s^2, no fine
    // 0.025 Hz/Hz/s polish or sub-bin delay polish). Default false = 2-stage fine prior.
    bool useCoarsePriorGrid = false;
    // Sparse / gap-tolerant coherent integration: allow integer multiples of lockedHopSamples_
    // up to maxGapMultiplier (e.g. 3 => tolerates 1- or 2-CPI USB drops without resetting history).
    bool allowSparseGaps = true;
    uint32_t maxGapMultiplier = 3u;
    // Maximum extra missing CPIs tolerated past expectedDueFirstSample before expiring a due token.
    uint32_t maxAllowedGapCpis = 3u;
    // Per-CPI quality & transient-conditioning censoring instead of clearing the ring buffer:
    // only permanently switch lastConditioningIdentity_ and reset after conditioningSwitchConfirmCpis
    // consecutive mismatched CPIs; censor 1..2 CPI transient fallbacks or RFI bursts in place.
    bool censorDegradedCpis = true;
    uint32_t conditioningSwitchConfirmCpis = 3u;
    double maxRfiNoiseSpikeRatio = 6.0;
    // Sustained-level-change recovery: after maxConsecutiveSameModeRfiCensored consecutive
    // same-mode high-floor frames, admit the new noise regime and reset the historical baseline.
    uint32_t maxConsecutiveSameModeRfiCensored = 3u;
    // When true, studentize each active segment independently by its own range training mean T_s
    // and threshold sum_s |z_{s,0}|^2 / T_s via the exact S-term Lomax sum (invariant to arbitrary
    // within-window segment variance jumps under independent proper complex Gaussian noise).
    bool perSegmentStudentized = false;
  };

  struct LaneFrame
  {
    std::string laneId;
    uint64_t captureEpoch = 0;
    uint64_t sequence = 0;
    uint64_t firstSample = 0;
    uint64_t endSample = 0;
    uint32_t captureSampleRateHz = 0;
    std::optional<std::complex<double>> pilot;
    std::shared_ptr<const Map<std::complex<double>>> caf;
    // Exact numerator 2*c_D*fs = (B-1)*nCorr for the producer's uncentred B-row
    // Doppler DFT (matches CoherentPathEvidence::Config::localDftPhaseOriginTwiceSamples).
    uint64_t localDftPhaseOriginTwiceSamples = 0;
    // Optional reference-conditioning / gauge identity (default empty for backward compatibility).
    std::string referenceConditioningIdentity;
    // Optional per-CPI quality censor flag (e.g. RFI burst or degraded reference):
    // skips this CPI cleanly during coherent integration without clearing ring buffer.
    bool qualityCensored = false;
    // Optional independent external quality/RFI gate (strictly disjoint from CAF CUT/training
    // cells -> ancillary). When hasExternalRfiFlag is true, pushCohort uses externalRfiCensored
    // directly instead of computing a CAF-dependent median floor probe.
    bool hasExternalRfiFlag = false;
    bool externalRfiCensored = false;
    std::shared_ptr<const PhaseSnapshot> compactCaf{};
  };

  struct CohortPushReport
  {
    uint32_t conditioningResets = 0;
    std::vector<std::string> resetLaneIds;
    std::vector<std::string> resetReasons;
    uint32_t sparseGapsTolerated = 0;
    uint32_t censoredCpis = 0;
  };

  struct KinematicHypothesis
  {
    double excessKm = 0;
    double rangeRateKmS = 0;
    double rangeAccelKmS2 = 0;
  };

  struct LaneCoherentSample
  {
    std::string laneId;
    uint64_t frequencyHz = 0;
    std::complex<double> coherentSum{};
    double power = 0;
    double noiseEstimate = 0;
    double snrLinear = 0;
    double noncoherentPower = 0;
    double noncoherentSnrLinear = 0;
    double temporalCoherence = 0;
    uint32_t trainingCount = 0;
    bool valid = false;
    uint32_t activeFrames = 0;
    uint32_t effectiveSegments = 0;
    uint32_t contributingAgeMask = 0u;
    bool perSegmentStudentized = false;
  };

  struct SubthresholdCandidate
  {
    double excessKm = 0;
    double rangeRateKmS = 0;
    double rangeAccelKmS2 = 0;
    double dopplerHz = 0;
    double delayBin = 0;
    double dopplerBin = 0;
    double snrLinear = 0;
    double snrDb = 0;
    double noisePower = 0;
    double coherence = 0;
    uint32_t coherentDepth = 1;
    uint32_t contributingLanes = 1;
    uint64_t motionSearchTrials = 1;
    uint64_t captureEpoch = 0;
    uint64_t firstSample = 0;
    uint64_t endSample = 0;
    bool passedJointCfar = false;
    bool usedNoncoherentFallback = false;
    std::string statisticKind = "single_lane_cfar";
    std::vector<std::string> laneIds;
    std::vector<uint32_t> laneTrainingCells;
    bool hasAgeZeroSupport = false;
    uint32_t contributingAgeMask = 0u;
    std::array<uint64_t, 8> contributingSequences{};
    uint32_t contributingDepth = 0u;
  };

  struct GlrtEvaluation
  {
    bool valid = false;
    uint32_t depth = 0;
    uint32_t contributingLanes = 0;
    double jointStatistic = 0;      // sum_k |Z_k|^2 / sigma^2_{w,k}
    double averageStatistic = 0;    // jointStatistic / contributingLanes
    double cfarThreshold = 0;       // exact independent F(2, 2*M_k) sum threshold / contributingLanes
    double snrDb = 0;
    double meanTemporalCoherence = 0;
    bool detected = false;
    uint64_t captureEpoch = 0;
    uint64_t newestFirstSample = 0;
    uint64_t newestEndSample = 0;
    std::vector<LaneCoherentSample> lanes;
  };

  struct FrozenCrossChannelPrior
  {
    bool valid = false;
    uint32_t depth = 0;
    uint64_t captureEpoch = 0;
    uint64_t priorNewestFirstSample = 0;
    uint64_t priorEndSample = 0; // Exclusive end of frozen prior window.
    uint32_t captureSampleRateHz = 0;
    KinematicHypothesis frozenState;
    uint64_t referenceFrequencyHz = 0;
    std::vector<std::string> laneIds;
    std::vector<uint64_t> frequenciesHz;
    // Relative scattering+hardware phase psi_{k,0} = arg(Z_k * conj(Z_0)) frozen causally.
    std::vector<double> relativePhaseRad;
    // Unit-L2-norm causal prior-frozen weights (sum_k |w_k|^2 == 1) derived strictly from prior SNR.
    // CFAR-safe under stationary null; not universally optimal MRC if relative noise variances shift.
    std::vector<double> mrcWeights;
    // Causally frozen per-lane noise variance from the prior window (used for fixed-weight voltage combining).
    std::vector<double> priorLaneNoise;
    // Causally frozen per-lane delay alignment offset relative to lane 0 (km).
    std::vector<double> laneDelayOffsetKm;
    double priorJointSnrLinear = 0;
    double priorMeanTemporalCoherence = 0;
  };

  struct CausalCrossChannelResult
  {
    bool valid = false;
    bool causalDisjoint = false;
    uint32_t depth = 0;
    uint32_t contributingLanes = 0;
    std::complex<double> coherentCombined{};
    double coherentPower = 0;          // |Z_coh|^2 (unit-exponential under H0)
    double coherentThreshold = 0;      // exact exponential CA-CFAR threshold at branchPfa
    bool coherentDetected = false;
    double crossChannelCoherence = 0;  // |sum w_k u_k| / sum w_k |u_k| in [0, 1]
    double glrtFallbackStatistic = 0;  // sum_k |Z_k|^2 / sigma^2_{w,k}
    double glrtFallbackThreshold = 0;  // exact independent F(2, 2*M_k) sum threshold / K at branchPfa
    bool glrtFallbackDetected = false;
    double branchPfa = 0;              // calibrated per-branch PFA after multiple-testing split
    uint32_t effectiveBranchTrials = 1;
    bool usedCoherentBranch = false;
    bool detected = false;
    double deltaRhoKm = 0;
    std::vector<LaneCoherentSample> lanes;
  };

  struct SyntheticWidebandResult
  {
    bool valid = false;
    uint32_t depth = 0;
    uint32_t contributingLanes = 0;
    uint32_t subBinTrials = 0;
    double baseExcessKm = 0;
    double refinedExcessKm = 0;
    double bestDeltaRhoKm = 0;
    std::complex<double> focusedAmplitude{};
    double focusedPower = 0;       // |Z_SWB|^2 (unit-exponential under H0)
    double cfarThreshold = 0;      // exponential CA-CFAR adjusted for subBinTrials
    bool detected = false;
    std::vector<LaneCoherentSample> lanes;
  };

  struct CohortScanResult
  {
    bool ready = false;
    uint32_t depth = 0;
    uint32_t contributingLanes = 0;
    uint64_t captureEpoch = 0;
    uint64_t firstSample = 0;
    uint64_t endSample = 0;
    uint64_t evaluatedCells = 0;
    uint64_t motionSearchTrials = 1;
    std::vector<SubthresholdCandidate> detections;
    std::vector<SubthresholdCandidate> subthresholdCandidates;
  };

  // Explicit coherent-segment decomposition: totalDepth = segments * segmentDepth <= 8.
  //   (1, 2) -> pure 2-CPI coherent (F(2, 2M))
  //   (1, 4) -> pure 4-CPI coherent (F(2, 2M))
  //   (1, 8) -> pure 8-CPI coherent (F(2, 2M))
  //   (2, 4) -> hybrid 2x4: 4-CPI coherent within 2 s, noncoherent across 2 disjoint segments (F(4, 4M))
  //   (4, 2) -> hybrid 4x2: 2-CPI coherent within 1 s, noncoherent across 4 disjoint segments (F(8, 8M))
  //   (4, 1) / (8, 1) -> pure noncoherent controls (F(8, 8M) / F(16, 16M))
  struct SegmentSpec
  {
    uint32_t segments = 1;
    uint32_t segmentDepth = 2;
    uint32_t totalDepth() const noexcept { return segments * segmentDepth; }
    bool valid() const noexcept
    {
      const uint32_t tot = totalDepth();
      return (segments == 1 || segments == 2 || segments == 4 || segments == 8) &&
             segmentDepth >= 1 && tot >= 1 && tot <= kMaximumDepth;
    }
  };

  // Strictly prior-frozen multi-illuminator causal continuation token matching
  // CausalContinuationCohort (75% ordinary / 25% pinned continuation).
  // Carries BOTH the pinned future physical state AND the prior-selected active
  // lane subset & weights (frozen strictly from CPIs <= frozenSequence).
  struct MultiLaneContinuationPrior
  {
    bool valid = false;
    std::string trackId;
    uint64_t captureEpoch = 0;
    uint64_t frozenSequence = 0;
    uint64_t frozenFirstSample = 0;
    uint64_t frozenEndSample = 0;
    uint64_t dueSequence = 0;
    uint64_t expectedHopSamples = 0;
    uint64_t expectedDueFirstSample = 0;
    uint32_t captureSampleRateHz = 0;
    uint32_t segments = 1;
    uint32_t segmentDepth = 2;
    uint32_t totalDepth = 2;
    uint32_t endpointModel = 0; // 0 = constant-velocity, 1 = constant-acceleration
    uint32_t priorDepthUsed = 0;
    double horizonSec = 0.0;
    double tokenPfa = 0.0;
    double predictedFreqSigmaHz = 0.0;
    // Exact 3x3 weighted Fisher CRLB diagnostics computed on actual active prior timestamps:
    double priorPredictedFreqCrlbHz = 0.0;
    double priorPredictedRateSigmaHzS = 0.0;
    double priorFreqRateCorrelation = 0.0;
    double priorConditionNumber = std::numeric_limits<double>::infinity();
    bool priorFisherRankSufficient = false;
    bool priorRateMeasured = false;
    double priorMeanTimeRelFrozenSec = 0.0;
    std::array<std::array<double, 3>, 3> priorFisherCov{};
    // Optional Bonferroni-penalized residual-frequency and residual-chirp (acceleration)
    // search around pinnedDueState (0 = single pinned hypothesis, 1 trial; >0 evaluates
    // (2*fHalf + 1) * (2*aHalf + 1) offsets at evalPfa = tokenPfa / totalTrials).
    uint32_t residualFreqHalfSteps = 0;
    double residualFreqStepHz = 0.0;
    uint32_t residualAccelHalfSteps = 0u;
    double residualAccelStepHzS = 0.0;
    // Strictly causal prior-window coherence metrics computed ONLY on CPIs <= frozenSequence.
    double priorTemporalCoherence = 0.0;
    double priorPairCoherence = 0.0;
    KinematicHypothesis frozenState;
    KinematicHypothesis pinnedDueState;
    std::vector<std::string> activeLaneIds;
    std::vector<double> priorLaneWeights;
    std::vector<double> priorLaneSnrs;
    std::vector<double> priorLaneNoise;
    std::vector<double> priorLanePhaseRad;
    std::vector<double> frozenLocalDftOriginSec;
    double priorCrossLaneCoherence = 0.0;
    bool crossLaneCoherent = false;
    uint32_t crossLanePhaseSteps = 1u;
    std::vector<std::string> frozenConditioningIdentities;
  };

  // Strictly causal 8-CPI segment-slot selector driven solely by prior-window
  // temporal and lag-1 pair coherence (zero peeking at evaluation CPIs, ZERO extra trial penalty).
  static void selectCausalAdaptiveSlot(
    double priorTemporalCoherence,
    double priorPairCoherence,
    uint32_t& outSegments,
    uint32_t& outSegDepth,
    uint32_t& outFreqHalfSteps,
    double& outFreqStepHz,
    uint32_t& outAccelHalfSteps,
    double& outAccelStepHzS) noexcept
  {
    const double tCoh = std::isfinite(priorTemporalCoherence) ? priorTemporalCoherence : 0.0;
    const double pCoh = std::isfinite(priorPairCoherence) ? priorPairCoherence : 0.0;
    if (tCoh >= 0.70) {
      // High prior coherence: 2x4_fsearch (full 4-CPI coherent SNR gain on steady passes)
      outSegments = 2u;
      outSegDepth = 4u;
      outFreqHalfSteps = 4u;
      outFreqStepHz = 0.25;
      outAccelHalfSteps = 0u;
      outAccelStepHzS = 0.0;
    } else if (pCoh >= 0.55 || tCoh >= 0.40) {
      // Medium prior coherence: 4x2_fsearch (optimal hybrid for moderate drift)
      outSegments = 4u;
      outSegDepth = 2u;
      outFreqHalfSteps = 2u;
      outFreqStepHz = 0.50;
      outAccelHalfSteps = 0u;
      outAccelStepHzS = 0.0;
    } else {
      // Low prior coherence: 8x1 (noncoherent protection under scintillation/maneuver)
      outSegments = 8u;
      outSegDepth = 1u;
      outFreqHalfSteps = 0u;
      outFreqStepHz = 0.0;
      outAccelHalfSteps = 0u;
      outAccelStepHzS = 0.0;
    }
  }

  struct MultiLaneContinuationResult
  {
    bool valid = false;
    bool causalDisjoint = false;
    bool detected = false;
    std::string cancelledReason;
    uint32_t segments = 1;
    uint32_t segmentDepth = 2;
    uint32_t activeLanes = 0;
    uint32_t evaluatedFreqTrials = 1;
    uint32_t evaluatedAccelTrials = 1;
    uint32_t evaluatedPhaseTrials = 1;
    uint32_t evaluatedTotalTrials = 1;
    bool usedCrossLaneCoherent = false;
    double trialPfa = 0.0;
    double weightedStatistic = 0.0;
    double cfarThreshold = 0.0;
    double equivalentSnrDb = -99.0;
    double meanSegmentCoherence = 0.0;
    KinematicHypothesis bestDueState{};
    // Actual-time transported due baseline (prior.frozenState transported over dtActual
    // BEFORE any residual frequency/rate search step) for search-only shift reporting.
    KinematicHypothesis transportedDueState{};
    std::vector<std::string> laneIds;
    std::vector<uint32_t> laneTrainingCells;
    std::vector<double> laneWeights;
    std::vector<LaneCoherentSample> lanes;
    uint32_t effectiveSegments = 0;
    bool hasAgeZeroSupport = false;
    uint32_t contributingAgeMask = 0u;
    std::array<uint64_t, 8> contributingSequences{};
    uint32_t contributingDepth = 0u;
    RateProvenance rateProvenance = RateProvenance::None;
    bool rateIdentifiable = false;
    double residualDopplerRateHzS = 0.0;
    double absoluteDopplerRateHzS = 0.0;
  };

  // Bounded cued search-gate configuration (strictly separate PFA budget,
  // Bonferroni union-bound calibration across all searched hypotheses).
  struct CuedGateConfig
  {
    uint32_t segments = 4;        // e.g. 4 for 4x2, 2 for 2x4, 1 for 1x8, 8 for 8x1
    uint32_t segmentDepth = 2;
    double gateDelayHalfKm = 0.5;
    double gateDopplerHalfHz = 6.0;
    double delayStepKm = 0.10;
    double dopplerStepHz = 2.0;
    double gateFamilyPfa = 1e-6;  // strictly separate PFA budget for the gate family
    uint32_t plannedCueCount = 1; // number of cued targets sharing gateFamilyPfa on this CPI
    // Optional explicit total hypothesis count summed across all planned cues on this CPI
    // (when > 0, Bonferroni uses max(gridCells, totalSearchedHypotheses)).
    uint64_t totalSearchedHypotheses = 0;
    std::vector<std::size_t> activeLaneIndices{};
    std::vector<double> laneWeights{};
    double corrDelayDoppler = 0.0;      // signed correlation rho in (-0.98, 0.98)
    bool useMahalanobisEllipse = false; // when true, evaluate only cells inside correlated Mahalanobis ellipse
  };

  static bool cuedGateCellInEllipse(double dDelayKm, double dDopHz,
                                    double gateDelayHalfKm, double gateDopplerHalfHz,
                                    double corrDelayDoppler,
                                    double delayStepKm = 0.0, double dopplerStepHz = 0.0) noexcept
  {
    if (std::abs(dDelayKm) <= 1e-12 && std::abs(dDopHz) <= 1e-12) return true;
    const double rhoRaw = std::isfinite(corrDelayDoppler)
      ? std::clamp(corrDelayDoppler, -0.98, 0.98) : 0.0;
    const double sX = std::max(0.0, gateDelayHalfKm);
    const double sY = std::max(0.0, gateDopplerHalfHz);
    const double qX = 0.5 * std::max(0.0, delayStepKm);
    const double qY = 0.5 * std::max(0.0, dopplerStepHz);
    // Add independent discrete grid quantization variance (0.5*step)^2 to diagonal
    // so ultra-thin tilted ridges (|rho| -> 0.98) never drop discrete grid centers!
    const double vX = sX * sX + qX * qX;
    const double vY = sY * sY + qY * qY;
    const double covXY = rhoRaw * sX * sY;
    if (!(vX > 0.0) && !(vY > 0.0)) return true;
    const double effSX = (vX > 0.0) ? std::sqrt(vX) : 1.0;
    const double effSY = (vY > 0.0) ? std::sqrt(vY) : 1.0;
    const double effRho = (vX > 0.0 && vY > 0.0)
      ? std::clamp(covXY / (effSX * effSY), -0.98, 0.98) : 0.0;
    const double u = (vX > 0.0) ? (dDelayKm / effSX) : 0.0;
    const double v = (vY > 0.0) ? (dDopHz / effSY) : 0.0;
    const double oneMinusRho2 = std::max(1e-6, 1.0 - effRho * effRho);
    const double quad = u * u - 2.0 * effRho * u * v + v * v;
    return quad <= oneMinusRho2 * (1.0 + 1e-9);
  }

  static uint64_t cuedGateCellCount(double gateDelayHalfKm, double gateDopplerHalfHz,
                                    double delayStepKm, double dopplerStepHz,
                                    double corrDelayDoppler = 0.0,
                                    bool useMahalanobisEllipse = false) noexcept
  {
    if (!(gateDelayHalfKm >= 0.0) || !(gateDopplerHalfHz >= 0.0) ||
        !(delayStepKm > 0.0) || !(dopplerStepHz > 0.0) ||
        !std::isfinite(gateDelayHalfKm) || !std::isfinite(gateDopplerHalfHz) ||
        !std::isfinite(delayStepKm) || !std::isfinite(dopplerStepHz))
      return 0u;
    const int delayHalfSteps = (gateDelayHalfKm > 0.0)
      ? std::max(0, int(std::ceil(gateDelayHalfKm / delayStepKm - 1e-12)))
      : 0;
    const int dopHalfSteps = (gateDopplerHalfHz > 0.0)
      ? std::max(0, int(std::ceil(gateDopplerHalfHz / dopplerStepHz - 1e-12)))
      : 0;
    if (!useMahalanobisEllipse) {
      return uint64_t(2 * delayHalfSteps + 1) * uint64_t(2 * dopHalfSteps + 1);
    }
    uint64_t count = 0u;
    for (int iDop = -dopHalfSteps; iDop <= dopHalfSteps; ++iDop) {
      const double dDopHz = double(iDop) * dopplerStepHz;
      for (int iDel = -delayHalfSteps; iDel <= delayHalfSteps; ++iDel) {
        const double dDelKm = double(iDel) * delayStepKm;
        if (cuedGateCellInEllipse(dDelKm, dDopHz, gateDelayHalfKm, gateDopplerHalfHz,
                                  corrDelayDoppler, delayStepKm, dopplerStepHz)) {
          ++count;
        }
      }
    }
    return count;
  }

  struct CuedGateResult
  {
    bool valid = false;
    bool causalDisjoint = false;
    bool detected = false;
    uint32_t evaluatedCells = 0;
    double cellPfa = 0.0;
    KinematicHypothesis bestHyp{};
    double bestWeightedStat = 0.0;
    double threshold = 0.0;
    double equivalentSnrDb = -std::numeric_limits<double>::infinity();
    std::vector<std::string> contributingLanes;
    bool hasAgeZeroSupport = false;
    uint32_t contributingAgeMask = 0u;
    std::array<uint64_t, 8> contributingSequences{};
    uint32_t contributingDepth = 0u;
  };

  // Exact phase-only 3x3 (or 2x2 for model 0) weighted Fisher Information Matrix CRLB
  // over arbitrary (possibly censored or irregularly spaced) active timestamps.
  struct ChirpFisherBounds
  {
    bool rankSufficient = false;
    uint32_t activeCount = 0;
    double predictedFreqSigmaHz = 0.0;
    double rateSigmaHzS = 0.0;
    double tT2Correlation = 0.0;
    double conditionNumber = std::numeric_limits<double>::infinity();
    double meanTimeSec = 0.0;
    std::array<std::array<double, 3>, 3> covInv{};
  };

  // Compute exact phase-only Fisher CRLB for [phi0, f, fDot] (endpointModel == 1) or
  // [phi0, f] (endpointModel == 0) given active sample timestamps `activeTimesSec`
  // (e.g. relative to nominal window midpoint), due epoch `tDueSec` in the same frame,
  // and total coherent SNR `totalCoherentSnr`. When `segmentIds` has the same length as
  // `activeTimesSec` and spans S > 1 distinct segments with independent per-segment nuisance
  // phases (phi_0, ..., phi_{S-1}), computes the exact 2x2 Schur complement of the
  // (S + 2) x (S + 2) Fisher matrix by centering within each segment (so singleton segments
  // contribute zero phase/curvature information, while S == 1 reduces identically to the
  // single-window 3x3 Fisher matrix). Checks rank & condition number cleanly.
  static ChirpFisherBounds computeChirpFisherBounds(
    const std::vector<double>& activeTimesSec,
    double tDueSec,
    double totalCoherentSnr,
    uint32_t endpointModel,
    const std::vector<double>& sampleWeights = {},
    const std::vector<uint32_t>& segmentIds = {}) noexcept
  {
    ChirpFisherBounds out;
    const std::size_t n = activeTimesSec.size();
    out.activeCount = uint32_t(n);
    if (n == 0u || !(totalCoherentSnr > 0.0) || !std::isfinite(totalCoherentSnr) || !std::isfinite(tDueSec))
      return out;

    const bool useWeights = (sampleWeights.size() == n);
    double wSum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      if (!std::isfinite(activeTimesSec[i])) return out;
      const double w = useWeights ? sampleWeights[i] : 1.0;
      if (!(w > 0.0) || !std::isfinite(w)) return out;
      wSum += w;
    }
    if (!(wSum > 0.0)) return out;

    double meanT = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      const double w = useWeights ? sampleWeights[i] : 1.0;
      meanT += w * activeTimesSec[i];
    }
    meanT /= wSum;
    out.meanTimeSec = meanT;

    // Pearson correlation between t and t^2 in the supplied coordinate frame (e.g. relative to nominal midpoint).
    if (n >= 2u) {
      double meanT2 = 0.0;
      for (std::size_t i = 0; i < n; ++i) {
        const double w = useWeights ? sampleWeights[i] : 1.0;
        meanT2 += w * activeTimesSec[i] * activeTimesSec[i];
      }
      meanT2 /= wSum;
      double varT = 0.0, varT2 = 0.0, covTT2 = 0.0;
      for (std::size_t i = 0; i < n; ++i) {
        const double w = useWeights ? sampleWeights[i] : 1.0;
        const double dt = activeTimesSec[i] - meanT;
        const double dt2 = activeTimesSec[i] * activeTimesSec[i] - meanT2;
        varT += w * dt * dt;
        varT2 += w * dt2 * dt2;
        covTT2 += w * dt * dt2;
      }
      if (varT > 1e-24 && varT2 > 1e-24) {
        out.tT2Correlation = std::clamp(covTT2 / std::sqrt(varT * varT2), -1.0, 1.0);
      }
    }

    // Weighted variance of centered timestamps tau_i = t_i - meanT
    double s2 = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      const double w = useWeights ? sampleWeights[i] : 1.0;
      const double tau = activeTimesSec[i] - meanT;
      s2 += w * tau * tau;
    }
    s2 /= wSum;
    if (!(s2 > 1e-18)) return out;
    const double sT = std::sqrt(s2);

    // Count distinct segments when segmentIds are supplied.
    std::vector<uint32_t> uniqueSegs;
    if (segmentIds.size() == n) {
      uniqueSegs.reserve(n);
      for (uint32_t sid : segmentIds) {
        if (std::find(uniqueSegs.begin(), uniqueSegs.end(), sid) == uniqueSegs.end()) {
          uniqueSegs.push_back(sid);
        }
      }
    }

    // Multi-segment case (S > 1 independent nuisance phases phi_0..phi_{S-1}):
    // Eliminate each segment's nuisance phase phi_s via exact Schur complement by centering
    // tau and 0.5*tau^2 within segment s. Singleton segments (|s| == 1) have tau == bar_tau_s
    // and therefore contribute exactly zero to (I_ff, I_fa, I_aa).
    if (uniqueSegs.size() > 1u) {
      const std::size_t numSegs = uniqueSegs.size();
      double iff = 0.0, ifa = 0.0, iaa = 0.0;
      double h00 = 0.0, h01 = 0.0, h11 = 0.0;
      const double twoPiSq = (2.0 * kPi) * (2.0 * kPi);
      for (uint32_t sid : uniqueSegs) {
        double wSeg = 0.0;
        double sumTau = 0.0;
        double sumQ = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
          if (segmentIds[i] != sid) continue;
          const double w = useWeights ? sampleWeights[i] : 1.0;
          const double tau = activeTimesSec[i] - meanT;
          wSeg += w;
          sumTau += w * tau;
          sumQ += w * (0.5 * tau * tau);
        }
        if (!(wSeg > 0.0)) continue;
        const double barTau = sumTau / wSeg;
        const double barQ = sumQ / wSeg;
        const double barU = barTau / sT;
        const double barV = barQ / s2;
        for (std::size_t i = 0; i < n; ++i) {
          if (segmentIds[i] != sid) continue;
          const double w = useWeights ? sampleWeights[i] : 1.0;
          const double wn = w / wSum;
          const double tau = activeTimesSec[i] - meanT;
          const double dTau = tau - barTau;
          const double dQ = 0.5 * tau * tau - barQ;
          const double c = 2.0 * totalCoherentSnr * wn * twoPiSq;
          iff += c * dTau * dTau;
          ifa += c * dTau * dQ;
          iaa += c * dQ * dQ;
          const double dU = (tau / sT) - barU;
          const double dV = (0.5 * tau * tau / s2) - barV;
          h00 += wn * dU * dU;
          h01 += wn * dU * dV;
          h11 += wn * dV * dV;
        }
      }

      if (endpointModel == 0u) {
        if (n < numSegs + 1u || !(h00 > 1e-12) || !(iff > 0.0) || !std::isfinite(iff))
          return out;
        out.covInv[1][1] = 1.0 / iff;
        out.predictedFreqSigmaHz = std::sqrt(out.covInv[1][1]);
        out.rateSigmaHzS = 0.0;
        out.conditionNumber = 1.0;
        out.rankSufficient = std::isfinite(out.predictedFreqSigmaHz);
        return out;
      }

      if (n < numSegs + 2u) return out;
      const double trH = h00 + h11;
      const double detH = h00 * h11 - h01 * h01;
      if (!(h00 > 1e-12) || !(h11 > 1e-12) || !(trH > 0.0) ||
          !(detH > 1e-12) || !(detH > 1e-10 * trH * trH) || !std::isfinite(detH))
        return out;

      const double diffH = h00 - h11;
      const double discH = std::sqrt(std::max(0.0, diffH * diffH + 4.0 * h01 * h01));
      const double lamMax = 0.5 * (trH + discH);
      const double lamMin = 0.5 * (trH - discH);
      if (!(lamMin > 0.0) || !(lamMax > 0.0)) return out;
      out.conditionNumber = lamMax / lamMin;
      if (!(out.conditionNumber < 1e8) || !std::isfinite(out.conditionNumber)) return out;

      const double detI = iff * iaa - ifa * ifa;
      if (!(detI > 0.0) || !std::isfinite(detI)) return out;
      const double invDetI = 1.0 / detI;
      out.covInv[1][1] = iaa * invDetI;
      out.covInv[1][2] = -ifa * invDetI;
      out.covInv[2][1] = out.covInv[1][2];
      out.covInv[2][2] = iff * invDetI;

      const double tauDue = tDueSec - meanT;
      const double varF = out.covInv[1][1] + 2.0 * tauDue * out.covInv[1][2] +
                          tauDue * tauDue * out.covInv[2][2];
      const double varFDot = out.covInv[2][2];
      if (!(varF >= 0.0) || !(varFDot >= 0.0) || !std::isfinite(varF) || !std::isfinite(varFDot))
        return out;
      out.predictedFreqSigmaHz = std::sqrt(varF);
      out.rateSigmaHzS = std::sqrt(varFDot);
      out.rankSufficient = std::isfinite(out.predictedFreqSigmaHz) && std::isfinite(out.rateSigmaHzS);
      return out;
    }

    if (endpointModel == 0u) {
      if (n < 2u) return out;
      const double j00 = 2.0 * totalCoherentSnr;
      const double j11 = 8.0 * kPi * kPi * totalCoherentSnr * s2;
      if (!(j00 > 0.0) || !(j11 > 0.0)) return out;
      out.covInv[0][0] = 1.0 / j00;
      out.covInv[1][1] = 1.0 / j11;
      out.predictedFreqSigmaHz = std::sqrt(out.covInv[1][1]);
      out.rateSigmaHzS = 0.0;
      out.conditionNumber = 1.0;
      out.rankSufficient = std::isfinite(out.predictedFreqSigmaHz);
      return out;
    }

    if (n < 3u) return out;

    // Dimensionless Gram matrix G = (1/W) sum w_i [1, u_i, u_i^2]^T [1, u_i, u_i^2], u_i = tau_i / sT
    double mu3 = 0.0, mu4 = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      const double w = useWeights ? sampleWeights[i] : 1.0;
      const double u = (activeTimesSec[i] - meanT) / sT;
      const double u2 = u * u;
      mu3 += w * u2 * u;
      mu4 += w * u2 * u2;
    }
    mu3 /= wSum;
    mu4 /= wSum;
    // Exact determinant of G (since G00=1, G01=0, G11=1, G02=1, G12=mu3, G22=mu4):
    const double detG = (mu4 - 1.0) - mu3 * mu3;
    if (!(detG > 1e-9) || !std::isfinite(detG)) return out;

    // Exact eigenvalues of symmetric 3x3 G for condition number check:
    // G = [[1, 0, 1], [0, 1, mu3], [1, mu3, mu4]]
    const double tr = 2.0 + mu4;
    const double q = tr / 3.0;
    const double g00 = 1.0 - q, g11 = 1.0 - q, g22 = mu4 - q;
    const double p2 = g00 * g00 + g11 * g11 + g22 * g22 + 2.0 * (1.0 + mu3 * mu3);
    const double p = std::sqrt(std::max(0.0, p2 / 6.0));
    double lamMin = 0.0, lamMax = tr;
    if (p > 1e-15) {
      const double invP = 1.0 / p;
      const double b00 = g00 * invP, b11 = g11 * invP, b22 = g22 * invP;
      const double b02 = 1.0 * invP, b12 = mu3 * invP;
      const double detB = b00 * (b11 * b22 - b12 * b12) + b02 * (-b02 * b11);
      const double r = std::clamp(0.5 * detB, -1.0, 1.0);
      const double phi = std::acos(r) / 3.0;
      const double e0 = q + 2.0 * p * std::cos(phi);
      const double e2 = q + 2.0 * p * std::cos(phi + (2.0 * kPi / 3.0));
      const double e1 = 3.0 * q - e0 - e2;
      lamMax = std::max({e0, e1, e2});
      lamMin = std::min({e0, e1, e2});
    } else {
      lamMin = q;
      lamMax = q;
    }
    if (!(lamMin > 0.0) || !(lamMax > 0.0)) return out;
    out.conditionNumber = lamMax / lamMin;
    if (!(out.conditionNumber < 1e8) || !std::isfinite(out.conditionNumber)) return out;

    // Physical 3x3 Fisher Information Matrix in centered coordinates tau_i = t_i - meanT:
    // x_i = [1, 2*pi*tau_i, pi*tau_i^2], J = sum_i (2 * snr_i) * x_i x_i^T.
    std::array<std::array<double, 3>, 3> J{};
    for (std::size_t i = 0; i < n; ++i) {
      const double w = useWeights ? sampleWeights[i] : 1.0;
      const double snrI = totalCoherentSnr * (w / wSum);
      const double tau = activeTimesSec[i] - meanT;
      const std::array<double, 3> x{1.0, 2.0 * kPi * tau, kPi * tau * tau};
      const double c = 2.0 * snrI;
      for (int r = 0; r < 3; ++r) {
        for (int col = 0; col < 3; ++col) {
          J[r][col] += c * x[r] * x[col];
        }
      }
    }

    // Analytic symmetric 3x3 inverse C = J^{-1} via cofactors:
    const double c00 = J[1][1] * J[2][2] - J[1][2] * J[2][1];
    const double c01 = -(J[1][0] * J[2][2] - J[1][2] * J[2][0]);
    const double c02 = J[1][0] * J[2][1] - J[1][1] * J[2][0];
    const double detJ = J[0][0] * c00 + J[0][1] * c01 + J[0][2] * c02;
    if (!(detJ > 0.0) || !std::isfinite(detJ)) return out;
    const double invDet = 1.0 / detJ;

    out.covInv[0][0] = c00 * invDet;
    out.covInv[0][1] = c01 * invDet;
    out.covInv[0][2] = c02 * invDet;
    out.covInv[1][0] = out.covInv[0][1];
    out.covInv[1][1] = (J[0][0] * J[2][2] - J[0][2] * J[2][0]) * invDet;
    out.covInv[1][2] = -(J[0][0] * J[2][1] - J[0][1] * J[2][0]) * invDet;
    out.covInv[2][0] = out.covInv[0][2];
    out.covInv[2][1] = out.covInv[1][2];
    out.covInv[2][2] = (J[0][0] * J[1][1] - J[0][1] * J[1][0]) * invDet;

    const double tauDue = tDueSec - meanT;
    const double varF = out.covInv[1][1] + 2.0 * tauDue * out.covInv[1][2] +
                        tauDue * tauDue * out.covInv[2][2];
    const double varFDot = out.covInv[2][2];
    if (!(varF >= 0.0) || !(varFDot >= 0.0) || !std::isfinite(varF) || !std::isfinite(varFDot))
      return out;

    out.predictedFreqSigmaHz = std::sqrt(varF);
    out.rateSigmaHzS = std::sqrt(varFDot);
    out.rankSufficient = std::isfinite(out.predictedFreqSigmaHz) && std::isfinite(out.rateSigmaHzS);
    return out;
  }

  // Per-lane active timestamp & segment support for independent per-(lane, segment)
  // Schur-complement Fisher information in multi-lane power mode.
  struct LaneFisherSupport
  {
    uint64_t frequencyHz = 0;
    double weight = 1.0;
    std::vector<double> activeTimesSec;
    std::vector<uint32_t> segmentIds;
  };

  // Compute exact multi-lane, multi-segment phase-only Fisher information in reference
  // carrier units `refFrequencyHz`: eliminates each (lane, segment)'s own independent
  // nuisance phase phi_{k,s} via exact Schur complement, scales lane k's (f, f_dot)
  // by alpha_k = f_k / f_ref, and sums the resulting 2x2 (f, f_dot) information matrices
  // across lanes and segments. Singleton (lane, segment) blocks contribute identically zero
  // phase-curvature information (so alternating masks 0x55 / 0xAA yield rank 0, never rank 2).
  static ChirpFisherBounds computeMultiLaneSegmentedChirpFisherBounds(
    const std::vector<LaneFisherSupport>& laneSupports,
    uint64_t refFrequencyHz,
    double tDueSec,
    double totalCoherentSnr,
    uint32_t endpointModel) noexcept
  {
    ChirpFisherBounds out;
    if (laneSupports.empty() || refFrequencyHz == 0u ||
        !(totalCoherentSnr > 0.0) || !std::isfinite(totalCoherentSnr) || !std::isfinite(tDueSec))
      return out;

    double wSum = 0.0;
    double meanT = 0.0;
    uint32_t totalObs = 0u;
    for (const auto& ls : laneSupports) {
      if (ls.frequencyHz == 0u || !(ls.weight > 0.0) || !std::isfinite(ls.weight)) continue;
      if (ls.activeTimesSec.empty() || ls.activeTimesSec.size() != ls.segmentIds.size()) continue;
      for (double t : ls.activeTimesSec) {
        if (!std::isfinite(t)) return out;
        wSum += ls.weight;
        meanT += ls.weight * t;
        ++totalObs;
      }
    }
    out.activeCount = totalObs;
    if (totalObs == 0u || !(wSum > 0.0)) return out;
    meanT /= wSum;
    out.meanTimeSec = meanT;

    double s2 = 0.0;
    for (const auto& ls : laneSupports) {
      if (ls.frequencyHz == 0u || !(ls.weight > 0.0) || !std::isfinite(ls.weight)) continue;
      if (ls.activeTimesSec.empty() || ls.activeTimesSec.size() != ls.segmentIds.size()) continue;
      for (double t : ls.activeTimesSec) {
        const double tau = t - meanT;
        s2 += ls.weight * tau * tau;
      }
    }
    s2 /= wSum;
    if (!(s2 > 1e-18) || !std::isfinite(s2)) return out;
    const double sT = std::sqrt(s2);

    const double invRefFreq = 1.0 / double(refFrequencyHz);
    const double twoPiSq = (2.0 * kPi) * (2.0 * kPi);
    double iff = 0.0, ifa = 0.0, iaa = 0.0;
    double h00 = 0.0, h01 = 0.0, h11 = 0.0;
    uint32_t phaseDof = 0u;

    std::vector<uint32_t> laneSegs;
    for (const auto& ls : laneSupports) {
      if (ls.frequencyHz == 0u || !(ls.weight > 0.0) || !std::isfinite(ls.weight)) continue;
      const std::size_t nLane = ls.activeTimesSec.size();
      if (nLane == 0u || ls.segmentIds.size() != nLane) continue;

      const double alpha = double(ls.frequencyHz) * invRefFreq;
      const double alphaSq = alpha * alpha;
      const double wn = ls.weight / wSum;
      const double c = 2.0 * totalCoherentSnr * wn * twoPiSq * alphaSq;

      laneSegs.clear();
      for (uint32_t sid : ls.segmentIds) {
        if (std::find(laneSegs.begin(), laneSegs.end(), sid) == laneSegs.end()) {
          laneSegs.push_back(sid);
        }
      }

      for (uint32_t sid : laneSegs) {
        uint32_t cnt = 0u;
        double sumTau = 0.0;
        double sumQ = 0.0;
        for (std::size_t i = 0; i < nLane; ++i) {
          if (ls.segmentIds[i] != sid) continue;
          const double tau = ls.activeTimesSec[i] - meanT;
          sumTau += tau;
          sumQ += 0.5 * tau * tau;
          ++cnt;
        }
        if (cnt < 2u) continue; // Singleton (lane, segment) has zero phase-difference info.
        phaseDof += (cnt - 1u);
        const double barTau = sumTau / double(cnt);
        const double barQ = sumQ / double(cnt);
        const double barU = barTau / sT;
        const double barV = barQ / s2;
        for (std::size_t i = 0; i < nLane; ++i) {
          if (ls.segmentIds[i] != sid) continue;
          const double tau = ls.activeTimesSec[i] - meanT;
          const double dTau = tau - barTau;
          const double dQ = 0.5 * tau * tau - barQ;
          iff += c * dTau * dTau;
          ifa += c * dTau * dQ;
          iaa += c * dQ * dQ;
          const double dU = (tau / sT) - barU;
          const double dV = (0.5 * tau * tau / s2) - barV;
          h00 += wn * alphaSq * dU * dU;
          h01 += wn * alphaSq * dU * dV;
          h11 += wn * alphaSq * dV * dV;
        }
      }
    }

    if (endpointModel == 0u) {
      if (phaseDof < 1u || !(h00 > 1e-12) || !(iff > 0.0) || !std::isfinite(iff))
        return out;
      out.covInv[1][1] = 1.0 / iff;
      out.predictedFreqSigmaHz = std::sqrt(out.covInv[1][1]);
      out.rateSigmaHzS = 0.0;
      out.conditionNumber = 1.0;
      out.rankSufficient = std::isfinite(out.predictedFreqSigmaHz);
      return out;
    }

    if (phaseDof < 2u) return out;
    const double trH = h00 + h11;
    const double detH = h00 * h11 - h01 * h01;
    if (!(h00 > 1e-12) || !(h11 > 1e-12) || !(trH > 0.0) ||
        !(detH > 1e-12) || !(detH > 1e-10 * trH * trH) || !std::isfinite(detH))
      return out;

    const double diffH = h00 - h11;
    const double discH = std::sqrt(std::max(0.0, diffH * diffH + 4.0 * h01 * h01));
    const double lamMax = 0.5 * (trH + discH);
    const double lamMin = 0.5 * (trH - discH);
    if (!(lamMin > 0.0) || !(lamMax > 0.0)) return out;
    out.conditionNumber = lamMax / lamMin;
    if (!(out.conditionNumber < 1e8) || !std::isfinite(out.conditionNumber)) return out;

    const double detI = iff * iaa - ifa * ifa;
    if (!(detI > 0.0) || !std::isfinite(detI)) return out;
    const double invDetI = 1.0 / detI;
    out.covInv[1][1] = iaa * invDetI;
    out.covInv[1][2] = -ifa * invDetI;
    out.covInv[2][1] = out.covInv[1][2];
    out.covInv[2][2] = iff * invDetI;

    const double tauDue = tDueSec - meanT;
    const double varF = out.covInv[1][1] + 2.0 * tauDue * out.covInv[1][2] +
                        tauDue * tauDue * out.covInv[2][2];
    const double varFDot = out.covInv[2][2];
    if (!(varF >= 0.0) || !(varFDot >= 0.0) || !std::isfinite(varF) || !std::isfinite(varFDot))
      return out;
    out.predictedFreqSigmaHz = std::sqrt(varF);
    out.rateSigmaHzS = std::sqrt(varFDot);
    out.rankSufficient = std::isfinite(out.predictedFreqSigmaHz) && std::isfinite(out.rateSigmaHzS);
    return out;
  }

  // Exact variance-reduction factor Var(N_coh) / Var(N_nc) of the unweighted noncoherent
  // training noise estimator N_nc = (1 / (M * K)) sum_{m,i} |Z_{m,i}|^2 relative to the
  // M-DOF coherent-sum estimator N_coh = (1 / M) sum_m |(1/sqrt(K)) sum_i Z_{m,i}|^2 when
  // active frames i=1..K have interpolation variances v_i:
  //   Var(N_coh) / Var(N_nc) = (sum_i v_i)^2 / (sum_i v_i^2) in [1, K].
  // Equals K only when all active frames share identical interpolation variance; e.g.,
  // 6 alternating {1.0, 0.5} frames yield (4.5)^2 / 3.75 = 5.4x (not 6x or 8x).
  static double noncoherentNoiseVarianceReductionFactor(
    const std::vector<double>& activeInterpVars) noexcept
  {
    double sumV = 0.0;
    double sumV2 = 0.0;
    for (double v : activeInterpVars) {
      if (std::isfinite(v) && v > 0.0) {
        sumV += v;
        sumV2 += v * v;
      }
    }
    if (!(sumV > 0.0) || !(sumV2 > 0.0)) return 1.0;
    const double factor = (sumV * sumV) / sumV2;
    return (std::isfinite(factor) && factor >= 1.0) ? factor : 1.0;
  }

  // Never clamp alpha upward! Returns 0.0 if familyPfa / trials underflows or cannot be
  // accurately solved without inflating the requested false-alarm budget.
  static double safeBonferroniPfa(double familyPfa, uint64_t trials) noexcept
  {
    if (!(familyPfa > 0.0) || !(familyPfa < 1.0) || !std::isfinite(familyPfa) || trials == 0u)
      return 0.0;
    const double p = familyPfa / double(trials);
    if (!(p >= 1e-300) || !(p < 1.0) || !std::isfinite(p))
      return 0.0;
    return std::min(p, 0.5);
  }

  // Never clamp alpha upward! Sidak split 1 - (1 - p)^(1/N), refusing underflow.
  static double safeSidakPfa(double familyPfa, uint64_t trials) noexcept
  {
    if (!(familyPfa > 0.0) || !(familyPfa < 1.0) || !std::isfinite(familyPfa) || trials == 0u)
      return 0.0;
    const double capped = std::min(0.5, familyPfa);
    const double p = (trials <= 1u)
      ? capped
      : -std::expm1(std::log1p(-capped) / double(trials));
    if (!(p >= 1e-300) || !(p < 1.0) || !std::isfinite(p))
      return 0.0;
    return std::min(p, 0.5);
  }

  // Additive Single-OR-Multi pre-track GLRT evaluation with exact budget split
  // (ordinarySingleLaneFraction + (1 - ordinarySingleLaneFraction)): a weak/faded
  // secondary lane can NEVER suppress a strong primary-lane detection.
  struct AdditiveGlrtEvaluation
  {
    bool valid = false;
    bool singleLaneDetected = false;
    bool multiLaneDetected = false;
    bool detected = false;
    uint32_t depth = 0;
    uint32_t contributingLanes = 0;
    double singleLaneSnr = 0.0;
    double singleLaneThreshold = 0.0;
    double multiLaneStatistic = 0.0;
    double multiLaneThreshold = 0.0;
    double meanTemporalCoherence = 0.0;
    std::vector<LaneCoherentSample> lanes;
  };

  // Calibrated twofold zero-padded fine-Doppler offsets within one bin spacing
  // (1 trial at D1, 4 at D2, 8 at D4, 16 at D8 for non-overlapping CPIs -> worst-case
  // frequency scalloping <= 0.91 dB; respects actual hopSec for overlapping CPIs).
  static std::vector<double> fineDopplerOffsetsHz(uint32_t depth, double binSpacingHz,
    double hopSec = 0.0)
  {
    if (depth <= 1 || !(binSpacingHz > 0.0) || !std::isfinite(binSpacingHz)) return {0.0};
    uint32_t n = 2u * depth;
    if (hopSec > 0.0 && std::isfinite(hopSec)) {
      const double targetStep = 1.0 / (2.0 * double(depth) * hopSec);
      if (targetStep > 0.0 && std::isfinite(targetStep))
        n = std::max(n, uint32_t(std::ceil(binSpacingHz / targetStep)));
    }
    n = std::min<uint32_t>(32u, n);
    const double step = binSpacingHz / double(n);
    std::vector<double> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i)
      out.push_back(-0.5 * binSpacingHz + double(i) * step);
    return out;
  }

  // Calibrated physical acceleration grid (km/s^2) sized to bound BOTH:
  //   (1) quadratic inter-CPI phase error (dominates at D4/D8: step <= 2.8 / span^2 Hz/s), and
  //   (2) endpoint Doppler-bin drift across the aperture (dominates at D2: step <= 1 / (hop * span) Hz/s),
  // keeping worst-case midpoint (fine-Doppler x acceleration) scalloping loss < 1.5 dB across D2/D4/D8.
  static std::vector<double> accelerationGridKmS2(uint32_t depth, double hopSec,
    uint64_t refFreqHz, double maxAccelKmS2)
  {
    if (depth < 2 || !(hopSec > 0.0) || !refFreqHz || !(maxAccelKmS2 > 0.0)) return {0.0};
    const double spanSec = double(depth - 1u) * hopSec;
    const double maxDfStepHzS = std::min(2.8 / (spanSec * spanSec), 0.70 / (hopSec * spanSec));
    const double stepKmS2 = maxDfStepHzS * (kSpeedOfLightKmS / double(refFreqHz));
    const int halfCount = std::min(64, int(std::ceil(maxAccelKmS2 / std::max(1e-9, stepKmS2))));
    std::vector<double> out;
    out.reserve(std::size_t(2 * halfCount + 1));
    for (int k = -halfCount; k <= halfCount; ++k)
      out.push_back(double(k) * stepKmS2);
    return out;
  }

  // WGS84 ECEF 3D Euclidean separation in metres.
  static double transmitterDistanceM(const TransmitterSite& a, const TransmitterSite& b)
  {
    if (!a.valid || !b.valid) return std::numeric_limits<double>::infinity();
    const auto toEcef = [](const TransmitterSite& s) {
      constexpr double kA = 6378137.0;
      constexpr double kE2 = 6.6943799901413165e-3;
      const double lat = s.latitudeDeg * kPi / 180.0;
      const double lon = s.longitudeDeg * kPi / 180.0;
      const double sinLat = std::sin(lat), cosLat = std::cos(lat);
      const double n = kA / std::sqrt(1.0 - kE2 * sinLat * sinLat);
      return std::array<double, 3>{
        (n + s.altitudeM) * cosLat * std::cos(lon),
        (n + s.altitudeM) * cosLat * std::sin(lon),
        (n * (1.0 - kE2) + s.altitudeM) * sinLat};
    };
    const auto ea = toEcef(a);
    const auto eb = toEcef(b);
    const double dx = ea[0] - eb[0], dy = ea[1] - eb[1], dz = ea[2] - eb[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
  }

  static bool transmittersCoLocated(const TransmitterSite& a, const TransmitterSite& b,
    double radiusM = 100.0)
  {
    if (!a.valid || !b.valid) return false;
    if (!a.siteId.empty() && !b.siteId.empty()) return a.siteId == b.siteId;
    return transmitterDistanceM(a, b) <= radiusM;
  }

  // Pairwise-compatible, order-independent grouping of lanes sharing a physical
  // transmitter site. Returns index lists into `lanes`.
  static std::vector<std::vector<std::size_t>> groupCoLocatedLanes(
    const std::vector<LaneDescriptor>& lanes, double radiusM = 100.0)
  {
    std::vector<std::vector<std::size_t>> groups;
    for (std::size_t i = 0; i < lanes.size(); ++i) {
      if (!lanes[i].transmitter.valid) continue;
      bool placed = false;
      for (auto& group : groups) {
        bool compatible = true;
        for (const std::size_t member : group) {
          if (!transmittersCoLocated(lanes[member].transmitter, lanes[i].transmitter, radiusM)) {
            compatible = false;
            break;
          }
        }
        if (compatible && group.size() < kMaximumLanes) {
          group.push_back(i);
          placed = true;
          break;
        }
      }
      if (!placed) groups.push_back({i});
    }
    return groups;
  }

  MultiChannelCoherentCombiner(Config config, std::vector<LaneDescriptor> lanes)
    : config_(std::move(config)), lanes_(std::move(lanes))
  {
    if (lanes_.empty() || lanes_.size() > kMaximumLanes)
      throw std::invalid_argument("MultiChannelCoherentCombiner requires 1..8 lanes");
    if (config_.maximumCpis != 2 && config_.maximumCpis != 4 && config_.maximumCpis != 8)
      throw std::invalid_argument("MultiChannelCoherentCombiner maximumCpis must be 2, 4, or 8");
    if (config_.phaseDirection != 1 && config_.phaseDirection != -1)
      throw std::invalid_argument("MultiChannelCoherentCombiner phaseDirection must be +1 or -1");
    if (!(config_.pfa > 0.0 && config_.pfa < 1.0) || !std::isfinite(config_.pfa))
      throw std::invalid_argument("MultiChannelCoherentCombiner requires valid pfa in (0,1)");
    if (!config_.trainingCells || config_.trainingCells > 64 || config_.guardCells > 32)
      throw std::invalid_argument("MultiChannelCoherentCombiner CFAR window invalid");
    if (!std::isfinite(config_.minimumGuardRangeKm) || config_.minimumGuardRangeKm < 0.0)
      throw std::invalid_argument("MultiChannelCoherentCombiner minimumGuardRangeKm must be finite and >= 0");
    if (config_.maximumSubthresholdCandidates > kMaximumSubthresholdCandidates)
      config_.maximumSubthresholdCandidates = kMaximumSubthresholdCandidates;
    for (std::size_t i = 0; i < lanes_.size(); ++i) {
      if (lanes_[i].laneId.empty() || !lanes_[i].frequencyHz || !lanes_[i].sampleRateHz)
        throw std::invalid_argument("MultiChannelCoherentCombiner lane descriptor invalid");
      for (std::size_t j = 0; j < i; ++j) {
        if (lanes_[i].laneId == lanes_[j].laneId)
          throw std::invalid_argument("MultiChannelCoherentCombiner duplicate lane ID");
        if (lanes_[i].transmitter.valid && lanes_[j].transmitter.valid &&
            !transmittersCoLocated(lanes_[i].transmitter, lanes_[j].transmitter,
                                   config_.coLocationRadiusM))
          throw std::invalid_argument("MultiChannelCoherentCombiner lanes are not co-located");
      }
    }
    history_.resize(lanes_.size());
    lastConditioningIdentity_.resize(lanes_.size());
    consecutiveCondMismatch_.assign(lanes_.size(), 0u);
    consecutiveRfiCensored_.assign(lanes_.size(), 0u);
    lastConditioningResetEpoch_.assign(lanes_.size(), 0u);
    lastConditioningResetSequence_.assign(lanes_.size(), 0u);
  }

  void reset()
  {
    for (auto& deque : history_) deque.clear();
    for (auto& id : lastConditioningIdentity_) id.clear();
    std::fill(consecutiveCondMismatch_.begin(), consecutiveCondMismatch_.end(), 0u);
    std::fill(consecutiveRfiCensored_.begin(), consecutiveRfiCensored_.end(), 0u);
    std::fill(lastConditioningResetEpoch_.begin(), lastConditioningResetEpoch_.end(), 0u);
    std::fill(lastConditioningResetSequence_.begin(), lastConditioningResetSequence_.end(), 0u);
    lastPushReport_ = {};
    lockedHopSamples_ = 0;
  }

  std::size_t laneCount() const noexcept { return lanes_.size(); }
  uint32_t availableCpis() const noexcept
  {
    return history_.empty() ? 0u : uint32_t(history_.front().size());
  }
  const CohortPushReport& lastPushReport() const noexcept { return lastPushReport_; }

  // Ordered reference-conditioning quality tier so transient-degradation censoring is
  // strictly asymmetric:
  //   - A dip DOWN to a degraded/fallback mode (e.g. atsc_remodulation -> pilot_aided -> raw,
  //     or clutRaw=0 -> clutRaw=1) is censored in place for up to
  //     (conditioningSwitchConfirmCpis - 1) CPIs to preserve coherent history.
  //   - A recovery / upgrade UP to a higher-tier locked mode ALWAYS switches immediately
  //     with zero recovery censoring (never discards the first 1..2 good locked CPIs).
  // Understands BOTH CanonicalRadar production gauge strings
  // ("...canonical-reference-v1:<arr>:<stdLen>:<std>:<modeLen>:<mode>:<applied>:...")
  // and symbolic/test mode identities ("atsc_remodulation", "pilot_aided", "raw").
  static int conditioningQualityTier(std::string_view id) noexcept
  {
    if (id.empty()) return 10;

    auto containsCi = [](std::string_view hay, std::string_view needle) noexcept -> bool {
      if (needle.empty() || hay.size() < needle.size()) return false;
      for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
          unsigned char a = static_cast<unsigned char>(hay[i + j]);
          unsigned char b = static_cast<unsigned char>(needle[j]);
          if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
          if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
          if (a != b) { match = false; break; }
        }
        if (match) return true;
      }
      return false;
    };

    int tier = 10;
    constexpr std::string_view kCanonPrefix = "canonical-reference-v1:";
    const std::size_t canonPos = id.find(kCanonPrefix);
    if (canonPos != std::string_view::npos) {
      std::size_t pos = canonPos + kCanonPrefix.size();
      auto skipField = [&]() noexcept -> bool {
        const std::size_t colon = id.find(':', pos);
        if (colon == std::string_view::npos) return false;
        pos = colon + 1u;
        return true;
      };
      auto readLenPrefixed = [&](std::string_view& out) noexcept -> bool {
        const std::size_t colon = id.find(':', pos);
        if (colon == std::string_view::npos || colon == pos) return false;
        std::size_t len = 0u;
        for (std::size_t k = pos; k < colon; ++k) {
          const char ch = id[k];
          if (ch < '0' || ch > '9') return false;
          len = len * 10u + std::size_t(ch - '0');
          if (len > id.size()) return false;
        }
        const std::size_t start = colon + 1u;
        if (start + len > id.size()) return false;
        out = id.substr(start, len);
        pos = start + len;
        if (pos < id.size()) {
          if (id[pos] != ':') return false;
          ++pos;
        }
        return true;
      };

      std::string_view stdStr, modeStr;
      if (skipField() && readLenPrefixed(stdStr) && readLenPrefixed(modeStr) && pos < id.size()) {
        const bool applied = (id[pos] == '1');
        if (!applied) {
          tier = 0; // Unapplied conditioning => effective raw fallback
        } else if (containsCi(modeStr, "remod")) {
          tier = 30; // Full remodulation (e.g. atsc_remodulation)
        } else if (containsCi(modeStr, "pilot")) {
          tier = 20; // Pilot-aided conditioning (e.g. pilot_aided)
        } else if (containsCi(modeStr, "raw")) {
          tier = 0;
        } else {
          tier = 20; // Generic applied conditioning
        }
        if (tier > 0) {
          if (containsCi(id, ":clutraw=1")) tier = std::max(1, tier - 4);
          if (containsCi(id, ":cafraw=1")) tier = std::max(1, tier - 6);
        }
        return tier;
      }
    }

    if (containsCi(id, "remod")) {
      tier = 30;
    } else if (containsCi(id, "pilot")) {
      tier = 20;
    } else if (containsCi(id, "raw") || containsCi(id, "fallback") ||
               containsCi(id, "degraded") || containsCi(id, "unconditioned")) {
      tier = 0;
    } else {
      tier = 10;
    }
    if (tier > 0) {
      if (containsCi(id, ":clutraw=1")) tier = std::max(1, tier - 4);
      if (containsCi(id, ":cafraw=1")) tier = std::max(1, tier - 6);
    }
    return tier;
  }

  // Push one synchronized multi-lane CPI cohort. Every lane must match the
  // exact same capture epoch and half-open sample interval [firstSample, endSample).
  bool pushCohort(const std::vector<LaneFrame>& cohort)
  {
    lastPushReport_ = {};
    if (cohort.size() != lanes_.size()) return false;
    uint64_t epoch = 0, first = 0, end = 0, seq = 0;
    uint32_t capRate = 0;
    std::vector<StoredFrame> prepared(lanes_.size());
    std::vector<bool> explicitQualityCensored(lanes_.size(), false);
    std::vector<bool> hasExternalRfiFlag(lanes_.size(), false);
    std::vector<bool> externalRfiCensored(lanes_.size(), false);
    for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
      const auto found = std::find_if(cohort.begin(), cohort.end(),
        [&](const LaneFrame& f) { return f.laneId == lanes_[idx].laneId; });
      if (found == cohort.end() || bool(found->caf) == bool(found->compactCaf) || !found->captureSampleRateHz ||
          found->endSample <= found->firstSample)
        return false;
      if (idx == 0) {
        epoch = found->captureEpoch;
        first = found->firstSample;
        end = found->endSample;
        seq = found->sequence;
        capRate = found->captureSampleRateHz;
      } else if (found->captureEpoch != epoch || found->firstSample != first ||
                 found->endSample != end || found->captureSampleRateHz != capRate) {
        return false;
      }
      if (!found->pilot) return false;
      const auto corr = CoherentPathEvidence::pilotCorrection(
        *found->pilot, config_.minimumPilotCoherence);
      if (!corr) return false;
      const CafView view{found->caf.get(), found->compactCaf.get()};
      if (view.rows() == 0 || view.cols() == 0 || view.doppler().size() != view.rows() ||
          view.delay().size() < 2)
        return false;
      hasExternalRfiFlag[idx] = found->hasExternalRfiFlag;
      externalRfiCensored[idx] = found->externalRfiCensored;
      // When an independent external quality/RFI gate is supplied (strictly disjoint from
      // CAF CUT/training cells -> ancillary), bypass the CAF-median probe completely.
      const double medPow = (config_.censorDegradedCpis && !found->hasExternalRfiFlag)
        ? estimateFrameMedianPower(view)
        : 0.0;
      explicitQualityCensored[idx] = found->qualityCensored;
      const std::string normCondId = normalizeConditioningIdentity(found->referenceConditioningIdentity);
      prepared[idx] = StoredFrame{
        epoch, seq, first, end, capRate, found->localDftPhaseOriginTwiceSamples,
        *corr, found->caf, normCondId, false, medPow, found->compactCaf, view};
    }

    if (!history_.front().empty()) {
      const auto& prev = history_.front().front();
      if (epoch != prev.captureEpoch || capRate != prev.captureSampleRateHz ||
          first <= prev.firstSample || (end - first) != (prev.endSample - prev.firstSample)) {
        reset();
      } else {
        const uint64_t hop = first - prev.firstSample;
        if (lockedHopSamples_ != 0 && hop != lockedHopSamples_) {
          const bool sparseGapOk =
            config_.allowSparseGaps &&
            (hop % lockedHopSamples_ == 0u) &&
            (hop / lockedHopSamples_) >= 2u &&
            (hop / lockedHopSamples_) <= uint64_t(config_.maxGapMultiplier);
          if (sparseGapOk) {
            ++lastPushReport_.sparseGapsTolerated;
          } else {
            reset();
          }
        } else {
          lockedHopSamples_ = hop;
        }
      }
    }

    const uint32_t confirmThreshold = std::max<uint32_t>(1u, config_.conditioningSwitchConfirmCpis);
    for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
      bool frameCensored = false;

      // 1) Asymmetric conditioning-identity transition check:
      //    - Upgrading/recovering UP to a higher-quality locked mode (e.g. raw -> pilot_aided
      //      or raw/pilot_aided -> atsc_remodulation) switches IMMEDIATELY without censoring
      //      the first 1..2 good locked CPIs.
      //    - Dipping DOWN to a degraded fallback mode (or same-tier transient glitch) censors
      //      in place for up to (confirmThreshold - 1) CPIs, only resetting history if the
      //      fallback persists for confirmThreshold consecutive CPIs.
      const std::string& nextId = prepared[idx].referenceConditioningIdentity;
      if (!lastConditioningIdentity_[idx].empty() && lastConditioningIdentity_[idx] != nextId) {
        const bool isUpgrade =
          conditioningQualityTier(nextId) > conditioningQualityTier(lastConditioningIdentity_[idx]);
        if (config_.censorDegradedCpis && !isUpgrade) {
          ++consecutiveCondMismatch_[idx];
          if (consecutiveCondMismatch_[idx] < confirmThreshold) {
            frameCensored = true;
          } else {
            history_[idx].clear();
            lastConditioningIdentity_[idx] = nextId;
            consecutiveCondMismatch_[idx] = 0u;
            consecutiveRfiCensored_[idx] = 0u;
            ++lastPushReport_.conditioningResets;
            lastPushReport_.resetLaneIds.push_back(lanes_[idx].laneId);
            lastPushReport_.resetReasons.push_back("causal_conditioning_identity_changed");
            lastConditioningResetEpoch_[idx] = prepared[idx].captureEpoch;
            lastConditioningResetSequence_[idx] = prepared[idx].sequence;
          }
        } else {
          history_[idx].clear();
          lastConditioningIdentity_[idx] = nextId;
          consecutiveCondMismatch_[idx] = 0u;
          consecutiveRfiCensored_[idx] = 0u;
          ++lastPushReport_.conditioningResets;
          lastPushReport_.resetLaneIds.push_back(lanes_[idx].laneId);
          lastPushReport_.resetReasons.push_back("causal_conditioning_identity_changed");
          lastConditioningResetEpoch_[idx] = prepared[idx].captureEpoch;
          lastConditioningResetSequence_[idx] = prepared[idx].sequence;
        }
      } else {
        lastConditioningIdentity_[idx] = nextId;
        consecutiveCondMismatch_[idx] = 0u;
      }

      // 2) Explicit quality censor, independent external RFI flag, or fallback same-mode
      //    CAF-median noise-floor spike check:
      //    - When hasExternalRfiFlag is true, externalRfiCensored is used directly without
      //      inspecting the CAF map (strictly ancillary / disjoint from CAF CUT & training cells).
      //    - Otherwise, falls back to the 2D stratified CAF-median probe (delay > 0), which is
      //      mildly data-dependent unless an independent external quality flag is provided.
      //      Runs AFTER conditioning transitions and compares medianPower strictly against
      //      uncensored frames of the SAME normalized conditioning identity (empty identity
      //      is normalized to "unknown" and never wildcard-matches named modes).
      //      After maxConsecutiveSameModeRfiCensored consecutive same-mode high-floor frames,
      //      admit the new noise regime and reset the historical baseline so persistent
      //      level shifts do not blind the ring buffer indefinitely.
      if (config_.censorDegradedCpis && !frameCensored) {
        if (explicitQualityCensored[idx]) {
          frameCensored = true;
          consecutiveRfiCensored_[idx] = 0u;
        } else if (hasExternalRfiFlag[idx]) {
          frameCensored = externalRfiCensored[idx];
          consecutiveRfiCensored_[idx] = 0u;
        } else if (config_.maxRfiNoiseSpikeRatio > 1.0 &&
                   std::isfinite(config_.maxRfiNoiseSpikeRatio) &&
                   prepared[idx].medianPower > 1e-30 &&
                   history_[idx].size() >= 2u) {
          std::array<double, kMaximumDepth> histMeds{};
          uint32_t medCount = 0u;
          for (const auto& f : history_[idx]) {
            if (!f.censored && f.medianPower > 1e-30 && medCount < kMaximumDepth &&
                f.referenceConditioningIdentity == nextId) {
              histMeds[medCount++] = f.medianPower;
            }
          }
          if (medCount >= 2u) {
            const auto mid = histMeds.begin() + (medCount / 2u);
            std::nth_element(histMeds.begin(), mid, histMeds.begin() + medCount);
            const double baselineMed = *mid;
            if (baselineMed > 1e-30 &&
                prepared[idx].medianPower > baselineMed * config_.maxRfiNoiseSpikeRatio) {
              ++consecutiveRfiCensored_[idx];
              if (config_.maxConsecutiveSameModeRfiCensored > 0u &&
                  consecutiveRfiCensored_[idx] > config_.maxConsecutiveSameModeRfiCensored) {
                // Sustained level step confirmed: admit new regime and reset old baseline.
                history_[idx].clear();
                consecutiveRfiCensored_[idx] = 0u;
                frameCensored = false;
              } else {
                frameCensored = true;
              }
            } else {
              consecutiveRfiCensored_[idx] = 0u;
            }
          } else {
            consecutiveRfiCensored_[idx] = 0u;
          }
        } else {
          consecutiveRfiCensored_[idx] = 0u;
        }
      } else if (frameCensored) {
        consecutiveRfiCensored_[idx] = 0u;
      }

      if (frameCensored) {
        prepared[idx].censored = true;
        ++lastPushReport_.censoredCpis;
      }
      history_[idx].push_front(std::move(prepared[idx]));
      while (history_[idx].size() > config_.maximumCpis) history_[idx].pop_back();
    }
    return true;
  }

  CohortPushReport pushCohortWithReport(const std::vector<LaneFrame>& cohort, bool* acceptedOut = nullptr)
  {
    const bool accepted = pushCohort(cohort);
    if (acceptedOut) *acceptedOut = accepted;
    return lastPushReport_;
  }

  // Exact survival function P(sum_{k=1}^K R_k > thresholdSum) for independent
  // per-lane CA-CFAR ratios R_k ~ F(2, 2*M_k) (Lomax with survival (1 + r/M_k)^(-M_k)
  // and PDF (1 + r/M_k)^(-(M_k+1))).
  static double independentCfarSumSurvival(
    double thresholdSum, const std::vector<uint32_t>& laneTrainingCells)
  {
    if (laneTrainingCells.empty() || laneTrainingCells.size() > 16)
      throw std::invalid_argument("independentCfarSumSurvival requires 1..16 lanes");
    for (uint32_t m : laneTrainingCells) {
      if (m == 0)
        throw std::invalid_argument("independentCfarSumSurvival requires positive training counts");
    }
    if (!std::isfinite(thresholdSum))
      throw std::invalid_argument("independentCfarSumSurvival requires finite threshold");
    if (thresholdSum <= 0.0) return 1.0;

    if (laneTrainingCells.size() == 1)
      return lomaxSurvival(thresholdSum, laneTrainingCells.front());

    std::vector<uint32_t> sortedM = laneTrainingCells;
    std::sort(sortedM.begin(), sortedM.end());
    LomaxSumModel model(sortedM, thresholdSum);
    return model.survival(thresholdSum);
  }

  // Exact inverse threshold solver: finds T > 0 such that
  // P(sum_{k=1}^K R_k > T) == pfa for independent R_k ~ F(2, 2*M_k),
  // cached by (pfa, sorted laneTrainingCells) for negligible runtime overhead.
  static double independentCfarSumThreshold(
    double pfa, const std::vector<uint32_t>& laneTrainingCells)
  {
    if (!(pfa > 0.0) || !(pfa < 1.0) || !std::isfinite(pfa))
      throw std::invalid_argument("independentCfarSumThreshold requires pfa in (0, 1)");
    if (laneTrainingCells.empty() || laneTrainingCells.size() > 16)
      throw std::invalid_argument("independentCfarSumThreshold requires 1..16 lanes");
    for (uint32_t m : laneTrainingCells) {
      if (m == 0)
        throw std::invalid_argument("independentCfarSumThreshold requires positive training counts");
    }

    if (laneTrainingCells.size() == 1) {
      const double m = double(laneTrainingCells.front());
      return m * std::expm1(-std::log(pfa) / m);
    }

    std::vector<uint32_t> sortedM = laneTrainingCells;
    std::sort(sortedM.begin(), sortedM.end());

    struct CacheKey
    {
      double pfa;
      std::vector<uint32_t> ms;
      bool operator<(const CacheKey& o) const
      {
        if (pfa != o.pfa) return pfa < o.pfa;
        return ms < o.ms;
      }
    };
    static std::mutex cacheMutex;
    static std::map<CacheKey, double> cache;

    const CacheKey key{pfa, sortedM};
    {
      std::lock_guard<std::mutex> lock(cacheMutex);
      const auto it = cache.find(key);
      if (it != cache.end()) return it->second;
    }

    const std::size_t K = sortedM.size();
    double tLo = 0.0;
    double tHi = 0.0;
    const double pfaOverK = pfa / double(K);
    if (!(pfaOverK > 0.0) || !std::isfinite(pfaOverK))
      return std::numeric_limits<double>::infinity();
    for (uint32_t mInt : sortedM) {
      const double m = double(mInt);
      tLo = std::max(tLo, m * std::expm1(-std::log(pfa) / m));
      tHi = std::max(tHi, double(K) * m * std::expm1(-std::log(pfaOverK) / m));
    }
    if (!std::isfinite(tLo) || !std::isfinite(tHi) || tHi > 1e150)
      return std::numeric_limits<double>::infinity();
    if (!(tHi > tLo)) tHi = std::max(tLo * 2.0, 1.0);

    LomaxSumModel model(sortedM, tHi);
    while (model.survival(tHi) > pfa) {
      tLo = tHi;
      tHi *= 2.0;
      if (!std::isfinite(tHi) || tHi > 1e150)
        return std::numeric_limits<double>::infinity();
      model = LomaxSumModel(sortedM, tHi);
    }

    double lo = tLo;
    double hi = tHi;
    for (int iter = 0; iter < 64; ++iter) {
      const double mid = lo + 0.5 * (hi - lo);
      if (mid == lo || mid == hi) break;
      if (model.survival(mid) > pfa) lo = mid;
      else hi = mid;
    }

    {
      std::lock_guard<std::mutex> lock(cacheMutex);
      if (cache.size() >= 4096) cache.clear();
      cache.emplace(key, hi);
    }
    return hi;
  }

  // Exact survival function P(sum_{k=1}^K R_{nc,k} > thresholdSum) for independent
  // per-lane D-CPI noncoherent CA-CFAR ratios R_{nc,k} ~ F(2*D, 2*M_k*D)
  // (where R_{nc,k} = (sum_{d=1}^D |z_{k,d}|^2 / D) / ((1/(M_k*D)) sum_{m,d} |z_{k,m,d}|^2)).
  static double independentNoncoherentSumSurvival(
    double thresholdSum, const std::vector<uint32_t>& laneTrainingCells, uint32_t depth)
  {
    if (depth == 1) return independentCfarSumSurvival(thresholdSum, laneTrainingCells);
    if (depth < 1u || depth > kMaximumDepth)
      throw std::invalid_argument("independentNoncoherentSumSurvival requires depth in 1..8");
    if (laneTrainingCells.empty() || laneTrainingCells.size() > 16)
      throw std::invalid_argument("independentNoncoherentSumSurvival requires 1..16 lanes");
    for (uint32_t m : laneTrainingCells) {
      if (m == 0)
        throw std::invalid_argument("independentNoncoherentSumSurvival requires positive training counts");
    }
    if (!std::isfinite(thresholdSum))
      throw std::invalid_argument("independentNoncoherentSumSurvival requires finite threshold");
    if (thresholdSum <= 0.0) return 1.0;

    if (laneTrainingCells.size() == 1)
      return detection::integrated_cfar::survival(thresholdSum, laneTrainingCells.front(), depth);

    std::vector<uint32_t> sortedM = laneTrainingCells;
    std::sort(sortedM.begin(), sortedM.end());
    LomaxSumModel model(sortedM, thresholdSum, depth);
    return model.survival(thresholdSum);
  }

  // Exact inverse threshold solver for sums of independent F(2*D, 2*M_k*D) noncoherent
  // CA-CFAR ratios across K lanes, cached by (pfa, depth, sorted laneTrainingCells).
  static double independentNoncoherentSumThreshold(
    double pfa, const std::vector<uint32_t>& laneTrainingCells, uint32_t depth)
  {
    if (depth == 1) return independentCfarSumThreshold(pfa, laneTrainingCells);
    if (depth < 1u || depth > kMaximumDepth)
      throw std::invalid_argument("independentNoncoherentSumThreshold requires depth in 1..8");
    if (!(pfa > 0.0) || !(pfa < 1.0) || !std::isfinite(pfa))
      throw std::invalid_argument("independentNoncoherentSumThreshold requires pfa in (0, 1)");
    if (laneTrainingCells.empty() || laneTrainingCells.size() > 16)
      throw std::invalid_argument("independentNoncoherentSumThreshold requires 1..16 lanes");
    for (uint32_t m : laneTrainingCells) {
      if (m == 0)
        throw std::invalid_argument("independentNoncoherentSumThreshold requires positive training counts");
    }

    if (laneTrainingCells.size() == 1)
      return detection::integrated_cfar::alpha(pfa, laneTrainingCells.front(), depth);

    std::vector<uint32_t> sortedM = laneTrainingCells;
    std::sort(sortedM.begin(), sortedM.end());

    struct CacheKey
    {
      double pfa;
      uint32_t depth;
      std::vector<uint32_t> ms;
      bool operator<(const CacheKey& o) const
      {
        if (pfa != o.pfa) return pfa < o.pfa;
        if (depth != o.depth) return depth < o.depth;
        return ms < o.ms;
      }
    };
    static std::mutex cacheMutex;
    static std::map<CacheKey, double> cache;

    const CacheKey key{pfa, depth, sortedM};
    {
      std::lock_guard<std::mutex> lock(cacheMutex);
      const auto it = cache.find(key);
      if (it != cache.end()) return it->second;
    }

    const std::size_t K = sortedM.size();
    double tLo = 0.0;
    double tHi = 0.0;
    const double pfaOverK = pfa / double(K);
    if (!(pfaOverK > 0.0) || !std::isfinite(pfaOverK))
      return std::numeric_limits<double>::infinity();
    try {
      for (uint32_t mInt : sortedM) {
        tLo = std::max(tLo, detection::integrated_cfar::alpha(pfa, mInt, depth));
        tHi = std::max(tHi, double(K) * detection::integrated_cfar::alpha(pfaOverK, mInt, depth));
      }
    } catch (const std::overflow_error&) {
      return std::numeric_limits<double>::infinity();
    }
    if (!std::isfinite(tLo) || !std::isfinite(tHi) || tHi > 1e150)
      return std::numeric_limits<double>::infinity();
    if (!(tHi > tLo)) tHi = std::max(tLo * 2.0, 1.0);

    LomaxSumModel model(sortedM, tHi, depth);
    while (model.survival(tHi) > pfa) {
      tLo = tHi;
      tHi *= 2.0;
      if (!std::isfinite(tHi) || tHi > 1e150)
        return std::numeric_limits<double>::infinity();
      model = LomaxSumModel(sortedM, tHi, depth);
    }

    double lo = tLo;
    double hi = tHi;
    for (int iter = 0; iter < 64; ++iter) {
      const double mid = lo + 0.5 * (hi - lo);
      if (mid == lo || mid == hi) break;
      if (model.survival(mid) > pfa) lo = mid;
      else hi = mid;
    }

    {
      std::lock_guard<std::mutex> lock(cacheMutex);
      if (cache.size() >= 4096) cache.clear();
      cache.emplace(key, hi);
    }
    return hi;
  }

  // Exact survival function P(sum_{k=1}^K w_k * R_k > thresholdSum) for independent
  // per-lane CA-CFAR ratios R_k ~ F(2*S_k, 2*M_k*S_k) with strictly positive causal
  // prior-frozen weights w_k > 0 and arbitrary per-lane segment counts S_k in 1..8.
  // Exact under independent proper complex Gaussian projected samples with common
  // within-lane segment variance.
  static double weightedCfarSumSurvival(
    double thresholdSum, const std::vector<uint32_t>& laneTrainingCells,
    const std::vector<double>& laneWeights, const std::vector<uint32_t>& laneSegments)
  {
    if (laneTrainingCells.empty() || laneTrainingCells.size() > 64 ||
        laneWeights.size() != laneTrainingCells.size() ||
        laneSegments.size() != laneTrainingCells.size())
      throw std::invalid_argument("weightedCfarSumSurvival requires matching 1..64 lanes, weights, and segments");
    if (!std::isfinite(thresholdSum))
      throw std::invalid_argument("weightedCfarSumSurvival requires finite threshold");
    double wMax = 0.0;
    for (std::size_t i = 0; i < laneTrainingCells.size(); ++i) {
      if (laneTrainingCells[i] == 0)
        throw std::invalid_argument("weightedCfarSumSurvival requires positive training counts");
      if (laneSegments[i] < 1u || laneSegments[i] > kMaximumDepth)
        throw std::invalid_argument("weightedCfarSumSurvival requires per-lane segments in 1..8");
      if (!std::isfinite(laneWeights[i]) || !(laneWeights[i] > 0.0))
        throw std::invalid_argument("weightedCfarSumSurvival requires strictly positive finite weights");
      wMax = std::max(wMax, laneWeights[i]);
    }
    if (thresholdSum <= 0.0) return 1.0;

    const double tNorm = thresholdSum / wMax;
    if (laneTrainingCells.size() == 1)
      return lomaxSurvival(tNorm, laneTrainingCells.front(), laneSegments.front());

    struct Term
    {
      uint32_t m;
      uint32_t s;
      double w;
    };
    std::vector<Term> terms;
    terms.reserve(laneTrainingCells.size());
    for (std::size_t i = 0; i < laneTrainingCells.size(); ++i)
      terms.push_back({laneTrainingCells[i], laneSegments[i], laneWeights[i] / wMax});
    std::sort(terms.begin(), terms.end(), [](const Term& a, const Term& b) {
      const uint64_t ea = uint64_t(a.m) * uint64_t(a.s);
      const uint64_t eb = uint64_t(b.m) * uint64_t(b.s);
      if (ea != eb) return ea < eb;
      if (a.m != b.m) return a.m < b.m;
      if (a.s != b.s) return a.s < b.s;
      return a.w > b.w;
    });
    std::vector<uint32_t> ms;
    std::vector<uint32_t> ss;
    std::vector<double> ws;
    ms.reserve(terms.size());
    ss.reserve(terms.size());
    ws.reserve(terms.size());
    for (const auto& t : terms) {
      ms.push_back(t.m);
      ss.push_back(t.s);
      ws.push_back(t.w);
    }
    LomaxSumModel model(ms, ws, ss, tNorm);
    return model.survival(tNorm);
  }

  // Convenience overload for common segment count S across all lanes.
  static double weightedCfarSumSurvival(
    double thresholdSum, const std::vector<uint32_t>& laneTrainingCells,
    const std::vector<double>& laneWeights, uint32_t segments = 1)
  {
    if (segments < 1u || segments > kMaximumDepth)
      throw std::invalid_argument("weightedCfarSumSurvival requires segments in 1..8");
    return weightedCfarSumSurvival(
      thresholdSum, laneTrainingCells, laneWeights,
      std::vector<uint32_t>(laneTrainingCells.size(), segments));
  }

  // Exact inverse threshold solver: finds T > 0 such that
  // P(sum_{k=1}^K w_k * R_k > T) == pfa for independent R_k ~ F(2*S_k, 2*M_k*S_k)
  // with strictly positive causal prior-frozen weights w_k > 0 and exact per-lane
  // effective segment counts S_k in 1..8. Returns +inf if pfa cannot be safely bracketed.
  static double weightedCfarSumThreshold(
    double pfa, const std::vector<uint32_t>& laneTrainingCells,
    const std::vector<double>& laneWeights, const std::vector<uint32_t>& laneSegments)
  {
    if (!(pfa > 0.0) || !(pfa < 1.0) || !std::isfinite(pfa))
      throw std::invalid_argument("weightedCfarSumThreshold requires pfa in (0, 1)");
    if (laneTrainingCells.empty() || laneTrainingCells.size() > 64 ||
        laneWeights.size() != laneTrainingCells.size() ||
        laneSegments.size() != laneTrainingCells.size())
      throw std::invalid_argument("weightedCfarSumThreshold requires matching 1..64 lanes, weights, and segments");
    double wMax = 0.0;
    for (std::size_t i = 0; i < laneTrainingCells.size(); ++i) {
      if (laneTrainingCells[i] == 0)
        throw std::invalid_argument("weightedCfarSumThreshold requires positive training counts");
      if (laneSegments[i] < 1u || laneSegments[i] > kMaximumDepth)
        throw std::invalid_argument("weightedCfarSumThreshold requires per-lane segments in 1..8");
      if (!std::isfinite(laneWeights[i]) || !(laneWeights[i] > 0.0))
        throw std::invalid_argument("weightedCfarSumThreshold requires strictly positive finite weights");
      wMax = std::max(wMax, laneWeights[i]);
    }
    if (laneTrainingCells.size() == 1) {
      const uint32_t seg = laneSegments.front();
      if (seg == 1) {
        const double m = double(laneTrainingCells.front());
        const double val = m * std::expm1(-std::log(pfa) / m);
        return std::isfinite(val) ? (wMax * val) : std::numeric_limits<double>::infinity();
      }
      struct SingleCacheKey
      {
        double pfa;
        uint32_t segments;
        uint32_t m;
        bool operator<(const SingleCacheKey& o) const
        {
          if (pfa != o.pfa) return pfa < o.pfa;
          if (segments != o.segments) return segments < o.segments;
          return m < o.m;
        }
      };
      static std::mutex singleCacheMutex;
      static std::map<SingleCacheKey, double> singleCache;
      const SingleCacheKey key{pfa, seg, laneTrainingCells.front()};
      {
        std::lock_guard<std::mutex> lock(singleCacheMutex);
        const auto it = singleCache.find(key);
        if (it != singleCache.end()) return wMax * it->second;
      }
      double base = std::numeric_limits<double>::infinity();
      try {
        base = detection::integrated_cfar::alpha(pfa, laneTrainingCells.front(), seg);
      } catch (const std::overflow_error&) {
        return std::numeric_limits<double>::infinity();
      }
      if (!std::isfinite(base)) return std::numeric_limits<double>::infinity();
      {
        std::lock_guard<std::mutex> lock(singleCacheMutex);
        if (singleCache.size() >= 4096) singleCache.clear();
        singleCache.emplace(key, base);
      }
      return wMax * base;
    }

    struct Term
    {
      uint32_t m;
      uint32_t s;
      double w;
    };
    std::vector<Term> terms;
    terms.reserve(laneTrainingCells.size());
    for (std::size_t i = 0; i < laneTrainingCells.size(); ++i)
      terms.push_back({laneTrainingCells[i], laneSegments[i], laneWeights[i] / wMax});
    std::sort(terms.begin(), terms.end(), [](const Term& a, const Term& b) {
      const uint64_t ea = uint64_t(a.m) * uint64_t(a.s);
      const uint64_t eb = uint64_t(b.m) * uint64_t(b.s);
      if (ea != eb) return ea < eb;
      if (a.m != b.m) return a.m < b.m;
      if (a.s != b.s) return a.s < b.s;
      return a.w > b.w;
    });
    std::vector<uint32_t> ms;
    std::vector<uint32_t> ss;
    std::vector<double> ws;
    ms.reserve(terms.size());
    ss.reserve(terms.size());
    ws.reserve(terms.size());
    for (const auto& t : terms) {
      ms.push_back(t.m);
      ss.push_back(t.s);
      ws.push_back(t.w);
    }

    struct WeightedCacheKey
    {
      double pfa;
      std::vector<uint32_t> ss;
      std::vector<uint32_t> ms;
      std::vector<double> ws;
      bool operator<(const WeightedCacheKey& o) const
      {
        if (pfa != o.pfa) return pfa < o.pfa;
        if (ss != o.ss) return ss < o.ss;
        if (ms != o.ms) return ms < o.ms;
        return ws < o.ws;
      }
    };
    static std::mutex weightedCacheMutex;
    static std::map<WeightedCacheKey, double> weightedCache;
    const WeightedCacheKey key{pfa, ss, ms, ws};
    {
      std::lock_guard<std::mutex> lock(weightedCacheMutex);
      const auto it = weightedCache.find(key);
      if (it != weightedCache.end()) return wMax * it->second;
    }

    const std::size_t K = ms.size();
    const double pfaOverK = pfa / double(K);
    if (!(pfaOverK > 0.0) || !std::isfinite(pfaOverK))
      return std::numeric_limits<double>::infinity();
    double tLo = 0.0;
    double tHi = 0.0;
    try {
      for (std::size_t i = 0; i < K; ++i) {
        const double singlePfa = (ss[i] == 1)
          ? (double(ms[i]) * std::expm1(-std::log(pfa) / double(ms[i])))
          : detection::integrated_cfar::alpha(pfa, ms[i], ss[i]);
        const double unionPfa = (ss[i] == 1)
          ? (double(ms[i]) * std::expm1(-std::log(pfaOverK) / double(ms[i])))
          : detection::integrated_cfar::alpha(pfaOverK, ms[i], ss[i]);
        tLo = std::max(tLo, ws[i] * singlePfa);
        tHi += ws[i] * unionPfa;
      }
    } catch (const std::overflow_error&) {
      return std::numeric_limits<double>::infinity();
    }
    if (!std::isfinite(tLo) || !std::isfinite(tHi) || tHi > 1e150)
      return std::numeric_limits<double>::infinity();
    if (!(tHi > tLo)) tHi = std::max(tLo * 2.0, 1.0);

    LomaxSumModel model(ms, ws, ss, tHi);
    while (model.survival(tHi) > pfa) {
      tLo = tHi;
      tHi *= 2.0;
      if (!std::isfinite(tHi) || tHi > 1e150)
        return std::numeric_limits<double>::infinity();
      model = LomaxSumModel(ms, ws, ss, tHi);
    }

    double lo = tLo;
    double hi = tHi;
    for (int iter = 0; iter < 64; ++iter) {
      const double mid = lo + 0.5 * (hi - lo);
      if (mid == lo || mid == hi) break;
      if (model.survival(mid) > pfa) lo = mid;
      else hi = mid;
    }
    if (!std::isfinite(hi)) return std::numeric_limits<double>::infinity();
    {
      std::lock_guard<std::mutex> lock(weightedCacheMutex);
      if (weightedCache.size() >= 4096) weightedCache.clear();
      weightedCache.emplace(key, hi);
    }
    return wMax * hi;
  }

  // Convenience overload for common segment count S across all lanes.
  static double weightedCfarSumThreshold(
    double pfa, const std::vector<uint32_t>& laneTrainingCells,
    const std::vector<double>& laneWeights, uint32_t segments = 1)
  {
    if (segments < 1u || segments > kMaximumDepth)
      throw std::invalid_argument("weightedCfarSumThreshold requires segments in 1..8");
    return weightedCfarSumThreshold(
      pfa, laneTrainingCells, laneWeights,
      std::vector<uint32_t>(laneTrainingCells.size(), segments));
  }

  // Phase-aligned exact Dirichlet Doppler interpolation (accounting for the
  // uncentered B-row DFT phase origin (B-1)/2 of Ambiguity.cpp when
  // uncenteredDopplerDft == true, or phase-neutral centered DFT when false)
  // combined with linear delay-bin interpolation.
  static std::optional<std::complex<double>> sampleCaf(
    const WideMap& input, double dopplerHz, double delayBin,
    bool uncenteredDopplerDft = true)
  {
    const CafView map{&input, nullptr};
    DopplerKernel kernel;
    if (!buildDopplerKernel(map, dopplerHz, uncenteredDopplerDft, kernel))
      return std::nullopt;
    return sampleCafWithKernel(map, kernel, delayBin);
  }

  // Zero-allocation local Dirichlet Doppler interpolation kernel (+/-halfWidth bins,
  // halfWidth <= 16 -> <= 33 rows) using the exact same finite-B Dirichlet formula as
  // buildDopplerKernel. Intended ONLY for fast candidate-grid search in evalLaneCut
  // during freezeMultiLaneContinuationPrior; final scoring paths keep full-row Dirichlet.
  struct LocalDopplerKernel
  {
    static constexpr uint32_t kMaxHalfWidth = 16u;
    static constexpr uint32_t kMaxBins = 2u * kMaxHalfWidth + 1u;

    std::array<std::complex<double>, kMaxBins> weights{};
    uint32_t startRow = 0;
    uint32_t count = 0;
    bool exactRow = false;
    uint32_t rowIndex = 0;
    double normSq = 1.0;
  };

  static bool buildLocalDopplerKernel(
    const WideMap& map, double dopplerHz,
    bool uncenteredDopplerDft, uint32_t halfWidth, LocalDopplerKernel& out)
  {
    return buildLocalDopplerKernel(CafView{&map, nullptr}, dopplerHz, uncenteredDopplerDft, halfWidth, out);
  }

private:
  static bool buildLocalDopplerKernel(
    const CafView& map, double dopplerHz,
    bool uncenteredDopplerDft, uint32_t halfWidth, LocalDopplerKernel& out)
  {
    const uint32_t rows = uint32_t(map.rows());
    if (!rows || map.doppler().size() != rows) return false;
    if (rows == 1) {
      out.exactRow = true;
      out.rowIndex = 0;
      out.startRow = 0;
      out.count = 0;
      out.normSq = 1.0;
      return true;
    }

    const double d0 = map.doppler().front();
    const double dLast = map.doppler().back();
    const double dStep = (dLast - d0) / double(rows - 1);
    if (std::abs(dStep) <= 1e-12 || !std::isfinite(dStep)) return false;
    const double rowF = (dopplerHz - d0) / dStep;
    if (!std::isfinite(rowF) || rowF < 0.0 || rowF > double(rows - 1)) return false;

    const double rounded = std::round(rowF);
    if (std::abs(rowF - rounded) <= 1e-12) {
      out.exactRow = true;
      out.rowIndex = uint32_t(std::clamp<long long>(
        std::llround(rounded), 0LL, static_cast<long long>(rows - 1)));
      out.startRow = out.rowIndex;
      out.count = 0;
      out.normSq = 1.0;
      return true;
    }

    const uint32_t hw = std::min(halfWidth, LocalDopplerKernel::kMaxHalfWidth);
    const uint32_t center = uint32_t(std::clamp<long long>(
      std::llround(rowF), 0LL, static_cast<long long>(rows - 1)));
    const uint32_t startRow = (center > hw) ? (center - hw) : 0u;
    const uint32_t endRow = std::min(rows - 1u, center + hw);
    const uint32_t count = endRow - startRow + 1u;

    out.exactRow = false;
    out.rowIndex = 0;
    out.startRow = startRow;
    out.count = count;

    const double B = double(rows);
    const double sign = (dStep >= 0.0) ? 1.0 : -1.0;
    const double dTheta = kPi / B;
    const std::complex<double> step = std::polar(1.0, dTheta);
    const auto preUncentered = uncenteredDopplerDft
      ? (std::polar(1.0, -sign * 2.0 * kPi * rowF) - 1.0) /
      std::complex<double>{0.0, sign * 2.0 * B}
      : std::complex<double>{};
    const double preCentered = uncenteredDopplerDft ? 0.0 : -std::sin(kPi * rowF) / B;

    std::complex<double> phasor = std::polar(1.0, kPi * (double(startRow) - rowF) / B);
    double normSq = 0.0;
    for (uint32_t k = 0; k < count; ++k) {
      const uint32_t r = startRow + k;
      const double sinTheta = phasor.imag();
      std::complex<double> w;
      if (std::abs(sinTheta) < 1e-14) {
        w = {1.0, 0.0};
      } else if (uncenteredDopplerDft) {
        w = preUncentered *
          std::complex<double>{phasor.real(), -sign * sinTheta} / sinTheta;
      } else {
        w = {((r & 1u) ? -preCentered : preCentered) / sinTheta, 0.0};
      }
      out.weights[k] = w;
      normSq += std::norm(w);
      phasor *= step;
    }
    out.normSq = normSq;
    return true;
  }

public:
  static std::optional<std::complex<double>> sampleCafWithLocalKernel(
    const WideMap& input, const LocalDopplerKernel& kernel, double delayBin)
  {
    const CafView map{&input, nullptr};
    const uint32_t rows = uint32_t(map.rows());
    const uint32_t cols = uint32_t(map.cols());
    if (!rows || !cols || map.delay().empty()) return std::nullopt;

    const double delayStart = double(map.delay()[0]);
    const double delayStep = delayStepBins(map);
    if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return std::nullopt;
    const double colF = (delayBin - delayStart) / delayStep;
    return sampleLocalColumn(map, kernel, colF, std::round(colF));
  }

private:
  static std::optional<std::complex<double>> sampleLocalColumn(
    const CafView& map, const LocalDopplerKernel& kernel,
    double colF, double roundedCol)
  {
    const uint32_t rows = map.rows(), cols = map.cols();
    if (!rows || !cols || !std::isfinite(colF) || colF < 0.0 || colF > double(cols - 1))
      return std::nullopt;
    const bool exactCol = (std::abs(colF - roundedCol) <= 1e-12);
    uint32_t c0 = 0;
    uint32_t c1 = 0;
    double wc = 0.0;
    double w0 = 1.0;
    if (exactCol) {
      c0 = uint32_t(std::clamp<long long>(
        std::llround(roundedCol), 0LL, static_cast<long long>(cols - 1)));
      c1 = c0;
    } else {
      c0 = uint32_t(std::floor(colF));
      c1 = std::min(cols - 1, c0 + 1);
      wc = colF - double(c0);
      w0 = 1.0 - wc;
    }

    std::complex<double> val{0.0, 0.0};
    if (kernel.exactRow) {
      if (kernel.rowIndex >= rows) return std::nullopt;
      const auto& row = map.row(kernel.rowIndex);
      val = exactCol ? row[c0] : (row[c0] * w0 + row[c1] * wc);
    } else {
      if (kernel.count == 0u || kernel.count > LocalDopplerKernel::kMaxBins ||
          kernel.startRow + kernel.count > rows)
        return std::nullopt;
      if (exactCol) {
        for (uint32_t k = 0; k < kernel.count; ++k) {
          val += kernel.weights[k] * map.row(kernel.startRow + k)[c0];
        }
      } else {
        for (uint32_t k = 0; k < kernel.count; ++k) {
          const auto& row = map.row(kernel.startRow + k);
          val += kernel.weights[k] * (row[c0] * w0 + row[c1] * wc);
        }
      }
    }
    if (!std::isfinite(val.real()) || !std::isfinite(val.imag())) return std::nullopt;
    return val;
  }

public:
  static uint32_t scaledGuardCells(uint32_t baseGuardCells, double minimumGuardRangeKm,
    uint32_t laneSampleRateHz, double delayStep = 1.0) noexcept
  {
    uint32_t g = baseGuardCells;
    if (minimumGuardRangeKm > 0.0 && std::isfinite(minimumGuardRangeKm) &&
        laneSampleRateHz > 0 && delayStep > 0.0 && std::isfinite(delayStep)) {
      const double phys = minimumGuardRangeKm * double(laneSampleRateHz) /
                          (kSpeedOfLightKmS * delayStep);
      if (std::isfinite(phys) && phys > 0.0) {
        const uint32_t physCols = uint32_t(std::min(1024.0, std::ceil(phys - 1e-12)));
        g = std::max(g, physCols);
      }
    }
    return g;
  }

  // Evaluate a single lane's 1..8-CPI phase-coherent sum and matched range-training
  // noise estimate along a physical kinematic trajectory at the newest CPI.
  // Preserves exact uncentered-DFT phase-origin alignment (matching CoherentPathEvidence.h)
  // and optional per-age EvidenceSourceDomain enforcement so accelerating/receding
  // trajectories cannot walk into zero-Doppler clutter or delay=0 direct-path leakage.
  LaneCoherentSample evaluateLaneTrajectory(std::size_t laneIndex,
    const KinematicHypothesis& hyp, uint32_t depth,
    bool enforceSourceDomain = false,
    const std::string& expectedConditioningIdentity = {}) const
  {
    return evaluateLaneTrajectoryImpl(
      laneIndex, hyp, depth, enforceSourceDomain, expectedConditioningIdentity, nullptr);
  }

  // Evaluate a single lane's hybrid coherent-segment trajectory:
  // coherent within each disjoint segment of length `segmentDepth` CPIs, then
  // noncoherently combined across `effectiveSegments` non-empty disjoint segments
  // (totalDepth = segments * segmentDepth <= 8).
  // Under H0 for independent proper complex Gaussian projected samples with common
  // within-window segment variance, pooled snrLinear ~ F(2*S_eff, 2*M*S_eff).
  // When config_.perSegmentStudentized is true, each segment is studentized by its own
  // training mean T_s and snrLinear = sum_s |z_{s,0}|^2 / T_s follows the exact S_eff-term
  // Lomax sum regardless of arbitrary within-window segment variance jumps.
  // Examples: (1,2)/(1,4)/(1,8) pure coherent; (2,4) hybrid 2x4; (4,2) hybrid 4x2; (8,1) pure noncoherent.
  LaneCoherentSample evaluateLaneSegmentedTrajectory(std::size_t laneIndex,
    const KinematicHypothesis& hyp, uint32_t segments, uint32_t segmentDepth,
    bool enforceSourceDomain = false,
    const std::string& expectedConditioningIdentity = {}) const
  {
    if (segments == 1u)
      return evaluateLaneTrajectory(laneIndex, hyp, segmentDepth, enforceSourceDomain, expectedConditioningIdentity);

    LaneCoherentSample out;
    if (laneIndex >= lanes_.size()) return out;
    out.laneId = lanes_[laneIndex].laneId;
    out.frequencyHz = lanes_[laneIndex].frequencyHz;
    const SegmentSpec spec{segments, segmentDepth};
    const uint32_t totalDepth = spec.totalDepth();
    if (!spec.valid() || history_[laneIndex].size() < totalDepth) return out;

    const auto& lane = lanes_[laneIndex];
    const auto& hist = history_[laneIndex];

    std::array<double, kMaximumDepth> baseDelayBins{};
    std::array<double, kMaximumDepth> ageDelaySteps{};
    std::array<double, kMaximumDepth> ageNoiseVar{};
    std::array<std::complex<double>, kMaximumDepth> ageRotations{};
    std::array<DopplerKernel, kMaximumDepth> ageKernels{};
    std::array<bool, kMaximumDepth> frameActive{};
    double phaseCycles = 0.0;
    bool anyFractionalCol = false;
    uint32_t totalActiveCount = 0u;
    double refDelayStep = 0.0;
    const double dopplerHz0 = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * hyp.rangeRateKmS;

    for (uint32_t age = 0; age < totalDepth; ++age) {
      const auto& frame = hist[age];
      const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                           double(frame.captureSampleRateHz);
      const double rhoKm = hyp.excessKm + lane.calibratedDelayBiasKm +
                           hyp.rangeRateKmS * dtSec +
                           0.5 * hyp.rangeAccelKmS2 * dtSec * dtSec;
      const double rateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * dtSec;
      baseDelayBins[age] = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
      const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;

      if (age > 0) {
        const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                 double(hist[age - 1].captureSampleRateHz);
        const double prevRateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * prevDtSec;
        const double prevDopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * prevRateKmS;
        const double hopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                              double(frame.captureSampleRateHz);
        phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * hopSec;
      }

      if (!isFrameActive(frame, expectedConditioningIdentity)) {
        frameActive[age] = false;
        continue;
      }
      frameActive[age] = true;
      ++totalActiveCount;

      if (enforceSourceDomain) {
        if (baseDelayBins[age] < double(config_.minimumDelayBin) ||
            std::abs(dopplerHz) < config_.minimumAbsDopplerHz)
          return out;
      }

      if (!buildDopplerKernel(frame.view, dopplerHz, config_.uncenteredDopplerDft, ageKernels[age]))
        return out;
      const double delayStart = double(frame.view.delay()[0]);
      const double delayStep = delayStepBins(frame.view);
      if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return out;
      ageDelaySteps[age] = delayStep;
      if (!(refDelayStep > 0.0)) refDelayStep = delayStep;
      const double colF = (baseDelayBins[age] - delayStart) / delayStep;
      const bool exactCol = (std::abs(colF - std::round(colF)) <= 1e-9);
      if (!exactCol) anyFractionalCol = true;
      // White-noise power gain of linear delay interpolation * Doppler interpolation kernel:
      // linear delay interpolation scales variance by (1 - f)^2 + f^2 (2x swing from f=0 to f=0.5),
      // and Doppler kernel scales variance by sum_r |w_r|^2. Normalizing each segment by its
      // exact white-noise variance restores equal-scale Exp(1) segments for F(2*S_eff, 2*M*S_eff)!
      const double fDelay = exactCol ? 0.0 : (colF - std::floor(colF));
      const double delayVar = (1.0 - fDelay) * (1.0 - fDelay) + fDelay * fDelay;
      double dopKernelNormSq = 1.0;
      if (!ageKernels[age].exactRow) {
        dopKernelNormSq = 0.0;
        for (const auto& w : ageKernels[age].weights) dopKernelNormSq += std::norm(w);
      }
      ageNoiseVar[age] = std::max(1e-12, dopKernelNormSq * delayVar);
      double originCycles = 0.0;
      if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
        const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                 (2.0 * double(lane.sampleRateHz));
        originCycles = (dopplerHz - dopplerHz0) * originSec;
      }
      ageRotations[age] = frame.pilotCorrection * std::polar(1.0,
        double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
    }

    const uint32_t minTotalActive = std::max<uint32_t>(1u, (totalDepth + 1u) / 2u);
    if (totalActiveCount < minTotalActive || !(refDelayStep > 0.0)) return out;

    std::array<uint32_t, kMaximumDepth> segActiveCount{};
    std::array<double, kMaximumDepth> segInvSqrt{};
    std::array<double, kMaximumDepth> segNoiseVar{};
    uint32_t effectiveSegments = 0u;
    for (uint32_t s = 0; s < segments; ++s) {
      uint32_t cnt = 0u;
      double nv = 0.0;
      for (uint32_t l = 0; l < segmentDepth; ++l) {
        const uint32_t age = s * segmentDepth + l;
        if (!frameActive[age]) continue;
        nv += ageNoiseVar[age];
        ++cnt;
      }
      segActiveCount[s] = cnt;
      if (cnt > 0u) {
        segInvSqrt[s] = 1.0 / std::sqrt(double(cnt));
        segNoiseVar[s] = std::max(1e-12, nv / double(cnt));
        ++effectiveSegments;
      }
    }
    const uint32_t minEffSegs = std::max<uint32_t>(1u, (segments + 1u) / 2u);
    if (effectiveSegments < minEffSegs) return out;
    const double invEffSegs = 1.0 / double(effectiveSegments);
    const int g = int(scaledGuardCells(
      config_.guardCells, config_.minimumGuardRangeKm, lane.sampleRateHz, refDelayStep));
    const int tr = int(config_.trainingCells);
    const int effectiveGuard = anyFractionalCol ? std::max(g, 1) : g;
    const int stride = anyFractionalCol ? 2 : 1;
    const std::size_t totalCols = 1u + std::size_t(2 * tr);

    constexpr std::size_t kMaxBatchCols = 130u; // 1 CUT + 2 * 64 max trainingCells
    std::array<int, kMaxBatchCols> colOffsets{};
    colOffsets[0] = 0;
    {
      std::size_t ci = 1u;
      for (int side = -1; side <= 1; side += 2) {
        for (int j = 0; j < tr; ++j) {
          colOffsets[ci++] = side * (effectiveGuard + 1 + stride * j);
        }
      }
    }

    std::array<uint8_t, kMaxBatchCols> colOk{};
    for (std::size_t k = 0; k < totalCols; ++k) colOk[k] = 1u;
    std::array<std::array<double, kMaximumDepth>, kMaxBatchCols> colPerSegPow{};
    std::array<double, kMaxBatchCols> colSegPowerSum{};
    std::array<double, kMaxBatchCols> colInPow{};
    double cutCohSum = 0.0;

    std::array<double, kMaxBatchCols> delayBins{};
    std::array<std::complex<double>, kMaxBatchCols> sampledVals{};
    std::array<uint8_t, kMaxBatchCols> sampledValid{};
    std::array<std::complex<double>, kMaxBatchCols> segAcc{};
    std::array<double, kMaxBatchCols> segInPow{};

    for (uint32_t s = 0; s < segments; ++s) {
      if (segActiveCount[s] == 0u) continue;
      for (std::size_t k = 0; k < totalCols; ++k) {
        segAcc[k] = {0.0, 0.0};
        segInPow[k] = 0.0;
      }
      for (uint32_t l = 0; l < segmentDepth; ++l) {
        const uint32_t age = s * segmentDepth + l;
        if (!frameActive[age]) continue;
        const double baseBin = baseDelayBins[age];
        const double stepBin = ageDelaySteps[age];
        for (std::size_t k = 0; k < totalCols; ++k) {
          delayBins[k] = baseBin + double(colOffsets[k]) * stepBin;
        }
        sampleCafBatchWithKernel(
          hist[age].view, ageKernels[age], delayBins.data(), totalCols,
          sampledVals.data(), sampledValid.data());
        if (!sampledValid[0]) return out;
        const auto rot = ageRotations[age];
        for (std::size_t k = 0; k < totalCols; ++k) {
          if (!colOk[k]) continue;
          if (!sampledValid[k]) {
            colOk[k] = 0u;
            continue;
          }
          const auto rotated = sampledVals[k] * rot;
          segAcc[k] += rotated;
          segInPow[k] += std::norm(rotated);
        }
      }
      for (std::size_t k = 0; k < totalCols; ++k) {
        if (!colOk[k]) continue;
        const double segP = std::norm(segAcc[k] * segInvSqrt[s]);
        if (!std::isfinite(segP) || !std::isfinite(segInPow[k])) {
          colOk[k] = 0u;
          continue;
        }
        const double normSegP = segP / segNoiseVar[s];
        colPerSegPow[k][s] = normSegP;
        colSegPowerSum[k] += normSegP;
        colInPow[k] += segInPow[k];
        if (k == 0u) {
          cutCohSum += (segInPow[0] > 0.0) ? std::clamp(segP / segInPow[0], 0.0, 1.0) : 0.0;
        }
      }
      if (!colOk[0]) return out;
    }

    const auto& cutPerSegPow = colPerSegPow[0];
    const double cutSegPow = colSegPowerSum[0] * invEffSegs;
    const double cutInPow = colInPow[0];
    const double cutSegCoh = cutCohSum * invEffSegs;
    if (!std::isfinite(cutSegPow) || !std::isfinite(cutInPow)) return out;

    double trainSum = 0.0;
    std::array<double, kMaximumDepth> trainPerSegSum{};
    uint32_t trainCount = 0;
    for (std::size_t k = 1u; k < totalCols; ++k) {
      if (!colOk[k]) continue;
      const double nbSegPow = colSegPowerSum[k] * invEffSegs;
      if (!std::isfinite(nbSegPow) || !std::isfinite(colInPow[k]) || !(nbSegPow >= 0.0))
        continue;
      trainSum += nbSegPow;
      for (uint32_t s = 0; s < segments; ++s) {
        if (segActiveCount[s] > 0u) trainPerSegSum[s] += colPerSegPow[k][s];
      }
      ++trainCount;
    }
    if (trainCount < 2 || !(trainSum > 0.0)) return out;

    out.power = cutSegPow;
    out.noiseEstimate = trainSum / double(trainCount);
    if (config_.perSegmentStudentized) {
      double perSegRatioSum = 0.0;
      for (uint32_t s = 0; s < segments; ++s) {
        if (segActiveCount[s] == 0u) continue;
        if (!(trainPerSegSum[s] > 0.0) || !std::isfinite(trainPerSegSum[s])) return out;
        perSegRatioSum += cutPerSegPow[s] / (trainPerSegSum[s] / double(trainCount));
      }
      out.snrLinear = perSegRatioSum;
      out.perSegmentStudentized = true;
    } else {
      out.snrLinear = out.power / out.noiseEstimate;
      out.perSegmentStudentized = false;
    }
    out.noncoherentPower = cutInPow / double(totalActiveCount);
    out.noncoherentSnrLinear = out.snrLinear;
    out.temporalCoherence = cutSegCoh;
    out.trainingCount = trainCount;
    out.activeFrames = totalActiveCount;
    out.effectiveSegments = effectiveSegments;
    uint32_t ageMask = 0u;
    for (uint32_t s = 0; s < segments; ++s) {
      if (segActiveCount[s] == 0u) continue;
      for (uint32_t l = 0; l < segmentDepth; ++l) {
        const uint32_t age = s * segmentDepth + l;
        if (frameActive[age]) ageMask |= (1u << age);
      }
    }
    out.contributingAgeMask = ageMask;
    out.valid = std::isfinite(out.snrLinear);
    return out;
  }

  // Additive Single-OR-Multi pre-track GLRT with exact budget split so a quiet/faded
  // secondary lane can NEVER suppress a strong primary-lane detection.
  AdditiveGlrtEvaluation evaluateAdditiveGlrt(const KinematicHypothesis& hyp, uint32_t depth,
    uint64_t declaredTrials = 1, bool enforceSourceDomain = false) const
  {
    AdditiveGlrtEvaluation res;
    res.depth = depth;
    if (history_.empty() || history_.front().size() < depth) return res;

    std::vector<uint32_t> laneTrain;
    laneTrain.reserve(lanes_.size());
    double sumSnr = 0.0;
    double sumCoh = 0.0;
    uint32_t validCount = 0;
    res.lanes.reserve(lanes_.size());
    for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
      auto s = evaluateLaneTrajectory(idx, hyp, depth, enforceSourceDomain);
      if (s.valid && s.trainingCount >= 2) {
        sumSnr += s.snrLinear;
        sumCoh += s.temporalCoherence;
        laneTrain.push_back(s.trainingCount);
        ++validCount;
      }
      res.lanes.push_back(std::move(s));
    }
    if (!validCount || !res.lanes.front().valid || res.lanes.front().trainingCount < 2) return res;

    const double fracSingle = (validCount > 1)
      ? std::clamp(config_.ordinarySingleLaneFraction, 0.1, 0.95)
      : 1.0;
    const double fracMulti = 1.0 - fracSingle;
    const uint64_t trials = std::max<uint64_t>(1u, declaredTrials);
    // Dependence-safe Bonferroni union bound across all declared trials (valid under arbitrary dependence).
    const double pfaSingle = safeBonferroniPfa(config_.pfa * fracSingle, trials);
    if (!(pfaSingle > 0.0)) return res;
    const double thrSingle = independentCfarSumThreshold(pfaSingle, {res.lanes.front().trainingCount});
    if (!std::isfinite(thrSingle)) return res;

    res.valid = true;
    res.contributingLanes = validCount;
    res.singleLaneSnr = res.lanes.front().snrLinear;
    res.singleLaneThreshold = thrSingle;
    res.singleLaneDetected = res.singleLaneSnr > thrSingle;
    res.meanTemporalCoherence = sumCoh / double(validCount);
    if (validCount > 1 && fracMulti > 0.0) {
      const double pfaMulti = safeBonferroniPfa(config_.pfa * fracMulti, trials);
      if (pfaMulti > 0.0) {
        const double thrMulti = independentCfarSumThreshold(pfaMulti, laneTrain);
        res.multiLaneStatistic = sumSnr;
        res.multiLaneThreshold = thrMulti;
        res.multiLaneDetected = std::isfinite(thrMulti) && (sumSnr > thrMulti);
      } else {
        res.multiLaneStatistic = sumSnr;
        res.multiLaneThreshold = std::numeric_limits<double>::infinity();
        res.multiLaneDetected = false;
      }
    }
    res.detected = res.singleLaneDetected || res.multiLaneDetected;
    return res;
  }

  // Measured-prior multi-illuminator causal continuation (Step A: FREEZE strictly from prior CPIs).
  // Fits/refines physical kinematics strictly on retained prior CPIs (<= newest), measures each
  // co-located lane's prior SNR, selects the active lane subset (dropping faded/quiet lanes so
  // they cannot dilute a strong lane), freezes prior weights, and pins the single future state
  // at dueSequence = newest.sequence + totalDepth (ZERO blind search at evaluation time!).
  MultiLaneContinuationPrior freezeMultiLaneContinuationPrior(
    const std::string& trackId,
    const KinematicHypothesis& seedStateAtFrozen,
    uint32_t priorDepth,
    uint32_t segments,
    uint32_t segmentDepth,
    uint32_t endpointModel,
    double tokenPfa,
    bool refineOnPrior = true) const
  {
    MultiLaneContinuationPrior prior;
    const SegmentSpec spec{segments, segmentDepth};
    if (!spec.valid() || history_.empty() || history_.front().empty() ||
        !(tokenPfa > 0.0) || !(tokenPfa < 1.0) || !std::isfinite(tokenPfa))
      return prior;

    const auto& newest = history_.front().front();
    const uint32_t avail = availableCpis();
    const uint32_t maxPrior = std::min<uint32_t>(kMaximumDepth, std::min<uint32_t>(priorDepth, avail));
    const uint32_t usedPriorDepth = (maxPrior >= 8u) ? 8u
      : (maxPrior >= 6u) ? 6u
      : (maxPrior >= 4u) ? 4u
      : (maxPrior >= 2u) ? 2u : 1u;
    const double hopSec = (lockedHopSamples_ > 0 && newest.captureSampleRateHz > 0)
      ? double(lockedHopSamples_) / double(newest.captureSampleRateHz)
      : ((avail >= 2 && newest.captureSampleRateHz > 0)
          ? double(history_.front()[0].firstSample - history_.front()[1].firstSample) /
            double(newest.captureSampleRateHz)
          : (newest.captureSampleRateHz > 0
              ? double(newest.endSample - newest.firstSample) / double(newest.captureSampleRateHz)
              : 0.5));
    if (!(hopSec > 0.0) || !std::isfinite(hopSec)) return prior;

    KinematicHypothesis fitted = seedStateAtFrozen;
    if (endpointModel == 0u) fitted.rangeAccelKmS2 = 0.0;
    bool priorAccelSearched = false;

    // Strictly prior-only 2-stage coarse-to-fine kinematic refinement (zero peeking at future CPIs!):
    // Parameterizes (dRhoMid, dFMid, dFDot) at the prior window midpoint (which decouples frequency
    // and rate for complete symmetric samples; censored/irregular masks restore cross terms, which
    // are accounted for separately by the exact 3x3 Fisher Information Matrix below).
    // Note: the grid-max clipped excess SNR score and the short-prior 4..6 point improvement margin
    // are heuristic selection criteria, not post-selection calibrated uncertainties.
    if (refineOnPrior && usedPriorDepth >= 2 && !lanes_.empty()) {
      const double refFreq = double(lanes_.front().frequencyHz);
      const double kmSPerHz = kSpeedOfLightKmS / refFreq;
      const double refBinKm = kSpeedOfLightKmS / double(lanes_.front().sampleRateHz);
      const double binHz = 1.0 / hopSec;
      const double halfSpan = (usedPriorDepth >= 2u && newest.captureSampleRateHz > 0u &&
                               history_.front().size() >= usedPriorDepth)
        ? (0.5 * double(history_.front()[0].firstSample - history_.front()[usedPriorDepth - 1u].firstSample) /
           double(newest.captureSampleRateHz))
        : (0.5 * double(usedPriorDepth - 1u) * hopSec);

      const double seedFEnd = -fitted.rangeRateKmS / kmSPerHz;
      const double seedFDot = (endpointModel == 1u) ? (-fitted.rangeAccelKmS2 / kmSPerHz) : 0.0;
      const double seedFMid = seedFEnd - seedFDot * halfSpan;
      const double seedAccelKmS2 = (endpointModel == 1u) ? fitted.rangeAccelKmS2 : 0.0;
      const double seedRhoMid = fitted.excessKm - fitted.rangeRateKmS * halfSpan +
                                0.5 * seedAccelKmS2 * halfSpan * halfSpan;

      auto makeMidHyp = [&](double dRhoKm, double dFMid, double dFDot) -> KinematicHypothesis {
        const double fDot = seedFDot + dFDot;
        const double fMid = seedFMid + dFMid;
        const double fEnd = fMid + fDot * halfSpan;
        const double rrMid = -fMid * kmSPerHz;
        const double acc = -fDot * kmSPerHz;
        const double rrEnd = -fEnd * kmSPerHz;
        const double rhoEnd = (seedRhoMid + dRhoKm) + rrMid * halfSpan + 0.5 * acc * halfSpan * halfSpan;
        return KinematicHypothesis{rhoEnd, rrEnd, acc};
      };

      // Pre-compute per-lane unit-variance noise floor ONCE at the seed so candidate
      // scoring is fast (CUT-only, no repeated training-cell sweeps) and immune to
      // training-cell noise jitter. Hoist frame-invariant metadata once per lane/age
      // and use the zero-allocation local +/-16-bin Dirichlet kernel ONLY inside
      // evalLaneCut (final scoring keeps full-row Dirichlet).
      struct PriorAgeCache
      {
        const CafView* caf = nullptr;
        std::complex<double> pilotCorrection{1.0, 0.0};
        double dtSec = 0.0;
        double halfDtSq = 0.0;
        double ageHopSec = 0.0;
        double delayStart = 0.0;
        double delayStep = 0.0;
        double originSec = 0.0;
        bool active = false;
      };
      struct PriorLaneCache
      {
        bool ready = false;
        double freqOverC = 0.0;
        double fsOverC = 0.0;
        double delayBiasKm = 0.0;
        std::array<PriorAgeCache, kMaximumDepth> ages{};
      };
      std::array<PriorLaneCache, kMaximumLanes> priorLaneCache{};
      const std::size_t nCachedLanes = std::min<std::size_t>(lanes_.size(), kMaximumLanes);
      for (std::size_t idx = 0; idx < nCachedLanes; ++idx) {
        const auto& lane = lanes_[idx];
        const auto& hist = history_[idx];
        if (hist.size() < usedPriorDepth) continue;
        auto& lc = priorLaneCache[idx];
        lc.ready = true;
        lc.freqOverC = double(lane.frequencyHz) / kSpeedOfLightKmS;
        lc.fsOverC = double(lane.sampleRateHz) / kSpeedOfLightKmS;
        lc.delayBiasKm = lane.calibratedDelayBiasKm;
        const std::string& expectedCond = lastConditioningIdentity_[idx];
        for (uint32_t age = 0; age < usedPriorDepth; ++age) {
          const auto& frame = hist[age];
          auto& ac = lc.ages[age];
          ac.dtSec = -double(hist[0].firstSample - frame.firstSample) /
                     double(frame.captureSampleRateHz);
          ac.halfDtSq = 0.5 * ac.dtSec * ac.dtSec;
          if (age > 0) {
            ac.ageHopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                           double(frame.captureSampleRateHz);
          }
          ac.active = isFrameActive(frame, expectedCond);
          if (ac.active) {
            ac.caf = &frame.view;
            ac.pilotCorrection = frame.pilotCorrection;
            if (!frame.view.delay().empty()) {
              ac.delayStart = double(frame.view.delay()[0]);
              ac.delayStep = delayStepBins(frame.view);
            }
            if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
              ac.originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                             (2.0 * double(lane.sampleRateHz));
            }
          }
        }
      }
      const uint32_t minActive = std::max<uint32_t>(1u, (usedPriorDepth + 1u) / 2u);
      const double phaseDirTwoPi = double(config_.phaseDirection) * 2.0 * kPi;
      LocalDopplerKernel localKernel{};
      auto evalLaneCut = [&](std::size_t laneIdx, const KinematicHypothesis& cand,
                             double& cutPowerOut, double& meanInterpVarOut) -> bool {
        if (laneIdx >= nCachedLanes || !priorLaneCache[laneIdx].ready) return false;
        const auto& lc = priorLaneCache[laneIdx];
        const double dopplerHz0 = -lc.freqOverC * cand.rangeRateKmS;
        double phaseCycles = 0.0;
        double prevDopplerHz = 0.0;
        std::complex<double> acc{0.0, 0.0};
        double interpVarSum = 0.0;
        // Constant-rate hypotheses often revisit the identical interpolation
        // kernel across ages. Reuse only within this one lane and candidate.
        const CafView* kernelMap = nullptr;
        double kernelHz = 0.0;
        uint32_t activeCount = 0u;
        for (uint32_t age = 0; age < usedPriorDepth; ++age) {
          const auto& ac = lc.ages[age];
          const double rateKmS = cand.rangeRateKmS + cand.rangeAccelKmS2 * ac.dtSec;
          const double dopplerHz = -lc.freqOverC * rateKmS;

          if (age > 0) {
            phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * ac.ageHopSec;
          }
          prevDopplerHz = dopplerHz;
          if (!ac.active) continue;
          if (!ac.caf || !(ac.delayStep > 0.0) || !std::isfinite(ac.delayStep)) return false;

          const double rhoKm = cand.excessKm + lc.delayBiasKm +
                               cand.rangeRateKmS * ac.dtSec +
                               cand.rangeAccelKmS2 * ac.halfDtSq;
          const double baseDelayBin = rhoKm * lc.fsOverC;
          if (!kernelMap || kernelHz != dopplerHz || ac.caf->rows() != kernelMap->rows() ||
              ac.caf->doppler().size() != kernelMap->doppler().size() ||
              ac.caf->doppler().front() != kernelMap->doppler().front() ||
              ac.caf->doppler().back() != kernelMap->doppler().back()) {
            if (!buildLocalDopplerKernel(*ac.caf, dopplerHz, config_.uncenteredDopplerDft,
                                         LocalDopplerKernel::kMaxHalfWidth, localKernel))
              return false;
            kernelMap = ac.caf;
            kernelHz = dopplerHz;
          }
          const double colF = (baseDelayBin - ac.delayStart) / ac.delayStep;
          const double roundedCol = std::round(colF);
          const bool exactCol = (std::abs(colF - roundedCol) <= 1e-9);
          const double fDelay = exactCol ? 0.0 : (colF - std::floor(colF));
          const double delayVar = (1.0 - fDelay) * (1.0 - fDelay) + fDelay * fDelay;
          interpVarSum += std::max(1e-12, localKernel.normSq * delayVar);

          const auto sampled = sampleLocalColumn(*ac.caf, localKernel, colF, roundedCol);
          if (!sampled) return false;
          const double originCycles = (ac.originSec > 0.0)
            ? ((dopplerHz - dopplerHz0) * ac.originSec)
            : 0.0;
          const auto rot = ac.pilotCorrection * std::polar(1.0,
            phaseDirTwoPi * (phaseCycles + originCycles));
          acc += (*sampled) * rot;
          ++activeCount;
        }
        if (activeCount < minActive) return false;
        cutPowerOut = std::norm(acc) / double(activeCount);
        meanInterpVarOut = std::max(1e-12, interpVarSum / double(activeCount));
        return std::isfinite(cutPowerOut) && std::isfinite(meanInterpVarOut);
      };

      std::vector<double> laneUnitNoise(lanes_.size(), 0.0);
      bool anyNoiseMeasured = false;
      for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
        const auto sSeed = evaluateLaneTrajectory(idx, fitted, usedPriorDepth, false, lastConditioningIdentity_[idx]);
        double seedCut = 0.0, seedInterpVar = 1.0;
        if (sSeed.valid && sSeed.noiseEstimate > 0.0 &&
            evalLaneCut(idx, fitted, seedCut, seedInterpVar)) {
          laneUnitNoise[idx] = sSeed.noiseEstimate / seedInterpVar;
          anyNoiseMeasured = true;
        } else {
          const auto s1 = evaluateLaneTrajectory(idx, fitted, 1u, false, lastConditioningIdentity_[idx]);
          if (s1.valid && s1.noiseEstimate > 0.0) {
            laneUnitNoise[idx] = s1.noiseEstimate;
            anyNoiseMeasured = true;
          }
        }
      }

      if (anyNoiseMeasured) {
        // Exact-coordinate deduplication memo (keyed by exact raw IEEE-754 bits of
        // (dFMid, dFDot) at dRhoKm == 0; zero quantization, zero hypothesis reduction,
        // bitwise identical while eliminating exact repeated evaluations across stages).
        // Uses a 256-byte bitset for occupancy so per-call initialization is O(1).
        struct PriorScoreSlot
        {
          uint64_t kF;
          uint64_t kA;
          double score;
        };
        constexpr std::size_t kScoreCacheSize = 2048u;
        constexpr std::size_t kScoreCacheMask = kScoreCacheSize - 1u;
        std::array<uint64_t, kScoreCacheSize / 64u> scoreCacheUsedBits{};
        std::array<PriorScoreSlot, kScoreCacheSize> scoreCache;
        std::size_t scoreCacheUsed = 0u;

        auto evalPriorScore = [&](double dRhoKm, double dFMid, double dFDot) -> double {
          const bool useCache = (dRhoKm == 0.0);
          uint64_t kF = 0u, kA = 0u;
          std::size_t slot = 0u;
          if (useCache) {
            std::memcpy(&kF, &dFMid, sizeof(uint64_t));
            std::memcpy(&kA, &dFDot, sizeof(uint64_t));
            // Dyadic step sizes share low mantissa bits. Mix exponent and
            // significand before extracting high bits. Equality stays exact.
            static_assert(kScoreCacheSize == (1u << 11));
            slot = std::size_t((((kF ^ (kF >> 32)) * 0x9e3779b97f4a7c15ULL) ^
                                ((kA ^ (kA >> 32)) * 0xbf58476d1ce4e5b9ULL)) >> 53);
            while ((scoreCacheUsedBits[slot >> 6u] & (1ULL << (slot & 63u))) != 0u) {
              if (scoreCache[slot].kF == kF && scoreCache[slot].kA == kA) {
                return scoreCache[slot].score;
              }
              slot = (slot + 1u) & kScoreCacheMask;
            }
          }

          const auto cand = makeMidHyp(dRhoKm, dFMid, dFDot);
          double score = 0.0;
          bool anyValid = false;
          for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
            if (!(laneUnitNoise[idx] > 0.0)) continue;
            double cutPow = 0.0, meanVar = 1.0;
            if (evalLaneCut(idx, cand, cutPow, meanVar)) {
              const double snrLin = cutPow / (laneUnitNoise[idx] * meanVar);
              if (std::isfinite(snrLin) && snrLin > 0.0) {
                score += std::max(0.0, snrLin - 1.0);
                anyValid = true;
              }
            }
          }
          const double resScore = anyValid ? score : -1.0;
          if (useCache && scoreCacheUsed < (kScoreCacheSize * 3u) / 4u) {
            scoreCache[slot] = {kF, kA, resScore};
            scoreCacheUsedBits[slot >> 6u] |= (1ULL << (slot & 63u));
            ++scoreCacheUsed;
          }
          return resScore;
        };

        if (config_.useCoarsePriorGrid) {
          // Legacy coarse prior grid (for coarse-vs-fine ablation):
          // 0.25 Hz step over +/-1.0 Hz and 0.5 m/s^2 step over +/-2.0 m/s^2,
          // with no fine polish and no sub-bin delay polish.
          double bestF = 0.0;
          double bestFDot = 0.0;
          double bestScore = evalPriorScore(0.0, 0.0, 0.0);
          if (endpointModel == 1u && usedPriorDepth >= 4u) {
            for (int ia = -4; ia <= 4; ++ia) {
              const double dAccelKmS2 = double(ia) * 0.5e-3;
              const double dFDot = -dAccelKmS2 / kmSPerHz;
              for (int ifq = -4; ifq <= 4; ++ifq) {
                const double df = double(ifq) * 0.25;
                const double sc = evalPriorScore(0.0, df, dFDot);
                if (sc > bestScore) {
                  bestScore = sc;
                  bestF = df;
                  bestFDot = dFDot;
                }
              }
            }
          } else {
            for (int ifq = -4; ifq <= 4; ++ifq) {
              const double df = double(ifq) * 0.25;
              const double sc = evalPriorScore(0.0, df, 0.0);
              if (sc > bestScore) {
                bestScore = sc;
                bestF = df;
              }
            }
          }
          if (bestScore >= 0.0) {
            fitted = makeMidHyp(0.0, bestF, bestFDot);
            if (endpointModel == 1u && usedPriorDepth >= 4u) priorAccelSearched = true;
          }
        } else {
        const double maxDfHz = std::clamp(binHz, 0.5, 2.0);
        const double coarseFStep = std::clamp(0.4 / (double(usedPriorDepth) * hopSec), 0.08, 0.25);
        const int nF1 = int(std::ceil(maxDfHz / coarseFStep));

        // Stage 1a + 2a: Constant-accel baseline (dFDot == 0) coarse-to-fine frequency polish
        double bestF0 = 0.0;
        double bestScore0 = evalPriorScore(0.0, 0.0, 0.0);
        for (int ifq = -nF1; ifq <= nF1; ++ifq) {
          if (ifq == 0) continue; // Exact duplicate of (0.0, 0.0, 0.0) already scored above
          const double df = double(ifq) * coarseFStep;
          const double sc = evalPriorScore(0.0, df, 0.0);
          if (sc > bestScore0) {
            bestScore0 = sc;
            bestF0 = df;
          }
        }
        {
          const double centerF = bestF0;
          for (int ifq = -10; ifq <= 10; ++ifq) {
            if (ifq == 0) continue; // Exact duplicate of (0.0, centerF, 0.0)
            const double df = centerF + double(ifq) * 0.025;
            const double sc = evalPriorScore(0.0, df, 0.0);
            if (sc > bestScore0) {
              bestScore0 = sc;
              bestF0 = df;
            }
          }
        }

        double chosenF = bestF0;
        double chosenDA = 0.0;
        double chosenScore = bestScore0;

        // Stage 1b + 2b: Joint (dFMid, dFDot) search when endpointModel == 1 and usedPriorDepth >= 4
        if (endpointModel == 1u && usedPriorDepth >= 4u) {
          // On a 4-CPI uniform grid, quadratic phase aliases at 1 / hopSec^2 (4.0 Hz/s for 0.5 s hop);
          // keep 4-CPI accel search strictly inside 0.375 / hopSec^2 (<= 1.5 Hz/s) to prevent alias wrapping.
          const double maxDfDotHzS = (usedPriorDepth >= 6u)
            ? 2.0
            : std::clamp(0.375 / (hopSec * hopSec), 0.5, 1.5);
          const double coarseAStep = (usedPriorDepth >= 6u) ? 0.25 : 0.10;
          const int nA1 = int(std::ceil(maxDfDotHzS / coarseAStep));
          double bestFA = bestF0;
          double bestDA = 0.0;
          double bestScoreA = bestScore0;

          for (int ia = -nA1; ia <= nA1; ++ia) {
            if (ia == 0) continue; // All (0.0, df, 0.0) coarse points already scored in Stage 1a <= bestScore0
            const double da = double(ia) * coarseAStep;
            for (int ifq = -nF1; ifq <= nF1; ++ifq) {
              const double df = double(ifq) * coarseFStep;
              const double sc = evalPriorScore(0.0, df, da);
              if (sc > bestScoreA) {
                bestScoreA = sc;
                bestFA = df;
                bestDA = da;
              }
            }
          }

          // Stage 2b-i: +/-0.25 Hz & +/-0.25 Hz/s at 0.05 step
          {
            const double cF = bestFA;
            const double cA = bestDA;
            for (int ia = -5; ia <= 5; ++ia) {
              const double da = cA + double(ia) * 0.05;
              if (std::abs(da) > maxDfDotHzS + 0.05) continue;
              for (int ifq = -5; ifq <= 5; ++ifq) {
                const double df = cF + double(ifq) * 0.05;
                const double sc = evalPriorScore(0.0, df, da);
                if (sc > bestScoreA) {
                  bestScoreA = sc;
                  bestFA = df;
                  bestDA = da;
                }
              }
            }
          }
          // Stage 2b-ii: +/-0.075 Hz & +/-0.075 Hz/s at 0.025 step (continuous-resolution polish)
          {
            const double cF = bestFA;
            const double cA = bestDA;
            for (int ia = -3; ia <= 3; ++ia) {
              const double da = cA + double(ia) * 0.025;
              if (std::abs(da) > maxDfDotHzS + 0.05) continue;
              for (int ifq = -3; ifq <= 3; ++ifq) {
                const double df = cF + double(ifq) * 0.025;
                const double sc = evalPriorScore(0.0, df, da);
                if (sc > bestScoreA) {
                  bestScoreA = sc;
                  bestFA = df;
                  bestDA = da;
                }
              }
            }
          }

          bool acceptAccel = false;
          if (usedPriorDepth >= 6u) {
            acceptAccel = (bestScoreA > bestScore0);
            // On >= 6-CPI priors, the full 2D (f, fDot) chirp search always evaluates fDot
            // directly (even when the best fit coincides with the seed rate).
            priorAccelSearched = true;
          } else {
            // Heuristic short 4-CPI baseline guard (not a calibrated post-selection test):
            // only accept a non-zero accel change over seed accel when it clears a heuristic
            // 4..6 excess-SNR margin.
            const double minMargin = std::clamp(0.05 * bestScore0, 4.0, 6.0);
            acceptAccel = (bestScoreA > bestScore0 + minMargin);
            priorAccelSearched = acceptAccel;
          }
          if (acceptAccel) {
            chosenF = bestFA;
            chosenDA = bestDA;
            chosenScore = bestScoreA;
          }
        }

        // 1-pass fine delay polish (+/-0.50 bin in 0.125-bin steps) to eliminate sub-bin delay bias
        double bestRho = 0.0;
        double bestRhoScore = chosenScore;
        for (int ir = -4; ir <= 4; ++ir) {
          if (ir == 0) continue;
          const double dr = double(ir) * 0.125 * refBinKm;
          const double sc = evalPriorScore(dr, chosenF, chosenDA);
          if (sc > bestRhoScore) {
            bestRhoScore = sc;
            bestRho = dr;
          }
        }

        if (bestRhoScore >= 0.0) {
          fitted = makeMidHyp(bestRho, chosenF, chosenDA);
        }
        }
      }
    }

    // Measure each lane's prior SNR, unit-variance noise power, and coherent phasor angle
    // at frozenFirstSample strictly on the prior window, and freeze active subset & weights!
    // Reuse the final fitted DopplerKernels built during evaluateLaneTrajectoryImpl across
    // computeLaneMeanInterpVar and the temporal/cross-lane coherence calculations (bitwise identical).
    std::vector<FittedTrajectoryKernelCache> fittedKernels(lanes_.size());

    auto computeLaneMeanInterpVar = [&](std::size_t laneIdx, const KinematicHypothesis& cand,
                                        uint32_t depth,
                                        const FittedTrajectoryKernelCache* cachedKernels) -> double {
      const auto& lane = lanes_[laneIdx];
      const auto& hist = history_[laneIdx];
      if (hist.size() < depth || depth == 0u) return 1.0;
      const std::string& expectedCond = lastConditioningIdentity_[laneIdx];
      double varSum = 0.0;
      uint32_t activeCount = 0u;
      DopplerKernel fallbackKern;
      for (uint32_t age = 0; age < depth; ++age) {
        const auto& frame = hist[age];
        if (!isFrameActive(frame, expectedCond)) continue;
        const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                             double(frame.captureSampleRateHz);
        const double rhoKm = cand.excessKm + lane.calibratedDelayBiasKm +
                             cand.rangeRateKmS * dtSec +
                             0.5 * cand.rangeAccelKmS2 * dtSec * dtSec;
        const double rateKmS = cand.rangeRateKmS + cand.rangeAccelKmS2 * dtSec;
        const double baseDelayBin = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
        const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;
        const DopplerKernel* kernPtr = nullptr;
        if (cachedKernels && cachedKernels->kernelValid[age]) {
          kernPtr = &cachedKernels->ageKernels[age];
        } else {
          if (!buildDopplerKernel(frame.view, dopplerHz, config_.uncenteredDopplerDft, fallbackKern))
            return 1.0;
          kernPtr = &fallbackKern;
        }
        const double delayStart = double(frame.view.delay()[0]);
        const double delayStep = delayStepBins(frame.view);
        if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return 1.0;
        const double colF = (baseDelayBin - delayStart) / delayStep;
        const bool exactCol = (std::abs(colF - std::round(colF)) <= 1e-9);
        const double fDelay = exactCol ? 0.0 : (colF - std::floor(colF));
        const double delayVar = (1.0 - fDelay) * (1.0 - fDelay) + fDelay * fDelay;
        double dopKernelNormSq = 1.0;
        if (!kernPtr->exactRow) {
          dopKernelNormSq = 0.0;
          for (const auto& w : kernPtr->weights) dopKernelNormSq += std::norm(w);
        }
        varSum += std::max(1e-12, dopKernelNormSq * delayVar);
        ++activeCount;
      }
      if (activeCount == 0u) return 1.0;
      const double mv = varSum / double(activeCount);
      return (std::isfinite(mv) && mv > 1e-12) ? mv : 1.0;
    };

    std::vector<double> snrs(lanes_.size(), 0.0);
    std::vector<double> unitNoises(lanes_.size(), 1.0);
    std::vector<double> phasesRad(lanes_.size(), 0.0);
    std::vector<bool> valids(lanes_.size(), false);
    double maxSnr = 0.0;
    std::size_t bestLane = 0;
    bool anyLaneValid = false;
    for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
      const auto s = evaluateLaneTrajectoryImpl(
        idx, fitted, usedPriorDepth, false, lastConditioningIdentity_[idx], &fittedKernels[idx]);
      if (s.valid && std::isfinite(s.snrLinear) && s.snrLinear > 0.0) {
        snrs[idx] = s.snrLinear;
        const double meanInterpVar = computeLaneMeanInterpVar(
          idx, fitted, usedPriorDepth, &fittedKernels[idx]);
        // Prefer the unweighted noncoherent training noise estimate when available:
        // it shares the exact same sigma_k^2 * meanInterpVar expectation as the M-DOF
        // coherent-sum noise estimate, with exact variance-reduction factor
        //   Var(N_coh) / Var(N_nc) = (sum_i v_i)^2 / (sum_i v_i^2) in [1, activeCount]
        // (equals activeCount only for uniform interpolation variances v_i; e.g., 6 alternating
        // {1.0, 0.5} frames yield 5.4x rather than 6x or 8x; see noncoherentNoiseVarianceReductionFactor).
        const double rawNoiseEst =
          (std::isfinite(s.noncoherentPower) && s.noncoherentPower > 0.0 &&
           std::isfinite(s.noncoherentSnrLinear) && s.noncoherentSnrLinear > 0.0)
          ? (s.noncoherentPower / s.noncoherentSnrLinear)
          : s.noiseEstimate;
        unitNoises[idx] = (std::isfinite(rawNoiseEst) && rawNoiseEst > 0.0)
          ? (rawNoiseEst / meanInterpVar) : 1.0;
        phasesRad[idx] = (std::isfinite(s.coherentSum.real()) && std::isfinite(s.coherentSum.imag()))
          ? std::arg(s.coherentSum) : 0.0;
        valids[idx] = true;
        if (!anyLaneValid || s.snrLinear > maxSnr) {
          maxSnr = s.snrLinear;
          bestLane = idx;
          anyLaneValid = true;
        }
      }
    }
    auto laneOriginSecAtFreeze = [&](std::size_t laneIdx) noexcept -> double {
      if (!config_.uncenteredDopplerDft || laneIdx >= lanes_.size() || laneIdx >= history_.size() ||
          history_[laneIdx].empty() || lanes_[laneIdx].sampleRateHz == 0u)
        return 0.0;
      const uint64_t twiceSamples = history_[laneIdx].front().localDftPhaseOriginTwiceSamples;
      return (twiceSamples > 0u)
        ? (double(twiceSamples) / (2.0 * double(lanes_[laneIdx].sampleRateHz)))
        : 0.0;
    };

    if (!anyLaneValid) {
      // Fallback: anchor on lane 0 with unit weight if prior window had no valid training estimate.
      prior.activeLaneIds.push_back(lanes_.front().laneId);
      prior.priorLaneWeights.push_back(1.0);
      prior.priorLaneSnrs.push_back(0.0);
      prior.priorLaneNoise.push_back(1.0);
      prior.priorLanePhaseRad.push_back(0.0);
      prior.frozenLocalDftOriginSec.push_back(laneOriginSecAtFreeze(0u));
    } else {
      const double maxExcess = std::max(1.0, maxSnr - 1.0);
      for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
        if (!valids[idx]) continue;
        // Always include the strongest prior lane; include secondary lanes ONLY if prior SNR
        // clears minimumPriorLaneSnrLinear so faded/dead lanes add ZERO noise and ZERO DOF!
        // These are causal prior-frozen weights (CFAR-safe under stationary null; not universally
        // optimal MRC if relative lane noise variances shift between prior and evaluation).
        if (idx != bestLane && snrs[idx] < config_.minimumPriorLaneSnrLinear) continue;
        const double rawW = (idx == bestLane)
          ? 1.0
          : std::clamp(std::max(0.0, snrs[idx] - 1.0) / maxExcess,
                       std::clamp(config_.minimumPriorLaneWeight, 1e-3, 1.0), 1.0);
        prior.activeLaneIds.push_back(lanes_[idx].laneId);
        prior.priorLaneWeights.push_back(rawW);
        prior.priorLaneSnrs.push_back(snrs[idx]);
        prior.priorLaneNoise.push_back(unitNoises[idx]);
        prior.priorLanePhaseRad.push_back(phasesRad[idx]);
        prior.frozenLocalDftOriginSec.push_back(laneOriginSecAtFreeze(idx));
      }
    }
    if (prior.activeLaneIds.empty()) return prior;

    // Compute strictly causal prior-window temporal coherence (last min(4, priorDepth) CPIs),
    // lag-1 adjacent-pair coherence, and cross-lane phase consistency on active prior-weighted
    // lanes (ONLY CPIs <= frozenSequence).
    double cohWeightSum = 0.0;
    double tempCohAcc = 0.0;
    double pairCohAcc = 0.0;
    std::vector<std::array<std::complex<double>, kMaximumDepth>> activeCompSamples;
    std::vector<std::array<bool, kMaximumDepth>> activeCompValid;
    std::vector<double> activeCompWeights;
    activeCompSamples.reserve(prior.activeLaneIds.size());
    activeCompValid.reserve(prior.activeLaneIds.size());
    activeCompWeights.reserve(prior.activeLaneIds.size());
    if (usedPriorDepth >= 2u) {
      std::array<std::complex<double>, kMaximumDepth> compSamples{};
      std::array<bool, kMaximumDepth> compValid{};
      const uint32_t cohLen = std::min<uint32_t>(4u, usedPriorDepth);
      for (std::size_t ai = 0; ai < prior.activeLaneIds.size() && ai < prior.priorLaneWeights.size(); ++ai) {
        const auto it = std::find_if(lanes_.begin(), lanes_.end(),
          [&](const LaneDescriptor& d) { return d.laneId == prior.activeLaneIds[ai]; });
        if (it == lanes_.end()) continue;
        const std::size_t laneIdx = std::size_t(it - lanes_.begin());
        const double w = prior.priorLaneWeights[ai];
        if (!(w > 0.0) || !std::isfinite(w)) continue;
        const auto& lane = lanes_[laneIdx];
        const auto& hist = history_[laneIdx];
        if (hist.size() < usedPriorDepth) continue;
        const std::string& expectedCond = lastConditioningIdentity_[laneIdx];

        const double dopplerHz0 = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * fitted.rangeRateKmS;
        double phaseCycles = 0.0;
        bool ok = true;
        uint32_t activeSamples = 0u;
        compValid.fill(false);
        for (uint32_t age = 0; age < usedPriorDepth; ++age) {
          const auto& frame = hist[age];
          const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                               double(frame.captureSampleRateHz);
          const double rhoKm = fitted.excessKm + lane.calibratedDelayBiasKm +
                               fitted.rangeRateKmS * dtSec +
                               0.5 * fitted.rangeAccelKmS2 * dtSec * dtSec;
          const double rateKmS = fitted.rangeRateKmS + fitted.rangeAccelKmS2 * dtSec;
          const double baseDelayBin = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
          const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;

          if (age > 0) {
            const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                     double(hist[age - 1].captureSampleRateHz);
            const double prevRateKmS = fitted.rangeRateKmS + fitted.rangeAccelKmS2 * prevDtSec;
            const double prevDopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * prevRateKmS;
            const double ageHopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                                     double(frame.captureSampleRateHz);
            phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * ageHopSec;
          }
          if (!isFrameActive(frame, expectedCond)) continue;
          const DopplerKernel* kernPtr = nullptr;
          DopplerKernel fallbackKern;
          if (fittedKernels[laneIdx].kernelValid[age]) {
            kernPtr = &fittedKernels[laneIdx].ageKernels[age];
          } else {
            if (!buildDopplerKernel(frame.view, dopplerHz, config_.uncenteredDopplerDft, fallbackKern)) {
              ok = false;
              break;
            }
            kernPtr = &fallbackKern;
          }
          const auto sampled = sampleCafWithKernel(frame.view, *kernPtr, baseDelayBin);
          if (!sampled) {
            ok = false;
            break;
          }
          double originCycles = 0.0;
          if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
            const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                     (2.0 * double(lane.sampleRateHz));
            originCycles = (dopplerHz - dopplerHz0) * originSec;
          }
          const auto rot = frame.pilotCorrection * std::polar(1.0,
            double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
          compSamples[age] = (*sampled) * rot;
          if (!std::isfinite(compSamples[age].real()) || !std::isfinite(compSamples[age].imag())) {
            ok = false;
            break;
          }
          compValid[age] = true;
          ++activeSamples;
        }
        if (!ok || activeSamples < 2u) continue;

        activeCompSamples.push_back(compSamples);
        activeCompValid.push_back(compValid);
        activeCompWeights.push_back(w);

        std::complex<double> cSum{0.0, 0.0};
        double ncPowSum = 0.0;
        uint32_t tempCount = 0u;
        for (uint32_t age = 0; age < cohLen; ++age) {
          if (!compValid[age]) continue;
          cSum += compSamples[age];
          ncPowSum += std::norm(compSamples[age]);
          ++tempCount;
        }
        const double laneTempCoh = (tempCount > 0u && ncPowSum > 0.0)
          ? std::clamp(std::norm(cSum) / (double(tempCount) * ncPowSum), 0.0, 1.0)
          : 0.0;

        double pairSum = 0.0;
        uint32_t pairCount = 0u;
        for (uint32_t age = 0; age + 1u < usedPriorDepth; ++age) {
          if (!compValid[age] || !compValid[age + 1u]) continue;
          const double denom = 2.0 * (std::norm(compSamples[age]) + std::norm(compSamples[age + 1u]));
          if (denom > 0.0) {
            pairSum += std::clamp(std::norm(compSamples[age] + compSamples[age + 1u]) / denom, 0.0, 1.0);
            ++pairCount;
          }
        }
        const double lanePairCoh = (pairCount > 0u) ? (pairSum / double(pairCount)) : 0.0;

        cohWeightSum += w;
        tempCohAcc += w * laneTempCoh;
        pairCohAcc += w * lanePairCoh;
      }

      if (activeCompSamples.size() >= 2u) {
        double xCohNum = 0.0;
        double xCohDen = 0.0;
        for (std::size_t i = 0; i < activeCompSamples.size(); ++i) {
          for (std::size_t j = i + 1; j < activeCompSamples.size(); ++j) {
            std::complex<double> crossSum{0.0, 0.0};
            double magSum = 0.0;
            for (uint32_t age = 0; age < usedPriorDepth; ++age) {
              if (!activeCompValid[i][age] || !activeCompValid[j][age]) continue;
              const std::complex<double> prod =
                activeCompSamples[j][age] * std::conj(activeCompSamples[i][age]);
              crossSum += prod;
              magSum += std::abs(prod);
            }
            if (magSum > 0.0 && std::isfinite(magSum)) {
              const double pairR = std::clamp(std::abs(crossSum) / magSum, 0.0, 1.0);
              const double pw = activeCompWeights[i] * activeCompWeights[j];
              xCohNum += pw * pairR;
              xCohDen += pw;
            }
          }
        }
        if (xCohDen > 0.0) {
          prior.priorCrossLaneCoherence = std::clamp(xCohNum / xCohDen, 0.0, 1.0);
        }
      }
    }
    if (cohWeightSum > 0.0) {
      prior.priorTemporalCoherence = std::clamp(tempCohAcc / cohWeightSum, 0.0, 1.0);
      prior.priorPairCoherence = std::clamp(pairCohAcc / cohWeightSum, 0.0, 1.0);
    }

    prior.frozenConditioningIdentities.clear();
    prior.frozenConditioningIdentities.reserve(prior.activeLaneIds.size());
    for (const auto& activeId : prior.activeLaneIds) {
      const auto it = std::find_if(lanes_.begin(), lanes_.end(),
        [&](const LaneDescriptor& d) { return d.laneId == activeId; });
      if (it != lanes_.end()) {
        const std::size_t lIdx = std::size_t(it - lanes_.begin());
        std::string condId = lastConditioningIdentity_[lIdx];
        if (condId.empty() && !history_[lIdx].empty()) {
          for (const auto& f : history_[lIdx]) {
            if (!f.censored && !f.referenceConditioningIdentity.empty()) {
              condId = f.referenceConditioningIdentity;
              break;
            }
          }
          if (condId.empty()) condId = history_[lIdx].front().referenceConditioningIdentity;
        }
        prior.frozenConditioningIdentities.push_back(normalizeConditioningIdentity(condId));
      } else {
        prior.frozenConditioningIdentities.emplace_back("unknown");
      }
    }

    const uint32_t totalDepth = spec.totalDepth();
    const uint64_t spanSamples = newest.endSample - newest.firstSample;
    const uint64_t hopSamples = (lockedHopSamples_ > 0) ? lockedHopSamples_ : spanSamples;
    const uint64_t fresh = hopSamples ? (spanSamples / hopSamples + uint64_t((spanSamples % hopSamples) != 0)) : 1u;
    const uint64_t dueOffsetCpis = fresh + uint64_t(totalDepth) - 1u;
    const double horizonSec = double(dueOffsetCpis) * hopSec;
    const double accelDue = (endpointModel == 1u) ? fitted.rangeAccelKmS2 : 0.0;

    KinematicHypothesis dueState;
    dueState.excessKm = fitted.excessKm + fitted.rangeRateKmS * horizonSec +
                        0.5 * accelDue * horizonSec * horizonSec;
    dueState.rangeRateKmS = fitted.rangeRateKmS + accelDue * horizonSec;
    dueState.rangeAccelKmS2 = accelDue;

    // Exact phase-only 3x3 (or 2x2 for model 0) weighted Fisher Information Matrix CRLB
    // over the ACTUAL active prior timestamps (accounting for censoring, irregular gaps,
    // and frequency/rate covariance cross terms) + heuristic maneuver/jerk floor 0.15 * horizonSec.
    // Note: maxSnr is a grid-selected SNR estimate, so the resulting bound is a model-based
    // diagnostic rather than a post-selection calibrated interval.
    const double effSnr = std::max(1.0, maxSnr);
    const std::size_t fisherLaneIdx = anyLaneValid ? bestLane : 0u;
    std::vector<double> activeTimesRelNomMid;
    double tNomMidRelFrozen = -0.5 * double(usedPriorDepth > 0u ? (usedPriorDepth - 1u) : 0u) * hopSec;
    if (fisherLaneIdx < history_.size() && history_[fisherLaneIdx].size() >= usedPriorDepth && usedPriorDepth >= 1u) {
      const auto& fHist = history_[fisherLaneIdx];
      const std::string& fCond = lastConditioningIdentity_[fisherLaneIdx];
      if (usedPriorDepth >= 2u && fHist[0].captureSampleRateHz > 0u) {
        tNomMidRelFrozen = -0.5 * double(fHist[0].firstSample - fHist[usedPriorDepth - 1u].firstSample) /
                           double(fHist[0].captureSampleRateHz);
      } else {
        tNomMidRelFrozen = 0.0;
      }
      activeTimesRelNomMid.reserve(usedPriorDepth);
      for (uint32_t age = 0; age < usedPriorDepth; ++age) {
        const auto& f = fHist[age];
        if (!isFrameActive(f, fCond)) continue;
        const double tRelFrozen = (f.captureSampleRateHz > 0u)
          ? (-double(fHist[0].firstSample - f.firstSample) / double(f.captureSampleRateHz))
          : (-double(age) * hopSec);
        activeTimesRelNomMid.push_back(tRelFrozen - tNomMidRelFrozen);
      }
    }
    const double tDueRelNomMid = horizonSec - tNomMidRelFrozen;
    const ChirpFisherBounds fisher = computeChirpFisherBounds(
      activeTimesRelNomMid, tDueRelNomMid, effSnr, endpointModel);
    double crlbVarHz2 = 0.0;
    if (fisher.rankSufficient) {
      crlbVarHz2 = fisher.predictedFreqSigmaHz * fisher.predictedFreqSigmaHz;
    } else {
      const double binHz = 1.0 / hopSec;
      crlbVarHz2 = (binHz * binHz) / 12.0;
    }
    const double jerkFloorHz = 0.15 * horizonSec;
    const double predSigmaHz = std::sqrt(std::max(0.0, crlbVarHz2) + jerkFloorHz * jerkFloorHz);

    prior.valid = true;
    prior.trackId = trackId;
    prior.captureEpoch = newest.captureEpoch;
    prior.frozenSequence = newest.sequence;
    prior.frozenFirstSample = newest.firstSample;
    prior.frozenEndSample = newest.endSample;
    prior.dueSequence = newest.sequence + dueOffsetCpis;
    prior.expectedHopSamples = hopSamples;
    prior.expectedDueFirstSample = newest.firstSample + dueOffsetCpis * hopSamples;
    prior.captureSampleRateHz = newest.captureSampleRateHz;
    prior.segments = segments;
    prior.segmentDepth = segmentDepth;
    prior.totalDepth = totalDepth;
    prior.endpointModel = endpointModel;
    prior.priorDepthUsed = usedPriorDepth;
    prior.horizonSec = horizonSec;
    prior.tokenPfa = tokenPfa;
    prior.predictedFreqSigmaHz = std::isfinite(predSigmaHz) ? predSigmaHz : 0.0;
    prior.priorPredictedFreqCrlbHz = fisher.rankSufficient ? fisher.predictedFreqSigmaHz : std::sqrt(crlbVarHz2);
    prior.priorPredictedRateSigmaHzS = fisher.rankSufficient ? fisher.rateSigmaHzS : 0.0;
    prior.priorFreqRateCorrelation = fisher.tT2Correlation;
    prior.priorConditionNumber = fisher.conditionNumber;
    prior.priorFisherRankSufficient = fisher.rankSufficient;
    prior.priorRateMeasured = (endpointModel == 1u && priorAccelSearched && fisher.rankSufficient);
    prior.priorMeanTimeRelFrozenSec = tNomMidRelFrozen + fisher.meanTimeSec;
    prior.priorFisherCov = fisher.covInv;
    prior.frozenState = fitted;
    prior.pinnedDueState = dueState;
    return prior;
  }

  // O(1) kinematic retargeting of an already-frozen prior to a new (segments, segmentDepth, testPfa)
  // without re-running evaluateLaneTrajectory or re-searching the prior window.
  MultiLaneContinuationPrior retargetPriorHorizon(
    const MultiLaneContinuationPrior& base,
    uint32_t segments, uint32_t segmentDepth, double testPfa) const
  {
    MultiLaneContinuationPrior out;
    const SegmentSpec spec{segments, segmentDepth};
    if (!base.valid || !spec.valid() ||
        !(testPfa > 0.0) || !(testPfa < 1.0) || !std::isfinite(testPfa))
      return out;

    out = base;
    const uint32_t newTotalDepth = spec.totalDepth();
    const uint64_t spanSamples = (base.frozenEndSample > base.frozenFirstSample)
      ? (base.frozenEndSample - base.frozenFirstSample) : 0u;
    const uint64_t hopSamples = (base.expectedHopSamples > 0u)
      ? base.expectedHopSamples
      : ((lockedHopSamples_ > 0u) ? lockedHopSamples_ : spanSamples);
    const uint64_t fresh = (hopSamples > 0u)
      ? (spanSamples / hopSamples + uint64_t((spanSamples % hopSamples) != 0u)) : 1u;
    const uint64_t dueOffsetCpis = fresh + uint64_t(newTotalDepth) - 1u;
    const double hopSec = (hopSamples > 0u && base.captureSampleRateHz > 0u)
      ? (double(hopSamples) / double(base.captureSampleRateHz))
      : 0.5;
    const double horizonSec = double(dueOffsetCpis) * hopSec;
    const double accelDue = (base.endpointModel == 1u) ? base.frozenState.rangeAccelKmS2 : 0.0;

    out.segments = segments;
    out.segmentDepth = segmentDepth;
    out.totalDepth = newTotalDepth;
    out.dueSequence = base.frozenSequence + dueOffsetCpis;
    out.expectedHopSamples = hopSamples;
    out.expectedDueFirstSample = base.frozenFirstSample + dueOffsetCpis * hopSamples;
    out.horizonSec = horizonSec;
    out.tokenPfa = testPfa;
    out.residualFreqHalfSteps = 0u;
    out.residualFreqStepHz = 0.0;
    out.residualAccelHalfSteps = 0u;
    out.residualAccelStepHzS = 0.0;
    out.pinnedDueState.excessKm = base.frozenState.excessKm +
                                  base.frozenState.rangeRateKmS * horizonSec +
                                  0.5 * accelDue * horizonSec * horizonSec;
    out.pinnedDueState.rangeRateKmS = base.frozenState.rangeRateKmS + accelDue * horizonSec;
    out.pinnedDueState.rangeAccelKmS2 = accelDue;

    double crlbVarHz2 = 0.0;
    if (base.priorFisherRankSufficient) {
      const double tauDue = horizonSec - base.priorMeanTimeRelFrozenSec;
      if (base.endpointModel == 1u) {
        crlbVarHz2 = base.priorFisherCov[1][1] +
                     2.0 * tauDue * base.priorFisherCov[1][2] +
                     tauDue * tauDue * base.priorFisherCov[2][2];
      } else {
        crlbVarHz2 = base.priorFisherCov[1][1];
      }
      if (!(crlbVarHz2 >= 0.0) || !std::isfinite(crlbVarHz2)) crlbVarHz2 = 0.0;
    } else {
      const double binHz = (hopSec > 0.0) ? (1.0 / hopSec) : 2.0;
      crlbVarHz2 = (binHz * binHz) / 12.0;
    }
    const double jerkFloorHz = 0.15 * horizonSec;
    out.priorPredictedFreqCrlbHz = std::sqrt(std::max(0.0, crlbVarHz2));
    out.predictedFreqSigmaHz = std::sqrt(std::max(0.0, crlbVarHz2) + jerkFloorHz * jerkFloorHz);
    return out;
  }

  // True Phase-Coherent Multi-Illuminator Continuation (2/4/8, 1x8, 2x4, 4x2, 8x1 + 2D chirp
  // + optional calibrated cross-lane phase search).
  // Combines co-located illuminators coherently in complex voltage space inside each segment s
  // using causal prior-frozen amplitude weights (CFAR-safe under stationary null; not universally
  // optimal MRC if relative noise variances shift between prior and evaluation) and exact
  // carrier-scaled bridge phase propagation (including uncentered DFT origin compensation)
  // from frozenFirstSample to evalNewest.firstSample.
  // Under H0 for independent proper complex Gaussian projected samples with common within-window
  // segment variance (including fixed unequal lane variances and prior-to-eval lane jumps), the
  // unified pooled ratio follows F(2*S, 2*M*S). When config_.perSegmentStudentized is true,
  // per-segment studentization restores exact calibration even under arbitrary within-window
  // segment variance jumps.
  MultiLaneContinuationResult evaluateMultiLaneCrossCoherentContinuation(
    const MultiLaneContinuationPrior& prior,
    bool enforceDueSequence = true) const
  {
    MultiLaneContinuationResult res;
    res.segments = prior.segments;
    res.segmentDepth = prior.segmentDepth;
    res.bestDueState = prior.pinnedDueState;
    res.transportedDueState = prior.pinnedDueState;
    const SegmentSpec spec{prior.segments, prior.segmentDepth};
    const uint32_t totalDepth = spec.totalDepth();
    if (!prior.valid || !spec.valid() || history_.empty() || history_.front().empty())
      return res;

    const auto& newest = history_.front().front();
    if (newest.captureEpoch != prior.captureEpoch ||
        newest.captureSampleRateHz != prior.captureSampleRateHz ||
        prior.captureSampleRateHz == 0u)
      return res;
    if (enforceDueSequence && prior.dueSequence > 0 && newest.sequence != prior.dueSequence)
      return res;

    struct ResolvedLane
    {
      std::size_t laneIdx = 0;
      double weight = 1.0;
      double priorNoise = 1.0;
      double priorPhaseRad = 0.0;
      double originSec = 0.0;
      std::string frozenCond;
    };
    std::vector<ResolvedLane> resolvedLanes;
    resolvedLanes.reserve(prior.activeLaneIds.size());
    for (std::size_t i = 0; i < prior.activeLaneIds.size() && i < prior.priorLaneWeights.size(); ++i) {
      const auto it = std::find_if(lanes_.begin(), lanes_.end(),
        [&](const LaneDescriptor& d) { return d.laneId == prior.activeLaneIds[i]; });
      if (it == lanes_.end()) continue;
      const std::size_t laneIdx = std::size_t(it - lanes_.begin());
      const std::string frozenCond = (i < prior.frozenConditioningIdentities.size())
        ? prior.frozenConditioningIdentities[i]
        : std::string{};
      if (!frozenCond.empty()) {
        const bool resetAfterFreeze =
          (lastConditioningResetEpoch_[laneIdx] == prior.captureEpoch &&
           lastConditioningResetSequence_[laneIdx] > prior.frozenSequence);
        const bool currentMismatch =
          (!lastConditioningIdentity_[laneIdx].empty() &&
           lastConditioningIdentity_[laneIdx] != frozenCond);
        const std::size_t checkCount = std::min<std::size_t>(history_[laneIdx].size(), totalDepth);
        bool windowAbort = false;
        if (config_.censorDegradedCpis) {
          uint32_t matchingFrames = 0u;
          for (std::size_t age = 0; age < checkCount; ++age) {
            const auto& cid = history_[laneIdx][age].referenceConditioningIdentity;
            const std::string_view normCid = cid.empty() ? std::string_view("unknown") : std::string_view(cid);
            if (normCid == frozenCond) ++matchingFrames;
          }
          const uint32_t minMatching = std::max<uint32_t>(1u, (uint32_t(checkCount) + 1u) / 2u);
          windowAbort = (checkCount > 0u) && (matchingFrames < minMatching);
        } else {
          for (std::size_t age = 0; age < checkCount; ++age) {
            const auto& cid = history_[laneIdx][age].referenceConditioningIdentity;
            const std::string_view normCid = cid.empty() ? std::string_view("unknown") : std::string_view(cid);
            if (normCid != frozenCond) {
              windowAbort = true;
              break;
            }
          }
        }
        if (resetAfterFreeze || currentMismatch || windowAbort) {
          res.valid = false;
          res.detected = false;
          res.cancelledReason = "causal_conditioning_identity_changed";
          return res;
        }
      }
      const double w = prior.priorLaneWeights[i];
      if (!std::isfinite(w) || !(w > 0.0)) continue;
      const double pNoise = (i < prior.priorLaneNoise.size() &&
                             std::isfinite(prior.priorLaneNoise[i]) &&
                             prior.priorLaneNoise[i] > 0.0)
        ? prior.priorLaneNoise[i] : 1.0;
      const double pPhase = (i < prior.priorLanePhaseRad.size() &&
                             std::isfinite(prior.priorLanePhaseRad[i]))
        ? prior.priorLanePhaseRad[i] : 0.0;

      // Verify local DFT origin consistency across frozen prior and evaluation window.
      double laneOriginSec = 0.0;
      if (config_.uncenteredDopplerDft) {
        const auto& lane = lanes_[laneIdx];
        const auto& hist = history_[laneIdx];
        const double evalOriginSec = (!hist.empty() && hist.front().localDftPhaseOriginTwiceSamples > 0 &&
                                      lane.sampleRateHz > 0)
          ? (double(hist.front().localDftPhaseOriginTwiceSamples) / (2.0 * double(lane.sampleRateHz)))
          : 0.0;
        if (i < prior.frozenLocalDftOriginSec.size()) {
          const double frozenOriginSec = prior.frozenLocalDftOriginSec[i];
          if (!std::isfinite(frozenOriginSec) || std::abs(evalOriginSec - frozenOriginSec) > 1e-6) {
            res.valid = false;
            res.detected = false;
            res.cancelledReason = "local_dft_origin_changed";
            return res;
          }
          laneOriginSec = frozenOriginSec;
        } else {
          laneOriginSec = evalOriginSec;
        }
        const std::size_t checkCount = std::min<std::size_t>(hist.size(), totalDepth);
        for (std::size_t age = 0; age < checkCount; ++age) {
          if (!isFrameActive(hist[age], frozenCond)) continue;
          const double frameOriginSec = (hist[age].localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0)
            ? (double(hist[age].localDftPhaseOriginTwiceSamples) / (2.0 * double(lane.sampleRateHz)))
            : 0.0;
          if (std::abs(frameOriginSec - laneOriginSec) > 1e-6) {
            res.valid = false;
            res.detected = false;
            res.cancelledReason = "local_dft_origin_changed";
            return res;
          }
        }
      }

      resolvedLanes.push_back({laneIdx, w, pNoise, pPhase, laneOriginSec, frozenCond});
    }
    if (resolvedLanes.empty()) return res;

    // Single active lane: fall back cleanly to standard single-lane evaluation with zero extra DOF.
    if (resolvedLanes.size() < 2u) {
      MultiLaneContinuationPrior fallback = prior;
      fallback.crossLaneCoherent = false;
      fallback.crossLanePhaseSteps = 1u;
      return evaluateMultiLaneContinuation(fallback, enforceDueSequence);
    }

    for (const auto& rl : resolvedLanes) {
      if (history_[rl.laneIdx].size() < totalDepth)
        return res;
      if (history_[rl.laneIdx][totalDepth - 1].firstSample < prior.frozenEndSample) {
        res.causalDisjoint = false;
        return res;
      }
    }
    res.causalDisjoint = true;

    const auto& evalNewest = history_[resolvedLanes.front().laneIdx].front();
    if (evalNewest.firstSample < prior.frozenFirstSample)
      return res;
    const uint64_t actualSpanSamples = evalNewest.firstSample - prior.frozenFirstSample;
    const double dtBridge = double(actualSpanSamples) / double(prior.captureSampleRateHz);
    if (!std::isfinite(dtBridge) || dtBridge < 0.0)
      return res;

    // Gap expiration & deterministic causal endpoint transport from prior.frozenState to actual due time:
    KinematicHypothesis dueBase = prior.pinnedDueState;
    if (prior.expectedDueFirstSample > 0u && prior.expectedHopSamples > 0u) {
      const uint64_t expectedSpan = (prior.expectedDueFirstSample > prior.frozenFirstSample)
        ? (prior.expectedDueFirstSample - prior.frozenFirstSample) : 0u;
      const uint64_t maxGapCpis = config_.allowSparseGaps ? uint64_t(config_.maxAllowedGapCpis) : 0u;
      const uint64_t maxAllowedSpan = expectedSpan + maxGapCpis * prior.expectedHopSamples;
      if (actualSpanSamples > maxAllowedSpan) {
        res.valid = false;
        res.detected = false;
        res.cancelledReason = "due_window_gap_exceeded";
        return res;
      }
      const double accelDue = (prior.endpointModel == 1u) ? prior.frozenState.rangeAccelKmS2 : 0.0;
      dueBase.excessKm = prior.frozenState.excessKm +
                         prior.frozenState.rangeRateKmS * dtBridge +
                         0.5 * accelDue * dtBridge * dtBridge;
      dueBase.rangeRateKmS = prior.frozenState.rangeRateKmS + accelDue * dtBridge;
      dueBase.rangeAccelKmS2 = accelDue;
    }
    res.transportedDueState = dueBase;
    res.bestDueState = dueBase;

    const bool doFreqSearch = (prior.residualFreqHalfSteps > 0u &&
                               prior.residualFreqStepHz > 0.0 &&
                               std::isfinite(prior.residualFreqStepHz));
    const int fHalf = doFreqSearch ? int(std::min<uint32_t>(prior.residualFreqHalfSteps, 32u)) : 0;
    const bool doAccelSearch = (prior.residualAccelHalfSteps > 0u &&
                                prior.residualAccelStepHzS > 0.0 &&
                                std::isfinite(prior.residualAccelStepHzS));
    const int aHalf = doAccelSearch ? int(std::min<uint32_t>(prior.residualAccelHalfSteps, 16u)) : 0;
    const uint32_t nFreqTrials = uint32_t(2 * fHalf + 1);
    const uint32_t nAccelTrials = uint32_t(2 * aHalf + 1);
    const uint32_t phaseSteps = std::clamp(prior.crossLanePhaseSteps, 1u, 16u);
    const std::size_t nSearchSec = (phaseSteps > 1u)
      ? std::min<std::size_t>(2u, resolvedLanes.size() - 1u) : 0u;
    uint32_t nPhaseTrials = 1u;
    for (std::size_t s = 0; s < nSearchSec; ++s) nPhaseTrials *= phaseSteps;
    const uint32_t totalTrials = nFreqTrials * nAccelTrials * nPhaseTrials;
    const double evalPfa = safeBonferroniPfa(prior.tokenPfa, totalTrials);
    res.evaluatedFreqTrials = nFreqTrials;
    res.evaluatedAccelTrials = nAccelTrials;
    res.evaluatedPhaseTrials = nPhaseTrials;
    res.evaluatedTotalTrials = totalTrials;
    res.trialPfa = evalPfa;
    if (!(evalPfa > 0.0)) {
      res.valid = false;
      res.detected = false;
      res.cfarThreshold = std::numeric_limits<double>::infinity();
      res.cancelledReason = "unrepresentable_pfa";
      return res;
    }

    // Always use the fixed group reference carrier lanes_[0] for residual search units
    // and tracker Doppler-rate conversions, even when lane 0 is dropped/inactive!
    const double refFreq = double(lanes_.front().frequencyHz);
    const double kmSPerHz = kSpeedOfLightKmS / refFreq;
    const double priorRefRateHzS = -(refFreq / kSpeedOfLightKmS) * dueBase.rangeAccelKmS2;

    // Center residual chirp search around the actual midpoint of active evaluation frame timestamps
    // (tMidEval = 0.5 * (tOldestActive + tNewestActive) relative to evalNewest).
    double halfEvalSpanSec = 0.0;
    {
      bool anyAct = false;
      double tOldestAct = 0.0;
      double tNewestAct = -std::numeric_limits<double>::infinity();
      for (const auto& rl : resolvedLanes) {
        const auto& h = history_[rl.laneIdx];
        for (uint32_t age = 0; age < totalDepth; ++age) {
          if (!isFrameActive(h[age], rl.frozenCond)) continue;
          const double tRel = (h[age].captureSampleRateHz > 0u)
            ? (-double(h[0].firstSample - h[age].firstSample) / double(h[age].captureSampleRateHz))
            : 0.0;
          if (!anyAct) {
            tOldestAct = tRel;
            tNewestAct = tRel;
            anyAct = true;
          } else {
            tOldestAct = std::min(tOldestAct, tRel);
            tNewestAct = std::max(tNewestAct, tRel);
          }
        }
      }
      if (anyAct) {
        halfEvalSpanSec = -0.5 * (tOldestAct + tNewestAct);
      }
    }

    const uint32_t S = prior.segments;
    const uint32_t L = prior.segmentDepth;
    const uint32_t minTotalActive = std::max<uint32_t>(1u, (totalDepth + 1u) / 2u);
    const uint32_t minEffSegs = std::max<uint32_t>(1u, (S + 1u) / 2u);
    const double phaseStepRad = (2.0 * kPi) / double(phaseSteps);
    const int tr = int(config_.trainingCells);

    const std::size_t nLanes = resolvedLanes.size();
    const std::size_t numTrials = std::size_t(nAccelTrials) * std::size_t(nFreqTrials);
    const std::size_t totalCols = 1u + std::size_t(2 * tr);
    constexpr std::size_t kMaxBatchCols = 130u;

    struct LaneTrialPrep
    {
      bool valid = false;
      std::size_t laneIdx = 0;
      double weight = 1.0;
      double ampWeight = 1.0;
      double baseAlignRad = 0.0;
      std::array<double, kMaximumDepth> baseDelayBins{};
      std::array<double, kMaximumDepth> ageDelaySteps{};
      std::array<double, kMaximumDepth> ageDopplerHz{};
      std::array<double, kMaximumDepth> ageDelayVar{};
      std::array<std::complex<double>, kMaximumDepth> ageRotations{};
      std::array<bool, kMaximumDepth> frameActive{};
      std::array<uint32_t, kMaximumDepth> segActiveCount{};
      uint32_t totalActiveFrames = 0u;
      uint32_t laneEffectiveSegments = 0u;
    };

    struct TrialPrep
    {
      int iA = 0;
      int iF = 0;
      KinematicHypothesis dueHyp{};
      bool valid = false;
      uint32_t effectiveSegments = 0u;
      uint32_t firstActiveSeg = 0u;
      std::array<bool, kMaximumDepth> segActiveAll{};
      std::array<int, kMaxBatchCols> colOffsets{};
      std::vector<LaneTrialPrep> lanePreps;
    };

    std::vector<TrialPrep> trialPreps(numTrials);
    bool anyTrialValid = false;
    {
      std::size_t tIdx = 0u;
      for (int iA = -aHalf; iA <= aHalf; ++iA) {
        const double daHzS = (iA != 0) ? (double(iA) * prior.residualAccelStepHzS) : 0.0;
        const double daKmS2 = -daHzS * kmSPerHz;
        for (int iF = -fHalf; iF <= fHalf; ++iF, ++tIdx) {
          auto& tp = trialPreps[tIdx];
          tp.iA = iA;
          tp.iF = iF;
          KinematicHypothesis dueHyp = dueBase;
          if (iA != 0) {
            dueHyp.rangeAccelKmS2 += daKmS2;
            dueHyp.rangeRateKmS += daKmS2 * halfEvalSpanSec;
          }
          if (iF != 0) {
            dueHyp.rangeRateKmS -= double(iF) * prior.residualFreqStepHz * kmSPerHz;
          }
          tp.dueHyp = dueHyp;
          tp.lanePreps.resize(nLanes);

          bool anyFractionalCol = false;
          int maxGuard = 0;
          std::size_t validLanePreps = 0u;

          for (std::size_t li = 0; li < nLanes; ++li) {
            const auto& rl = resolvedLanes[li];
            const auto& lane = lanes_[rl.laneIdx];
            const auto& hist = history_[rl.laneIdx];
            auto& prep = tp.lanePreps[li];
            prep.valid = false;
            prep.laneIdx = rl.laneIdx;
            prep.weight = rl.weight;
            prep.ampWeight = std::sqrt(rl.weight) / std::sqrt(std::max(1e-30, rl.priorNoise));

            const double fK = double(lane.frequencyHz);
            const double dopplerDue = -(fK / kSpeedOfLightKmS) * dueHyp.rangeRateKmS;
            const double dopplerDot = -(fK / kSpeedOfLightKmS) * dueHyp.rangeAccelKmS2;
            const double dopplerFrozen = dopplerDue - dopplerDot * dtBridge;
            const double bridgeCycles = dopplerDue * dtBridge - 0.5 * dopplerDot * dtBridge * dtBridge;
            const double bridgeOriginCycles = (config_.uncenteredDopplerDft && rl.originSec > 0.0)
              ? ((dopplerFrozen - dopplerDue) * rl.originSec)
              : 0.0;
            prep.baseAlignRad =
              -double(config_.phaseDirection) * 2.0 * kPi * (bridgeCycles + bridgeOriginCycles) - rl.priorPhaseRad;

            double phaseCycles = 0.0;
            bool laneFrac = false;
            bool ok = true;
            double refDelayStep = 0.0;
            for (uint32_t age = 0; age < totalDepth; ++age) {
              const auto& frame = hist[age];
              const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                                   double(frame.captureSampleRateHz);
              const double rhoKm = dueHyp.excessKm + lane.calibratedDelayBiasKm +
                                   dueHyp.rangeRateKmS * dtSec +
                                   0.5 * dueHyp.rangeAccelKmS2 * dtSec * dtSec;
              const double rateKmS = dueHyp.rangeRateKmS + dueHyp.rangeAccelKmS2 * dtSec;
              prep.baseDelayBins[age] = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
              const double dopplerHz = -(fK / kSpeedOfLightKmS) * rateKmS;

              if (age > 0) {
                const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                         double(hist[age - 1].captureSampleRateHz);
                const double prevRateKmS = dueHyp.rangeRateKmS + dueHyp.rangeAccelKmS2 * prevDtSec;
                const double prevDopplerHz = -(fK / kSpeedOfLightKmS) * prevRateKmS;
                const double hopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                                      double(frame.captureSampleRateHz);
                phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * hopSec;
              }
              if (!isFrameActive(frame, rl.frozenCond)) {
                prep.frameActive[age] = false;
                continue;
              }
              prep.frameActive[age] = true;
              ++prep.totalActiveFrames;

              if (prep.baseDelayBins[age] < double(config_.minimumDelayBin) ||
                  std::abs(dopplerHz) < config_.minimumAbsDopplerHz) {
                ok = false;
                break;
              }
              if (!dopplerInMapBounds(frame.view, dopplerHz)) {
                ok = false;
                break;
              }
              const double delayStart = double(frame.view.delay()[0]);
              const double delayStep = delayStepBins(frame.view);
              if (!(delayStep > 0.0) || !std::isfinite(delayStep)) {
                ok = false;
                break;
              }
              prep.ageDelaySteps[age] = delayStep;
              prep.ageDopplerHz[age] = dopplerHz;
              if (!(refDelayStep > 0.0)) refDelayStep = delayStep;
              const double colF = (prep.baseDelayBins[age] - delayStart) / delayStep;
              const bool exactCol = (std::abs(colF - std::round(colF)) <= 1e-9);
              if (!exactCol) laneFrac = true;
              const double fDelay = exactCol ? 0.0 : (colF - std::floor(colF));
              prep.ageDelayVar[age] = (1.0 - fDelay) * (1.0 - fDelay) + fDelay * fDelay;
              double originCycles = 0.0;
              if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
                const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                         (2.0 * double(lane.sampleRateHz));
                originCycles = (dopplerHz - dopplerDue) * originSec;
              }
              prep.ageRotations[age] = frame.pilotCorrection * std::polar(1.0,
                double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
            }
            if (!ok || prep.totalActiveFrames < minTotalActive || !(refDelayStep > 0.0)) continue;
            for (uint32_t s = 0; s < S; ++s) {
              uint32_t cnt = 0u;
              for (uint32_t l = 0; l < L; ++l) {
                const uint32_t age = s * L + l;
                if (prep.frameActive[age]) ++cnt;
              }
              prep.segActiveCount[s] = cnt;
              if (cnt > 0u) ++prep.laneEffectiveSegments;
            }
            if (prep.laneEffectiveSegments < minEffSegs) continue;
            if (laneFrac) anyFractionalCol = true;
            const int gLane = int(scaledGuardCells(
              config_.guardCells, config_.minimumGuardRangeKm, lane.sampleRateHz, refDelayStep));
            maxGuard = std::max(maxGuard, gLane);
            prep.valid = true;
            ++validLanePreps;
          }
          if (validLanePreps == 0u) continue;

          bool haveFirstActiveSeg = false;
          for (uint32_t s = 0; s < S; ++s) {
            bool allActive = true;
            for (std::size_t li = 0; li < nLanes; ++li) {
              if (!tp.lanePreps[li].valid) continue;
              if (tp.lanePreps[li].segActiveCount[s] == 0u) {
                allActive = false;
                break;
              }
            }
            tp.segActiveAll[s] = allActive;
            if (allActive) {
              if (!haveFirstActiveSeg) {
                tp.firstActiveSeg = s;
                haveFirstActiveSeg = true;
              }
              ++tp.effectiveSegments;
            }
          }
          if (tp.effectiveSegments < minEffSegs) continue;

          const int effectiveGuard = anyFractionalCol ? std::max(maxGuard, 1) : maxGuard;
          const int stride = anyFractionalCol ? 2 : 1;
          tp.colOffsets[0] = 0;
          std::size_t ci = 1u;
          for (int side = -1; side <= 1; side += 2) {
            for (int j = 0; j < tr; ++j) {
              tp.colOffsets[ci++] = side * (effectiveGuard + 1 + stride * j);
            }
          }
          tp.valid = true;
          anyTrialValid = true;
        }
      }
    }
    if (!anyTrialValid) return res;

    // Sample EVERY (lane, age) CAF map ONCE across ALL numTrials (iA, iF) trials AND ALL totalCols
    // columns using sampleCafMultiKernelBatch, eliminating 15x*25x redundant full-map scans.
    std::vector<std::complex<double>> trialSegU(numTrials * nLanes * totalCols * S, {0.0, 0.0});
    std::vector<uint8_t> trialColValid(numTrials * nLanes * totalCols, 0u);
    std::vector<uint8_t> trialLaneCutOk(numTrials * nLanes, 0u);
    std::vector<double> trialLaneCoh(numTrials * nLanes, 0.0);
    std::vector<double> trialLaneInPow(numTrials * nLanes, 0.0);

    std::vector<DopplerKernel> reuseKernels(numTrials);
    std::vector<const DopplerKernel*> kernelPtrs(numTrials, nullptr);
    std::vector<uint8_t> trialActive(numTrials, 0u);
    std::vector<double> batchDelayBins(numTrials * totalCols, 0.0);
    std::vector<std::complex<double>> batchVals(numTrials * totalCols);
    std::vector<uint8_t> batchValid(numTrials * totalCols, 0u);
    std::vector<std::complex<double>> segAcc(numTrials * totalCols);
    std::vector<double> segInPow0(numTrials, 0.0);
    std::vector<double> segNoiseVarSum(numTrials, 0.0);
    std::vector<double> cohAcc(numTrials, 0.0);
    std::vector<double> inPowTotal(numTrials, 0.0);

    for (std::size_t li = 0; li < nLanes; ++li) {
      const auto& hist = history_[resolvedLanes[li].laneIdx];
      for (std::size_t t = 0; t < numTrials; ++t) {
        const bool ok = trialPreps[t].valid && trialPreps[t].lanePreps[li].valid;
        trialLaneCutOk[t * nLanes + li] = ok ? 1u : 0u;
        cohAcc[t] = 0.0;
        inPowTotal[t] = 0.0;
        if (ok) {
          uint8_t* colOkPtr = trialColValid.data() + (t * nLanes + li) * totalCols;
          std::fill(colOkPtr, colOkPtr + totalCols, 1u);
        }
      }

      for (uint32_t s = 0; s < S; ++s) {
        std::fill(segAcc.begin(), segAcc.end(), std::complex<double>{0.0, 0.0});
        std::fill(segInPow0.begin(), segInPow0.end(), 0.0);
        std::fill(segNoiseVarSum.begin(), segNoiseVarSum.end(), 0.0);

        for (uint32_t l = 0; l < L; ++l) {
          const uint32_t age = s * L + l;
          bool anyActive = false;
          for (std::size_t t = 0; t < numTrials; ++t) {
            const auto& tp = trialPreps[t];
            const auto& prep = tp.lanePreps[li];
            if (trialLaneCutOk[t * nLanes + li] && tp.segActiveAll[s] && prep.frameActive[age]) {
              if (!buildDopplerKernel(hist[age].view, prep.ageDopplerHz[age],
                                      config_.uncenteredDopplerDft, reuseKernels[t])) {
                trialLaneCutOk[t * nLanes + li] = 0u;
                kernelPtrs[t] = nullptr;
                trialActive[t] = 0u;
                continue;
              }
              double dopKernelNormSq = 1.0;
              if (!reuseKernels[t].exactRow) {
                dopKernelNormSq = 0.0;
                for (const auto& w : reuseKernels[t].weights) dopKernelNormSq += std::norm(w);
              }
              segNoiseVarSum[t] += std::max(1e-12, dopKernelNormSq * prep.ageDelayVar[age]);
              kernelPtrs[t] = &reuseKernels[t];
              trialActive[t] = 1u;
              const double baseBin = prep.baseDelayBins[age];
              const double stepBin = prep.ageDelaySteps[age];
              double* dPtr = batchDelayBins.data() + t * totalCols;
              for (std::size_t k = 0; k < totalCols; ++k) {
                dPtr[k] = baseBin + double(tp.colOffsets[k]) * stepBin;
              }
              anyActive = true;
            } else {
              kernelPtrs[t] = nullptr;
              trialActive[t] = 0u;
            }
          }
          if (!anyActive) continue;

          sampleCafMultiKernelBatch(
            hist[age].view, kernelPtrs.data(), trialActive.data(), numTrials,
            batchDelayBins.data(), totalCols, batchVals.data(), batchValid.data());

          for (std::size_t t = 0; t < numTrials; ++t) {
            if (!trialActive[t]) continue;
            const std::size_t base = t * totalCols;
            if (!batchValid[base]) {
              trialLaneCutOk[t * nLanes + li] = 0u;
              continue;
            }
            const auto rot = trialPreps[t].lanePreps[li].ageRotations[age];
            uint8_t* colOkPtr = trialColValid.data() + (t * nLanes + li) * totalCols;
            std::complex<double>* accPtr = segAcc.data() + base;
            for (std::size_t k = 0; k < totalCols; ++k) {
              if (!colOkPtr[k]) continue;
              if (!batchValid[base + k]) {
                colOkPtr[k] = 0u;
                continue;
              }
              const auto rotated = batchVals[base + k] * rot;
              accPtr[k] += rotated;
              if (k == 0u) segInPow0[t] += std::norm(rotated);
            }
          }
        }

        for (std::size_t t = 0; t < numTrials; ++t) {
          if (!trialLaneCutOk[t * nLanes + li] || !trialPreps[t].segActiveAll[s]) continue;
          const auto& prep = trialPreps[t].lanePreps[li];
          const uint32_t cnt = prep.segActiveCount[s];
          if (cnt == 0u) {
            trialLaneCutOk[t * nLanes + li] = 0u;
            continue;
          }
          const std::size_t base = t * totalCols;
          uint8_t* colOkPtr = trialColValid.data() + (t * nLanes + li) * totalCols;
          const std::complex<double>* accPtr = segAcc.data() + base;
          const double segNv = std::max(1e-12, segNoiseVarSum[t] / double(cnt));
          const double invScale = 1.0 / std::sqrt(segNv * double(cnt));
          for (std::size_t k = 0; k < totalCols; ++k) {
            if (!colOkPtr[k]) continue;
            const auto uVal = accPtr[k] * invScale;
            if (!std::isfinite(uVal.real()) || !std::isfinite(uVal.imag())) {
              colOkPtr[k] = 0u;
              if (k == 0u) {
                trialLaneCutOk[t * nLanes + li] = 0u;
                break;
              }
              continue;
            }
            trialSegU[((t * nLanes + li) * totalCols + k) * S + s] = uVal;
          }
          if (!trialLaneCutOk[t * nLanes + li]) continue;
          const double rawP = std::norm(accPtr[0]) / double(cnt);
          cohAcc[t] += (segInPow0[t] > 0.0) ? std::clamp(rawP / segInPow0[t], 0.0, 1.0) : 0.0;
          inPowTotal[t] += segInPow0[t];
        }
      }

      for (std::size_t t = 0; t < numTrials; ++t) {
        if (!trialLaneCutOk[t * nLanes + li]) continue;
        const uint32_t effS = trialPreps[t].effectiveSegments;
        trialLaneCoh[t * nLanes + li] = (effS > 0u) ? (cohAcc[t] / double(effS)) : 0.0;
        trialLaneInPow[t * nLanes + li] = inPowTotal[t];
      }
    }

    double bestMargin = -1.0;
    int bestChosenIA = 0;
    int bestChosenIF = 0;
    std::vector<std::size_t> bestLaneIndices;
    std::vector<double> bestMarginPerIA(nAccelTrials, -1.0);
    std::vector<double> bestMarginPerIAIF(std::size_t(nAccelTrials) * std::size_t(nFreqTrials), -1.0);
    std::vector<const LaneTrialPrep*> cutPreps;
    std::vector<std::size_t> cutLaneIndices;
    std::vector<std::array<std::complex<double>, kMaximumDepth>> uCut;
    std::vector<double> cutLaneCoh;
    std::vector<double> cutLaneInPow;
    std::vector<std::complex<double>> preWeighted;
    LocalThresholdMemo thrMemo;
    cutPreps.reserve(nLanes);
    cutLaneIndices.reserve(nLanes);
    bestLaneIndices.reserve(nLanes);

    for (std::size_t tIdx = 0; tIdx < numTrials; ++tIdx) {
      const auto& tp = trialPreps[tIdx];
      if (!tp.valid) continue;
      const int iA = tp.iA;
      const KinematicHypothesis& dueHyp = tp.dueHyp;
      const auto& segActiveAll = tp.segActiveAll;
      const uint32_t effectiveSegments = tp.effectiveSegments;
      const uint32_t firstActiveSeg = tp.firstActiveSeg;
      const double invEffSegs = 1.0 / double(effectiveSegments);

      cutPreps.clear();
      cutLaneIndices.clear();
      uCut.clear();
      cutLaneCoh.clear();
      cutLaneInPow.clear();
      for (std::size_t li = 0; li < nLanes; ++li) {
        if (!trialLaneCutOk[tIdx * nLanes + li]) continue;
        cutPreps.push_back(&tp.lanePreps[li]);
        cutLaneIndices.push_back(li);
        std::array<std::complex<double>, kMaximumDepth> segU0{};
        for (uint32_t s = 0; s < S; ++s) {
          segU0[s] = trialSegU[((tIdx * nLanes + li) * totalCols + 0u) * S + s];
        }
        uCut.push_back(segU0);
        cutLaneCoh.push_back(trialLaneCoh[tIdx * nLanes + li]);
        cutLaneInPow.push_back(trialLaneInPow[tIdx * nLanes + li]);
      }
      const std::size_t nValid = cutPreps.size();
      if (nValid == 0u) continue;

      std::array<std::size_t, kMaxBatchCols> validTrainCols{};
      uint32_t trainCount = 0u;
      for (std::size_t k = 1u; k < totalCols; ++k) {
        bool allOk = true;
        for (std::size_t vk = 0; vk < nValid; ++vk) {
          const std::size_t li = cutLaneIndices[vk];
          if (!trialColValid[(tIdx * nLanes + li) * totalCols + k]) {
            allOk = false;
            break;
          }
        }
        if (allOk) validTrainCols[trainCount++] = k;
      }
      if (trainCount < 2u) continue;

      const bool perSegStud = (config_.perSegmentStudentized && effectiveSegments > 1u);
      const double thr = perSegStud
        ? thrMemo.lookupUniform(evalPfa, effectiveSegments, trainCount, 1.0, 1u)
        : thrMemo.lookupUniform(evalPfa, 1u, trainCount, 1.0, effectiveSegments);
      if (!(thr > 0.0) || !std::isfinite(thr)) continue;

      const std::size_t actualSearchSec = (phaseSteps > 1u && nValid >= 2u)
        ? std::min<std::size_t>(nSearchSec, nValid - 1u) : 0u;
      uint32_t actualPhaseTrials = 1u;
      for (std::size_t s = 0; s < actualSearchSec; ++s) actualPhaseTrials *= phaseSteps;

      std::array<uint32_t, kMaximumDepth> activeSegs{};
      uint32_t nActSegs = 0u;
      for (uint32_t s = 0; s < S; ++s) {
        if (segActiveAll[s]) activeSegs[nActSegs++] = s;
      }

      // Precompute weighted complex products (c_{vk,digit} * u_{vk,col,s}) ONCE per
      // (lane, phaseDigit), avoiding redundant multiplies across all phase tuples while
      // preserving exact lane summation order vk = 0..nValid-1 and exact cell/segment reduction.
      const std::size_t nCells = 1u + std::size_t(trainCount);
      const std::size_t slotStride = std::size_t(nActSegs) * nCells;
      std::array<std::size_t, kMaximumLanes> laneSlotOffset{};
      std::size_t totalSlots = 0u;
      for (std::size_t vk = 0; vk < nValid; ++vk) {
        laneSlotOffset[vk] = totalSlots;
        totalSlots += (vk >= 1u && vk <= actualSearchSec) ? std::size_t(phaseSteps) : 1u;
      }
      preWeighted.resize(totalSlots * slotStride);

      for (std::size_t vk = 0; vk < nValid; ++vk) {
        const std::size_t li = cutLaneIndices[vk];
        const std::size_t laneColBase = (tIdx * nLanes + li) * totalCols;
        const uint32_t nDigits = (vk >= 1u && vk <= actualSearchSec) ? phaseSteps : 1u;
        const double ampW = cutPreps[vk]->ampWeight;
        const double baseRad = cutPreps[vk]->baseAlignRad;
        for (uint32_t digit = 0u; digit < nDigits; ++digit) {
          const double dTheta = (digit > 0u) ? (double(digit) * phaseStepRad) : 0.0;
          const std::complex<double> cw = std::polar(ampW, baseRad + dTheta);
          std::complex<double>* dst = preWeighted.data() + (laneSlotOffset[vk] + digit) * slotStride;
          if (perSegStud) {
            for (uint32_t as = 0; as < nActSegs; ++as) {
              const uint32_t s = activeSegs[as];
              std::complex<double>* dstSeg = dst + std::size_t(as) * nCells;
              dstSeg[0] = cw * uCut[vk][s];
              for (uint32_t m = 0; m < trainCount; ++m) {
                dstSeg[1u + m] = cw * trialSegU[(laneColBase + validTrainCols[m]) * S + s];
              }
            }
          } else {
            for (uint32_t as = 0; as < nActSegs; ++as) {
              dst[as] = cw * uCut[vk][activeSegs[as]];
            }
            for (uint32_t m = 0; m < trainCount; ++m) {
              const std::complex<double>* uCol = trialSegU.data() + (laneColBase + validTrainCols[m]) * S;
              std::complex<double>* dstCell = dst + (1u + std::size_t(m)) * std::size_t(nActSegs);
              for (uint32_t as = 0; as < nActSegs; ++as) {
                dstCell[as] = cw * uCol[activeSegs[as]];
              }
            }
          }
        }
      }

      std::array<const std::complex<double>*, kMaximumLanes> slotPtr{};
      for (uint32_t pIdx = 0; pIdx < actualPhaseTrials; ++pIdx) {
        uint32_t rem = pIdx;
        for (std::size_t vk = 0; vk < nValid; ++vk) {
          uint32_t digit = 0u;
          if (vk >= 1u && vk <= actualSearchSec) {
            digit = rem % phaseSteps;
            rem /= phaseSteps;
          }
          slotPtr[vk] = preWeighted.data() + (laneSlotOffset[vk] + digit) * slotStride;
        }

        double stat = 0.0;
        double eqSnrLin = 0.0;
        if (perSegStud) {
          bool segOk = true;
          double ratioSum = 0.0;
          for (uint32_t as = 0; as < nActSegs; ++as) {
            const std::size_t segOff = std::size_t(as) * nCells;
            std::complex<double> Ucut{0.0, 0.0};
            for (std::size_t vk = 0; vk < nValid; ++vk) Ucut += slotPtr[vk][segOff];
            const double cutP = std::norm(Ucut);
            double trSumS = 0.0;
            for (uint32_t m = 0; m < trainCount; ++m) {
              const std::size_t cellOff = segOff + 1u + std::size_t(m);
              std::complex<double> Utr{0.0, 0.0};
              for (std::size_t vk = 0; vk < nValid; ++vk) Utr += slotPtr[vk][cellOff];
              trSumS += std::norm(Utr);
            }
            if (!(trSumS > 0.0) || !std::isfinite(trSumS) || !std::isfinite(cutP)) {
              segOk = false;
              break;
            }
            ratioSum += cutP / (trSumS / double(trainCount));
          }
          if (!segOk || !std::isfinite(ratioSum)) continue;
          stat = ratioSum;
          eqSnrLin = ratioSum * invEffSegs;
        } else {
          double cutPower = 0.0;
          for (uint32_t as = 0; as < nActSegs; ++as) {
            std::complex<double> U{0.0, 0.0};
            for (std::size_t vk = 0; vk < nValid; ++vk) U += slotPtr[vk][as];
            cutPower += std::norm(U);
          }
          cutPower *= invEffSegs;

          double trainSum = 0.0;
          for (uint32_t m = 0; m < trainCount; ++m) {
            const std::size_t cellOff = (1u + std::size_t(m)) * std::size_t(nActSegs);
            double nbPower = 0.0;
            for (uint32_t as = 0; as < nActSegs; ++as) {
              std::complex<double> U{0.0, 0.0};
              for (std::size_t vk = 0; vk < nValid; ++vk) U += slotPtr[vk][cellOff + as];
              nbPower += std::norm(U);
            }
            trainSum += nbPower * invEffSegs;
          }
          if (!(trainSum > 0.0) || !std::isfinite(trainSum) || !std::isfinite(cutPower)) continue;
          stat = cutPower / (trainSum / double(trainCount));
          eqSnrLin = stat;
        }
        if (!std::isfinite(stat)) continue;
        const double margin = stat / thr;
        const std::size_t aSlice = std::size_t(iA + aHalf);
        const std::size_t fSlice = std::size_t(tp.iF + fHalf);
        if (margin > bestMarginPerIA[aSlice]) bestMarginPerIA[aSlice] = margin;
        const std::size_t afIdx = aSlice * std::size_t(nFreqTrials) + fSlice;
        if (margin > bestMarginPerIAIF[afIdx]) bestMarginPerIAIF[afIdx] = margin;
        const double tieTol = 1e-12 * std::max(1.0, bestMargin);
        const bool strictlyBetter = !res.valid || (margin > bestMargin + tieTol);
        const bool tiePreferCloserToZero = res.valid &&
          (std::abs(margin - bestMargin) <= tieTol) &&
          (std::abs(iA) < std::abs(bestChosenIA) ||
           (std::abs(iA) == std::abs(bestChosenIA) && std::abs(tp.iF) < std::abs(bestChosenIF)));
        if (strictlyBetter || tiePreferCloserToZero) {
          bestMargin = margin;
          bestChosenIA = iA;
          bestChosenIF = tp.iF;
          res.valid = true;
          res.usedCrossLaneCoherent = true;
          res.activeLanes = uint32_t(nValid);
          res.effectiveSegments = effectiveSegments;
          res.weightedStatistic = stat;
          res.cfarThreshold = thr;
          res.detected = stat > thr;
          res.equivalentSnrDb = (eqSnrLin > 0.0) ? 10.0 * std::log10(eqSnrLin) : -99.0;
          res.bestDueState = dueHyp;

          res.laneIds.clear();
          res.laneWeights.clear();
          res.laneTrainingCells.clear();
          res.lanes.clear();
          bestLaneIndices.clear();
          res.laneIds.reserve(nValid);
          res.laneWeights.reserve(nValid);
          res.laneTrainingCells.reserve(nValid);
          res.lanes.reserve(nValid);
          double cohSum = 0.0;
          uint32_t combinedAgeMask = 0u;
          for (std::size_t vk = 0; vk < nValid; ++vk) {
            const std::size_t li = cutLaneIndices[vk];
            const std::size_t laneColBase = (tIdx * nLanes + li) * totalCols;
            const auto& lane = lanes_[cutPreps[vk]->laneIdx];
            LaneCoherentSample ls;
            ls.laneId = lane.laneId;
            ls.frequencyHz = lane.frequencyHz;
            ls.coherentSum = uCut[vk][firstActiveSeg];
            double lp = 0.0;
            uint32_t usedFrames = 0u;
            uint32_t laneAgeMask = 0u;
            for (uint32_t s = 0; s < S; ++s) {
              if (!segActiveAll[s]) continue;
              lp += std::norm(uCut[vk][s]);
              usedFrames += cutPreps[vk]->segActiveCount[s];
              for (uint32_t l = 0; l < L; ++l) {
                const uint32_t age = s * L + l;
                if (cutPreps[vk]->frameActive[age]) laneAgeMask |= (1u << age);
              }
            }
            combinedAgeMask |= laneAgeMask;
            ls.power = lp * invEffSegs;
            double lnSum = 0.0;
            for (uint32_t m = 0; m < trainCount; ++m) {
              const std::complex<double>* uCol = trialSegU.data() + (laneColBase + validTrainCols[m]) * S;
              double nbp = 0.0;
              for (uint32_t s = 0; s < S; ++s) {
                if (!segActiveAll[s]) continue;
                nbp += std::norm(uCol[s]);
              }
              lnSum += nbp * invEffSegs;
            }
            ls.noiseEstimate = lnSum / double(trainCount);
            ls.snrLinear = (ls.noiseEstimate > 0.0) ? (ls.power / ls.noiseEstimate) : 0.0;
            ls.noncoherentPower = (usedFrames > 0u) ? (cutLaneInPow[vk] / double(usedFrames)) : 0.0;
            ls.noncoherentSnrLinear = ls.snrLinear;
            ls.temporalCoherence = cutLaneCoh[vk];
            ls.trainingCount = trainCount;
            ls.activeFrames = usedFrames;
            ls.effectiveSegments = effectiveSegments;
            ls.contributingAgeMask = laneAgeMask;
            ls.perSegmentStudentized = perSegStud;
            ls.valid = std::isfinite(ls.snrLinear);
            cohSum += cutLaneCoh[vk];
            res.laneIds.push_back(ls.laneId);
            res.laneWeights.push_back(cutPreps[vk]->weight);
            res.laneTrainingCells.push_back(trainCount);
            res.lanes.push_back(std::move(ls));
            bestLaneIndices.push_back(cutPreps[vk]->laneIdx);
          }
          res.meanSegmentCoherence = cohSum / double(nValid);

          // Propagate actual contributing masks & sequences (newest-first, zero fabricated indices):
          const auto& refHist = history_[cutPreps.front()->laneIdx];
          populateContributingSupport(refHist, totalDepth, combinedAgeMask,
            res.hasAgeZeroSupport, res.contributingAgeMask,
            res.contributingSequences, res.contributingDepth);

          // Separate residual vs absolute Doppler rate in fixed group reference carrier units:
          const double bestRefRateHzS = -(refFreq / kSpeedOfLightKmS) * dueHyp.rangeAccelKmS2;
          res.residualDopplerRateHzS = bestRefRateHzS - priorRefRateHzS;
          res.absoluteDopplerRateHzS = bestRefRateHzS;
        }
      }
    }
    if (res.valid) {
      bool chirpFitNonFlat = true;
      double runnerUpMargin = -1.0;
      if (aHalf > 0) {
        double minSliceMargin = std::numeric_limits<double>::infinity();
        uint32_t validSlices = 0u;
        const std::size_t bestASlice = std::size_t(bestChosenIA + aHalf);
        const std::size_t bestFSlice = std::size_t(bestChosenIF + fHalf);
        for (uint32_t k = 0; k < nAccelTrials; ++k) {
          if (bestMarginPerIA[k] >= 0.0) {
            minSliceMargin = std::min(minSliceMargin, bestMarginPerIA[k]);
            ++validSlices;
          }
          if (k != bestASlice) {
            if (bestMarginPerIA[k] > runnerUpMargin) runnerUpMargin = bestMarginPerIA[k];
            const double mAtIF = bestMarginPerIAIF[std::size_t(k) * std::size_t(nFreqTrials) + bestFSlice];
            if (mAtIF > runnerUpMargin) runnerUpMargin = mAtIF;
          }
        }
        const double zeroAMargin = bestMarginPerIA[std::size_t(aHalf)];
        const double tol = 1e-5 * std::max(1.0, bestMargin);
        const bool hasSpread = (validSlices >= 2u) && ((bestMargin - minSliceMargin) > tol);
        const bool improvesIfNonZero = (bestChosenIA == 0) ||
          (zeroAMargin < 0.0) || (bestMargin > zeroAMargin + tol);
        chirpFitNonFlat = hasSpread && improvesIfNonZero;
      }
      std::vector<LaneFisherSupport> evalLaneSupports;
      evalLaneSupports.reserve(res.lanes.size());
      const uint32_t segLen = std::max<uint32_t>(1u, prior.segmentDepth);
      for (std::size_t j = 0; j < res.lanes.size() && j < bestLaneIndices.size(); ++j) {
        const std::size_t lIdx = bestLaneIndices[j];
        const auto& lHist = history_[lIdx];
        const uint32_t maxAge = std::min<uint32_t>(totalDepth, uint32_t(lHist.size()));
        const uint32_t mask = res.lanes[j].contributingAgeMask;
        LaneFisherSupport sup;
        sup.frequencyHz = res.lanes[j].frequencyHz;
        sup.weight = (j < res.laneWeights.size()) ? res.laneWeights[j] : 1.0;
        sup.activeTimesSec.reserve(maxAge);
        sup.segmentIds.reserve(maxAge);
        for (uint32_t age = 0; age < maxAge; ++age) {
          if ((mask & (1u << age)) == 0u) continue;
          const double tRel = (lHist[age].captureSampleRateHz > 0u)
            ? (-double(lHist[0].firstSample - lHist[age].firstSample) /
               double(lHist[age].captureSampleRateHz))
            : -double(age);
          sup.activeTimesSec.push_back(tRel);
          sup.segmentIds.push_back(age / segLen);
        }
        evalLaneSupports.push_back(std::move(sup));
      }
      classifyRateProvenance(prior, evalLaneSupports, lanes_.front().frequencyHz,
        aHalf, bestChosenIA, chirpFitNonFlat, bestMargin, runnerUpMargin,
        res.rateProvenance, res.rateIdentifiable);
    }
    return res;
  }

  // Measured-prior multi-illuminator causal continuation (Step B: PINNED DISJOINT EVALUATION).
  // Enforces strict sample disjointness (oldest.firstSample >= prior.frozenEndSample), evaluates
  // the causally transported physical hypothesis (plus optional Bonferroni-penalized residual
  // frequency/chirp offsets centered at the actual active evaluation midpoint) across the
  // prior-selected active lane subset with causal prior-frozen weights, and applies the exact
  // mixed-segment weighted F(2*S_k, 2*M_k*S_k) sum threshold (or exact per-segment studentized
  // Lomax sum when config_.perSegmentStudentized is true).
  // Automatically dispatches to evaluateMultiLaneCrossCoherentContinuation when
  // prior.crossLaneCoherent is true (and falls back cleanly to single-lane if < 2 active lanes).
  MultiLaneContinuationResult evaluateMultiLaneContinuation(
    const MultiLaneContinuationPrior& prior,
    bool enforceDueSequence = true) const
  {
    if (prior.crossLaneCoherent) {
      return evaluateMultiLaneCrossCoherentContinuation(prior, enforceDueSequence);
    }
    MultiLaneContinuationResult res;
    res.segments = prior.segments;
    res.segmentDepth = prior.segmentDepth;
    res.bestDueState = prior.pinnedDueState;
    res.transportedDueState = prior.pinnedDueState;
    const SegmentSpec spec{prior.segments, prior.segmentDepth};
    const uint32_t totalDepth = spec.totalDepth();
    if (!prior.valid || !spec.valid() || history_.empty() || history_.front().empty())
      return res;

    const auto& newest = history_.front().front();
    if (newest.captureEpoch != prior.captureEpoch ||
        newest.captureSampleRateHz != prior.captureSampleRateHz)
      return res;
    if (enforceDueSequence && prior.dueSequence > 0 && newest.sequence != prior.dueSequence)
      return res;

    struct ResolvedContinuationLane
    {
      std::size_t laneIdx = 0;
      double weight = 1.0;
      std::string frozenCond;
    };
    std::vector<ResolvedContinuationLane> resolvedLanes;
    resolvedLanes.reserve(prior.activeLaneIds.size());
    for (std::size_t i = 0; i < prior.activeLaneIds.size() && i < prior.priorLaneWeights.size(); ++i) {
      const auto it = std::find_if(lanes_.begin(), lanes_.end(),
        [&](const LaneDescriptor& d) { return d.laneId == prior.activeLaneIds[i]; });
      if (it == lanes_.end()) continue;
      const std::size_t laneIdx = std::size_t(it - lanes_.begin());
      const std::string frozenCond = (i < prior.frozenConditioningIdentities.size())
        ? prior.frozenConditioningIdentities[i]
        : std::string{};
      if (!frozenCond.empty()) {
        const bool resetAfterFreeze =
          (lastConditioningResetEpoch_[laneIdx] == prior.captureEpoch &&
           lastConditioningResetSequence_[laneIdx] > prior.frozenSequence);
        const bool currentMismatch =
          (!lastConditioningIdentity_[laneIdx].empty() &&
           lastConditioningIdentity_[laneIdx] != frozenCond);
        const std::size_t checkCount = std::min<std::size_t>(history_[laneIdx].size(), totalDepth);
        bool windowAbort = false;
        if (config_.censorDegradedCpis) {
          uint32_t matchingFrames = 0u;
          for (std::size_t age = 0; age < checkCount; ++age) {
            const auto& cid = history_[laneIdx][age].referenceConditioningIdentity;
            const std::string_view normCid = cid.empty() ? std::string_view("unknown") : std::string_view(cid);
            if (normCid == frozenCond) ++matchingFrames;
          }
          const uint32_t minMatching = std::max<uint32_t>(1u, (uint32_t(checkCount) + 1u) / 2u);
          windowAbort = (checkCount > 0u) && (matchingFrames < minMatching);
        } else {
          for (std::size_t age = 0; age < checkCount; ++age) {
            const auto& cid = history_[laneIdx][age].referenceConditioningIdentity;
            const std::string_view normCid = cid.empty() ? std::string_view("unknown") : std::string_view(cid);
            if (normCid != frozenCond) {
              windowAbort = true;
              break;
            }
          }
        }
        if (resetAfterFreeze || currentMismatch || windowAbort) {
          res.valid = false;
          res.detected = false;
          res.cancelledReason = "causal_conditioning_identity_changed";
          return res;
        }
      }
      const double w = prior.priorLaneWeights[i];
      if (!std::isfinite(w) || !(w > 0.0)) continue;
      resolvedLanes.push_back({laneIdx, w, frozenCond});
    }
    if (resolvedLanes.empty()) return res;

    for (const auto& rl : resolvedLanes) {
      if (history_[rl.laneIdx].size() < totalDepth)
        return res;
      // Enforce strict causal non-overlap with the frozen prior window!
      if (history_[rl.laneIdx][totalDepth - 1].firstSample < prior.frozenEndSample) {
        res.causalDisjoint = false;
        return res;
      }
    }
    res.causalDisjoint = true;

    const auto& evalNewest = history_[resolvedLanes.front().laneIdx].front();
    KinematicHypothesis dueBase = prior.pinnedDueState;
    if (prior.expectedDueFirstSample > 0u && prior.expectedHopSamples > 0u) {
      if (evalNewest.firstSample < prior.frozenFirstSample || prior.captureSampleRateHz == 0u)
        return res;
      const uint64_t actualSpanSamples = evalNewest.firstSample - prior.frozenFirstSample;
      const uint64_t expectedSpan = (prior.expectedDueFirstSample > prior.frozenFirstSample)
        ? (prior.expectedDueFirstSample - prior.frozenFirstSample) : 0u;
      const uint64_t maxGapCpis = config_.allowSparseGaps ? uint64_t(config_.maxAllowedGapCpis) : 0u;
      const uint64_t maxAllowedSpan = expectedSpan + maxGapCpis * prior.expectedHopSamples;
      if (actualSpanSamples > maxAllowedSpan) {
        res.valid = false;
        res.detected = false;
        res.cancelledReason = "due_window_gap_exceeded";
        return res;
      }
      const double dtActual = double(actualSpanSamples) / double(prior.captureSampleRateHz);
      if (!std::isfinite(dtActual) || dtActual < 0.0) return res;
      const double accelDue = (prior.endpointModel == 1u) ? prior.frozenState.rangeAccelKmS2 : 0.0;
      dueBase.excessKm = prior.frozenState.excessKm +
                         prior.frozenState.rangeRateKmS * dtActual +
                         0.5 * accelDue * dtActual * dtActual;
      dueBase.rangeRateKmS = prior.frozenState.rangeRateKmS + accelDue * dtActual;
      dueBase.rangeAccelKmS2 = accelDue;
    }
    res.transportedDueState = dueBase;
    res.bestDueState = dueBase;

    const bool doFreqSearch = (prior.residualFreqHalfSteps > 0u &&
                               prior.residualFreqStepHz > 0.0 &&
                               std::isfinite(prior.residualFreqStepHz));
    const int fHalf = doFreqSearch ? int(std::min<uint32_t>(prior.residualFreqHalfSteps, 32u)) : 0;
    const bool doAccelSearch = (prior.residualAccelHalfSteps > 0u &&
                                prior.residualAccelStepHzS > 0.0 &&
                                std::isfinite(prior.residualAccelStepHzS));
    const int aHalf = doAccelSearch ? int(std::min<uint32_t>(prior.residualAccelHalfSteps, 16u)) : 0;
    const uint32_t nFreqTrials = uint32_t(2 * fHalf + 1);
    const uint32_t nAccelTrials = uint32_t(2 * aHalf + 1);
    const uint32_t totalTrials = nFreqTrials * nAccelTrials;
    // Provably valid Bonferroni union bound under arbitrary correlation across (df, da) offsets;
    // NEVER clamp alpha upward!
    const double evalPfa = safeBonferroniPfa(prior.tokenPfa, totalTrials);
    res.evaluatedFreqTrials = nFreqTrials;
    res.evaluatedAccelTrials = nAccelTrials;
    res.evaluatedTotalTrials = totalTrials;
    res.trialPfa = evalPfa;
    if (!(evalPfa > 0.0)) {
      res.valid = false;
      res.detected = false;
      res.cfarThreshold = std::numeric_limits<double>::infinity();
      res.cancelledReason = "unrepresentable_pfa";
      return res;
    }

    // Always use the fixed group reference carrier lanes_[0] for residual search units
    // and tracker Doppler-rate conversions, even when lane 0 is dropped/inactive!
    const double refFreq = double(lanes_.front().frequencyHz);
    const double kmSPerHz = kSpeedOfLightKmS / refFreq;
    const double priorRefRateHzS = -(refFreq / kSpeedOfLightKmS) * dueBase.rangeAccelKmS2;

    // Center residual chirp search around actual midpoint of active evaluation frame timestamps.
    double halfEvalSpanSec = 0.0;
    {
      bool anyAct = false;
      double tOldestAct = 0.0;
      double tNewestAct = -std::numeric_limits<double>::infinity();
      for (const auto& rl : resolvedLanes) {
        const auto& h = history_[rl.laneIdx];
        for (uint32_t age = 0; age < totalDepth; ++age) {
          if (!isFrameActive(h[age], rl.frozenCond)) continue;
          const double tRel = (h[age].captureSampleRateHz > 0u)
            ? (-double(h[0].firstSample - h[age].firstSample) / double(h[age].captureSampleRateHz))
            : 0.0;
          if (!anyAct) {
            tOldestAct = tRel;
            tNewestAct = tRel;
            anyAct = true;
          } else {
            tOldestAct = std::min(tOldestAct, tRel);
            tNewestAct = std::max(tNewestAct, tRel);
          }
        }
      }
      if (anyAct) {
        halfEvalSpanSec = -0.5 * (tOldestAct + tNewestAct);
      }
    }

    double bestMargin = -1.0;
    int bestChosenIA = 0;
    int bestChosenIF = 0;
    std::vector<std::size_t> bestLaneIndices;
    std::vector<double> bestMarginPerIA(nAccelTrials, -1.0);
    std::vector<double> bestMarginPerIAIF(std::size_t(nAccelTrials) * std::size_t(nFreqTrials), -1.0);
    std::vector<uint32_t> activeTrain;
    std::vector<double> activeWeights;
    std::vector<uint32_t> thrTrain;
    std::vector<double> thrWeights;
    std::vector<uint32_t> thrSegments;
    std::vector<std::string> trialLaneIds;
    std::vector<LaneCoherentSample> trialLanes;
    std::vector<std::size_t> trialLaneIndices;
    LocalThresholdMemo thrMemo;
    activeTrain.reserve(resolvedLanes.size());
    activeWeights.reserve(resolvedLanes.size());
    thrTrain.reserve(resolvedLanes.size() * kMaximumDepth);
    thrWeights.reserve(resolvedLanes.size() * kMaximumDepth);
    thrSegments.reserve(resolvedLanes.size() * kMaximumDepth);
    trialLaneIds.reserve(resolvedLanes.size());
    trialLanes.reserve(resolvedLanes.size());
    trialLaneIndices.reserve(resolvedLanes.size());
    bestLaneIndices.reserve(resolvedLanes.size());

    std::vector<KinematicHypothesis> trialHyps;
    std::vector<int> trialIA;
    std::vector<int> trialIF;
    trialHyps.reserve(totalTrials);
    trialIA.reserve(totalTrials);
    trialIF.reserve(totalTrials);
    for (int iA = -aHalf; iA <= aHalf; ++iA) {
      const double daHzS = (iA != 0) ? (double(iA) * prior.residualAccelStepHzS) : 0.0;
      const double daKmS2 = -daHzS * kmSPerHz;
      for (int iF = -fHalf; iF <= fHalf; ++iF) {
        KinematicHypothesis dueHyp = dueBase;
        if (iA != 0) {
          dueHyp.rangeAccelKmS2 += daKmS2;
          // Actual active-midpoint centering keeps (df, da) decoupled over the real evaluation window.
          dueHyp.rangeRateKmS += daKmS2 * halfEvalSpanSec;
        }
        if (iF != 0) {
          dueHyp.rangeRateKmS -= double(iF) * prior.residualFreqStepHz * kmSPerHz;
        }
        trialHyps.push_back(dueHyp);
        trialIA.push_back(iA);
        trialIF.push_back(iF);
      }
    }

    // Batch all (iA, iF) trials per lane so each (lane, age) CAF map is scanned ONCE!
    std::vector<std::vector<LaneCoherentSample>> laneTrialSamples(resolvedLanes.size());
    for (std::size_t li = 0; li < resolvedLanes.size(); ++li) {
      const auto& rl = resolvedLanes[li];
      if (trialHyps.size() > 1u && prior.segments > 1u) {
        laneTrialSamples[li] = evaluateLaneSegmentedTrajectoriesBatch(
          rl.laneIdx, trialHyps, prior.segments, prior.segmentDepth,
          /*enforceSourceDomain=*/true, rl.frozenCond);
      } else {
        laneTrialSamples[li].resize(trialHyps.size());
        for (std::size_t t = 0; t < trialHyps.size(); ++t) {
          laneTrialSamples[li][t] = evaluateLaneSegmentedTrajectory(
            rl.laneIdx, trialHyps[t], prior.segments, prior.segmentDepth,
            /*enforceSourceDomain=*/true, rl.frozenCond);
        }
      }
    }

    for (std::size_t tIdx = 0; tIdx < trialHyps.size(); ++tIdx) {
      const int iA = trialIA[tIdx];
      const int iF = trialIF[tIdx];
      const KinematicHypothesis& dueHyp = trialHyps[tIdx];
      {
        activeTrain.clear();
        activeWeights.clear();
        thrTrain.clear();
        thrWeights.clear();
        thrSegments.clear();
        trialLaneIds.clear();
        trialLanes.clear();
        trialLaneIndices.clear();
        double weightedSum = 0.0;
        double cohSum = 0.0;
        double eqWeightDenom = 0.0;
        uint32_t effSegments = prior.segments;
        bool haveEffSegs = false;
        uint32_t combinedAgeMask = 0u;
        std::size_t firstValidLaneIdx = 0u;
        bool haveFirstValidLane = false;

        for (std::size_t li = 0; li < resolvedLanes.size(); ++li) {
          const auto& rl = resolvedLanes[li];
          auto sample = std::move(laneTrialSamples[li][tIdx]);
          if (!sample.valid || sample.trainingCount < 2 || sample.effectiveSegments == 0u) continue;

          if (!haveFirstValidLane) {
            firstValidLaneIdx = rl.laneIdx;
            haveFirstValidLane = true;
          }
          effSegments = haveEffSegs
            ? std::min(effSegments, sample.effectiveSegments)
            : sample.effectiveSegments;
          haveEffSegs = true;
          weightedSum += rl.weight * sample.snrLinear;
          cohSum += sample.temporalCoherence;
          combinedAgeMask |= sample.contributingAgeMask;
          activeTrain.push_back(sample.trainingCount);
          activeWeights.push_back(rl.weight);
          if (sample.perSegmentStudentized) {
            for (uint32_t s = 0; s < sample.effectiveSegments; ++s) {
              thrTrain.push_back(sample.trainingCount);
              thrWeights.push_back(rl.weight);
              thrSegments.push_back(1u);
            }
            eqWeightDenom += rl.weight * double(sample.effectiveSegments);
          } else {
            thrTrain.push_back(sample.trainingCount);
            thrWeights.push_back(rl.weight);
            thrSegments.push_back(sample.effectiveSegments);
            eqWeightDenom += rl.weight;
          }
          trialLaneIds.push_back(sample.laneId);
          trialLanes.push_back(std::move(sample));
          trialLaneIndices.push_back(rl.laneIdx);
        }
        if (activeTrain.empty() || !haveEffSegs || thrTrain.empty()) continue;

        const double thr = thrMemo.lookup(evalPfa, thrTrain, thrWeights, thrSegments);
        if (!(thr > 0.0) || !std::isfinite(thr)) continue;

        const double margin = weightedSum / thr;
        const std::size_t aSlice = std::size_t(iA + aHalf);
        const std::size_t fSlice = std::size_t(iF + fHalf);
        if (margin > bestMarginPerIA[aSlice]) bestMarginPerIA[aSlice] = margin;
        const std::size_t afIdx = aSlice * std::size_t(nFreqTrials) + fSlice;
        if (margin > bestMarginPerIAIF[afIdx]) bestMarginPerIAIF[afIdx] = margin;
        const double tieTol = 1e-12 * std::max(1.0, bestMargin);
        const bool strictlyBetter = !res.valid || (margin > bestMargin + tieTol);
        const bool tiePreferCloserToZero = res.valid &&
          (std::abs(margin - bestMargin) <= tieTol) &&
          (std::abs(iA) < std::abs(bestChosenIA) ||
           (std::abs(iA) == std::abs(bestChosenIA) && std::abs(iF) < std::abs(bestChosenIF)));
        if (strictlyBetter || tiePreferCloserToZero) {
          bestMargin = margin;
          bestChosenIA = iA;
          bestChosenIF = iF;
          res.valid = true;
          res.activeLanes = uint32_t(activeTrain.size());
          res.effectiveSegments = effSegments;
          res.weightedStatistic = weightedSum;
          res.cfarThreshold = thr;
          res.detected = weightedSum > thr;
          res.meanSegmentCoherence = cohSum / double(activeTrain.size());
          res.bestDueState = dueHyp;
          res.laneIds = trialLaneIds;
          res.laneTrainingCells = activeTrain;
          res.laneWeights = activeWeights;
          res.lanes = trialLanes;
          bestLaneIndices = trialLaneIndices;
          res.equivalentSnrDb = (eqWeightDenom > 0.0 && weightedSum > 0.0)
            ? 10.0 * std::log10(weightedSum / eqWeightDenom) : -99.0;

          // Keep union mask strictly for evidence lineage (contributingAgeMask / contributingSequences);
          // Fisher phase rank below uses independent per-(lane, segment) masks!
          const auto& refHist = history_[firstValidLaneIdx];
          populateContributingSupport(refHist, totalDepth, combinedAgeMask,
            res.hasAgeZeroSupport, res.contributingAgeMask,
            res.contributingSequences, res.contributingDepth);

          const double bestRefRateHzS = -(refFreq / kSpeedOfLightKmS) * dueHyp.rangeAccelKmS2;
          res.residualDopplerRateHzS = bestRefRateHzS - priorRefRateHzS;
          res.absoluteDopplerRateHzS = bestRefRateHzS;
        }
      }
    }
    if (res.valid) {
      bool chirpFitNonFlat = true;
      double runnerUpMargin = -1.0;
      if (aHalf > 0) {
        double minSliceMargin = std::numeric_limits<double>::infinity();
        uint32_t validSlices = 0u;
        const std::size_t bestASlice = std::size_t(bestChosenIA + aHalf);
        const std::size_t bestFSlice = std::size_t(bestChosenIF + fHalf);
        for (uint32_t k = 0; k < nAccelTrials; ++k) {
          if (bestMarginPerIA[k] >= 0.0) {
            minSliceMargin = std::min(minSliceMargin, bestMarginPerIA[k]);
            ++validSlices;
          }
          if (k != bestASlice) {
            if (bestMarginPerIA[k] > runnerUpMargin) runnerUpMargin = bestMarginPerIA[k];
            const double mAtIF = bestMarginPerIAIF[std::size_t(k) * std::size_t(nFreqTrials) + bestFSlice];
            if (mAtIF > runnerUpMargin) runnerUpMargin = mAtIF;
          }
        }
        const double zeroAMargin = bestMarginPerIA[std::size_t(aHalf)];
        const double tol = 1e-5 * std::max(1.0, bestMargin);
        const bool hasSpread = (validSlices >= 2u) && ((bestMargin - minSliceMargin) > tol);
        const bool improvesIfNonZero = (bestChosenIA == 0) ||
          (zeroAMargin < 0.0) || (bestMargin > zeroAMargin + tol);
        chirpFitNonFlat = hasSpread && improvesIfNonZero;
      }
      std::vector<LaneFisherSupport> evalLaneSupports;
      evalLaneSupports.reserve(res.lanes.size());
      const uint32_t segLen = std::max<uint32_t>(1u, prior.segmentDepth);
      for (std::size_t j = 0; j < res.lanes.size() && j < bestLaneIndices.size(); ++j) {
        const std::size_t lIdx = bestLaneIndices[j];
        const auto& lHist = history_[lIdx];
        const uint32_t maxAge = std::min<uint32_t>(totalDepth, uint32_t(lHist.size()));
        const uint32_t mask = res.lanes[j].contributingAgeMask;
        LaneFisherSupport sup;
        sup.frequencyHz = res.lanes[j].frequencyHz;
        sup.weight = (j < res.laneWeights.size()) ? res.laneWeights[j] : 1.0;
        sup.activeTimesSec.reserve(maxAge);
        sup.segmentIds.reserve(maxAge);
        for (uint32_t age = 0; age < maxAge; ++age) {
          if ((mask & (1u << age)) == 0u) continue;
          const double tRel = (lHist[age].captureSampleRateHz > 0u)
            ? (-double(lHist[0].firstSample - lHist[age].firstSample) /
               double(lHist[age].captureSampleRateHz))
            : -double(age);
          sup.activeTimesSec.push_back(tRel);
          sup.segmentIds.push_back(age / segLen);
        }
        evalLaneSupports.push_back(std::move(sup));
      }
      classifyRateProvenance(prior, evalLaneSupports, lanes_.front().frequencyHz,
        aHalf, bestChosenIA, chirpFitNonFlat, bestMargin, runnerUpMargin,
        res.rateProvenance, res.rateIdentifiable);
    }
    return res;
  }

  // Exact Bonferroni 2-branch union evaluator: runs `prior` (e.g. 4x2_fsearch) at 0.5*tokenPfa
  // AND its pure-noncoherent counterpart (totalDepth x 1) at 0.5*tokenPfa, returning the
  // higher-margin branch while strictly guaranteeing P(FA_1 union FA_2) <= tokenPfa.
  MultiLaneContinuationResult evaluateMultiLaneContinuationUnionWithNoncoherent(
    const MultiLaneContinuationPrior& prior,
    bool enforceDueSequence = true) const
  {
    const double halfPfa = safeBonferroniPfa(prior.tokenPfa, 2u);
    if (!(halfPfa > 0.0)) {
      MultiLaneContinuationResult invalid;
      invalid.segments = prior.segments;
      invalid.segmentDepth = prior.segmentDepth;
      invalid.bestDueState = prior.pinnedDueState;
      invalid.transportedDueState = prior.pinnedDueState;
      invalid.cfarThreshold = std::numeric_limits<double>::infinity();
      invalid.cancelledReason = "unrepresentable_pfa";
      return invalid;
    }
    MultiLaneContinuationPrior pPrimary = prior;
    pPrimary.tokenPfa = halfPfa;
    auto rPrimary = evaluateMultiLaneContinuation(pPrimary, enforceDueSequence);

    MultiLaneContinuationPrior pNoncoh = prior;
    pNoncoh.segments = prior.segments * prior.segmentDepth;
    pNoncoh.segmentDepth = 1u;
    pNoncoh.totalDepth = pNoncoh.segments;
    pNoncoh.residualFreqHalfSteps = 0u;
    pNoncoh.residualFreqStepHz = 0.0;
    pNoncoh.residualAccelHalfSteps = 0u;
    pNoncoh.residualAccelStepHzS = 0.0;
    pNoncoh.crossLaneCoherent = false;
    pNoncoh.crossLanePhaseSteps = 1u;
    pNoncoh.tokenPfa = halfPfa;
    auto rNoncoh = evaluateMultiLaneContinuation(pNoncoh, enforceDueSequence);

    if (!rPrimary.valid && !rNoncoh.valid) {
      return !rPrimary.cancelledReason.empty() ? rPrimary : rNoncoh;
    }
    if (!rPrimary.valid) return rNoncoh;
    if (!rNoncoh.valid) return rPrimary;
    if (rPrimary.detected != rNoncoh.detected) {
      return rPrimary.detected ? rPrimary : rNoncoh;
    }
    const double mPrimary = (rPrimary.cfarThreshold > 0.0)
      ? (rPrimary.weightedStatistic / rPrimary.cfarThreshold) : -1.0;
    const double mNoncoh = (rNoncoh.cfarThreshold > 0.0)
      ? (rNoncoh.weightedStatistic / rNoncoh.cfarThreshold) : -1.0;
    return (mNoncoh > mPrimary) ? rNoncoh : rPrimary;
  }

  // Bounded cued search-gate evaluator for cross-tower 3D cueing (or any coarse prior).
  // Enforces strict causal sample disjointness (oldest.firstSample >= frozenEndSample),
  // applies the provably valid Bonferroni union bound across every searched hypothesis
  // (cellPfa = gateFamilyPfa / totalSearchedHypotheses, valid under arbitrary cell-to-cell
  // correlation), evaluates hybrid segmented trajectories (e.g. 4x2, 2x4, 1x8, 8x1) over
  // the bounded (delay, Doppler) grid, and returns the highest-margin cell against the
  // exact weighted F(2*S, 2*M_k*S) threshold.
  CuedGateResult evaluateCuedSearchGate(
    const KinematicHypothesis& centerDueHyp,
    uint64_t frozenEndSample,
    const CuedGateConfig& gateCfg,
    bool enforceSourceDomain = true) const
  {
    CuedGateResult res;
    const SegmentSpec spec{gateCfg.segments, gateCfg.segmentDepth};
    const uint32_t totalDepth = spec.totalDepth();
    if (!spec.valid() || history_.empty() || history_[0].size() < totalDepth)
      return res;
    if (!(gateCfg.gateFamilyPfa > 0.0) || !(gateCfg.gateFamilyPfa < 1.0) ||
        !std::isfinite(gateCfg.gateFamilyPfa) ||
        !(gateCfg.gateDelayHalfKm >= 0.0) || !std::isfinite(gateCfg.gateDelayHalfKm) ||
        !(gateCfg.gateDopplerHalfHz >= 0.0) || !std::isfinite(gateCfg.gateDopplerHalfHz) ||
        !(gateCfg.delayStepKm > 0.0) || !std::isfinite(gateCfg.delayStepKm) ||
        !(gateCfg.dopplerStepHz > 0.0) || !std::isfinite(gateCfg.dopplerStepHz))
      return res;

    // Strict causal sample disjointness check against the cue freeze window.
    if (history_[0][totalDepth - 1].firstSample < frozenEndSample) {
      res.causalDisjoint = false;
      return res;
    }
    res.causalDisjoint = true;

    // Resolve active lane indices and weights (default: all lanes with weight 1.0).
    std::vector<std::size_t> activeLanes;
    std::vector<double> activeWeights;
    if (gateCfg.activeLaneIndices.empty()) {
      activeLanes.reserve(lanes_.size());
      activeWeights.reserve(lanes_.size());
      for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
        if (history_[idx].size() < totalDepth) continue;
        const double w = (idx < gateCfg.laneWeights.size() &&
                          std::isfinite(gateCfg.laneWeights[idx]) &&
                          gateCfg.laneWeights[idx] > 0.0)
          ? gateCfg.laneWeights[idx] : 1.0;
        activeLanes.push_back(idx);
        activeWeights.push_back(w);
      }
    } else {
      activeLanes.reserve(gateCfg.activeLaneIndices.size());
      activeWeights.reserve(gateCfg.activeLaneIndices.size());
      for (std::size_t i = 0; i < gateCfg.activeLaneIndices.size(); ++i) {
        const std::size_t idx = gateCfg.activeLaneIndices[i];
        if (idx >= lanes_.size() || history_[idx].size() < totalDepth) continue;
        const double w = (i < gateCfg.laneWeights.size() &&
                          std::isfinite(gateCfg.laneWeights[i]) &&
                          gateCfg.laneWeights[i] > 0.0)
          ? gateCfg.laneWeights[i] : 1.0;
        activeLanes.push_back(idx);
        activeWeights.push_back(w);
      }
    }
    if (activeLanes.empty()) return res;

    const int delayHalfSteps = (gateCfg.gateDelayHalfKm > 0.0)
      ? std::max(0, int(std::ceil(gateCfg.gateDelayHalfKm / gateCfg.delayStepKm - 1e-12)))
      : 0;
    const int dopHalfSteps = (gateCfg.gateDopplerHalfHz > 0.0)
      ? std::max(0, int(std::ceil(gateCfg.gateDopplerHalfHz / gateCfg.dopplerStepHz - 1e-12)))
      : 0;
    const uint64_t nDelay = uint64_t(2 * delayHalfSteps + 1);
    const uint64_t gridCells = cuedGateCellCount(
      gateCfg.gateDelayHalfKm, gateCfg.gateDopplerHalfHz,
      gateCfg.delayStepKm, gateCfg.dopplerStepHz,
      gateCfg.corrDelayDoppler, gateCfg.useMahalanobisEllipse);
    const uint64_t totalTrials = (gateCfg.totalSearchedHypotheses > 0)
      ? std::max<uint64_t>(gridCells, gateCfg.totalSearchedHypotheses)
      : std::max<uint64_t>(1u, uint64_t(std::max<uint32_t>(1u, gateCfg.plannedCueCount)) * gridCells);

    // Bonferroni union bound: provably valid upper bound under arbitrary dependence;
    // NEVER clamp alpha upward!
    const double cellPfa = safeBonferroniPfa(gateCfg.gateFamilyPfa, totalTrials);
    res.cellPfa = cellPfa;
    if (!(cellPfa > 0.0)) {
      res.valid = false;
      res.detected = false;
      res.threshold = std::numeric_limits<double>::infinity();
      return res;
    }

    // Always use the fixed group reference carrier lanes_[0] for Doppler gate units.
    const double refFreqHz = double(lanes_.front().frequencyHz);
    const double kmSPerHz = kSpeedOfLightKmS / refFreqHz;

    double bestRatio = -1.0;
    std::vector<uint32_t> cellTrain;
    std::vector<double> cellWeights;
    std::vector<uint32_t> cellSegments;
    std::vector<std::string> cellLaneIds;
    cellTrain.reserve(activeLanes.size() * kMaximumDepth);
    cellWeights.reserve(activeLanes.size() * kMaximumDepth);
    cellSegments.reserve(activeLanes.size() * kMaximumDepth);
    cellLaneIds.reserve(activeLanes.size());

    std::vector<double> allDelayOffsetsKm;
    allDelayOffsetsKm.reserve(std::size_t(nDelay));
    for (int iDel = -delayHalfSteps; iDel <= delayHalfSteps; ++iDel) {
      allDelayOffsetsKm.push_back(double(iDel) * gateCfg.delayStepKm);
    }
    std::vector<double> rowDelayOffsetsKm;
    rowDelayOffsetsKm.reserve(std::size_t(nDelay));
    std::vector<std::vector<LaneCoherentSample>> laneDelaySamples(activeLanes.size());
    LocalThresholdMemo thrMemo;

    for (int iDop = -dopHalfSteps; iDop <= dopHalfSteps; ++iDop) {
      const double dDopHz = double(iDop) * gateCfg.dopplerStepHz;
      const std::vector<double>* activeDelays = &allDelayOffsetsKm;
      if (gateCfg.useMahalanobisEllipse) {
        rowDelayOffsetsKm.clear();
        for (const double dDelKm : allDelayOffsetsKm) {
          if (cuedGateCellInEllipse(dDelKm, dDopHz, gateCfg.gateDelayHalfKm,
                                    gateCfg.gateDopplerHalfHz, gateCfg.corrDelayDoppler,
                                    gateCfg.delayStepKm, gateCfg.dopplerStepHz)) {
            rowDelayOffsetsKm.push_back(dDelKm);
          }
        }
        if (rowDelayOffsetsKm.empty()) continue;
        activeDelays = &rowDelayOffsetsKm;
      }
      KinematicHypothesis dopHyp = centerDueHyp;
      dopHyp.rangeRateKmS -= dDopHz * kmSPerHz;

      // Hoist Doppler kernels, kernel norms, and rotations ONCE across all delay columns
      // at this Doppler hypothesis, projecting deduplicated exact stencils in ONE map pass.
      for (std::size_t k = 0; k < activeLanes.size(); ++k) {
        laneDelaySamples[k] = evaluateLaneDelayColumnBatch(
          activeLanes[k], dopHyp, *activeDelays,
          gateCfg.segments, gateCfg.segmentDepth, enforceSourceDomain);
      }

      for (std::size_t dIdx = 0; dIdx < activeDelays->size(); ++dIdx) {
        KinematicHypothesis cellHyp = dopHyp;
        cellHyp.excessKm += (*activeDelays)[dIdx];

        cellTrain.clear();
        cellWeights.clear();
        cellSegments.clear();
        cellLaneIds.clear();
        double weightedSum = 0.0;
        double wSum = 0.0;
        uint32_t combinedAgeMask = 0u;
        std::size_t firstValidLaneIdx = 0u;
        bool haveFirstValidLane = false;

        for (std::size_t k = 0; k < activeLanes.size(); ++k) {
          const auto& sample = laneDelaySamples[k][dIdx];
          if (!sample.valid || sample.trainingCount < 2 || sample.effectiveSegments == 0u) continue;
          if (!haveFirstValidLane) {
            firstValidLaneIdx = activeLanes[k];
            haveFirstValidLane = true;
          }
          const double w = activeWeights[k];
          weightedSum += w * sample.snrLinear;
          combinedAgeMask |= sample.contributingAgeMask;
          if (sample.perSegmentStudentized) {
            for (uint32_t s = 0; s < sample.effectiveSegments; ++s) {
              cellTrain.push_back(sample.trainingCount);
              cellWeights.push_back(w);
              cellSegments.push_back(1u);
            }
            wSum += w * double(sample.effectiveSegments);
          } else {
            cellTrain.push_back(sample.trainingCount);
            cellWeights.push_back(w);
            cellSegments.push_back(sample.effectiveSegments);
            wSum += w;
          }
          cellLaneIds.push_back(sample.laneId);
        }
        if (cellTrain.empty() || !haveFirstValidLane) continue;

        const double thr = thrMemo.lookup(cellPfa, cellTrain, cellWeights, cellSegments);
        if (!(thr > 0.0) || !std::isfinite(thr)) continue;

        ++res.evaluatedCells;
        const double ratio = weightedSum / thr;
        if (!res.valid || ratio > bestRatio) {
          res.valid = true;
          bestRatio = ratio;
          res.bestHyp = cellHyp;
          res.bestWeightedStat = weightedSum;
          res.threshold = thr;
          res.detected = weightedSum > thr;
          res.equivalentSnrDb = (wSum > 0.0 && weightedSum > 0.0)
            ? 10.0 * std::log10(weightedSum / wSum)
            : -std::numeric_limits<double>::infinity();
          res.contributingLanes = cellLaneIds;
          populateContributingSupport(history_[firstValidLaneIdx], totalDepth, combinedAgeMask,
            res.hasAgeZeroSupport, res.contributingAgeMask,
            res.contributingSequences, res.contributingDepth);
        }
      }
    }
    return res;
  }

  // Mode 1: Pre-CFAR Coherent-Per-Lane GLRT with exact independent F(2, 2*M_k)
  // sum CA-CFAR threshold.
  GlrtEvaluation evaluateGlrt(const KinematicHypothesis& hyp, uint32_t depth,
    uint64_t declaredTrials = 1, bool enforceSourceDomain = false) const
  {
    GlrtEvaluation res;
    res.depth = depth;
    if (history_.empty() || history_.front().size() < depth) return res;
    res.captureEpoch = history_.front().front().captureEpoch;
    res.newestFirstSample = history_.front().front().firstSample;
    res.newestEndSample = history_.front().front().endSample;

    std::vector<uint32_t> laneTrainingCounts;
    laneTrainingCounts.reserve(lanes_.size());
    double sumSnr = 0.0;
    double sumCoh = 0.0;
    uint32_t validCount = 0;
    res.lanes.reserve(lanes_.size());

    const int alignBins = int(std::min<uint32_t>(4u, config_.interLaneDelayAlignmentBins));
    uint64_t alignTrials = 1;
    for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
      LaneCoherentSample sample;
      if (idx == 0 || alignBins == 0) {
        sample = evaluateLaneTrajectory(idx, hyp, depth, enforceSourceDomain);
      } else {
        const double binKm = kSpeedOfLightKmS / double(lanes_[idx].sampleRateHz);
        alignTrials *= uint64_t(2 * alignBins + 1);
        for (int db = -alignBins; db <= alignBins; ++db) {
          KinematicHypothesis shifted = hyp;
          shifted.excessKm += double(db) * binKm;
          auto cand = evaluateLaneTrajectory(idx, shifted, depth, enforceSourceDomain);
          if (cand.valid && (!sample.valid || cand.snrLinear > sample.snrLinear))
            sample = std::move(cand);
        }
      }
      if (sample.valid) {
        sumSnr += sample.snrLinear;
        sumCoh += sample.temporalCoherence;
        laneTrainingCounts.push_back(sample.trainingCount);
        ++validCount;
      }
      res.lanes.push_back(std::move(sample));
    }
    if (!validCount) return res;
    for (uint32_t m : laneTrainingCounts)
      if (m < 2) return res;

    const uint64_t totalTrials = std::max<uint64_t>(1, declaredTrials) * alignTrials;
    // Dependence-safe Bonferroni union bound across declared motion/frequency/alignment trials
    // (valid under arbitrary cell/trial correlation; never clamp alpha upward).
    const double effectivePfa = safeBonferroniPfa(config_.pfa, totalTrials);
    if (!(effectivePfa > 0.0)) {
      res.cfarThreshold = std::numeric_limits<double>::infinity();
      return res;
    }
    const double exactSumThreshold = independentCfarSumThreshold(effectivePfa, laneTrainingCounts);
    if (!std::isfinite(exactSumThreshold)) {
      res.cfarThreshold = std::numeric_limits<double>::infinity();
      return res;
    }

    res.valid = true;
    res.contributingLanes = validCount;
    res.jointStatistic = sumSnr;
    res.averageStatistic = sumSnr / double(validCount);
    res.cfarThreshold = exactSumThreshold / double(validCount);
    res.snrDb = res.jointStatistic > 0.0 ? 10.0 * std::log10(res.jointStatistic) : -99.0;
    res.meanTemporalCoherence = sumCoh / double(validCount);
    res.detected = res.averageStatistic > res.cfarThreshold;
    return res;
  }

  // Mode 2 (Step A): Causally freeze relative inter-channel phase & MRC weights
  // strictly from the currently retained prior history.
  FrozenCrossChannelPrior freezeCausalCrossChannel(const KinematicHypothesis& hyp,
    uint32_t depth) const
  {
    FrozenCrossChannelPrior prior;
    if (history_.empty() || history_.front().size() < depth) return prior;

    const auto& newest = history_.front().front();
    prior.depth = depth;
    prior.captureEpoch = newest.captureEpoch;
    prior.priorNewestFirstSample = newest.firstSample;
    prior.priorEndSample = newest.endSample;
    prior.captureSampleRateHz = newest.captureSampleRateHz;
    prior.frozenState = hyp;

    std::vector<LaneCoherentSample> validSamples;
    std::vector<uint64_t> validFreqs;
    std::vector<double> validDelayOffsets;
    validSamples.reserve(lanes_.size());
    validFreqs.reserve(lanes_.size());
    validDelayOffsets.reserve(lanes_.size());

    const int alignBins = int(std::min<uint32_t>(4u, config_.interLaneDelayAlignmentBins));
    for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
      LaneCoherentSample s;
      double chosenOffsetKm = 0.0;
      if (idx == 0 || alignBins == 0) {
        s = evaluateLaneTrajectory(idx, hyp, depth);
      } else {
        const double binKm = kSpeedOfLightKmS / double(lanes_[idx].sampleRateHz);
        for (int db = -alignBins; db <= alignBins; ++db) {
          KinematicHypothesis shifted = hyp;
          const double offKm = double(db) * binKm;
          shifted.excessKm += offKm;
          auto cand = evaluateLaneTrajectory(idx, shifted, depth);
          if (cand.valid && (!s.valid || cand.snrLinear > s.snrLinear)) {
            s = std::move(cand);
            chosenOffsetKm = offKm;
          }
        }
      }
      if (s.valid && s.power > 0.0 && s.noiseEstimate > 0.0) {
        validSamples.push_back(std::move(s));
        validFreqs.push_back(lanes_[idx].frequencyHz);
        validDelayOffsets.push_back(chosenOffsetKm);
      }
    }
    if (validSamples.empty()) return prior;

    const auto refComplex = validSamples.front().coherentSum;
    const double refPhase = std::arg(refComplex);
    prior.referenceFrequencyHz = validFreqs.front();

    // Causal prior-frozen weights on noise-normalized inputs (CFAR-safe under stationary null;
    // matches MRC only if relative noise variances and steering remain unchanged from prior to
    // evaluation), normalized so sum_k w_k^2 == 1.
    double weightNormSq = 0.0;
    double cohSum = 0.0;
    std::vector<double> rawWeights(validSamples.size(), 0.0);
    for (std::size_t i = 0; i < validSamples.size(); ++i) {
      rawWeights[i] = std::sqrt(std::max(1e-6, validSamples[i].snrLinear));
      weightNormSq += rawWeights[i] * rawWeights[i];
      prior.priorJointSnrLinear += validSamples[i].snrLinear;
      cohSum += validSamples[i].temporalCoherence;
    }
    prior.priorMeanTemporalCoherence = cohSum / double(validSamples.size());
    const double invNorm = 1.0 / std::sqrt(weightNormSq);

    for (std::size_t i = 0; i < validSamples.size(); ++i) {
      prior.laneIds.push_back(validSamples[i].laneId);
      prior.frequenciesHz.push_back(validFreqs[i]);
      prior.relativePhaseRad.push_back(std::arg(validSamples[i].coherentSum) - refPhase);
      prior.mrcWeights.push_back(rawWeights[i] * invNorm);
      prior.priorLaneNoise.push_back(validSamples[i].noiseEstimate);
      prior.laneDelayOffsetKm.push_back(validDelayOffsets[i]);
    }
    prior.valid = true;
    return prior;
  }

  // Mode 2 (Step B): Strictly causal cross-channel phase-locked continuation.
  // Refuses overlapping windows (oldest sample of evaluation window must be
  // >= prior.priorEndSample). Uses a unified voltage CUT/training ratio so the
  // coherent branch follows exact F(2, 2M) under independent proper complex
  // Gaussian projected samples with arbitrary lane variances, and applies a
  // dependence-safe Bonferroni p/2 split for AdaptiveDualBranch.
  CausalCrossChannelResult evaluateCausalCrossChannel(const FrozenCrossChannelPrior& prior,
    const KinematicHypothesis& evalHyp, uint32_t depth,
    uint64_t declaredTrials = 1) const
  {
    CausalCrossChannelResult res;
    res.depth = depth;
    if (!prior.valid || depth == 0u || depth > kMaximumDepth ||
        history_.empty() || history_.front().size() < depth)
      return res;

    const auto& newest = history_.front().front();
    const auto& oldest = history_.front()[depth - 1];
    if (newest.captureEpoch != prior.captureEpoch ||
        newest.captureSampleRateHz != prior.captureSampleRateHz)
      return res;

    // Enforce strict causal non-overlap with the freeze window!
    if (oldest.firstSample < prior.priorEndSample) {
      res.causalDisjoint = false;
      return res;
    }
    res.causalDisjoint = true;

    const double deltaRhoKm = evalHyp.excessKm - prior.frozenState.excessKm;
    res.deltaRhoKm = deltaRhoKm;

    struct CausalLanePrep
    {
      std::size_t laneIdx = 0;
      std::complex<double> combineWeight{1.0, 0.0};
      std::complex<double> cutVoltage{0.0, 0.0};
      double invSqrtActive = 1.0;
      std::array<double, kMaximumDepth> baseDelayBins{};
      std::array<double, kMaximumDepth> ageDelaySteps{};
      std::array<std::complex<double>, kMaximumDepth> ageRotations{};
      std::array<DopplerKernel, kMaximumDepth> ageKernels{};
      std::array<bool, kMaximumDepth> frameActive{};
    };

    std::vector<CausalLanePrep> preps;
    preps.reserve(prior.laneIds.size());
    double glrtSum = 0.0;
    std::vector<uint32_t> laneTrainingCounts;
    laneTrainingCounts.reserve(prior.laneIds.size());
    bool anyFractionalCol = false;
    int maxGuard = 0;
    const uint32_t minActive = std::max<uint32_t>(1u, (depth + 1u) / 2u);

    for (std::size_t pIdx = 0; pIdx < prior.laneIds.size(); ++pIdx) {
      const auto laneIt = std::find_if(lanes_.begin(), lanes_.end(),
        [&](const LaneDescriptor& d) { return d.laneId == prior.laneIds[pIdx]; });
      if (laneIt == lanes_.end()) continue;
      const std::size_t laneIdx = std::size_t(laneIt - lanes_.begin());
      KinematicHypothesis laneEvalHyp = evalHyp;
      if (pIdx < prior.laneDelayOffsetKm.size())
        laneEvalHyp.excessKm += prior.laneDelayOffsetKm[pIdx];
      auto sample = evaluateLaneTrajectory(laneIdx, laneEvalHyp, depth);
      if (!sample.valid || !(sample.noiseEstimate > 0.0) || sample.trainingCount < 2u) continue;

      const auto& lane = lanes_[laneIdx];
      const auto& hist = history_[laneIdx];
      if (hist.size() < depth) continue;

      CausalLanePrep prep;
      prep.laneIdx = laneIdx;
      const double priorNoise = (pIdx < prior.priorLaneNoise.size() &&
                                 std::isfinite(prior.priorLaneNoise[pIdx]) &&
                                 prior.priorLaneNoise[pIdx] > 0.0)
        ? prior.priorLaneNoise[pIdx] : 1.0;
      const double w = (pIdx < prior.mrcWeights.size() && std::isfinite(prior.mrcWeights[pIdx]))
        ? prior.mrcWeights[pIdx] : 0.0;
      if (!(w > 0.0)) continue;
      const double dfHz = double(prior.frequenciesHz[pIdx]) - double(prior.referenceFrequencyHz);
      // Beat-frequency kinematic phase propagation between prior and eval windows:
      const double kinPhaseRad = -double(config_.phaseDirection) * 2.0 * kPi *
                                 (dfHz / kSpeedOfLightKmS) * deltaRhoKm;
      const double totalAlignRad = prior.relativePhaseRad[pIdx] + kinPhaseRad;
      prep.combineWeight = std::polar(w / std::sqrt(priorNoise), -totalAlignRad);
      prep.cutVoltage = sample.coherentSum;

      double phaseCycles = 0.0;
      double refDelayStep = 0.0;
      uint32_t activeCount = 0u;
      bool laneFrac = false;
      bool ok = true;
      const double dopplerHz0 = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * laneEvalHyp.rangeRateKmS;
      for (uint32_t age = 0; age < depth; ++age) {
        const auto& frame = hist[age];
        const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                             double(frame.captureSampleRateHz);
        const double rhoKm = laneEvalHyp.excessKm + lane.calibratedDelayBiasKm +
                             laneEvalHyp.rangeRateKmS * dtSec +
                             0.5 * laneEvalHyp.rangeAccelKmS2 * dtSec * dtSec;
        const double rateKmS = laneEvalHyp.rangeRateKmS + laneEvalHyp.rangeAccelKmS2 * dtSec;
        prep.baseDelayBins[age] = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
        const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;
        if (age > 0) {
          const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                   double(hist[age - 1].captureSampleRateHz);
          const double prevRateKmS = laneEvalHyp.rangeRateKmS + laneEvalHyp.rangeAccelKmS2 * prevDtSec;
          const double prevDopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * prevRateKmS;
          const double hopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                                double(frame.captureSampleRateHz);
          phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * hopSec;
        }
        if (!isFrameActive(frame, {})) {
          prep.frameActive[age] = false;
          continue;
        }
        prep.frameActive[age] = true;
        ++activeCount;
        if (!buildDopplerKernel(frame.view, dopplerHz, config_.uncenteredDopplerDft, prep.ageKernels[age])) {
          ok = false;
          break;
        }
        const double delayStart = double(frame.view.delay()[0]);
        const double delayStep = delayStepBins(frame.view);
        if (!(delayStep > 0.0) || !std::isfinite(delayStep)) {
          ok = false;
          break;
        }
        prep.ageDelaySteps[age] = delayStep;
        if (!(refDelayStep > 0.0)) refDelayStep = delayStep;
        const double colF = (prep.baseDelayBins[age] - delayStart) / delayStep;
        if (std::abs(colF - std::round(colF)) > 1e-9) laneFrac = true;
        double originCycles = 0.0;
        if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
          const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                   (2.0 * double(lane.sampleRateHz));
          originCycles = (dopplerHz - dopplerHz0) * originSec;
        }
        prep.ageRotations[age] = frame.pilotCorrection * std::polar(1.0,
          double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
      }
      if (!ok || activeCount < minActive || !(refDelayStep > 0.0)) continue;
      prep.invSqrtActive = 1.0 / std::sqrt(double(activeCount));
      if (laneFrac) anyFractionalCol = true;
      maxGuard = std::max(maxGuard, int(scaledGuardCells(
        config_.guardCells, config_.minimumGuardRangeKm, lane.sampleRateHz, refDelayStep)));

      glrtSum += sample.snrLinear;
      laneTrainingCounts.push_back(sample.trainingCount);
      res.lanes.push_back(std::move(sample));
      preps.push_back(std::move(prep));
    }

    const uint32_t validCount = uint32_t(preps.size());
    if (!validCount) return res;

    // Unified voltage CUT and matched strided training cells across all contributing lanes:
    // Z_cut = sum_k c_k U_cut[k], Z_train[m] = sum_k c_k U_train[m][k] -> |Z_cut|^2 / mean(|Z_train|^2)
    // follows exact F(2, 2*M_comb) under independent proper complex Gaussian noise!
    std::complex<double> zCut{0.0, 0.0};
    double weightedMagSum = 0.0;
    for (const auto& prep : preps) {
      const auto term = prep.combineWeight * prep.cutVoltage;
      zCut += term;
      weightedMagSum += std::abs(term);
    }

    const int tr = int(config_.trainingCells);
    const int effectiveGuard = anyFractionalCol ? std::max(maxGuard, 1) : maxGuard;
    const int stride = anyFractionalCol ? 2 : 1;
    const std::size_t numTrain = std::size_t(2 * tr);
    constexpr std::size_t kMaxBatchCols = 130u;
    std::array<int, kMaxBatchCols> trainOffsets{};
    {
      std::size_t ci = 0u;
      for (int side = -1; side <= 1; side += 2) {
        for (int j = 0; j < tr; ++j) {
          trainOffsets[ci++] = side * (effectiveGuard + 1 + stride * j);
        }
      }
    }
    std::array<std::complex<double>, kMaxBatchCols> zTrain{};
    std::array<uint8_t, kMaxBatchCols> zTrainOk{};
    for (std::size_t k = 0; k < numTrain; ++k) zTrainOk[k] = 1u;

    std::array<double, kMaxBatchCols> delayBins{};
    std::array<std::complex<double>, kMaxBatchCols> sampledVals{};
    std::array<uint8_t, kMaxBatchCols> sampledValid{};
    std::array<std::complex<double>, kMaxBatchCols> laneAcc{};
    for (const auto& prep : preps) {
      const auto& hist = history_[prep.laneIdx];
      for (std::size_t k = 0; k < numTrain; ++k) laneAcc[k] = {0.0, 0.0};
      for (uint32_t age = 0; age < depth; ++age) {
        if (!prep.frameActive[age]) continue;
        const double baseBin = prep.baseDelayBins[age];
        const double stepBin = prep.ageDelaySteps[age];
        for (std::size_t k = 0; k < numTrain; ++k) {
          delayBins[k] = baseBin + double(trainOffsets[k]) * stepBin;
        }
        sampleCafBatchWithKernel(
          hist[age].view, prep.ageKernels[age], delayBins.data(), numTrain,
          sampledVals.data(), sampledValid.data());
        const auto rot = prep.ageRotations[age];
        for (std::size_t k = 0; k < numTrain; ++k) {
          if (!zTrainOk[k]) continue;
          if (!sampledValid[k]) {
            zTrainOk[k] = 0u;
            continue;
          }
          laneAcc[k] += sampledVals[k] * rot;
        }
      }
      const auto scale = prep.combineWeight * prep.invSqrtActive;
      for (std::size_t k = 0; k < numTrain; ++k) {
        if (zTrainOk[k]) zTrain[k] += scale * laneAcc[k];
      }
    }
    double combTrainSum = 0.0;
    uint32_t combTrainCount = 0u;
    for (std::size_t k = 0; k < numTrain; ++k) {
      if (zTrainOk[k] && std::isfinite(zTrain[k].real()) && std::isfinite(zTrain[k].imag())) {
        combTrainSum += std::norm(zTrain[k]);
        ++combTrainCount;
      }
    }
    if (combTrainCount < 2u || !(combTrainSum > 0.0)) return res;

    const double combNoise = combTrainSum / double(combTrainCount);
    const std::complex<double> coherentNorm = zCut / std::sqrt(combNoise);
    const double cohPower = std::norm(zCut) / combNoise;

    const CausalBranchPolicy policy = config_.preferCausalGlrt
      ? CausalBranchPolicy::FixedGlrt : config_.causalBranchPolicy;
    const double effectivePfa = safeBonferroniPfa(
      config_.pfa, std::max<uint64_t>(1, declaredTrials));
    const bool adaptiveDual = (policy == CausalBranchPolicy::AdaptiveDualBranch);
    const uint32_t branchTrials = adaptiveDual ? 2u : 1u;
    // Dependence-safe Bonferroni split (p / 2) for two branches sharing the same evaluation data
    // (never clamp alpha upward!).
    const double branchPfa = adaptiveDual
      ? safeBonferroniPfa(effectivePfa, 2u)
      : effectivePfa;
    if (!(branchPfa > 0.0)) {
      res.coherentThreshold = std::numeric_limits<double>::infinity();
      res.glrtFallbackThreshold = std::numeric_limits<double>::infinity();
      return res;
    }

    const double expThreshold = independentCfarSumThreshold(branchPfa, {combTrainCount});
    const double glrtThreshold =
      independentCfarSumThreshold(branchPfa, laneTrainingCounts) / double(validCount);
    if (!std::isfinite(expThreshold) || !std::isfinite(glrtThreshold)) {
      res.coherentThreshold = expThreshold;
      res.glrtFallbackThreshold = glrtThreshold;
      return res;
    }

    res.valid = true;
    res.contributingLanes = validCount;
    res.coherentCombined = coherentNorm;
    res.coherentPower = cohPower;
    res.coherentThreshold = expThreshold;
    res.coherentDetected = res.coherentPower > expThreshold;
    res.crossChannelCoherence = weightedMagSum > 0.0
      ? std::min(1.0, std::abs(zCut) / weightedMagSum) : 0.0;
    res.glrtFallbackStatistic = glrtSum;
    res.glrtFallbackThreshold = glrtThreshold;
    res.glrtFallbackDetected = (glrtSum / double(validCount)) > glrtThreshold;
    res.branchPfa = branchPfa;
    res.effectiveBranchTrials = branchTrials;
    switch (policy) {
      case CausalBranchPolicy::FixedGlrt:
        res.usedCoherentBranch = false;
        break;
      case CausalBranchPolicy::FixedCoherent:
        res.usedCoherentBranch = true;
        break;
      case CausalBranchPolicy::PriorSelected:
        res.usedCoherentBranch =
          prior.priorMeanTemporalCoherence >= config_.minimumCrossChannelCoherence;
        break;
      case CausalBranchPolicy::AdaptiveDualBranch:
      default:
        res.usedCoherentBranch =
          res.crossChannelCoherence >= config_.minimumCrossChannelCoherence;
        break;
    }
    res.detected = res.usedCoherentBranch ? res.coherentDetected : res.glrtFallbackDetected;
    return res;
  }

  // Mode 3: Synthetic-Wideband Coherent Stepped-Frequency Focusing across
  // adjacent/nearby co-located lanes with calibrated direct-path phase.
  // Applies identical deterministic complex focusing weights c_k to BOTH the CUT
  // and all M shared range-training cells (z_0 = sum_k c_k u_{k,0}, z_m = sum_k c_k u_{k,m}),
  // forming the exact unified F(2, 2M) ratio M * |z_0|^2 / sum_m |z_m|^2 under independent
  // proper complex Gaussian noise (valid for arbitrary unknown per-lane variances).
  SyntheticWidebandResult evaluateSyntheticWideband(const KinematicHypothesis& hyp,
    uint32_t depth, uint64_t baseDeclaredTrials = 1) const
  {
    SyntheticWidebandResult res;
    res.depth = depth;
    res.baseExcessKm = hyp.excessKm;
    if (depth == 0u || depth > kMaximumDepth || history_.empty() || history_.front().size() < depth)
      return res;

    struct SwbLanePrep
    {
      std::size_t laneIdx = 0;
      double invSqrtActive = 1.0;
      uint32_t activeCount = 0u;
      uint32_t ageMask = 0u;
      std::array<double, kMaximumDepth> baseDelayBins{};
      std::array<double, kMaximumDepth> ageDelaySteps{};
      std::array<std::complex<double>, kMaximumDepth> ageRotations{};
      std::array<DopplerKernel, kMaximumDepth> ageKernels{};
      std::array<bool, kMaximumDepth> frameActive{};
    };

    const uint32_t minActive = std::max<uint32_t>(1u, (depth + 1u) / 2u);
    std::vector<SwbLanePrep> preps;
    preps.reserve(lanes_.size());
    bool anyFractionalCol = false;
    int maxGuard = 0;

    for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
      if (history_[idx].size() < depth) continue;
      const auto& lane = lanes_[idx];
      const auto& hist = history_[idx];
      SwbLanePrep prep;
      prep.laneIdx = idx;

      double phaseCycles = 0.0;
      double refDelayStep = 0.0;
      uint32_t activeCount = 0u;
      uint32_t ageMask = 0u;
      bool laneFrac = false;
      bool ok = true;
      const double dopplerHz0 = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * hyp.rangeRateKmS;

      for (uint32_t age = 0; age < depth; ++age) {
        const auto& frame = hist[age];
        const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                             double(frame.captureSampleRateHz);
        const double rhoKm = hyp.excessKm + lane.calibratedDelayBiasKm +
                             hyp.rangeRateKmS * dtSec +
                             0.5 * hyp.rangeAccelKmS2 * dtSec * dtSec;
        const double rateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * dtSec;
        prep.baseDelayBins[age] = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
        const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;

        if (age > 0) {
          const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                   double(hist[age - 1].captureSampleRateHz);
          const double prevRateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * prevDtSec;
          const double prevDopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * prevRateKmS;
          const double hopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                                double(frame.captureSampleRateHz);
          phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * hopSec;
        }
        if (!isFrameActive(frame, {})) {
          prep.frameActive[age] = false;
          continue;
        }
        prep.frameActive[age] = true;
        ageMask |= (1u << age);
        ++activeCount;

        if (!buildDopplerKernel(frame.view, dopplerHz, config_.uncenteredDopplerDft, prep.ageKernels[age])) {
          ok = false;
          break;
        }
        const double delayStart = double(frame.view.delay()[0]);
        const double delayStep = delayStepBins(frame.view);
        if (!(delayStep > 0.0) || !std::isfinite(delayStep)) {
          ok = false;
          break;
        }
        prep.ageDelaySteps[age] = delayStep;
        if (!(refDelayStep > 0.0)) refDelayStep = delayStep;
        const double colF = (prep.baseDelayBins[age] - delayStart) / delayStep;
        if (std::abs(colF - std::round(colF)) > 1e-9) laneFrac = true;

        double originCycles = 0.0;
        if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
          const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                   (2.0 * double(lane.sampleRateHz));
          originCycles = (dopplerHz - dopplerHz0) * originSec;
        }
        prep.ageRotations[age] = frame.pilotCorrection * std::polar(1.0,
          double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
      }
      if (!ok || activeCount < minActive || !(refDelayStep > 0.0)) continue;
      prep.activeCount = activeCount;
      prep.ageMask = ageMask;
      prep.invSqrtActive = 1.0 / std::sqrt(double(activeCount));
      if (laneFrac) anyFractionalCol = true;
      maxGuard = std::max(maxGuard, int(scaledGuardCells(
        config_.guardCells, config_.minimumGuardRangeKm, lane.sampleRateHz, refDelayStep)));
      preps.push_back(std::move(prep));
    }
    if (preps.empty()) return res;

    const int tr = int(config_.trainingCells);
    const int effectiveGuard = anyFractionalCol ? std::max(maxGuard, 1) : maxGuard;
    const int stride = anyFractionalCol ? 2 : 1;
    const std::size_t totalCols = 1u + std::size_t(2 * tr);
    constexpr std::size_t kMaxBatchCols = 130u; // 1 CUT + 2 * 64 max trainingCells
    std::array<int, kMaxBatchCols> colOffsets{};
    colOffsets[0] = 0;
    {
      std::size_t ci = 1u;
      for (int side = -1; side <= 1; side += 2) {
        for (int j = 0; j < tr; ++j) {
          colOffsets[ci++] = side * (effectiveGuard + 1 + stride * j);
        }
      }
    }

    // Sample CUT (col 0) and all training columns (1..2*tr) once per lane, keeping exact
    // matched complex voltages u_{k,0} and u_{k,m} across every participating lane.
    std::vector<std::size_t> validLaneIndices;
    std::vector<std::complex<double>> uCut;
    std::vector<std::array<std::complex<double>, kMaxBatchCols>> laneColU;
    std::vector<double> laneCutPSum;
    std::vector<uint32_t> laneActiveCounts;
    std::vector<uint32_t> laneAgeMasks;
    std::array<uint8_t, kMaxBatchCols> sharedTrainOk{};
    for (std::size_t k = 1u; k < totalCols; ++k) sharedTrainOk[k] = 1u;

    std::array<double, kMaxBatchCols> delayBins{};
    std::array<std::complex<double>, kMaxBatchCols> sampledVals{};
    std::array<uint8_t, kMaxBatchCols> sampledValid{};
    std::array<std::complex<double>, kMaxBatchCols> colAcc{};
    std::array<uint8_t, kMaxBatchCols> colOk{};

    for (const auto& prep : preps) {
      const auto& hist = history_[prep.laneIdx];
      for (std::size_t k = 0; k < totalCols; ++k) {
        colAcc[k] = {0.0, 0.0};
        colOk[k] = 1u;
      }
      double cutPSum = 0.0;
      bool cutValid = true;
      for (uint32_t age = 0; age < depth; ++age) {
        if (!prep.frameActive[age]) continue;
        const double baseBin = prep.baseDelayBins[age];
        const double stepBin = prep.ageDelaySteps[age];
        for (std::size_t k = 0; k < totalCols; ++k) {
          delayBins[k] = baseBin + double(colOffsets[k]) * stepBin;
        }
        sampleCafBatchWithKernel(
          hist[age].view, prep.ageKernels[age], delayBins.data(), totalCols,
          sampledVals.data(), sampledValid.data());
        if (!sampledValid[0]) {
          cutValid = false;
          break;
        }
        const auto rot = prep.ageRotations[age];
        for (std::size_t k = 0; k < totalCols; ++k) {
          if (!colOk[k]) continue;
          if (!sampledValid[k]) {
            colOk[k] = 0u;
            continue;
          }
          const auto rotated = sampledVals[k] * rot;
          colAcc[k] += rotated;
          if (k == 0u) cutPSum += std::norm(rotated);
        }
      }
      if (!cutValid || !colOk[0]) continue;
      const auto cutU = colAcc[0] * prep.invSqrtActive;
      if (!std::isfinite(cutU.real()) || !std::isfinite(cutU.imag()) || !std::isfinite(cutPSum))
        continue;

      std::array<std::complex<double>, kMaxBatchCols> scaledCols{};
      for (std::size_t k = 1u; k < totalCols; ++k) {
        if (!colOk[k]) {
          sharedTrainOk[k] = 0u;
          continue;
        }
        const auto u = colAcc[k] * prep.invSqrtActive;
        if (!std::isfinite(u.real()) || !std::isfinite(u.imag())) {
          sharedTrainOk[k] = 0u;
          continue;
        }
        scaledCols[k] = u;
      }
      validLaneIndices.push_back(prep.laneIdx);
      uCut.push_back(cutU);
      laneColU.push_back(scaledCols);
      laneCutPSum.push_back(cutPSum);
      laneActiveCounts.push_back(prep.activeCount);
      laneAgeMasks.push_back(prep.ageMask);
    }

    const std::size_t nValid = validLaneIndices.size();
    if (nValid == 0u) return res;

    std::vector<std::size_t> sharedTrainCols;
    sharedTrainCols.reserve(totalCols);
    for (std::size_t k = 1u; k < totalCols; ++k) {
      if (sharedTrainOk[k]) sharedTrainCols.push_back(k);
    }
    const uint32_t combTrainCount = uint32_t(sharedTrainCols.size());
    if (combTrainCount < 2u) return res;

    const uint32_t subBins = std::max(1u, config_.syntheticWidebandSubBins);
    const double refBinKm = kSpeedOfLightKmS / double(lanes_.front().sampleRateHz);
    const uint64_t refFreqHz = lanes_.front().frequencyHz;

    std::vector<std::complex<double>> cWeights(nValid);
    double bestPower = -1.0;
    double bestDeltaKm = 0.0;
    std::complex<double> bestAmp{};

    for (uint32_t s = 0; s < subBins; ++s) {
      const double frac = subBins == 1 ? 0.0
        : (-0.5 + double(s) / double(subBins - 1));
      const double deltaRhoKm = frac * refBinKm;
      const double trialRhoKm = hyp.excessKm + deltaRhoKm;

      // Deterministic complex focusing weights c_k applied identically to CUT and all M training cells.
      for (std::size_t i = 0; i < nValid; ++i) {
        const auto& desc = lanes_[validLaneIndices[i]];
        const double dfHz = double(desc.frequencyHz) - double(refFreqHz);
        // Compensate full propagation phase -phaseDir * 2*pi*(df/c)*trialRho + static cal phase:
        const double focusRad = double(config_.phaseDirection) * 2.0 * kPi *
                                (dfHz / kSpeedOfLightKmS) * trialRhoKm -
                                desc.calibratedDirectPhaseRad;
        cWeights[i] = std::polar(1.0, focusRad);
      }

      std::complex<double> z0{0.0, 0.0};
      for (std::size_t i = 0; i < nValid; ++i) {
        z0 += cWeights[i] * uCut[i];
      }
      double trainPowSum = 0.0;
      for (const std::size_t colIdx : sharedTrainCols) {
        std::complex<double> zm{0.0, 0.0};
        for (std::size_t i = 0; i < nValid; ++i) {
          zm += cWeights[i] * laneColU[i][colIdx];
        }
        trainPowSum += std::norm(zm);
      }
      if (!(trainPowSum > 0.0) || !std::isfinite(trainPowSum)) continue;
      const double combNoise = trainPowSum / double(combTrainCount);
      const double power = std::norm(z0) / combNoise;
      if (std::isfinite(power) && power > bestPower) {
        bestPower = power;
        bestDeltaKm = deltaRhoKm;
        bestAmp = z0 / std::sqrt(combNoise);
      }
    }
    if (!(bestPower >= 0.0) || !std::isfinite(bestPower)) return res;

    const uint64_t totalTrials = std::max<uint64_t>(1, baseDeclaredTrials) * uint64_t(subBins);
    const double effectivePfa = safeBonferroniPfa(config_.pfa, totalTrials);
    if (!(effectivePfa > 0.0)) {
      res.cfarThreshold = std::numeric_limits<double>::infinity();
      return res;
    }
    const double threshold = independentCfarSumThreshold(effectivePfa, {combTrainCount});
    if (!std::isfinite(threshold)) {
      res.cfarThreshold = std::numeric_limits<double>::infinity();
      return res;
    }

    std::vector<LaneCoherentSample> laneSamples;
    laneSamples.reserve(nValid);
    for (std::size_t i = 0; i < nValid; ++i) {
      const auto& desc = lanes_[validLaneIndices[i]];
      LaneCoherentSample ls;
      ls.laneId = desc.laneId;
      ls.frequencyHz = desc.frequencyHz;
      ls.coherentSum = uCut[i];
      ls.power = std::norm(uCut[i]);
      double trSum = 0.0;
      for (const std::size_t colIdx : sharedTrainCols) {
        trSum += std::norm(laneColU[i][colIdx]);
      }
      ls.noiseEstimate = trSum / double(combTrainCount);
      ls.snrLinear = (ls.noiseEstimate > 0.0) ? (ls.power / ls.noiseEstimate) : 0.0;
      ls.noncoherentPower = laneCutPSum[i] / double(laneActiveCounts[i]);
      ls.temporalCoherence = laneCutPSum[i] > 0.0
        ? std::clamp(ls.power / laneCutPSum[i], 0.0, 1.0) : 0.0;
      ls.trainingCount = combTrainCount;
      ls.activeFrames = laneActiveCounts[i];
      ls.effectiveSegments = 1u;
      ls.contributingAgeMask = laneAgeMasks[i];
      ls.valid = std::isfinite(ls.snrLinear);
      laneSamples.push_back(std::move(ls));
    }

    res.valid = true;
    res.contributingLanes = uint32_t(nValid);
    res.subBinTrials = subBins;
    res.bestDeltaRhoKm = bestDeltaKm;
    res.refinedExcessKm = hyp.excessKm + bestDeltaKm;
    res.focusedAmplitude = bestAmp;
    res.focusedPower = bestPower;
    res.cfarThreshold = threshold;
    res.detected = bestPower > threshold;
    res.lanes = std::move(laneSamples);
    return res;
  }

  // Scan the reference lane's physical (delay, Doppler) grid for pre-CFAR
  // co-located Gamma(K) GLRT detections and bounded sub-threshold coherent
  // candidates (suitable for RadarBank publication & multi-site fusion).
  CohortScanResult scanReferenceGrid(uint32_t depth, uint32_t maxCellsToScan = 65536) const
  {
    CohortScanResult out;
    out.depth = depth;
    if (history_.empty() || history_.front().size() < depth) return out;

    const auto& refFrame = history_.front().front();
    const auto& refLane = lanes_.front();
    const auto& refMap = refFrame.view;
    const uint32_t rows = uint32_t(refMap.rows());
    const uint32_t cols = uint32_t(refMap.cols());
    if (!rows || !cols || uint64_t(rows) * cols > maxCellsToScan) return out;

    out.ready = true;
    out.contributingLanes = uint32_t(lanes_.size());
    out.captureEpoch = refFrame.captureEpoch;
    out.firstSample = refFrame.firstSample;
    out.endSample = refFrame.endSample;

    // Build residual fine-Doppler and physical acceleration search grids matching
    // the normal accumulator's full compensation, charging EVERY trial in Bonferroni calibration.
    const double dopStepHz = (rows >= 2) ? std::abs(refMap.doppler()[1] - refMap.doppler()[0]) : 2.0;
    const double hopSec = (depth >= 2 && lockedHopSamples_ > 0 && refFrame.captureSampleRateHz > 0)
      ? double(lockedHopSamples_) / double(refFrame.captureSampleRateHz)
      : ((depth >= 2 && history_.front().size() >= 2 && refFrame.captureSampleRateHz > 0)
          ? double(history_.front()[0].firstSample - history_.front()[1].firstSample) /
            double(refFrame.captureSampleRateHz)
          : (dopStepHz > 0.0 ? 1.0 / dopStepHz : 0.5));
    const std::vector<double> fineOffsetsHz = config_.enableResidualDopplerRefinement
      ? fineDopplerOffsetsHz(depth, dopStepHz, hopSec)
      : std::vector<double>{0.0};
    const std::vector<double> accelGrid = config_.enableAccelerationSearch
      ? accelerationGridKmS2(depth, hopSec, refLane.frequencyHz, config_.maxSearchAccelerationKmS2)
      : std::vector<double>{0.0};
    const bool useNcFallback = config_.enableNoncoherentFallback && depth >= 2;
    const uint64_t coherentTrials = uint64_t(fineOffsetsHz.size()) * uint64_t(accelGrid.size());
    const uint64_t ncTrials = useNcFallback ? uint64_t(accelGrid.size()) : 0u;
    const uint64_t motionTrials = coherentTrials + ncTrials;
    out.motionSearchTrials = motionTrials;

    const auto bySnrDesc = [](const SubthresholdCandidate& a, const SubthresholdCandidate& b) {
      if (a.snrLinear != b.snrLinear) return a.snrLinear > b.snrLinear;
      if (a.delayBin != b.delayBin) return a.delayBin < b.delayBin;
      return a.dopplerBin < b.dopplerBin;
    };
    const std::size_t maxPool = config_.maximumSubthresholdCandidates;
    std::vector<SubthresholdCandidate> pool;
    pool.reserve(std::min<std::size_t>(maxPool, std::size_t(rows) * cols));
    LocalThresholdMemo ncThrMemo;

    const double delayScaleKm = kSpeedOfLightKmS / double(refLane.sampleRateHz);
    for (uint32_t r = 0; r < rows; ++r) {
      const double dopplerHz = refMap.doppler()[r];
      if (std::abs(dopplerHz) < config_.minimumAbsDopplerHz) continue;
      for (uint32_t c = 0; c < cols; ++c) {
        const double delayBin = delayBinAt(refMap, c);
        if (delayBin < double(config_.minimumDelayBin)) continue;

        GlrtEvaluation bestEval;
        double bestDopHz = dopplerHz;
        double bestAccelKmS2 = 0.0;
        bool bestUsedNc = false;
        double bestRatio = -1.0;

        for (double accelKmS2 : accelGrid) {
          for (double dfHz : fineOffsetsHz) {
            const double trialDopHz = dopplerHz + dfHz;
            const double trialRateKmS = -trialDopHz * kSpeedOfLightKmS / double(refLane.frequencyHz);
            const KinematicHypothesis hyp{delayBin * delayScaleKm, trialRateKmS, accelKmS2};
            const auto eval = evaluateGlrt(hyp, depth, motionTrials, /*enforceSourceDomain=*/true);
            if (!eval.valid) continue;
            const double ratio = (eval.cfarThreshold > 0.0) ? (eval.averageStatistic / eval.cfarThreshold) : 0.0;
            const bool betterLanes = !bestEval.valid || eval.contributingLanes > bestEval.contributingLanes;
            const bool sameLanesBetterRatio = bestEval.valid &&
              eval.contributingLanes == bestEval.contributingLanes && ratio > bestRatio;
            if (betterLanes || sameLanesBetterRatio) {
              bestEval = eval;
              bestDopHz = trialDopHz;
              bestAccelKmS2 = accelKmS2;
              bestUsedNc = false;
              bestRatio = ratio;
            }
          }
          // Noncoherent fallback at df=0 along the same physical acceleration path:
          // routes through per-age variance-normalized depth x 1 segmented accumulation with
          // actual retained masks and exact mixed-segment weighted-F threshold (charging all
          // searched motion + alignment trials via Bonferroni without upward alpha clamping).
          // Skip evaluating NC fallback when bestEval already has temporal coherence >= 0.5,
          // where the coherence rule mathematically prevents NC fallback from winning (all
          // declared motionTrials charges are preserved verbatim).
          if (useNcFallback && (!bestEval.valid || bestEval.meanTemporalCoherence < 0.5)) {
            const double trialRateKmS = -dopplerHz * kSpeedOfLightKmS / double(refLane.frequencyHz);
            const KinematicHypothesis hyp{delayBin * delayScaleKm, trialRateKmS, accelKmS2};
            const int alignBins = int(std::min<uint32_t>(4u, config_.interLaneDelayAlignmentBins));
            uint64_t alignTrials = 1u;
            double ncSum = 0.0;
            double ncSnrDenom = 0.0;
            std::vector<uint32_t> ncTrain;
            std::vector<double> ncWeights;
            std::vector<uint32_t> ncSegments;
            std::vector<LaneCoherentSample> ncLanes;
            ncTrain.reserve(lanes_.size() * kMaximumDepth);
            ncWeights.reserve(lanes_.size() * kMaximumDepth);
            ncSegments.reserve(lanes_.size() * kMaximumDepth);
            ncLanes.reserve(lanes_.size());
            uint32_t ncValidLanes = 0u;
            for (std::size_t idx = 0; idx < lanes_.size(); ++idx) {
              LaneCoherentSample sample;
              if (idx == 0u || alignBins == 0) {
                sample = evaluateLaneSegmentedTrajectory(
                  idx, hyp, /*segments=*/depth, /*segmentDepth=*/1u, /*enforceSourceDomain=*/true);
              } else {
                const double binKm = kSpeedOfLightKmS / double(lanes_[idx].sampleRateHz);
                alignTrials *= uint64_t(2 * alignBins + 1);
                for (int db = -alignBins; db <= alignBins; ++db) {
                  KinematicHypothesis shifted = hyp;
                  shifted.excessKm += double(db) * binKm;
                  auto cand = evaluateLaneSegmentedTrajectory(
                    idx, shifted, /*segments=*/depth, /*segmentDepth=*/1u, /*enforceSourceDomain=*/true);
                  if (cand.valid && (!sample.valid || cand.snrLinear > sample.snrLinear))
                    sample = std::move(cand);
                }
              }
              if (sample.valid && sample.trainingCount >= 2u && sample.effectiveSegments > 0u) {
                ncSum += sample.snrLinear;
                if (sample.perSegmentStudentized) {
                  for (uint32_t s = 0; s < sample.effectiveSegments; ++s) {
                    ncTrain.push_back(sample.trainingCount);
                    ncWeights.push_back(1.0);
                    ncSegments.push_back(1u);
                  }
                  ncSnrDenom += double(sample.effectiveSegments);
                } else {
                  ncTrain.push_back(sample.trainingCount);
                  ncWeights.push_back(1.0);
                  ncSegments.push_back(sample.effectiveSegments);
                  ncSnrDenom += 1.0;
                }
                ++ncValidLanes;
              }
              ncLanes.push_back(std::move(sample));
            }
            if (ncValidLanes > 0u && !ncTrain.empty()) {
              const uint64_t ncTotalTrials = motionTrials * alignTrials;
              const double ncPfa = safeBonferroniPfa(config_.pfa, ncTotalTrials);
              if (ncPfa > 0.0) {
                const double ncThr = ncThrMemo.lookup(ncPfa, ncTrain, ncWeights, ncSegments);
                if (ncThr > 0.0 && std::isfinite(ncThr)) {
                  const double ncRatio = ncSum / ncThr;
                  if (ncRatio > bestRatio && (!bestEval.valid || bestEval.meanTemporalCoherence < 0.5)) {
                    GlrtEvaluation ncEval;
                    ncEval.valid = true;
                    ncEval.depth = depth;
                    ncEval.contributingLanes = ncValidLanes;
                    ncEval.captureEpoch = refFrame.captureEpoch;
                    ncEval.newestFirstSample = refFrame.firstSample;
                    ncEval.newestEndSample = refFrame.endSample;
                    ncEval.jointStatistic = ncSum;
                    ncEval.averageStatistic = ncSum / double(ncValidLanes);
                    ncEval.cfarThreshold = ncThr / double(ncValidLanes);
                    // Normalize by total effective studentized segments (ncSnrDenom) so depth-D
                    // per-segment studentized NC fallback reports the same per-segment SNR scale
                    // as coherent/pooled detections (zero +10*log10(D) inflation).
                    ncEval.snrDb = (ncSnrDenom > 0.0 && ncSum > 0.0)
                      ? 10.0 * std::log10(ncSum / ncSnrDenom) : -99.0;
                    ncEval.meanTemporalCoherence = bestEval.valid ? bestEval.meanTemporalCoherence : 0.0;
                    ncEval.detected = ncSum > ncThr;
                    ncEval.lanes = std::move(ncLanes);
                    bestEval = std::move(ncEval);
                    bestDopHz = dopplerHz;
                    bestAccelKmS2 = accelKmS2;
                    bestUsedNc = true;
                    bestRatio = ncRatio;
                  }
                }
              }
            }
          }
        }
        if (!bestEval.valid) continue;
        ++out.evaluatedCells;

        // Propagate actual contributing masks & sequences and require genuine age-0 support
        // before emitting any fresh current-CPI detection (never credit a censored age-0 frame).
        uint32_t combinedAgeMask = 0u;
        std::size_t firstValidLaneIdx = 0u;
        bool haveFirstValidLane = false;
        for (std::size_t li = 0; li < bestEval.lanes.size(); ++li) {
          const auto& l = bestEval.lanes[li];
          if (l.valid) {
            combinedAgeMask |= l.contributingAgeMask;
            if (!haveFirstValidLane && li < history_.size()) {
              firstValidLaneIdx = li;
              haveFirstValidLane = true;
            }
          }
        }
        bool hasAgeZeroSupport = false;
        uint32_t contributingAgeMask = 0u;
        std::array<uint64_t, 8> contributingSequences{};
        uint32_t contributingDepth = 0u;
        if (haveFirstValidLane) {
          populateContributingSupport(
            history_[firstValidLaneIdx], depth, combinedAgeMask,
            hasAgeZeroSupport, contributingAgeMask,
            contributingSequences, contributingDepth);
        }
        if (!hasAgeZeroSupport) continue;

        if (!bestEval.detected && bestEval.jointStatistic < config_.minimumSubthresholdSnrLinear)
          continue;

        SubthresholdCandidate cand;
        cand.excessKm = delayBin * delayScaleKm;
        cand.rangeRateKmS = -bestDopHz * kSpeedOfLightKmS / double(refLane.frequencyHz);
        cand.rangeAccelKmS2 = bestAccelKmS2;
        cand.dopplerHz = bestDopHz;
        cand.delayBin = delayBin;
        cand.dopplerBin = double(r);
        cand.snrLinear = bestEval.jointStatistic;
        cand.snrDb = bestEval.snrDb;
        cand.noisePower = haveFirstValidLane
          ? bestEval.lanes[firstValidLaneIdx].noiseEstimate
          : bestEval.lanes.front().noiseEstimate;
        cand.coherence = bestEval.meanTemporalCoherence;
        cand.coherentDepth = depth;
        cand.contributingLanes = bestEval.contributingLanes;
        cand.motionSearchTrials = motionTrials;
        cand.captureEpoch = bestEval.captureEpoch;
        cand.firstSample = bestEval.newestFirstSample;
        cand.endSample = bestEval.newestEndSample;
        cand.passedJointCfar = bestEval.detected && hasAgeZeroSupport;
        cand.usedNoncoherentFallback = bestUsedNc;
        cand.statisticKind = bestUsedNc
          ? "noncoherent_integrated_cfar"
          : ((bestEval.contributingLanes > 1) ? "independent_lomax_sum" : "single_lane_cfar");
        cand.hasAgeZeroSupport = hasAgeZeroSupport;
        cand.contributingAgeMask = contributingAgeMask;
        cand.contributingSequences = contributingSequences;
        cand.contributingDepth = contributingDepth;
        for (const auto& l : bestEval.lanes) {
          if (l.valid) {
            cand.laneIds.push_back(l.laneId);
            cand.laneTrainingCells.push_back(l.trainingCount);
          }
        }
        if (cand.passedJointCfar) out.detections.push_back(cand);
        if (maxPool > 0u) {
          if (pool.size() < maxPool) {
            pool.push_back(std::move(cand));
            if (pool.size() == maxPool) {
              std::make_heap(pool.begin(), pool.end(), bySnrDesc);
            }
          } else if (bySnrDesc(cand, pool.front())) {
            std::pop_heap(pool.begin(), pool.end(), bySnrDesc);
            pool.back() = std::move(cand);
            std::push_heap(pool.begin(), pool.end(), bySnrDesc);
          }
        }
      }
    }

    std::sort(out.detections.begin(), out.detections.end(), bySnrDesc);
    std::sort(pool.begin(), pool.end(), bySnrDesc);
    out.subthresholdCandidates = std::move(pool);
    return out;
  }

private:
  struct StoredFrame
  {
    uint64_t captureEpoch = 0;
    uint64_t sequence = 0;
    uint64_t firstSample = 0;
    uint64_t endSample = 0;
    uint32_t captureSampleRateHz = 0;
    uint64_t localDftPhaseOriginTwiceSamples = 0;
    std::complex<double> pilotCorrection{1.0, 0.0};
    std::shared_ptr<const Map<std::complex<double>>> caf;
    std::string referenceConditioningIdentity;
    bool censored = false;
    double medianPower = 0.0;
    std::shared_ptr<const PhaseSnapshot> compactCaf;
    CafView view; // Points into one of the two immutable owners above.
  };

  static std::string normalizeConditioningIdentity(const std::string& id)
  {
    return id.empty() ? std::string("unknown") : id;
  }

  static bool isFrameActive(const StoredFrame& frame, const std::string& expectedCondId) noexcept
  {
    if (frame.censored) return false;
    if (!expectedCondId.empty()) {
      const std::string_view frameId = frame.referenceConditioningIdentity.empty()
        ? std::string_view("unknown")
        : std::string_view(frame.referenceConditioningIdentity);
      if (frameId != expectedCondId) return false;
    }
    return true;
  }

  static void populateContributingSupport(
    const std::deque<StoredFrame>& refHist,
    uint32_t totalDepth,
    uint32_t combinedAgeMask,
    bool& hasAgeZeroSupportOut,
    uint32_t& contributingAgeMaskOut,
    std::array<uint64_t, 8>& contributingSequencesOut,
    uint32_t& contributingDepthOut) noexcept
  {
    contributingAgeMaskOut = combinedAgeMask;
    hasAgeZeroSupportOut = ((combinedAgeMask & 1u) != 0u);
    contributingSequencesOut.fill(0u);
    contributingDepthOut = 0u;
    const uint32_t maxAge = std::min<uint32_t>(totalDepth, uint32_t(refHist.size()));
    for (uint32_t age = 0; age < maxAge && contributingDepthOut < 8u; ++age) {
      if ((combinedAgeMask & (1u << age)) != 0u) {
        contributingSequencesOut[contributingDepthOut++] = refHist[age].sequence;
      }
    }
  }

  static void classifyRateProvenance(
    const MultiLaneContinuationPrior& prior,
    const std::vector<LaneFisherSupport>& evalLaneSupports,
    uint64_t refFrequencyHz,
    int aHalf,
    int chosenIA,
    bool chirpFitNonFlat,
    double bestMargin,
    double runnerUpMargin,
    RateProvenance& provenanceOut,
    bool& identifiableOut) noexcept
  {
    if (prior.endpointModel == 0u && aHalf == 0) {
      provenanceOut = RateProvenance::ConstrainedZero;
      identifiableOut = false;
      return;
    }

    // Evaluate exact per-(lane, segment) Schur-complement Fisher information in reference
    // carrier units (eliminating each (lane, segment)'s own independent nuisance phase phi_{k,s}
    // and scaling each lane's (f, f_dot) by f_k / f_ref). Never pool union masks across lanes!
    ChirpFisherBounds evalFisher;
    if (prior.segmentDepth >= 2u) {
      evalFisher = computeMultiLaneSegmentedChirpFisherBounds(
        evalLaneSupports, refFrequencyHz, 0.0, 10.0, 1u);
    }

    if (aHalf > 0) {
      // Reject ambiguous opposite-sign or multi-peak chirp maxima: when a non-zero residual
      // rate wins (chosenIA != 0), require a strict uniqueness margin over every distinct
      // iA != chosenIA so symmetric double-peaked maxima retain detection while refusing
      // ambiguous acceleration feedback!
      const double ambigTol = 1e-4 * std::max(1.0, bestMargin);
      const bool chirpPeakUnique = (chosenIA == 0) ||
        !(runnerUpMargin >= 0.0 && (bestMargin - runnerUpMargin) <= ambigTol);
      if (prior.segmentDepth >= 2u && chirpFitNonFlat && chirpPeakUnique && evalFisher.rankSufficient) {
        provenanceOut = RateProvenance::MeasuredFit;
        identifiableOut = true;
        return;
      }
      provenanceOut = RateProvenance::InheritedPrior;
      identifiableOut = false;
      return;
    }
    // aHalf == 0 and endpointModel == 1:
    // Noncoherent 1-CPI-segment fallback (e.g. 8x1) or singleton-degraded evaluation segments
    // do not verify coherent phase curvature on the evaluation window and only inherit the prior rate.
    if (prior.segmentDepth >= 2u && prior.priorRateMeasured &&
        prior.priorFisherRankSufficient && evalFisher.rankSufficient) {
      provenanceOut = RateProvenance::MeasuredFit;
      identifiableOut = true;
    } else {
      provenanceOut = RateProvenance::InheritedPrior;
      identifiableOut = false;
    }
  }

  // Evaluation-local last-threshold reuse checked BEFORE std::vector construction,
  // sorting, and global mutex acquisition inside hot evaluation loops. Matches exact
  // pfa, trainingCells, weights, and segments (exact == equality, never quantized).
  struct LocalThresholdMemo
  {
    bool valid = false;
    double pfa = 0.0;
    std::vector<uint32_t> trainCells;
    std::vector<double> weights;
    std::vector<uint32_t> segments;
    double threshold = 0.0;

    double lookup(double reqPfa,
                  const std::vector<uint32_t>& reqTrain,
                  const std::vector<double>& reqWeights,
                  const std::vector<uint32_t>& reqSegments)
    {
      if (valid &&
          pfa == reqPfa &&
          trainCells == reqTrain &&
          weights == reqWeights &&
          segments == reqSegments) {
        return threshold;
      }
      const double thr = weightedCfarSumThreshold(reqPfa, reqTrain, reqWeights, reqSegments);
      pfa = reqPfa;
      trainCells = reqTrain;
      weights = reqWeights;
      segments = reqSegments;
      threshold = thr;
      valid = true;
      return thr;
    }

    double lookupUniform(double reqPfa, uint32_t count,
                         uint32_t trainVal, double weightVal, uint32_t segVal)
    {
      if (valid &&
          pfa == reqPfa &&
          trainCells.size() == count &&
          weights.size() == count &&
          segments.size() == count) {
        bool allMatch = true;
        for (uint32_t i = 0; i < count; ++i) {
          if (trainCells[i] != trainVal || weights[i] != weightVal || segments[i] != segVal) {
            allMatch = false;
            break;
          }
        }
        if (allMatch) return threshold;
      }
      valid = false;
      trainCells.assign(count, trainVal);
      weights.assign(count, weightVal);
      segments.assign(count, segVal);
      pfa = reqPfa;
      threshold = weightedCfarSumThreshold(reqPfa, trainCells, weights, segments);
      valid = true;
      return threshold;
    }
  };

  struct DopplerKernel
  {
    bool exactRow = false;
    uint32_t rowIndex = 0;
    std::vector<std::complex<double>> weights;
    // Factored uncentered Dirichlet form:
    //   weights[r] = factoredPre * (cotScaled[r] - i * factoredSign)
    // with exact power-of-two scaling (2^pExp) so |cotScaled[r]| <= 2 and
    // zero mantissa rounding is introduced by scaling.
    bool factored = false;
    std::complex<double> factoredPre{0.0, 0.0};
    double factoredSign = 0.0;
    std::vector<double> cotScaled;
  };

  static bool factoredDirichletEnabled() noexcept
  {
    static const bool enabled = []() noexcept {
      const char* env = std::getenv("VW_MCC_DISABLE_FACTORED");
      return !(env && env[0] == '1' && env[1] == '\0');
    }();
    return enabled;
  }

  struct FittedTrajectoryKernelCache
  {
    std::array<DopplerKernel, kMaximumDepth> ageKernels{};
    std::array<bool, kMaximumDepth> kernelValid{};
  };

  LaneCoherentSample evaluateLaneTrajectoryImpl(std::size_t laneIndex,
    const KinematicHypothesis& hyp, uint32_t depth,
    bool enforceSourceDomain,
    const std::string& expectedConditioningIdentity,
    FittedTrajectoryKernelCache* kernelCache) const
  {
    LaneCoherentSample out;
    if (laneIndex >= lanes_.size()) return out;
    out.laneId = lanes_[laneIndex].laneId;
    out.frequencyHz = lanes_[laneIndex].frequencyHz;
    if (depth == 0 || depth > kMaximumDepth ||
        history_[laneIndex].size() < depth)
      return out;

    const auto& lane = lanes_[laneIndex];
    const auto& hist = history_[laneIndex];

    std::array<double, kMaximumDepth> baseDelayBins{};
    std::array<double, kMaximumDepth> ageDelaySteps{};
    std::array<std::complex<double>, kMaximumDepth> ageRotations{};
    std::array<DopplerKernel, kMaximumDepth> localKernels{};
    auto& ageKernels = kernelCache ? kernelCache->ageKernels : localKernels;
    if (kernelCache) kernelCache->kernelValid.fill(false);
    std::array<bool, kMaximumDepth> frameActive{};
    double phaseCycles = 0.0;
    bool anyFractionalCol = false;
    uint32_t activeCount = 0u;
    double refDelayStep = 0.0;
    const double dopplerHz0 = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * hyp.rangeRateKmS;
    for (uint32_t age = 0; age < depth; ++age) {
      const auto& frame = hist[age];
      const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                           double(frame.captureSampleRateHz);
      const double rhoKm = hyp.excessKm + lane.calibratedDelayBiasKm +
                           hyp.rangeRateKmS * dtSec +
                           0.5 * hyp.rangeAccelKmS2 * dtSec * dtSec;
      const double rateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * dtSec;
      baseDelayBins[age] = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
      const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;

      if (age > 0) {
        const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                 double(hist[age - 1].captureSampleRateHz);
        const double prevRateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * prevDtSec;
        const double prevDopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * prevRateKmS;
        const double hopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                              double(frame.captureSampleRateHz);
        phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * hopSec;
      }

      if (!isFrameActive(frame, expectedConditioningIdentity)) {
        frameActive[age] = false;
        continue;
      }
      frameActive[age] = true;
      ++activeCount;

      if (enforceSourceDomain) {
        if (baseDelayBins[age] < double(config_.minimumDelayBin) ||
            std::abs(dopplerHz) < config_.minimumAbsDopplerHz)
          return out;
      }

      if (!buildDopplerKernel(frame.view, dopplerHz, config_.uncenteredDopplerDft, ageKernels[age]))
        return out;
      if (kernelCache) kernelCache->kernelValid[age] = true;
      const double delayStart = double(frame.view.delay()[0]);
      const double delayStep = delayStepBins(frame.view);
      if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return out;
      ageDelaySteps[age] = delayStep;
      if (!(refDelayStep > 0.0)) refDelayStep = delayStep;
      const double colF = (baseDelayBins[age] - delayStart) / delayStep;
      if (std::abs(colF - std::round(colF)) > 1e-9) anyFractionalCol = true;
      double originCycles = 0.0;
      if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
        const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                 (2.0 * double(lane.sampleRateHz));
        originCycles = (dopplerHz - dopplerHz0) * originSec;
      }
      ageRotations[age] = frame.pilotCorrection * std::polar(1.0,
        double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
    }

    const uint32_t minActive = std::max<uint32_t>(1u, (depth + 1u) / 2u);
    if (activeCount < minActive || !(refDelayStep > 0.0)) return out;

    const double invSqrtActive = 1.0 / std::sqrt(double(activeCount));
    const int g = int(scaledGuardCells(
      config_.guardCells, config_.minimumGuardRangeKm, lane.sampleRateHz, refDelayStep));
    const int tr = int(config_.trainingCells);
    const int effectiveGuard = anyFractionalCol ? std::max(g, 1) : g;
    const int stride = anyFractionalCol ? 2 : 1;
    const std::size_t totalCols = 1u + std::size_t(2 * tr);

    constexpr std::size_t kMaxBatchCols = 130u; // 1 CUT + 2 * 64 max trainingCells
    std::array<int, kMaxBatchCols> colOffsets{};
    colOffsets[0] = 0;
    {
      std::size_t ci = 1u;
      for (int side = -1; side <= 1; side += 2) {
        for (int j = 0; j < tr; ++j) {
          colOffsets[ci++] = side * (effectiveGuard + 1 + stride * j);
        }
      }
    }

    std::array<std::complex<double>, kMaxBatchCols> colAcc{};
    std::array<double, kMaxBatchCols> colPSum{};
    std::array<uint8_t, kMaxBatchCols> colOk{};
    for (std::size_t k = 0; k < totalCols; ++k) colOk[k] = 1u;

    std::array<double, kMaxBatchCols> delayBins{};
    std::array<std::complex<double>, kMaxBatchCols> sampledVals{};
    std::array<uint8_t, kMaxBatchCols> sampledValid{};

    for (uint32_t age = 0; age < depth; ++age) {
      if (!frameActive[age]) continue;
      const double baseBin = baseDelayBins[age];
      const double stepBin = ageDelaySteps[age];
      for (std::size_t k = 0; k < totalCols; ++k) {
        delayBins[k] = baseBin + double(colOffsets[k]) * stepBin;
      }
      sampleCafBatchWithKernel(
        hist[age].view, ageKernels[age], delayBins.data(), totalCols,
        sampledVals.data(), sampledValid.data());
      if (!sampledValid[0]) return out;
      const auto rot = ageRotations[age];
      for (std::size_t k = 0; k < totalCols; ++k) {
        if (!colOk[k]) continue;
        if (!sampledValid[k]) {
          colOk[k] = 0u;
          continue;
        }
        const auto rotated = sampledVals[k] * rot;
        colAcc[k] += rotated;
        colPSum[k] += std::norm(rotated);
      }
    }

    const std::complex<double> cutSum = colAcc[0] * invSqrtActive;
    const double cutPowerSum = colPSum[0];
    if (!std::isfinite(cutSum.real()) || !std::isfinite(cutSum.imag()) || !std::isfinite(cutPowerSum))
      return out;

    double trainSum = 0.0;
    double trainNcSum = 0.0;
    uint32_t trainCount = 0;
    for (std::size_t k = 1u; k < totalCols; ++k) {
      if (!colOk[k]) continue;
      const std::complex<double> neighbor = colAcc[k] * invSqrtActive;
      const double neighborPSum = colPSum[k];
      if (!std::isfinite(neighbor.real()) || !std::isfinite(neighbor.imag()) || !std::isfinite(neighborPSum))
        continue;
      const double p = std::norm(neighbor);
      if (std::isfinite(p) && p >= 0.0 && neighborPSum >= 0.0) {
        trainSum += p;
        trainNcSum += neighborPSum / double(activeCount);
        ++trainCount;
      }
    }
    if (trainCount < 2 || !(trainSum > 0.0)) return out;

    out.coherentSum = cutSum;
    out.power = std::norm(cutSum);
    out.noiseEstimate = trainSum / double(trainCount);
    out.snrLinear = out.power / out.noiseEstimate;
    out.noncoherentPower = cutPowerSum / double(activeCount);
    out.noncoherentSnrLinear = (trainNcSum > 0.0) ? (out.noncoherentPower / (trainNcSum / double(trainCount))) : 0.0;
    // out.power is already |acc|^2 / activeCount, so normalized temporal coherence in
    // [0, 1] is |acc|^2 / (activeCount * sum |z_i|^2) == out.power / cutPowerSum.
    out.temporalCoherence = cutPowerSum > 0.0 ? std::clamp(out.power / cutPowerSum, 0.0, 1.0) : 0.0;
    out.trainingCount = trainCount;
    out.activeFrames = activeCount;
    out.effectiveSegments = 1u;
    uint32_t ageMask = 0u;
    for (uint32_t age = 0; age < depth; ++age) {
      if (frameActive[age]) ageMask |= (1u << age);
    }
    out.contributingAgeMask = ageMask;
    out.perSegmentStudentized = false;
    out.valid = std::isfinite(out.snrLinear);
    return out;
  }

  // Hoisted Doppler-kernel & exact-stencil-deduplicated delay-column batch evaluator for
  // evaluateCuedSearchGate: prepares Doppler kernels, kernel norms, and phase rotations ONCE
  // across all `delayOffsetsKm` at the same Doppler hypothesis and projects all unique exact
  // interpolation stencils per (lane, age) CAF map in ONE row-major pass (bitwise identical
  // to calling evaluateLaneSegmentedTrajectory separately per delay column).
  std::vector<LaneCoherentSample> evaluateLaneDelayColumnBatch(
    std::size_t laneIndex,
    const KinematicHypothesis& baseHypAtDoppler,
    const std::vector<double>& delayOffsetsKm,
    uint32_t segments, uint32_t segmentDepth,
    bool enforceSourceDomain = false,
    const std::string& expectedConditioningIdentity = {}) const
  {
    const std::size_t nDelay = delayOffsetsKm.size();
    std::vector<LaneCoherentSample> results(nDelay);
    if (laneIndex >= lanes_.size() || nDelay == 0u) return results;
    for (auto& r : results) {
      r.laneId = lanes_[laneIndex].laneId;
      r.frequencyHz = lanes_[laneIndex].frequencyHz;
    }
    const SegmentSpec spec{segments, segmentDepth};
    const uint32_t totalDepth = spec.totalDepth();
    if (!spec.valid() || history_[laneIndex].size() < totalDepth) return results;

    const auto& lane = lanes_[laneIndex];
    const auto& hist = history_[laneIndex];

    // Step 1: Hoist ALL Doppler-only kinematics, kernels, kernel norms, and rotations ONCE!
    std::array<double, kMaximumDepth> ageDtSec{};
    std::array<double, kMaximumDepth> ageDelayStarts{};
    std::array<double, kMaximumDepth> ageDelaySteps{};
    std::array<double, kMaximumDepth> ageDopKernelNormSq{};
    std::array<std::complex<double>, kMaximumDepth> ageRotations{};
    std::array<DopplerKernel, kMaximumDepth> ageKernels{};
    std::array<bool, kMaximumDepth> frameActive{};
    double phaseCycles = 0.0;
    uint32_t totalActiveCount = 0u;
    double refDelayStep = 0.0;
    const double dopplerHz0 = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * baseHypAtDoppler.rangeRateKmS;

    for (uint32_t age = 0; age < totalDepth; ++age) {
      const auto& frame = hist[age];
      const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                           double(frame.captureSampleRateHz);
      ageDtSec[age] = dtSec;
      const double rateKmS = baseHypAtDoppler.rangeRateKmS + baseHypAtDoppler.rangeAccelKmS2 * dtSec;
      const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;

      if (age > 0) {
        const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                 double(hist[age - 1].captureSampleRateHz);
        const double prevRateKmS = baseHypAtDoppler.rangeRateKmS + baseHypAtDoppler.rangeAccelKmS2 * prevDtSec;
        const double prevDopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * prevRateKmS;
        const double hopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                              double(frame.captureSampleRateHz);
        phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * hopSec;
      }

      if (!isFrameActive(frame, expectedConditioningIdentity)) {
        frameActive[age] = false;
        continue;
      }
      frameActive[age] = true;
      ++totalActiveCount;

      if (enforceSourceDomain && std::abs(dopplerHz) < config_.minimumAbsDopplerHz)
        return results;

      if (!buildDopplerKernel(frame.view, dopplerHz, config_.uncenteredDopplerDft, ageKernels[age]))
        return results;
      const double delayStart = double(frame.view.delay()[0]);
      const double delayStep = delayStepBins(frame.view);
      if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return results;
      ageDelayStarts[age] = delayStart;
      ageDelaySteps[age] = delayStep;
      if (!(refDelayStep > 0.0)) refDelayStep = delayStep;

      double dopKernelNormSq = 1.0;
      if (!ageKernels[age].exactRow) {
        dopKernelNormSq = 0.0;
        for (const auto& w : ageKernels[age].weights) dopKernelNormSq += std::norm(w);
      }
      ageDopKernelNormSq[age] = dopKernelNormSq;

      double originCycles = 0.0;
      if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
        const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                 (2.0 * double(lane.sampleRateHz));
        originCycles = (dopplerHz - dopplerHz0) * originSec;
      }
      ageRotations[age] = frame.pilotCorrection * std::polar(1.0,
        double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
    }

    const uint32_t minTotalActive = std::max<uint32_t>(1u, (totalDepth + 1u) / 2u);
    if (totalActiveCount < minTotalActive || !(refDelayStep > 0.0)) return results;

    std::array<uint32_t, kMaximumDepth> segActiveCount{};
    std::array<double, kMaximumDepth> segInvSqrt{};
    uint32_t effectiveSegments = 0u;
    uint32_t commonAgeMask = 0u;
    if (segments == 1u) {
      segActiveCount[0] = totalActiveCount;
      segInvSqrt[0] = 1.0 / std::sqrt(double(totalActiveCount));
      effectiveSegments = 1u;
      for (uint32_t age = 0; age < totalDepth; ++age) {
        if (frameActive[age]) commonAgeMask |= (1u << age);
      }
    } else {
      for (uint32_t s = 0; s < segments; ++s) {
        uint32_t cnt = 0u;
        for (uint32_t l = 0; l < segmentDepth; ++l) {
          if (frameActive[s * segmentDepth + l]) ++cnt;
        }
        segActiveCount[s] = cnt;
        if (cnt > 0u) {
          segInvSqrt[s] = 1.0 / std::sqrt(double(cnt));
          ++effectiveSegments;
          for (uint32_t l = 0; l < segmentDepth; ++l) {
            const uint32_t age = s * segmentDepth + l;
            if (frameActive[age]) commonAgeMask |= (1u << age);
          }
        }
      }
      const uint32_t minEffSegs = std::max<uint32_t>(1u, (segments + 1u) / 2u);
      if (effectiveSegments < minEffSegs) return results;
    }

    const int g = int(scaledGuardCells(
      config_.guardCells, config_.minimumGuardRangeKm, lane.sampleRateHz, refDelayStep));
    const int tr = int(config_.trainingCells);
    const std::size_t totalCols = 1u + std::size_t(2 * tr);
    constexpr std::size_t kMaxBatchCols = 130u;
    std::array<int, kMaxBatchCols> colOffsetsExact{};
    std::array<int, kMaxBatchCols> colOffsetsFrac{};
    colOffsetsExact[0] = 0;
    colOffsetsFrac[0] = 0;
    {
      const int gFrac = std::max(g, 1);
      std::size_t ci = 1u;
      for (int side = -1; side <= 1; side += 2) {
        for (int j = 0; j < tr; ++j) {
          colOffsetsExact[ci] = side * (g + 1 + j);
          colOffsetsFrac[ci] = side * (gFrac + 1 + 2 * j);
          ++ci;
        }
      }
    }

    // Step 2: Per-delay-hypothesis delay bins, fractional flags, and segment noise variances.
    std::vector<std::array<double, kMaximumDepth>> baseDelayBins(nDelay);
    std::vector<std::array<double, kMaximumDepth>> segNoiseVar(nDelay);
    std::vector<uint8_t> delValid(nDelay, 1u);
    std::vector<uint8_t> delFrac(nDelay, 0u);
    bool anyDelValid = false;

    for (std::size_t d = 0; d < nDelay; ++d) {
      const double cellExcessKm = baseHypAtDoppler.excessKm + delayOffsetsKm[d];
      std::array<double, kMaximumDepth> ageNoiseVar{};
      bool ok = true;
      bool frac = false;
      for (uint32_t age = 0; age < totalDepth; ++age) {
        if (!frameActive[age]) continue;
        const double dtSec = ageDtSec[age];
        const double rhoKm = cellExcessKm + lane.calibratedDelayBiasKm +
                             baseHypAtDoppler.rangeRateKmS * dtSec +
                             0.5 * baseHypAtDoppler.rangeAccelKmS2 * dtSec * dtSec;
        const double bdb = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
        baseDelayBins[d][age] = bdb;
        if (enforceSourceDomain && bdb < double(config_.minimumDelayBin)) {
          ok = false;
          break;
        }
        const double colF = (bdb - ageDelayStarts[age]) / ageDelaySteps[age];
        const bool exactCol = (std::abs(colF - std::round(colF)) <= 1e-9);
        if (!exactCol) frac = true;
        if (segments > 1u) {
          const double fDelay = exactCol ? 0.0 : (colF - std::floor(colF));
          const double delayVar = (1.0 - fDelay) * (1.0 - fDelay) + fDelay * fDelay;
          ageNoiseVar[age] = std::max(1e-12, ageDopKernelNormSq[age] * delayVar);
        }
      }
      if (!ok) {
        delValid[d] = 0u;
        continue;
      }
      delFrac[d] = frac ? 1u : 0u;
      if (segments > 1u) {
        for (uint32_t s = 0; s < segments; ++s) {
          if (segActiveCount[s] == 0u) continue;
          double nv = 0.0;
          for (uint32_t l = 0; l < segmentDepth; ++l) {
            const uint32_t age = s * segmentDepth + l;
            if (frameActive[age]) nv += ageNoiseVar[age];
          }
          segNoiseVar[d][s] = std::max(1e-12, nv / double(segActiveCount[s]));
        }
      }
      anyDelValid = true;
    }
    if (!anyDelValid) return results;

    // Step 3: Reusable buffers for exact stencil deduplication & single-pass projection per age.
    const std::size_t totalReqs = nDelay * totalCols;
    std::vector<uint8_t> colOk(totalReqs, 1u);
    std::vector<int32_t> reqToUnique(totalReqs, -1);
    std::vector<uint32_t> uC0(totalReqs), uC1(totalReqs);
    std::vector<double> uW0(totalReqs), uWc(totalReqs);
    std::vector<uint8_t> uExact(totalReqs);
    std::vector<int32_t> uNext(totalReqs);
    std::vector<double> uAccRe(totalReqs), uAccIm(totalReqs);
    std::vector<std::complex<double>> uVal(totalReqs);
    std::vector<uint8_t> uValid(totalReqs);
    std::vector<int32_t> bucketHead;
    std::vector<uint32_t> touchedCols;
    touchedCols.reserve(totalReqs);

    auto projectAgeUniqueStencils = [&](uint32_t age) {
      const auto& map = hist[age].view;
      const auto& kernel = ageKernels[age];
      const uint32_t cols = uint32_t(map.cols());
      if (bucketHead.size() < cols) bucketHead.assign(cols, -1);
      touchedCols.clear();

      const double delayStart = ageDelayStarts[age];
      const double delayStep = ageDelaySteps[age];
      const double maxCol = double(cols - 1u);
      std::size_t nUnique = 0u;
      bool allExact = true;
      bool anyExact = false;

      for (std::size_t d = 0; d < nDelay; ++d) {
        if (!delValid[d]) continue;
        const int* offsets = delFrac[d] ? colOffsetsFrac.data() : colOffsetsExact.data();
        const double baseBin = baseDelayBins[d][age];
        const std::size_t baseIdx = d * totalCols;
        for (std::size_t k = 0; k < totalCols; ++k) {
          if (!colOk[baseIdx + k]) {
            reqToUnique[baseIdx + k] = -1;
            continue;
          }
          const double delayBin = baseBin + double(offsets[k]) * delayStep;
          const double colF = (delayBin - delayStart) / delayStep;
          if (!std::isfinite(colF) || colF < 0.0 || colF > maxCol) {
            reqToUnique[baseIdx + k] = -1;
            continue;
          }
          const double roundedCol = std::round(colF);
          const bool isExact = (std::abs(colF - roundedCol) <= 1e-12);
          uint32_t idx0 = 0u, idx1 = 0u;
          double lw0 = 1.0, lwc = 0.0;
          if (isExact) {
            idx0 = uint32_t(std::clamp<long long>(
              std::llround(roundedCol), 0LL, static_cast<long long>(cols - 1u)));
            idx1 = idx0;
          } else {
            idx0 = uint32_t(std::floor(colF));
            idx1 = std::min(cols - 1u, idx0 + 1u);
            lwc = colF - double(idx0);
            lw0 = 1.0 - lwc;
          }
          const uint8_t exByte = isExact ? 1u : 0u;
          int32_t foundU = -1;
          for (int32_t u = bucketHead[idx0]; u >= 0; u = uNext[u]) {
            if (uExact[u] == exByte && uC1[u] == idx1 && uW0[u] == lw0 && uWc[u] == lwc) {
              foundU = u;
              break;
            }
          }
          if (foundU < 0) {
            foundU = int32_t(nUnique);
            uC0[nUnique] = idx0;
            uC1[nUnique] = idx1;
            uW0[nUnique] = lw0;
            uWc[nUnique] = lwc;
            uExact[nUnique] = exByte;
            uNext[nUnique] = bucketHead[idx0];
            if (bucketHead[idx0] < 0) touchedCols.push_back(idx0);
            bucketHead[idx0] = foundU;
            if (isExact) anyExact = true;
            else allExact = false;
            ++nUnique;
          }
          reqToUnique[baseIdx + k] = foundU;
        }
      }
      for (uint32_t c : touchedCols) bucketHead[c] = -1;
      if (nUnique == 0u) return;

      for (std::size_t j = 0; j < nUnique; ++j) {
        uVal[j] = {0.0, 0.0};
        uValid[j] = 0u;
      }
      if (kernel.exactRow) {
        const auto& row = map.row(kernel.rowIndex);
        for (std::size_t j = 0; j < nUnique; ++j) {
          const std::complex<double> val = uExact[j]
            ? row[uC0[j]]
            : (row[uC0[j]] * uW0[j] + row[uC1[j]] * uWc[j]);
          if (std::isfinite(val.real()) && std::isfinite(val.imag())) {
            uVal[j] = val;
            uValid[j] = 1u;
          }
        }
        return;
      }

      std::fill(uAccRe.begin(), uAccRe.begin() + nUnique, 0.0);
      std::fill(uAccIm.begin(), uAccIm.begin() + nUnique, 0.0);
      const std::complex<double>* wPtr = kernel.weights.data();
      const uint32_t* c0P = uC0.data();
      const double* w0P = uW0.data();
      const double* wcP = uWc.data();
      const uint8_t* exP = uExact.data();
      double* accRe = uAccRe.data();
      double* accIm = uAccIm.data();

      accumulateColumns(map, wPtr, nUnique, c0P, w0P, wcP, exP, allExact, anyExact, accRe, accIm);

      for (std::size_t j = 0; j < nUnique; ++j) {
        const double re = accRe[j];
        const double im = accIm[j];
        if (std::isfinite(re) && std::isfinite(im)) {
          uVal[j] = {re, im};
          uValid[j] = 1u;
        }
      }
    };

    if (segments == 1u) {
      // Exact parity with evaluateLaneTrajectory:
      std::vector<std::complex<double>> colAcc(totalReqs, {0.0, 0.0});
      std::vector<double> colPSum(totalReqs, 0.0);

      for (uint32_t age = 0; age < totalDepth; ++age) {
        if (!frameActive[age]) continue;
        projectAgeUniqueStencils(age);
        const auto rot = ageRotations[age];
        for (std::size_t d = 0; d < nDelay; ++d) {
          if (!delValid[d]) continue;
          const std::size_t baseIdx = d * totalCols;
          const int32_t u0 = reqToUnique[baseIdx];
          if (u0 < 0 || !uValid[std::size_t(u0)]) {
            delValid[d] = 0u;
            continue;
          }
          for (std::size_t k = 0; k < totalCols; ++k) {
            if (!colOk[baseIdx + k]) continue;
            const int32_t u = reqToUnique[baseIdx + k];
            if (u < 0 || !uValid[std::size_t(u)]) {
              colOk[baseIdx + k] = 0u;
              continue;
            }
            const auto rotated = uVal[std::size_t(u)] * rot;
            colAcc[baseIdx + k] += rotated;
            colPSum[baseIdx + k] += std::norm(rotated);
          }
        }
      }

      const double invSqrtActive = segInvSqrt[0];
      for (std::size_t d = 0; d < nDelay; ++d) {
        if (!delValid[d]) continue;
        const std::size_t baseIdx = d * totalCols;
        const std::complex<double> cutSum = colAcc[baseIdx] * invSqrtActive;
        const double cutPowerSum = colPSum[baseIdx];
        if (!std::isfinite(cutSum.real()) || !std::isfinite(cutSum.imag()) || !std::isfinite(cutPowerSum))
          continue;

        double trainSum = 0.0;
        double trainNcSum = 0.0;
        uint32_t trainCount = 0u;
        for (std::size_t k = 1u; k < totalCols; ++k) {
          if (!colOk[baseIdx + k]) continue;
          const std::complex<double> neighbor = colAcc[baseIdx + k] * invSqrtActive;
          const double neighborPSum = colPSum[baseIdx + k];
          if (!std::isfinite(neighbor.real()) || !std::isfinite(neighbor.imag()) || !std::isfinite(neighborPSum))
            continue;
          const double p = std::norm(neighbor);
          if (std::isfinite(p) && p >= 0.0 && neighborPSum >= 0.0) {
            trainSum += p;
            trainNcSum += neighborPSum / double(totalActiveCount);
            ++trainCount;
          }
        }
        if (trainCount < 2u || !(trainSum > 0.0)) continue;

        auto& out = results[d];
        out.coherentSum = cutSum;
        out.power = std::norm(cutSum);
        out.noiseEstimate = trainSum / double(trainCount);
        out.snrLinear = out.power / out.noiseEstimate;
        out.noncoherentPower = cutPowerSum / double(totalActiveCount);
        out.noncoherentSnrLinear = (trainNcSum > 0.0)
          ? (out.noncoherentPower / (trainNcSum / double(trainCount))) : 0.0;
        out.temporalCoherence = cutPowerSum > 0.0
          ? std::clamp(out.power / cutPowerSum, 0.0, 1.0) : 0.0;
        out.trainingCount = trainCount;
        out.activeFrames = totalActiveCount;
        out.effectiveSegments = 1u;
        out.contributingAgeMask = commonAgeMask;
        out.perSegmentStudentized = false;
        out.valid = std::isfinite(out.snrLinear);
      }
      return results;
    }

    // Exact parity with evaluateLaneSegmentedTrajectory (segments > 1):
    const double invEffSegs = 1.0 / double(effectiveSegments);
    std::vector<std::array<double, kMaximumDepth>> colPerSegPow(totalReqs);
    std::vector<double> colSegPowerSum(totalReqs, 0.0);
    std::vector<double> colInPow(totalReqs, 0.0);
    std::vector<double> cutCohSum(nDelay, 0.0);
    std::vector<std::complex<double>> segAcc(totalReqs);
    std::vector<double> segInPow(totalReqs);

    for (uint32_t s = 0; s < segments; ++s) {
      if (segActiveCount[s] == 0u) continue;
      std::fill(segAcc.begin(), segAcc.end(), std::complex<double>{0.0, 0.0});
      std::fill(segInPow.begin(), segInPow.end(), 0.0);

      for (uint32_t l = 0; l < segmentDepth; ++l) {
        const uint32_t age = s * segmentDepth + l;
        if (!frameActive[age]) continue;
        projectAgeUniqueStencils(age);
        const auto rot = ageRotations[age];
        for (std::size_t d = 0; d < nDelay; ++d) {
          if (!delValid[d]) continue;
          const std::size_t baseIdx = d * totalCols;
          const int32_t u0 = reqToUnique[baseIdx];
          if (u0 < 0 || !uValid[std::size_t(u0)]) {
            delValid[d] = 0u;
            continue;
          }
          for (std::size_t k = 0; k < totalCols; ++k) {
            if (!colOk[baseIdx + k]) continue;
            const int32_t u = reqToUnique[baseIdx + k];
            if (u < 0 || !uValid[std::size_t(u)]) {
              colOk[baseIdx + k] = 0u;
              continue;
            }
            const auto rotated = uVal[std::size_t(u)] * rot;
            segAcc[baseIdx + k] += rotated;
            segInPow[baseIdx + k] += std::norm(rotated);
          }
        }
      }

      for (std::size_t d = 0; d < nDelay; ++d) {
        if (!delValid[d]) continue;
        const std::size_t baseIdx = d * totalCols;
        const double invS = segInvSqrt[s];
        const double sNv = segNoiseVar[d][s];
        for (std::size_t k = 0; k < totalCols; ++k) {
          if (!colOk[baseIdx + k]) continue;
          const double segP = std::norm(segAcc[baseIdx + k] * invS);
          if (!std::isfinite(segP) || !std::isfinite(segInPow[baseIdx + k])) {
            colOk[baseIdx + k] = 0u;
            continue;
          }
          const double normSegP = segP / sNv;
          colPerSegPow[baseIdx + k][s] = normSegP;
          colSegPowerSum[baseIdx + k] += normSegP;
          colInPow[baseIdx + k] += segInPow[baseIdx + k];
          if (k == 0u) {
            cutCohSum[d] += (segInPow[baseIdx] > 0.0)
              ? std::clamp(segP / segInPow[baseIdx], 0.0, 1.0) : 0.0;
          }
        }
        if (!colOk[baseIdx]) delValid[d] = 0u;
      }
    }

    for (std::size_t d = 0; d < nDelay; ++d) {
      if (!delValid[d]) continue;
      const std::size_t baseIdx = d * totalCols;
      const auto& cutPerSegPow = colPerSegPow[baseIdx];
      const double cutSegPow = colSegPowerSum[baseIdx] * invEffSegs;
      const double cutInPow = colInPow[baseIdx];
      const double cutSegCoh = cutCohSum[d] * invEffSegs;
      if (!std::isfinite(cutSegPow) || !std::isfinite(cutInPow)) continue;

      double trainSum = 0.0;
      std::array<double, kMaximumDepth> trainPerSegSum{};
      uint32_t trainCount = 0u;
      for (std::size_t k = 1u; k < totalCols; ++k) {
        if (!colOk[baseIdx + k]) continue;
        const double nbSegPow = colSegPowerSum[baseIdx + k] * invEffSegs;
        if (!std::isfinite(nbSegPow) || !std::isfinite(colInPow[baseIdx + k]) || !(nbSegPow >= 0.0))
          continue;
        trainSum += nbSegPow;
        for (uint32_t s = 0; s < segments; ++s) {
          if (segActiveCount[s] > 0u) trainPerSegSum[s] += colPerSegPow[baseIdx + k][s];
        }
        ++trainCount;
      }
      if (trainCount < 2u || !(trainSum > 0.0)) continue;

      auto& out = results[d];
      out.power = cutSegPow;
      out.noiseEstimate = trainSum / double(trainCount);
      if (config_.perSegmentStudentized) {
        double perSegRatioSum = 0.0;
        bool segOk = true;
        for (uint32_t s = 0; s < segments; ++s) {
          if (segActiveCount[s] == 0u) continue;
          if (!(trainPerSegSum[s] > 0.0) || !std::isfinite(trainPerSegSum[s])) {
            segOk = false;
            break;
          }
          perSegRatioSum += cutPerSegPow[s] / (trainPerSegSum[s] / double(trainCount));
        }
        if (!segOk) continue;
        out.snrLinear = perSegRatioSum;
        out.perSegmentStudentized = true;
      } else {
        out.snrLinear = out.power / out.noiseEstimate;
        out.perSegmentStudentized = false;
      }
      out.noncoherentPower = cutInPow / double(totalActiveCount);
      out.noncoherentSnrLinear = out.snrLinear;
      out.temporalCoherence = cutSegCoh;
      out.trainingCount = trainCount;
      out.activeFrames = totalActiveCount;
      out.effectiveSegments = effectiveSegments;
      out.contributingAgeMask = commonAgeMask;
      out.valid = std::isfinite(out.snrLinear);
    }
    return results;
  }

  // Fallback 2D stratified probe median across Doppler rows and positive-delay columns (delay > 0),
  // avoiding flat stride-aliasing onto column 0 (direct-path leakage).
  // Note: CAF-median gating is mildly data-dependent (computed from the same CAF map) unless an
  // independent external quality flag (LaneFrame::hasExternalRfiFlag / externalRfiCensored) is provided.
  static double estimateFrameMedianPower(const CafView& map) noexcept
  {
    const uint32_t rows = uint32_t(map.rows());
    const uint32_t cols = uint32_t(map.cols());
    if (rows == 0u || cols == 0u) return 0.0;

    std::vector<uint32_t> validCols;
    validCols.reserve(cols);
    for (uint32_t c = 0; c < cols; ++c) {
      if (delayBinAt(map, c) > 0.0) validCols.push_back(c);
    }
    if (validCols.empty()) {
      for (uint32_t c = 0; c < cols; ++c) validCols.push_back(c);
    }
    const uint32_t nValidCols = uint32_t(validCols.size());

    uint32_t nR = std::min<uint32_t>(rows, 8u);
    uint32_t nC = std::min<uint32_t>(nValidCols, std::max<uint32_t>(1u, 64u / nR));
    if (nC < 8u && nR < rows) {
      nR = std::min<uint32_t>(rows, std::max<uint32_t>(1u, 64u / nC));
    }

    std::array<double, 64> samples{};
    uint32_t count = 0u;
    for (uint32_t ir = 0; ir < nR && count < 64u; ++ir) {
      const uint32_t r = (nR == 1u)
        ? (rows / 2u)
        : uint32_t(((uint64_t(ir) * 2u + 1u) * uint64_t(rows)) / (2u * uint64_t(nR)));
      for (uint32_t ic = 0; ic < nC && count < 64u; ++ic) {
        const uint32_t vcIdx = (nC == 1u)
          ? (nValidCols / 2u)
          : uint32_t(((uint64_t(ic) * 2u + 1u) * uint64_t(nValidCols)) / (2u * uint64_t(nC)));
        const uint32_t c = validCols[vcIdx];
        const double p = std::norm(map.row(r)[c]);
        if (std::isfinite(p)) samples[count++] = p;
      }
    }
    if (count == 0u) return 0.0;
    const auto mid = samples.begin() + (count / 2u);
    std::nth_element(samples.begin(), mid, samples.begin() + count);
    return *mid;
  }

  static double delayStepBins(const CafView& map)
  {
    const uint32_t cols = uint32_t(map.cols());
    if (cols <= 1 || map.delay().empty()) return 1.0;
    if (map.delay().size() == cols)
      return double(map.delay().back() - map.delay().front()) / double(cols - 1);
    if (map.delay().size() == 2)
      return double(map.delay()[1] - map.delay()[0]) / double(cols - 1);
    return 1.0;
  }

  static double delayBinAt(const CafView& map, uint32_t col)
  {
    if (map.delay().size() == map.cols()) return double(map.delay()[col]);
    return double(map.delay()[0]) + double(col) * delayStepBins(map);
  }

  static double lomaxSurvival(double r, uint32_t m, uint32_t depth = 1) noexcept
  {
    if (r <= 0.0) return 1.0;
    if (depth == 1) {
      const double md = double(m);
      return std::exp(-md * std::log1p(r / md));
    }
    return detection::integrated_cfar::survival(r, m, depth);
  }

  static double lomaxPdf(double r, uint32_t m, uint32_t depth = 1) noexcept
  {
    if (r < 0.0) return 0.0;
    const double md = double(m);
    if (depth == 1)
      return std::exp(-(md + 1.0) * std::log1p(r / md));
    if (r == 0.0) return 0.0;
    const double d = double(depth);
    const double logNorm = std::lgamma((md + 1.0) * d) - std::lgamma(d) - std::lgamma(md * d) - std::log(md);
    return std::exp(logNorm + (d - 1.0) * std::log(r / md) - (md + 1.0) * d * std::log1p(r / md));
  }

  // Exact numerical convolution model for sums of independent F(2, 2*M_k)
  // (Lomax) random variables using 32-point Gauss-Legendre quadrature on
  // log-mapped coordinates and natural cubic splines of tail-rescaled PDFs.
  class LomaxSumModel
  {
  public:
    static constexpr std::size_t kGridPoints = 256;
    static constexpr std::array<double, 32> kGlNodes = {
      1.36806907525921506e-03, 7.19424422736586466e-03, 1.76188722062468051e-02, 3.25469620311301666e-02,
      5.18394221169739544e-02, 7.53161931337150148e-02, 1.02758102016028807e-01, 1.33908940629855144e-01,
      1.68477866534892384e-01, 2.06142121379618848e-01, 2.46550045533885320e-01, 2.89324361934682361e-01,
      3.34065698858936166e-01, 3.80356318873931454e-01, 4.27764019208601742e-01, 4.75846167156130817e-01,
      5.24153832843869183e-01, 5.72235980791398258e-01, 6.19643681126068491e-01, 6.65934301141063889e-01,
      7.10675638065317639e-01, 7.53449954466114624e-01, 7.93857878620381152e-01, 8.31522133465107616e-01,
      8.66091059370144856e-01, 8.97241897983971137e-01, 9.24683806866285041e-01, 9.48160577883025990e-01,
      9.67453037968869833e-01, 9.82381127793753195e-01, 9.92805755772634191e-01, 9.98631930924740785e-01
    };
    static constexpr std::array<double, 32> kGlWeights = {
      3.50930500473518089e-03, 8.13719736545324285e-03, 1.26960326546313642e-02, 1.71369314565108163e-02,
      2.14179490111134629e-02, 2.54990296311879798e-02, 2.93420467392677305e-02, 3.29111113881807998e-02,
      3.61728970544240996e-02, 3.90969478935350584e-02, 4.16559621134733118e-02, 4.38260465022018431e-02,
      4.55869393478818552e-02, 4.69221995404021930e-02, 4.78193600396372986e-02, 4.82700442573637881e-02,
      4.82700442573637881e-02, 4.78193600396372986e-02, 4.69221995404021930e-02, 4.55869393478818552e-02,
      4.38260465022018431e-02, 4.16559621134733118e-02, 3.90969478935350584e-02, 3.61728970544240996e-02,
      3.29111113881807998e-02, 2.93420467392677305e-02, 2.54990296311879798e-02, 2.14179490111134629e-02,
      1.71369314565108163e-02, 1.26960326546313642e-02, 8.13719736545324285e-03, 3.50930500473518089e-03
    };

    struct UniformCubicSpline
    {
      double dz = 1.0;
      double invDz = 1.0;
      std::size_t intervals = 0;
      std::vector<double> a, b, c, d;

      void build(double zMax, const std::vector<double>& y)
      {
        const std::size_t n = y.size() - 1;
        intervals = n;
        dz = zMax / double(n);
        invDz = 1.0 / dz;
        std::vector<double> diag(n + 1, 4.0 * dz);
        std::vector<double> rhs(n + 1, 0.0);
        diag[0] = 1.0;
        diag[n] = 1.0;
        for (std::size_t i = 1; i < n; ++i)
          rhs[i] = 3.0 * invDz * (y[i + 1] - 2.0 * y[i] + y[i - 1]);
        // Thomas tridiagonal solve with constant off-diagonal h = dz on interior rows.
        for (std::size_t i = 1; i < n; ++i) {
          const double sub = (i == 1) ? 0.0 : dz;
          const double w = sub / diag[i - 1];
          diag[i] -= w * dz;
          rhs[i] -= w * rhs[i - 1];
        }
        std::vector<double> m(n + 1, 0.0);
        for (std::size_t i = n - 1; i >= 1; --i)
          m[i] = (rhs[i] - dz * m[i + 1]) / diag[i];

        a.resize(n);
        b.resize(n);
        c.resize(n);
        d.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
          a[i] = y[i];
          b[i] = (y[i + 1] - y[i]) * invDz - dz * (2.0 * m[i] + m[i + 1]) / 3.0;
          c[i] = m[i];
          d[i] = (m[i + 1] - m[i]) / (3.0 * dz);
        }
      }

      double eval(double z) const noexcept
      {
        if (z <= 0.0) return a[0];
        const double pos = z * invDz;
        std::size_t idx = std::size_t(pos);
        if (idx >= intervals) idx = intervals - 1;
        const double dx = z - double(idx) * dz;
        return a[idx] + dx * (b[idx] + dx * (c[idx] + dx * d[idx]));
      }
    };

    LomaxSumModel(const std::vector<uint32_t>& sortedM, double tMax, uint32_t depth = 1)
      : LomaxSumModel(sortedM, std::vector<double>(sortedM.size(), 1.0),
                      std::vector<uint32_t>(sortedM.size(), depth), tMax)
    {}

    LomaxSumModel(const std::vector<uint32_t>& sortedM, const std::vector<double>& weights,
                  double tMax, uint32_t depth = 1)
      : LomaxSumModel(sortedM, weights, std::vector<uint32_t>(sortedM.size(), depth), tMax)
    {}

    LomaxSumModel(const std::vector<uint32_t>& sortedM, const std::vector<double>& weights,
                  const std::vector<uint32_t>& depths, double tMax)
      : ms_(sortedM),
        ws_(weights),
        depths_(depths)
    {
      double cMin = std::numeric_limits<double>::infinity();
      double cMax = 0.0;
      double minTailExp = std::numeric_limits<double>::infinity();
      for (std::size_t i = 0; i < ms_.size(); ++i) {
        const double ci = ws_[i] * double(ms_[i]);
        cMin = std::min(cMin, ci);
        cMax = std::max(cMax, ci);
        minTailExp = std::min(minTailExp, double(ms_[i]) * double(depths_[i]));
      }
      sScale_ = std::min(4.0, std::max(1e-4, cMin));
      cTail_ = std::max(1e-4, cMax);
      zMax_ = std::log1p(std::max(1e-6, tMax) / sScale_);
      const double maxLog = std::log1p(std::max(1e-6, tMax) / cTail_);
      scaleExp_ = std::min(minTailExp + 1.0, 400.0 / std::max(1e-9, maxLog));
      const std::size_t K = ms_.size();
      if (K <= 2) return;

      splines_.resize(K - 2);
      const double dz = zMax_ / double(kGridPoints - 1);
      std::vector<double> gVals(kGridPoints, 0.0);

      for (std::size_t k = 1; k + 1 < K; ++k) {
        const uint32_t mk = ms_[k];
        const uint32_t dk = depths_[k];
        const double mkd = double(mk);
        const double wk = ws_[k];
        const double ck = wk * mkd;
        gVals[0] = 0.0;
        for (std::size_t j = 1; j < kGridPoints; ++j) {
          const double z = double(j) * dz;
          const double u = sScale_ * std::expm1(z);
          const double half = 0.5 * u;

          const double z1Max = std::log1p(half / sScale_);
          const double z2Max = std::log1p(half / ck);
          double i1 = 0.0;
          double i2 = 0.0;
          for (std::size_t q = 0; q < 32; ++q) {
            const double wq = kGlWeights[q];
            const double z1 = z1Max * kGlNodes[q];
            const double x1 = sScale_ * std::expm1(z1);
            const double dx1 = sScale_ * std::exp(z1) * z1Max;
            i1 += wq * evalPartialPdf(k - 1, x1) * (lomaxPdf((u - x1) / wk, mk, dk) / wk) * dx1;

            const double z2 = z2Max * kGlNodes[q];
            const double y2 = ck * std::expm1(z2);
            // f_{wk,mk,D}(y2) * dy2 = (1/wk) * lomaxPdf(y2/wk) * (wk*mk*exp(z2)*z2Max)
            //                       = lomaxPdf(y2/wk) * mk * exp(z2) * z2Max
            const double f2dy2 = (dk == 1u)
              ? (mkd * std::exp(-mkd * z2) * z2Max)
              : (lomaxPdf(y2 / wk, mk, dk) * mkd * std::exp(z2) * z2Max);
            i2 += wq * f2dy2 * evalPartialPdf(k - 1, u - y2);
          }
          const double fU = std::max(0.0, i1 + i2);
          gVals[j] = fU * std::exp(scaleExp_ * std::log1p(u / cTail_));
        }
        splines_[k - 1].build(zMax_, gVals);
      }
    }

    // All-positive telescoping survival decomposition:
    //   P(sum_{j=1}^K w_j R_j > t) = S_1(t) + sum_{k=2}^K int_0^t f^{(k-1)}(x) S_k(t - x) dx
    // Zero catastrophic cancellation even at P_fa = 1e-15 and below.
    double survival(double t) const noexcept
    {
      if (t <= 0.0) return 1.0;
      double total = lomaxSurvival(t / ws_[0], ms_[0], depths_[0]);
      const double half = 0.5 * t;
      const double z1Max = std::log1p(half / sScale_);

      for (std::size_t k = 1; k < ms_.size(); ++k) {
        const uint32_t mk = ms_[k];
        const uint32_t dk = depths_[k];
        const double mkd = double(mk);
        const double wk = ws_[k];
        const double ck = wk * mkd;
        const double z2Max = std::log1p(half / ck);
        double i1 = 0.0;
        double i2 = 0.0;
        for (std::size_t q = 0; q < 32; ++q) {
          const double wq = kGlWeights[q];
          const double z1 = z1Max * kGlNodes[q];
          const double x1 = sScale_ * std::expm1(z1);
          const double dx1 = sScale_ * std::exp(z1) * z1Max;
          i1 += wq * evalPartialPdf(k - 1, x1) * lomaxSurvival((t - x1) / wk, mk, dk) * dx1;

          const double z2 = z2Max * kGlNodes[q];
          const double y2 = ck * std::expm1(z2);
          const double dy2 = ck * std::exp(z2) * z2Max;
          // S_{wk,mk}(y2) * dy2 for depth==1 is ck * exp(-(mk - 1)*z2) * z2Max
          const double s2dy2 = (dk == 1u)
            ? (ck * std::exp(-(mkd - 1.0) * z2) * z2Max)
            : (lomaxSurvival(y2 / wk, mk, dk) * dy2);
          i2 += wq * evalPartialPdf(k - 1, t - y2) * s2dy2;
        }
        total += i1 + i2;
      }
      return std::clamp(total, 0.0, 1.0);
    }

  private:
    double evalPartialPdf(std::size_t orderIdx, double u) const noexcept
    {
      if (orderIdx == 0) return lomaxPdf(u / ws_[0], ms_[0], depths_[0]) / ws_[0];
      if (u <= 0.0) return 0.0;
      const double z = std::log1p(u / sScale_);
      const double g = splines_[orderIdx - 1].eval(z);
      if (!(g > 0.0)) return 0.0;
      return g * std::exp(-scaleExp_ * std::log1p(u / cTail_));
    }

    std::vector<uint32_t> ms_;
    std::vector<double> ws_;
    std::vector<uint32_t> depths_;
    double cTail_ = 1.0;
    double sScale_ = 1.0;
    double zMax_ = 1.0;
    double scaleExp_ = 1.0;
    std::vector<UniformCubicSpline> splines_;
  };

  static bool dopplerInMapBounds(const CafView& map, double dopplerHz) noexcept
  {
    const uint32_t rows = uint32_t(map.rows());
    if (!rows || map.doppler().size() != rows) return false;
    if (rows == 1u) return true;
    const double d0 = map.doppler().front();
    const double dLast = map.doppler().back();
    const double dStep = (dLast - d0) / double(rows - 1u);
    if (std::abs(dStep) <= 1e-12 || !std::isfinite(dStep)) return false;
    const double rowF = (dopplerHz - d0) / dStep;
    return std::isfinite(rowF) && rowF >= 0.0 && rowF <= double(rows - 1u);
  }

  static bool buildDopplerKernel(
    const CafView& map, double dopplerHz,
    bool uncenteredDopplerDft, DopplerKernel& out)
  {
    out.factored = false;
    out.factoredPre = {0.0, 0.0};
    out.factoredSign = 0.0;
    out.cotScaled.clear();
    const uint32_t rows = uint32_t(map.rows());
    if (!rows || map.doppler().size() != rows) return false;
    if (rows == 1) {
      out.exactRow = true;
      out.rowIndex = 0;
      out.weights.clear();
      return true;
    }

    const double d0 = map.doppler().front();
    const double dLast = map.doppler().back();
    const double dStep = (dLast - d0) / double(rows - 1);
    if (std::abs(dStep) <= 1e-12 || !std::isfinite(dStep)) return false;
    const double rowF = (dopplerHz - d0) / dStep;
    if (!std::isfinite(rowF) || rowF < 0.0 || rowF > double(rows - 1)) return false;

    const double rounded = std::round(rowF);
    if (std::abs(rowF - rounded) <= 1e-12) {
      out.exactRow = true;
      out.rowIndex = uint32_t(std::clamp<long long>(std::llround(rounded), 0LL, static_cast<long long>(rows - 1)));
      out.weights.clear();
      return true;
    }

    // Exact finite-B DFT Dirichlet interpolation kernel:
    //   W[r] = (1/B) * sum_{m=0}^{B-1} exp(j * sign * 2*pi*(r - rowF)*m / B)
    //        = ((exp(-j*sign*2*pi*rowF) - 1) / (j*sign*2*B)) * exp(-j*sign*theta_r) / sin(theta_r)
    // where theta_r = pi * (r - rowF) / B.
    // For centered/phase-neutral DFT (uncenteredDopplerDft == false):
    //   W[r] = sin(pi*(r - rowF)) / (B * sin(theta_r)).
    out.exactRow = false;
    out.rowIndex = 0;
    out.weights.resize(rows);

    const double B = double(rows);
    const double sign = (dStep >= 0.0) ? 1.0 : -1.0;
    const double dTheta = kPi / B;
    const double stepRe = std::cos(dTheta);
    const double stepIm = std::sin(dTheta);
    const auto preUncentered = uncenteredDopplerDft
      ? (std::polar(1.0, -sign * 2.0 * kPi * rowF) - 1.0) /
      std::complex<double>{0.0, sign * 2.0 * B}
      : std::complex<double>{};
    const double preRe = preUncentered.real();
    const double preIm = preUncentered.imag();
    const double preCentered = uncenteredDopplerDft ? 0.0 : -std::sin(kPi * rowF) / B;

    std::complex<double>* __restrict__ wOut = out.weights.data();
    double pRe = std::cos(-kPi * rowF / B);
    double pIm = std::sin(-kPi * rowF / B);
    if (uncenteredDopplerDft) {
      const double negSign = -sign;
      // Power-of-two coefficient scaling: choose scale = 2^pExp ~ |preUncentered|
      // so cotScaled[r] = cot(theta_r) * scale has |cotScaled[r]| < 2 while
      // factoredPre = preUncentered / scale has max(|Re|, |Im|) in [0.5, 1.0),
      // avoiding near-pole overflow with zero rounding error from scaling.
      bool canFactor = false;
      double scalePow2 = 1.0;
      std::complex<double> fPre{0.0, 0.0};
      double fSign = 0.0;
      const double pMax = std::max(std::abs(preRe), std::abs(preIm));
      if (pMax > 0.0 && std::isfinite(pMax)) {
        int pExp = 0;
        (void)std::frexp(pMax, &pExp);
        const double sPow2 = std::ldexp(1.0, pExp);
        const double invSPow2 = std::ldexp(1.0, -pExp);
        const double fPreRe = preRe * invSPow2;
        const double fPreIm = preIm * invSPow2;
        const double fSignCand = sign * sPow2;
        if (sPow2 > 0.0 && std::isfinite(sPow2) && std::isfinite(invSPow2) &&
            std::isfinite(fPreRe) && std::isfinite(fPreIm) && std::isfinite(fSignCand)) {
          canFactor = true;
          scalePow2 = sPow2;
          fPre = {fPreRe, fPreIm};
          fSign = fSignCand;
          out.cotScaled.resize(rows);
        }
      }
      double* __restrict__ cOut = canFactor ? out.cotScaled.data() : nullptr;
      for (uint32_t r = 0; r < rows; ++r) {
        if (r > 0 && (r & 63u) == 0u) {
          const double th = kPi * (double(r) - rowF) / B;
          pRe = std::cos(th);
          pIm = std::sin(th);
        }
        const double sinTheta = pIm;
        if (std::abs(sinTheta) < 1e-14) {
          wOut[r] = {1.0, 0.0};
          canFactor = false;
        } else {
          const double cotTheta = pRe / sinTheta;
          wOut[r] = {preRe * cotTheta - preIm * negSign,
                     preRe * negSign + preIm * cotTheta};
          if (canFactor) {
            const double cScaled = cotTheta * scalePow2;
            if (!std::isfinite(cScaled) || std::abs(cScaled) > 4.0) {
              canFactor = false;
            } else {
              cOut[r] = cScaled;
            }
          }
        }
        const double nextRe = pRe * stepRe - pIm * stepIm;
        const double nextIm = pRe * stepIm + pIm * stepRe;
        pRe = nextRe;
        pIm = nextIm;
      }
      if (canFactor) {
        out.factored = true;
        out.factoredPre = fPre;
        out.factoredSign = fSign;
      } else {
        out.cotScaled.clear();
      }
    } else {
      for (uint32_t r = 0; r < rows; ++r) {
        if (r > 0 && (r & 63u) == 0u) {
          const double th = kPi * (double(r) - rowF) / B;
          pRe = std::cos(th);
          pIm = std::sin(th);
        }
        const double sinTheta = pIm;
        if (std::abs(sinTheta) < 1e-14) {
          wOut[r] = {1.0, 0.0};
        } else {
          wOut[r] = {((r & 1u) ? -preCentered : preCentered) / sinTheta, 0.0};
        }
        const double nextRe = pRe * stepRe - pIm * stepIm;
        const double nextIm = pRe * stepIm + pIm * stepRe;
        pRe = nextRe;
        pIm = nextIm;
      }
    }
    return true;
  }

  static std::optional<std::complex<double>> sampleCafWithKernel(
    const CafView& map, const DopplerKernel& kernel, double delayBin)
  {
    const uint32_t rows = uint32_t(map.rows());
    const uint32_t cols = uint32_t(map.cols());
    if (!rows || !cols || map.delay().empty()) return std::nullopt;

    const double delayStart = double(map.delay()[0]);
    const double delayStep = delayStepBins(map);
    if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return std::nullopt;
    const double colF = (delayBin - delayStart) / delayStep;
    if (!std::isfinite(colF) || colF < 0.0 || colF > double(cols - 1)) return std::nullopt;

    const double roundedCol = std::round(colF);
    const bool exactCol = (std::abs(colF - roundedCol) <= 1e-12);
    uint32_t c0 = 0;
    uint32_t c1 = 0;
    double wc = 0.0;
    double w0 = 1.0;
    if (exactCol) {
      c0 = uint32_t(std::clamp<long long>(std::llround(roundedCol), 0LL, static_cast<long long>(cols - 1)));
      c1 = c0;
    } else {
      c0 = uint32_t(std::floor(colF));
      c1 = std::min(cols - 1, c0 + 1);
      wc = colF - double(c0);
      w0 = 1.0 - wc;
    }

    std::complex<double> val{0.0, 0.0};
    if (kernel.exactRow) {
      const auto& row = map.row(kernel.rowIndex);
      val = exactCol ? row[c0] : (row[c0] * w0 + row[c1] * wc);
    } else {
      if (kernel.weights.size() != rows) return std::nullopt;
      if (exactCol) {
        for (uint32_t r = 0; r < rows; ++r)
          val += kernel.weights[r] * map.row(r)[c0];
      } else {
        for (uint32_t r = 0; r < rows; ++r) {
          const auto& row = map.row(r);
          val += kernel.weights[r] * (row[c0] * w0 + row[c1] * wc);
        }
      }
    }
    if (!std::isfinite(val.real()) || !std::isfinite(val.imag())) return std::nullopt;
    return val;
  }

  // Reentrancy-safe per-thread scratch storage for multi-trial gather & batching.
  struct MccGatherScratch
  {
    bool inUse = false;
    std::vector<double> xr;
    std::vector<double> xi;
  };

  struct MccMultiBatchScratch
  {
    bool inUse = false;
    std::vector<std::size_t> neTrials;
    std::vector<const std::complex<double>*> wPtrs;
    std::vector<const double*> cotPtrs;
    std::vector<double> sumRe;
    std::vector<double> sumIm;
    std::vector<uint32_t> c0;
    std::vector<uint32_t> c1;
    std::vector<double> w0;
    std::vector<double> wc;
    std::vector<uint8_t> exact;
    std::vector<uint8_t> valid;
    std::vector<std::size_t> origK;
    std::vector<uint32_t> vc0;
    std::vector<uint32_t> vc1;
    std::vector<double> vw0;
    std::vector<double> vwc;
    std::vector<uint8_t> vex;
    std::vector<int32_t> colToU;
    std::vector<uint32_t> uCols;
    std::vector<double> accRe;
    std::vector<double> accIm;
  };

  template<class Vec>
  static void ensureScratchSize(Vec& v, std::size_t needed)
  {
    if (v.size() < needed) v.resize(needed);
  }

  template<class Scratch>
  struct ScratchLease
  {
    Scratch* ptr = nullptr;
    std::optional<Scratch> fallback;
    explicit ScratchLease(Scratch& tls)
    {
      if (!tls.inUse) {
        tls.inUse = true;
        ptr = &tls;
      } else {
        fallback.emplace();
        ptr = &(*fallback);
      }
    }
    ~ScratchLease()
    {
      if (ptr && !fallback.has_value()) ptr->inUse = false;
    }
    ScratchLease(const ScratchLease&) = delete;
    ScratchLease& operator=(const ScratchLease&) = delete;
    Scratch& get() noexcept { return *ptr; }
  };

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
  static bool cpuSupportsAvx2() noexcept
  {
    static const bool supported = []() noexcept {
#if defined(__GNUC__) && !defined(__clang__)
      __builtin_cpu_init();
#endif
      return __builtin_cpu_supports("avx2") != 0;
    }();
    return supported;
  }

  __attribute__((target("avx2")))
  static void accumulateTrialsStrip4Avx2(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    const std::complex<double>* const* __restrict__ weights,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    for (std::size_t t = 0; t < numTrials; ++t) {
      const auto* __restrict__ w = weights[t] + row;
      const double w0r = w[0].real(), w0i = w[0].imag();
      const double w1r = w[1].real(), w1i = w[1].imag();
      const double w2r = w[2].real(), w2i = w[2].imag();
      const double w3r = w[3].real(), w3i = w[3].imag();
      const __m256d vw0r = _mm256_set1_pd(w0r), vw0i = _mm256_set1_pd(w0i);
      const __m256d vw1r = _mm256_set1_pd(w1r), vw1i = _mm256_set1_pd(w1i);
      const __m256d vw2r = _mm256_set1_pd(w2r), vw2i = _mm256_set1_pd(w2i);
      const __m256d vw3r = _mm256_set1_pd(w3r), vw3i = _mm256_set1_pd(w3i);
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 4u <= count; j += 4u) {
        __m256d x = _mm256_loadu_pd(ar + j);
        __m256d y = _mm256_loadu_pd(ai + j);
        {
          const __m256d p = _mm256_loadu_pd(xr0 + j);
          const __m256d q = _mm256_loadu_pd(xi0 + j);
          x = _mm256_add_pd(x, _mm256_sub_pd(_mm256_mul_pd(vw0r, p), _mm256_mul_pd(vw0i, q)));
          y = _mm256_add_pd(y, _mm256_add_pd(_mm256_mul_pd(vw0r, q), _mm256_mul_pd(vw0i, p)));
        }
        {
          const __m256d p = _mm256_loadu_pd(xr1 + j);
          const __m256d q = _mm256_loadu_pd(xi1 + j);
          x = _mm256_add_pd(x, _mm256_sub_pd(_mm256_mul_pd(vw1r, p), _mm256_mul_pd(vw1i, q)));
          y = _mm256_add_pd(y, _mm256_add_pd(_mm256_mul_pd(vw1r, q), _mm256_mul_pd(vw1i, p)));
        }
        {
          const __m256d p = _mm256_loadu_pd(xr2 + j);
          const __m256d q = _mm256_loadu_pd(xi2 + j);
          x = _mm256_add_pd(x, _mm256_sub_pd(_mm256_mul_pd(vw2r, p), _mm256_mul_pd(vw2i, q)));
          y = _mm256_add_pd(y, _mm256_add_pd(_mm256_mul_pd(vw2r, q), _mm256_mul_pd(vw2i, p)));
        }
        {
          const __m256d p = _mm256_loadu_pd(xr3 + j);
          const __m256d q = _mm256_loadu_pd(xi3 + j);
          x = _mm256_add_pd(x, _mm256_sub_pd(_mm256_mul_pd(vw3r, p), _mm256_mul_pd(vw3i, q)));
          y = _mm256_add_pd(y, _mm256_add_pd(_mm256_mul_pd(vw3r, q), _mm256_mul_pd(vw3i, p)));
        }
        _mm256_storeu_pd(ar + j, x);
        _mm256_storeu_pd(ai + j, y);
      }
      for (; j < count; ++j) {
        double x = ar[j], y = ai[j];
        {
          const double p = xr0[j], q = xi0[j];
          x += w0r * p - w0i * q;
          y += w0r * q + w0i * p;
        }
        {
          const double p = xr1[j], q = xi1[j];
          x += w1r * p - w1i * q;
          y += w1r * q + w1i * p;
        }
        {
          const double p = xr2[j], q = xi2[j];
          x += w2r * p - w2i * q;
          y += w2r * q + w2i * p;
        }
        {
          const double p = xr3[j], q = xi3[j];
          x += w3r * p - w3i * q;
          y += w3r * q + w3i * p;
        }
        ar[j] = x;
        ai[j] = y;
      }
    }
  }

  __attribute__((target("avx2")))
  static void accumulateTrialsStrip1Avx2(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    const std::complex<double>* const* __restrict__ weights,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    for (std::size_t t = 0; t < numTrials; ++t) {
      const auto w = weights[t][row];
      const double w0r = w.real(), w0i = w.imag();
      const __m256d vw0r = _mm256_set1_pd(w0r), vw0i = _mm256_set1_pd(w0i);
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 4u <= count; j += 4u) {
        __m256d x = _mm256_loadu_pd(ar + j);
        __m256d y = _mm256_loadu_pd(ai + j);
        const __m256d p = _mm256_loadu_pd(xr0 + j);
        const __m256d q = _mm256_loadu_pd(xi0 + j);
        x = _mm256_add_pd(x, _mm256_sub_pd(_mm256_mul_pd(vw0r, p), _mm256_mul_pd(vw0i, q)));
        y = _mm256_add_pd(y, _mm256_add_pd(_mm256_mul_pd(vw0r, q), _mm256_mul_pd(vw0i, p)));
        _mm256_storeu_pd(ar + j, x);
        _mm256_storeu_pd(ai + j, y);
      }
      for (; j < count; ++j) {
        const double p = xr0[j], q = xi0[j];
        ar[j] += w0r * p - w0i * q;
        ai[j] += w0r * q + w0i * p;
      }
    }
  }
#endif

#if defined(__aarch64__)
  static void accumulateTrialsStrip4Neon(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    const std::complex<double>* const* __restrict__ weights,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    std::size_t t = 0;
    for (; t + 2u <= numTrials; t += 2u) {
      const auto* __restrict__ wa = weights[t] + row;
      const auto* __restrict__ wb = weights[t + 1u] + row;
      const float64x2_t va0 = vld1q_f64(reinterpret_cast<const double*>(wa + 0));
      const float64x2_t va1 = vld1q_f64(reinterpret_cast<const double*>(wa + 1));
      const float64x2_t va2 = vld1q_f64(reinterpret_cast<const double*>(wa + 2));
      const float64x2_t va3 = vld1q_f64(reinterpret_cast<const double*>(wa + 3));
      const float64x2_t vb0 = vld1q_f64(reinterpret_cast<const double*>(wb + 0));
      const float64x2_t vb1 = vld1q_f64(reinterpret_cast<const double*>(wb + 1));
      const float64x2_t vb2 = vld1q_f64(reinterpret_cast<const double*>(wb + 2));
      const float64x2_t vb3 = vld1q_f64(reinterpret_cast<const double*>(wb + 3));
      double* __restrict__ arA = re + count * t;
      double* __restrict__ aiA = im + count * t;
      double* __restrict__ arB = arA + count;
      double* __restrict__ aiB = aiA + count;
      std::size_t j = 0;
      for (; j + 2u <= count; j += 2u) {
        float64x2_t xa = vld1q_f64(arA + j);
        float64x2_t ya = vld1q_f64(aiA + j);
        float64x2_t xb = vld1q_f64(arB + j);
        float64x2_t yb = vld1q_f64(aiB + j);
        {
          const float64x2_t p = vld1q_f64(xr0 + j);
          const float64x2_t q = vld1q_f64(xi0 + j);
          xa = vaddq_f64(xa, vsubq_f64(vmulq_laneq_f64(p, va0, 0), vmulq_laneq_f64(q, va0, 1)));
          ya = vaddq_f64(ya, vaddq_f64(vmulq_laneq_f64(q, va0, 0), vmulq_laneq_f64(p, va0, 1)));
          xb = vaddq_f64(xb, vsubq_f64(vmulq_laneq_f64(p, vb0, 0), vmulq_laneq_f64(q, vb0, 1)));
          yb = vaddq_f64(yb, vaddq_f64(vmulq_laneq_f64(q, vb0, 0), vmulq_laneq_f64(p, vb0, 1)));
        }
        {
          const float64x2_t p = vld1q_f64(xr1 + j);
          const float64x2_t q = vld1q_f64(xi1 + j);
          xa = vaddq_f64(xa, vsubq_f64(vmulq_laneq_f64(p, va1, 0), vmulq_laneq_f64(q, va1, 1)));
          ya = vaddq_f64(ya, vaddq_f64(vmulq_laneq_f64(q, va1, 0), vmulq_laneq_f64(p, va1, 1)));
          xb = vaddq_f64(xb, vsubq_f64(vmulq_laneq_f64(p, vb1, 0), vmulq_laneq_f64(q, vb1, 1)));
          yb = vaddq_f64(yb, vaddq_f64(vmulq_laneq_f64(q, vb1, 0), vmulq_laneq_f64(p, vb1, 1)));
        }
        {
          const float64x2_t p = vld1q_f64(xr2 + j);
          const float64x2_t q = vld1q_f64(xi2 + j);
          xa = vaddq_f64(xa, vsubq_f64(vmulq_laneq_f64(p, va2, 0), vmulq_laneq_f64(q, va2, 1)));
          ya = vaddq_f64(ya, vaddq_f64(vmulq_laneq_f64(q, va2, 0), vmulq_laneq_f64(p, va2, 1)));
          xb = vaddq_f64(xb, vsubq_f64(vmulq_laneq_f64(p, vb2, 0), vmulq_laneq_f64(q, vb2, 1)));
          yb = vaddq_f64(yb, vaddq_f64(vmulq_laneq_f64(q, vb2, 0), vmulq_laneq_f64(p, vb2, 1)));
        }
        {
          const float64x2_t p = vld1q_f64(xr3 + j);
          const float64x2_t q = vld1q_f64(xi3 + j);
          xa = vaddq_f64(xa, vsubq_f64(vmulq_laneq_f64(p, va3, 0), vmulq_laneq_f64(q, va3, 1)));
          ya = vaddq_f64(ya, vaddq_f64(vmulq_laneq_f64(q, va3, 0), vmulq_laneq_f64(p, va3, 1)));
          xb = vaddq_f64(xb, vsubq_f64(vmulq_laneq_f64(p, vb3, 0), vmulq_laneq_f64(q, vb3, 1)));
          yb = vaddq_f64(yb, vaddq_f64(vmulq_laneq_f64(q, vb3, 0), vmulq_laneq_f64(p, vb3, 1)));
        }
        vst1q_f64(arA + j, xa);
        vst1q_f64(aiA + j, ya);
        vst1q_f64(arB + j, xb);
        vst1q_f64(aiB + j, yb);
      }
      if (j < count) {
        double xa = arA[j], ya = aiA[j];
        double xb = arB[j], yb = aiB[j];
        const double a0r = vgetq_lane_f64(va0, 0), a0i = vgetq_lane_f64(va0, 1);
        const double a1r = vgetq_lane_f64(va1, 0), a1i = vgetq_lane_f64(va1, 1);
        const double a2r = vgetq_lane_f64(va2, 0), a2i = vgetq_lane_f64(va2, 1);
        const double a3r = vgetq_lane_f64(va3, 0), a3i = vgetq_lane_f64(va3, 1);
        const double b0r = vgetq_lane_f64(vb0, 0), b0i = vgetq_lane_f64(vb0, 1);
        const double b1r = vgetq_lane_f64(vb1, 0), b1i = vgetq_lane_f64(vb1, 1);
        const double b2r = vgetq_lane_f64(vb2, 0), b2i = vgetq_lane_f64(vb2, 1);
        const double b3r = vgetq_lane_f64(vb3, 0), b3i = vgetq_lane_f64(vb3, 1);
        {
          const double p = xr0[j], q = xi0[j];
          xa += a0r * p - a0i * q; ya += a0r * q + a0i * p;
          xb += b0r * p - b0i * q; yb += b0r * q + b0i * p;
        }
        {
          const double p = xr1[j], q = xi1[j];
          xa += a1r * p - a1i * q; ya += a1r * q + a1i * p;
          xb += b1r * p - b1i * q; yb += b1r * q + b1i * p;
        }
        {
          const double p = xr2[j], q = xi2[j];
          xa += a2r * p - a2i * q; ya += a2r * q + a2i * p;
          xb += b2r * p - b2i * q; yb += b2r * q + b2i * p;
        }
        {
          const double p = xr3[j], q = xi3[j];
          xa += a3r * p - a3i * q; ya += a3r * q + a3i * p;
          xb += b3r * p - b3i * q; yb += b3r * q + b3i * p;
        }
        arA[j] = xa; aiA[j] = ya;
        arB[j] = xb; aiB[j] = yb;
      }
    }
    if (t < numTrials) {
      const auto* __restrict__ w = weights[t] + row;
      const float64x2_t vw0 = vld1q_f64(reinterpret_cast<const double*>(w + 0));
      const float64x2_t vw1 = vld1q_f64(reinterpret_cast<const double*>(w + 1));
      const float64x2_t vw2 = vld1q_f64(reinterpret_cast<const double*>(w + 2));
      const float64x2_t vw3 = vld1q_f64(reinterpret_cast<const double*>(w + 3));
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 2u <= count; j += 2u) {
        float64x2_t x = vld1q_f64(ar + j);
        float64x2_t y = vld1q_f64(ai + j);
        {
          const float64x2_t p = vld1q_f64(xr0 + j);
          const float64x2_t q = vld1q_f64(xi0 + j);
          x = vaddq_f64(x, vsubq_f64(vmulq_laneq_f64(p, vw0, 0), vmulq_laneq_f64(q, vw0, 1)));
          y = vaddq_f64(y, vaddq_f64(vmulq_laneq_f64(q, vw0, 0), vmulq_laneq_f64(p, vw0, 1)));
        }
        {
          const float64x2_t p = vld1q_f64(xr1 + j);
          const float64x2_t q = vld1q_f64(xi1 + j);
          x = vaddq_f64(x, vsubq_f64(vmulq_laneq_f64(p, vw1, 0), vmulq_laneq_f64(q, vw1, 1)));
          y = vaddq_f64(y, vaddq_f64(vmulq_laneq_f64(q, vw1, 0), vmulq_laneq_f64(p, vw1, 1)));
        }
        {
          const float64x2_t p = vld1q_f64(xr2 + j);
          const float64x2_t q = vld1q_f64(xi2 + j);
          x = vaddq_f64(x, vsubq_f64(vmulq_laneq_f64(p, vw2, 0), vmulq_laneq_f64(q, vw2, 1)));
          y = vaddq_f64(y, vaddq_f64(vmulq_laneq_f64(q, vw2, 0), vmulq_laneq_f64(p, vw2, 1)));
        }
        {
          const float64x2_t p = vld1q_f64(xr3 + j);
          const float64x2_t q = vld1q_f64(xi3 + j);
          x = vaddq_f64(x, vsubq_f64(vmulq_laneq_f64(p, vw3, 0), vmulq_laneq_f64(q, vw3, 1)));
          y = vaddq_f64(y, vaddq_f64(vmulq_laneq_f64(q, vw3, 0), vmulq_laneq_f64(p, vw3, 1)));
        }
        vst1q_f64(ar + j, x);
        vst1q_f64(ai + j, y);
      }
      if (j < count) {
        double x = ar[j], y = ai[j];
        const double w0r = vgetq_lane_f64(vw0, 0), w0i = vgetq_lane_f64(vw0, 1);
        const double w1r = vgetq_lane_f64(vw1, 0), w1i = vgetq_lane_f64(vw1, 1);
        const double w2r = vgetq_lane_f64(vw2, 0), w2i = vgetq_lane_f64(vw2, 1);
        const double w3r = vgetq_lane_f64(vw3, 0), w3i = vgetq_lane_f64(vw3, 1);
        {
          const double p = xr0[j], q = xi0[j];
          x += w0r * p - w0i * q; y += w0r * q + w0i * p;
        }
        {
          const double p = xr1[j], q = xi1[j];
          x += w1r * p - w1i * q; y += w1r * q + w1i * p;
        }
        {
          const double p = xr2[j], q = xi2[j];
          x += w2r * p - w2i * q; y += w2r * q + w2i * p;
        }
        {
          const double p = xr3[j], q = xi3[j];
          x += w3r * p - w3i * q; y += w3r * q + w3i * p;
        }
        ar[j] = x; ai[j] = y;
      }
    }
  }

  static void accumulateTrialsStrip1Neon(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    const std::complex<double>* const* __restrict__ weights,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    for (std::size_t t = 0; t < numTrials; ++t) {
      const float64x2_t vw0 = vld1q_f64(reinterpret_cast<const double*>(weights[t] + row));
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 2u <= count; j += 2u) {
        float64x2_t x = vld1q_f64(ar + j);
        float64x2_t y = vld1q_f64(ai + j);
        const float64x2_t p = vld1q_f64(xr0 + j);
        const float64x2_t q = vld1q_f64(xi0 + j);
        x = vaddq_f64(x, vsubq_f64(vmulq_laneq_f64(p, vw0, 0), vmulq_laneq_f64(q, vw0, 1)));
        y = vaddq_f64(y, vaddq_f64(vmulq_laneq_f64(q, vw0, 0), vmulq_laneq_f64(p, vw0, 1)));
        vst1q_f64(ar + j, x);
        vst1q_f64(ai + j, y);
      }
      if (j < count) {
        const double w0r = vgetq_lane_f64(vw0, 0), w0i = vgetq_lane_f64(vw0, 1);
        const double p = xr0[j], q = xi0[j];
        ar[j] += w0r * p - w0i * q;
        ai[j] += w0r * q + w0i * p;
      }
    }
  }
#endif

  static void accumulateTrialsStrip4Scalar(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    const std::complex<double>* const* __restrict__ weights,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    for (std::size_t t = 0; t < numTrials; ++t) {
      const auto* __restrict__ w = weights[t] + row;
      const double w0r = w[0].real(), w0i = w[0].imag();
      const double w1r = w[1].real(), w1i = w[1].imag();
      const double w2r = w[2].real(), w2i = w[2].imag();
      const double w3r = w[3].real(), w3i = w[3].imag();
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      for (std::size_t j = 0; j < count; ++j) {
        double x = ar[j], y = ai[j];
        {
          const double p = xr0[j], q = xi0[j];
          x += w0r * p - w0i * q;
          y += w0r * q + w0i * p;
        }
        {
          const double p = xr1[j], q = xi1[j];
          x += w1r * p - w1i * q;
          y += w1r * q + w1i * p;
        }
        {
          const double p = xr2[j], q = xi2[j];
          x += w2r * p - w2i * q;
          y += w2r * q + w2i * p;
        }
        {
          const double p = xr3[j], q = xi3[j];
          x += w3r * p - w3i * q;
          y += w3r * q + w3i * p;
        }
        ar[j] = x;
        ai[j] = y;
      }
    }
  }

  static void accumulateTrialsStrip1Scalar(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    const std::complex<double>* const* __restrict__ weights,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    for (std::size_t t = 0; t < numTrials; ++t) {
      const auto w = weights[t][row];
      const double w0r = w.real(), w0i = w.imag();
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      for (std::size_t j = 0; j < count; ++j) {
        const double p = xr0[j], q = xi0[j];
        ar[j] += w0r * p - w0i * q;
        ai[j] += w0r * q + w0i * p;
      }
    }
  }

  template<class RowsContainer>
  static void accumulateColumnsImpl(
    const RowsContainer& data, uint32_t rows,
    const std::complex<double>* __restrict__ weights, std::size_t count,
    const uint32_t* __restrict__ c0, const double* __restrict__ w0,
    const double* __restrict__ wc, const uint8_t* __restrict__ exact,
    bool allExact, bool anyExact,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    using Cell = typename RowsContainer::value_type::value_type;
    constexpr uint32_t strip = 4u;
    uint32_t r = 0;
    for (; rows - r >= strip; r += strip) {
      const Cell* __restrict__ r0 = data[r + 0u].data();
      const Cell* __restrict__ r1 = data[r + 1u].data();
      const Cell* __restrict__ r2 = data[r + 2u].data();
      const Cell* __restrict__ r3 = data[r + 3u].data();
      // Snapshot invariant complex weights into scalars before the column loop
      // so the compiler keeps all 4 weights in registers across every column.
      const double w0r = weights[r + 0u].real(), w0i = weights[r + 0u].imag();
      const double w1r = weights[r + 1u].real(), w1i = weights[r + 1u].imag();
      const double w2r = weights[r + 2u].real(), w2i = weights[r + 2u].imag();
      const double w3r = weights[r + 3u].real(), w3i = weights[r + 3u].imag();
      if (allExact) {
        for (std::size_t j = 0; j < count; ++j) {
          const uint32_t col = c0[j];
          double ar = re[j], ai = im[j];
          {
            const std::complex<double> p = r0[col];
            ar += w0r * p.real() - w0i * p.imag();
            ai += w0r * p.imag() + w0i * p.real();
          }
          {
            const std::complex<double> p = r1[col];
            ar += w1r * p.real() - w1i * p.imag();
            ai += w1r * p.imag() + w1i * p.real();
          }
          {
            const std::complex<double> p = r2[col];
            ar += w2r * p.real() - w2i * p.imag();
            ai += w2r * p.imag() + w2i * p.real();
          }
          {
            const std::complex<double> p = r3[col];
            ar += w3r * p.real() - w3i * p.imag();
            ai += w3r * p.imag() + w3i * p.real();
          }
          re[j] = ar;
          im[j] = ai;
        }
      } else if (!anyExact) {
        for (std::size_t j = 0; j < count; ++j) {
          const uint32_t col = c0[j];
          const double left = w0[j], right = wc[j];
          double ar = re[j], ai = im[j];
          {
            const std::complex<double> p = r0[col], q = r0[col + 1u];
            const double x = p.real() * left + q.real() * right;
            const double y = p.imag() * left + q.imag() * right;
            ar += w0r * x - w0i * y;
            ai += w0r * y + w0i * x;
          }
          {
            const std::complex<double> p = r1[col], q = r1[col + 1u];
            const double x = p.real() * left + q.real() * right;
            const double y = p.imag() * left + q.imag() * right;
            ar += w1r * x - w1i * y;
            ai += w1r * y + w1i * x;
          }
          {
            const std::complex<double> p = r2[col], q = r2[col + 1u];
            const double x = p.real() * left + q.real() * right;
            const double y = p.imag() * left + q.imag() * right;
            ar += w2r * x - w2i * y;
            ai += w2r * y + w2i * x;
          }
          {
            const std::complex<double> p = r3[col], q = r3[col + 1u];
            const double x = p.real() * left + q.real() * right;
            const double y = p.imag() * left + q.imag() * right;
            ar += w3r * x - w3i * y;
            ai += w3r * y + w3i * x;
          }
          re[j] = ar;
          im[j] = ai;
        }
      } else {
        for (std::size_t j = 0; j < count; ++j) {
          const uint32_t col = c0[j];
          double ar = re[j], ai = im[j];
          if (exact[j]) {
            {
              const std::complex<double> p = r0[col];
              ar += w0r * p.real() - w0i * p.imag();
              ai += w0r * p.imag() + w0i * p.real();
            }
            {
              const std::complex<double> p = r1[col];
              ar += w1r * p.real() - w1i * p.imag();
              ai += w1r * p.imag() + w1i * p.real();
            }
            {
              const std::complex<double> p = r2[col];
              ar += w2r * p.real() - w2i * p.imag();
              ai += w2r * p.imag() + w2i * p.real();
            }
            {
              const std::complex<double> p = r3[col];
              ar += w3r * p.real() - w3i * p.imag();
              ai += w3r * p.imag() + w3i * p.real();
            }
          } else {
            const double left = w0[j], right = wc[j];
            {
              const std::complex<double> p = r0[col], q = r0[col + 1u];
              const double x = p.real() * left + q.real() * right;
              const double y = p.imag() * left + q.imag() * right;
              ar += w0r * x - w0i * y;
              ai += w0r * y + w0i * x;
            }
            {
              const std::complex<double> p = r1[col], q = r1[col + 1u];
              const double x = p.real() * left + q.real() * right;
              const double y = p.imag() * left + q.imag() * right;
              ar += w1r * x - w1i * y;
              ai += w1r * y + w1i * x;
            }
            {
              const std::complex<double> p = r2[col], q = r2[col + 1u];
              const double x = p.real() * left + q.real() * right;
              const double y = p.imag() * left + q.imag() * right;
              ar += w2r * x - w2i * y;
              ai += w2r * y + w2i * x;
            }
            {
              const std::complex<double> p = r3[col], q = r3[col + 1u];
              const double x = p.real() * left + q.real() * right;
              const double y = p.imag() * left + q.imag() * right;
              ar += w3r * x - w3i * y;
              ai += w3r * y + w3i * x;
            }
          }
          re[j] = ar;
          im[j] = ai;
        }
      }
    }
    for (; r < rows; ++r) {
      const Cell* __restrict__ row = data[r].data();
      const double wr = weights[r].real(), wi = weights[r].imag();
      if (allExact) {
        for (std::size_t j = 0; j < count; ++j) {
          const std::complex<double> p = row[c0[j]];
          re[j] += wr * p.real() - wi * p.imag();
          im[j] += wr * p.imag() + wi * p.real();
        }
      } else if (!anyExact) {
        for (std::size_t j = 0; j < count; ++j) {
          const uint32_t col = c0[j];
          const std::complex<double> p = row[col], q = row[col + 1u];
          const double x = p.real() * w0[j] + q.real() * wc[j];
          const double y = p.imag() * w0[j] + q.imag() * wc[j];
          re[j] += wr * x - wi * y;
          im[j] += wr * y + wi * x;
        }
      } else {
        for (std::size_t j = 0; j < count; ++j) {
          const uint32_t col = c0[j];
          const std::complex<double> p = row[col];
          double x = p.real(), y = p.imag();
          if (!exact[j]) {
            const std::complex<double> q = row[col + 1u];
            x = x * w0[j] + q.real() * wc[j];
            y = y * w0[j] + q.imag() * wc[j];
          }
          re[j] += wr * x - wi * y;
          im[j] += wr * y + wi * x;
        }
      }
    }
  }

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
  __attribute__((target("avx2")))
  static void accumulateSumStrip4Avx2(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    double* __restrict__ sumRe, double* __restrict__ sumIm) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    std::size_t j = 0;
    for (; j + 4u <= count; j += 4u) {
      __m256d sr = _mm256_loadu_pd(sumRe + j);
      __m256d si = _mm256_loadu_pd(sumIm + j);
      sr = _mm256_add_pd(sr, _mm256_loadu_pd(xr0 + j));
      si = _mm256_add_pd(si, _mm256_loadu_pd(xi0 + j));
      sr = _mm256_add_pd(sr, _mm256_loadu_pd(xr1 + j));
      si = _mm256_add_pd(si, _mm256_loadu_pd(xi1 + j));
      sr = _mm256_add_pd(sr, _mm256_loadu_pd(xr2 + j));
      si = _mm256_add_pd(si, _mm256_loadu_pd(xi2 + j));
      sr = _mm256_add_pd(sr, _mm256_loadu_pd(xr3 + j));
      si = _mm256_add_pd(si, _mm256_loadu_pd(xi3 + j));
      _mm256_storeu_pd(sumRe + j, sr);
      _mm256_storeu_pd(sumIm + j, si);
    }
    for (; j < count; ++j) {
      double sr = sumRe[j], si = sumIm[j];
      sr += xr0[j]; si += xi0[j];
      sr += xr1[j]; si += xi1[j];
      sr += xr2[j]; si += xi2[j];
      sr += xr3[j]; si += xi3[j];
      sumRe[j] = sr;
      sumIm[j] = si;
    }
  }

  __attribute__((target("avx2")))
  static void accumulateSumStrip1Avx2(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    double* __restrict__ sumRe, double* __restrict__ sumIm) noexcept
  {
    std::size_t j = 0;
    for (; j + 4u <= count; j += 4u) {
      _mm256_storeu_pd(sumRe + j, _mm256_add_pd(_mm256_loadu_pd(sumRe + j), _mm256_loadu_pd(xr0 + j)));
      _mm256_storeu_pd(sumIm + j, _mm256_add_pd(_mm256_loadu_pd(sumIm + j), _mm256_loadu_pd(xi0 + j)));
    }
    for (; j < count; ++j) {
      sumRe[j] += xr0[j];
      sumIm[j] += xi0[j];
    }
  }

  __attribute__((target("avx2")))
  static void accumulateTrialsFactoredStrip4Avx2(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    const double* const* __restrict__ cots,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    for (std::size_t t = 0; t < numTrials; ++t) {
      const double* __restrict__ c = cots[t] + row;
      const double c0 = c[0], c1 = c[1], c2 = c[2], c3 = c[3];
      const __m256d vc0 = _mm256_set1_pd(c0);
      const __m256d vc1 = _mm256_set1_pd(c1);
      const __m256d vc2 = _mm256_set1_pd(c2);
      const __m256d vc3 = _mm256_set1_pd(c3);
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 4u <= count; j += 4u) {
        __m256d x = _mm256_loadu_pd(ar + j);
        __m256d y = _mm256_loadu_pd(ai + j);
        x = _mm256_add_pd(x, _mm256_mul_pd(vc0, _mm256_loadu_pd(xr0 + j)));
        y = _mm256_add_pd(y, _mm256_mul_pd(vc0, _mm256_loadu_pd(xi0 + j)));
        x = _mm256_add_pd(x, _mm256_mul_pd(vc1, _mm256_loadu_pd(xr1 + j)));
        y = _mm256_add_pd(y, _mm256_mul_pd(vc1, _mm256_loadu_pd(xi1 + j)));
        x = _mm256_add_pd(x, _mm256_mul_pd(vc2, _mm256_loadu_pd(xr2 + j)));
        y = _mm256_add_pd(y, _mm256_mul_pd(vc2, _mm256_loadu_pd(xi2 + j)));
        x = _mm256_add_pd(x, _mm256_mul_pd(vc3, _mm256_loadu_pd(xr3 + j)));
        y = _mm256_add_pd(y, _mm256_mul_pd(vc3, _mm256_loadu_pd(xi3 + j)));
        _mm256_storeu_pd(ar + j, x);
        _mm256_storeu_pd(ai + j, y);
      }
      for (; j < count; ++j) {
        double x = ar[j], y = ai[j];
        x += c0 * xr0[j]; y += c0 * xi0[j];
        x += c1 * xr1[j]; y += c1 * xi1[j];
        x += c2 * xr2[j]; y += c2 * xi2[j];
        x += c3 * xr3[j]; y += c3 * xi3[j];
        ar[j] = x;
        ai[j] = y;
      }
    }
  }

  __attribute__((target("avx2")))
  static void accumulateTrialsFactoredStrip1Avx2(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    const double* const* __restrict__ cots,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    for (std::size_t t = 0; t < numTrials; ++t) {
      const double c0 = cots[t][row];
      const __m256d vc0 = _mm256_set1_pd(c0);
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 4u <= count; j += 4u) {
        _mm256_storeu_pd(ar + j, _mm256_add_pd(_mm256_loadu_pd(ar + j), _mm256_mul_pd(vc0, _mm256_loadu_pd(xr0 + j))));
        _mm256_storeu_pd(ai + j, _mm256_add_pd(_mm256_loadu_pd(ai + j), _mm256_mul_pd(vc0, _mm256_loadu_pd(xi0 + j))));
      }
      for (; j < count; ++j) {
        ar[j] += c0 * xr0[j];
        ai[j] += c0 * xi0[j];
      }
    }
  }
#endif

#if defined(__aarch64__)
  static void accumulateSumStrip4Neon(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    double* __restrict__ sumRe, double* __restrict__ sumIm) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    std::size_t j = 0;
    for (; j + 2u <= count; j += 2u) {
      float64x2_t sr = vld1q_f64(sumRe + j);
      float64x2_t si = vld1q_f64(sumIm + j);
      sr = vaddq_f64(sr, vld1q_f64(xr0 + j));
      si = vaddq_f64(si, vld1q_f64(xi0 + j));
      sr = vaddq_f64(sr, vld1q_f64(xr1 + j));
      si = vaddq_f64(si, vld1q_f64(xi1 + j));
      sr = vaddq_f64(sr, vld1q_f64(xr2 + j));
      si = vaddq_f64(si, vld1q_f64(xi2 + j));
      sr = vaddq_f64(sr, vld1q_f64(xr3 + j));
      si = vaddq_f64(si, vld1q_f64(xi3 + j));
      vst1q_f64(sumRe + j, sr);
      vst1q_f64(sumIm + j, si);
    }
    if (j < count) {
      double sr = sumRe[j], si = sumIm[j];
      sr += xr0[j]; si += xi0[j];
      sr += xr1[j]; si += xi1[j];
      sr += xr2[j]; si += xi2[j];
      sr += xr3[j]; si += xi3[j];
      sumRe[j] = sr;
      sumIm[j] = si;
    }
  }

  static void accumulateSumStrip1Neon(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    double* __restrict__ sumRe, double* __restrict__ sumIm) noexcept
  {
    std::size_t j = 0;
    for (; j + 2u <= count; j += 2u) {
      vst1q_f64(sumRe + j, vaddq_f64(vld1q_f64(sumRe + j), vld1q_f64(xr0 + j)));
      vst1q_f64(sumIm + j, vaddq_f64(vld1q_f64(sumIm + j), vld1q_f64(xi0 + j)));
    }
    if (j < count) {
      sumRe[j] += xr0[j];
      sumIm[j] += xi0[j];
    }
  }

  static void accumulateTrialsFactoredStrip4Neon(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    const double* const* __restrict__ cots,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    std::size_t t = 0;
    for (; t + 4u <= numTrials; t += 4u) {
      const double* __restrict__ ca = cots[t + 0u] + row;
      const double* __restrict__ cb = cots[t + 1u] + row;
      const double* __restrict__ cc = cots[t + 2u] + row;
      const double* __restrict__ cd = cots[t + 3u] + row;
      const float64x2_t va01 = vld1q_f64(ca + 0u), va23 = vld1q_f64(ca + 2u);
      const float64x2_t vb01 = vld1q_f64(cb + 0u), vb23 = vld1q_f64(cb + 2u);
      const float64x2_t vc01 = vld1q_f64(cc + 0u), vc23 = vld1q_f64(cc + 2u);
      const float64x2_t vd01 = vld1q_f64(cd + 0u), vd23 = vld1q_f64(cd + 2u);
      double* __restrict__ arA = re + count * t;
      double* __restrict__ aiA = im + count * t;
      double* __restrict__ arB = arA + count;
      double* __restrict__ aiB = aiA + count;
      double* __restrict__ arC = arB + count;
      double* __restrict__ aiC = aiB + count;
      double* __restrict__ arD = arC + count;
      double* __restrict__ aiD = aiC + count;
      std::size_t j = 0;
      for (; j + 2u <= count; j += 2u) {
        float64x2_t xa = vld1q_f64(arA + j), ya = vld1q_f64(aiA + j);
        float64x2_t xb = vld1q_f64(arB + j), yb = vld1q_f64(aiB + j);
        float64x2_t xc = vld1q_f64(arC + j), yc = vld1q_f64(aiC + j);
        float64x2_t xd = vld1q_f64(arD + j), yd = vld1q_f64(aiD + j);
        {
          const float64x2_t p = vld1q_f64(xr0 + j), q = vld1q_f64(xi0 + j);
          xa = vaddq_f64(xa, vmulq_laneq_f64(p, va01, 0)); ya = vaddq_f64(ya, vmulq_laneq_f64(q, va01, 0));
          xb = vaddq_f64(xb, vmulq_laneq_f64(p, vb01, 0)); yb = vaddq_f64(yb, vmulq_laneq_f64(q, vb01, 0));
          xc = vaddq_f64(xc, vmulq_laneq_f64(p, vc01, 0)); yc = vaddq_f64(yc, vmulq_laneq_f64(q, vc01, 0));
          xd = vaddq_f64(xd, vmulq_laneq_f64(p, vd01, 0)); yd = vaddq_f64(yd, vmulq_laneq_f64(q, vd01, 0));
        }
        {
          const float64x2_t p = vld1q_f64(xr1 + j), q = vld1q_f64(xi1 + j);
          xa = vaddq_f64(xa, vmulq_laneq_f64(p, va01, 1)); ya = vaddq_f64(ya, vmulq_laneq_f64(q, va01, 1));
          xb = vaddq_f64(xb, vmulq_laneq_f64(p, vb01, 1)); yb = vaddq_f64(yb, vmulq_laneq_f64(q, vb01, 1));
          xc = vaddq_f64(xc, vmulq_laneq_f64(p, vc01, 1)); yc = vaddq_f64(yc, vmulq_laneq_f64(q, vc01, 1));
          xd = vaddq_f64(xd, vmulq_laneq_f64(p, vd01, 1)); yd = vaddq_f64(yd, vmulq_laneq_f64(q, vd01, 1));
        }
        {
          const float64x2_t p = vld1q_f64(xr2 + j), q = vld1q_f64(xi2 + j);
          xa = vaddq_f64(xa, vmulq_laneq_f64(p, va23, 0)); ya = vaddq_f64(ya, vmulq_laneq_f64(q, va23, 0));
          xb = vaddq_f64(xb, vmulq_laneq_f64(p, vb23, 0)); yb = vaddq_f64(yb, vmulq_laneq_f64(q, vb23, 0));
          xc = vaddq_f64(xc, vmulq_laneq_f64(p, vc23, 0)); yc = vaddq_f64(yc, vmulq_laneq_f64(q, vc23, 0));
          xd = vaddq_f64(xd, vmulq_laneq_f64(p, vd23, 0)); yd = vaddq_f64(yd, vmulq_laneq_f64(q, vd23, 0));
        }
        {
          const float64x2_t p = vld1q_f64(xr3 + j), q = vld1q_f64(xi3 + j);
          xa = vaddq_f64(xa, vmulq_laneq_f64(p, va23, 1)); ya = vaddq_f64(ya, vmulq_laneq_f64(q, va23, 1));
          xb = vaddq_f64(xb, vmulq_laneq_f64(p, vb23, 1)); yb = vaddq_f64(yb, vmulq_laneq_f64(q, vb23, 1));
          xc = vaddq_f64(xc, vmulq_laneq_f64(p, vc23, 1)); yc = vaddq_f64(yc, vmulq_laneq_f64(q, vc23, 1));
          xd = vaddq_f64(xd, vmulq_laneq_f64(p, vd23, 1)); yd = vaddq_f64(yd, vmulq_laneq_f64(q, vd23, 1));
        }
        vst1q_f64(arA + j, xa); vst1q_f64(aiA + j, ya);
        vst1q_f64(arB + j, xb); vst1q_f64(aiB + j, yb);
        vst1q_f64(arC + j, xc); vst1q_f64(aiC + j, yc);
        vst1q_f64(arD + j, xd); vst1q_f64(aiD + j, yd);
      }
      if (j < count) {
        const double p0 = xr0[j], q0 = xi0[j];
        const double p1 = xr1[j], q1 = xi1[j];
        const double p2 = xr2[j], q2 = xi2[j];
        const double p3 = xr3[j], q3 = xi3[j];
        const double a0 = vgetq_lane_f64(va01, 0), a1 = vgetq_lane_f64(va01, 1);
        const double a2 = vgetq_lane_f64(va23, 0), a3 = vgetq_lane_f64(va23, 1);
        const double b0 = vgetq_lane_f64(vb01, 0), b1 = vgetq_lane_f64(vb01, 1);
        const double b2 = vgetq_lane_f64(vb23, 0), b3 = vgetq_lane_f64(vb23, 1);
        const double c0 = vgetq_lane_f64(vc01, 0), c1 = vgetq_lane_f64(vc01, 1);
        const double c2 = vgetq_lane_f64(vc23, 0), c3 = vgetq_lane_f64(vc23, 1);
        const double d0 = vgetq_lane_f64(vd01, 0), d1 = vgetq_lane_f64(vd01, 1);
        const double d2 = vgetq_lane_f64(vd23, 0), d3 = vgetq_lane_f64(vd23, 1);
        arA[j] = (((arA[j] + a0 * p0) + a1 * p1) + a2 * p2) + a3 * p3;
        aiA[j] = (((aiA[j] + a0 * q0) + a1 * q1) + a2 * q2) + a3 * q3;
        arB[j] = (((arB[j] + b0 * p0) + b1 * p1) + b2 * p2) + b3 * p3;
        aiB[j] = (((aiB[j] + b0 * q0) + b1 * q1) + b2 * q2) + b3 * q3;
        arC[j] = (((arC[j] + c0 * p0) + c1 * p1) + c2 * p2) + c3 * p3;
        aiC[j] = (((aiC[j] + c0 * q0) + c1 * q1) + c2 * q2) + c3 * q3;
        arD[j] = (((arD[j] + d0 * p0) + d1 * p1) + d2 * p2) + d3 * p3;
        aiD[j] = (((aiD[j] + d0 * q0) + d1 * q1) + d2 * q2) + d3 * q3;
      }
    }
    for (; t < numTrials; ++t) {
      const double* __restrict__ c = cots[t] + row;
      const float64x2_t vc01 = vld1q_f64(c + 0u), vc23 = vld1q_f64(c + 2u);
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 2u <= count; j += 2u) {
        float64x2_t x = vld1q_f64(ar + j), y = vld1q_f64(ai + j);
        x = vaddq_f64(x, vmulq_laneq_f64(vld1q_f64(xr0 + j), vc01, 0));
        y = vaddq_f64(y, vmulq_laneq_f64(vld1q_f64(xi0 + j), vc01, 0));
        x = vaddq_f64(x, vmulq_laneq_f64(vld1q_f64(xr1 + j), vc01, 1));
        y = vaddq_f64(y, vmulq_laneq_f64(vld1q_f64(xi1 + j), vc01, 1));
        x = vaddq_f64(x, vmulq_laneq_f64(vld1q_f64(xr2 + j), vc23, 0));
        y = vaddq_f64(y, vmulq_laneq_f64(vld1q_f64(xi2 + j), vc23, 0));
        x = vaddq_f64(x, vmulq_laneq_f64(vld1q_f64(xr3 + j), vc23, 1));
        y = vaddq_f64(y, vmulq_laneq_f64(vld1q_f64(xi3 + j), vc23, 1));
        vst1q_f64(ar + j, x);
        vst1q_f64(ai + j, y);
      }
      if (j < count) {
        const double c0 = vgetq_lane_f64(vc01, 0), c1 = vgetq_lane_f64(vc01, 1);
        const double c2 = vgetq_lane_f64(vc23, 0), c3 = vgetq_lane_f64(vc23, 1);
        ar[j] = (((ar[j] + c0 * xr0[j]) + c1 * xr1[j]) + c2 * xr2[j]) + c3 * xr3[j];
        ai[j] = (((ai[j] + c0 * xi0[j]) + c1 * xi1[j]) + c2 * xi2[j]) + c3 * xi3[j];
      }
    }
  }

  static void accumulateTrialsFactoredStrip1Neon(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    const double* const* __restrict__ cots,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    for (std::size_t t = 0; t < numTrials; ++t) {
      const double c0 = cots[t][row];
      const float64x2_t vc0 = vdupq_n_f64(c0);
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      std::size_t j = 0;
      for (; j + 2u <= count; j += 2u) {
        vst1q_f64(ar + j, vaddq_f64(vld1q_f64(ar + j), vmulq_f64(vc0, vld1q_f64(xr0 + j))));
        vst1q_f64(ai + j, vaddq_f64(vld1q_f64(ai + j), vmulq_f64(vc0, vld1q_f64(xi0 + j))));
      }
      if (j < count) {
        ar[j] += c0 * xr0[j];
        ai[j] += c0 * xi0[j];
      }
    }
  }
#endif

  static void accumulateSumStrip4Scalar(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    double* __restrict__ sumRe, double* __restrict__ sumIm) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    for (std::size_t j = 0; j < count; ++j) {
      double sr = sumRe[j], si = sumIm[j];
      sr += xr0[j]; si += xi0[j];
      sr += xr1[j]; si += xi1[j];
      sr += xr2[j]; si += xi2[j];
      sr += xr3[j]; si += xi3[j];
      sumRe[j] = sr;
      sumIm[j] = si;
    }
  }

  static void accumulateSumStrip1Scalar(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    double* __restrict__ sumRe, double* __restrict__ sumIm) noexcept
  {
    for (std::size_t j = 0; j < count; ++j) {
      sumRe[j] += xr0[j];
      sumIm[j] += xi0[j];
    }
  }

  static void accumulateTrialsFactoredStrip4Scalar(
    std::size_t count, std::size_t stride,
    const double* xr, const double* xi,
    const double* const* __restrict__ cots,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    const double* __restrict__ xr0 = xr;
    const double* __restrict__ xr1 = xr + stride;
    const double* __restrict__ xr2 = xr + stride * 2u;
    const double* __restrict__ xr3 = xr + stride * 3u;
    const double* __restrict__ xi0 = xi;
    const double* __restrict__ xi1 = xi + stride;
    const double* __restrict__ xi2 = xi + stride * 2u;
    const double* __restrict__ xi3 = xi + stride * 3u;
    for (std::size_t t = 0; t < numTrials; ++t) {
      const double* __restrict__ c = cots[t] + row;
      const double c0 = c[0], c1 = c[1], c2 = c[2], c3 = c[3];
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      for (std::size_t j = 0; j < count; ++j) {
        double x = ar[j], y = ai[j];
        x += c0 * xr0[j]; y += c0 * xi0[j];
        x += c1 * xr1[j]; y += c1 * xi1[j];
        x += c2 * xr2[j]; y += c2 * xi2[j];
        x += c3 * xr3[j]; y += c3 * xi3[j];
        ar[j] = x;
        ai[j] = y;
      }
    }
  }

  static void accumulateTrialsFactoredStrip1Scalar(
    std::size_t count,
    const double* __restrict__ xr0, const double* __restrict__ xi0,
    const double* const* __restrict__ cots,
    std::size_t numTrials, uint32_t row,
    double* __restrict__ re, double* __restrict__ im) noexcept
  {
    for (std::size_t t = 0; t < numTrials; ++t) {
      const double c0 = cots[t][row];
      double* __restrict__ ar = re + count * t;
      double* __restrict__ ai = im + count * t;
      for (std::size_t j = 0; j < count; ++j) {
        ar[j] += c0 * xr0[j];
        ai[j] += c0 * xi0[j];
      }
    }
  }

  // Factored + legacy mixed accumulation sharing a single 4-row strip gather:
  // factored trials [0, nFactored) share one unweighted sum S = sum_r X_r and
  // accumulate real-weighted dot products A_t = sum_r cotScaled[t][r] * X_r;
  // remaining legacy trials [nFactored, nFactored + nLegacy) use full complex weights.
  template<class Gather>
  static void accumulateTrialsMixed(uint32_t rows, std::size_t count,
    const double* const* cotPtrs, std::size_t nFactored,
    const std::complex<double>* const* legacyWeights, std::size_t nLegacy,
    Gather gather, double* re, double* im,
    double* __restrict__ sumRe, double* __restrict__ sumIm)
  {
    if (nFactored == 0u) {
      accumulateTrials(rows, count, legacyWeights, nLegacy, gather, re, im);
      return;
    }
    constexpr uint32_t strip = 4u;
    const std::size_t stride = (count + 3u) & ~std::size_t(3u);
    thread_local MccGatherScratch tlsGather;
    ScratchLease<MccGatherScratch> gatherLease(tlsGather);
    auto& scratch = gatherLease.get();
    const std::size_t needed = stride * strip;
    ensureScratchSize(scratch.xr, needed);
    ensureScratchSize(scratch.xi, needed);
    double* xr = scratch.xr.data();
    double* xi = scratch.xi.data();
    double* xr0 = xr;
    double* xr1 = xr + stride;
    double* xr2 = xr + stride * 2u;
    double* xr3 = xr + stride * 3u;
    double* xi0 = xi;
    double* xi1 = xi + stride;
    double* xi2 = xi + stride * 2u;
    double* xi3 = xi + stride * 3u;
    double* legRe = re + count * nFactored;
    double* legIm = im + count * nFactored;

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
    const bool useAvx2 = cpuSupportsAvx2();
#endif

    uint32_t r = 0;
    for (; rows - r >= strip; r += strip) {
      gather(r + 0u, xr0, xi0);
      gather(r + 1u, xr1, xi1);
      gather(r + 2u, xr2, xi2);
      gather(r + 3u, xr3, xi3);
#if defined(__aarch64__)
      accumulateSumStrip4Neon(count, stride, xr, xi, sumRe, sumIm);
      accumulateTrialsFactoredStrip4Neon(count, stride, xr, xi, cotPtrs, nFactored, r, re, im);
      if (nLegacy)
        accumulateTrialsStrip4Neon(count, stride, xr, xi, legacyWeights, nLegacy, r, legRe, legIm);
#elif (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
      if (useAvx2) {
        accumulateSumStrip4Avx2(count, stride, xr, xi, sumRe, sumIm);
        accumulateTrialsFactoredStrip4Avx2(count, stride, xr, xi, cotPtrs, nFactored, r, re, im);
        if (nLegacy)
          accumulateTrialsStrip4Avx2(count, stride, xr, xi, legacyWeights, nLegacy, r, legRe, legIm);
      } else {
        accumulateSumStrip4Scalar(count, stride, xr, xi, sumRe, sumIm);
        accumulateTrialsFactoredStrip4Scalar(count, stride, xr, xi, cotPtrs, nFactored, r, re, im);
        if (nLegacy)
          accumulateTrialsStrip4Scalar(count, stride, xr, xi, legacyWeights, nLegacy, r, legRe, legIm);
      }
#else
      accumulateSumStrip4Scalar(count, stride, xr, xi, sumRe, sumIm);
      accumulateTrialsFactoredStrip4Scalar(count, stride, xr, xi, cotPtrs, nFactored, r, re, im);
      if (nLegacy)
        accumulateTrialsStrip4Scalar(count, stride, xr, xi, legacyWeights, nLegacy, r, legRe, legIm);
#endif
    }
    for (; r < rows; ++r) {
      gather(r, xr0, xi0);
#if defined(__aarch64__)
      accumulateSumStrip1Neon(count, xr0, xi0, sumRe, sumIm);
      accumulateTrialsFactoredStrip1Neon(count, xr0, xi0, cotPtrs, nFactored, r, re, im);
      if (nLegacy)
        accumulateTrialsStrip1Neon(count, xr0, xi0, legacyWeights, nLegacy, r, legRe, legIm);
#elif (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
      if (useAvx2) {
        accumulateSumStrip1Avx2(count, xr0, xi0, sumRe, sumIm);
        accumulateTrialsFactoredStrip1Avx2(count, xr0, xi0, cotPtrs, nFactored, r, re, im);
        if (nLegacy)
          accumulateTrialsStrip1Avx2(count, xr0, xi0, legacyWeights, nLegacy, r, legRe, legIm);
      } else {
        accumulateSumStrip1Scalar(count, xr0, xi0, sumRe, sumIm);
        accumulateTrialsFactoredStrip1Scalar(count, xr0, xi0, cotPtrs, nFactored, r, re, im);
        if (nLegacy)
          accumulateTrialsStrip1Scalar(count, xr0, xi0, legacyWeights, nLegacy, r, legRe, legIm);
      }
#else
      accumulateSumStrip1Scalar(count, xr0, xi0, sumRe, sumIm);
      accumulateTrialsFactoredStrip1Scalar(count, xr0, xi0, cotPtrs, nFactored, r, re, im);
      if (nLegacy)
        accumulateTrialsStrip1Scalar(count, xr0, xi0, legacyWeights, nLegacy, r, legRe, legIm);
#endif
    }
  }

  // Column indices and interpolation weights are constant across Doppler rows.
  // Keep the two running sums in registers for a short strip. Each column still
  // visits every row in ascending order, with interpolation before projection.
  static void accumulateColumns(const CafView& map,
    const std::complex<double>* weights, std::size_t count, const uint32_t* c0,
    const double* w0, const double* wc, const uint8_t* exact,
    bool allExact, bool anyExact, double* __restrict__ re, double* __restrict__ im)
  {
    const uint32_t rows = map.rows();
    map.visitRows([&](const auto& data) {
      accumulateColumnsImpl(data, rows, weights, count, c0, w0, wc, exact, allExact, anyExact, re, im);
    });
  }

  // Row-major multi-column full-Dirichlet batching: evaluates `count` delay bins
  // against the exact same full-B `DopplerKernel` in a single pass over the map rows,
  // keeping all nearby delay columns in L1 cache and preserving exact mathematical parity
  // with `sampleCafWithKernel`.
  static void sampleCafBatchWithKernel(
    const CafView& map, const DopplerKernel& kernel,
    const double* delayBins, std::size_t count,
    std::complex<double>* outValues, uint8_t* outValid)
  {
    for (std::size_t k = 0; k < count; ++k) {
      outValues[k] = {0.0, 0.0};
      outValid[k] = 0u;
    }
    if (count == 0u) return;

    const uint32_t rows = uint32_t(map.rows());
    const uint32_t cols = uint32_t(map.cols());
    if (!rows || !cols || map.delay().empty()) return;
    if (!kernel.exactRow && kernel.weights.size() != rows) return;

    const double delayStart = double(map.delay()[0]);
    const double delayStep = delayStepBins(map);
    if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return;
    const double maxCol = double(cols - 1);

    constexpr std::size_t kStackMax = 136u;
    std::array<uint32_t, kStackMax> c0Stack;
    std::array<uint32_t, kStackMax> c1Stack;
    std::array<double, kStackMax> w0Stack;
    std::array<double, kStackMax> wcStack;
    std::array<uint8_t, kStackMax> exactStack;
    std::array<std::size_t, kStackMax> origIdxStack;
    std::array<double, kStackMax> accReStack;
    std::array<double, kStackMax> accImStack;

    std::vector<uint32_t> c0Heap, c1Heap;
    std::vector<double> w0Heap, wcHeap, accReHeap, accImHeap;
    std::vector<uint8_t> exactHeap;
    std::vector<std::size_t> origIdxHeap;

    uint32_t* c0 = c0Stack.data();
    uint32_t* c1 = c1Stack.data();
    double* w0 = w0Stack.data();
    double* wc = wcStack.data();
    uint8_t* exactCol = exactStack.data();
    std::size_t* origIdx = origIdxStack.data();
    double* accRe = accReStack.data();
    double* accIm = accImStack.data();

    if (count > kStackMax) {
      c0Heap.resize(count);
      c1Heap.resize(count);
      w0Heap.resize(count);
      wcHeap.resize(count);
      exactHeap.resize(count);
      origIdxHeap.resize(count);
      accReHeap.resize(count);
      accImHeap.resize(count);
      c0 = c0Heap.data();
      c1 = c1Heap.data();
      w0 = w0Heap.data();
      wc = wcHeap.data();
      exactCol = exactHeap.data();
      origIdx = origIdxHeap.data();
      accRe = accReHeap.data();
      accIm = accImHeap.data();
    }

    std::size_t nValid = 0u;
    bool allExact = true;
    bool anyExact = false;
    for (std::size_t k = 0; k < count; ++k) {
      const double colF = (delayBins[k] - delayStart) / delayStep;
      if (!std::isfinite(colF) || colF < 0.0 || colF > maxCol) continue;
      const double roundedCol = std::round(colF);
      const bool isExact = (std::abs(colF - roundedCol) <= 1e-12);
      origIdx[nValid] = k;
      exactCol[nValid] = isExact ? 1u : 0u;
      accRe[nValid] = 0.0;
      accIm[nValid] = 0.0;
      if (isExact) {
        const uint32_t idx = uint32_t(std::clamp<long long>(
          std::llround(roundedCol), 0LL, static_cast<long long>(cols - 1)));
        c0[nValid] = idx;
        c1[nValid] = idx;
        w0[nValid] = 1.0;
        wc[nValid] = 0.0;
        anyExact = true;
      } else {
        const uint32_t idx0 = uint32_t(std::floor(colF));
        c0[nValid] = idx0;
        c1[nValid] = std::min(cols - 1, idx0 + 1);
        const double frac = colF - double(idx0);
        wc[nValid] = frac;
        w0[nValid] = 1.0 - frac;
        allExact = false;
      }
      ++nValid;
    }
    if (nValid == 0u) return;

    if (kernel.exactRow) {
      const auto& row = map.row(kernel.rowIndex);
      for (std::size_t j = 0; j < nValid; ++j) {
        const std::complex<double> val = exactCol[j]
          ? row[c0[j]]
          : (row[c0[j]] * w0[j] + row[c1[j]] * wc[j]);
        if (std::isfinite(val.real()) && std::isfinite(val.imag())) {
          outValues[origIdx[j]] = val;
          outValid[origIdx[j]] = 1u;
        }
      }
      return;
    }

    const std::complex<double>* wPtr = kernel.weights.data();
    accumulateColumns(map, wPtr, nValid, c0, w0, wc, exactCol, allExact, anyExact, accRe, accIm);

    for (std::size_t j = 0; j < nValid; ++j) {
      const double re = accRe[j];
      const double im = accIm[j];
      if (std::isfinite(re) && std::isfinite(im)) {
        outValues[origIdx[j]] = {re, im};
        outValid[origIdx[j]] = 1u;
      }
    }
  }

  // Gather a few adjacent rows once for all trial kernels. For each trial
  // update a whole strip of columns without round-tripping the accumulators
  // to scratch after each row. Preserve row order and both interpolation orders.
  template<class Gather>
  static void accumulateTrials(uint32_t rows, std::size_t count,
    const std::complex<double>* const* weights, std::size_t numTrials, Gather gather,
    double* __restrict__ re, double* __restrict__ im)
  {
    constexpr uint32_t strip = 4u;
    const std::size_t stride = (count + 3u) & ~std::size_t(3u);
    thread_local MccGatherScratch tlsGather;
    ScratchLease<MccGatherScratch> gatherLease(tlsGather);
    auto& scratch = gatherLease.get();
    const std::size_t needed = stride * strip;
    ensureScratchSize(scratch.xr, needed);
    ensureScratchSize(scratch.xi, needed);
    double* xr = scratch.xr.data();
    double* xi = scratch.xi.data();
    double* xr0 = xr;
    double* xr1 = xr + stride;
    double* xr2 = xr + stride * 2u;
    double* xr3 = xr + stride * 3u;
    double* xi0 = xi;
    double* xi1 = xi + stride;
    double* xi2 = xi + stride * 2u;
    double* xi3 = xi + stride * 3u;

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
    const bool useAvx2 = cpuSupportsAvx2();
#endif

    uint32_t r = 0;
    for (; rows - r >= strip; r += strip) {
      gather(r + 0u, xr0, xi0);
      gather(r + 1u, xr1, xi1);
      gather(r + 2u, xr2, xi2);
      gather(r + 3u, xr3, xi3);
#if defined(__aarch64__)
      accumulateTrialsStrip4Neon(count, stride, xr, xi, weights, numTrials, r, re, im);
#elif (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
      if (useAvx2) {
        accumulateTrialsStrip4Avx2(count, stride, xr, xi, weights, numTrials, r, re, im);
      } else {
        accumulateTrialsStrip4Scalar(count, stride, xr, xi, weights, numTrials, r, re, im);
      }
#else
      accumulateTrialsStrip4Scalar(count, stride, xr, xi, weights, numTrials, r, re, im);
#endif
    }
    for (; r < rows; ++r) {
      gather(r, xr0, xi0);
#if defined(__aarch64__)
      accumulateTrialsStrip1Neon(count, xr0, xi0, weights, numTrials, r, re, im);
#elif (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
      if (useAvx2) {
        accumulateTrialsStrip1Avx2(count, xr0, xi0, weights, numTrials, r, re, im);
      } else {
        accumulateTrialsStrip1Scalar(count, xr0, xi0, weights, numTrials, r, re, im);
      }
#else
      accumulateTrialsStrip1Scalar(count, xr0, xi0, weights, numTrials, r, re, im);
#endif
    }
  }

  template<class Gather>
  static void accumulateTrials(uint32_t rows, std::size_t count,
    const std::vector<const std::complex<double>*>& weights, Gather gather,
    double* __restrict__ re, double* __restrict__ im)
  {
    accumulateTrials(rows, count, weights.data(), weights.size(), gather, re, im);
  }

  // Multi-trial row-major full-Dirichlet batching: evaluates `numTrials` full-B
  // `DopplerKernel`s x `count` delay bins against ONE CAF map in a single row-major
  // pass over the map rows, preserving full-B Dirichlet math via exact linearity
  // of the inner product.
  static void sampleCafMultiKernelBatch(
    const CafView& map,
    const DopplerKernel* const* kernels,
    const uint8_t* trialActive,
    std::size_t numTrials,
    const double* delayBins,
    std::size_t count,
    std::complex<double>* outValues,
    uint8_t* outValid)
  {
    const std::size_t totalOut = numTrials * count;
    for (std::size_t i = 0; i < totalOut; ++i) {
      outValues[i] = {0.0, 0.0};
      outValid[i] = 0u;
    }
    if (numTrials == 0u || count == 0u) return;
    if (numTrials == 1u) {
      if (trialActive[0] && kernels[0]) {
        sampleCafBatchWithKernel(map, *kernels[0], delayBins, count, outValues, outValid);
      }
      return;
    }

    const uint32_t rows = uint32_t(map.rows());
    const uint32_t cols = uint32_t(map.cols());
    if (!rows || !cols || map.delay().empty()) return;

    const double delayStart = double(map.delay()[0]);
    const double delayStep = delayStepBins(map);
    if (!(delayStep > 0.0) || !std::isfinite(delayStep)) return;
    const double maxCol = double(cols - 1);

    thread_local MccMultiBatchScratch tlsBatch;
    ScratchLease<MccMultiBatchScratch> batchLease(tlsBatch);
    auto& scratch = batchLease.get();

    auto& neTrials = scratch.neTrials;
    neTrials.clear();
    if (neTrials.capacity() < numTrials) neTrials.reserve(numTrials);

    for (std::size_t t = 0; t < numTrials; ++t) {
      if (!trialActive[t] || !kernels[t]) continue;
      const auto& kern = *kernels[t];
      if (kern.exactRow) {
        const auto& row = map.row(kern.rowIndex);
        const double* dPtr = delayBins + t * count;
        std::complex<double>* vPtr = outValues + t * count;
        uint8_t* okPtr = outValid + t * count;
        for (std::size_t k = 0; k < count; ++k) {
          const double colF = (dPtr[k] - delayStart) / delayStep;
          if (!std::isfinite(colF) || colF < 0.0 || colF > maxCol) continue;
          const double roundedCol = std::round(colF);
          std::complex<double> val{};
          if (std::abs(colF - roundedCol) <= 1e-12) {
            const uint32_t c = uint32_t(std::clamp<long long>(
              std::llround(roundedCol), 0LL, static_cast<long long>(cols - 1)));
            val = row[c];
          } else {
            const uint32_t c0 = uint32_t(std::floor(colF));
            const uint32_t c1 = std::min(cols - 1, c0 + 1);
            const double wc = colF - double(c0);
            const double w0 = 1.0 - wc;
            val = row[c0] * w0 + row[c1] * wc;
          }
          if (std::isfinite(val.real()) && std::isfinite(val.imag())) {
            vPtr[k] = val;
            okPtr[k] = 1u;
          }
        }
      } else if (kern.weights.size() == rows) {
        neTrials.push_back(t);
      }
    }

    const std::size_t nT = neTrials.size();
    if (nT == 0u) return;
    if (nT == 1u) {
      const std::size_t t0 = neTrials[0];
      sampleCafBatchWithKernel(
        map, *kernels[t0], delayBins + t0 * count, count,
        outValues + t0 * count, outValid + t0 * count);
      return;
    }

    // Partition eligible factored uncentered Dirichlet trials [0, nFactored)
    // ahead of legacy complex trials [nFactored, nT) so all factored trials
    // share one unweighted sum S = sum_r X_r in the same single map pass.
    std::size_t nFactored = 0u;
    if (factoredDirichletEnabled()) {
      auto partIt = std::stable_partition(neTrials.begin(), neTrials.end(), [&](std::size_t t) {
        const auto& k = *kernels[t];
        return k.factored && k.cotScaled.size() == rows;
      });
      nFactored = std::size_t(partIt - neTrials.begin());
    }
    const std::size_t nLegacy = nT - nFactored;

    // Prepare per-(trial, col) interpolation coordinates and detect identical delay grids.
    const std::size_t totalEntries = nT * count;
    ensureScratchSize(scratch.c0, totalEntries);
    ensureScratchSize(scratch.c1, totalEntries);
    ensureScratchSize(scratch.w0, totalEntries);
    ensureScratchSize(scratch.wc, totalEntries);
    ensureScratchSize(scratch.exact, totalEntries);
    ensureScratchSize(scratch.valid, totalEntries);
    uint32_t* c0Arr = scratch.c0.data();
    uint32_t* c1Arr = scratch.c1.data();
    double* w0Arr = scratch.w0.data();
    double* wcArr = scratch.wc.data();
    uint8_t* exactArr = scratch.exact.data();
    uint8_t* validArr = scratch.valid.data();
    std::fill(validArr, validArr + totalEntries, uint8_t(0u));

    uint32_t minC = cols;
    uint32_t maxC = 0u;
    bool anyValidEntry = false;
    bool allTrialsSameDelay = true;

    for (std::size_t ti = 0; ti < nT; ++ti) {
      const std::size_t t = neTrials[ti];
      const double* dPtr = delayBins + t * count;
      const std::size_t base = ti * count;
      for (std::size_t k = 0; k < count; ++k) {
        const double colF = (dPtr[k] - delayStart) / delayStep;
        if (!std::isfinite(colF) || colF < 0.0 || colF > maxCol) {
          if (ti > 0u && validArr[k]) allTrialsSameDelay = false;
          continue;
        }
        const double roundedCol = std::round(colF);
        const bool isExact = (std::abs(colF - roundedCol) <= 1e-12);
        validArr[base + k] = 1u;
        exactArr[base + k] = isExact ? 1u : 0u;
        uint32_t idx0 = 0u, idx1 = 0u;
        double lw0 = 1.0, lwc = 0.0;
        if (isExact) {
          idx0 = uint32_t(std::clamp<long long>(
            std::llround(roundedCol), 0LL, static_cast<long long>(cols - 1)));
          idx1 = idx0;
        } else {
          idx0 = uint32_t(std::floor(colF));
          idx1 = std::min(cols - 1, idx0 + 1);
          lwc = colF - double(idx0);
          lw0 = 1.0 - lwc;
        }
        c0Arr[base + k] = idx0;
        c1Arr[base + k] = idx1;
        w0Arr[base + k] = lw0;
        wcArr[base + k] = lwc;
        if (idx0 < minC) minC = idx0;
        if (idx1 > maxC) maxC = idx1;
        anyValidEntry = true;
        if (ti > 0u) {
          if (!validArr[k] || c0Arr[k] != idx0 || c1Arr[k] != idx1 ||
              exactArr[k] != exactArr[base + k] || w0Arr[k] != lw0 || wcArr[k] != lwc) {
            allTrialsSameDelay = false;
          }
        }
      }
    }
    if (!anyValidEntry) return;

    auto& wPtrs = scratch.wPtrs;
    wPtrs.resize(nT);
    for (std::size_t ti = 0; ti < nT; ++ti) wPtrs[ti] = kernels[neTrials[ti]]->weights.data();
    auto& cotPtrs = scratch.cotPtrs;
    if (nFactored) {
      cotPtrs.resize(nFactored);
      for (std::size_t ti = 0; ti < nFactored; ++ti)
        cotPtrs[ti] = kernels[neTrials[ti]]->cotScaled.data();
    }

    if (allTrialsSameDelay) {
      // Fast path: all trials share exact same delay coordinates (e.g. age == 0).
      // Interpolate each row ONCE into nV <= count entries, then multiply by all nT kernels.
      auto& origK = scratch.origK;
      auto& vc0 = scratch.vc0;
      auto& vc1 = scratch.vc1;
      auto& vw0 = scratch.vw0;
      auto& vwc = scratch.vwc;
      auto& vex = scratch.vex;
      origK.clear(); vc0.clear(); vc1.clear(); vw0.clear(); vwc.clear(); vex.clear();
      if (origK.capacity() < count) {
        origK.reserve(count);
        vc0.reserve(count);
        vc1.reserve(count);
        vw0.reserve(count);
        vwc.reserve(count);
        vex.reserve(count);
      }
      bool sameAllExact = true;
      bool sameAnyExact = false;
      for (std::size_t k = 0; k < count; ++k) {
        if (!validArr[k]) continue;
        origK.push_back(k);
        vc0.push_back(c0Arr[k]);
        vc1.push_back(c1Arr[k]);
        vw0.push_back(w0Arr[k]);
        vwc.push_back(wcArr[k]);
        vex.push_back(exactArr[k]);
        if (exactArr[k]) sameAnyExact = true;
        else sameAllExact = false;
      }
      const std::size_t nV = origK.size();
      if (nV == 0u) return;

      const std::size_t accSize = nT * nV;
      ensureScratchSize(scratch.accRe, accSize);
      ensureScratchSize(scratch.accIm, accSize);
      double* accRe = scratch.accRe.data();
      double* accIm = scratch.accIm.data();
      std::fill(accRe, accRe + accSize, 0.0);
      std::fill(accIm, accIm + accSize, 0.0);
      double* sumRe = nullptr;
      double* sumIm = nullptr;
      if (nFactored) {
        ensureScratchSize(scratch.sumRe, nV);
        ensureScratchSize(scratch.sumIm, nV);
        sumRe = scratch.sumRe.data();
        sumIm = scratch.sumIm.data();
        std::fill(sumRe, sumRe + nV, 0.0);
        std::fill(sumIm, sumIm + nV, 0.0);
      }
      const uint32_t* vc0P = vc0.data();
      const uint32_t* vc1P = vc1.data();
      const double* vw0P = vw0.data();
      const double* vwcP = vwc.data();
      const uint8_t* vexP = vex.data();
      map.visitRows([&](const auto& data) {
        auto gather = [&](uint32_t r, double* __restrict__ xr, double* __restrict__ xi) {
          const auto* row = data[r].data();
          if (sameAllExact) {
            for (std::size_t j = 0; j < nV; ++j) {
              const std::complex<double> p = row[vc0P[j]];
              xr[j] = p.real();
              xi[j] = p.imag();
            }
          } else if (!sameAnyExact) {
            for (std::size_t j = 0; j < nV; ++j) {
              const std::complex<double> p0 = row[vc0P[j]];
              const std::complex<double> p1 = row[vc1P[j]];
              xr[j] = p0.real() * vw0P[j] + p1.real() * vwcP[j];
              xi[j] = p0.imag() * vw0P[j] + p1.imag() * vwcP[j];
            }
          } else {
            for (std::size_t j = 0; j < nV; ++j) {
              if (vexP[j]) {
                const std::complex<double> p = row[vc0P[j]];
                xr[j] = p.real();
                xi[j] = p.imag();
              } else {
                const std::complex<double> p0 = row[vc0P[j]];
                const std::complex<double> p1 = row[vc1P[j]];
                xr[j] = p0.real() * vw0P[j] + p1.real() * vwcP[j];
                xi[j] = p0.imag() * vw0P[j] + p1.imag() * vwcP[j];
              }
            }
          }
        };
        if (nFactored) {
          accumulateTrialsMixed(rows, nV, cotPtrs.data(), nFactored,
            wPtrs.data() + nFactored, nLegacy, gather, accRe, accIm, sumRe, sumIm);
          for (std::size_t ti = 0; ti < nFactored; ++ti) {
            const auto& kern = *kernels[neTrials[ti]];
            const double fSign = kern.factoredSign;
            const double preRe = kern.factoredPre.real();
            const double preIm = kern.factoredPre.imag();
            double* ar = accRe + ti * nV;
            double* ai = accIm + ti * nV;
            for (std::size_t j = 0; j < nV; ++j) {
              const double sr = sumRe[j], si = sumIm[j];
              const double zr = ar[j] + fSign * si;
              const double zi = ai[j] - fSign * sr;
              const double yr = preRe * zr - preIm * zi;
              const double yi = preRe * zi + preIm * zr;
              if (std::isfinite(sr) && std::isfinite(si) && std::isfinite(yr) && std::isfinite(yi)) {
                ar[j] = yr;
                ai[j] = yi;
              } else {
                // Exceptional/overflow fallback: recompute this cell with exact legacy weights.
                const auto* lw = kern.weights.data();
                double lr = 0.0, li = 0.0;
                const uint32_t c0j = vc0P[j], c1j = vc1P[j];
                const double w0j = vw0P[j], wcj = vwcP[j];
                const bool exj = vexP[j] != 0u;
                for (uint32_t r = 0; r < rows; ++r) {
                  const auto* row = data[r].data();
                  const std::complex<double> p0 = row[c0j];
                  double x = p0.real(), y = p0.imag();
                  if (!exj) {
                    const std::complex<double> p1 = row[c1j];
                    x = x * w0j + p1.real() * wcj;
                    y = y * w0j + p1.imag() * wcj;
                  }
                  lr += lw[r].real() * x - lw[r].imag() * y;
                  li += lw[r].real() * y + lw[r].imag() * x;
                }
                ar[j] = lr;
                ai[j] = li;
              }
            }
          }
        } else {
          accumulateTrials(rows, nV, wPtrs.data(), nT, gather, accRe, accIm);
        }
      });

      for (std::size_t ti = 0; ti < nT; ++ti) {
        const std::size_t t = neTrials[ti];
        const double* ar = accRe + ti * nV;
        const double* ai = accIm + ti * nV;
        std::complex<double>* vPtr = outValues + t * count;
        uint8_t* okPtr = outValid + t * count;
        for (std::size_t j = 0; j < nV; ++j) {
          if (std::isfinite(ar[j]) && std::isfinite(ai[j])) {
            vPtr[origK[j]] = {ar[j], ai[j]};
            okPtr[origK[j]] = 1u;
          }
        }
      }
      return;
    }

    // General path: gather sorted unique integer columns touched across all trials,
    // compute Y[ti][u] = sum_r W[ti][r] * M[r, uCols[u]] in ONE row-major pass, then
    // apply exact per-(trial, col) linear delay interpolation w0*Y[u0] + wc*Y[u1].
    const uint32_t span = maxC - minC + 1u;
    if (scratch.colToU.size() < span) scratch.colToU.resize(span);
    int32_t* colToU = scratch.colToU.data();
    std::fill(colToU, colToU + span, -1);
    for (std::size_t idx = 0; idx < totalEntries; ++idx) {
      if (!validArr[idx]) continue;
      colToU[c0Arr[idx] - minC] = 1;
      if (!exactArr[idx]) colToU[c1Arr[idx] - minC] = 1;
    }
    std::size_t nU = 0u;
    for (uint32_t s = 0; s < span; ++s) {
      if (colToU[s] > 0) ++nU;
    }
    if (nU == 0u) return;
    if (scratch.uCols.size() < nU) scratch.uCols.resize(nU);
    uint32_t* uCols = scratch.uCols.data();
    {
      std::size_t ui = 0u;
      for (uint32_t s = 0; s < span; ++s) {
        if (colToU[s] > 0) {
          colToU[s] = int32_t(ui);
          uCols[ui++] = minC + s;
        }
      }
    }

    const std::size_t accSize = nT * nU;
    ensureScratchSize(scratch.accRe, accSize);
    ensureScratchSize(scratch.accIm, accSize);
    double* accRe = scratch.accRe.data();
    double* accIm = scratch.accIm.data();
    std::fill(accRe, accRe + accSize, 0.0);
    std::fill(accIm, accIm + accSize, 0.0);
    double* sumRe = nullptr;
    double* sumIm = nullptr;
    if (nFactored) {
      ensureScratchSize(scratch.sumRe, nU);
      ensureScratchSize(scratch.sumIm, nU);
      sumRe = scratch.sumRe.data();
      sumIm = scratch.sumIm.data();
      std::fill(sumRe, sumRe + nU, 0.0);
      std::fill(sumIm, sumIm + nU, 0.0);
    }

    map.visitRows([&](const auto& data) {
      auto gather = [&](uint32_t r, double* __restrict__ xr, double* __restrict__ xi) {
        const auto* row = data[r].data();
        for (std::size_t u = 0; u < nU; ++u) {
          const std::complex<double> p = row[uCols[u]];
          xr[u] = p.real();
          xi[u] = p.imag();
        }
      };
      if (nFactored) {
        accumulateTrialsMixed(rows, nU, cotPtrs.data(), nFactored,
          wPtrs.data() + nFactored, nLegacy, gather, accRe, accIm, sumRe, sumIm);
        for (std::size_t ti = 0; ti < nFactored; ++ti) {
          const auto& kern = *kernels[neTrials[ti]];
          const double fSign = kern.factoredSign;
          const double preRe = kern.factoredPre.real();
          const double preIm = kern.factoredPre.imag();
          double* ar = accRe + ti * nU;
          double* ai = accIm + ti * nU;
          for (std::size_t u = 0; u < nU; ++u) {
            const double sr = sumRe[u], si = sumIm[u];
            const double zr = ar[u] + fSign * si;
            const double zi = ai[u] - fSign * sr;
            const double yr = preRe * zr - preIm * zi;
            const double yi = preRe * zi + preIm * zr;
            if (std::isfinite(sr) && std::isfinite(si) && std::isfinite(yr) && std::isfinite(yi)) {
              ar[u] = yr;
              ai[u] = yi;
            } else {
              const auto* lw = kern.weights.data();
              double lr = 0.0, li = 0.0;
              const uint32_t col = uCols[u];
              for (uint32_t r = 0; r < rows; ++r) {
                const std::complex<double> p = data[r][col];
                lr += lw[r].real() * p.real() - lw[r].imag() * p.imag();
                li += lw[r].real() * p.imag() + lw[r].imag() * p.real();
              }
              ar[u] = lr;
              ai[u] = li;
            }
          }
        }
      } else {
        accumulateTrials(rows, nU, wPtrs.data(), nT, gather, accRe, accIm);
      }
    });

    for (std::size_t ti = 0; ti < nT; ++ti) {
      const std::size_t t = neTrials[ti];
      const double* ar = accRe + ti * nU;
      const double* ai = accIm + ti * nU;
      const std::size_t base = ti * count;
      std::complex<double>* vPtr = outValues + t * count;
      uint8_t* okPtr = outValid + t * count;
      for (std::size_t k = 0; k < count; ++k) {
        const std::size_t idx = base + k;
        if (!validArr[idx]) continue;
        const std::size_t u0 = std::size_t(colToU[c0Arr[idx] - minC]);
        double re, im;
        if (exactArr[idx]) {
          re = ar[u0];
          im = ai[u0];
        } else {
          const std::size_t u1 = std::size_t(colToU[c1Arr[idx] - minC]);
          re = ar[u0] * w0Arr[idx] + ar[u1] * wcArr[idx];
          im = ai[u0] * w0Arr[idx] + ai[u1] * wcArr[idx];
        }
        if (std::isfinite(re) && std::isfinite(im)) {
          vPtr[k] = {re, im};
          okPtr[k] = 1u;
        }
      }
    }
  }

  // Batched evaluation of `hyps.size()` segmented trajectories on a single lane,
  // scanning each active age CAF map ONCE across all trials and all training columns.
  std::vector<LaneCoherentSample> evaluateLaneSegmentedTrajectoriesBatch(
    std::size_t laneIndex,
    const std::vector<KinematicHypothesis>& hyps,
    uint32_t segments, uint32_t segmentDepth,
    bool enforceSourceDomain = false,
    const std::string& expectedConditioningIdentity = {}) const
  {
    const std::size_t numTrials = hyps.size();
    std::vector<LaneCoherentSample> results(numTrials);
    if (laneIndex >= lanes_.size() || numTrials == 0u) return results;
    for (auto& r : results) {
      r.laneId = lanes_[laneIndex].laneId;
      r.frequencyHz = lanes_[laneIndex].frequencyHz;
    }
    const SegmentSpec spec{segments, segmentDepth};
    const uint32_t totalDepth = spec.totalDepth();
    if (segments <= 1u || numTrials <= 1u) {
      for (std::size_t t = 0; t < numTrials; ++t) {
        results[t] = evaluateLaneSegmentedTrajectory(
          laneIndex, hyps[t], segments, segmentDepth, enforceSourceDomain, expectedConditioningIdentity);
      }
      return results;
    }
    if (!spec.valid() || history_[laneIndex].size() < totalDepth) return results;

    const auto& lane = lanes_[laneIndex];
    const auto& hist = history_[laneIndex];
    const uint32_t minTotalActive = std::max<uint32_t>(1u, (totalDepth + 1u) / 2u);
    const uint32_t minEffSegs = std::max<uint32_t>(1u, (segments + 1u) / 2u);
    const int tr = int(config_.trainingCells);
    const std::size_t totalCols = 1u + std::size_t(2 * tr);
    constexpr std::size_t kMaxBatchCols = 130u;

    struct SingleLaneTrialPrep
    {
      bool valid = false;
      std::array<double, kMaximumDepth> baseDelayBins{};
      std::array<double, kMaximumDepth> ageDelaySteps{};
      std::array<double, kMaximumDepth> ageDopplerHz{};
      std::array<double, kMaximumDepth> ageDelayVar{};
      std::array<std::complex<double>, kMaximumDepth> ageRotations{};
      std::array<bool, kMaximumDepth> frameActive{};
      std::array<uint32_t, kMaximumDepth> segActiveCount{};
      std::array<double, kMaximumDepth> segInvSqrt{};
      std::array<int, kMaxBatchCols> colOffsets{};
      uint32_t totalActiveCount = 0u;
      uint32_t effectiveSegments = 0u;
    };

    std::vector<SingleLaneTrialPrep> preps(numTrials);
    bool anyTrialValid = false;

    for (std::size_t t = 0; t < numTrials; ++t) {
      const auto& hyp = hyps[t];
      auto& p = preps[t];
      double phaseCycles = 0.0;
      bool anyFractionalCol = false;
      double refDelayStep = 0.0;
      bool ok = true;
      const double dopplerHz0 = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * hyp.rangeRateKmS;

      for (uint32_t age = 0; age < totalDepth; ++age) {
        const auto& frame = hist[age];
        const double dtSec = -double(hist[0].firstSample - frame.firstSample) /
                             double(frame.captureSampleRateHz);
        const double rhoKm = hyp.excessKm + lane.calibratedDelayBiasKm +
                             hyp.rangeRateKmS * dtSec +
                             0.5 * hyp.rangeAccelKmS2 * dtSec * dtSec;
        const double rateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * dtSec;
        p.baseDelayBins[age] = rhoKm * double(lane.sampleRateHz) / kSpeedOfLightKmS;
        const double dopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * rateKmS;

        if (age > 0) {
          const double prevDtSec = -double(hist[0].firstSample - hist[age - 1].firstSample) /
                                   double(hist[age - 1].captureSampleRateHz);
          const double prevRateKmS = hyp.rangeRateKmS + hyp.rangeAccelKmS2 * prevDtSec;
          const double prevDopplerHz = -(double(lane.frequencyHz) / kSpeedOfLightKmS) * prevRateKmS;
          const double hopSec = double(hist[age - 1].firstSample - frame.firstSample) /
                                double(frame.captureSampleRateHz);
          phaseCycles += 0.5 * (prevDopplerHz + dopplerHz) * hopSec;
        }
        if (!isFrameActive(frame, expectedConditioningIdentity)) {
          p.frameActive[age] = false;
          continue;
        }
        p.frameActive[age] = true;
        ++p.totalActiveCount;

        if (enforceSourceDomain) {
          if (p.baseDelayBins[age] < double(config_.minimumDelayBin) ||
              std::abs(dopplerHz) < config_.minimumAbsDopplerHz) {
            ok = false;
            break;
          }
        }
        if (!dopplerInMapBounds(frame.view, dopplerHz)) {
          ok = false;
          break;
        }
        const double delayStart = double(frame.view.delay()[0]);
        const double delayStep = delayStepBins(frame.view);
        if (!(delayStep > 0.0) || !std::isfinite(delayStep)) {
          ok = false;
          break;
        }
        p.ageDelaySteps[age] = delayStep;
        p.ageDopplerHz[age] = dopplerHz;
        if (!(refDelayStep > 0.0)) refDelayStep = delayStep;
        const double colF = (p.baseDelayBins[age] - delayStart) / delayStep;
        const bool exactCol = (std::abs(colF - std::round(colF)) <= 1e-9);
        if (!exactCol) anyFractionalCol = true;
        const double fDelay = exactCol ? 0.0 : (colF - std::floor(colF));
        p.ageDelayVar[age] = (1.0 - fDelay) * (1.0 - fDelay) + fDelay * fDelay;
        double originCycles = 0.0;
        if (config_.uncenteredDopplerDft && frame.localDftPhaseOriginTwiceSamples > 0 && lane.sampleRateHz > 0) {
          const double originSec = double(frame.localDftPhaseOriginTwiceSamples) /
                                   (2.0 * double(lane.sampleRateHz));
          originCycles = (dopplerHz - dopplerHz0) * originSec;
        }
        p.ageRotations[age] = frame.pilotCorrection * std::polar(1.0,
          double(config_.phaseDirection) * 2.0 * kPi * (phaseCycles + originCycles));
      }
      if (!ok || p.totalActiveCount < minTotalActive || !(refDelayStep > 0.0)) continue;

      for (uint32_t s = 0; s < segments; ++s) {
        uint32_t cnt = 0u;
        for (uint32_t l = 0; l < segmentDepth; ++l) {
          const uint32_t age = s * segmentDepth + l;
          if (p.frameActive[age]) ++cnt;
        }
        p.segActiveCount[s] = cnt;
        if (cnt > 0u) {
          p.segInvSqrt[s] = 1.0 / std::sqrt(double(cnt));
          ++p.effectiveSegments;
        }
      }
      if (p.effectiveSegments < minEffSegs) continue;

      const int g = int(scaledGuardCells(
        config_.guardCells, config_.minimumGuardRangeKm, lane.sampleRateHz, refDelayStep));
      const int effectiveGuard = anyFractionalCol ? std::max(g, 1) : g;
      const int stride = anyFractionalCol ? 2 : 1;
      p.colOffsets[0] = 0;
      std::size_t ci = 1u;
      for (int side = -1; side <= 1; side += 2) {
        for (int j = 0; j < tr; ++j) {
          p.colOffsets[ci++] = side * (effectiveGuard + 1 + stride * j);
        }
      }
      p.valid = true;
      anyTrialValid = true;
    }
    if (!anyTrialValid) return results;

    std::vector<uint8_t> colOk(numTrials * totalCols, 0u);
    std::vector<uint8_t> trialCutOk(numTrials, 0u);
    for (std::size_t t = 0; t < numTrials; ++t) {
      if (preps[t].valid) {
        trialCutOk[t] = 1u;
        std::fill(colOk.data() + t * totalCols, colOk.data() + (t + 1u) * totalCols, 1u);
      }
    }

    std::vector<double> colPerSegPow(numTrials * totalCols * segments, 0.0);
    std::vector<double> colSegPowerSum(numTrials * totalCols, 0.0);
    std::vector<double> colInPow(numTrials * totalCols, 0.0);
    std::vector<double> cutCohSum(numTrials, 0.0);

    std::vector<DopplerKernel> reuseKernels(numTrials);
    std::vector<const DopplerKernel*> kernelPtrs(numTrials, nullptr);
    std::vector<uint8_t> trialActive(numTrials, 0u);
    std::vector<double> batchDelayBins(numTrials * totalCols, 0.0);
    std::vector<std::complex<double>> batchVals(numTrials * totalCols);
    std::vector<uint8_t> batchValid(numTrials * totalCols, 0u);
    std::vector<std::complex<double>> segAcc(numTrials * totalCols);
    std::vector<double> segInPow(numTrials * totalCols, 0.0);
    std::vector<double> segNoiseVarSum(numTrials, 0.0);

    for (uint32_t s = 0; s < segments; ++s) {
      std::fill(segAcc.begin(), segAcc.end(), std::complex<double>{0.0, 0.0});
      std::fill(segInPow.begin(), segInPow.end(), 0.0);
      std::fill(segNoiseVarSum.begin(), segNoiseVarSum.end(), 0.0);

      for (uint32_t l = 0; l < segmentDepth; ++l) {
        const uint32_t age = s * segmentDepth + l;
        bool anyActive = false;
        for (std::size_t t = 0; t < numTrials; ++t) {
          const auto& p = preps[t];
          if (trialCutOk[t] && p.segActiveCount[s] > 0u && p.frameActive[age]) {
            if (!buildDopplerKernel(hist[age].view, p.ageDopplerHz[age],
                                    config_.uncenteredDopplerDft, reuseKernels[t])) {
              trialCutOk[t] = 0u;
              kernelPtrs[t] = nullptr;
              trialActive[t] = 0u;
              continue;
            }
            double dopKernelNormSq = 1.0;
            if (!reuseKernels[t].exactRow) {
              dopKernelNormSq = 0.0;
              for (const auto& w : reuseKernels[t].weights) dopKernelNormSq += std::norm(w);
            }
            segNoiseVarSum[t] += std::max(1e-12, dopKernelNormSq * p.ageDelayVar[age]);
            kernelPtrs[t] = &reuseKernels[t];
            trialActive[t] = 1u;
            const double baseBin = p.baseDelayBins[age];
            const double stepBin = p.ageDelaySteps[age];
            double* dPtr = batchDelayBins.data() + t * totalCols;
            for (std::size_t k = 0; k < totalCols; ++k) {
              dPtr[k] = baseBin + double(p.colOffsets[k]) * stepBin;
            }
            anyActive = true;
          } else {
            kernelPtrs[t] = nullptr;
            trialActive[t] = 0u;
          }
        }
        if (!anyActive) continue;

        sampleCafMultiKernelBatch(
          hist[age].view, kernelPtrs.data(), trialActive.data(), numTrials,
          batchDelayBins.data(), totalCols, batchVals.data(), batchValid.data());

        for (std::size_t t = 0; t < numTrials; ++t) {
          if (!trialActive[t]) continue;
          const std::size_t base = t * totalCols;
          if (!batchValid[base]) {
            trialCutOk[t] = 0u;
            continue;
          }
          const auto rot = preps[t].ageRotations[age];
          uint8_t* okPtr = colOk.data() + base;
          std::complex<double>* accPtr = segAcc.data() + base;
          double* inPtr = segInPow.data() + base;
          for (std::size_t k = 0; k < totalCols; ++k) {
            if (!okPtr[k]) continue;
            if (!batchValid[base + k]) {
              okPtr[k] = 0u;
              continue;
            }
            const auto rotated = batchVals[base + k] * rot;
            accPtr[k] += rotated;
            inPtr[k] += std::norm(rotated);
          }
        }
      }

      for (std::size_t t = 0; t < numTrials; ++t) {
        if (!trialCutOk[t] || preps[t].segActiveCount[s] == 0u) continue;
        const auto& p = preps[t];
        const std::size_t base = t * totalCols;
        uint8_t* okPtr = colOk.data() + base;
        const std::complex<double>* accPtr = segAcc.data() + base;
        const double* inPtr = segInPow.data() + base;
        const double invSq = p.segInvSqrt[s];
        const double segNv = std::max(1e-12, segNoiseVarSum[t] / double(p.segActiveCount[s]));
        const double invNv = 1.0 / segNv;
        for (std::size_t k = 0; k < totalCols; ++k) {
          if (!okPtr[k]) continue;
          const double segP = std::norm(accPtr[k] * invSq);
          if (!std::isfinite(segP) || !std::isfinite(inPtr[k])) {
            okPtr[k] = 0u;
            if (k == 0u) {
              trialCutOk[t] = 0u;
              break;
            }
            continue;
          }
          const double normSegP = segP * invNv;
          colPerSegPow[(base + k) * segments + s] = normSegP;
          colSegPowerSum[base + k] += normSegP;
          colInPow[base + k] += inPtr[k];
          if (k == 0u) {
            cutCohSum[t] += (inPtr[0] > 0.0) ? std::clamp(segP / inPtr[0], 0.0, 1.0) : 0.0;
          }
        }
      }
    }

    for (std::size_t t = 0; t < numTrials; ++t) {
      if (!trialCutOk[t]) continue;
      const auto& p = preps[t];
      const std::size_t base = t * totalCols;
      const double invEffSegs = 1.0 / double(p.effectiveSegments);
      const double cutSegPow = colSegPowerSum[base] * invEffSegs;
      const double cutInPow = colInPow[base];
      const double cutSegCoh = cutCohSum[t] * invEffSegs;
      if (!std::isfinite(cutSegPow) || !std::isfinite(cutInPow)) continue;

      double trainSum = 0.0;
      std::array<double, kMaximumDepth> trainPerSegSum{};
      uint32_t trainCount = 0u;
      for (std::size_t k = 1u; k < totalCols; ++k) {
        if (!colOk[base + k]) continue;
        const double nbSegPow = colSegPowerSum[base + k] * invEffSegs;
        if (!std::isfinite(nbSegPow) || !std::isfinite(colInPow[base + k]) || !(nbSegPow >= 0.0))
          continue;
        trainSum += nbSegPow;
        for (uint32_t s = 0; s < segments; ++s) {
          if (p.segActiveCount[s] > 0u) {
            trainPerSegSum[s] += colPerSegPow[(base + k) * segments + s];
          }
        }
        ++trainCount;
      }
      if (trainCount < 2u || !(trainSum > 0.0)) continue;

      auto& out = results[t];
      out.power = cutSegPow;
      out.noiseEstimate = trainSum / double(trainCount);
      if (config_.perSegmentStudentized) {
        double perSegRatioSum = 0.0;
        bool segOk = true;
        for (uint32_t s = 0; s < segments; ++s) {
          if (p.segActiveCount[s] == 0u) continue;
          if (!(trainPerSegSum[s] > 0.0) || !std::isfinite(trainPerSegSum[s])) {
            segOk = false;
            break;
          }
          perSegRatioSum += colPerSegPow[base * segments + s] / (trainPerSegSum[s] / double(trainCount));
        }
        if (!segOk) continue;
        out.snrLinear = perSegRatioSum;
        out.perSegmentStudentized = true;
      } else {
        out.snrLinear = out.power / out.noiseEstimate;
        out.perSegmentStudentized = false;
      }
      out.noncoherentPower = cutInPow / double(p.totalActiveCount);
      out.noncoherentSnrLinear = out.snrLinear;
      out.temporalCoherence = cutSegCoh;
      out.trainingCount = trainCount;
      out.activeFrames = p.totalActiveCount;
      out.effectiveSegments = p.effectiveSegments;
      uint32_t ageMask = 0u;
      for (uint32_t s = 0; s < segments; ++s) {
        if (p.segActiveCount[s] == 0u) continue;
        for (uint32_t l = 0; l < segmentDepth; ++l) {
          const uint32_t age = s * segmentDepth + l;
          if (p.frameActive[age]) ageMask |= (1u << age);
        }
      }
      out.contributingAgeMask = ageMask;
      out.valid = std::isfinite(out.snrLinear);
    }
    return results;
  }

  Config config_;
  std::vector<LaneDescriptor> lanes_;
  std::vector<std::deque<StoredFrame>> history_;
  std::vector<std::string> lastConditioningIdentity_;
  std::vector<uint32_t> consecutiveCondMismatch_;
  std::vector<uint32_t> consecutiveRfiCensored_;
  std::vector<uint64_t> lastConditioningResetEpoch_;
  std::vector<uint64_t> lastConditioningResetSequence_;
  CohortPushReport lastPushReport_;
  uint64_t lockedHopSamples_ = 0;
};

// Causal, radar-only (ZERO ADS-B) multi-site 3D tracker for cross-tower cueing.
// Combines confirmed single-site bistatic tracks from >= 3 distinct illuminator
// sites via multi-start Gauss-Newton 3D ENU multilateration + linear velocity
// least-squares, confirms 3D tracks over confirmationCpis consecutive CPIs, and
// projects exact bistatic (excessKm, rangeRateKmS, geometric rangeAccelKmS2)
// cues to any target illuminator site.
struct ConfirmedMultisiteCueTracker
{
  struct SiteTrackObs
  {
    int siteIndex = -1;
    std::array<double, 3> txEnuKm{0.0, 0.0, 0.0};
    double excessKm = 0.0;
    double rangeRateKmS = 0.0;
    double rangeAccelKmS2 = 0.0;
    std::string trackId;
  };

  enum class CueSource : uint8_t
  {
    Triple3D = 0,
    TwoTowerBearing = 1,
    TwoTowerTma = 2,
  };

  struct BearingObs
  {
    std::array<double, 3> rxEnuKm{0.0, 0.0, 0.0}; // receiver ENU offset relative to local RX origin
    double bearingDegTrue = 0.0;                   // clockwise from true North [0, 360)
    double sigmaDeg = 3.0;                         // calibrated 1-sigma azimuth uncertainty (deg)
    double ageSec = 0.0;                           // age relative to current CPI interval (recomputed per CPI)
    int sourceSiteIndex = -1;                      // optional associated tower siteIndex
    std::string trackId;
    std::string acquisitionKey;                    // immutable measurement identity (node:lane:id:ts) to prevent repeat hits
  };

  struct Track3D
  {
    uint64_t id = 0;
    CueSource source = CueSource::Triple3D;
    bool isMirrorAlt = false;
    uint64_t mirrorPrimaryId = 0;
    std::array<double, 3> posEnuKm{0.0, 0.0, 0.0};
    std::array<double, 3> velEnuKmS{0.0, 0.0, 0.0};
    std::array<std::array<double, 3>, 3> posCovKm2{{
      {0.01, 0.0, 0.0}, {0.0, 0.01, 0.0}, {0.0, 0.0, 0.01}}};
    std::array<std::array<double, 3>, 3> velCovKm2S2{{
      {1e-6, 0.0, 0.0}, {0.0, 1e-6, 0.0}, {0.0, 0.0, 1e-6}}};
    std::array<std::array<double, 6>, 6> stateCov6{};
    bool hasStateCov6 = false;
    double rangeRmsKm = 0.0;
    double velRmsKmS = 0.0;
    uint32_t hits = 0;
    uint32_t coasted = 0;
    bool confirmed = false;
    uint64_t lastUpdateSeq = 0;
  };

  struct ProjectedCue
  {
    uint64_t trackId = 0;
    CueSource source = CueSource::Triple3D;
    MultiChannelCoherentCombiner::KinematicHypothesis hyp{};
    double sigmaDelayKm = 0.0;
    double sigmaRangeRateKmS = 0.0;
    double sigmaDopplerHz = 0.0;
    double corrDelayDoppler = 0.0;
    bool valid = false;
  };

  struct Config
  {
    uint32_t confirmationCpis = 2;
    uint32_t maxCoastCpis = 2;
    uint32_t maxTracksPerSite = 4;
    double maxRangeRmsKm = 0.45;
    double maxVelRmsKmS = 0.025;
    double maxHorizRangeKm = 120.0;
    double minAltKm = 0.1;
    double maxAltKm = 15.0;
    double maxSpeedKmS = 0.35;
    double dedupPosKm = 1.0;
    double dedupVelKmS = 0.05;
    double assocPosKm = 1.5;
    double assocVelKmS = 0.06;
    // Covariance model for uncertainty-derived target search gates:
    double nominalRangeSigmaKm = 0.05;
    double nominalRangeRateSigmaKmS = 0.0004;
    std::array<double, 3> receiverOriginLatLonAltM{0.0, 0.0, 0.0};
    bool hasReceiverOrigin = false;
    double receiverAltitudeKm = 0.0;
    double propagationAccelSigmaKmS2 = 0.00015;
    // 2-tower + calibrated bearing & 2-tower multi-CPI TMA cueing parameters:
    bool enableTwoTowerBearingCue = true;
    bool enableTwoTowerTmaCue = true;
    double bearingMinSigmaDeg = 2.0;
    double bearingSystematicBiasSigmaDeg = 5.0; // correlated KrakenSDR calibration/multipath bias floor
    double bearingMaxRateDegS = 12.0;
    double bearingMaxSigmaDeg = 45.0;           // admit physical 4/5-element UCA/ULA aperture floors; covariance gates cue size
    double bearingMaxAgeSec = 3.0;
    double tmaMinSpanSec = 4.0;
    double tmaMaxWindowSec = 6.5;
    uint32_t tmaMinSamples = 6;
    uint32_t tmaMaxPairTracks = 64;
    double tmaMinSpeedKmS = 0.025;              // >= 25 m/s (~49 kt) rejects stationary/slow clutter pairs
    double tmaMaxReducedChi2 = 3.5;             // tighter RF-only TMA fit quality
    double tmaAltPriorKm = 6.0;
    double tmaAltPriorSigmaKm = 10.0;
    double tmaVzPriorSigmaKmS = 0.025;
    double minSiteBaselineSepKm = 0.5;
  };

  Config config{};

  void reset()
  {
    tracks_.clear();
    pairTracks_.clear();
    claimedBearingAcqKeys_.clear();
    nextTrackId_ = 0;
    hasLastCpiSeq_ = false;
    lastCpiSeq_ = 0;
    clockSec_ = 0.0;
  }

  // Convert WGS84 geodetic (latDeg, lonDeg, altM) to local receiver-centered ENU (km).
  static std::array<double, 3> wgs84ToEnuKm(
    const std::array<double, 3>& originLatLonAltM,
    const std::array<double, 3>& targetLatLonAltM)
  {
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    constexpr double kA = 6378137.0;
    constexpr double kE2 = 6.6943799901413165e-3;
    const auto toEcef = [](const std::array<double, 3>& lla) {
      const double lat = lla[0] * kPi / 180.0;
      const double lon = lla[1] * kPi / 180.0;
      const double sinLat = std::sin(lat), cosLat = std::cos(lat);
      const double n = kA / std::sqrt(1.0 - kE2 * sinLat * sinLat);
      return std::array<double, 3>{
        (n + lla[2]) * cosLat * std::cos(lon),
        (n + lla[2]) * cosLat * std::sin(lon),
        (n * (1.0 - kE2) + lla[2]) * sinLat};
    };
    const auto e0 = toEcef(originLatLonAltM);
    const auto e1 = toEcef(targetLatLonAltM);
    const double dx = e1[0] - e0[0];
    const double dy = e1[1] - e0[1];
    const double dz = e1[2] - e0[2];
    const double lat0 = originLatLonAltM[0] * kPi / 180.0;
    const double lon0 = originLatLonAltM[1] * kPi / 180.0;
    const double sinLat = std::sin(lat0), cosLat = std::cos(lat0);
    const double sinLon = std::sin(lon0), cosLon = std::cos(lon0);
    const double eastM = -sinLon * dx + cosLon * dy;
    const double northM = -sinLat * cosLon * dx - sinLat * sinLon * dy + cosLat * dz;
    const double upM = cosLat * cosLon * dx + cosLat * sinLon * dy + sinLat * dz;
    return {eastM * 1e-3, northM * 1e-3, upM * 1e-3};
  }

  // Exact WGS84 ellipsoid altitude (km) from local receiver-centered ENU (km) (Astra #36).
  static double enuKmToWgs84AltKm(
    const std::array<double, 3>& originLatLonAltM,
    const std::array<double, 3>& enuKm)
  {
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    constexpr double kA = 6378137.0;
    constexpr double kE2 = 6.6943799901413165e-3;
    const double lat0 = originLatLonAltM[0] * kPi / 180.0;
    const double lon0 = originLatLonAltM[1] * kPi / 180.0;
    const double sinLat0 = std::sin(lat0), cosLat0 = std::cos(lat0);
    const double sinLon0 = std::sin(lon0), cosLon0 = std::cos(lon0);
    const double n0 = kA / std::sqrt(1.0 - kE2 * sinLat0 * sinLat0);
    const double x0 = (n0 + originLatLonAltM[2]) * cosLat0 * cosLon0;
    const double y0 = (n0 + originLatLonAltM[2]) * cosLat0 * sinLon0;
    const double z0 = (n0 * (1.0 - kE2) + originLatLonAltM[2]) * sinLat0;
    const double eM = enuKm[0] * 1e3, nM = enuKm[1] * 1e3, uM = enuKm[2] * 1e3;
    const double x = x0 - sinLon0 * eM - sinLat0 * cosLon0 * nM + cosLat0 * cosLon0 * uM;
    const double y = y0 + cosLon0 * eM - sinLat0 * sinLon0 * nM + cosLat0 * sinLon0 * uM;
    const double z = z0 + cosLat0 * nM + sinLat0 * uM;
    const double p = std::hypot(x, y);
    double lat = std::atan2(z, p * (1.0 - kE2));
    double altM = 0.0;
    for (int it = 0; it < 6; ++it) {
      const double sinL = std::sin(lat), cosL = std::cos(lat);
      const double nu = kA / std::sqrt(1.0 - kE2 * sinL * sinL);
      altM = (std::abs(cosL) > 1e-10) ? (p / cosL - nu) : (std::abs(z) / std::abs(sinL) - nu * (1.0 - kE2));
      lat = std::atan2(z, p * (1.0 - kE2 * nu / (nu + altM)));
    }
    return altM * 1e-3;
  }

  // Project a 3D constant-velocity ENU state (posEnuKm, velEnuKmS) at t + leadSec
  // into exact bistatic (excessKm, rangeRateKmS, analytic geometric rangeAccelKmS2)
  // for a target transmitter located at targetTxEnuKm (receiver at origin).
  static MultiChannelCoherentCombiner::KinematicHypothesis projectState(
    const std::array<double, 3>& posEnuKm,
    const std::array<double, 3>& velEnuKmS,
    const std::array<double, 3>& targetTxEnuKm,
    double leadSec)
  {
    const std::array<double, 3> p{
      posEnuKm[0] + velEnuKmS[0] * leadSec,
      posEnuKm[1] + velEnuKmS[1] * leadSec,
      posEnuKm[2] + velEnuKmS[2] * leadSec};
    const std::array<double, 3> dTx{
      p[0] - targetTxEnuKm[0],
      p[1] - targetTxEnuKm[1],
      p[2] - targetTxEnuKm[2]};
    const double rRx = norm3(p);
    const double rTx = norm3(dTx);
    const double baseline = norm3(targetTxEnuKm);
    MultiChannelCoherentCombiner::KinematicHypothesis hyp{};
    if (!(rRx > 1e-6) || !(rTx > 1e-6)) return hyp;

    const std::array<double, 3> uRx{p[0] / rRx, p[1] / rRx, p[2] / rRx};
    const std::array<double, 3> uTx{dTx[0] / rTx, dTx[1] / rTx, dTx[2] / rTx};
    const double vDotRx = dot3(uRx, velEnuKmS);
    const double vDotTx = dot3(uTx, velEnuKmS);
    const double vSq = dot3(velEnuKmS, velEnuKmS);

    hyp.excessKm = rRx + rTx - baseline;
    hyp.rangeRateKmS = vDotRx + vDotTx;
    // Analytic geometric curvature d^2(r_rx + r_tx)/dt^2 for constant velocity v:
    hyp.rangeAccelKmS2 =
      std::max(0.0, vSq - vDotRx * vDotRx) / rRx +
      std::max(0.0, vSq - vDotTx * vDotTx) / rTx;
    return hyp;
  }

  // Project 3D state AND position/velocity covariance onto target transmitter's bistatic
  // gradient g_target = u_rx + u_tx_target, including constant-velocity propagation and
  // acceleration maneuver allowance (0.5 * a_max * dt^2, a_max * dt).
  static ProjectedCue projectStateWithUncertainty(
    const Track3D& trk,
    const std::array<double, 3>& targetTxEnuKm,
    uint64_t targetFreqHz,
    double leadSec,
    double propagationAccelSigmaKmS2 = 0.00015)
  {
    ProjectedCue out;
    out.trackId = trk.id;
    out.source = trk.source;
    const std::array<double, 3> p{
      trk.posEnuKm[0] + trk.velEnuKmS[0] * leadSec,
      trk.posEnuKm[1] + trk.velEnuKmS[1] * leadSec,
      trk.posEnuKm[2] + trk.velEnuKmS[2] * leadSec};
    const std::array<double, 3> dTx{
      p[0] - targetTxEnuKm[0],
      p[1] - targetTxEnuKm[1],
      p[2] - targetTxEnuKm[2]};
    const double rRx = norm3(p);
    const double rTx = norm3(dTx);
    if (!(rRx > 1e-6) || !(rTx > 1e-6) || targetFreqHz == 0) return out;

    out.hyp = projectState(trk.posEnuKm, trk.velEnuKmS, targetTxEnuKm, leadSec);
    const std::array<double, 3> uRx{p[0] / rRx, p[1] / rRx, p[2] / rRx};
    const std::array<double, 3> uTx{dTx[0] / rTx, dTx[1] / rTx, dTx[2] / rTx};
    const std::array<double, 3> g{uRx[0] + uTx[0], uRx[1] + uTx[1], uRx[2] + uTx[2]};

    const double dt = std::abs(leadSec);
    const double accelPosStd = 0.5 * propagationAccelSigmaKmS2 * dt * dt;
    const double accelVelStd = propagationAccelSigmaKmS2 * dt;
    const double accelPosVar = accelPosStd * accelPosStd;
    const double accelVelVar = accelVelStd * accelVelStd;

    double varDelayKm2 = 0.0;
    double varVelKm2S2 = 0.0;
    double covDelayVel = 0.0;
    if (trk.hasStateCov6) {
      // Exact 2x6 Jacobian of (excessKm, rangeRateKmS) at t + leadSec wrt state (p0, v0) at t:
      // d(ex)/d(p0, v0) = [g, leadSec * g]
      // d(rr)/d(p0, v0) = [drr_dp, g + leadSec * drr_dp], where drr_dp = ((I - uRx uRx^T)/rRx + (I - uTx uTx^T)/rTx) * v
      const double vDotRx = dot3(uRx, trk.velEnuKmS);
      const double vDotTx = dot3(uTx, trk.velEnuKmS);
      std::array<double, 3> drrDp{};
      for (int i = 0; i < 3; ++i) {
        drrDp[i] = (trk.velEnuKmS[i] - vDotRx * uRx[i]) / rRx +
                   (trk.velEnuKmS[i] - vDotTx * uTx[i]) / rTx;
      }
      std::array<double, 6> jEx{g[0], g[1], g[2], leadSec * g[0], leadSec * g[1], leadSec * g[2]};
      std::array<double, 6> jRr{
        drrDp[0], drrDp[1], drrDp[2],
        g[0] + leadSec * drrDp[0], g[1] + leadSec * drrDp[1], g[2] + leadSec * drrDp[2]};
      // Contract initial 6x6 state covariance through exact propagated Jacobian (jEx, jRr)
      for (int r = 0; r < 6; ++r) {
        for (int c = 0; c < 6; ++c) {
          const double q = trk.stateCov6[r][c];
          varDelayKm2 += jEx[r] * q * jEx[c];
          varVelKm2S2 += jRr[r] * q * jRr[c];
          covDelayVel += jEx[r] * q * jRr[c];
        }
      }
      // Add consistent constant-acceleration maneuver covariance Q(leadSec) at the target state
      // using target-time Jacobian J_target = [[g, 0], [drrDp, g]] (no double-propagation of accelVelVar!).
      const double qPv = 0.5 * propagationAccelSigmaKmS2 * propagationAccelSigmaKmS2 * dt * dt * dt *
                         ((leadSec >= 0.0) ? 1.0 : -1.0);
      const double gDotG = dot3(g, g);
      const double gDotDrr = dot3(g, drrDp);
      const double drrDotDrr = dot3(drrDp, drrDp);
      varDelayKm2 += accelPosVar * gDotG;
      varVelKm2S2 += accelPosVar * drrDotDrr + 2.0 * qPv * gDotDrr + accelVelVar * gDotG;
      covDelayVel += accelPosVar * gDotDrr + qPv * gDotG;
    } else {
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
          const double diag = (r == c) ? 1.0 : 0.0;
          const double pCovLead = trk.posCovKm2[r][c] +
            (dt * dt) * trk.velCovKm2S2[r][c] + diag * accelPosVar;
          const double vCovLead = trk.velCovKm2S2[r][c] + diag * accelVelVar;
          varDelayKm2 += g[r] * pCovLead * g[c];
          varVelKm2S2 += g[r] * vCovLead * g[c];
        }
      }
    }
    if (!std::isfinite(varDelayKm2) || !std::isfinite(varVelKm2S2) ||
        varDelayKm2 < 0.0 || varVelKm2S2 < 0.0)
      return out;

    out.sigmaDelayKm = std::sqrt(varDelayKm2);
    out.sigmaRangeRateKmS = std::sqrt(varVelKm2S2);
    out.sigmaDopplerHz =
      (double(targetFreqHz) / MultiChannelCoherentCombiner::kSpeedOfLightKmS) * out.sigmaRangeRateKmS;
    if (varDelayKm2 > 1e-18 && varVelKm2S2 > 1e-18 && std::isfinite(covDelayVel)) {
      // Note: Doppler = -(fc/c) * rangeRate => sign of correlation flips wrt rangeRate!
      out.corrDelayDoppler = std::clamp(
        -covDelayVel / std::sqrt(varDelayKm2 * varVelKm2S2), -0.98, 0.98);
    }
    out.valid = std::isfinite(out.sigmaDelayKm) && std::isfinite(out.sigmaDopplerHz);
    return out;
  }

  void update(uint64_t cpiSequence, double dtSec,
              const std::vector<SiteTrackObs>& confirmedSiteTracks,
              const std::vector<BearingObs>& bearingObs = {})
  {
    // Reject duplicate or regressing CPI sequence numbers without mutating track state.
    if (hasLastCpiSeq_ && cpiSequence <= lastCpiSeq_) return;
    const uint64_t seqDelta = hasLastCpiSeq_ ? (cpiSequence - lastCpiSeq_) : 1u;
    hasLastCpiSeq_ = true;
    lastCpiSeq_ = cpiSequence;
    // Expire tracks whose missed-sequence gap already exceeded maxCoastCpis BEFORE association (Astra H9).
    if (seqDelta > 1u) {
      const uint64_t missedBeforeNow = seqDelta - 1u;
      tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track3D& trk) {
        return uint64_t(trk.coasted) + missedBeforeNow > uint64_t(config.maxCoastCpis);
      }), tracks_.end());
    }
    const double safeDt = (std::isfinite(dtSec) && dtSec > 0.0) ? dtSec : 0.0;

    // Group observations by distinct siteIndex, bounded to config.maxTracksPerSite per site.
    std::map<int, std::vector<const SiteTrackObs*>> bySite;
    for (const auto& obs : confirmedSiteTracks) {
      if (obs.siteIndex < 0) continue;
      if (!std::isfinite(obs.excessKm) || !std::isfinite(obs.rangeRateKmS)) continue;
      auto& vec = bySite[obs.siteIndex];
      if (vec.size() < config.maxTracksPerSite) vec.push_back(&obs);
    }

    std::vector<Candidate3D> rawSolutions;
    if (bySite.size() >= 3) {
      std::vector<int> siteIds;
      siteIds.reserve(bySite.size());
      for (const auto& kv : bySite) siteIds.push_back(kv.first);

      const std::size_t nSites = siteIds.size();
      uint32_t nextTripleId = 0;
      for (std::size_t s0 = 0; s0 < nSites; ++s0) {
        const auto& v0 = bySite[siteIds[s0]];
        for (std::size_t s1 = s0 + 1; s1 < nSites; ++s1) {
          const auto& v1 = bySite[siteIds[s1]];
          for (std::size_t s2 = s1 + 1; s2 < nSites; ++s2) {
            const auto& v2 = bySite[siteIds[s2]];
            for (const SiteTrackObs* o0 : v0) {
              for (const SiteTrackObs* o1 : v1) {
                for (const SiteTrackObs* o2 : v2) {
                  solveTriple(*o0, *o1, *o2, ++nextTripleId, rawSolutions);
                }
              }
            }
          }
        }
      }
    }

    // Validate every triple solution against ALL available sites (N >= 3) so a 4th+ site
    // breaks geometric mirror ambiguity (Astra #18). If absorbing an extra site degrades the
    // exact 3-site fit above rmsTol (e.g., accidentally brushing another target's observation
    // in partial visibility), retain the clean 3-site hypothesis alongside the absorbed one
    // so Step B's global assignment can evaluate both cleanly (Astra R5-C1).
    std::vector<Candidate3D> preservedBase3;
    for (auto& cand : rawSolutions) {
      const Candidate3D base3Copy = cand;
      const double rangeGateKm = std::min(
        config.maxRangeRmsKm,
        3.0 * std::max(config.nominalRangeSigmaKm, cand.rangeRmsKm));
      const double velGateKmS = std::min(
        config.maxVelRmsKmS,
        3.0 * std::max(config.nominalRangeRateSigmaKmS, cand.velRmsKmS));
      double sumRangeSq = 3.0 * cand.rangeRmsKm * cand.rangeRmsKm;
      double sumVelSq = 3.0 * cand.velRmsKmS * cand.velRmsKmS;
      std::size_t nMatched = cand.contributors.size();
      for (const auto& kv : bySite) {
        bool alreadyUsed = false;
        for (const SiteTrackObs* used : cand.contributors) {
          if (used->siteIndex == kv.first) { alreadyUsed = true; break; }
        }
        if (alreadyUsed) continue;
        const SiteTrackObs* bestObs = nullptr;
        double bestErrSq = 0.0;
        double bestDr = 0.0, bestDv = 0.0;
        for (const SiteTrackObs* obs : kv.second) {
          const auto pred = projectState(cand.pos, cand.vel, obs->txEnuKm, 0.0);
          const double dr = std::abs(pred.excessKm - obs->excessKm);
          const double dv = std::abs(pred.rangeRateKmS - obs->rangeRateKmS);
          if (dr <= rangeGateKm && dv <= velGateKmS) {
            const double nr = dr / std::max(1e-6, config.maxRangeRmsKm);
            const double nv = dv / std::max(1e-6, config.maxVelRmsKmS);
            const double errSq = nr * nr + nv * nv;
            if (!bestObs || errSq < bestErrSq) {
              bestObs = obs;
              bestErrSq = errSq;
              bestDr = dr;
              bestDv = dv;
            }
          }
        }
        if (bestObs) {
          cand.contributors.push_back(bestObs);
          sumRangeSq += bestDr * bestDr;
          sumVelSq += bestDv * bestDv;
          ++nMatched;
        }
      }
      cand.supportCount = nMatched;
      if (nMatched > 3u) {
        cand.rangeRmsKm = std::sqrt(sumRangeSq / double(nMatched));
        cand.velRmsKmS = std::sqrt(sumVelSq / double(nMatched));
        cand.score =
          (cand.rangeRmsKm / std::max(1e-6, config.maxRangeRmsKm)) *
          (cand.rangeRmsKm / std::max(1e-6, config.maxRangeRmsKm)) +
          (cand.velRmsKmS / std::max(1e-6, config.maxVelRmsKmS)) *
          (cand.velRmsKmS / std::max(1e-6, config.maxVelRmsKmS));
        // Preserve the clean base-3 hypothesis whenever 4-site absorption could steal a
        // neighboring target's observation (even with < 5 m residual, Astra R6 CRITICAL-1)
        // or when higher-order absorption degrades RMS.
        if (nMatched == 4u || cand.rangeRmsKm > base3Copy.rangeRmsKm + 1e-4) {
          preservedBase3.push_back(base3Copy);
        }
      }
    }
    for (auto& b3 : preservedBase3) rawSolutions.push_back(std::move(b3));

    // Sort by (supportCount DESC, score ASC).
    std::sort(rawSolutions.begin(), rawSolutions.end(),
      [](const Candidate3D& a, const Candidate3D& b) {
        if (a.supportCount != b.supportCount) return a.supportCount > b.supportCount;
        return a.score < b.score;
      });

    // Step A: Deduplicate identical numerical convergences on the exact same observation set
    // while preserving distinct mirror roots (> 1 m apart) and distinct observation assignments
    // so Step B resolves BOTH mirror ambiguity and multi-target ownership globally (Astra R4-M4 / R5-C1).
    const double rmsTol = std::max(5e-3, 0.25 * config.nominalRangeSigmaKm);
    std::vector<Candidate3D> deduped;
    deduped.reserve(rawSolutions.size());
    for (std::size_t i = 0; i < rawSolutions.size(); ++i) {
      const auto& cand = rawSolutions[i];
      bool dup = false;
      for (const auto& kept : deduped) {
        if (cand.contributors.size() != kept.contributors.size()) continue;
        const bool sameTriple = (cand.tripleId == kept.tripleId);
        const double posTol = sameTriple ? 1e-3 : config.dedupPosKm;
        const double velTol = sameTriple ? 1e-3 : config.dedupVelKmS;
        if (dist3(cand.pos, kept.pos) <= posTol && dist3(cand.vel, kept.vel) <= velTol) {
          bool exactSameObs = true;
          for (const SiteTrackObs* oa : cand.contributors) {
            if (std::find(kept.contributors.begin(), kept.contributors.end(), oa) == kept.contributors.end()) {
              exactSameObs = false;
              break;
            }
          }
          if (exactSameObs) {
            dup = true;
            break;
          }
        }
      }
      if (!dup) deduped.push_back(cand);
    }

    // Step B: Connected-component global maximum-explained-observation disjoint assignment
    // with symmetric ambiguity intersection (Astra R4-C1 / R5-C1, Subagent R5 #4).
    // Two candidates conflict iff they share any SiteTrackObs*. Within each connected conflict
    // component, we find all mutually disjoint candidate assignments maximizing total explained
    // observations, filter to near-optimal fit quality (RMS/score), and accept ONLY candidates
    // present in EVERY near-optimal global assignment (strictly order-independent & fail-closed).
    std::vector<Candidate3D> solutions;
    constexpr std::size_t kMaxSolutionsPerCpi = 64u;
    const std::size_t nDedup = deduped.size();
    solutions.reserve(std::min(nDedup, kMaxSolutionsPerCpi));
    std::vector<std::vector<std::size_t>> conflictAdj(nDedup);
    for (std::size_t a = 0; a < nDedup; ++a) {
      for (std::size_t b = a + 1; b < nDedup; ++b) {
        bool shares = false;
        for (const SiteTrackObs* oa : deduped[a].contributors) {
          if (std::find(deduped[b].contributors.begin(), deduped[b].contributors.end(), oa) !=
              deduped[b].contributors.end()) {
            shares = true;
            break;
          }
        }
        if (shares) {
          conflictAdj[a].push_back(b);
          conflictAdj[b].push_back(a);
        }
      }
    }
    std::vector<bool> visitedComp(nDedup, false);
    for (std::size_t start = 0; start < nDedup && solutions.size() < kMaxSolutionsPerCpi; ++start) {
      if (visitedComp[start]) continue;
      std::vector<std::size_t> comp;
      comp.push_back(start);
      visitedComp[start] = true;
      for (std::size_t q = 0; q < comp.size(); ++q) {
        for (std::size_t nb : conflictAdj[comp[q]]) {
          if (!visitedComp[nb]) {
            visitedComp[nb] = true;
            comp.push_back(nb);
          }
        }
      }
      if (comp.size() == 1u) {
        solutions.push_back(std::move(deduped[comp[0]]));
        continue;
      }
      // Sort component nodes by (supportCount DESC, score ASC) for tight branch-and-bound pruning.
      std::sort(comp.begin(), comp.end(), [&](std::size_t x, std::size_t y) {
        if (deduped[x].supportCount != deduped[y].supportCount)
          return deduped[x].supportCount > deduped[y].supportCount;
        return deduped[x].score < deduped[y].score;
      });
      // Pre-prune strictly dominated lower-support mixed ghosts when disjoint tight-fit >= 4-site
      // targets form a boundary-uncontested cover (Astra R6 HIGH-2, preserving CRITICAL-1 safety).
      if (comp.size() > 12u) {
        std::vector<std::size_t> domSet;
        std::vector<const SiteTrackObs*> domCovered;
        std::size_t domMinSupport = 0u;
        for (std::size_t idxC : comp) {
          const auto& c = deduped[idxC];
          if (c.supportCount < 4u || c.rangeRmsKm > rmsTol || c.score > 0.02) continue;
          bool overlaps = false;
          for (const SiteTrackObs* oa : c.contributors) {
            if (std::find(domCovered.begin(), domCovered.end(), oa) != domCovered.end()) {
              overlaps = true;
              break;
            }
          }
          if (!overlaps) {
            domSet.push_back(idxC);
            for (const SiteTrackObs* oa : c.contributors) domCovered.push_back(oa);
            domMinSupport = (domMinSupport == 0u) ? c.supportCount : std::min(domMinSupport, c.supportCount);
          }
        }
        if (domMinSupport >= 4u && !domCovered.empty()) {
          // Identify boundary-contested observations shared with any candidate using outside obs.
          std::vector<const SiteTrackObs*> contestedObs;
          for (std::size_t idxC : comp) {
            const auto& c = deduped[idxC];
            bool hasIn = false, hasOut = false;
            for (const SiteTrackObs* oa : c.contributors) {
              if (std::find(domCovered.begin(), domCovered.end(), oa) != domCovered.end()) hasIn = true;
              else hasOut = true;
            }
            if (hasIn && hasOut) {
              for (const SiteTrackObs* oa : c.contributors) {
                if (std::find(domCovered.begin(), domCovered.end(), oa) != domCovered.end() &&
                    std::find(contestedObs.begin(), contestedObs.end(), oa) == contestedObs.end()) {
                  contestedObs.push_back(oa);
                }
              }
            }
          }
          // Retain only dominant targets whose observations are completely uncontested at the boundary.
          std::vector<std::size_t> safeDomSet;
          std::vector<const SiteTrackObs*> safeDomCovered;
          std::size_t safeDomMin = 0u;
          double safeDomTotalRms = 0.0, safeDomTotalScore = 0.0;
          for (std::size_t idxD : domSet) {
            const auto& d = deduped[idxD];
            bool touchesContested = false;
            for (const SiteTrackObs* oa : d.contributors) {
              if (std::find(contestedObs.begin(), contestedObs.end(), oa) != contestedObs.end()) {
                touchesContested = true;
                break;
              }
            }
            if (!touchesContested) {
              safeDomSet.push_back(idxD);
              safeDomTotalRms += d.rangeRmsKm;
              safeDomTotalScore += d.score;
              for (const SiteTrackObs* oa : d.contributors) safeDomCovered.push_back(oa);
              safeDomMin = (safeDomMin == 0u) ? d.supportCount : std::min(safeDomMin, d.supportCount);
            }
          }
          std::vector<const SiteTrackObs*> compUniqueObs;
          for (std::size_t idxC : comp) {
            for (const SiteTrackObs* oa : deduped[idxC].contributors) {
              if (std::find(compUniqueObs.begin(), compUniqueObs.end(), oa) == compUniqueObs.end())
                compUniqueObs.push_back(oa);
            }
          }
          const bool completeTightCover =
            !safeDomSet.empty() && safeDomCovered.size() == compUniqueObs.size();
          const double maxNearRms = safeDomTotalRms + rmsTol * double(std::max<std::size_t>(1u, compUniqueObs.size() / 3u));
          const double maxNearScore = safeDomTotalScore + 0.02 * double(std::max<std::size_t>(1u, compUniqueObs.size() / 3u));
          if (safeDomMin >= 4u && !safeDomCovered.empty()) {
            std::vector<std::size_t> filtered;
            filtered.reserve(comp.size());
            for (std::size_t idxC : comp) {
              const auto& c = deduped[idxC];
              const bool isSafeDom =
                std::find(safeDomSet.begin(), safeDomSet.end(), idxC) != safeDomSet.end();
              if (!isSafeDom) {
                bool allCovered = true;
                for (const SiteTrackObs* oa : c.contributors) {
                  if (std::find(safeDomCovered.begin(), safeDomCovered.end(), oa) == safeDomCovered.end()) {
                    allCovered = false;
                    break;
                  }
                }
                if (allCovered &&
                    (c.supportCount < safeDomMin ||
                     (completeTightCover && (c.rangeRmsKm > maxNearRms || c.score > maxNearScore)))) {
                  continue;
                }
              }
              filtered.push_back(idxC);
            }
            comp.swap(filtered);
          }
        }
      }
      // Bound exact branch-and-bound component size; fail closed on oversized ambiguous cliques.
      if (comp.size() > 64u) continue;
      const std::size_t K = comp.size();
      std::vector<uint64_t> compAdjMask(K, 0ULL);
      for (std::size_t a = 0; a < K; ++a) {
        for (std::size_t b = a + 1; b < K; ++b) {
          if (std::find(conflictAdj[comp[a]].begin(), conflictAdj[comp[a]].end(), comp[b]) !=
              conflictAdj[comp[a]].end()) {
            compAdjMask[a] |= (1ULL << b);
            compAdjMask[b] |= (1ULL << a);
          }
        }
      }
      std::vector<std::size_t> suffixObs(K + 1, 0u);
      for (std::size_t a = K; a > 0; --a)
        suffixObs[a - 1] = suffixObs[a] + deduped[comp[a - 1]].supportCount;

      struct AssignRec {
        uint64_t mask;
        std::size_t obs;
        std::size_t count;
        double totalRms;
        double totalScore;
      };
      std::size_t bestObs = 0u;
      std::vector<AssignRec> bestAssigns;
      std::size_t statesVisited = 0u;
      constexpr std::size_t kMaxStates = 16384u;
      bool searchTruncated = false;
      bool bestOverflowed = false;

      auto dfs = [&](auto& self, std::size_t idx, uint64_t chosen, uint64_t avail,
                     std::size_t curObs, std::size_t curCount, double curRms, double curScore) -> void {
        if (searchTruncated) return;
        if (++statesVisited > kMaxStates) { searchTruncated = true; return; }
        if (curObs + suffixObs[idx] < bestObs) return;
        while (idx < K && ((avail & (1ULL << idx)) == 0ULL)) ++idx;
        if (idx >= K) {
          if (curObs > bestObs) {
            bestObs = curObs;
            bestOverflowed = false;
            bestAssigns.clear();
            bestAssigns.push_back({chosen, curObs, curCount, curRms, curScore});
          } else if (curObs == bestObs && curObs > 0u) {
            // Fail closed if tied optimal assignments overflow the buffer (Astra R6 HIGH-1 / SubR6 #2).
            if (bestAssigns.size() >= 256u) {
              bestOverflowed = true;
            } else {
              bestAssigns.push_back({chosen, curObs, curCount, curRms, curScore});
            }
          }
          return;
        }
        const auto& c = deduped[comp[idx]];
        const uint64_t nextAvail = avail & ~((1ULL << idx) | compAdjMask[idx]);
        self(self, idx + 1, chosen | (1ULL << idx), nextAvail,
             curObs + c.supportCount, curCount + 1, curRms + c.rangeRmsKm, curScore + c.score);
        if ((avail & compAdjMask[idx]) != 0ULL) {
          self(self, idx + 1, chosen, avail & ~(1ULL << idx),
               curObs, curCount, curRms, curScore);
        }
      };

      const uint64_t allMask = (K == 64u) ? ~0ULL : ((1ULL << K) - 1ULL);
      dfs(dfs, 0u, 0ULL, allMask, 0u, 0u, 0.0, 0.0);
      if (searchTruncated || bestOverflowed || bestAssigns.empty()) continue;

      double bestRms = bestAssigns[0].totalRms;
      double bestScore = bestAssigns[0].totalScore;
      for (const auto& ar : bestAssigns) {
        if (ar.totalRms < bestRms) bestRms = ar.totalRms;
        if (ar.totalScore < bestScore) bestScore = ar.totalScore;
      }
      uint64_t commonMask = ~0ULL;
      std::size_t nearOptCount = 0u;
      for (const auto& ar : bestAssigns) {
        const double scaleCnt = double(std::max<std::size_t>(1u, ar.count));
        const bool rmsNear = (ar.totalRms - bestRms) <= rmsTol * scaleCnt;
        const bool scoreNear = (ar.totalScore - bestScore) <= 0.02 * scaleCnt;
        if (rmsNear && scoreNear) {
          commonMask &= ar.mask;
          ++nearOptCount;
        }
      }
      if (nearOptCount == 0u || commonMask == 0ULL) continue;
      for (std::size_t a = 0; a < K && solutions.size() < kMaxSolutionsPerCpi; ++a) {
        if ((commonMask & (1ULL << a)) != 0ULL) {
          solutions.push_back(std::move(deduped[comp[a]]));
        }
      }
    }

    // Predict existing 3D tracks forward by p + v * dtSec.
    std::vector<std::array<double, 3>> predPos(tracks_.size());
    for (std::size_t i = 0; i < tracks_.size(); ++i) {
      predPos[i] = {
        tracks_[i].posEnuKm[0] + tracks_[i].velEnuKmS[0] * safeDt,
        tracks_[i].posEnuKm[1] + tracks_[i].velEnuKmS[1] * safeDt,
        tracks_[i].posEnuKm[2] + tracks_[i].velEnuKmS[2] * safeDt};
    }

    // Greedy nearest-neighbor association within assocPosKm & assocVelKmS.
    struct AssocPair
    {
      std::size_t trkIdx;
      std::size_t solIdx;
      double normDist;
    };
    std::vector<AssocPair> pairs;
    for (std::size_t ti = 0; ti < tracks_.size(); ++ti) {
      for (std::size_t si = 0; si < solutions.size(); ++si) {
        const double dp = dist3(solutions[si].pos, predPos[ti]);
        const double dv = dist3(solutions[si].vel, tracks_[ti].velEnuKmS);
        if (dp <= config.assocPosKm && dv <= config.assocVelKmS) {
          const double np = dp / std::max(1e-6, config.assocPosKm);
          const double nv = dv / std::max(1e-6, config.assocVelKmS);
          pairs.push_back({ti, si, np * np + nv * nv});
        }
      }
    }
    std::sort(pairs.begin(), pairs.end(),
      [](const AssocPair& a, const AssocPair& b) { return a.normDist < b.normDist; });

    std::vector<bool> trackMatched(tracks_.size(), false);
    std::vector<bool> solMatched(solutions.size(), false);
    for (const auto& pair : pairs) {
      if (trackMatched[pair.trkIdx] || solMatched[pair.solIdx]) continue;
      trackMatched[pair.trkIdx] = true;
      solMatched[pair.solIdx] = true;
      auto& trk = tracks_[pair.trkIdx];
      const auto& sol = solutions[pair.solIdx];
      trk.posEnuKm = sol.pos;
      trk.velEnuKmS = sol.vel;
      trk.posCovKm2 = sol.posCovKm2;
      trk.velCovKm2S2 = sol.velCovKm2S2;
      trk.rangeRmsKm = sol.rangeRmsKm;
      trk.velRmsKmS = sol.velRmsKmS;
      // Enforce documented consecutive-CPI confirmation contract (Astra native continuity note):
      // a sequence gap (e.g. 1, missing, 3) or coast interval resets tentative hit accumulation.
      const bool consecutive = (cpiSequence == trk.lastUpdateSeq + 1u) && (trk.coasted == 0u);
      if (consecutive) {
        ++trk.hits;
      } else if (!trk.confirmed) {
        trk.hits = 1u;
      }
      trk.coasted = 0;
      if (trk.hits >= config.confirmationCpis) trk.confirmed = true;
      trk.lastUpdateSeq = cpiSequence;
    }

    // Coast unassociated existing tracks up to maxCoastCpis, delete older ones.
    std::vector<Track3D> nextTracks;
    nextTracks.reserve(tracks_.size() + solutions.size());
    for (std::size_t ti = 0; ti < tracks_.size(); ++ti) {
      if (trackMatched[ti]) {
        nextTracks.push_back(tracks_[ti]);
      } else {
        auto trk = tracks_[ti];
        trk.posEnuKm = predPos[ti];
        const double ap = 0.5 * config.propagationAccelSigmaKmS2 * safeDt * safeDt;
        const double av = config.propagationAccelSigmaKmS2 * safeDt;
        for (int r = 0; r < 3; ++r) {
          for (int c = 0; c < 3; ++c) {
            trk.posCovKm2[r][c] += (safeDt * safeDt) * trk.velCovKm2S2[r][c];
          }
          trk.posCovKm2[r][r] += ap * ap;
          trk.velCovKm2S2[r][r] += av * av;
        }
        trk.coasted += uint32_t(std::min<uint64_t>(seqDelta, uint64_t(config.maxCoastCpis) + 1u));
        if (trk.coasted <= config.maxCoastCpis) nextTracks.push_back(trk);
      }
    }

    // Initiate new tentative 3D tracks from unassociated solutions.
    for (std::size_t si = 0; si < solutions.size(); ++si) {
      if (solMatched[si]) continue;
      Track3D trk;
      trk.id = ++nextTrackId_;
      trk.posEnuKm = solutions[si].pos;
      trk.velEnuKmS = solutions[si].vel;
      trk.posCovKm2 = solutions[si].posCovKm2;
      trk.velCovKm2S2 = solutions[si].velCovKm2S2;
      trk.rangeRmsKm = solutions[si].rangeRmsKm;
      trk.velRmsKmS = solutions[si].velRmsKmS;
      trk.hits = 1;
      trk.coasted = 0;
      trk.confirmed = (1u >= config.confirmationCpis);
      trk.lastUpdateSeq = cpiSequence;
      nextTracks.push_back(trk);
    }

    tracks_ = std::move(nextTracks);
    clockSec_ += safeDt;
    if ((config.enableTwoTowerBearingCue || config.enableTwoTowerTmaCue) && bySite.size() >= 2u) {
      updateTwoTowerCueTracks(cpiSequence, seqDelta, safeDt, bySite, bearingObs);
    } else if (seqDelta > 1u || !pairTracks_.empty()) {
      ageAndPrunePairTracks(seqDelta, safeDt);
    }
  }

  std::vector<MultiChannelCoherentCombiner::KinematicHypothesis> projectConfirmedCues(
    const std::array<double, 3>& targetTxEnuKm, double leadSec) const
  {
    std::vector<MultiChannelCoherentCombiner::KinematicHypothesis> cues;
    for (const auto& trk : confirmedTracks()) {
      cues.push_back(projectState(trk.posEnuKm, trk.velEnuKmS, targetTxEnuKm, leadSec));
    }
    return cues;
  }

  std::vector<ProjectedCue> projectConfirmedCuesWithUncertainty(
    const std::array<double, 3>& targetTxEnuKm, uint64_t targetFreqHz, double leadSec) const
  {
    std::vector<ProjectedCue> cues;
    for (const auto& trk : confirmedTracks()) {
      auto cue = projectStateWithUncertainty(
        trk, targetTxEnuKm, targetFreqHz, leadSec, config.propagationAccelSigmaKmS2);
      if (cue.valid) cues.push_back(std::move(cue));
    }
    return cues;
  }

  const std::vector<Track3D>& tracks() const noexcept { return tracks_; }

  std::vector<Track3D> confirmedTracks() const
  {
    std::vector<Track3D> out;
    for (const auto& trk : tracks_) {
      if (trk.confirmed) out.push_back(trk);
    }
    // Append confirmed 2-tower+bearing tracks first, then 2-tower TMA tracks, deduped against higher-priority tracks.
    auto appendIfUnique = [&](const Track3D& cand) {
      for (const auto& existing : out) {
        if (dist3(existing.posEnuKm, cand.posEnuKm) <= std::max(1.5, config.dedupPosKm)) return false;
      }
      out.push_back(cand);
      return true;
    };
    std::vector<std::pair<int, std::string>> claimedPairObs;
    auto obsClaimed = [&](int site, const std::string& tid) {
      for (const auto& kv : claimedPairObs) if (kv.first == site && kv.second == tid) return true;
      return false;
    };
    for (const CueSource src : {CueSource::TwoTowerBearing, CueSource::TwoTowerTma}) {
      for (const auto& pt : pairTracks_) {
        if (obsClaimed(pt.site0, pt.id0) || obsClaimed(pt.site1, pt.id1)) continue;
        bool added = false;
        if (pt.hasTrack && pt.track.confirmed && pt.track.source == src) added |= appendIfUnique(pt.track);
        if (pt.hasAltTrack && pt.altTrack.confirmed && pt.altTrack.source == src) added |= appendIfUnique(pt.altTrack);
        if (added) {
          claimedPairObs.emplace_back(pt.site0, pt.id0);
          claimedPairObs.emplace_back(pt.site1, pt.id1);
        }
      }
    }
    return out;
  }

private:
  struct Candidate3D
  {
    std::array<double, 3> pos{0.0, 0.0, 0.0};
    std::array<double, 3> vel{0.0, 0.0, 0.0};
    std::array<std::array<double, 3>, 3> posCovKm2{};
    std::array<std::array<double, 3>, 3> velCovKm2S2{};
    double rangeRmsKm = 0.0;
    double velRmsKmS = 0.0;
    double score = 0.0;
    std::vector<const SiteTrackObs*> contributors{};
    std::size_t supportCount = 3;
    uint32_t tripleId = 0;
  };

  static double dot3(const std::array<double, 3>& a, const std::array<double, 3>& b) noexcept
  {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
  }

  static double norm3(const std::array<double, 3>& a) noexcept
  {
    return std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
  }

  static double dist3(const std::array<double, 3>& a, const std::array<double, 3>& b) noexcept
  {
    const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
  }

  static bool solve3x3(std::array<std::array<double, 3>, 3> A,
                       std::array<double, 3> b,
                       std::array<double, 3>& x) noexcept
  {
    for (int col = 0; col < 3; ++col) {
      int pivot = col;
      double maxAbs = std::abs(A[col][col]);
      for (int row = col + 1; row < 3; ++row) {
        const double v = std::abs(A[row][col]);
        if (v > maxAbs) {
          maxAbs = v;
          pivot = row;
        }
      }
      if (!(maxAbs > 1e-12) || !std::isfinite(maxAbs)) return false;
      if (pivot != col) {
        std::swap(A[col], A[pivot]);
        std::swap(b[col], b[pivot]);
      }
      const double invDiag = 1.0 / A[col][col];
      for (int row = col + 1; row < 3; ++row) {
        const double factor = A[row][col] * invDiag;
        for (int k = col + 1; k < 3; ++k) A[row][k] -= factor * A[col][k];
        b[row] -= factor * b[col];
      }
    }
    for (int row = 2; row >= 0; --row) {
      double rhs = b[row];
      for (int k = row + 1; k < 3; ++k) rhs -= A[row][k] * x[k];
      x[row] = rhs / A[row][row];
      if (!std::isfinite(x[row])) return false;
    }
    return true;
  }

  void solveTriple(const SiteTrackObs& o0, const SiteTrackObs& o1, const SiteTrackObs& o2,
                   uint32_t tripleId,
                   std::vector<Candidate3D>& out) const
  {
    const std::array<const SiteTrackObs*, 3> obs{&o0, &o1, &o2};
    std::array<double, 3> baselines{};
    std::array<double, 3> totals{};
    for (int i = 0; i < 3; ++i) {
      baselines[i] = norm3(obs[i]->txEnuKm);
      totals[i] = obs[i]->excessKm + baselines[i];
      if (!(totals[i] > 1e-3) || obs[i]->excessKm < -0.5) return;
    }

    // Build initial seeds: analytical planar-tx seed (exact when tx_z == 0) + multi-start compass grid.
    std::vector<std::array<double, 3>> seeds;
    seeds.reserve(16);
    {
      std::array<std::array<double, 3>, 3> linA{};
      std::array<double, 3> linB{};
      for (int i = 0; i < 3; ++i) {
        linA[i][0] = obs[i]->txEnuKm[0];
        linA[i][1] = obs[i]->txEnuKm[1];
        linA[i][2] = -totals[i];
        linB[i] = 0.5 * (baselines[i] * baselines[i] - totals[i] * totals[i]);
      }
      std::array<double, 3> xyr{};
      if (solve3x3(linA, linB, xyr) && xyr[2] > 0.1 &&
          std::hypot(xyr[0], xyr[1]) <= config.maxHorizRangeKm * 1.25) {
        const double zSq = xyr[2] * xyr[2] - (xyr[0] * xyr[0] + xyr[1] * xyr[1]);
        const double zSeed = std::clamp(std::sqrt(std::max(0.25, zSq)), 0.5, 14.0);
        seeds.push_back({xyr[0], xyr[1], zSeed});
        seeds.push_back({xyr[0], xyr[1], 4.0});
        // Always evaluate negative-Z mirror seed so admissible low-altitude mirrors are never
        // hidden at any receiver elevation (Astra R5-H1); exact WGS84 altitude filtering decides.
        seeds.push_back({xyr[0], xyr[1], -std::min(zSeed, 0.5)});
        if (zSeed > 0.5) seeds.push_back({xyr[0], xyr[1], -zSeed});
      }
    }
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    for (int a = 0; a < 8; ++a) {
      const double ang = double(a) * (2.0 * kPi / 8.0);
      seeds.push_back({25.0 * std::cos(ang), 25.0 * std::sin(ang), 5.0});
    }
    for (int a = 0; a < 4; ++a) {
      const double ang = (double(a) + 0.5) * (2.0 * kPi / 4.0);
      seeds.push_back({65.0 * std::cos(ang), 65.0 * std::sin(ang), 7.0});
    }

    auto evalRangeRes = [&](const std::array<double, 3>& p,
                            std::array<double, 3>& resOut,
                            std::array<std::array<double, 3>, 3>& jacOut) -> bool {
      const double rRx = norm3(p);
      if (!(rRx > 1e-4)) return false;
      const std::array<double, 3> uRx{p[0] / rRx, p[1] / rRx, p[2] / rRx};
      for (int i = 0; i < 3; ++i) {
        const std::array<double, 3> d{
          p[0] - obs[i]->txEnuKm[0],
          p[1] - obs[i]->txEnuKm[1],
          p[2] - obs[i]->txEnuKm[2]};
        const double rTx = norm3(d);
        if (!(rTx > 1e-4)) return false;
        resOut[i] = (rRx + rTx - baselines[i]) - obs[i]->excessKm;
        jacOut[i][0] = uRx[0] + d[0] / rTx;
        jacOut[i][1] = uRx[1] + d[1] / rTx;
        jacOut[i][2] = uRx[2] + d[2] / rTx;
      }
      return true;
    };

    for (const auto& seed : seeds) {
      std::array<double, 3> p = seed;
      double lambda = 1e-3;
      std::array<double, 3> f{};
      std::array<std::array<double, 3>, 3> J{};
      if (!evalRangeRes(p, f, J)) continue;
      double cost = 0.5 * dot3(f, f);

      for (int iter = 0; iter < 25; ++iter) {
        if (cost < 1e-12) break;
        std::array<std::array<double, 3>, 3> H{};
        std::array<double, 3> g{0.0, 0.0, 0.0};
        for (int i = 0; i < 3; ++i) {
          for (int r = 0; r < 3; ++r) {
            g[r] -= J[i][r] * f[i];
            for (int c = 0; c < 3; ++c) H[r][c] += J[i][r] * J[i][c];
          }
        }
        for (int r = 0; r < 3; ++r) H[r][r] += lambda;

        std::array<double, 3> dp{};
        if (!solve3x3(H, g, dp)) {
          lambda = std::min(1e6, lambda * 10.0);
          continue;
        }
        const double stepNorm = norm3(dp);
        if (stepNorm > 25.0) {
          const double scale = 25.0 / stepNorm;
          dp[0] *= scale;
          dp[1] *= scale;
          dp[2] *= scale;
        }
        std::array<double, 3> pNew{p[0] + dp[0], p[1] + dp[1], p[2] + dp[2]};

        std::array<double, 3> fNew{};
        std::array<std::array<double, 3>, 3> jNew{};
        if (evalRangeRes(pNew, fNew, jNew)) {
          const double costNew = 0.5 * dot3(fNew, fNew);
          if (costNew < cost) {
            p = pNew;
            f = fNew;
            J = jNew;
            cost = costNew;
            lambda = std::max(1e-7, lambda * 0.3);
            if (stepNorm < 1e-6 && cost < 1e-10) break;
            continue;
          }
        }
        lambda = std::min(1e6, lambda * 5.0);
      }

      const double rangeRms = std::sqrt(dot3(f, f) / 3.0);
      if (!(rangeRms <= config.maxRangeRmsKm)) continue;
      const double horizSq = p[0] * p[0] + p[1] * p[1];
      if (!(std::sqrt(horizSq) <= config.maxHorizRangeKm)) continue;
      // Exact WGS84 ellipsoid altitude (km) using receiver geodetic origin (F51 / Astra #36).
      const std::array<double, 3> origin = config.hasReceiverOrigin
        ? config.receiverOriginLatLonAltM
        : std::array<double, 3>{0.0, 0.0, config.receiverAltitudeKm * 1e3};
      const double wgs84AltKm = enuKmToWgs84AltKm(origin, p);
      if (!(wgs84AltKm >= config.minAltKm && wgs84AltKm <= config.maxAltKm)) continue;

      // Velocity linear least-squares: H_vel * v = rangeRateKmS, where H_vel == J at solved p.
      std::array<std::array<double, 3>, 3> HtH{};
      std::array<double, 3> Htb{0.0, 0.0, 0.0};
      for (int i = 0; i < 3; ++i) {
        const double rr = obs[i]->rangeRateKmS;
        for (int r = 0; r < 3; ++r) {
          Htb[r] += J[i][r] * rr;
          for (int c = 0; c < 3; ++c) HtH[r][c] += J[i][r] * J[i][c];
        }
      }
      for (int r = 0; r < 3; ++r) HtH[r][r] += 1e-6;
      std::array<double, 3> vel{};
      if (!solve3x3(HtH, Htb, vel)) continue;
      const double speed = norm3(vel);
      if (!(speed <= config.maxSpeedKmS)) continue;

      double velResSq = 0.0;
      for (int i = 0; i < 3; ++i) {
        const double predRr = dot3(J[i], vel);
        const double err = predRr - obs[i]->rangeRateKmS;
        velResSq += err * err;
      }
      const double velRms = std::sqrt(velResSq / 3.0);
      if (!(velRms <= config.maxVelRmsKmS)) continue;

      // Compute 3D position and velocity covariance from unregularized (J^T J)^-1
      // scaled by measured/nominal range & range-rate variance (rank-deficient triples rejected).
      std::array<std::array<double, 3>, 3> covH{};
      for (int i = 0; i < 3; ++i) {
        for (int r = 0; r < 3; ++r)
          for (int c = 0; c < 3; ++c) covH[r][c] += J[i][r] * J[i][c];
      }
      // Invert unregularized J^T J so rank-deficient geometries are rejected instead of
      // receiving artificially shrunk Tikhonov-biased gate covariances (F53).
      std::array<std::array<double, 3>, 3> hInv{};
      bool invOk = true;
      for (int col = 0; col < 3; ++col) {
        std::array<double, 3> e{0.0, 0.0, 0.0};
        e[col] = 1.0;
        std::array<double, 3> invCol{};
        if (!solve3x3(covH, e, invCol)) {
          invOk = false;
          break;
        }
        for (int r = 0; r < 3; ++r) hInv[r][col] = invCol[r];
      }
      if (!invOk || !(hInv[0][0] > 0.0) || !(hInv[1][1] > 0.0) || !(hInv[2][2] > 0.0)) continue;

      const double sigmaR = std::max(config.nominalRangeSigmaKm, rangeRms);
      const double sigmaV = std::max(config.nominalRangeRateSigmaKmS, velRms);
      const double varR = sigmaR * sigmaR;
      const double varV = sigmaV * sigmaV;
      std::array<std::array<double, 3>, 3> posCov{}, velCov{};
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
          const double sym = 0.5 * (hInv[r][c] + hInv[c][r]);
          posCov[r][c] = varR * sym;
          velCov[r][c] = varV * sym;
        }
      }

      const double score =
        (rangeRms / std::max(1e-6, config.maxRangeRmsKm)) *
        (rangeRms / std::max(1e-6, config.maxRangeRmsKm)) +
        (velRms / std::max(1e-6, config.maxVelRmsKmS)) *
        (velRms / std::max(1e-6, config.maxVelRmsKmS));
      // Deduplicate numerically identical seeds from the SAME triple at 1 m (1e-3 km) while
      // preserving close physical mirror roots (e.g. +/-20 m, 40 m apart, Astra R4-M4).
      bool dupSameTriple = false;
      for (auto it = out.rbegin(); it != out.rend() && it->tripleId == tripleId; ++it) {
        if (dist3(p, it->pos) <= 1e-3 && dist3(vel, it->vel) <= 1e-3) {
          if (score < it->score) {
            *it = Candidate3D{p, vel, posCov, velCov, rangeRms, velRms, score, {&o0, &o1, &o2}, 3u, tripleId};
          }
          dupSameTriple = true;
          break;
        }
      }
      if (!dupSameTriple) {
        out.push_back(Candidate3D{p, vel, posCov, velCov, rangeRms, velRms, score, {&o0, &o1, &o2}, 3u, tripleId});
      }
    }
  }

  struct TwoTowerSample
  {
    double timeSec = 0.0;
    std::array<double, 3> tx0{0.0, 0.0, 0.0};
    double ex0 = 0.0;
    double rr0 = 0.0;
    std::array<double, 3> tx1{0.0, 0.0, 0.0};
    double ex1 = 0.0;
    double rr1 = 0.0;
    bool hasBearing = false;
    double bearingTimeSec = 0.0;
    std::array<double, 3> rxB{0.0, 0.0, 0.0};
    double bearingRad = 0.0;
    double bearingSigmaRad = 0.05;
    std::string bearingAcqKey;
  };

  struct TwoTowerPairTrack
  {
    int site0 = -1;
    std::string id0;
    int site1 = -1;
    std::string id1;
    std::vector<TwoTowerSample> samples;
    std::vector<std::string> seenBearingAcqKeys;
    std::vector<std::string> ownedBearingAcqKeys;
    std::string lastBearingTrackId;
    uint32_t pairCoasted = 0;   // missed 2-tower observation CPIs
    uint32_t solveCoasted = 0;  // consecutive CPIs since last successful state update (H3)
    uint32_t unproductiveCpis = 0;
    uint64_t lastSeq = 0;
    bool hasTrack = false;
    Track3D track{};
    bool hasAltTrack = false;
    Track3D altTrack{};
  };

  static double wrapAngleRad(double a) noexcept
  {
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    constexpr double kTwoPi = 2.0 * kPi;
    double r = std::fmod(a + kPi, kTwoPi);
    if (r < 0.0) r += kTwoPi;
    return r - kPi;
  }

  static bool solve6x6(std::array<std::array<double, 6>, 6> A,
                       std::array<double, 6> b,
                       std::array<double, 6>& xOut) noexcept
  {
    for (int col = 0; col < 6; ++col) {
      int piv = col;
      double best = std::abs(A[col][col]);
      for (int r = col + 1; r < 6; ++r) {
        if (std::abs(A[r][col]) > best) {
          best = std::abs(A[r][col]);
          piv = r;
        }
      }
      if (!(best > 1e-14) || !std::isfinite(best)) return false;
      if (piv != col) {
        std::swap(A[col], A[piv]);
        std::swap(b[col], b[piv]);
      }
      const double diag = A[col][col];
      for (int r = col + 1; r < 6; ++r) {
        const double f = A[r][col] / diag;
        b[r] -= f * b[col];
        for (int c = col; c < 6; ++c) A[r][c] -= f * A[col][c];
      }
    }
    for (int r = 5; r >= 0; --r) {
      double sum = b[r];
      for (int c = r + 1; c < 6; ++c) sum -= A[r][c] * xOut[c];
      xOut[r] = sum / A[r][r];
      if (!std::isfinite(xOut[r])) return false;
    }
    return true;
  }

  static bool invert6x6(const std::array<std::array<double, 6>, 6>& A,
                        std::array<std::array<double, 6>, 6>& invOut) noexcept
  {
    for (int col = 0; col < 6; ++col) {
      std::array<double, 6> e{};
      e[col] = 1.0;
      std::array<double, 6> x{};
      if (!solve6x6(A, e, x)) return false;
      for (int r = 0; r < 6; ++r) invOut[r][col] = x[r];
    }
    for (int r = 0; r < 6; ++r) {
      for (int c = r; c < 6; ++c) {
        const double sym = 0.5 * (invOut[r][c] + invOut[c][r]);
        invOut[r][c] = sym;
        invOut[c][r] = sym;
      }
      if (!(invOut[r][r] > 0.0) || !std::isfinite(invOut[r][r])) return false;
    }
    return true;
  }

  // Exact closed-form ray-ellipsoid intersection (H4 / Subagent #4):
  // Finds ALL positive forward roots rho > 0.1 along horizontal ray p(rho) = (rxOff.x + rho*sin(phi), rxOff.y + rho*cos(phi), zKm)
  // such that ||p(rho)|| + ||p(rho) - tx|| - ||tx|| == targetExKm (handles offset receivers & near-tower convex rays!).
  static int solveRayOnEllipsoidAll(const std::array<double, 3>& rxOff,
                                    const std::array<double, 3>& tx,
                                    double phiRad, double zKm, double targetExKm,
                                    double maxHorizKm,
                                    std::array<double, 2>& rootsOut) noexcept
  {
    const double bl = norm3(tx);
    const double S = targetExKm + bl;
    if (!(S > bl + 1e-6) || !std::isfinite(S)) return 0;
    const double sPhi = std::sin(phiRad), cPhi = std::cos(phiRad);
    const std::array<double, 3> r0{rxOff[0], rxOff[1], zKm};
    const std::array<double, 3> u{sPhi, cPhi, 0.0};
    // 2 * S * ||r0 + rho * u|| = (S^2 - ||tx||^2 + 2*(r0.tx)) + (2*(u.tx)) * rho = A + B * rho
    const double A = S * S - bl * bl + 2.0 * dot3(r0, tx);
    const double B = 2.0 * dot3(u, tx);
    const double fourS2 = 4.0 * S * S;
    const double r0Sq = dot3(r0, r0);
    const double r0DotU = dot3(r0, u);
    // Quadratic: (4 S^2 - B^2) rho^2 + (8 S^2 (r0.u) - 2 A B) rho + (4 S^2 ||r0||^2 - A^2) = 0
    const double qa = fourS2 - B * B;
    const double qb = 2.0 * (fourS2 * r0DotU - A * B);
    const double qc = fourS2 * r0Sq - A * A;
    double cand[2]{};
    int nCand = 0;
    if (std::abs(qa) > 1e-10) {
      const double disc = qb * qb - 4.0 * qa * qc;
      if (disc < -1e-6) return 0;
      const double sd = std::sqrt(std::max(0.0, disc));
      cand[nCand++] = (-qb - sd) / (2.0 * qa);
      if (sd > 1e-9) cand[nCand++] = (-qb + sd) / (2.0 * qa);
    } else if (std::abs(qb) > 1e-10) {
      cand[nCand++] = -qc / qb;
    }
    int nOut = 0;
    for (int i = 0; i < nCand; ++i) {
      const double rho = cand[i];
      if (!std::isfinite(rho) || !(rho > 1e-4)) continue;
      if (A + B * rho < -1e-4) continue;
      const std::array<double, 3> p{r0[0] + rho * sPhi, r0[1] + rho * cPhi, zKm};
      if (std::hypot(p[0], p[1]) > maxHorizKm * 1.15) continue;
      const double ex = norm3(p) + dist3(p, tx) - bl;
      if (std::abs(ex - targetExKm) > 1e-2) continue;
      if (nOut == 0 || std::abs(rho - rootsOut[0]) > 1e-3) {
        rootsOut[nOut++] = rho;
      }
    }
    if (nOut == 2 && rootsOut[0] > rootsOut[1]) std::swap(rootsOut[0], rootsOut[1]);
    return nOut;
  }

  // Exact constant-velocity state + 6x6 covariance coasting helper (H3 / Subagent #10)
  void coastTrack3D(Track3D& trk, double safeDt, uint64_t seqDelta) const noexcept
  {
    for (int i = 0; i < 3; ++i) trk.posEnuKm[i] += trk.velEnuKmS[i] * safeDt;
    const double ap = 0.5 * config.propagationAccelSigmaKmS2 * safeDt * safeDt;
    const double av = config.propagationAccelSigmaKmS2 * safeDt;
    const double qPv = 0.5 * config.propagationAccelSigmaKmS2 * config.propagationAccelSigmaKmS2 *
                       safeDt * safeDt * safeDt;
    if (trk.hasStateCov6) {
      std::array<std::array<double, 6>, 6> nextC{};
      // F = [[I, dt*I], [0, I]] => nextC = F * P * F^T + Q(dt)
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
          const double diag = (r == c) ? 1.0 : 0.0;
          const double p_rc = trk.stateCov6[r][c] +
            safeDt * (trk.stateCov6[r][c + 3] + trk.stateCov6[r + 3][c]) +
            (safeDt * safeDt) * trk.stateCov6[r + 3][c + 3] + diag * ap * ap;
          const double pv_rc = trk.stateCov6[r][c + 3] +
            safeDt * trk.stateCov6[r + 3][c + 3] + diag * qPv;
          const double vv_rc = trk.stateCov6[r + 3][c + 3] + diag * av * av;
          nextC[r][c] = p_rc;
          nextC[r][c + 3] = pv_rc;
          nextC[c + 3][r] = pv_rc;
          nextC[r + 3][c + 3] = vv_rc;
        }
      }
      trk.stateCov6 = nextC;
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
          trk.posCovKm2[r][c] = nextC[r][c];
          trk.velCovKm2S2[r][c] = nextC[r + 3][c + 3];
        }
      }
    } else {
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
          trk.posCovKm2[r][c] += (safeDt * safeDt) * trk.velCovKm2S2[r][c];
        }
        trk.posCovKm2[r][r] += ap * ap;
        trk.velCovKm2S2[r][r] += av * av;
      }
    }
    trk.coasted += uint32_t(std::min<uint64_t>(seqDelta, uint64_t(config.maxCoastCpis) + 1u));
    if (trk.coasted > config.maxCoastCpis) trk.confirmed = false;
  }

  // Single-CPI 2-tower + calibrated azimuth bearing localization (exact convex quadratic ray roots + lag inflation).
  bool solveSingleCpiTwoTowerBearing(const SiteTrackObs& o0, const SiteTrackObs& o1,
                                     const BearingObs& b,
                                     std::array<double, 3>& posOut) const
  {
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    const double thRad = b.bearingDegTrue * kPi / 180.0;
    const double baseSigDeg = std::hypot(
      std::max(config.bearingMinSigmaDeg, b.sigmaDeg),
      config.bearingSystematicBiasSigmaDeg);
    // Inflate single-CPI matching sigma for motion during bearing transport age (H1/Subagent #6)
    const double lagInflationDeg = config.bearingMaxRateDegS * std::max(0.0, b.ageSec);
    const double sigRad = std::hypot(baseSigDeg, lagInflationDeg) * kPi / 180.0;
    const double sTh = std::sin(thRad), cTh = std::cos(thRad);
    const double bl0 = norm3(o0.txEnuKm), bl1 = norm3(o1.txEnuKm);
    const double invSigR = 1.0 / std::max(1e-3, config.nominalRangeSigmaKm);
    const double invSigTh = 1.0 / std::max(1e-4, sigRad);
    const std::array<double, 3> origin = config.hasReceiverOrigin
      ? config.receiverOriginLatLonAltM
      : std::array<double, 3>{0.0, 0.0, config.receiverAltitudeKm * 1e3};

    auto evalRes = [&](const std::array<double, 3>& p,
                       std::array<double, 3>& f,
                       std::array<std::array<double, 3>, 3>& J) -> bool {
      const double rRx = norm3(p);
      const std::array<double, 3> d0{p[0] - o0.txEnuKm[0], p[1] - o0.txEnuKm[1], p[2] - o0.txEnuKm[2]};
      const std::array<double, 3> d1{p[0] - o1.txEnuKm[0], p[1] - o1.txEnuKm[1], p[2] - o1.txEnuKm[2]};
      const double r0 = norm3(d0), r1 = norm3(d1);
      const double rxE = p[0] - b.rxEnuKm[0], rxN = p[1] - b.rxEnuKm[1];
      const double rho2 = rxE * rxE + rxN * rxN;
      if (!(rRx > 1e-3) || !(r0 > 1e-3) || !(r1 > 1e-3) || !(rho2 > 0.04)) return false;
      f[0] = (rRx + r0 - bl0 - o0.excessKm) * invSigR;
      f[1] = (rRx + r1 - bl1 - o1.excessKm) * invSigR;
      f[2] = wrapAngleRad(std::atan2(rxE, rxN) - thRad) * invSigTh;
      for (int c = 0; c < 3; ++c) {
        J[0][c] = (p[c] / rRx + d0[c] / r0) * invSigR;
        J[1][c] = (p[c] / rRx + d1[c] / r1) * invSigR;
      }
      J[2][0] = (rxN / rho2) * invSigTh;
      J[2][1] = (-rxE / rho2) * invSigTh;
      J[2][2] = 0.0;
      return true;
    };

    struct BearingRoot { std::array<double, 3> p; double cost; double zBias; };
    std::vector<BearingRoot> roots;
    const double rxAltKm = origin[2] * 1e-3;
    auto ellipsoidZBounds = [&](const std::array<double, 3>& tx, double exKm) {
      const double bl = norm3(tx);
      const double S = exKm + bl;
      const double rad2 = std::max(0.0, S * S - tx[0] * tx[0] - tx[1] * tx[1]);
      const double halfSpan = 0.5 * std::sqrt(rad2);
      return std::pair<double, double>{0.5 * tx[2] - halfSpan, 0.5 * tx[2] + halfSpan};
    };
    const auto zb0 = ellipsoidZBounds(o0.txEnuKm, o0.excessKm);
    const auto zb1 = ellipsoidZBounds(o1.txEnuKm, o1.excessKm);
    const double zLo = std::max({config.minAltKm - rxAltKm, zb0.first, zb1.first});
    const double zHi = std::min({config.maxAltKm - rxAltKm, zb0.second, zb1.second});
    std::vector<double> zSeeds;
    for (const double zFixed : {1.0, 2.0, 6.0, 10.0}) {
      if (zFixed >= zLo + 0.01 && zFixed <= zHi - 0.01) zSeeds.push_back(zFixed);
    }
    if (zHi > zLo + 0.05) {
      for (const double frac : {0.25, 0.50, 0.75, 0.92}) {
        zSeeds.push_back(zLo + frac * (zHi - zLo));
      }
    }
    if (zSeeds.empty()) zSeeds.push_back(std::clamp(config.tmaAltPriorKm - rxAltKm, -1.0, 12.0));

    // Symmetric tower seeding: try ray intersection against BOTH o0 and o1 ellipsoids (H4)!
    for (int side = 0; side < 2; ++side) {
      const auto& txSeed = (side == 0) ? o0.txEnuKm : o1.txEnuKm;
      const double exSeed = (side == 0) ? o0.excessKm : o1.excessKm;
      for (const double zSeed : zSeeds) {
        std::array<double, 2> rhos{};
        const int nRhos = solveRayOnEllipsoidAll(
          b.rxEnuKm, txSeed, thRad, zSeed, exSeed, config.maxHorizRangeKm, rhos);
        for (int ri = 0; ri < nRhos; ++ri) {
        std::array<double, 3> p{b.rxEnuKm[0] + rhos[ri] * sTh, b.rxEnuKm[1] + rhos[ri] * cTh, zSeed};
        double lambda = 1e-2;
        std::array<double, 3> f{};
        std::array<std::array<double, 3>, 3> J{};
        if (!evalRes(p, f, J)) continue;
        double cost = 0.5 * dot3(f, f);
        for (int it = 0; it < 40; ++it) {
          if (cost < 1e-9) break;
          std::array<std::array<double, 3>, 3> H{};
          std::array<double, 3> g{0.0, 0.0, 0.0};
          for (int i = 0; i < 3; ++i) {
            for (int r = 0; r < 3; ++r) {
              g[r] -= J[i][r] * f[i];
              for (int c = 0; c < 3; ++c) H[r][c] += J[i][r] * J[i][c];
            }
          }
          for (int r = 0; r < 3; ++r) H[r][r] += lambda;
          std::array<double, 3> dp{};
          if (!solve3x3(H, g, dp)) { lambda = std::min(1e6, lambda * 10.0); continue; }
          const double sn = norm3(dp);
          if (sn > 20.0) { const double sc = 20.0 / sn; dp[0] *= sc; dp[1] *= sc; dp[2] *= sc; }
          std::array<double, 3> pNew{p[0] + dp[0], p[1] + dp[1], p[2] + dp[2]};
          std::array<double, 3> fNew{};
          std::array<std::array<double, 3>, 3> jNew{};
          if (evalRes(pNew, fNew, jNew)) {
            const double cNew = 0.5 * dot3(fNew, fNew);
            if (cNew < cost) {
              p = pNew; f = fNew; J = jNew; cost = cNew;
              lambda = std::max(1e-6, lambda * 0.3);
              if (sn < 1e-5 && cost < 1e-8) break;
              continue;
            }
          }
          lambda = std::min(1e6, lambda * 5.0);
        }
        const double fwd = (p[0] - b.rxEnuKm[0]) * sTh + (p[1] - b.rxEnuKm[1]) * cTh;
        if (!(fwd > 0.2)) continue;
        if (!(std::hypot(p[0], p[1]) <= config.maxHorizRangeKm)) continue;
        const double wgsAlt = enuKmToWgs84AltKm(origin, p);
        if (!(wgsAlt >= config.minAltKm && wgsAlt <= config.maxAltKm)) continue;
        const double err0 = std::abs(f[0]) * config.nominalRangeSigmaKm;
        const double err1 = std::abs(f[1]) * config.nominalRangeSigmaKm;
        const double rangeRms = std::sqrt(0.5 * (err0 * err0 + err1 * err1));
        if (!(rangeRms <= config.maxRangeRmsKm) || !(std::abs(f[2]) <= 3.0)) continue;
        const double zBias = std::abs(p[2] - config.tmaAltPriorKm);
        bool dup = false;
        for (auto& ex : roots) {
          if (std::hypot(p[0] - ex.p[0], p[1] - ex.p[1]) <= 2.5) {
            if (cost + 1e-4 < ex.cost || (std::abs(cost - ex.cost) <= 1e-4 && zBias < ex.zBias)) {
              ex = {p, cost, zBias};
            }
            dup = true;
            break;
          }
        }
        if (!dup) roots.push_back({p, cost, zBias});
        }
      }
    }
    if (roots.empty()) return false;
    std::sort(roots.begin(), roots.end(), [](const BearingRoot& a, const BearingRoot& b) {
      return a.cost < b.cost;
    });
    if (roots.size() > 1u &&
        !(roots[1].cost >= 10.0 * std::max(1e-3, roots[0].cost) && (roots[1].cost - roots[0].cost) >= 0.05)) {
      return false;
    }
    posOut = roots.front().p;
    return true;
  }

  // Exact 6-state batch LM WLS over a 2-tower sliding window (with optional calibrated bearings).
  // Fixes:
  // - M1: Exact Huber loss 2*|r| - 2 matches IRLS gradient g (monotone LM) + zero curvature on outliers in cov6.
  // - C1: Marginalizes persistent systematic KrakenSDR bearing bias sigma_bias^2 across N_b bearing rows
  //       (sigma_eff^2 = sigma_meas^2 + N_b * sigma_bias^2) so bearing info NEVER overwhelms RF or shrinks as 1/N!
  // - H5: Uniformly subsamples to <= 16 time-spanning points when fast CPIs accumulate > 16 samples.
  struct BatchFitResult
  {
    bool valid = false;
    std::array<double, 3> pos{0.0, 0.0, 0.0};
    std::array<double, 3> vel{0.0, 0.0, 0.0};
    std::array<std::array<double, 6>, 6> cov6{};
    double rangeRmsKm = 0.0;
    double velRmsKmS = 0.0;
    double rfChi2 = 0.0;
    double chi2 = 0.0;
    double objective = 0.0;
    int dof = 0;
  };

  BatchFitResult fitTwoTowerWindow6D(const std::vector<TwoTowerSample>& rawSamples,
                                     const std::array<double, 3>& pSeed,
                                     const std::array<double, 3>& vSeed,
                                     bool useBearings) const
  {
    BatchFitResult res;
    if (rawSamples.size() < 2u) return res;
    // Uniformly downsample to at most 16 time-spanning samples (preserves endpoints & full 4-6.5 s span at 50-250ms CPI!)
    // H8: Preserve bearing-carrying samples during 16-point subsampling so a bearing-confirmed
    // fit never drops its bearings and accidentally runs as RF-only under the looser bearing chi2 gate.
    std::vector<const TwoTowerSample*> samples;
    if (rawSamples.size() <= 16u) {
      samples.reserve(rawSamples.size());
      for (const auto& s : rawSamples) samples.push_back(&s);
    } else {
      std::vector<std::size_t> picked;
      picked.reserve(16u);
      const std::size_t nRaw = rawSamples.size();
      auto addIdx = [&](std::size_t idx) {
        if (picked.size() < 16u && std::find(picked.begin(), picked.end(), idx) == picked.end()) {
          picked.push_back(idx);
        }
      };
      // H8: Always retain the newest RF observations (so fit epoch tEnd never freezes behind incoming RF),
      // plus earliest sample for time baseline, while reserving up to 8 slots for evenly-spaced bearings.
      addIdx(nRaw - 1u);
      addIdx(0u);
      if (useBearings) {
        std::vector<std::size_t> bIdx;
        for (std::size_t i = 0; i < nRaw; ++i) {
          if (rawSamples[i].hasBearing) bIdx.push_back(i);
        }
        const std::size_t maxBearingSlots = std::min<std::size_t>(8u, bIdx.size());
        if (maxBearingSlots > 0u) {
          if (bIdx.size() <= maxBearingSlots) {
            for (std::size_t idx : bIdx) addIdx(idx);
          } else {
            for (std::size_t i = 0; i < maxBearingSlots; ++i) {
              addIdx(bIdx[(i * (bIdx.size() - 1u)) / (maxBearingSlots - 1u)]);
            }
          }
        }
      }
      // Fill remaining slots with newest RF samples first, then uniform span samples.
      for (std::size_t k = 1u; k < nRaw && picked.size() < 12u; ++k) {
        addIdx(nRaw - 1u - k);
      }
      for (std::size_t i = 0; i < 16u && picked.size() < 16u; ++i) {
        addIdx((i * (nRaw - 1u)) / 15u);
      }
      std::sort(picked.begin(), picked.end());
      samples.reserve(picked.size());
      for (std::size_t idx : picked) samples.push_back(&rawSamples[idx]);
    }

    int totalBearingRows = 0;
    if (useBearings) {
      for (const TwoTowerSample* smp : samples) if (smp->hasBearing) ++totalBearingRows;
      if (totalBearingRows < int(config.confirmationCpis)) return res;
    }
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    const double sysBiasRad = config.bearingSystematicBiasSigmaDeg * kPi / 180.0;
    const double sysBiasVarScaled = double(std::max(1, totalBearingRows)) * sysBiasRad * sysBiasRad;

    const double tEnd = samples.back()->timeSec;
    const double invSigR = 1.0 / std::max(1e-3, config.nominalRangeSigmaKm);
    const double invSigRr = 1.0 / std::max(1e-5, config.nominalRangeRateSigmaKmS);
    const double invAltPrior = 1.0 / std::max(0.5, config.tmaAltPriorSigmaKm);
    const double invVzPrior = 1.0 / std::max(0.005, config.tmaVzPriorSigmaKmS);
    const std::array<double, 3> origin = config.hasReceiverOrigin
      ? config.receiverOriginLatLonAltM
      : std::array<double, 3>{0.0, 0.0, config.receiverAltitudeKm * 1e3};

    auto evalNormalEq = [&](const std::array<double, 6>& x,
                            std::array<std::array<double, 6>, 6>& H,
                            std::array<std::array<double, 6>, 6>& Hcov,
                            std::array<double, 6>& g,
                            double& totalCost,
                            double& rfChi2,
                            double& dataChi2,
                            double& sumRangeSq, int& nRange,
                            double& sumVelSq, int& nVel,
                            int& nBearing) -> bool {
      H = {}; Hcov = {}; g = {};
      totalCost = 0.0; rfChi2 = 0.0; dataChi2 = 0.0;
      sumRangeSq = 0.0; nRange = 0;
      sumVelSq = 0.0; nVel = 0;
      nBearing = 0;
      const std::array<double, 3> p0{x[0], x[1], x[2]};
      const std::array<double, 3> v0{x[3], x[4], x[5]};

      auto accumQuadraticRow = [&](const std::array<double, 6>& row, double residual, bool isRfData) {
        const double r2 = residual * residual;
        totalCost += 0.5 * r2;
        if (isRfData) { rfChi2 += r2; dataChi2 += r2; }
        for (int r = 0; r < 6; ++r) {
          g[r] -= row[r] * residual;
          for (int c = r; c < 6; ++c) {
            const double val = row[r] * row[c];
            H[r][c] += val;
            Hcov[r][c] += val;
          }
        }
      };

      for (const TwoTowerSample* smpPtr : samples) {
        const auto& smp = *smpPtr;
        const double dt = smp.timeSec - tEnd;
        const std::array<double, 3> pk{p0[0] + v0[0] * dt, p0[1] + v0[1] * dt, p0[2] + v0[2] * dt};
        const double rRx = norm3(pk);
        if (!(rRx > 1e-3)) return false;
        const std::array<double, 3> uRx{pk[0] / rRx, pk[1] / rRx, pk[2] / rRx};
        const double vDotRx = dot3(uRx, v0);

        const std::array<double, 3>* txs[2] = {&smp.tx0, &smp.tx1};
        const double exs[2] = {smp.ex0, smp.ex1};
        const double rrs[2] = {smp.rr0, smp.rr1};
        for (int si = 0; si < 2; ++si) {
          const auto& tx = *txs[si];
          const std::array<double, 3> dTx{pk[0] - tx[0], pk[1] - tx[1], pk[2] - tx[2]};
          const double rTx = norm3(dTx);
          if (!(rTx > 1e-3)) return false;
          const double bl = norm3(tx);
          const std::array<double, 3> uTx{dTx[0] / rTx, dTx[1] / rTx, dTx[2] / rTx};
          const std::array<double, 3> grad{uRx[0] + uTx[0], uRx[1] + uTx[1], uRx[2] + uTx[2]};
          const double predEx = rRx + rTx - bl;
          const double drKm = predEx - exs[si];
          sumRangeSq += drKm * drKm; ++nRange;
          accumQuadraticRow({grad[0] * invSigR, grad[1] * invSigR, grad[2] * invSigR,
                             dt * grad[0] * invSigR, dt * grad[1] * invSigR, dt * grad[2] * invSigR},
                            drKm * invSigR, true);

          const double predRr = dot3(grad, v0);
          const double dvKmS = predRr - rrs[si];
          sumVelSq += dvKmS * dvKmS; ++nVel;
          const double vDotTx = dot3(uTx, v0);
          std::array<double, 3> drrDp{};
          for (int k = 0; k < 3; ++k) {
            drrDp[k] = (v0[k] - vDotRx * uRx[k]) / rRx + (v0[k] - vDotTx * uTx[k]) / rTx;
          }
          accumQuadraticRow({drrDp[0] * invSigRr, drrDp[1] * invSigRr, drrDp[2] * invSigRr,
                             (grad[0] + dt * drrDp[0]) * invSigRr,
                             (grad[1] + dt * drrDp[1]) * invSigRr,
                             (grad[2] + dt * drrDp[2]) * invSigRr},
                            dvKmS * invSigRr, true);
        }

        if (useBearings && smp.hasBearing) {
          const double dtB = smp.bearingTimeSec - tEnd;
          const std::array<double, 3> pB{p0[0] + v0[0] * dtB, p0[1] + v0[1] * dtB, p0[2] + v0[2] * dtB};
          const double rxE = pB[0] - smp.rxB[0];
          const double rxN = pB[1] - smp.rxB[1];
          const double rho2 = rxE * rxE + rxN * rxN;
          if (!(rho2 > 0.04)) return false;
          // Correlated systematic bias variance marginalization: effVar = sigma_meas^2 + N_b * sigma_bias^2
          const double effSigB = std::sqrt(smp.bearingSigmaRad * smp.bearingSigmaRad + sysBiasVarScaled);
          const double invSigB = 1.0 / std::max(1e-4, effSigB);
          const double angErr = wrapAngleRad(std::atan2(rxE, rxN) - smp.bearingRad);
          const double rNorm = angErr * invSigB;
          const double absR = std::abs(rNorm);
          // Exact Huber objective (delta = 2.0): 0.5*r^2 inside |r|<=2, delta*(|r|-0.5*delta) outside!
          constexpr double kDelta = 2.0;
          const bool isOutlier = absR > kDelta;
          const double huberLoss = isOutlier ? (kDelta * (absR - 0.5 * kDelta)) : (0.5 * rNorm * rNorm);
          const double irlsW = isOutlier ? (kDelta / absR) : 1.0;
          totalCost += huberLoss;
          dataChi2 += rNorm * rNorm; // honest raw chi2 for covariance inflation
          const double gE = (rxN / rho2) * invSigB;
          const double gN = (-rxE / rho2) * invSigB;
          const std::array<double, 6> row{gE, gN, 0.0, dtB * gE, dtB * gN, 0.0};
          for (int r = 0; r < 6; ++r) {
            g[r] -= irlsW * row[r] * rNorm;
            for (int c = r; c < 6; ++c) {
              H[r][c] += irlsW * row[r] * row[c];
              // Zero Fisher curvature contribution in cov6 for M-estimator outliers (psi'(r) = 0)!
              if (!isOutlier) Hcov[r][c] += row[r] * row[c];
            }
          }
          ++nBearing;
        }
      }

      // Weak physical priors to stabilize vertical nullspace on near-coplanar arrays (altitude & vz)
      accumQuadraticRow({0.0, 0.0, invAltPrior, 0.0, 0.0, 0.0}, (p0[2] - config.tmaAltPriorKm) * invAltPrior, false);
      accumQuadraticRow({0.0, 0.0, 0.0, 0.0, 0.0, invVzPrior}, v0[2] * invVzPrior, false);

      for (int r = 0; r < 6; ++r) {
        for (int c = 0; c < r; ++c) {
          H[r][c] = H[c][r];
          Hcov[r][c] = Hcov[c][r];
        }
      }
      return true;
    };

    std::array<double, 6> x{pSeed[0], pSeed[1], pSeed[2], vSeed[0], vSeed[1], vSeed[2]};
    std::array<std::array<double, 6>, 6> H{}, Hcov{};
    std::array<double, 6> g{};
    double cost = 0.0, rfChi2 = 0.0, dataChi2 = 0.0, sumRangeSq = 0.0, sumVelSq = 0.0;
    int nRange = 0, nVel = 0, nBearing = 0;
    if (!evalNormalEq(x, H, Hcov, g, cost, rfChi2, dataChi2, sumRangeSq, nRange, sumVelSq, nVel, nBearing))
      return res;

    double lambda = 1e-2;
    bool converged = false;
    for (int it = 0; it < 64; ++it) {
      std::array<std::array<double, 6>, 6> Hd = H;
      for (int r = 0; r < 6; ++r) Hd[r][r] += lambda * std::max(1.0, std::abs(H[r][r]));
      std::array<double, 6> dx{};
      if (!solve6x6(Hd, g, dx)) { lambda = std::min(1e6, lambda * 10.0); continue; }
      const double posStep = std::hypot(dx[0], std::hypot(dx[1], dx[2]));
      const double velStep = std::hypot(dx[3], std::hypot(dx[4], dx[5]));
      if (posStep < 1e-4 && velStep < 1e-5 && lambda <= 1.0) { converged = true; break; }
      double scale = 1.0;
      if (posStep > 15.0) scale = std::min(scale, 15.0 / posStep);
      if (velStep > 0.25) scale = std::min(scale, 0.25 / velStep);
      std::array<double, 6> xNew{};
      for (int i = 0; i < 6; ++i) xNew[i] = x[i] + scale * dx[i];
      std::array<std::array<double, 6>, 6> Hn{}, Hcovn{};
      std::array<double, 6> gn{};
      double cNew = 0.0, rfNew = 0.0, chiNew = 0.0, srNew = 0.0, svNew = 0.0;
      int nrNew = 0, nvNew = 0, nbNew = 0;
      if (evalNormalEq(xNew, Hn, Hcovn, gn, cNew, rfNew, chiNew, srNew, nrNew, svNew, nvNew, nbNew) && cNew < cost) {
        const double dc = cost - cNew;
        x = xNew; H = Hn; Hcov = Hcovn; g = gn; cost = cNew; rfChi2 = rfNew; dataChi2 = chiNew;
        sumRangeSq = srNew; nRange = nrNew; sumVelSq = svNew; nVel = nvNew; nBearing = nbNew;
        lambda = std::max(1e-7, lambda * 0.3);
        if (posStep * scale < 1e-4 && velStep * scale < 1e-5 && lambda <= 1.0) { converged = true; break; }
        if (dc < 1e-8 && posStep * scale < 1e-3 && lambda <= 1e-2) { converged = true; break; }
      } else {
        lambda = std::min(1e6, lambda * 5.0);
      }
    }
    if (!converged) return res;

    const std::array<double, 3> pFinal{x[0], x[1], x[2]};
    const std::array<double, 3> vFinal{x[3], x[4], x[5]};
    if (!(std::hypot(pFinal[0], pFinal[1]) <= config.maxHorizRangeKm)) return res;
    const double wgsAlt = enuKmToWgs84AltKm(origin, pFinal);
    if (!(wgsAlt >= config.minAltKm && wgsAlt <= config.maxAltKm)) return res;
    if (!(norm3(vFinal) <= config.maxSpeedKmS)) return res;
    if (nRange < 4 || nVel < 4) return res;
    const double rangeRms = std::sqrt(sumRangeSq / double(nRange));
    const double velRms = std::sqrt(sumVelSq / double(nVel));
    if (!(rangeRms <= config.maxRangeRmsKm) || !(velRms <= config.maxVelRmsKmS)) return res;

    // Verify forward-ray consistency at the historical bearing acquisition time (M3)
    if (useBearings && nBearing > 0) {
      for (auto rit = samples.rbegin(); rit != samples.rend(); ++rit) {
        if ((*rit)->hasBearing) {
          const double dtB = (*rit)->bearingTimeSec - tEnd;
          const std::array<double, 3> pB{pFinal[0] + vFinal[0] * dtB, pFinal[1] + vFinal[1] * dtB, pFinal[2] + vFinal[2] * dtB};
          const double fwd = (pB[0] - (*rit)->rxB[0]) * std::sin((*rit)->bearingRad) +
                             (pB[1] - (*rit)->rxB[1]) * std::cos((*rit)->bearingRad);
          if (!(fwd > 0.2)) return res;
          break;
        }
      }
    }

    std::array<std::array<double, 6>, 6> cov6{};
    if (!invert6x6(Hcov, cov6)) return res;
    const int nMeas = nRange + nVel + nBearing;
    const int dof = std::max(1, nMeas - 6);
    const double reducedChi2 = dataChi2 / double(dof);
    const double covScale = std::max(1.0, std::min(25.0, reducedChi2));
    if (covScale > 1.0) {
      for (int r = 0; r < 6; ++r)
        for (int c = 0; c < 6; ++c) cov6[r][c] *= covScale;
    }

    res.valid = true;
    res.pos = pFinal;
    res.vel = vFinal;
    res.cov6 = cov6;
    res.rangeRmsKm = rangeRms;
    res.velRmsKmS = velRms;
    res.rfChi2 = rfChi2;
    res.chi2 = dataChi2;
    res.objective = cost;
    res.dof = dof;
    return res;
  }

  static std::array<double, 3> initialVelocity2Tower(const std::array<double, 3>& p,
                                                     const std::array<double, 3>& tx0, double rr0,
                                                     const std::array<double, 3>& tx1, double rr1) noexcept
  {
    const double rRx = norm3(p);
    const std::array<double, 3> d0{p[0] - tx0[0], p[1] - tx0[1], p[2] - tx0[2]};
    const std::array<double, 3> d1{p[0] - tx1[0], p[1] - tx1[1], p[2] - tx1[2]};
    const double r0 = norm3(d0), r1 = norm3(d1);
    if (!(rRx > 1e-3) || !(r0 > 1e-3) || !(r1 > 1e-3)) return {0.0, 0.0, 0.0};
    const std::array<double, 3> g0{p[0] / rRx + d0[0] / r0, p[1] / rRx + d0[1] / r0, p[2] / rRx + d0[2] / r0};
    const std::array<double, 3> g1{p[0] / rRx + d1[0] / r1, p[1] / rRx + d1[1] / r1, p[2] / rRx + d1[2] / r1};
    const double a = g0[0] * g0[0] + g1[0] * g1[0] + 1e-2;
    const double b = g0[0] * g0[1] + g1[0] * g1[1];
    const double d = g0[1] * g0[1] + g1[1] * g1[1] + 1e-2;
    const double rE = g0[0] * rr0 + g1[0] * rr1;
    const double rN = g0[1] * rr0 + g1[1] * rr1;
    const double det = a * d - b * b;
    if (!(std::abs(det) > 1e-12)) return {0.0, 0.0, 0.0};
    return {(d * rE - b * rN) / det, (-b * rE + a * rN) / det, 0.0};
  }

  void ageAndPrunePairTracks(uint64_t seqDelta, double safeDt = 0.0)
  {
    pairTracks_.erase(std::remove_if(pairTracks_.begin(), pairTracks_.end(), [&](TwoTowerPairTrack& pt) {
      pt.pairCoasted += uint32_t(std::min<uint64_t>(seqDelta, uint64_t(config.maxCoastCpis) + 1u));
      pt.solveCoasted += uint32_t(std::min<uint64_t>(seqDelta, uint64_t(config.maxCoastCpis) + 1u));
      if (pt.hasTrack) coastTrack3D(pt.track, safeDt, seqDelta);
      if (pt.hasAltTrack) coastTrack3D(pt.altTrack, safeDt, seqDelta);
      return pt.pairCoasted > config.maxCoastCpis;
    }), pairTracks_.end());
  }

  // Multi-altitude dense 1D intersection-arc seeding (C3 + H4 + H5):
  // Sweeps 48 azimuths across z in {2, 6, 11} km using exact closed-form near+far ray roots,
  // catching sign changes AND near-tangency local minima so no basin is missed!
  std::vector<std::array<double, 3>> findTwoTowerArcSeeds(
    const SiteTrackObs& o0, const SiteTrackObs& o1,
    const TwoTowerPairTrack& pt, double safeDt) const
  {
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    constexpr int kAzSteps = 48;
    const double bl1 = norm3(o1.txEnuKm);
    const std::array<double, 3> zeroRx{0.0, 0.0, 0.0};
    std::vector<std::array<double, 3>> arcSeeds;
    auto pushSeed = [&](const std::array<double, 3>& ps) {
      for (const auto& ex : arcSeeds) if (dist3(ps, ex) <= 2.0) return;
      arcSeeds.push_back(ps);
    };
    if (pt.hasTrack && pt.track.confirmed) {
      pushSeed({pt.track.posEnuKm[0] + pt.track.velEnuKmS[0] * safeDt,
                pt.track.posEnuKm[1] + pt.track.velEnuKmS[1] * safeDt,
                pt.track.posEnuKm[2] + pt.track.velEnuKmS[2] * safeDt});
    }
    if (pt.hasAltTrack && pt.altTrack.confirmed) {
      pushSeed({pt.altTrack.posEnuKm[0] + pt.altTrack.velEnuKmS[0] * safeDt,
                pt.altTrack.posEnuKm[1] + pt.altTrack.velEnuKmS[1] * safeDt,
                pt.altTrack.posEnuKm[2] + pt.altTrack.velEnuKmS[2] * safeDt});
    }

    // Parameterize constant-z slices from the ellipse horizontal center (tx.x/2, tx.y/2):
    // strictly inside the convex ellipse for EVERY z < zTop, giving a smooth single-valued
    // closed curve with zero branch splits and zero missed high-altitude ellipsoid caps (C3/H5)!
    const double bl0 = norm3(o0.txEnuKm);
    const double S0 = o0.excessKm + bl0;
    const double S1 = o1.excessKm + bl1;
    // Exact tilted ellipsoid vertical bounds: z = 0.5 * (tx.z +/- sqrt(S^2 - tx.x^2 - tx.y^2))!
    const double hSpan0 = 0.5 * std::sqrt(std::max(0.0, S0 * S0 - o0.txEnuKm[0] * o0.txEnuKm[0] - o0.txEnuKm[1] * o0.txEnuKm[1]));
    const double hSpan1 = 0.5 * std::sqrt(std::max(0.0, S1 * S1 - o1.txEnuKm[0] * o1.txEnuKm[0] - o1.txEnuKm[1] * o1.txEnuKm[1]));
    const double zTop0 = 0.5 * o0.txEnuKm[2] + hSpan0;
    const double zBot0 = 0.5 * o0.txEnuKm[2] - hSpan0;
    const double zTop1 = 0.5 * o1.txEnuKm[2] + hSpan1;
    const double zBot1 = 0.5 * o1.txEnuKm[2] - hSpan1;
    const double rxAltKm = config.hasReceiverOrigin ? (config.receiverOriginLatLonAltM[2] * 1e-3) : config.receiverAltitudeKm;
    const double zFloor = std::max({config.minAltKm - rxAltKm, zBot0 + 0.01, zBot1 + 0.01});
    const double zCap = std::min({config.maxAltKm - rxAltKm, zTop0 - 0.01, zTop1 - 0.01});
    if (!(zCap > zFloor + 0.01)) return arcSeeds;
    const bool useSite0Base = (hSpan0 <= hSpan1);
    const SiteTrackObs& baseObs = useSite0Base ? o0 : o1;
    const SiteTrackObs& otherObs = useSite0Base ? o1 : o0;
    const double otherBl = norm3(otherObs.txEnuKm);
    const double baseBl = norm3(baseObs.txEnuKm);
    const double baseS = baseObs.excessKm + baseBl;
    const double baseC2 = 0.25 * dot3(baseObs.txEnuKm, baseObs.txEnuKm);
    const double baseA2 = 0.25 * baseS * baseS;
    const double baseB2 = std::max(1e-9, baseA2 - baseC2);
    const double baseUz = baseObs.txEnuKm[2] / std::max(1e-9, baseBl);
    (void)zeroRx;

    std::vector<double> zSlices;
    for (const double zFixed : {2.0, 6.0, 10.0, 13.0}) {
      if (zFixed > zFloor + 0.02 && zFixed < zCap - 0.02) zSlices.push_back(zFixed);
    }
    for (const double frac : {0.20, 0.50, 0.85, 0.96}) {
      const double zf = zFloor + frac * (zCap - zFloor);
      bool close = false;
      for (const double exZ : zSlices) if (std::abs(exZ - zf) < 0.75) { close = true; break; }
      if (!close) zSlices.push_back(zf);
    }
    if (zSlices.empty()) zSlices.push_back(0.5 * (zFloor + zCap));

    for (const double zNom : zSlices) {
      // H13: Exact altitude-dependent horizontal slice center of a tilted ellipsoid (strictly inside slice for all z in (zBot, zTop)).
      const double dzC = zNom - 0.5 * baseObs.txEnuKm[2];
      const double denom = std::max(1e-9, baseB2 + baseC2 * baseUz * baseUz);
      const double shift = (baseC2 * baseUz * dzC) / (denom * std::max(1e-9, baseBl));
      const std::array<double, 3> ellCenter{
        0.5 * baseObs.txEnuKm[0] + shift * baseObs.txEnuKm[0],
        0.5 * baseObs.txEnuKm[1] + shift * baseObs.txEnuKm[1],
        0.0};
      std::array<double, kAzSteps> phiArr{};
      std::array<double, kAzSteps> f2Arr{};
      std::array<std::array<double, 3>, kAzSteps> pArr{};
      std::array<bool, kAzSteps> okArr{};
      int validCnt = 0;
      for (int ai = 0; ai < kAzSteps; ++ai) {
        const double phi = (2.0 * kPi * double(ai)) / double(kAzSteps);
        phiArr[ai] = phi;
        std::array<double, 2> rhos{};
        const int nR = solveRayOnEllipsoidAll(ellCenter, baseObs.txEnuKm, phi, zNom, baseObs.excessKm, config.maxHorizRangeKm, rhos);
        if (nR > 0) {
          const double rho = rhos[nR - 1];
          const std::array<double, 3> p{ellCenter[0] + rho * std::sin(phi), ellCenter[1] + rho * std::cos(phi), zNom};
          pArr[ai] = p;
          f2Arr[ai] = norm3(p) + dist3(p, otherObs.txEnuKm) - otherBl - otherObs.excessKm;
          okArr[ai] = true;
          ++validCnt;
        }
      }
      if (validCnt == 0) continue;
      for (int ai = 0; ai < kAzSteps; ++ai) {
        const int aj = (ai + 1) % kAzSteps;
        const int ap = (ai + kAzSteps - 1) % kAzSteps;
        // (a) Sign-change bracket bisection
        if (okArr[ai] && okArr[aj] &&
            ((f2Arr[ai] <= 0.0 && f2Arr[aj] >= 0.0) || (f2Arr[ai] >= 0.0 && f2Arr[aj] <= 0.0))) {
          double lo = phiArr[ai], hi = (aj == 0) ? (2.0 * kPi) : phiArr[aj];
          double fLo = f2Arr[ai];
          for (int bi = 0; bi < 14; ++bi) {
            const double mid = 0.5 * (lo + hi);
            std::array<double, 2> rhos{};
            const int nR = solveRayOnEllipsoidAll(ellCenter, baseObs.txEnuKm, mid, zNom, baseObs.excessKm, config.maxHorizRangeKm, rhos);
            if (nR == 0) break;
            const double rho = rhos[nR - 1];
            const std::array<double, 3> pm{ellCenter[0] + rho * std::sin(mid), ellCenter[1] + rho * std::cos(mid), zNom};
            const double fm = norm3(pm) + dist3(pm, otherObs.txEnuKm) - otherBl - otherObs.excessKm;
            if ((fLo <= 0.0 && fm <= 0.0) || (fLo >= 0.0 && fm >= 0.0)) { lo = mid; fLo = fm; }
            else { hi = mid; }
          }
          const double phiStar = 0.5 * (lo + hi);
          std::array<double, 2> rhos{};
          const int nR = solveRayOnEllipsoidAll(ellCenter, baseObs.txEnuKm, phiStar, zNom, baseObs.excessKm, config.maxHorizRangeKm, rhos);
          if (nR > 0) {
            const double rho = rhos[nR - 1];
            pushSeed({ellCenter[0] + rho * std::sin(phiStar), ellCenter[1] + rho * std::cos(phiStar), zNom});
          }
        }
        // (b) Local extremum / tangency check (catches same-sign double roots inside one bracket, H5!)
        if (okArr[ai] && okArr[ap] && okArr[aj] &&
            std::abs(f2Arr[ai]) <= 1.5 &&
            std::abs(f2Arr[ai]) <= std::abs(f2Arr[ap]) &&
            std::abs(f2Arr[ai]) <= std::abs(f2Arr[aj])) {
          pushSeed(pArr[ai]);
        }
      }
    }
    return arcSeeds;
  }

  void updateTwoTowerCueTracks(
    uint64_t cpiSequence, uint64_t seqDelta, double safeDt,
    const std::map<int, std::vector<const SiteTrackObs*>>& bySite,
    const std::vector<BearingObs>& bearingObs)
  {
    constexpr double kPi = MultiChannelCoherentCombiner::kPi;
    auto obsCoveredByConfirmed3d = [&](const SiteTrackObs& o) -> bool {
      for (const auto& trk : tracks_) {
        if (!trk.confirmed) continue;
        const auto pred = projectState(trk.posEnuKm, trk.velEnuKmS, o.txEnuKm, 0.0);
        if (std::abs(pred.excessKm - o.excessKm) <= 0.5 &&
            std::abs(pred.rangeRateKmS - o.rangeRateKmS) <= 0.02) {
          return true;
        }
      }
      return false;
    };

    std::vector<int> siteIds;
    siteIds.reserve(bySite.size());
    for (const auto& kv : bySite) siteIds.push_back(kv.first);

    // Filter fresh calibrated bearings once & deduplicate identical acquisition keys
    std::vector<const BearingObs*> validBearings;
    if (config.enableTwoTowerBearingCue) {
      for (const auto& b : bearingObs) {
        if (!std::isfinite(b.bearingDegTrue) || !std::isfinite(b.sigmaDeg) ||
            !(b.sigmaDeg > 0.0) || b.sigmaDeg > config.bearingMaxSigmaDeg ||
            !std::isfinite(b.ageSec) || b.ageSec < -0.25 || b.ageSec > config.bearingMaxAgeSec)
          continue;
        bool dupAcq = false;
        if (!b.acquisitionKey.empty()) {
          for (const auto* ex : validBearings) {
            if (ex->acquisitionKey == b.acquisitionKey) { dupAcq = true; break; }
          }
        }
        if (!dupAcq) validBearings.push_back(&b);
      }
    }

    // H3: Sequence gap exceeding maxCoastCpis expires prior pair tracks BEFORE matching new obs!
    if (seqDelta > config.maxCoastCpis) {
      pairTracks_.clear();
      claimedBearingAcqKeys_.clear();
    }
    std::vector<bool> updated(pairTracks_.size(), false);

    for (std::size_t i0 = 0; i0 < siteIds.size(); ++i0) {
      const auto& v0 = bySite.at(siteIds[i0]);
      for (std::size_t i1 = i0 + 1; i1 < siteIds.size(); ++i1) {
        const auto& v1 = bySite.at(siteIds[i1]);
        for (const SiteTrackObs* o0 : v0) {
          if (o0->trackId.empty()) continue;
          // Skip if EITHER observation is already explained by a confirmed 3+-tower track (Subagent #9)
          if (obsCoveredByConfirmed3d(*o0)) continue;
          for (const SiteTrackObs* o1 : v1) {
            if (o1->trackId.empty()) continue;
            if (obsCoveredByConfirmed3d(*o1)) continue;
            const double txSep = dist3(o0->txEnuKm, o1->txEnuKm);
            if (txSep < config.minSiteBaselineSepKm) continue;
            // Triangle-inequality feasibility pre-filter: |ex0 - ex1| <= ||tx0 - tx1|| + |bl0 - bl1| + margin (Subagent #9)
            const double blDiff = std::abs(norm3(o0->txEnuKm) - norm3(o1->txEnuKm));
            if (std::abs(o0->excessKm - o1->excessKm) > txSep + blDiff + 2.0 * config.maxRangeRmsKm + 1.0) continue;

            std::size_t idx = pairTracks_.size();
            for (std::size_t k = 0; k < pairTracks_.size(); ++k) {
              if (pairTracks_[k].site0 == o0->siteIndex && pairTracks_[k].id0 == o0->trackId &&
                  pairTracks_[k].site1 == o1->siteIndex && pairTracks_[k].id1 == o1->trackId) {
                idx = k;
                break;
              }
            }
            if (idx == pairTracks_.size()) {
              auto siteUnconfLoad = [&](int s) -> std::size_t {
                std::size_t cnt = 0;
                for (const auto& q : pairTracks_) {
                  if (q.hasTrack && q.track.confirmed) continue;
                  if (q.site0 == s || q.site1 == s) ++cnt;
                }
                return cnt;
              };
              const std::size_t perSiteCap = std::max<std::size_t>(8u, config.tmaMaxPairTracks / 4u);
              const std::size_t newLoad = siteUnconfLoad(o0->siteIndex) + siteUnconfLoad(o1->siteIndex);
              if (pairTracks_.size() >= config.tmaMaxPairTracks / 2u &&
                  (siteUnconfLoad(o0->siteIndex) >= perSiteCap || siteUnconfLoad(o1->siteIndex) >= perSiteCap)) {
                continue;
              }
              if (pairTracks_.size() >= config.tmaMaxPairTracks) {
                // H7: Evict stale/unproductive or over-represented unconfirmed pair so site 0 cannot starve sites 1..N!
                std::size_t evictIdx = pairTracks_.size();
                int worstScore = -1;
                for (std::size_t k = 0; k < pairTracks_.size(); ++k) {
                  if (pairTracks_[k].hasTrack && pairTracks_[k].track.confirmed) continue;
                  const std::size_t curLoad = siteUnconfLoad(pairTracks_[k].site0) + siteUnconfLoad(pairTracks_[k].site1);
                  if (updated[k] && curLoad <= newLoad + 2u) continue;
                  const int score = int(pairTracks_[k].unproductiveCpis) * 8 +
                                    int(pairTracks_[k].pairCoasted) * 4 +
                                    int(curLoad) * 2 - int(pairTracks_[k].samples.size());
                  if (score > worstScore) { worstScore = score; evictIdx = k; }
                }
                if (evictIdx == pairTracks_.size()) continue;
                pairTracks_[evictIdx] = TwoTowerPairTrack{};
                pairTracks_[evictIdx].site0 = o0->siteIndex; pairTracks_[evictIdx].id0 = o0->trackId;
                pairTracks_[evictIdx].site1 = o1->siteIndex; pairTracks_[evictIdx].id1 = o1->trackId;
                idx = evictIdx;
              } else {
                TwoTowerPairTrack pt;
                pt.site0 = o0->siteIndex; pt.id0 = o0->trackId;
                pt.site1 = o1->siteIndex; pt.id1 = o1->trackId;
                pairTracks_.push_back(std::move(pt));
                updated.push_back(false);
              }
            }
            updated[idx] = true;
            auto& pt = pairTracks_[idx];
            pt.pairCoasted = 0;
            pt.lastSeq = cpiSequence;

            TwoTowerSample smp;
            smp.timeSec = clockSec_;
            smp.tx0 = o0->txEnuKm; smp.ex0 = o0->excessKm; smp.rr0 = o0->rangeRateKmS;
            smp.tx1 = o1->txEnuKm; smp.ex1 = o1->excessKm; smp.rr1 = o1->rangeRateKmS;

            // Mechanism 1: Match fresh, unseen calibrated bearings (respecting sourceSiteIndex/trackId when bound, H2 & C2)
            std::vector<const TwoTowerSample*> recentBearings;
            for (const auto& sItem : pt.samples) if (sItem.hasBearing) recentBearings.push_back(&sItem);
            std::array<double, 3> bearingSeedPos{};
            bool matchedUniqueBearing = false;
            bool ambiguousBearing = false;
            double bestBearingSigRad = 1e9;
            std::string matchedBearingTrackId;
            for (const BearingObs* bp : validBearings) {
              // H2: If bearing is bound to a specific local tower site, require it to match one of this pair's sites & trackId!
              if (bp->sourceSiteIndex >= 0) {
                const bool match0 = (bp->sourceSiteIndex == o0->siteIndex) &&
                  (bp->trackId.empty() || bp->trackId == o0->trackId);
                const bool match1 = (bp->sourceSiteIndex == o1->siteIndex) &&
                  (bp->trackId.empty() || bp->trackId == o1->trackId);
                if (!match0 && !match1) continue;
              }
              // C2 + H2: Never credit the same physical bearing acquisition twice OR across multiple disjoint RF pairs!
              if (!bp->acquisitionKey.empty() &&
                  (std::find(pt.seenBearingAcqKeys.begin(), pt.seenBearingAcqKeys.end(), bp->acquisitionKey) !=
                     pt.seenBearingAcqKeys.end() ||
                   std::find(claimedBearingAcqKeys_.begin(), claimedBearingAcqKeys_.end(), bp->acquisitionKey) !=
                     claimedBearingAcqKeys_.end())) {
                continue;
              }
              const double candRad = bp->bearingDegTrue * kPi / 180.0;
              const double candSigRad = std::max(config.bearingMinSigmaDeg, bp->sigmaDeg) * kPi / 180.0;
              const double candTimeSec = clockSec_ - std::max(0.0, bp->ageSec);
              // Engage jump gate only after >= 2 prior bearings from the same RX location agree (Subagent #12 / H2)
              if (recentBearings.size() >= 2u) {
                const auto* prevB = recentBearings.back();
                if (dist3(prevB->rxB, bp->rxEnuKm) <= 0.5) {
                  const double dtB = std::abs(candTimeSec - prevB->bearingTimeSec);
                  if (dtB <= 5.0) {
                    const double maxJumpRad = (config.bearingMaxRateDegS * kPi / 180.0) * dtB +
                      3.0 * std::hypot(prevB->bearingSigmaRad, candSigRad);
                    if (std::abs(wrapAngleRad(candRad - prevB->bearingRad)) > maxJumpRad) continue;
                  }
                }
              }
              std::array<double, 3> candPos{};
              if (solveSingleCpiTwoTowerBearing(*o0, *o1, *bp, candPos)) {
                if (!matchedUniqueBearing) {
                  bearingSeedPos = candPos;
                  bestBearingSigRad = candSigRad;
                  smp.hasBearing = true;
                  smp.bearingTimeSec = candTimeSec;
                  smp.rxB = bp->rxEnuKm;
                  smp.bearingRad = candRad;
                  smp.bearingSigmaRad = candSigRad;
                  smp.bearingAcqKey = bp->acquisitionKey;
                  matchedBearingTrackId = bp->trackId;
                  matchedUniqueBearing = true;
                } else if (dist3(candPos, bearingSeedPos) > 2.5) {
                  // Genuine spatial disagreement across bearings -> ambiguous!
                  ambiguousBearing = true;
                } else if (candSigRad < bestBearingSigRad) {
                  // Agreeing bearings -> retain tighter-sigma measurement (Subagent #5c)
                  bearingSeedPos = candPos;
                  bestBearingSigRad = candSigRad;
                  smp.bearingTimeSec = candTimeSec;
                  smp.rxB = bp->rxEnuKm;
                  smp.bearingRad = candRad;
                  smp.bearingSigmaRad = candSigRad;
                  smp.bearingAcqKey = bp->acquisitionKey;
                  matchedBearingTrackId = bp->trackId;
                }
              }
            }
            if (ambiguousBearing) {
              smp.hasBearing = false;
              smp.bearingAcqKey.clear();
              matchedUniqueBearing = false;
            } else if (smp.hasBearing) {
              // H2: Remote bearing track continuity — trackId change resets prior bearing credit so two
              // unrelated remote tracks cannot jointly confirm one RF pair!
              if (!matchedBearingTrackId.empty() && !pt.lastBearingTrackId.empty() &&
                  matchedBearingTrackId != pt.lastBearingTrackId) {
                for (auto& prevSmp : pt.samples) prevSmp.hasBearing = false;
              }
              if (!matchedBearingTrackId.empty()) pt.lastBearingTrackId = matchedBearingTrackId;
              if (!smp.bearingAcqKey.empty()) {
                pt.seenBearingAcqKeys.push_back(smp.bearingAcqKey);
                if (pt.seenBearingAcqKeys.size() > 64u) pt.seenBearingAcqKeys.erase(pt.seenBearingAcqKeys.begin());
              }
            }

            pt.samples.push_back(smp);
            // M3: Adapt window floor to actual CPI cadence so slow CPIs (e.g. 1.5s) can still reach tmaMinSamples.
            const double effMaxWindowSec = std::max(
              config.tmaMaxWindowSec, double(config.tmaMinSamples) * std::max(0.5, safeDt) + 0.5);
            while (pt.samples.size() > 256u ||
                   (pt.samples.size() > 1u && (clockSec_ - pt.samples.front().timeSec) > effMaxWindowSec)) {
              pt.samples.erase(pt.samples.begin());
            }

            auto buildTrack = [&](const BatchFitResult& bf, CueSource src, uint32_t hitsCnt, uint64_t reuseId) {
              Track3D trk;
              trk.id = (reuseId > 0) ? reuseId : ++nextTrackId_;
              trk.source = src;
              trk.posEnuKm = bf.pos;
              trk.velEnuKmS = bf.vel;
              trk.stateCov6 = bf.cov6;
              trk.hasStateCov6 = true;
              for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) {
                  trk.posCovKm2[r][c] = bf.cov6[r][c];
                  trk.velCovKm2S2[r][c] = bf.cov6[r + 3][c + 3];
                }
              }
              trk.rangeRmsKm = bf.rangeRmsKm;
              trk.velRmsKmS = bf.velRmsKmS;
              trk.hits = hitsCnt;
              trk.coasted = 0;
              trk.confirmed = true;
              trk.lastUpdateSeq = cpiSequence;
              return trk;
            };

            // Step 1: Evaluate RF-only 2-tower TMA whenever 4-6 s window is available (C1: NEVER let a biased
            // KrakenSDR bearing suppress an independently credible RF TMA solution!)
            const double spanSec = pt.samples.size() >= 2u
              ? (pt.samples.back().timeSec - pt.samples.front().timeSec) : 0.0;
            std::vector<BatchFitResult> tmaBranches;
            if (config.enableTwoTowerTmaCue &&
                pt.samples.size() >= config.tmaMinSamples && spanSec >= config.tmaMinSpanSec) {
              const auto arcSeeds = findTwoTowerArcSeeds(*o0, *o1, pt, safeDt);
              for (const auto& seedPos : arcSeeds) {
                const auto vInit = (pt.hasTrack && dist3(seedPos, pt.track.posEnuKm) <= 3.0)
                  ? pt.track.velEnuKmS
                  : initialVelocity2Tower(seedPos, o0->txEnuKm, o0->rangeRateKmS, o1->txEnuKm, o1->rangeRateKmS);
                const auto fit = fitTwoTowerWindow6D(pt.samples, seedPos, vInit, false);
                if (!fit.valid || norm3(fit.vel) < config.tmaMinSpeedKmS ||
                    (fit.chi2 / double(fit.dof)) > config.tmaMaxReducedChi2) continue;
                bool merged = false;
                auto sameMahalBasin = [](const BatchFitResult& a, const BatchFitResult& b) -> bool {
                  const double hDist = std::hypot(a.pos[0] - b.pos[0], a.pos[1] - b.pos[1]);
                  const double vDist = dist3(a.vel, b.vel);
                  if (dist3(a.pos, b.pos) <= 0.5 && vDist <= 0.01) return true;
                  if (hDist > 6.0 || vDist > 0.08) return false;
                  const std::array<double, 6> d{
                    a.pos[0] - b.pos[0], a.pos[1] - b.pos[1], a.pos[2] - b.pos[2],
                    a.vel[0] - b.vel[0], a.vel[1] - b.vel[1], a.vel[2] - b.vel[2]};
                  std::array<double, 6> wa{}, wb{};
                  if (!solve6x6(a.cov6, d, wa) || !solve6x6(b.cov6, d, wb)) return false;
                  double ma = 0.0, mb = 0.0;
                  for (int i = 0; i < 6; ++i) { ma += d[i] * wa[i]; mb += d[i] * wb[i]; }
                  return std::isfinite(ma) && std::isfinite(mb) && ma <= 9.0 && mb <= 9.0;
                };
                for (auto& existing : tmaBranches) {
                  // Exact symmetric 6D Mahalanobis basin merge (H6): never merges statistically distinct
                  // solutions, and retains the strictly lower RF-chi2 minimum within the same basin!
                  if (sameMahalBasin(existing, fit)) {
                    if (fit.chi2 < existing.chi2) existing = fit;
                    merged = true;
                    break;
                  }
                }
                if (!merged) tmaBranches.push_back(fit);
              }
              std::sort(tmaBranches.begin(), tmaBranches.end(),
                [](const BatchFitResult& a, const BatchFitResult& b) { return a.chi2 < b.chi2; });
            }

            // Step 2: Evaluate 2-tower + KrakenSDR bearing fit when >= confirmationCpis DISTINCT UNCLAIMED bearings exist
            // H11: Strip any historical bearing acquisition subsequently claimed by another confirmed pair.
            auto isClaimedByOther = [&](const std::string& acqKey) -> bool {
              if (acqKey.empty()) return false;
              const bool globalClaimed = std::find(claimedBearingAcqKeys_.begin(), claimedBearingAcqKeys_.end(), acqKey) !=
                claimedBearingAcqKeys_.end();
              if (!globalClaimed) return false;
              return std::find(pt.ownedBearingAcqKeys.begin(), pt.ownedBearingAcqKeys.end(), acqKey) ==
                pt.ownedBearingAcqKeys.end();
            };
            std::vector<TwoTowerSample> bearingSamples;
            uint32_t bearingHits = 0u;
            if (config.enableTwoTowerBearingCue) {
              bearingSamples.reserve(pt.samples.size());
              for (const auto& sItem : pt.samples) {
                TwoTowerSample copy = sItem;
                if (copy.hasBearing && isClaimedByOther(copy.bearingAcqKey)) {
                  copy.hasBearing = false;
                  copy.bearingAcqKey.clear();
                }
                if (copy.hasBearing) ++bearingHits;
                bearingSamples.push_back(std::move(copy));
              }
            }
            BatchFitResult bestBearingFit{};
            if (config.enableTwoTowerBearingCue && bearingHits >= config.confirmationCpis &&
                bearingSamples.size() >= config.confirmationCpis) {
              std::vector<std::array<double, 3>> bSeeds;
              if (matchedUniqueBearing && !isClaimedByOther(smp.bearingAcqKey)) bSeeds.push_back(bearingSeedPos);
              // C1: Always include existing TMA branch states among bearing-fit initializations!
              for (const auto& tb : tmaBranches) bSeeds.push_back(tb.pos);
              if (pt.hasTrack && pt.track.confirmed) {
                bSeeds.push_back({pt.track.posEnuKm[0] + pt.track.velEnuKmS[0] * safeDt,
                                  pt.track.posEnuKm[1] + pt.track.velEnuKmS[1] * safeDt,
                                  pt.track.posEnuKm[2] + pt.track.velEnuKmS[2] * safeDt});
              }
              for (const auto& bs : bSeeds) {
                const auto vInit = (pt.hasTrack && dist3(bs, pt.track.posEnuKm) <= 3.0)
                  ? pt.track.velEnuKmS
                  : initialVelocity2Tower(bs, o0->txEnuKm, o0->rangeRateKmS, o1->txEnuKm, o1->rangeRateKmS);
                const auto fit = fitTwoTowerWindow6D(bearingSamples, bs, vInit, true);
                if (!fit.valid || (fit.chi2 / double(fit.dof)) > 9.0) continue;
                if (!bestBearingFit.valid || fit.objective < bestBearingFit.objective) {
                  bestBearingFit = fit;
                }
              }
            }

            // Step 3: Governing Kraken safety rule (C1):
            // - Once RF-only TMA has a credible tight solution (chi2/dof <= 4.0), NEVER allow a potentially
            //   biased KrakenSDR bearing to pull the RF trajectory off course! Instead, RF TMA owns the
            //   state estimate, and a consistent bearing (within 3*sigma of one branch) may only help pick
            //   which mirror branch is primary (never discarding a credible TMA trajectory!).
            // - Before TMA has 4 s of span (or when TMA is disabled/unsolved), use the correlated-bias
            //   bearing-aided fit for fast early cueing!
            bool stateUpdated = false;
            const bool tmaBestTight = !tmaBranches.empty() &&
              (tmaBranches[0].chi2 / double(tmaBranches[0].dof)) <= 4.0;
            if (tmaBestTight) {
              const bool dominantSingle = (tmaBranches.size() == 1u) ||
                (tmaBranches[1].chi2 >= 2.2 * std::max(0.02, tmaBranches[0].chi2) &&
                 (tmaBranches[1].chi2 - tmaBranches[0].chi2) >= 1.0);
              const bool boundedMirrorPair = !dominantSingle && tmaBranches.size() >= 2u &&
                (tmaBranches[1].chi2 / double(tmaBranches[1].dof)) <= 4.0 &&
                (tmaBranches.size() == 2u ||
                 (tmaBranches[2].chi2 >= 2.2 * std::max(0.02, tmaBranches[0].chi2) &&
                  (tmaBranches[2].chi2 - tmaBranches[0].chi2) >= 1.0));
              if (dominantSingle) {
                // C1: Never let a biased KrakenSDR bearing bloat RF TMA covariance or suppress a usable RF cue!
                // Only adopt bestBearingFit if it agrees in position/RF chi2 AND strictly does not inflate
                // any state variance diagonal relative to pure RF TMA.
                bool covNoWorse = bestBearingFit.valid;
                if (covNoWorse) {
                  for (int di = 0; di < 6; ++di) {
                    if (bestBearingFit.cov6[di][di] > 1.005 * tmaBranches[0].cov6[di][di]) {
                      covNoWorse = false;
                      break;
                    }
                  }
                }
                const bool bearingAgreesWithTma = covNoWorse &&
                  dist3(bestBearingFit.pos, tmaBranches[0].pos) <= 1.5 &&
                  bestBearingFit.rfChi2 <= std::max(0.5, 1.5 * tmaBranches[0].rfChi2) &&
                  bestBearingFit.chi2 <= tmaBranches[0].chi2 + 0.5;
                const auto& chosen = bearingAgreesWithTma ? bestBearingFit : tmaBranches[0];
                const CueSource src = bearingAgreesWithTma ? CueSource::TwoTowerBearing : CueSource::TwoTowerTma;
                pt.track = buildTrack(chosen, src, uint32_t(pt.samples.size()), pt.hasTrack ? pt.track.id : 0u);
                pt.track.isMirrorAlt = false;
                pt.track.mirrorPrimaryId = 0u;
                pt.hasTrack = true;
                pt.hasAltTrack = false;
                stateUpdated = true;
              } else if (boundedMirrorPair) {
                pt.track = buildTrack(tmaBranches[0], CueSource::TwoTowerTma, uint32_t(pt.samples.size()), pt.hasTrack ? pt.track.id : 0u);
                pt.track.isMirrorAlt = false;
                pt.track.mirrorPrimaryId = 0u;
                pt.hasTrack = true;
                pt.altTrack = buildTrack(tmaBranches[1], CueSource::TwoTowerTma, uint32_t(pt.samples.size()), pt.hasAltTrack ? pt.altTrack.id : 0u);
                pt.altTrack.isMirrorAlt = true;
                pt.altTrack.mirrorPrimaryId = pt.track.id;
                pt.hasAltTrack = true;
                stateUpdated = true;
              }
            } else if (bestBearingFit.valid) {
              pt.track = buildTrack(bestBearingFit, CueSource::TwoTowerBearing, bearingHits, pt.hasTrack ? pt.track.id : 0u);
              pt.hasTrack = true;
              pt.hasAltTrack = false;
              stateUpdated = true;
              // H11: Commit bearing acquisition keys globally & to this pair ONLY after it confirms a TwoTowerBearing fit!
              for (const auto& sItem : bearingSamples) {
                if (sItem.hasBearing && !sItem.bearingAcqKey.empty()) {
                  if (std::find(pt.ownedBearingAcqKeys.begin(), pt.ownedBearingAcqKeys.end(), sItem.bearingAcqKey) ==
                        pt.ownedBearingAcqKeys.end()) {
                    pt.ownedBearingAcqKeys.push_back(sItem.bearingAcqKey);
                    if (pt.ownedBearingAcqKeys.size() > 64u) pt.ownedBearingAcqKeys.erase(pt.ownedBearingAcqKeys.begin());
                  }
                  if (std::find(claimedBearingAcqKeys_.begin(), claimedBearingAcqKeys_.end(), sItem.bearingAcqKey) ==
                        claimedBearingAcqKeys_.end()) {
                    claimedBearingAcqKeys_.push_back(sItem.bearingAcqKey);
                    if (claimedBearingAcqKeys_.size() > 512u) claimedBearingAcqKeys_.erase(claimedBearingAcqKeys_.begin());
                  }
                }
              }
            }

            if (stateUpdated) {
              pt.solveCoasted = 0;
              pt.unproductiveCpis = 0;
            } else {
              ++pt.unproductiveCpis;
              // H3: Failed fit MUST age, propagate state+cov, and expire old confirmed tracks after maxCoastCpis!
              pt.solveCoasted += uint32_t(std::min<uint64_t>(seqDelta, uint64_t(config.maxCoastCpis) + 1u));
              if (pt.hasTrack) {
                coastTrack3D(pt.track, safeDt, seqDelta);
                if (pt.solveCoasted > config.maxCoastCpis) pt.track.confirmed = false;
              }
              if (pt.hasAltTrack) {
                coastTrack3D(pt.altTrack, safeDt, seqDelta);
                if (pt.solveCoasted > config.maxCoastCpis) pt.altTrack.confirmed = false;
              }
            }
          }
        }
      }
    }

    // Coast / prune pair tracks whose 2-tower observations disappeared on this CPI
    std::vector<TwoTowerPairTrack> kept;
    kept.reserve(pairTracks_.size());
    for (std::size_t k = 0; k < pairTracks_.size(); ++k) {
      if (updated[k]) {
        kept.push_back(std::move(pairTracks_[k]));
      } else {
        auto& pt = pairTracks_[k];
        pt.pairCoasted += uint32_t(std::min<uint64_t>(seqDelta, uint64_t(config.maxCoastCpis) + 1u));
        pt.solveCoasted += uint32_t(std::min<uint64_t>(seqDelta, uint64_t(config.maxCoastCpis) + 1u));
        if (pt.pairCoasted <= config.maxCoastCpis) {
          if (pt.hasTrack) coastTrack3D(pt.track, safeDt, seqDelta);
          if (pt.hasAltTrack) coastTrack3D(pt.altTrack, safeDt, seqDelta);
          kept.push_back(std::move(pt));
        }
      }
    }
    pairTracks_ = std::move(kept);
  }

  std::vector<Track3D> tracks_;
  std::vector<TwoTowerPairTrack> pairTracks_;
  std::vector<std::string> claimedBearingAcqKeys_;
  uint64_t nextTrackId_ = 0;
  bool hasLastCpiSeq_ = false;
  uint64_t lastCpiSeq_ = 0;
  double clockSec_ = 0.0;
};

} // namespace blah2::integration

#endif
