#include "process/pipeline/CanonicalRadar.h"
#include "process/ambiguity/GpuResidentSharedSource.h"
#include "../../../core/SharedSourceTrace.private.h"
#include "data/meta/StreamProfile.h"
#include "process/pipeline/RadarPipeline.h"
#include "process/analysis/ExperimentalRouteAdmission.h"
#include "process/ambiguity/ResidentTemporalPublication.h"
#include "process/ambiguity/Acceleration.h"
#include "process/ambiguity/GpuResidentCoordinator.h"
#include "process/ambiguity/ReplayGpuQualification.h"
#include "process/ambiguity/GpuDeviceSelection.h"
#include "process/ambiguity/ResidentLaneBudget.h"
#include "process/ambiguity/GpuLaneLease.h"
#include "process/ambiguity/GpuWorkerLifetime.h"
#include "process/ambiguity/ManifoldEvidence.h"
#include "process/spectrum/SpectrumAnalyser.h"
#include "process/analysis/StartupIq.h"
#include "process/analysis/NativeProductIdentity.h"
#include "process/analysis/ReplayCoherentObserverViews.h"
#include "process/conditioning/AtscClutterReferenceGuard.h"
#include "process/conditioning/FmReferenceQualityFilter.h"
#include "process/conditioning/FmHdReferenceConditioner.h"
#include "process/conditioning/FrontendPlan.h"
#include "process/conditioning/OfdmReferenceConditioner.h"
#include "process/detection/DopplerRidgeAdmission.h"
#include "process/utility/ProcessingThreads.h"
#include "process/integration/CoherentReductionBackend.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <iomanip>
#include <locale>
#include <mutex>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <set>
#include <unordered_map>
#include <utility>
#include <filesystem>
#include <fstream>
#include <rapidjson/document.h>
#include <unistd.h>

namespace blah2::pipeline
{
namespace
{
constexpr double speedOfLight = 299792458.0;
using CostClock = std::chrono::steady_clock;
double elapsedMs(CostClock::time_point start) {
  return std::chrono::duration<double, std::milli>(CostClock::now() - start).count();
}

int64_t floorRatio(int64_t value, uint32_t numerator, uint32_t denominator)
{
  const int64_t product = value * int64_t(numerator);
  int64_t result = product / int64_t(denominator);
  if (product < 0 && product % int64_t(denominator)) --result;
  return result;
}

int64_t ceilRatio(int64_t value, uint32_t numerator, uint32_t denominator)
{
  const int64_t product = value * int64_t(numerator);
  int64_t result = product / int64_t(denominator);
  if (product > 0 && product % int64_t(denominator)) ++result;
  return result;
}

template<typename T> T checked(const int64_t value, const char* field)
{
  if (value < int64_t(std::numeric_limits<T>::min()) ||
      value > int64_t(std::numeric_limits<T>::max()))
    throw std::invalid_argument(std::string("Scaled multi-illuminator ") +
      field + " exceeds the processor limit");
  return T(value);
}
}

RadarConfig scaleRadarConfigForLane(RadarConfig config,
  const uint32_t laneSampleRateHz)
{
  if (!config.centroidDopplerRadius)
    config.centroidDopplerRadius = config.centroidRadius;
  if (!config.delayReferenceRateHz) return config;
  const uint32_t reference = *config.delayReferenceRateHz;
  if (!reference || !laneSampleRateHz)
    throw std::invalid_argument("Multi-illuminator delay reference rate is invalid");
  config.delayMin = checked<int32_t>(floorRatio(config.delayMin,
    laneSampleRateHz, reference), "minimum delay");
  config.delayMax = checked<int32_t>(ceilRatio(config.delayMax,
    laneSampleRateHz, reference), "maximum delay");
  if (config.clutterFollowsAmbiguity)
  {
    config.clutterDelayMin = config.delayMin;
    config.clutterDelayMax = checked<int32_t>(int64_t(config.delayMax) + 1,
      "clutter endpoint");
  }
  else
  {
    config.clutterDelayMin = checked<int32_t>(floorRatio(config.clutterDelayMin,
      laneSampleRateHz, reference), "minimum clutter delay");
    config.clutterDelayMax = checked<int32_t>(ceilRatio(config.clutterDelayMax,
      laneSampleRateHz, reference), "maximum clutter delay");
  }
  config.minimumDelay = checked<int32_t>(ceilRatio(config.minimumDelay,
    laneSampleRateHz, reference), "minimum detection delay");
  config.guardCells = checked<int8_t>(ceilRatio(config.guardCells,
    laneSampleRateHz, reference), "CFAR guard radius");
  config.trainingCells = checked<int8_t>(ceilRatio(config.trainingCells,
    laneSampleRateHz, reference), "CFAR training radius");
  config.centroidRadius = checked<uint16_t>(ceilRatio(config.centroidRadius,
    laneSampleRateHz, reference), "centroid radius");
  if (config.sparseEcaCd.enabled && config.sparseEcaCd.explicitLags.empty())
  {
    const int64_t scaledMin = std::clamp<int64_t>(
      floorRatio(config.sparseEcaCd.minLag, laneSampleRateHz, reference),
      -int64_t(clutter::SparseEcaCdConfig::kMaxAbsLag),
      int64_t(clutter::SparseEcaCdConfig::kMaxAbsLag));
    const int64_t scaledMax = std::clamp<int64_t>(
      ceilRatio(config.sparseEcaCd.maxLag, laneSampleRateHz, reference),
      scaledMin,
      int64_t(clutter::SparseEcaCdConfig::kMaxAbsLag));
    config.sparseEcaCd.minLag = int32_t(scaledMin);
    config.sparseEcaCd.maxLag = int32_t(scaledMax);
  }
  config.delayReferenceRateHz = laneSampleRateHz;
  return config;
}

RadarConfig applyLaneTopology(RadarConfig config,
  const iq::SignalDefinition& definition)
{
  const auto threshold = config.trackerMinimumSnrDbByIlluminator.find(definition.id);
  if (threshold != config.trackerMinimumSnrDbByIlluminator.end())
    config.trackerMinimumSnrDb = threshold->second;
  if (!definition.hasInputRoles) return config;
  config.arrayReference = false;
  config.referenceChannels.clear();
  config.referenceChannel = definition.referenceChannel;
  config.surveillanceChannels = definition.surveillanceChannels;
  return config;
}

resident::FusionConfig resolveResidentFusion(const CoherentBeamBank::Config& geometry,
  resident::FusionMode mode)
{
  const auto& positions = geometry.positionsM;
  if ((mode != resident::FusionMode::coherentRegularPolygon &&
       mode != resident::FusionMode::noiseWhitenedRegularPolygon) || positions.size() < 3 || positions.size() > 8)
    throw std::invalid_argument("Resident coherent fusion requires regular-polygon geometry");
  double centreX = 0, centreY = 0, centreZ = 0;
  for (const auto& position : positions) {
    if (!std::all_of(position.begin(), position.end(), [](double value) { return std::isfinite(value); }))
      throw std::invalid_argument("Resident coherent fusion position is nonfinite");
    centreX += position[0]; centreY += position[1]; centreZ += position[2];
  }
  centreX /= positions.size(); centreY /= positions.size(); centreZ /= positions.size();
  std::vector<double> angles, radii;
  double radius = 0;
  for (const auto& position : positions) {
    const double x = position[0] - centreX, y = position[1] - centreY;
    angles.push_back(std::atan2(y, x)); radii.push_back(std::hypot(x, y)); radius += radii.back();
  }
  radius /= radii.size();
  const double step = std::remainder(angles[1] - angles[0], 2 * std::acos(-1.0));
  // Preserve the established runtime representation tolerance. Never replace
  // a merely-near-regular configured array with an unrelated mean geometry.
  const double tolerance = std::max(1e-6, radius * 1e-5), angularTolerance = 1e-5;
  if (!(radius > 0) || !std::isfinite(radius) || std::abs(step) <= angularTolerance ||
      std::abs(std::remainder(positions.size() * step, 2 * std::acos(-1.0))) > angularTolerance)
    throw std::invalid_argument("Resident coherent fusion channel order does not form one complete regular-polygon cycle");
  for (size_t channel = 0; channel < radii.size(); ++channel)
    if (std::abs(radii[channel] - radius) > tolerance ||
        std::abs(positions[channel][2] - centreZ) > tolerance ||
        std::abs(std::remainder(angles[channel] - angles[0] - channel * step, 2 * std::acos(-1.0))) > angularTolerance ||
        std::any_of(angles.begin(), angles.begin() + channel, [&](double prior) {
          return std::abs(std::remainder(angles[channel] - prior, 2 * std::acos(-1.0))) <= angularTolerance;
        }))
      throw std::invalid_argument("Resident coherent fusion geometry/order is not a uniformly stepped regular polygon");
  resident::FusionConfig result{mode, geometry.beams, geometry.frequencyHz, radius, angles[0], step,
    geometry.directPathAzimuthRad, geometry.directPathNullDb, {}, {}};
  result.manifoldResponses.assign(geometry.measuredResponses.begin(), geometry.measuredResponses.end());
  result.directResponse.assign(geometry.measuredDirectResponse.begin(), geometry.measuredDirectResponse.end());
  return result;
}

void validateAdvancedFeatures(const AdvancedFeatureConfig& config)
{
  if (config.surveillanceFusionMode != "noncoherent" &&
      config.surveillanceFusionMode != "coherent_beam_bank" &&
      config.surveillanceFusionMode != "noise_whitened_beam_bank" &&
      config.surveillanceFusionMode != "lcmv_beam_bank")
    throw std::invalid_argument("Unknown surveillance fusion statistic");
  if (config.surveillanceFusionMode == "lcmv_beam_bank" &&
      (config.lcmv.trainingRadius <= config.lcmv.guardRadius ||
       !std::isfinite(config.lcmv.diagonalLoading) || config.lcmv.diagonalLoading <= 0.0))
    throw std::invalid_argument("LCMV beam bank requires trainingRadius > guardRadius and positive finite diagonalLoading");
  if (!config.trackBeforeDetect && ((config.detectorIntegrationCpis != 1 && config.detectorIntegrationCpis != 2) ||
      config.detectorIntegrationMotionBins > 1 ||
      (config.detectorIntegrationMotionBins && config.detectorIntegrationCpis != 2)))
    throw std::invalid_argument(
      "Multi-illuminator detector integration requires one or two CPIs and at most one motion bin with two CPIs");
  if (config.trackBeforeDetect) {
    if (!track_before_detect::validMaximum(config.detectorIntegrationCpis))
      throw std::invalid_argument("Power track-before-detect requires four or eight CPIs");
    (void)track_before_detect::decodeMotionBins(config.detectorIntegrationMotionBins);
  }
  // The initiation policy is shared; resident capacity is admitted separately.
  if (config.trackerAccelerationModel != "hypothesis_bank" &&
      config.trackerAccelerationModel != "adaptive_gate")
    throw std::invalid_argument(
      "Multi-illuminator tracker initiation mode is invalid");
  if (config.bearingManifoldRecorder && config.surveillanceFusionMode == "noncoherent")
    throw std::invalid_argument("Manifold evidence requires explicit coherent lane geometry");
}

RadarPlan resolveRadarPlan(const RadarConfig& config, const Ambiguity& shape,
  uint32_t sampleRateHz, uint64_t frequencyHz, uint32_t samples, bool spatialEvidence,
  uint32_t observationExecutorCapacity)
{
  validateAdvancedFeatures(config.advanced);
  detection::validateCoherentResearchAdmission(config.advanced.coherentIntegration,
    config.offlineReplay, canUseFullResidentCanonicalPipeline(config));
  if (config.stages.detection && config.advanced.detectorIntegrationCpis > 1)
    (void)detection::temporalIntegrationBudget(shape.get_n_doppler_bins(),
      shape.get_n_delay_bins(), config.advanced.detectorIntegrationCpis,
      config.advanced.detectorIntegrationMotionBins);
  ProductConfig p;
  p.stages = config.stages;
  p.pfa = config.pfa;
  p.guard = config.guardCells;
  p.train = config.trainingCells;
  p.minimumDelay = config.minimumDelay;
  p.minimumDoppler = config.minimumDopplerHz;
  p.cpiSeconds = shape.get_cpi();
  p.centroidDelay = config.centroidRadius;
  p.centroidDoppler = config.centroidDopplerRadius.value_or(config.centroidRadius);
  p.integrationCpis = config.advanced.detectorIntegrationCpis;
  p.integrationMotion = config.advanced.detectorIntegrationMotionBins;
  p.coherentIntegration = config.advanced.coherentIntegration;
  if (p.coherentIntegration.dyadicExpiryObservation)
    p.coherentIntegration.dyadicExecutorCapacity = observationExecutorCapacity;
  p.delayDriftPerHz = track_before_detect::delayDriftPerHz(samples, frequencyHz);
  p.heterodyneCenterHz = shape.get_doppler_middle();
  p.delaySampleRateHz = sampleRateHz;
  p.localDftPhaseOriginTwiceSamples = uint64_t(shape.get_n_doppler_bins() - 1) *
    shape.get_n_corr();
  p.trackerM = config.trackerM;
  p.trackerN = config.trackerN;
  p.trackerDelete = config.trackerDelete;
  p.maximumAcceleration = config.trackerMaximumAcceleration;
  p.rangeResolution = speedOfLight / sampleRateHz;
  p.wavelength = speedOfLight / frequencyHz;
  p.minimumSnr = config.trackerMinimumSnrDb;
  p.adaptiveGate = config.advanced.trackerAccelerationModel == "adaptive_gate";
  p.normalizedInnovation = config.trackerNormalizedInnovationGate;
  p.ridgeBirth = config.trackerDopplerRidge;
  p.recovery = config.trackerRecovery;
  if (config.trackerBeamTolerance != UINT32_MAX && (!spatialEvidence || !config.coherentFusion))
    throw std::invalid_argument("Configured beam association requires spatial evidence");
  if (spatialEvidence && config.coherentFusion) {
    p.beamCount = config.coherentFusion->beams;
    p.beamTolerance = config.trackerBeamTolerance;
    p.fineBeamFactor = config.bearingPublication.enabled ?
      config.bearingPublication.refinementFactor : 4u;
  }
  return RadarPlan(std::move(p));
}

struct RadarBank::CompletedProduct
{
  RadarFrame frame;
  pipeline::Position position;
  uint64_t evidenceEpoch = 0;
  uint64_t evidenceSequence = 0;
  std::optional<integration::MultiChannelCoherentCombiner::LaneFrame> multiChannelSnapshot;
  bool trackerDeferred = false;
};

struct RadarBank::Context
{
  iq::SignalDefinition definition;
  uint32_t captureRate = 0, samples = 0, decimation = 0;
  RadarConfig config;
  const bool compactHistoryEnabled = [this] {
    const char* setting = config.offlineReplay ? std::getenv("VW_OPT_HISTORY") : nullptr;
    return setting && setting[0] == '1' && setting[1] == '\0';
  }();
  bool compactHistoryReported = false;
  std::size_t pendingCount = 0;
  bool positioned = false;
  uint64_t pendingFirstInputSample = 0;
  IqData reference;
  IqData conditionedReference;
  IqData projectedReference;
  std::vector<std::complex<double>> projectedReferenceContiguous;
  std::vector<std::unique_ptr<IqData>> ownedChannels;
  std::vector<IqData*> channels;
  std::vector<IqData*> referenceChannels;
  std::unique_ptr<pipeline::RawIqStages> stages;
  std::vector<std::unique_ptr<Ambiguity>> ownedAmbiguity;
  std::vector<Ambiguity*> ambiguity;
  std::unique_ptr<Acceleration> acceleration;
  Acceleration::BackendFactory portableBackendFactory;
  std::shared_ptr<resident::LaneBudget> residentBudget;
  std::unique_ptr<resident::Coordinator> residentFrontend;
  AccelerationStatus residentStatus;
  std::vector<std::complex<double>> residentReferenceWeights;
  std::array<double, 8> residentWhiteningScales{1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
  bool residentWhiteningValid = false;
  std::shared_ptr<qualification_observer::Observer> qualificationObserver;
  std::vector<std::complex<double>> qualificationReference;
  std::optional<qualification_observer::Clutter> qualificationClutter;
  uint64_t qualificationSequence=0;
  uint64_t residentRequalifications = 0;
  std::optional<uint64_t> residentSourceOffset;
  std::optional<double> residentPilotGroupDelay;
  uint64_t residentLogical = 0, residentConsumed = 0, residentEvidenceConsumed = 0, residentAllocationLimit = 0;
  uint32_t qualificationLaneIndex = 0;
  bool residentExecuted = false;
  std::optional<integration::caf_ring_trial::imported::Capture> importedCaf;
  bool residentGpuCompleted = false;
  bool replayBirthReceipts = false;
  bool residentAttempted = false;
  bool residentProductRoute = false;
  bool residentRequired = false;
  bool residentFailClosed = false;
  bool residentCapacityIsolated = false;
  bool fullResidentCanonical = false;
  std::optional<resident::Coordinator::Publication> residentProducts;
  std::shared_ptr<const resident::Config> residentConfiguration;
  std::vector<uint32_t> physicalByResidentSlot;
  std::optional<RadarFrame::ResidentDiagnostics> residentDiagnostics;
  std::unique_ptr<SpectrumAnalyser> referenceSpectrumAnalyser;
  std::string referenceSpectrum;
  std::optional<std::complex<double>> directPathPilot;
  std::unique_ptr<Detection> residentDetections;
  std::shared_ptr<Map<std::complex<double>>> residentFused;
  bool residentFusedMetricsReady = false;
  bool borrowedStages = false;
  bool preferBorrowedStages = false;
  bool clutterGpuExecuted = false, clutterCpuExecuted = true;
  RadarFrame::ClutterCancellationMetrics clutterMetrics{};
  double lastPreClutterMeanPower = 0.0;
  PreCafExternalRfiMonitor preCafRfiMonitor;

  static RadarFrame::ClutterCancellationMetrics computeClutterMetricsFromMeans(
      double refMean, double preMean, double postMean,
      uint32_t channelCount, bool dedicatedReference) {
    RadarFrame::ClutterCancellationMetrics result{};
    if (!channelCount || !std::isfinite(preMean) || !std::isfinite(postMean) ||
        !(preMean > 1e-30)) return result;
    const double clampedPost = std::max(0.0, postMean);
    result.prePowerDb = 10.0 * std::log10(preMean);
    result.postPowerDb = 10.0 * std::log10(std::max(1e-30, clampedPost));
    result.ccrDb = std::min(120.0, 10.0 * std::log10(preMean / std::max(clampedPost, preMean * 1e-12)));
    if (dedicatedReference && std::isfinite(refMean) && refMean > 1e-30) {
      result.referencePowerDb = 10.0 * std::log10(refMean);
      result.directPathIsolationDb = 10.0 * std::log10(refMean / preMean);
      result.referenceAvailable = std::isfinite(result.referencePowerDb) &&
        std::isfinite(result.directPathIsolationDb);
    }
    result.channelCount = channelCount;
    result.available = std::isfinite(result.ccrDb) &&
      std::isfinite(result.prePowerDb) && std::isfinite(result.postPowerDb);
    return result;
  }
  static RadarFrame::ClutterCancellationMetrics computeClutterMetrics(
      double refEnergy, double preEnergy, double postEnergy,
      uint32_t sampleCount, uint32_t channelCount, bool dedicatedReference = true) {
    if (!sampleCount || !channelCount) return {};
    const double denom = double(sampleCount) * double(channelCount);
    return computeClutterMetricsFromMeans(
      refEnergy / double(sampleCount), preEnergy / denom,
      std::max(0.0, postEnergy) / denom, channelCount, dedicatedReference);
  }
  Noncoherent fusion;
  std::unique_ptr<CoherentBeamBank> coherentFusion;
  std::optional<bearing_manifold::Calibration> detectionCalibration, bearingCalibration;
  std::shared_ptr<Map<std::complex<double>>> fusedMap;
  std::unique_ptr<pipeline::ProductStages> products;
  RadarFrame::InputProcessingMetrics inputProcessing;
  stream_profile::Worker streamProfile{"canonical-lane"};
  std::array<double,3> profileStages{};
  bool profileActive=false;
  uint64_t profileSequence=0;
  bool directFloatBorrowed = false;
  std::unique_ptr<conditioning::FmReferenceQualityFilter> fmReferenceFilter;
  std::unique_ptr<conditioning::AtscPilotQuality> atscPilot;
  std::unique_ptr<conditioning::AtscPilotProjector> atscPilotProjector;
  std::optional<conditioning::AtscPilotProjector::Metrics>
    atscPilotProjectionMetrics;
  std::unique_ptr<conditioning::AtscFullRemodulator> atscFullRemodulator;
  std::optional<conditioning::AtscFullRemodulator::Metrics>
    atscRemodulationMetrics;
  std::optional<conditioning::AtscPilotReceipt> residentAtscReceipt;
  bool residentClutterEnergyAvailable = false;
  double residentClutterRefMean = 0, residentClutterPreMean = 0, residentClutterPostMean = 0;
  bool residentClutterGuardUsedRaw = false;
  std::optional<double> residentClutterGuardDeltaCcrDb;
  struct ResidentFmHdState {
    bool available = false, applied = false, detailed = false, peakSnrValid = false;
    uint8_t mask = 0;
    double amVarBefore = 0.0, amVarAfter = 0.0, peakSnrDb = 0.0;
  } residentFmHd{};
  std::unique_ptr<conditioning::OfdmReferenceConditioner> ofdmConditioner;
  std::optional<conditioning::OfdmReferenceConditioner::Metrics>
    ofdmConditionerMetrics;
  std::unique_ptr<conditioning::FmHdReferenceConditioner> fmHdConditioner;
  std::optional<conditioning::FmHdReferenceConditioner::Metrics>
    fmHdConditionerMetrics;
  std::vector<std::complex<double>> ofdmInputScratch;
  conditioning::AtscClutterReferenceGuard clutterRefGuard;
  bool lastClutterGuardUsedRaw = false;
  std::optional<double> lastClutterDeltaCcrDb;
  std::unique_ptr<WienerHopf> shadowClutterProbe;
  std::unique_ptr<IqData> shadowSurv;
  std::unique_ptr<clutter::SlidingEca> slidingEca;
  std::optional<clutter::SlidingEcaMetrics> lastSlidingEcaMetrics;
  std::unique_ptr<clutter::SparseEcaCd> sparseEcaCd;
  std::optional<clutter::SparseEcaCdMetrics> lastSparseEcaCdMetrics;
  struct PendingEcaCpi {
    uint64_t firstInputSample = 0;
    double groupDelayInputSamples = 0;
    std::optional<LiveTemporalIdentity> liveIdentity;
    bool deviceBacked = false;
    bool isDouble = false;
    std::vector<std::vector<std::complex<float>>> floatChannels;
    std::vector<std::vector<std::complex<double>>> doubleChannels;
  };
  std::optional<PendingEcaCpi> pendingEcaCpi;
  uint32_t deviceLeftContext = 0;
  bool leftHistoryIsDouble = false;
  std::vector<std::vector<std::complex<float>>> leftHistoryFloat;
  std::vector<std::vector<std::complex<double>>> leftHistoryDouble;
  bool partialEcaIsDouble = false;
  std::vector<std::vector<std::complex<float>>> partialEcaFloat;
  std::vector<std::vector<std::complex<double>>> partialEcaDouble;
  std::optional<LiveTemporalIdentity> liveTemporalIdentity;
  uint64_t processingEpoch = 1;
  std::optional<temporal_gpu::Config> temporalCandidate;
  uint64_t temporalReservationBytes = 0;
  uint64_t temporalMappingBytes = 0;
  NativeCafObserver nativeObserver;
  bool nativeObserverFailed = false;
  LaneHealthStatus health;
  struct StagedCpi {
    RadarFrame frame;
    pipeline::Position position;
    std::optional<qualification_observer::Frame> qualification;
    bool residentDetectorObserved = false;
    uint64_t residentEvaluated = 0, residentCfar = 0;
    std::vector<std::shared_ptr<Map<std::complex<double>>>> manifoldMaps;
    std::vector<std::complex<double>> referenceWeights;
    std::vector<double> actualGainDb;
    uint64_t publicationTimestamp = 0;
    std::shared_ptr<const Map<std::complex<double>>> coherentComplex;
    std::vector<uint32_t> coherentBeams;
    std::vector<std::shared_ptr<Map<std::complex<double>>>> coherentChannelMaps;
    std::optional<integration::caf_ring_trial::imported::Proof> importedCaf;
    std::vector<std::complex<double>> coherentSpatialWeights;
    uint32_t coherentSpatialBeams = 0, coherentSpatialChannels = 0;
    std::optional<std::complex<double>> coherentPilot;
    std::string coherentConditioningIdentity;
    bool selectedProjectionOnly = false;
    std::optional<integration::MultiChannelCoherentCombiner::LaneFrame> multiChannelSnapshot;
  };
  utility::FixedExecutor* productExecutor = nullptr;
  std::future<void> pendingProduct;
  std::shared_future<void> priorFinalizeBarrier;
  stream_profile::Worker productProfile{"canonical-products"};
  uint64_t pendingPublication = 0;
  std::optional<CompletedProduct> completedProduct;
  std::vector<CompletedProduct> readyProducts;
  uint64_t multiChannelSequence = 0;
  bool deferTrackerForCoLocated = false;

  void waitPriorFinalize() noexcept
  {
    if (priorFinalizeBarrier.valid()) priorFinalizeBarrier.wait();
  }

  void collectPending()
  {
    if (!pendingProduct.valid()) return;
    waitPriorFinalize();
    const auto joinStart = CostClock::now();
    pendingProduct.get();
    if (!completedProduct) throw std::logic_error("CPI product task returned no frame");
    auto& frame = completedProduct->frame;
    frame.inputProcessing.productJoinMs = elapsedMs(joinStart);
    ++health.acceptedCpis;
    if (health.consecutiveFaults > 0 || health.healthState != "nominal") {
      ++health.recoveryCount;
      health.lastRecoveryTimestampMs = multi_illuminator::lane_health_wall_ms();
      health.lastRecoveredReason = health.lastReason;
    }
    health.consecutiveFaults = 0;
    health.healthState = "nominal";
    health.hasLastCpi = true;
    health.lastAccepted = true;
    health.lastFirstInputSample = frame.firstInputSample;
    health.lastEndInputSample = frame.endInputSample;
    health.lastReason.clear();
    readyProducts.push_back(std::move(*completedProduct));
    completedProduct.reset();
  }

  void discardPending() noexcept
  {
    waitPriorFinalize();
    priorFinalizeBarrier = {};
    if (pendingProduct.valid()) try { pendingProduct.get(); } catch (...) {}
    completedProduct.reset();
    readyProducts.clear();
  }

  ~Context() { discardPending(); }

  Context(uint32_t captureRateHz, std::size_t channelCount,
    iq::SignalDefinition value, RadarConfig radar,
    const Acceleration::BackendFactory& backendFactory,
    std::shared_ptr<resident::LaneBudget> budget, uint32_t laneIndex,
    bool residentSelectable, const std::string& residentDevice,
    std::size_t temporalWorkers, std::size_t clutterWorkerSlots)
    : definition(std::move(value)), captureRate(captureRateHz),
      samples(resolveCpiSamples(definition.outputRateHz, radar.cpiSeconds)),
      decimation(captureRateHz / definition.outputRateHz),
      config(scaleRadarConfigForLane(applyLaneTopology(std::move(radar), definition),
        definition.outputRateHz)),
      reference(samples), conditionedReference(samples), projectedReference(samples)
  {
    // The explicit resident mode owns coherent execution in this worker. The
    // portable observer's historical replay pins select a different binary.
    validateResidentCanonicalCoherentPolicy(config);
    fullResidentCanonical = usesFullResidentCanonicalPipeline(config) &&
      (residentSelectable || config.accelerationMode == "gpu-resident" ||
       bool(config.fixedPublicationSourceEpoch));
    if(fullResidentCanonical){
      auto& phase=config.advanced.coherentIntegration;
      phase.requireGpuReduction=false;phase.gpuDevice.clear();phase.gpuProcessorSha256.clear();
      phase.gpuWorkerSha256.clear();phase.gpuModuleSha256.clear();phase.gpuDriverSha256.clear();
      phase.gpuSearchPolicy.clear();phase.gpuDeadlineMs=0;
    }
    detection::validateCoherentResearchAdmission(config.advanced.coherentIntegration,
      config.offlineReplay, fullResidentCanonical);
    if (definition.frontendPlan) definition.frontendPlan->validateRoles(config.arrayReference ?
      config.referenceChannels : std::vector<uint32_t>{config.referenceChannel}, config.surveillanceChannels);
    residentBudget = std::move(budget);
    portableBackendFactory = backendFactory;
    qualificationLaneIndex = laneIndex;
    {
      conditioning::AtscClutterReferenceGuard::Config guardCfg;
      guardCfg.probePhaseOffsetCpis =
        conditioning::AtscClutterReferenceGuard::steadyPhaseOffsetForLane(laneIndex, guardCfg.probeIntervalCpis);
      clutterRefGuard = conditioning::AtscClutterReferenceGuard(guardCfg);
    }
    residentRequired = requiresResidentProducts(config.advanced)||
      (fullResidentCanonical&&(config.accelerationMode=="gpu-resident"||bool(config.fixedPublicationSourceEpoch)))||
      (config.accelerationMode=="gpu-resident"&&config.residentProductTemplate.has_value());
    residentFailClosed = residentRequired||config.accelerationMode=="gpu-resident";
    if(config.fixedPublicationSourceEpoch){
      const auto& phase=config.advanced.coherentIntegration;
      if(!config.offlineReplay||config.accelerationMode!="gpu-resident"||!config.residentProductTemplate||
         !config.stages.clutter||!config.stages.detection||!config.stages.tracking||
         !phase.enabled||phase.policy!=detection::CoherentResearchPolicy::fixedHypothesisPublicationV1||
         config.replayPrimaryParity||config.advanced.residentDiagnostics||config.nativeCafSelectedProjectionOnly||
         config.multiChannelCoherent.enabled||
         config.advanced.bearingManifoldRecorder||config.advanced.bearing)
        throw std::invalid_argument("Offline fixed publication requires the existing fixed-hypothesis detector/tracker plan and compact outputs");
      residentProductRoute=true;
    } else if (fullResidentCanonical || (config.accelerationMode == "gpu-resident" && config.residentProductTemplate.has_value())) {
      residentProductRoute = true;
    }
    (void)selectRequiredResidentRoute(config.accelerationMode, residentRequired);
    if (config.advanced.surveillanceFusionMode == "noncoherent" &&
        (!definition.detectionManifoldFile.empty() || !definition.bearingManifoldFile.empty()))
      throw std::invalid_argument("Lane manifold files require coherent geometry");
    if (config.residentProductTemplate && config.residentProductTemplate->bearing.referenceAnchor ==
          resident::BearingReferenceAnchor::fixedSiteProjected &&
        (!definition.detectionManifoldFile.empty() || !definition.bearingManifoldFile.empty()))
      throw std::invalid_argument("fixed_site_projected requires ideal lane-bound geometry, no measured manifold");
    if (config.advanced.surveillanceFusionMode != "noncoherent") {
      if (!config.coherentFusion || !config.arrayReference ||
          config.referenceChannels != config.surveillanceChannels ||
          config.coherentFusion->positionsM.size() != config.surveillanceChannels.size())
        throw std::invalid_argument("Coherent lane requires matching array-reference/surveillance geometry");
      if (!definition.transmitterLocation)
        throw std::invalid_argument("Coherent lane requires explicit transmitter_location: " + definition.id);
      auto& geometry = *config.coherentFusion;
      auto& identity = config.manifoldIdentity;
      const auto& tx = *definition.transmitterLocation;
      const auto& rx = identity.receiverLocation;
      if (!std::all_of(tx.begin(), tx.end(), [](double x) { return std::isfinite(x); }) ||
          std::abs(tx[0]) > 90 || std::abs(tx[1]) > 180 ||
          (tx[0] == rx[0] && tx[1] == rx[1]))
        throw std::invalid_argument("Invalid coherent lane transmitter_location: " + definition.id);
      const double radians = std::acos(-1.0) / 180.0;
      const double delta = (tx[1] - rx[1]) * radians;
      const double bearing = std::atan2(std::sin(delta) * std::cos(tx[0] * radians),
        std::cos(rx[0] * radians) * std::sin(tx[0] * radians) -
        std::sin(rx[0] * radians) * std::cos(tx[0] * radians) * std::cos(delta));
      geometry.frequencyHz = definition.frequencyHz;
      geometry.directPathAzimuthRad = std::remainder(identity.xAxisBearingDeg * radians -
        bearing, 2 * std::acos(-1.0));
      identity.frequencyHz = definition.frequencyHz;
      identity.sampleRateHz = definition.outputRateHz;
      identity.transmitterLocation = tx;
      identity.directPathAzimuthDeg = std::fmod(geometry.directPathAzimuthRad / radians + 360, 360);
      const auto detectionFile = definition.detectionManifoldFile.empty() ?
        config.detectionManifoldFile : definition.detectionManifoldFile;
      if (!detectionFile.empty()) {
        detectionCalibration = bearing_manifold::loadDetection(detectionFile,
          definition.frequencyHz, geometry.beams, uint32_t(geometry.positionsM.size()),
          identity, config.offlineReplay ? bearing_manifold::DetectionUse::offlineReplay :
            bearing_manifold::DetectionUse::liveProduction);
        const auto& calibrated = *detectionCalibration;
        geometry.measuredResponses.assign(calibrated.responses.begin(), calibrated.responses.end());
        geometry.measuredDirectResponse.assign(calibrated.directResponse.begin(), calibrated.directResponse.end());
      }
      coherentFusion = std::make_unique<CoherentBeamBank>(geometry);
      config.coherentFusion = geometry;
      if (config.advanced.surveillanceFusionMode == "lcmv_beam_bank") {
        if (config.accelerationMode == "gpu-resident")
          throw std::invalid_argument("lcmv_beam_bank surveillance fusion currently executes on CPU/auto host fusion, not gpu-resident");
        residentProductRoute = false;
        residentRequired = false;
        residentFailClosed = false;
      } else {
        residentProductRoute = config.residentProductTemplate.has_value();
      }
    }
    if (residentRequired && !residentProductRoute)
      throw std::invalid_argument("Selected coherent statistic/bearing history requires a qualified resident backend");
    if (config.nativeCafSelectedProjectionOnly &&
        (!config.offlineReplay || !config.coherentFusion || !config.residentProductTemplate ||
         config.stages.detection || config.stages.tracking || config.advanced.coherentIntegration.enabled ||
         config.advanced.bearing || config.advanced.bearingManifoldRecorder ||
         config.advanced.residentDiagnostics || config.referenceSpectrumBandwidthHz))
      throw std::invalid_argument(
        "Selected projection-only observer requires offline resident coherent replay with all normal map consumers disabled");
    detection::validateDopplerRidgeAdmission(residentProductRoute&&!fullResidentCanonical,
      config.trackerDopplerRidge.enabled);
    detection::validateTemporalRouteAdmission(residentProductRoute,
      config.advanced.trackerEnabled && config.advanced.trackerBeamToleranceConfigured,
      config.advanced.detectorIntegrationCpis>1||config.advanced.trackBeforeDetect,config.stages.tracking);
    track_before_detect::validateBeamHistory(config.advanced.detectorIntegrationCpis,
      (config.advanced.trackerEnabled && config.advanced.trackerBeamToleranceConfigured)?0u:UINT32_MAX);
    const auto effectiveReferenceMode = conditioning::resolveAtscReferenceMode(
      definition.standard, definition.atscReferenceMode,
      config.offlineReplay, config.arrayReference);
    if (effectiveReferenceMode == "pilot_aided" ||
        effectiveReferenceMode == "atsc_remodulation")
    {
      if (effectiveReferenceMode == "atsc_remodulation")
      {
        if (!std::isfinite(config.atscRemodWhiteningReg) ||
            config.atscRemodWhiteningReg < 1e-4 || config.atscRemodWhiteningReg > 1.0)
          throw std::invalid_argument(
            "Invalid atscRemodWhiteningReg: expected finite value in [1e-4, 1.0]");
        conditioning::AtscFullRemodulator::Config remodConfig;
        remodConfig.sampleRateHz = definition.outputRateHz;
        remodConfig.blankSyncsInAmbiguityOutput = config.atscRemodBlankSyncs;
        remodConfig.whitenAmbiguityOutput = config.atscRemodWhiten;
        remodConfig.ambiguityWhiteningReg = config.atscRemodWhiteningReg;
        atscFullRemodulator =
          std::make_unique<conditioning::AtscFullRemodulator>(remodConfig);
      }
      if (definition.outputRateHz >
          uint32_t(std::ceil(2.0 * std::abs(conditioning::kAtscPilotOffsetHz))))
      {
        atscPilot = std::make_unique<conditioning::AtscPilotQuality>(
          definition.outputRateHz);
        atscPilotProjector =
          std::make_unique<conditioning::AtscPilotProjector>(
            conditioning::AtscPilotProjector::Config{
              definition.outputRateHz});
      }
    }
    if (config.ofdmReference.enabled && !config.arrayReference &&
        !atscFullRemodulator && !atscPilotProjector)
    {
      conditioning::OfdmReferenceConditioner::Config ofdmCfg;
      ofdmCfg.sampleRateHz = definition.outputRateHz;
      ofdmCfg.occupiedBandwidthHz = config.ofdmReference.occupiedBandwidthHz;
      ofdmCfg.blockFftSize = config.ofdmReference.blockFftSize;
      ofdmCfg.reciprocalRegularization = config.ofdmReference.reciprocalRegularization;
      ofdmCfg.equalizeReferenceForEca = config.ofdmReference.equalizeReferenceForEca;
      ofdmCfg.ecaDeconvRegularization = config.ofdmReference.ecaDeconvRegularization;
      ofdmCfg.minMultipathDelayBins = config.ofdmReference.minMultipathDelayBins;
      ofdmCfg.maxMultipathDelayBins = config.ofdmReference.maxMultipathDelayBins;
      ofdmCfg.maxSpectralBoostDb = config.ofdmReference.maxSpectralBoostDb;
      ofdmCfg.localMedianBandwidthHz = config.ofdmReference.localMedianBandwidthHz;
      ofdmConditioner =
        std::make_unique<conditioning::OfdmReferenceConditioner>(ofdmCfg);
    }
    const bool fmHdEligibleStandard = definition.standard.empty() ||
      definition.standard == "FM" || definition.standard == "HD-Radio" ||
      definition.standard == "FM-HD" || definition.standard == "CUSTOM" ||
      definition.standard == "custom";
    const bool fmQualityFilterActive =
      config.experimentalFmReferenceQualityFilter && definition.standard == "FM";
    if (config.fmHdReference.enabled && fmHdEligibleStandard && !config.arrayReference &&
        !atscFullRemodulator && !atscPilotProjector && !ofdmConditioner &&
        !fmQualityFilterActive)
    {
      conditioning::FmHdReferenceConditioner::Config fmHdCfg;
      fmHdCfg.sampleRateHz = definition.outputRateHz;
      fmHdCfg.blockFftSize = config.fmHdReference.blockFftSize;
      fmHdCfg.analogPassbandHz = config.fmHdReference.analogPassbandHz;
      fmHdCfg.analogStopbandHz = config.fmHdReference.analogStopbandHz;
      fmHdCfg.softFloorRatio = config.fmHdReference.softFloorRatio;
      fmHdCfg.hdEnabled = config.fmHdReference.hdEnabled;
      fmHdCfg.maxHdBoostDb = config.fmHdReference.maxHdBoostDb;
      fmHdCfg.hdMinSnrDb = config.fmHdReference.hdMinSnrDb;
      fmHdCfg.hdFlatnessMin = config.fmHdReference.hdFlatnessMin;
      fmHdCfg.hdLocalMedianBandwidthHz = config.fmHdReference.hdLocalMedianBandwidthHz;
      fmHdCfg.hdPeakRegularization = config.fmHdReference.hdPeakRegularization;
      fmHdCfg.remodulateReferenceForEca = config.fmHdReference.remodulateReferenceForEca;
      fmHdConditioner =
        std::make_unique<conditioning::FmHdReferenceConditioner>(fmHdCfg);
    }
    if (config.stages.clutter && config.slidingEca.enabled && !config.arrayReference)
    {
      slidingEca = std::make_unique<clutter::SlidingEca>(
        config.slidingEca, definition.outputRateHz, samples);
    }
    if (config.stages.clutter && config.sparseEcaCd.enabled && !config.arrayReference)
    {
      sparseEcaCd = std::make_unique<clutter::SparseEcaCd>(config.sparseEcaCd);
    }
    health.illuminatorId = definition.id;
    health.frequencyHz = definition.frequencyHz;
    if (!samples || samples < 2000 || captureRateHz % definition.outputRateHz)
      throw std::invalid_argument("Multi-illuminator CPI or sample-rate ratio is invalid");
    if (config.surveillanceChannels.empty())
      throw std::invalid_argument("Multi-illuminator surveillance topology is empty");
    std::vector<bool> surveillanceSeen(channelCount), referenceSeen(channelCount);
    for (const uint32_t channel : config.surveillanceChannels)
    {
      if (channel >= channelCount || surveillanceSeen[channel])
        throw std::invalid_argument("Multi-illuminator surveillance topology is invalid");
      surveillanceSeen[channel] = true;
    }
    if (config.arrayReference)
    {
      if (config.referenceChannels.size() < 2)
        throw std::invalid_argument("Multi-illuminator array reference needs multiple channels");
      for (const uint32_t channel : config.referenceChannels)
      {
        if (channel >= channelCount || referenceSeen[channel])
          throw std::invalid_argument("Multi-illuminator reference topology is invalid");
        referenceSeen[channel] = true;
      }
    }
    else if (config.referenceChannel >= channelCount ||
        surveillanceSeen[config.referenceChannel])
      throw std::invalid_argument("Multi-illuminator dedicated reference topology is invalid");
    if (config.experimentalFmReferenceQualityFilter && definition.standard == "FM")
      fmReferenceFilter = std::make_unique<
        conditioning::FmReferenceQualityFilter>(definition.outputRateHz);
    ownedChannels.reserve(channelCount);
    for (std::size_t channel = 0; channel < channelCount; ++channel) {
      ownedChannels.push_back(std::make_unique<IqData>(samples));
      // First-touch the one reusable FP64 CPI outside live capture. Partial
      // and complete input fill this same owner, with no intermediate deque.
      ownedChannels.back()->resize_contiguous_for_write(samples);
      ownedChannels.back()->clear();
      ownedChannels.back()->take_storage_metrics();
    }
    channels.reserve(config.surveillanceChannels.size());
    for (const uint32_t channel : config.surveillanceChannels)
      channels.push_back(ownedChannels[channel].get());
    if (config.arrayReference)
      for (const uint32_t channel : config.referenceChannels)
        referenceChannels.push_back(ownedChannels[channel].get());

    ownedAmbiguity.reserve(channels.size());
    for (std::size_t channel = 0; channel < channels.size(); ++channel)
    {
      ownedAmbiguity.push_back(pipeline::makeAmbiguity(config.delayMin,
        config.delayMax, config.dopplerMin, config.dopplerMax,
        definition.outputRateHz, samples, true));
      ambiguity.push_back(ownedAmbiguity.back().get());
    }
    // CAF block rounding changes the actual Doppler spacing. Keep input
    // cadence/sample ranges unchanged, but use the same effective CPI as the
    // single-lane path for centroid frequency spans and tracker hypotheses.
    const auto plan = resolveRadarPlan(config, *ambiguity.front(),
      definition.outputRateHz, definition.frequencyHz, samples,
      residentProductRoute || bool(coherentFusion), uint32_t(temporalWorkers));
    if (config.advanced.coherentIntegration.enabled && !coherentFusion && channels.size() != 1)
      throw std::invalid_argument("Phase-coherent integration requires one complex CAF or canonical selected-beam phasors; a noncoherent channel sum has no phase");
    const auto& observer = config.advanced.coherentIntegration;
    if (observer.requireGpuReduction && (config.accelerationMode != "cpu" ||
        observer.gpuSearchPolicy != (coherentFusion ? integration::CoherentPathEvidence::supportedGuidePolicy :
          "direct-full-motion-bank-v1")))
      throw std::invalid_argument("Coherent GPU replay requires canonical CPU products and the pinned search policy");
    if (!fullResidentCanonical&&shouldAttemptCoherentReduction(config.accelerationMode, observer) &&
        !config.coherentReductionBackend) {
      GpuProcessOptions options;
      options.offlineTransportTrace = config.offlineReplay;
      options.qualificationLane = laneIndex;
      options.startupMs = gpuStartupDeadlineMs(config.cpiSeconds * 1000.0,
        options.startupMs, config.offlineReplay);
      if (!config.offlineReplay)
        options.frameMs = gpuCpiFrameDeadlineMs(
          config.cpiSeconds * 1000.0, options.frameMs);
      if (observer.requireGpuReduction) options.frameMs = observer.gpuDeadlineMs;
      config.coherentReductionBackend = integration::makeCoherentReductionBackend(
        observer.requireGpuReduction ? observer.gpuDevice : config.accelerationDevice, options);
    }
    products = std::make_unique<pipeline::ProductStages>(plan, config.offlineReplay||fullResidentCanonical,
      config.coherentReductionBackend);
    const char* birthReceipt = config.offlineReplay ? std::getenv("VECTORWARP_REPLAY_BIRTH_RECEIPTS") : nullptr;
    replayBirthReceipts = birthReceipt && std::string(birthReceipt) == "1";
    products->tracker.setReplayBirthReceipts(replayBirthReceipts);
    if(!fullResidentCanonical)products->preflightCoherent(ambiguity.front()->result()->rows(), ambiguity.front()->result()->cols(),
      coherentFusion ? uint32_t(channels.size()) : 0);
    // Host-conditioned reference needs the portable GPU frontend. Skipping
    // incompatible residency must preserve that independent fallback.
    if (config.atscRemodClutterReference != "remod" &&
        config.atscRemodClutterReference != "raw" &&
        config.atscRemodClutterReference != "auto")
      throw std::invalid_argument(
        "Invalid atscRemodClutterReference: expected remod, raw, or auto");
    const bool staticRawClutter = config.atscRemodClutterUseRaw ||
      config.atscRemodClutterReference == "raw";
    const bool autoClutterGuard = !staticRawClutter &&
      config.atscRemodClutterReference == "auto";
    const bool residentAtscRemod = atscFullRemodulator && !config.arrayReference &&
      !config.atscRemodCafUseRaw &&
      definition.outputRateHz >= conditioning::kAtscMinimumSampleRateHz;
    const bool residentAtsc = !residentAtscRemod && atscPilotProjector && !config.arrayReference;
    const bool residentOfdm = bool(ofdmConditioner) && !config.arrayReference &&
      config.ofdmReference.blockFftSize >= 1024u && config.ofdmReference.blockFftSize <= 16384u;
    const bool residentFmHd = bool(fmHdConditioner) && !config.arrayReference &&
      config.fmHdReference.blockFftSize >= 1024u && config.fmHdReference.blockFftSize <= 16384u;
    const bool residentReferenceCompatible =
      !fmReferenceFilter &&
      (!atscFullRemodulator || residentAtscRemod) &&
      (!atscPilotProjector || residentAtsc || residentAtscRemod) &&
      (!config.ofdmReference.enabled || residentOfdm || config.arrayReference ||
       atscFullRemodulator || atscPilotProjector) &&
      (!config.fmHdReference.enabled || residentFmHd || config.arrayReference ||
       atscFullRemodulator || atscPilotProjector || ofdmConditioner || !fmHdEligibleStandard) &&
      config.reference.protectionRelativeSteering.empty() &&
      config.reference.commonModeDecorrelation == 0;
    if (config.stages.clutter && residentRequired &&
        !residentReferenceCompatible)
      throw std::invalid_argument(
        "Selected resident products do not support configured host reference conditioning");
    if (!residentReferenceCompatible)
      residentProductRoute = false;
    if (residentSelectable && !residentReferenceCompatible)
      std::cerr << "GPU resident frontend skipped lane=" << gpuDiagnosticString(definition.id)
        << " reason=host-reference-conditioning pilot=" << bool(atscPilotProjector)
        << " fm=" << bool(fmReferenceFilter)
        << " temporal_backend=unqualified\n";
    if (config.stages.clutter && config.accelerationMode == "gpu-resident" &&
        !residentReferenceCompatible)
      throw std::invalid_argument(
        "gpu-resident does not support configured host reference conditioning; use auto or gpu");
    if (config.stages.clutter && shouldAttemptResidentFrontend(
          config.accelerationMode, residentSelectable,
          residentReferenceCompatible)) {
      residentAttempted = true;
      residentStatus.requested = config.accelerationMode;
      residentStatus.active = "cpu";
      residentStatus.state = "fallback";
      try {
        if (!residentBudget)
          throw std::runtime_error("No selectable FP64 resident device");
        const auto& shape = *ownedAmbiguity.front();
        resident::Config frontend = residentProductRoute ?
          *config.residentProductTemplate : resident::Config{};
        frontend.geometry = {shape.get_nfft(), shape.get_n_doppler_bins(),
          shape.get_n_delay_bins(), uint32_t(channels.size()), config.delayMin,
          samples, uint32_t(config.clutterDelayMax - config.clutterDelayMin),
          config.clutterDelayMin};
        frontend.inputChannels = uint32_t(channelCount);
        frontend.correlation = shape.get_n_corr();
        frontend.sampleRate = definition.outputRateHz;
        frontend.middle = shape.get_doppler_middle();
        const double spectrumBandwidth = resolveReferenceSpectrumBandwidth(
          config.referenceSpectrumBandwidthHz, definition.outputRateHz);
        frontend.spectrumBins = resolveReferenceSpectrumBins(samples,
          definition.outputRateHz, spectrumBandwidth);
        frontend.epoch = uint64_t(laneIndex) + 1;
        frontend.device = residentDevice;
        frontend.surveillanceChannels = config.surveillanceChannels;
        frontend.delayAxis.assign(shape.result()->delay.begin(), shape.result()->delay.end());
        frontend.dopplerAxis.assign(shape.result()->doppler.begin(), shape.result()->doppler.end());
        frontend.reference.atscPilotAided=residentAtsc;
        frontend.reference.atscRemodulation=residentAtscRemod;
        frontend.reference.atscRemodClutterUseRaw=residentAtscRemod && staticRawClutter;
        frontend.reference.atscRemodClutterAuto=residentAtscRemod && autoClutterGuard;
        frontend.reference.atscRemodBlankSyncs=residentAtscRemod && config.atscRemodBlankSyncs;
        frontend.reference.atscRemodWhiten=residentAtscRemod && config.atscRemodWhiten;
        frontend.reference.atscRemodWhiteningReg=
          (residentAtscRemod && config.atscRemodWhiten) ? config.atscRemodWhiteningReg : 0.05;
        if (residentOfdm)
          frontend.reference.ofdmConditioning = config.ofdmReference;
        if (residentFmHd)
          frontend.reference.fmHdConditioning = config.fmHdReference;
        if (config.stages.clutter && config.sparseEcaCd.enabled && !config.arrayReference)
          frontend.sparseEcaCd = config.sparseEcaCd;
        frontend.reference.channels = config.arrayReference ? config.referenceChannels :
          std::vector<uint32_t>{config.referenceChannel};
        frontend.reference.mode = config.arrayReference ?
          resident::ReferenceMode::capturedArray : resident::ReferenceMode::capturedDedicated;
        frontend.reference.analysisSamples = config.reference.analysisSamples;
        frontend.reference.analysisInterval = config.reference.analysisInterval;
        frontend.reference.powerIterations = config.reference.powerIterations;
        frontend.reference.covarianceSmoothing = config.reference.covarianceSmoothing;
        frontend.reference.diagonalLoading = config.reference.diagonalLoading;
        frontend.reference.bandwidthHz = spectrumBandwidth;
        frontend.reference.centreHz = definition.frequencyHz;
        if (residentProductRoute&&config.coherentFusion) {
          const auto& geometry = *config.coherentFusion;
          frontend.fusion.frequencyHz = definition.frequencyHz;
          frontend.fusion.directPathAzimuthRad = geometry.directPathAzimuthRad;
          frontend.fusion.manifoldResponses.assign(geometry.measuredResponses.begin(), geometry.measuredResponses.end());
          frontend.fusion.directResponse.assign(geometry.measuredDirectResponse.begin(), geometry.measuredDirectResponse.end());
          frontend.detector = plan.residentDetector();
          frontend.tracker = plan.residentTracker(frontend.tracker.capacity);
          const auto bearingFile = definition.bearingManifoldFile.empty() ?
            config.bearingManifoldFile : definition.bearingManifoldFile;
          if (frontend.bearing.enabled && !bearingFile.empty()) {
            bearingCalibration = bearing_manifold::loadBearing(
              bearingFile, definition.frequencyHz, frontend.bearing.scanBeams,
              uint32_t(channels.size()), config.manifoldIdentity);
            frontend.bearing.manifoldResponses = bearingCalibration->responses;
          }
          config.bearingPublication.cpiSeconds = shape.get_cpi();
          // Recompute before clamping: rescaling a previously capped 90-degree
          // value would understate uncertainty at another lane's frequency.
          double aperture = 0;
          for (const auto& left : geometry.positionsM)
            for (const auto& right : geometry.positionsM)
              aperture = std::max(aperture, std::sqrt(
                std::pow(left[0]-right[0], 2) + std::pow(left[1]-right[1], 2) +
                std::pow(left[2]-right[2], 2)));
          config.bearingPublication.minimumUncertaintyDeg = std::min(90.0,
            .443 * speedOfLight / definition.frequencyHz / aperture * 180 / std::acos(-1.0));
        }
        // The qualified temporal/detector boundary does not require spatial
        // refinement or resident tracking. Keep ridge/recovery on ProductStages.
        if (!coherentFusion && config.stages.detection)
          frontend.detector = plan.residentDetector();
        if (residentProductRoute && !coherentFusion && !config.multiChannelCoherent.enabled &&
            config.stages.tracking &&
            frontend.tracker.capacity && plan.products().integrationCpis <= 2)
          frontend.tracker = plan.residentTracker(frontend.tracker.capacity);
        else if (!coherentFusion && (!config.stages.tracking || config.multiChannelCoherent.enabled))
          frontend.tracker = {};
        const bool gpuOrdinaryForMcc = usesGpuOrdinaryForMcc(
          config, bool(coherentFusion), bool(qualificationObserver));
        if(fullResidentCanonical){
          if (slidingEca && bool(config.sharedCaptureSource))
            frontend.slidingEca = config.slidingEca;
          auto& f=frontend.coherent;const auto& policy=plan.products();
          const auto& phase=policy.coherentIntegration;const auto motion=track_before_detect::decodeMotionBins(policy.integrationMotion);
          const bool phaseCoherent=phase.enabled;
          frontend.detector=plan.residentDetector(true);
          frontend.tracker=plan.residentTracker(config.residentProductTemplate->tracker.capacity);
          f.deviceSource=bool(config.sharedCaptureSource);f.enabled=true;
          f.publishPresentationMap=!config.fixedPublicationSourceEpoch;
          f.sourceEpoch=config.fixedPublicationSourceEpoch?*config.fixedPublicationSourceEpoch:UINT64_MAX;
          f.sourceLane=laneIndex;
          Sha256 digest;const auto& identity=plan.identity();digest.update(identity.data(),identity.size());
          const auto hash=digest.finishBytes();for(unsigned i=0;i<8;++i)f.sourcePlan|=uint64_t(hash[i])<<(8*i);
          f.sourceSamplesPerCpi=uint64_t(samples)*decimation;f.captureSampleRateHz=captureRate;
          f.delaySampleRateHz=policy.delaySampleRateHz;f.delayMotionBins=motion.delay;f.dopplerMotionBins=motion.doppler;
          if(config.coherentFusion)f.positionsM=config.coherentFusion->positionsM;
          f.beamCount=policy.beamCount;
          f.selectedCandidateLimit=phaseCoherent?4096:0;
          f.familyCapacity=phaseCoherent?3*4096:0;
          f.detectionCapacity=uint32_t(std::min<uint64_t>(uint64_t(frontend.geometry.doppler)*frontend.geometry.delays,65536u));
          f.refineDopplerPhase=phaseCoherent&&phase.refineDopplerPhase;f.interpolateDelay=motion.fractionalDelay;
          f.sourceDomainEnabled=true;f.minimumDelay=policy.minimumDelay;f.minimumAbsDopplerHz=policy.minimumDoppler;
          f.delayDriftPerHz=motion.fractionalDelay?policy.delayDriftPerHz:0;
          f.localDftPhaseOriginTwiceSamples=policy.localDftPhaseOriginTwiceSamples;f.heterodyneCenterHz=policy.heterodyneCenterHz;
          f.minimumPilotCoherence=phase.minimumPilotCoherence>0?phase.minimumPilotCoherence:0.5;
          f.upstreamSpatialTrials=coherentFusion?phase.upstreamSpatialTrials:1.0;
          f.nominalPfa=policy.pfa*f.upstreamSpatialTrials;
          f.familyPfaFraction=phaseCoherent?.5:0.0;
          f.ordinaryPfaFraction=1.0;f.ridge=policy.ridgeBirth;
        }else{
          if(!gpuOrdinaryForMcc && config.advanced.trackBeforeDetect && config.advanced.coherentIntegration.enabled &&
              (config.replayPrimaryParity||qualificationObserver||config.accelerationMode!="gpu-resident"||config.advanced.coherentIntegration.enabled))
            configureResidentProductOwner(frontend, config.advanced);
          if(bool(config.sharedCaptureSource)){
            if (slidingEca) frontend.slidingEca = config.slidingEca;
            auto& f=frontend.coherent;const auto& policy=plan.products();
            f.enabled=false;
            f.deviceSource=true;
            f.sourceEpoch=config.fixedPublicationSourceEpoch?*config.fixedPublicationSourceEpoch:UINT64_MAX;
            f.sourceLane=laneIndex;
            Sha256 digest;const auto& identity=plan.identity();digest.update(identity.data(),identity.size());
            const auto hash=digest.finishBytes();for(unsigned i=0;i<8;++i)f.sourcePlan|=uint64_t(hash[i])<<(8*i);
            f.sourceSamplesPerCpi=uint64_t(samples)*decimation;
            f.captureSampleRateHz=captureRate;
            f.delaySampleRateHz=policy.delaySampleRateHz;
            f.cpiHopSeconds=0.0;
          }
        }
        {
          if (::blah2::shippingOptEnabled("VW_OPT_OUTPUT", true) &&
              !fullResidentCanonical &&
              frontend.coherent.deviceSource &&
              frontend.geometry.channels == 1 &&
              frontend.fusion.mode == resident::FusionMode::noncoherent &&
              !coherentFusion &&
              frontend.detector.enabled &&
              !frontend.tracker.enabled &&
              !frontend.replay.maxBytes &&
              !config.replayPrimaryParity &&
              !qualificationObserver &&
              !nativeObserver &&
              !config.advanced.residentDiagnostics &&
              !config.advanced.bearingManifoldRecorder) {
            frontend.omitDisplay = true;
            frontend.realOnlyFused = true;
          }
        }
        frontend.presence = resident::wire::mandatoryPresence(frontend);
        if (!frontend.coherent.deviceSource) {
          frontend.presence |= resident::bit(resident::Section::filtered) |
            resident::bit(resident::Section::fullReference);
        }
        if (coherentFusion && frontend.fusion.mode != resident::FusionMode::noncoherent)
          frontend.presence |= resident::bit(resident::Section::selectedComplex);
        if (config.advanced.bearingManifoldRecorder && frontend.detector.enabled)
          frontend.presence |= resident::bit(resident::Section::detectionCells);
        if (config.residentProductTemplate && frontend.tracker.enabled)
          frontend.presence |= config.residentProductTemplate->presence &
            resident::bit(resident::Section::causalTrace);
        if(frontend.coherent.enabled)frontend.presence=resident::wire::mandatoryPresence(frontend);
        const uint64_t laneMappingBytes = resident::makeLayout(frontend, uint64_t(sysconf(_SC_PAGESIZE))).bytes;
        residentAllocationLimit = residentBudget->allocationLimit(laneIndex, laneMappingBytes);
        if (config.sharedCaptureSource) {
          residentBudget->reserveSharedMapping(laneMappingBytes);
          const uint64_t sharedLimit = config.sharedCaptureSource->allocationLimitBytes();
          residentAllocationLimit = sharedLimit ? sharedLimit : residentBudget->totalBytes;
        }
        GpuProcessOptions options;
        options.offlineTransportTrace = config.offlineReplay;
        options.offlineFixedPublication=bool(config.fixedPublicationSourceEpoch);
        options.qualificationLane = laneIndex;
        options.allocationLimitBytes = residentAllocationLimit;
        options.startupMs = gpuStartupDeadlineMs(config.cpiSeconds * 1000.0,
          options.startupMs, config.offlineReplay, residentRequired);
        if (!config.offlineReplay)
          options.frameMs = gpuCpiFrameDeadlineMs(
            config.cpiSeconds * 1000.0, options.frameMs, fullResidentCanonical ? 12.0 : 3.0);
        resident::LaneBudget::ExclusiveLease lease(*residentBudget);
        auto attached=config.sharedCaptureSource?config.sharedCaptureSource->createLane(frontend,options):nullptr;
        residentFrontend = std::make_unique<resident::Coordinator>(frontend, options,std::move(attached));
        // Replay snapshots still need the full diagnostic reference array.
        // Coherent/MCC lanes consume the 16-byte GPU-computed anchor pilot from
        // readyEvidence without triggering a 49 MB fullReference readback.
        if (frontend.replay.maxBytes)
          residentFrontend->enableNativeCafObserver();
        residentConfiguration = std::make_shared<const resident::Config>(frontend);
        residentStatus = residentFrontend->status();
        residentStatus.requested = config.accelerationMode;
      } catch (const std::exception& error) {
        residentStatus.reason = std::string("Resident lane unavailable: ") + error.what();
        if (std::string(error.what()).find("allocation") != std::string::npos)
          residentStatus.reason = "aggregate-gpu-capacity-exhausted: " + residentStatus.reason;
        residentFrontend.reset();
        std::cerr << "GPU resident frontend fallback lane=" << gpuDiagnosticString(definition.id)
          << " phase=construct reason=" << gpuDiagnosticString(residentStatus.reason) << '\n';
        if (residentFailClosed) throw;
        residentProductRoute = false;
        fullResidentCanonical = false;
      }
    }
    if (residentFailClosed && !residentFrontend)
      throw std::invalid_argument("Selected resident products require an available qualified resident backend");
    const bool hadFullResidentCanonical = fullResidentCanonical;
    if (!residentFrontend) { residentProductRoute = false; fullResidentCanonical = false; }
    if (hadFullResidentCanonical && !fullResidentCanonical) {
      products = std::make_unique<pipeline::ProductStages>(plan, config.offlineReplay,
        config.coherentReductionBackend);
      products->tracker.setReplayBirthReceipts(replayBirthReceipts);
      products->preflightCoherent(ambiguity.front()->result()->rows(), ambiguity.front()->result()->cols(),
        coherentFusion ? uint32_t(channels.size()) : 0);
    }
    // Temporal admission is capability- and budget-driven for AUTO as well as
    // explicit GPU mode. The aggregate lane budget below reserves both stage
    // mappings before either worker starts, so unsupported or over-budget
    // hardware cleanly retains the identical host ProductStages path.
    // A separate temporal worker must not reserve capacity required by an
    // actually selected portable clutter worker. AUTO does not offer portable
    // clutter because its filtered-IQ download/re-upload is slower than host
    // clutter; it therefore remains eligible for the temporal GPU worker.
    // Basing this on configured clutter alone disabled both routes and caused
    // the measured CPU-clutter + CPU-temporal regression.
    const bool portableClutterRequired = !residentFrontend &&
      shouldOfferPortableGpuClutter(config.accelerationMode,
        config.stages.clutter);
    if (shouldAttemptTemporalProducts(config.accelerationMode, residentSelectable,
          bool(coherentFusion), config.stages.detection,
          plan.products().integrationCpis, portableClutterRequired,
          plan.products().coherentIntegration) &&
        residentBudget && residentBudget->additionalWorkerAvailable(laneIndex)) {
      temporal_gpu::Config candidate;
      candidate.sampleRate = definition.outputRateHz;
      candidate.device = residentDevice;
      candidate.delayAxis.assign(ambiguity.front()->result()->delay.begin(), ambiguity.front()->result()->delay.end());
      candidate.dopplerAxis.assign(ambiguity.front()->result()->doppler.begin(), ambiguity.front()->result()->doppler.end());
      candidate.detector = plan.residentDetector();
      candidate.delayDriftPerHz = plan.products().delayDriftPerHz;
      temporal_gpu::validate(candidate);
      // Two independent stage workers share, rather than duplicate, the lane's
      // existing aggregate reservation. Size temporal's share from its complete
      // geometry so a small map worker does not strand portable clutter memory.
      const auto reservation = temporal_gpu::memoryReservation(candidate,
        uint64_t(sysconf(_SC_PAGESIZE)));
      if (reservation.bytes() < residentBudget->bytesPerSession &&
          residentBudget->bytesPerSession - reservation.bytes() >= (16ULL << 20)) {
        temporalCandidate = std::move(candidate);
        temporalReservationBytes = reservation.bytes();
        temporalMappingBytes = reservation.mappingBytes;
      }
    }
    initializePortableAcceleration();
    preferBorrowedStages = config.stages.clutter && !sparseEcaCd && config.borrowedClutter.value_or(
      !config.arrayReference && config.surveillanceChannels.size() == 1);
    const bool borrowed = preferBorrowedStages && !residentFrontend &&
      !(acceleration && acceleration->clutterAvailable());
    borrowedStages = borrowed;
    stages = std::make_unique<pipeline::RawIqStages>(
      pipeline::RawIqStages::Config{config.clutterDelayMin,
        config.clutterDelayMax, samples, config.surveillanceChannels.size(),
        config.workers, borrowed, config.reference, config.stages.clutter,
        config.stages.detection && config.advanced.detectorIntegrationCpis > 1 ? temporalWorkers : 1,
        clutterWorkerSlots});
    directFloatBorrowed = borrowed && !fmReferenceFilter && !atscFullRemodulator &&
      !ofdmConditioner && !fmHdConditioner && !sparseEcaCd &&
      !config.arrayReference && config.surveillanceChannels.size() == 1;
    if (config.referenceSpectrumBandwidthHz)
      referenceSpectrumAnalyser = std::make_unique<SpectrumAnalyser>(samples,
        *config.referenceSpectrumBandwidthHz, definition.frequencyHz, definition.outputRateHz);
  }

  uint64_t signalTimestamp(uint64_t first) const
  {
    return liveTemporalIdentity && liveTemporalIdentity->signalTimestampMs ?
      *liveTemporalIdentity->signalTimestampMs : detection::signalTimeMilliseconds(
        first + uint64_t(samples) * decimation, captureRate);
  }

  uint64_t publicationTimestamp(uint64_t first) const
  {
    return liveTemporalIdentity ? liveTemporalIdentity->timestampMs : signalTimestamp(first);
  }

  void initializePortableAcceleration()
  {
      if (acceleration || !shouldAttemptPortableFrontend(config.accelerationMode,
            bool(residentFrontend), residentFailClosed)) return;
      const auto& shape = *ownedAmbiguity.front();
      // Portable GPU clutter would copy a full filtered CPI back to the host,
      // then upload it to this same worker again for CAF.  AUTO avoids that
      // duplicate transport and retains GPU CAF; explicit GPU mode still
      // exposes portable clutter for qualification and controlled use.
      const bool portableGpuClutter = shouldOfferPortableGpuClutter(
        config.accelerationMode, config.stages.clutter);
      const int64_t clutterBins = int64_t(config.clutterDelayMax) -
        config.clutterDelayMin;
      if (clutterBins <= 0 || uint64_t(clutterBins) > UINT32_MAX)
        throw std::invalid_argument("Multi-illuminator clutter width is invalid");
      // Offer complete lane geometry on every platform. Capability, memory,
      // Precision and runtime qualification decide each stage independently.
      const Acceleration::BackendFactory boundedFactory =
        [budget = residentBudget, laneIndex = qualificationLaneIndex,
          backendFactory = portableBackendFactory,
          temporalReservation = temporalReservationBytes,
          cpiSeconds = config.cpiSeconds, offline = config.offlineReplay](const GpuGeometry& geometry,
            const std::string& device) {
          try {
          if (!budget) throw std::runtime_error("GPU lane has no aggregate reservation");
          GpuProcessOptions options;
          options.offlineTransportTrace = offline;
          options.qualificationLane = laneIndex;
          options.allocationLimitBytes = budget->allocationLimit(laneIndex,
            gpuProcessMappingBytes(geometry), temporalReservation);
          options.startupMs = gpuStartupDeadlineMs(
            cpiSeconds * 1000.0, options.startupMs, offline);
          if (!offline)
            options.frameMs = gpuCpiFrameDeadlineMs(
              cpiSeconds * 1000.0, options.frameMs);
          std::unique_ptr<GpuBackend> worker;
          {
            std::lock_guard<std::mutex> lease(budget->execution);
            if (!gpu_worker_lifetime::replacementAvailable())
              throw std::runtime_error("aggregate-gpu-capacity-exhausted: retired resident worker has not exited");
            worker = backendFactory ? backendFactory(geometry, device) :
              createGpuProcess(geometry, device, options);
          }
          return leaseGpuLane(std::move(worker), budget);
          } catch (const std::exception& error) {
            const std::string reason = error.what();
            if (reason.rfind("aggregate-gpu-capacity-exhausted", 0) != 0 &&
                (reason.find("allocation") != std::string::npos ||
                 reason.find("memory") != std::string::npos ||
                 reason.find("reservation") != std::string::npos))
              throw std::runtime_error("aggregate-gpu-capacity-exhausted: " + reason);
            throw;
          }
        };
      acceleration = std::make_unique<Acceleration>(config.accelerationMode,
        GpuGeometry{shape.get_nfft(), shape.get_n_doppler_bins(),
          shape.get_n_delay_bins(), uint32_t(channels.size()), config.delayMin,
          portableGpuClutter ? samples : 0u,
          portableGpuClutter ? uint32_t(clutterBins) : 0u, config.clutterDelayMin},
        shape.get_n_corr(), definition.outputRateHz,
        shape.get_doppler_middle(), config.accelerationDevice, boundedFactory,
        Acceleration::TimeSource{}, config.observationExecutor);
  }

  void selectCpuStages()
  {
    // Recovery owns the CPI boundary. If the previous worker failed, recreate
    // and numerically requalify it before choosing the borrowed CPU-clutter
    // route; otherwise that safe fallback would never call processClutter()
    // again and the lane could not return to GPU without a process restart.
    if (acceleration) acceleration->beginFrame();
    const bool borrowed = preferBorrowedStages && !residentFrontend &&
      !(acceleration && acceleration->clutterAvailable());
    if (borrowed == borrowedStages) return;
    stages->setBorrowed(borrowed);
    borrowedStages = borrowed;
    directFloatBorrowed = borrowed && !fmReferenceFilter && !atscFullRemodulator &&
      !ofdmConditioner && !fmHdConditioner && !sparseEcaCd &&
      !config.arrayReference && config.surveillanceChannels.size() == 1;
  }

  void clearSlidingEcaState()
  {
    pendingEcaCpi.reset();
    lastSlidingEcaMetrics.reset();
    deviceLeftContext = 0;
    leftHistoryIsDouble = false;
    leftHistoryFloat.clear();
    leftHistoryDouble.clear();
    partialEcaIsDouble = false;
    partialEcaFloat.clear();
    partialEcaDouble.clear();
  }

  void flushPendingEcaCpi(
    const std::vector<const std::complex<float>*>* rightFloat = nullptr,
    const std::vector<const std::complex<double>*>* rightDouble = nullptr,
    std::size_t rightCount = 0)
  {
    if (!pendingEcaCpi) return;
    PendingEcaCpi cpi = std::move(*pendingEcaCpi);
    pendingEcaCpi.reset();

    const auto savedIdentity = liveTemporalIdentity;
    const auto savedGroupDelay = residentPilotGroupDelay;
    struct RestoreGuard {
      std::optional<LiveTemporalIdentity>& id;
      std::optional<double>& gd;
      std::optional<LiveTemporalIdentity> oldId;
      std::optional<double> oldGd;
      ~RestoreGuard() { id = std::move(oldId); gd = oldGd; }
    } restore{liveTemporalIdentity, residentPilotGroupDelay, savedIdentity, savedGroupDelay};

    liveTemporalIdentity = cpi.liveIdentity;
    if (residentConfiguration && residentConfiguration->reference.hasAtscConditioning())
      residentPilotGroupDelay = cpi.groupDelayInputSamples;

    lastSlidingEcaMetrics.reset();
    if (cpi.deviceBacked) {
      if (!residentFrontend || !residentConfiguration || !residentConfiguration->coherent.deviceSource)
        throw std::runtime_error("Device-resident input lost its lane owner");
      inputProcessing.path = "resident_device_wideband";
      clutter::SlidingEcaMetrics gpuMetrics;
      gpuMetrics.applied = true;
      gpuMetrics.numTaps = slidingEca->geometry().numTaps;
      gpuMetrics.fragments = slidingEca->geometry().fragmentCount;
      gpuMetrics.leftContextSamples = deviceLeftContext;
      gpuMetrics.rightContextSamples = std::min<uint32_t>(
        uint32_t(rightCount), slidingEca->geometry().contextSamples);
      deviceLeftContext = std::min<uint32_t>(samples, slidingEca->geometry().contextSamples);
      lastSlidingEcaMetrics = gpuMetrics;
      process_cpi(cpi.firstInputSample,
        [] {},
        [&](resident::Frame f){residentFrontend->beginDevice(f);},
        [](size_t,size_t)->std::complex<double>{throw std::logic_error("Raw lane accessed from host");},
        []{throw std::logic_error("Device-resident frame attempted host fallback");},
        [](IqSampleView)->std::optional<std::complex<double>>{throw std::logic_error("Device-resident pilot accessed from host");});
      return;
    }

    selectCpuStages();
    const uint32_t refCh = config.referenceChannel;
    const std::size_t ctxMax = slidingEca->geometry().contextSamples;
    const std::size_t keepLeft = std::min<std::size_t>(samples, ctxMax);
    const std::size_t effRight = std::min<std::size_t>(rightCount, ctxMax);

    if (atscPilot && !(residentFrontend && residentConfiguration && residentConfiguration->reference.hasAtscConditioning())) {
      const auto qualityStart = CostClock::now();
      if (cpi.isDouble) {
        const auto& ref = cpi.doubleChannels.at(refCh);
        atscPilot->observe(samples,
          [&](std::size_t index) { return ref[index]; },
          cpi.firstInputSample, decimation, cpi.groupDelayInputSamples);
      } else {
        const auto& ref = cpi.floatChannels.at(refCh);
        atscPilot->observe(samples,
          [&](std::size_t index) { return ref[index]; },
          cpi.firstInputSample, decimation, cpi.groupDelayInputSamples);
      }
      inputProcessing.pilotQualityMs += elapsedMs(qualityStart);
    }

    const auto mergeEcaMetrics = [](clutter::SlidingEcaMetrics& agg,
                                    const clutter::SlidingEcaMetrics& m,
                                    std::vector<double>& tapMedians,
                                    double& preLinSum, double& postLinSum,
                                    double& elapsedSum, std::size_t& chCount) {
      if (chCount == 0) agg = m;
      else {
        agg.minTapNorm = std::min(agg.minTapNorm, m.minTapNorm);
        agg.maxTapNorm = std::max(agg.maxTapNorm, m.maxTapNorm);
      }
      tapMedians.push_back(m.medianTapNorm);
      preLinSum += m.preMeanPower;
      postLinSum += m.postMeanPower;
      elapsedSum += m.elapsedMs;
      ++chCount;
    };
    const auto finalizeEcaMetrics = [](clutter::SlidingEcaMetrics& agg,
                                       std::vector<double>& tapMedians,
                                       double preLinSum, double postLinSum,
                                       double elapsedSum, std::size_t chCount) {
      if (chCount <= 1) return;
      std::sort(tapMedians.begin(), tapMedians.end());
      agg.medianTapNorm = tapMedians[tapMedians.size() / 2u];
      agg.elapsedMs = elapsedSum;
      const double preMean = preLinSum / double(chCount);
      const double postMean = std::max(0.0, postLinSum) / double(chCount);
      agg.preMeanPower = preMean;
      agg.postMeanPower = postMean;
      if (std::isfinite(preMean) && preMean > 1e-30 && std::isfinite(postMean)) {
        agg.prePowerDb = 10.0 * std::log10(preMean);
        agg.postPowerDb = 10.0 * std::log10(std::max(1e-30, postMean));
        agg.reductionDb = std::min(120.0, 10.0 * std::log10(preMean / std::max(postMean, preMean * 1e-12)));
      } else {
        agg.prePowerDb = 0.0;
        agg.postPowerDb = 0.0;
        agg.reductionDb = 0.0;
      }
    };
    auto* exec = &stages->executor();
    if (!cpi.isDouble && (directFloatBorrowed || residentFrontend)) {
      const auto ecaStart = CostClock::now();
      const std::size_t leftCount = (!leftHistoryIsDouble && leftHistoryFloat.size() == ownedChannels.size()) ?
        leftHistoryFloat.at(refCh).size() : 0;
      const auto* leftRef = leftCount ? leftHistoryFloat[refCh].data() : nullptr;
      std::vector<std::complex<float>> rightRefTmp;
      const std::complex<float>* rightRef = nullptr;
      if (effRight) {
        if (rightFloat) rightRef = rightFloat->at(refCh);
        else if (rightDouble) {
          rightRefTmp.resize(effRight);
          for (std::size_t i = 0; i < effRight; ++i)
            rightRefTmp[i] = std::complex<float>(rightDouble->at(refCh)[i]);
          rightRef = rightRefTmp.data();
        }
      }

      auto cleaned = std::make_shared<std::vector<std::vector<std::complex<float>>>>(ownedChannels.size());
      clutter::SlidingEcaMetrics aggMetrics{};
      std::vector<double> tapMedians;
      tapMedians.reserve(config.surveillanceChannels.size());
      double preLinSum = 0.0, postLinSum = 0.0, elapsedSum = 0.0;
      std::size_t chCount = 0;
      for (const uint32_t survCh : config.surveillanceChannels) {
        (*cleaned)[survCh].resize(samples);
        const auto* leftSurv = leftCount ? leftHistoryFloat[survCh].data() : nullptr;
        std::vector<std::complex<float>> rightSurvTmp;
        const std::complex<float>* rightSurv = nullptr;
        if (effRight) {
          if (rightFloat) rightSurv = rightFloat->at(survCh);
          else if (rightDouble) {
            rightSurvTmp.resize(effRight);
            for (std::size_t i = 0; i < effRight; ++i)
              rightSurvTmp[i] = std::complex<float>(rightDouble->at(survCh)[i]);
            rightSurv = rightSurvTmp.data();
          }
        }
        mergeEcaMetrics(aggMetrics, slidingEca->cancel(
          leftRef, leftCount, cpi.floatChannels[refCh].data(),
          rightRef, rightRef ? effRight : 0,
          leftSurv, cpi.floatChannels[survCh].data(), rightSurv,
          (*cleaned)[survCh].data(), exec),
          tapMedians, preLinSum, postLinSum, elapsedSum, chCount);
      }
      finalizeEcaMetrics(aggMetrics, tapMedians, preLinSum, postLinSum, elapsedSum, chCount);
      inputProcessing.slidingEcaMs += elapsedMs(ecaStart);
      lastSlidingEcaMetrics = aggMetrics;

      // Retain ORIGINAL unmodified tail as left history for the next CPI, then
      // transfer ownership of the untouched raw reference without copying.
      leftHistoryIsDouble = false;
      leftHistoryDouble.clear();
      leftHistoryFloat.resize(ownedChannels.size());
      for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
        leftHistoryFloat[ch].assign(
          cpi.floatChannels[ch].end() - std::ptrdiff_t(keepLeft),
          cpi.floatChannels[ch].end());
      }
      (*cleaned)[refCh] = std::move(cpi.floatChannels[refCh]); // Zero-copy untouched raw reference.

      iq::CoherentSamples cleanedSamples;
      cleanedSamples.firstInputSample = cpi.firstInputSample;
      cleanedSamples.hasFirstInputSample = true;
      cleanedSamples.inputSamplesPerOutput = decimation;
      cleanedSamples.groupDelayInputSamples = cpi.groupDelayInputSamples;
      iq::BorrowedSamples::FloatChannels views;
      views.reserve(cleaned->size());
      for (const auto& ch : *cleaned) views.push_back({ch.data(), ch.size()});
      cleanedSamples.borrowed = iq::BorrowedSamples{cleaned, std::move(views)};

      if (directFloatBorrowed) {
        process_float_cpi(cleanedSamples, 0, cpi.firstInputSample);
      } else {
        process_resident_borrowed_cpi(cleanedSamples, 0, cpi.firstInputSample);
      }
      return;
    }

    // Double-precision path (including ATSC full remodulation and non-borrowed CPU).
    const auto ecaStart = CostClock::now();
    std::vector<std::vector<std::complex<double>>> cpiDouble(ownedChannels.size());
    if (cpi.isDouble) {
      cpiDouble = std::move(cpi.doubleChannels);
    } else {
      for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
        cpiDouble[ch].resize(samples);
        for (std::size_t i = 0; i < samples; ++i)
          cpiDouble[ch][i] = std::complex<double>(cpi.floatChannels[ch][i]);
      }
    }

    std::size_t leftCount = 0;
    std::vector<std::vector<std::complex<double>>> leftDoubleTmp;
    const std::vector<std::vector<std::complex<double>>>* leftSource = nullptr;
    if (leftHistoryIsDouble && leftHistoryDouble.size() == ownedChannels.size()) {
      leftCount = leftHistoryDouble[refCh].size();
      leftSource = &leftHistoryDouble;
    } else if (!leftHistoryIsDouble && leftHistoryFloat.size() == ownedChannels.size()) {
      leftCount = leftHistoryFloat[refCh].size();
      leftDoubleTmp.resize(ownedChannels.size());
      for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
        leftDoubleTmp[ch].resize(leftCount);
        for (std::size_t i = 0; i < leftCount; ++i)
          leftDoubleTmp[ch][i] = std::complex<double>(leftHistoryFloat[ch][i]);
      }
      leftSource = &leftDoubleTmp;
    }

    std::vector<std::complex<double>> rightRefTmp;
    const std::complex<double>* rightRef = nullptr;
    if (effRight) {
      if (rightDouble) rightRef = rightDouble->at(refCh);
      else if (rightFloat) {
        rightRefTmp.resize(effRight);
        for (std::size_t i = 0; i < effRight; ++i)
          rightRefTmp[i] = std::complex<double>(rightFloat->at(refCh)[i]);
        rightRef = rightRefTmp.data();
      }
    }

    // Copy raw reference bit-for-bit into ownedChannels[refCh].
    {
      auto& refDest = ownedChannels[refCh]->resize_contiguous_for_write(samples);
      std::copy(cpiDouble[refCh].begin(), cpiDouble[refCh].end(), refDest.begin());
    }
    clutter::SlidingEcaMetrics aggMetrics{};
    std::vector<double> tapMedians;
    tapMedians.reserve(config.surveillanceChannels.size());
    double preLinSum = 0.0, postLinSum = 0.0, elapsedSum = 0.0;
    std::size_t chCount = 0;
    for (const uint32_t survCh : config.surveillanceChannels) {
      auto& survDest = ownedChannels[survCh]->resize_contiguous_for_write(samples);
      const auto* leftRefPtr = leftCount ? (*leftSource)[refCh].data() : nullptr;
      const auto* leftSurvPtr = leftCount ? (*leftSource)[survCh].data() : nullptr;
      std::vector<std::complex<double>> rightSurvTmp;
      const std::complex<double>* rightSurv = nullptr;
      if (effRight) {
        if (rightDouble) rightSurv = rightDouble->at(survCh);
        else if (rightFloat) {
          rightSurvTmp.resize(effRight);
          for (std::size_t i = 0; i < effRight; ++i)
            rightSurvTmp[i] = std::complex<double>(rightFloat->at(survCh)[i]);
          rightSurv = rightSurvTmp.data();
        }
      }
      mergeEcaMetrics(aggMetrics, slidingEca->cancel(
        leftRefPtr, leftCount, cpiDouble[refCh].data(),
        rightRef, rightRef ? effRight : 0,
        leftSurvPtr, cpiDouble[survCh].data(), rightSurv,
        survDest.data(), exec),
        tapMedians, preLinSum, postLinSum, elapsedSum, chCount);
    }
    finalizeEcaMetrics(aggMetrics, tapMedians, preLinSum, postLinSum, elapsedSum, chCount);
    // Copy any remaining non-reference, non-surveillance channels unchanged.
    for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
      if (ch == refCh) continue;
      if (std::find(config.surveillanceChannels.begin(), config.surveillanceChannels.end(), uint32_t(ch)) !=
          config.surveillanceChannels.end()) continue;
      auto& dest = ownedChannels[ch]->resize_contiguous_for_write(samples);
      std::copy(cpiDouble[ch].begin(), cpiDouble[ch].end(), dest.begin());
    }
    inputProcessing.slidingEcaMs += elapsedMs(ecaStart);
    inputProcessing.path = cpi.isDouble ? "contiguous_double" : "sliding_eca_contiguous_double";
    lastSlidingEcaMetrics = aggMetrics;

    // Retain ORIGINAL unmodified tail as left history for the next CPI.
    leftHistoryIsDouble = true;
    leftHistoryFloat.clear();
    leftHistoryDouble.resize(ownedChannels.size());
    for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
      leftHistoryDouble[ch].assign(
        cpiDouble[ch].end() - std::ptrdiff_t(keepLeft),
        cpiDouble[ch].end());
    }

    process_loaded_cpi(cpi.firstInputSample);
  }

  void clear(const char* reason = "explicit_reset", bool retainProducts = false)
  {
    waitPriorFinalize();
    const bool flushEca = retainProducts && reason &&
      (std::strcmp(reason, "input_discontinuity") == 0 ||
       std::strcmp(reason, "capture_identity_changed") == 0);
    if (flushEca && pendingEcaCpi) {
      flushPendingEcaCpi();
      collectPending();
    } else {
      pendingEcaCpi.reset();
      if (retainProducts) collectPending();
      else discardPending();
    }
    clearSlidingEcaState();
    pendingCount = 0;
    positioned = false;
    pendingFirstInputSample = 0;
    resetAdaptiveState(reason);
  }

  void resetAdaptiveState(const char* reason = "clutter_reference_rejected")
  {
    // Product history and deferred tracker state belong exclusively to the
    // prior finalize/product task until completion.
    waitPriorFinalize();
    collectPending();
    if (residentFrontend) {
      resident::LaneBudget::ExclusiveLease lease(*residentBudget);
      residentFrontend->resetInput();residentSourceOffset.reset();residentPilotGroupDelay.reset();
    }
    residentReferenceWeights.clear();
    residentWhiteningScales.fill(1.0);
    residentWhiteningValid = false;
    stages->resetReference();
    if (atscPilot) atscPilot->reset();
    if (atscPilotProjector) atscPilotProjector->reset();
    if (atscFullRemodulator) atscFullRemodulator->reset();
    atscPilotProjectionMetrics.reset();
    atscRemodulationMetrics.reset();
    ofdmConditionerMetrics.reset();
    fmHdConditionerMetrics.reset();
    lastSparseEcaCdMetrics.reset();
    clutterRefGuard.reset();
    lastClutterGuardUsedRaw = false;
    lastClutterDeltaCcrDb.reset();
    residentClutterGuardUsedRaw = false;
    residentClutterGuardDeltaCcrDb.reset();
    residentFmHd = {};
    lastPreClutterMeanPower = 0.0;
    preCafRfiMonitor.reset();
    if (residentConsumed > residentEvidenceConsumed) {
      residentEvidenceConsumed = residentConsumed;
      products->advanceSingleCpiEvidence();
    }
    products->reset(reason);
    if (++processingEpoch == 0) processingEpoch = 1;
    inputProcessing = {};
    collectStorageMetrics();
    inputProcessing = {};
  }

  void collectStorageMetrics()
  {
    const auto collect = [&](IqData& channel) {
      const auto costs = channel.take_storage_metrics();
      inputProcessing.contiguousAllocations += costs.allocations;
      inputProcessing.dequeMaterializations += costs.materializations;
      inputProcessing.materializedSamples += costs.materializedSamples;
      inputProcessing.materializationMs += costs.materializationMs;
    };
    for (auto& channel : ownedChannels) collect(*channel);
    collect(reference); collect(conditionedReference); collect(projectedReference);
  }

  void resetTracker() { waitPriorFinalize(); collectPending(); products->resetTracker(); }

  std::vector<CompletedProduct> consume(
    const iq::CoherentSamples& input)
  {
    profileActive=streamProfile.enabled();profileStages={};
    stream_profile::WorkRecord profileRecord;
    if(profileActive){profileRecord.sequence=++profileSequence;
      profileRecord.first=input.firstInputSample;profileRecord.identity=definition.frequencyHz;
      profileRecord.begin=stream_profile::Activity::capture(true);
      profileRecord.time.fill(stream_profile::Clock::now());}
    input.validateStorage();
    // Preserve FP64 ingress through the host/reference owners. Each backend's
    // existing numerical qualification and precision guard admits its stage;
    // unsupported clutter must not disable independently qualified GPU CAF.
    if (input.channelCount() != ownedChannels.size() ||
        input.inputSamplesPerOutput != decimation)
      throw std::invalid_argument("Channelized illuminator topology changed");
    if (!input.channelCount()) return {};
    const auto channelSize = [](const auto& view) { return view.size(); };
    if(bool(input.deviceRange)!=bool(config.sharedCaptureSource)||
       (input.deviceRange&&(input.deviceRange->owner.get()!=config.sharedCaptureSource.get()||
        input.deviceRange->lane!=qualificationLaneIndex||input.deviceRange->epoch==UINT64_MAX||
        (config.fixedPublicationSourceEpoch&&input.deviceRange->epoch!=*config.fixedPublicationSourceEpoch))))
      throw std::invalid_argument("Device-resident signal source identity mismatch");
    const std::size_t count = input.deviceRange?input.deviceRange->count:input.visitChannel(0, channelSize);
    for (std::size_t channel=0;channel<input.channelCount();++channel)
      if (!input.deviceRange && input.visitChannel(channel, channelSize) != count)
        throw std::invalid_argument("Channelized illuminator channels are unpaired");
    if (!count) {
      auto result = std::move(readyProducts);
      readyProducts.clear();
      return result;
    }
    if (!input.hasFirstInputSample)
      throw std::invalid_argument("Channelized illuminator has no sample position");
    if (count > (std::numeric_limits<uint64_t>::max() - input.firstInputSample) / decimation)
      throw std::overflow_error("Canonical input sample interval overflow");
    if (positioned)
    {
      if (pendingCount > (std::numeric_limits<uint64_t>::max() -
          pendingFirstInputSample) / uint64_t(decimation))
        throw std::overflow_error("Multi-illuminator sample position overflow");
      const uint64_t expected = pendingFirstInputSample +
        pendingCount * uint64_t(decimation);
      if (input.firstInputSample != expected)
      {
        // The channelizer has already discarded its pre-gap FIR history.  Do
        // the same for clutter, tracker, and partial-CPI state so no adaptive
        // evidence crosses a missing-sample boundary.
        clear("input_discontinuity", true);
        pendingFirstInputSample = input.firstInputSample;
        positioned = true;
      }
    }
    else
    {
      pendingFirstInputSample = input.firstInputSample;
      positioned = true;
    }
    std::size_t offset = 0;
    while (offset < count)
    {
      // A rejected stage changes ownership only before a fresh CPI, never
      // between clutter cancellation and its matching ambiguity operation.
      selectCpuStages();
      const std::size_t observed = std::min<std::size_t>(
        samples - pendingCount, count - offset);
      if(residentConfiguration && residentConfiguration->reference.hasAtscConditioning()){
        if(!std::isfinite(input.groupDelayInputSamples)||input.groupDelayInputSamples<0||
           (pendingCount&&residentPilotGroupDelay!=input.groupDelayInputSamples))
          throw std::invalid_argument("ATSC pilot group delay changed within a CPI");
        residentPilotGroupDelay=input.groupDelayInputSamples;
      }
      if(input.deviceRange){
        if(!residentFrontend||!residentConfiguration||!residentConfiguration->coherent.deviceSource){
          if(residentCapacityIsolated)
            throw resident::CapacityRejected("Resident lane isolated after capacity rejection");
          throw std::runtime_error("Device-resident input lost its lane owner");
        }
        if(!residentSourceOffset)residentSourceOffset=input.firstInputSample-input.deviceRange->rawFirst;
        pendingCount+=observed;offset+=observed;
        if(pendingCount==samples){
          if(slidingEca){
            if(pendingEcaCpi)flushPendingEcaCpi(nullptr, nullptr, samples);
            PendingEcaCpi next;
            next.firstInputSample=pendingFirstInputSample;
            next.groupDelayInputSamples=input.groupDelayInputSamples;
            next.liveIdentity=liveTemporalIdentity;
            next.deviceBacked=true;
            pendingEcaCpi=std::move(next);
          }else{
            inputProcessing.path="resident_device_wideband";
            process_cpi(pendingFirstInputSample,
              [] {},
              [&](resident::Frame f){residentFrontend->beginDevice(f);},
              [](size_t,size_t)->std::complex<double>{throw std::logic_error("Raw lane accessed from host");},
              []{throw std::logic_error("Device-resident frame attempted host fallback");},
              [](IqSampleView)->std::optional<std::complex<double>>{throw std::logic_error("Device-resident pilot accessed from host");});
          }
          pendingFirstInputSample+=uint64_t(samples)*decimation;pendingCount=0;
        }
        continue;
      }
      if (slidingEca)
      {
        const auto submitHostCpi = [&](PendingEcaCpi next) {
          const std::size_t ctxMax = slidingEca->geometry().contextSamples;
          const std::size_t rightCount = std::min<std::size_t>(samples, ctxMax);
          if (pendingEcaCpi) {
            if (next.isDouble) {
              std::vector<const std::complex<double>*> rightPtrs(ownedChannels.size());
              for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch)
                rightPtrs[ch] = next.doubleChannels[ch].data();
              flushPendingEcaCpi(nullptr, &rightPtrs, rightCount);
            } else {
              std::vector<const std::complex<float>*> rightPtrs(ownedChannels.size());
              for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch)
                rightPtrs[ch] = next.floatChannels[ch].data();
              flushPendingEcaCpi(&rightPtrs, nullptr, rightCount);
            }
          }
          pendingEcaCpi = std::move(next);
          pendingFirstInputSample += static_cast<uint64_t>(samples) * decimation;
        };
        if (pendingCount == 0 && count - offset >= samples) {
          PendingEcaCpi next;
          next.firstInputSample = pendingFirstInputSample;
          next.groupDelayInputSamples = input.groupDelayInputSamples;
          next.liveIdentity = liveTemporalIdentity;
          next.isDouble = input.isDouble();
          if (next.isDouble) {
            next.doubleChannels.resize(ownedChannels.size());
            for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
              next.doubleChannels[ch].resize(samples);
              input.copyChannelTo(ch, next.doubleChannels[ch].data(), samples, offset);
            }
          } else {
            next.floatChannels.resize(ownedChannels.size());
            for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
              const auto view = input.channel(ch);
              next.floatChannels[ch].assign(view.begin() + std::ptrdiff_t(offset),
                view.begin() + std::ptrdiff_t(offset + samples));
            }
          }
          submitHostCpi(std::move(next));
          offset += samples;
          continue;
        }
        const std::size_t copied = std::min<std::size_t>(samples - pendingCount, count - offset);
        if (pendingCount == 0) {
          partialEcaIsDouble = input.isDouble();
          partialEcaFloat.clear();
          partialEcaDouble.clear();
          if (partialEcaIsDouble) {
            partialEcaDouble.assign(ownedChannels.size(), std::vector<std::complex<double>>(samples));
          } else {
            partialEcaFloat.assign(ownedChannels.size(), std::vector<std::complex<float>>(samples));
          }
        } else if (!partialEcaIsDouble && input.isDouble()) {
          // Promote partial float accumulator to double if a double chunk arrives mid-CPI.
          partialEcaDouble.assign(ownedChannels.size(), std::vector<std::complex<double>>(samples));
          for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch)
            for (std::size_t i = 0; i < pendingCount; ++i)
              partialEcaDouble[ch][i] = std::complex<double>(partialEcaFloat[ch][i]);
          partialEcaFloat.clear();
          partialEcaIsDouble = true;
        }
        if (partialEcaIsDouble) {
          for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch)
            input.copyChannelTo(ch, partialEcaDouble[ch].data() + pendingCount, copied, offset);
        } else {
          for (std::size_t ch = 0; ch < ownedChannels.size(); ++ch) {
            const auto view = input.channel(ch);
            std::copy_n(view.begin() + std::ptrdiff_t(offset), copied,
              partialEcaFloat[ch].begin() + std::ptrdiff_t(pendingCount));
          }
        }
        pendingCount += copied;
        offset += copied;
        if (pendingCount == samples) {
          PendingEcaCpi next;
          next.firstInputSample = pendingFirstInputSample;
          next.groupDelayInputSamples = input.groupDelayInputSamples;
          next.liveIdentity = liveTemporalIdentity;
          next.isDouble = partialEcaIsDouble;
          if (partialEcaIsDouble) next.doubleChannels = std::move(partialEcaDouble);
          else next.floatChannels = std::move(partialEcaFloat);
          partialEcaDouble.clear();
          partialEcaFloat.clear();
          submitHostCpi(std::move(next));
          pendingCount = 0;
        }
        continue;
      }
      if (atscPilot && !(residentFrontend && residentConfiguration && residentConfiguration->reference.hasAtscConditioning()))
      {
        const auto qualityStart = CostClock::now();
        input.visitChannel(config.referenceChannel, [&](const auto& channel) {
          atscPilot->observe(observed,
            [&](std::size_t index) { return channel[offset + index]; },
            pendingFirstInputSample + uint64_t(pendingCount) * decimation,
            decimation, input.groupDelayInputSamples);
        });
        inputProcessing.pilotQualityMs += elapsedMs(qualityStart);
      }
      // Normal live capture produces an exact CPI per lane. Load that block
      // straight into the retained DSP buffers instead of first widening it
      // into the partial-CPI accumulator and then copying it a second time.
      if (pendingCount == 0 && count - offset >= samples)
      {
        if (directFloatBorrowed && !input.isDouble())
        {
          process_float_cpi(input, offset, pendingFirstInputSample);
          pendingFirstInputSample += uint64_t(samples) * decimation;
          offset += samples;
          continue;
        }
        if (residentFrontend && input.borrowed)
        {
          process_resident_borrowed_cpi(input, offset,
            pendingFirstInputSample);
          pendingFirstInputSample += uint64_t(samples) * decimation;
          offset += samples;
          continue;
        }
        const auto ingestionStart = CostClock::now();
        inputProcessing.path = "contiguous_double";
        for (std::size_t channel = 0; channel < ownedChannels.size(); ++channel)
        {
          auto& destination = ownedChannels[channel]->resize_contiguous_for_write(samples);
          input.copyChannelTo(channel, destination.data(), samples, offset);
        }
        if (input.isDouble()) inputProcessing.copiedSamples += uint64_t(samples) * ownedChannels.size();
        else inputProcessing.widenedSamples += uint64_t(samples) * ownedChannels.size();
        inputProcessing.contiguousSamples += uint64_t(samples) * ownedChannels.size();
        inputProcessing.ingestionMs += elapsedMs(ingestionStart);
        process_loaded_cpi(pendingFirstInputSample);
        pendingFirstInputSample += uint64_t(samples) * decimation;
        offset += samples;
        continue;
      }
      const std::size_t copied = std::min<std::size_t>(
        samples - pendingCount, count - offset);
      const auto ingestionStart = CostClock::now();
      inputProcessing.path = "partial_contiguous_double";
      for (std::size_t channel = 0; channel < ownedChannels.size(); ++channel)
      {
        auto& destination = ownedChannels[channel]->resize_contiguous_for_write(samples);
        input.copyChannelTo(channel, destination.data() + pendingCount, copied, offset);
      }
      if (input.isDouble()) inputProcessing.copiedSamples += uint64_t(copied) * ownedChannels.size();
      else inputProcessing.widenedSamples += uint64_t(copied) * ownedChannels.size();
      inputProcessing.contiguousSamples += uint64_t(copied) * ownedChannels.size();
      inputProcessing.ingestionMs += elapsedMs(ingestionStart);
      pendingCount += copied;
      offset += copied;
      if (pendingCount == samples)
      {
        process_loaded_cpi(pendingFirstInputSample);
        pendingFirstInputSample += uint64_t(samples) * decimation;
        pendingCount = 0;
      }
    }
    if(profileActive){profileRecord.time[1]=profileRecord.time[2]=profileRecord.time[3]=stream_profile::Clock::now();
      profileRecord.stages=profileStages;streamProfile.record(profileRecord);}
    profileActive=false;
    auto result = std::move(readyProducts);
    readyProducts.clear();
    return result;
  }

  qualification_observer::Frame qualificationFrame(uint64_t first) const
  {
    qualification_observer::Frame f;
    f.resolvedProductPlan=products->planIdentity();
    if (definition.frontendPlan) f.resolvedFrontendPlan = definition.frontendPlan->identity();
    f.lane=definition.id;f.sequence=qualificationSequence;
    f.captureEpoch=liveTemporalIdentity?liveTemporalIdentity->captureEpoch:0;
    f.samplePositionAvailable=liveTemporalIdentity&&liveTemporalIdentity->samplePositionAvailable;
    f.captureFirst=first;f.captureEnd=first+uint64_t(samples)*decimation;
    f.inputSampleInterval=std::array<uint64_t,2>{f.captureFirst,f.captureEnd};
    if(liveTemporalIdentity&&liveTemporalIdentity->captureSamples){
      const auto& capture=*liveTemporalIdentity->captureSamples;
      if(capture[1]<=capture[0]||capture[1]-capture[0]!=uint64_t(samples)*decimation||
          capture[0]>first||first-capture[0]>=decimation)
        throw std::invalid_argument("Qualification CPI lacks matching raw capture and canonical input intervals");
      f.captureFirst=capture[0];f.captureEnd=capture[1];
    }
    f.frequencyHz=definition.frequencyHz;f.sampleRateHz=definition.outputRateHz;
    f.inputSamplesPerOutput=decimation;f.channelIds=config.surveillanceChannels;
    f.referenceChannelIds=config.arrayReference?config.referenceChannels:std::vector<uint32_t>{config.referenceChannel};
    if(liveTemporalIdentity)f.actualGainDb=liveTemporalIdentity->inputGainDb;
    f.backend=residentFrontend?"vulkan-resident":acceleration?acceleration->status().active:"cpu";
    f.device=residentFrontend?residentStatus.device:acceleration?acceleration->status().device:"";
    f.productBackend=residentFrontend&&residentFrontend->config().detector.enabled?"vulkan-resident":"cpu";
    f.fusionMode=config.advanced.surveillanceFusionMode;f.integrationCpis=config.advanced.detectorIntegrationCpis;
    if(config.coherentFusion){f.beamCount=config.coherentFusion->beams;f.positionsM=config.coherentFusion->positionsM;
      f.directPathAzimuthRad=config.coherentFusion->directPathAzimuthRad;f.directPathNullDb=config.coherentFusion->directPathNullDb;}
    f.referenceAnalysisSamples=config.reference.analysisSamples;f.referenceAnalysisInterval=config.reference.analysisInterval;
    f.referencePowerIterations=config.reference.powerIterations;f.referenceSmoothing=config.reference.covarianceSmoothing;
    f.referenceLoading=config.reference.diagonalLoading;
    f.detectionManifoldFile=definition.detectionManifoldFile.empty()?config.detectionManifoldFile:definition.detectionManifoldFile;
    f.bearingManifoldFile=definition.bearingManifoldFile.empty()?config.bearingManifoldFile:definition.bearingManifoldFile;
    return f;
  }

  NativeCafIdentity nativeCafIdentity(uint64_t first) const
  {
    NativeCafIdentity result;
    result.illuminatorId = definition.id;
    result.publicationSequence = liveTemporalIdentity ? liveTemporalIdentity->publicationSequence : 0;
    // Executed implementation, not requested acceleration or receiver name.
    if (residentExecuted) result.processingBackendIdentity = "canonical-caf-v1:vulkan-resident:" + residentStatus.device;
    else {
      const bool ambiguityGpu = acceleration && acceleration->ambiguityGpuExecuted();
      result.processingBackendIdentity = "canonical-caf-v1:reference=cpu:clutter=" +
        (clutterGpuExecuted ? acceleration->clutterStatus().gpuExecutionBackend + ':' + acceleration->clutterStatus().device : std::string("cpu")) +
        ":ambiguity=" + (ambiguityGpu ? acceleration->status().gpuExecutionBackend + ':' + acceleration->status().device : std::string("cpu"));
    }
    result.resolvedProductPlan = products->planIdentity();
    if (definition.frontendPlan) result.resolvedFrontendPlan = definition.frontendPlan->identity();
    result.frequencyHz = definition.frequencyHz; result.sampleRateHz = definition.outputRateHz;
    result.occupiedBandwidthHz = definition.occupiedBandwidthHz;
    result.samples = samples; result.correlationSamples = ownedAmbiguity.front()->get_n_corr();
    result.localDftPhaseOriginTwiceSamples =
      uint64_t(ownedAmbiguity.front()->get_n_doppler_bins() - 1) * result.correlationSamples;
    result.firstInputSample = first; result.endInputSample = first + uint64_t(samples - 1) * decimation;
    result.inputSamplesPerOutput = decimation;
    result.channelIds = config.surveillanceChannels;
    result.referenceChannelIds = config.arrayReference ? config.referenceChannels : std::vector<uint32_t>{config.referenceChannel};
    result.arrayReference = config.arrayReference;
    result.captureSampleRateHz = captureRate;
    if (liveTemporalIdentity) {
      result.liveAcquisition = liveTemporalIdentity->liveAcquisition;
      result.captureEpoch = liveTemporalIdentity->captureEpoch;
      result.samplePositionAvailable = liveTemporalIdentity->samplePositionAvailable;
      if (liveTemporalIdentity->captureSamples) {
        result.captureFirstSample = (*liveTemporalIdentity->captureSamples)[0];
        result.captureEndSample = (*liveTemporalIdentity->captureSamples)[1];
      } else {
        result.captureFirstSample = first; result.captureEndSample = first + uint64_t(samples) * decimation;
      }
    }
    result.referenceConditioningBandwidthHz = resolveReferenceSpectrumBandwidth(config.referenceSpectrumBandwidthHz, definition.outputRateHz);
    result.integrationMotionBins = products->config().integrationMotion;
    result.integrationBeamTolerance = products->config().beamTolerance;
    result.beamCount = config.coherentFusion ? config.coherentFusion->beams : 0;
    // Measured against the exact conditioned CAF reference and untouched raw
    // anchor, before clutter commits. Availability/quality remain per-CPI.
    result.directPathPilot = directPathPilot;
    result.pilotAnchorChannel = config.arrayReference ?
      config.surveillanceChannels.front() : config.referenceChannel;
    std::ostringstream conditioning;
    conditioning.imbue(std::locale::classic()); conditioning << std::setprecision(17);
    conditioning << "canonical-reference-v1:" << config.arrayReference << ':' << definition.standard.size() << ':' << definition.standard
      << ':' << definition.atscReferenceMode.size() << ':' << definition.atscReferenceMode << ':'
      << bool((atscRemodulationMetrics && atscRemodulationMetrics->applied) ||
              (atscPilotProjectionMetrics && atscPilotProjectionMetrics->applied) ||
              (residentExecuted && residentAtscReceipt && residentAtscReceipt->projection.applied))
      << ':' << bool(fmReferenceFilter) << ':' << result.referenceConditioningBandwidthHz;
    if (config.arrayReference) conditioning << ':' << config.reference.analysisSamples << ':' << config.reference.analysisInterval
      << ':' << config.reference.powerIterations << ':' << config.reference.covarianceSmoothing << ':' << config.reference.diagonalLoading;
    for (const auto channel : result.referenceChannelIds) conditioning << ':' << channel;
    const bool staticRawClutter = config.atscRemodClutterUseRaw ||
      config.atscRemodClutterReference == "raw";
    const bool autoClutterGuard = !staticRawClutter &&
      config.atscRemodClutterReference == "auto";
    const bool effectiveClutRaw = residentExecuted
      ? (residentConfiguration &&
         (residentConfiguration->reference.atscRemodClutterUseRaw ||
          (residentConfiguration->reference.atscRemodClutterAuto &&
           residentClutterGuardUsedRaw)))
      : lastClutterGuardUsedRaw;
    if (effectiveClutRaw || config.atscRemodClutterUseRaw ||
        config.atscRemodCafUseRaw || autoClutterGuard || staticRawClutter)
      conditioning << ":clutRaw=" << effectiveClutRaw
                   << ":cafRaw=" << config.atscRemodCafUseRaw;
    if (config.atscRemodBlankSyncs || config.atscRemodWhiten)
      conditioning << ":blankSyncs=" << config.atscRemodBlankSyncs
                   << ":whiten=" << config.atscRemodWhiten
                   << ":whitenReg=" << config.atscRemodWhiteningReg;
    if (ofdmConditioner)
      conditioning << ":ofdm=1:ofdmEcaEq=" << config.ofdmReference.equalizeReferenceForEca
                   << ":ofdmBoost=" << config.ofdmReference.maxSpectralBoostDb;
    if (fmHdConditioner)
      conditioning << ":fmHd=1:hd=" << config.fmHdReference.hdEnabled
                   << ":fmHdEca=" << config.fmHdReference.remodulateReferenceForEca
                   << ":fmHdBoost=" << config.fmHdReference.maxHdBoostDb;
    result.referenceConditioningIdentity = conditioning.str();
    result.referenceGaugeIdentity = "normalized-direct-path-correlation-v1:" + std::to_string(*result.pilotAnchorChannel) + ':' + result.referenceConditioningIdentity;
    if (coherentFusion)
      result.referenceGaugeIdentity += ":selected-beam-physical-anchor-v2";
    return result;
  }

  bool process_loaded_dsp(bool preserveSurveillance = false)
  {
    selectCpuStages();
    IqData* selectedReference = &reference;
    if (config.arrayReference)
      stages->reference().process_into(referenceChannels, reference);
    else
      selectedReference = ownedChannels[config.referenceChannel].get();
    directPathPilot.reset();
    if (referenceSpectrumAnalyser) {
      referenceSpectrumAnalyser->process(selectedReference);
      referenceSpectrum = selectedReference->to_json(publicationTimestamp(pendingFirstInputSample));
    }
    if (fmReferenceFilter)
    {
      fmReferenceFilter->process(*selectedReference, conditionedReference);
      selectedReference = &conditionedReference;
    }
    IqData* rawReference = selectedReference;
    const bool staticRawClutter = config.atscRemodClutterUseRaw ||
      config.atscRemodClutterReference == "raw";
    const bool autoClutterGuard = !staticRawClutter &&
      config.atscRemodClutterReference == "auto";
    lastClutterGuardUsedRaw = false;
    bool useRawClutter = false;
    bool remodApplied = false;
    bool ofdmApplied = false;
    bool fmHdApplied = false;
    if (atscFullRemodulator)
    {
      const auto remodStart = CostClock::now();
      atscRemodulationMetrics = atscFullRemodulator->process(
        rawReference->sample_view(),
        conditionedReference.resize_contiguous_for_write(samples),
        projectedReference.resize_contiguous_for_write(samples));
      inputProcessing.pilotProjectionMs += elapsedMs(remodStart);
      if (atscRemodulationMetrics->applied)
      {
        remodApplied = true;
        useRawClutter = staticRawClutter ||
          (autoClutterGuard && clutterRefGuard.useRawForCurrentCpi());
        lastClutterGuardUsedRaw = useRawClutter;
        selectedReference = useRawClutter ? rawReference : &conditionedReference;
      }
    }
    if (!remodApplied && ofdmConditioner)
    {
      const auto ofdmStart = CostClock::now();
      const auto rawView = rawReference->sample_view();
      ofdmInputScratch.assign(rawView.begin(), rawView.end());
      auto& ecaOut = conditionedReference.resize_contiguous_for_write(samples);
      auto& cafOut = projectedReference.resize_contiguous_for_write(samples);
      ofdmConditionerMetrics = ofdmConditioner->process(ofdmInputScratch, ecaOut, cafOut);
      inputProcessing.pilotProjectionMs += elapsedMs(ofdmStart);
      if (ofdmConditionerMetrics->applied)
      {
        ofdmApplied = true;
        selectedReference = config.ofdmReference.equalizeReferenceForEca
          ? &conditionedReference
          : rawReference;
      }
    }
    if (!remodApplied && !ofdmApplied && fmHdConditioner)
    {
      const auto fmHdStart = CostClock::now();
      const auto rawView = rawReference->sample_view();
      ofdmInputScratch.assign(rawView.begin(), rawView.end());
      auto& ecaOut = conditionedReference.resize_contiguous_for_write(samples);
      auto& cafOut = projectedReference.resize_contiguous_for_write(samples);
      fmHdConditionerMetrics = fmHdConditioner->process(ofdmInputScratch, ecaOut, cafOut);
      inputProcessing.pilotProjectionMs += elapsedMs(fmHdStart);
      if (fmHdConditionerMetrics->applied)
      {
        fmHdApplied = true;
        selectedReference = config.fmHdReference.remodulateReferenceForEca
          ? &conditionedReference
          : rawReference;
      }
    }
    IqData* ambiguityReference = remodApplied
      ? (config.atscRemodCafUseRaw ? rawReference : &projectedReference)
      : ((ofdmApplied || fmHdApplied) ? &projectedReference : selectedReference);
    const auto prepareAmbiguityReference = [&]() -> IqData* {
      if (!remodApplied && !ofdmApplied && !fmHdApplied && atscPilot && atscPilotProjector)
      {
        const auto projectionStart = CostClock::now();
        const auto& pilot = atscPilot->metrics();
        // Clutter's worker already owns its input copy. Read unchanged host IQ
        // while it runs; projection still precedes every host clutter commit.
        atscPilotProjectionMetrics = atscPilotProjector->process(
          selectedReference->sample_view(),
          projectedReference.resize_contiguous_for_write(samples),
          pilot.cfoHz, pilot.available && pilot.pilotCandidate);
        inputProcessing.pilotProjectionMs += elapsedMs(projectionStart);
        if (atscPilotProjectionMetrics->applied)
          ambiguityReference = &projectedReference;
      }
      if(qualificationObserver&&qualificationObserver->observesSamples()) {
        const auto source = ambiguityReference->sample_view();
        qualificationReference.assign(source.begin(), source.end());
      }
      if (nativeObserver || config.advanced.coherentIntegration.enabled ||
          config.multiChannelCoherent.enabled) {
        const auto pilotStart = CostClock::now();
        // A dedicated-reference receiver already supplies one coherent ADC
        // gauge.  Anchor any conditioning/projection back to that exact raw
        // reference channel; correlating against a directional surveillance
        // antenna wrongly makes coherent integration depend on direct-path
        // leakage.  Array synthesis still needs an independent physical
        // surveillance anchor because its learned eigenvector gauge can rotate.
        const auto anchor = config.arrayReference ?
          channels.front()->sample_view() : ownedChannels[config.referenceChannel]->sample_view();
        directPathPilot = ArrayReferenceSynthesizer::direct_path_anchor_pilot(
          ambiguityReference->sample_view(), anchor);
        inputProcessing.pilotAnchorMs += elapsedMs(pilotStart);
      }
      return ambiguityReference;
    };
    clutterMetrics = {};
    lastPreClutterMeanPower = 0.0;
    double preClutterEnergy = 0, refClutterEnergy = 0;
    double ch0PreEnergy = 0, ch0PostEnergy = 0;
    bool savedShadowSurv = false;
    if (config.stages.clutter) {
      const auto refView = selectedReference->sample_view();
      for (uint32_t i = 0; i < samples; ++i) refClutterEnergy += std::norm(refView.at(i));
      for (std::size_t ch = 0; ch < channels.size(); ++ch) {
        const auto view = channels[ch]->sample_view();
        double chEnergy = 0;
        for (uint32_t i = 0; i < samples; ++i) chEnergy += std::norm(view.at(i));
        if (ch == 0) ch0PreEnergy = chEnergy;
        preClutterEnergy += chEnergy;
      }
      if (remodApplied && autoClutterGuard &&
          clutterRefGuard.shouldProbeAfterCurrentCpi() && !channels.empty()) {
        if (!shadowSurv) shadowSurv = std::make_unique<IqData>(samples);
        auto& dst = shadowSurv->resize_contiguous_for_write(samples);
        channels.front()->sample_view().copy_to(dst.data(), samples);
        savedShadowSurv = true;
      }
    }
    auto profileFiltered=profileActive?CostClock::now():CostClock::time_point{};
    const auto profileStart=profileFiltered;
    const bool accepted = pipeline::processFrontend(*stages, acceleration.get(),
      *selectedReference, channels, ambiguity, config.stages.clutter,
      preserveSurveillance, [&]{
        lastSparseEcaCdMetrics.reset();
        if (config.stages.clutter && sparseEcaCd && !borrowedStages) {
          const auto ecaCdStart = CostClock::now();
          const auto rawRefView = rawReference->sample_view();
          const std::complex<double>* rawRefPtr = rawRefView.data();
          std::vector<std::complex<double>> rawRefTmp;
          if (!rawRefPtr) {
            rawRefTmp.assign(rawRefView.begin(), rawRefView.end());
            rawRefPtr = rawRefTmp.data();
          }
          for (std::size_t ch = 0; ch < channels.size(); ++ch) {
            auto& survVec = channels[ch]->resize_contiguous_for_write(samples);
            lastSparseEcaCdMetrics = sparseEcaCd->cancel(
              rawRefPtr, survVec.data(), survVec.data(), samples, &stages->executor());
          }
          inputProcessing.slidingEcaMs += elapsedMs(ecaCdStart);
        }
        if (config.stages.clutter) {
          double postClutterEnergy = 0;
          if (borrowedStages) {
            const auto views = stages->borrowed_views();
            for (std::size_t ch = 0; ch < views.size(); ++ch) {
              double chEnergy = 0;
              for (uint32_t i = 0; i < samples; ++i) chEnergy += std::norm(views[ch].filteredSurveillance[i]);
              if (ch == 0) ch0PostEnergy = chEnergy;
              postClutterEnergy += chEnergy;
            }
          } else {
            for (std::size_t ch = 0; ch < channels.size(); ++ch) {
              const auto view = channels[ch]->sample_view();
              double chEnergy = 0;
              for (uint32_t i = 0; i < samples; ++i) chEnergy += std::norm(view.at(i));
              if (ch == 0) ch0PostEnergy = chEnergy;
              postClutterEnergy += chEnergy;
            }
          }
          clutterMetrics = computeClutterMetrics(refClutterEnergy, preClutterEnergy,
            postClutterEnergy, samples, static_cast<uint32_t>(channels.size()),
            !config.arrayReference);
          if (clutterMetrics.available && samples > 0 && !channels.empty()) {
            lastPreClutterMeanPower =
              preClutterEnergy / (double(samples) * double(channels.size()));
          }
        }
        if(qualificationObserver&&qualificationObserver->observesClutter()){
          const bool gpu=config.stages.clutter&&acceleration&&acceleration->clutterTiming().gpuExecuted;
          const bool cpu=config.stages.clutter&&(!acceleration||acceleration->clutterTiming().cpuExecuted);
          const auto views=borrowedStages?stages->borrowed_views():std::vector<WienerHopf::FilteredView>{};
          qualificationClutter=qualification_observer::snapshotClutter(samples,channels.size(),
            [&](size_t i){return selectedReference->sample_view().at(i);},
            [&](size_t c,size_t i){return borrowedStages?views.at(c).filteredSurveillance[i]:channels.at(c)->sample_view().at(i);},
            config.stages.clutter,config.clutterDelayMin,config.clutterDelayMax,
            gpu?(cpu?"cpu+vulkan-qualification":"vulkan"):"cpu",gpu,cpu);
          if (replay_gpu_qualification::clutterActive())
            qualificationClutter->checkpointProof = replay_gpu_qualification::state().clutterProof.encode();
        }
        if(profileActive){profileFiltered=CostClock::now();
          profileStages[0]+=stream_profile::ms(profileFiltered,profileStart);}
      }, borrowedStages ? std::function<void()>([&] {
        process_borrowed_ambiguity(
          ambiguityReference == selectedReference ? nullptr : ambiguityReference);
      }) : std::function<void()>{}, nullptr, prepareAmbiguityReference);
    if (accepted && autoClutterGuard && config.stages.clutter) {
      std::optional<double> probeDelta;
      if (savedShadowSurv && clutterMetrics.available && ch0PreEnergy > 1e-30 && shadowSurv) {
        if (!shadowClutterProbe) {
          shadowClutterProbe = std::make_unique<WienerHopf>(
            config.clutterDelayMin, config.clutterDelayMax, samples,
            WienerHopf::Workspace::Pi, 0.0, 1u);
        }
        IqData* altRef = useRawClutter ? &conditionedReference : rawReference;
        if (shadowClutterProbe->process(altRef, shadowSurv.get())) {
          const auto altView = shadowSurv->sample_view();
          double altPostEnergy = 0.0;
          for (uint32_t i = 0; i < samples; ++i) altPostEnergy += std::norm(altView.at(i));
          const auto primaryMetrics = (channels.size() == 1)
            ? clutterMetrics
            : computeClutterMetrics(0.0, ch0PreEnergy, ch0PostEnergy, samples, 1u, false);
          const auto altMetrics =
            computeClutterMetrics(0.0, ch0PreEnergy, altPostEnergy, samples, 1u, false);
          if (primaryMetrics.available && altMetrics.available) {
            const double deltaCcrDb = useRawClutter
              ? (altMetrics.ccrDb - primaryMetrics.ccrDb)
              : (primaryMetrics.ccrDb - altMetrics.ccrDb);
            if (std::isfinite(deltaCcrDb)) probeDelta = deltaCcrDb;
          }
        }
      }
      if (probeDelta) {
        lastClutterDeltaCcrDb = *probeDelta;
        clutterRefGuard.observeProbe(*probeDelta);
      } else {
        clutterRefGuard.advanceWithoutProbe();
      }
    }
    if(profileActive&&accepted)profileStages[1]+=stream_profile::ms(CostClock::now(),profileFiltered);
    clutterGpuExecuted = config.stages.clutter && acceleration &&
      acceleration->clutterTiming().gpuExecuted;
    clutterCpuExecuted = config.stages.clutter &&
      (!acceleration || acceleration->clutterTiming().cpuExecuted);
    if (acceleration && liveTemporalIdentity)
      replay_gpu_qualification::requireClutterSteady(*acceleration, true);
    return accepted;
  }

  // Only a resident fused product can stand alone. Keep full channel maps for
  // observers, temporal consumers and manifold evidence, including diagnostics.
  bool needsResidentChannels() const
  {
    return nativeObserver || qualificationObserver || config.advanced.residentDiagnostics ||
      config.advanced.bearingManifoldRecorder || config.advanced.coherentIntegration.enabled ||
      config.multiChannelCoherent.enabled;
  }

  std::unique_ptr<Map<std::complex<double>>> receiveResidentFrame(bool retainChannelMaps,uint64_t first,
    std::shared_ptr<const PhaseSnapshot>& compactPhase)
  {
    importedCaf.reset();
    residentFusedMetricsReady = false;
    const auto receiveStart = CostClock::now();
    const auto& output = residentFrontend->receivePrepared();
    auto& timing = inputProcessing.resident;
    timing.preparedWaitMs += elapsedMs(receiveStart);
    // Prepared acknowledges completed GPU work even if later admission fails.
    residentGpuCompleted = true;
    const auto proof = resident::allocationProof({output.preparedEvidence.data + 256, 832});
    const uint64_t effectiveCeiling = config.sharedCaptureSource
      ? (residentBudget->totalBytes > residentBudget->sharedMappingsBytes()
          ? residentBudget->totalBytes - residentBudget->sharedMappingsBytes() : 0)
      : residentAllocationLimit;
    if (proof.limit > effectiveCeiling)
      throw std::runtime_error("Resident lane exceeded its reserved allocation ceiling");
    if (residentConfiguration->reference.hasAtscConditioning())
      residentAtscReceipt = conditioning::AtscPilotReceipt::decode(
        output.atscPilot, samples, definition.outputRateHz);
    residentClutterEnergyAvailable = output.clutterEnergyAvailable;
    residentClutterRefMean = output.clutterRefMean;
    residentClutterPreMean = output.clutterPreMean;
    residentClutterPostMean = output.clutterPostMean;
    residentClutterGuardUsedRaw = output.clutterGuardUsedRaw;
    residentClutterGuardDeltaCcrDb = output.clutterGuardDeltaValid
      ? std::optional<double>(output.clutterGuardDeltaCcrDb)
      : std::nullopt;
    residentFmHd = {output.fmHdMetricsAvailable, output.fmHdApplied, output.fmHdDetailed,
      output.fmHdPeakSnrValid, output.fmHdActiveSubbandMask, output.fmHdAnalogAmVarBefore,
      output.fmHdAnalogAmVarAfter, output.fmHdPeakSnrDb};
    if(!residentConfiguration->coherent.enabled){const auto state = resident::referenceState(output.referenceCheckpoint);
    residentReferenceWeights.assign(state.weights.begin(), state.weights.begin() + state.weightCount);
    const auto ready = resident::readyProof(output.readyEvidence);
    residentWhiteningValid = ready.whitening.present && ready.whitening.valid;
    residentWhiteningScales = ready.whitening.scales;
    const auto prepared = resident::preparedProof(output.preparedEvidence);
    timing.available = true; timing.referenceGpuMs = ready.gpuMs;
    timing.clutterReferenceGpuMs = prepared.gpuNativeReferenceMs;
    timing.productGpuMs = prepared.gpuMs;
    timing.batchCount = prepared.batchCount; timing.batchCapacity = prepared.batchCapacity;
    for (uint32_t batch = 0; batch < prepared.batchCount; ++batch) {
      const auto& value = prepared.batches[batch];
      for (size_t stage = 0; stage < value.gpuNativeMs.size(); ++stage)
        timing.clutterBatchGpuMs[stage] += value.gpuNativeMs[stage];
      timing.packGpuMs += value.gpuPackMs; timing.subtractPackGpuMs += value.gpuSubtractPackMs;
    }
    }
    // The session has already validated this bounded acknowledged host ledger.
    // Retain only per-label sums, not another 57 KiB evidence copy per CPI.
    const resident::wire::Reader ledger{output.preparedEvidence};
    namespace evidence = resident::evidence;
    const auto summary = evidence::prepared::hostSummary;
    timing.workerEnvelopeMs = double(ledger.u64(summary + 24) - ledger.u64(summary + 16)) * 1e-6;
    timing.workerUnaccountedMs = double(ledger.u64(summary + 40)) * 1e-6;
    const auto intervals = ledger.u32(summary + 48);
    resident::wire::require(intervals <= 2048, "Resident timing interval bound differs");
    for (uint32_t i = 0; i < intervals; ++i) {
      const auto at = evidence::prepared::hostIntervals + 24 * i;
      const auto label = ledger.u32(at) & 65535;
      resident::wire::require(label && label < timing.workerHostMs.size(), "Resident timing label differs");
      timing.workerHostMs[label] += double(ledger.u64(at + 16) - ledger.u64(at + 8)) * 1e-6;
    }
    // Selected-projection observers still consume the Prepared transaction,
    // its allocation proof and the current reference gauge. Only the dense
    // host CAF materialization is optional; commit requires this receipt.
    if (!retainChannelMaps) return {};
    std::unique_ptr<Map<std::complex<double>>> phase;
    const auto importStart = CostClock::now();
    const bool traceImport = vw_trace::enabled();
    const bool tiledImport = resident::hostImportTiledEnabled();
    const uint64_t tImport0Ns = traceImport ? vw_trace::nowNs() : 0u;
    const uint64_t importBytesBefore = timing.mapImportBytes;
    uint64_t phaseCopyNs = 0u;
    uint64_t readbackInputBytes = 0u;
    uint64_t expandedDestBytes = 0u;
    resident::FusedImportTiming fusedTiming{};
    const auto& shape = residentFrontend->config().geometry;
    const uint64_t cells = uint64_t(shape.doppler) * shape.delays;
    const bool fusedProduct = residentProductRoute || residentFrontend->config().detector.enabled;
    const bool importChannels = !fusedProduct || needsResidentChannels();
    timing.mapImportBytes = importChannels ? cells * shape.channels * sizeof(std::complex<double>) : 0;
    const auto& model = *ownedAmbiguity.front()->result();
    if (model.rows() != shape.doppler || model.cols() != shape.delays ||
        !output.maps.data || output.maps.size != cells * shape.channels)
      throw std::runtime_error("Resident channel map geometry differs");
    auto importFusion = [&] {
      const bool fuseMetrics = !nativeObserver && !qualificationObserver;
      if (output.fusedReal.data) {
        residentFused = resident::importFusedRealMap(
          model, output.fusedReal, fuseMetrics ? &residentFusedMetricsReady : nullptr,
          traceImport ? &fusedTiming : nullptr, tiledImport);
      } else {
        residentFused = resident::importFusedMap(
          model, output.fused, fuseMetrics ? &residentFusedMetricsReady : nullptr,
          traceImport ? &fusedTiming : nullptr, tiledImport);
      }
    };
    std::future<void> pendingFusion;
    // The single-channel temporal consumer can take the finished map directly.
    // Keep distinct mutable channel storage for observers and host fusion.
    const uint64_t tPhase0Ns = traceImport ? vw_trace::nowNs() : 0u;
    if (fusedProduct && shape.channels == 1 && !coherentFusion && !nativeObserver &&
        !qualificationObserver && !config.advanced.residentDiagnostics &&
        !config.advanced.bearingManifoldRecorder && (config.advanced.coherentIntegration.enabled ||
                                                    config.multiChannelCoherent.enabled)) {
      // Independent, immutable views of one prepared transaction. Use the
      // existing lane executor, and join before either view can be released.
      pendingFusion = stages->executor().submit(importFusion);
      try {
        readbackInputBytes += cells * sizeof(std::complex<float>);
        if (compactHistoryEnabled && !fullResidentCanonical &&
            config.multiChannelCoherent.enabled && !config.advanced.coherentIntegration.enabled) {
          compactPhase = resident::importCompactPhaseMap(model, output.maps, tiledImport);
          timing.mapImportBytes = cells * sizeof(std::complex<float>);
          expandedDestBytes += cells * sizeof(std::complex<float>);
        } else {
          phase = resident::importPhaseMap(model, output.maps, tiledImport);
          expandedDestBytes += cells * sizeof(std::complex<double>);
        }
      } catch (...) {
        pendingFusion.wait();
        throw;
      }
    } else if (importChannels) {
      readbackInputBytes += cells * shape.channels * sizeof(std::complex<float>);
      expandedDestBytes += cells * shape.channels * sizeof(std::complex<double>);
      for (uint32_t channel = 0; channel < shape.channels; ++channel) {
        auto* map = ambiguity[channel]->result();
        const auto* input = output.maps.data + channel * cells;
        for (uint32_t row = 0; row < shape.doppler; ++row) {
          const auto bin = (row + shape.doppler / 2 + 1) % shape.doppler;
          for (uint32_t column = 0; column < shape.delays; ++column)
            map->data[row][column] = input[uint64_t(column) * shape.doppler + bin];
        }
      }
    }
    if (traceImport) {
      const uint64_t tPhase1Ns = vw_trace::nowNs();
      phaseCopyNs = (tPhase1Ns >= tPhase0Ns) ? (tPhase1Ns - tPhase0Ns) : 0u;
    }
    if (retainChannelMaps && config.offlineReplay &&
        config.advanced.coherentIntegration.enabled && coherentFusion) {
      std::vector<Map<std::complex<double>>*> channelMaps;
      channelMaps.reserve(ambiguity.size());
      for (auto* a : ambiguity) channelMaps.push_back(a->result());
      importedCaf = integration::caf_ring_trial::maybeCaptureImportedDigest(
        liveTemporalIdentity ? liveTemporalIdentity->captureEpoch : processingEpoch,
        residentConsumed, first, first + uint64_t(samples) * decimation,
        shape.channels, shape.doppler, shape.delays,
        output.maps.data, output.maps.size, channelMaps);
    }
    if (pendingFusion.valid()) pendingFusion.get();
    else if (fusedProduct) importFusion();
    if (fusedProduct) {
      const auto bytes = cells * (output.fusedReal.data ? sizeof(double) : sizeof(std::complex<double>));
      readbackInputBytes += bytes;
      expandedDestBytes += cells * sizeof(std::complex<double>);
      timing.mapImportBytes += bytes;
    }
    timing.mapImportMs += elapsedMs(importStart);
    if (traceImport) {
      const auto& cfgRef = residentFrontend->config();
      vw_trace::recordHostImport(
        cfgRef.coherent.sourceLane, cfgRef.realOnlyFused, cfgRef.omitDisplay,
        bool(compactPhase), tImport0Ns, vw_trace::nowNs(),
        timing.mapImportBytes >= importBytesBefore ? (timing.mapImportBytes - importBytesBefore) : timing.mapImportBytes,
        phaseCopyNs, fusedTiming.expandNs, fusedTiming.metricsNs,
        readbackInputBytes, expandedDestBytes, tiledImport);
    }
    return phase;
  }

  bool nativeSelectedProjectionOnly() const
  {
    return config.nativeCafSelectedProjectionOnly && config.offlineReplay && nativeObserver &&
      !qualificationObserver && residentFrontend && residentConfiguration && coherentFusion &&
      !config.stages.detection && !config.stages.tracking &&
      !config.advanced.coherentIntegration.enabled && !config.advanced.bearing &&
      !config.advanced.bearingManifoldRecorder && !config.advanced.residentDiagnostics &&
      !config.referenceSpectrumBandwidthHz &&
      residentConfiguration->fusion.mode != resident::FusionMode::noncoherent &&
      bool(residentConfiguration->presence & resident::bit(resident::Section::selectedComplex));
  }

  void applyQualificationCpuReset()
  {
    if (!replay_gpu_qualification::takeCpuOracleReset(qualificationLaneIndex)) return;
    // The independent CPU control must reset exactly the state discarded by
    // resident recovery, not drop input or reset the capture/channelizer.
    resetAdaptiveState("qualification_cpu_oracle_reset");
    replay_gpu_qualification::emit("history-reset", "host", qualificationLaneIndex,
      replay_gpu_qualification::current(), "cpu-oracle-reset");
  }

  template<class StageResident,class BeginResident,class SampleAt,class PrepareHost,class PreparePilot>
  void process_cpi(uint64_t first,StageResident&& stageResident,BeginResident&& beginResident,
      SampleAt&& sampleAt,PrepareHost&& prepareHost,PreparePilot&& preparePilot)
  {
    applyQualificationCpuReset();
    if (acceleration) replay_gpu_qualification::requireClutterSteady(*acceleration, false);
    if(qualificationObserver){++qualificationSequence;
      qualificationObserver->input(qualificationFrame(first),ownedChannels.size(),samples,
        std::forward<SampleAt>(sampleAt));}
    if (detectionCalibration || bearingCalibration) {
      if (!liveTemporalIdentity || liveTemporalIdentity->inputGainDb.size() != ownedChannels.size())
        throw std::runtime_error("Measured lane manifold requires frame-bound actual gain metadata");
      std::vector<double> gains;
      for (auto channel : config.surveillanceChannels)
        gains.push_back(liveTemporalIdentity->inputGainDb[channel]);
      if (detectionCalibration) bearing_manifold::validateActualGains(*detectionCalibration, gains);
      if (bearingCalibration) bearing_manifold::validateActualGains(*bearingCalibration, gains);
    }
    // Ownership stays local to this CPI through commit. Failed transactions
    // cannot leave a phase map attached to a lane or expose it to CPU fallback.
    std::unique_ptr<Map<std::complex<double>>> residentPhase;
    std::shared_ptr<const PhaseSnapshot> compactResidentPhase;
    residentExecuted = false;
    inputProcessing.resident = {};
    directPathPilot.reset();
    residentGpuCompleted = false;
    residentProducts.reset();
    residentDiagnostics.reset();
    residentDetections.reset();
    residentAtscReceipt.reset();
    residentClutterEnergyAvailable = false;
    residentClutterGuardUsedRaw = false;
    residentClutterGuardDeltaCcrDb.reset();
    residentFmHd = {};
    residentClutterRefMean = residentClutterPreMean = residentClutterPostMean = 0;
    lastPreClutterMeanPower = 0.0;
    bool qualificationResidentRecovery = false;
    if (residentFrontend) {
      try {
        if (config.advanced.detectorIntegrationCpis > 1 && liveTemporalIdentity &&
            !liveTemporalIdentity->samplePositionAvailable)
          throw std::runtime_error("Resident temporal input sample lineage unavailable; temporal products cannot be admitted");
        // Stage host->shm canonical IQ into this lane's exclusive POSIX shm
        // input buffer BEFORE acquiring residentBudget->execution so lanes copy
        // in parallel instead of serializing CPU memcpy under the GPU lease.
        const auto stageStart = CostClock::now();
        if (!residentConfiguration || !residentConfiguration->coherent.deviceSource) {
          stageResident();
        }
        const double stageMs = elapsedMs(stageStart);
        // Pre-allocated steady-state non-canonical multi-lane workers each own
        // their full permanent VRAM reservation; allow bounded concurrency of 3
        // so 5-lane host/IPC/readback overlaps GPU shaders in 2 waves (3 + 2).
        // For a shared raw source the child owns the one submission mutex
        // across Begin (reference through prepared output). Host-only tracker
        // Commit/Published use lane-local state once the outputs are in their
        // per-session mappings. Overlap one host import with the next device
        // transaction, retaining exclusive admission for observers, snapshots,
        // GPU tracker/canonical routes, recovery and qualification.
        const bool sharedImport = residentConfiguration &&
          residentConfiguration->coherent.deviceSource && config.sharedCaptureSource &&
          !residentConfiguration->tracker.enabled && !residentConfiguration->replay.maxBytes &&
          !nativeObserver && !config.replayPrimaryParity && !config.advanced.residentDiagnostics &&
          !config.advanced.bearingManifoldRecorder && !config.advanced.bearing &&
          !std::getenv("VECTORWARP_CAF_RING_REQUEST") &&
          !replay_gpu_qualification::enabled();
        const bool allowConcurrentLive =
          residentConfiguration && !residentConfiguration->coherent.enabled &&
          (!residentConfiguration->coherent.deviceSource || sharedImport) &&
          !residentFrontend->qualifying() && !qualificationObserver &&
          residentBudget->sessions >= 2u;
        std::optional<resident::LaneBudget::ExclusiveLease> exclusiveLease;
        std::optional<resident::LaneBudget::LiveLease> liveLease;
        if (allowConcurrentLive) liveLease.emplace(*residentBudget, sharedImport ? 2u : 3u);
        else exclusiveLease.emplace(*residentBudget);
        const auto referenceStart = CostClock::now();
        resident::Frame endpoint{++residentLogical,++residentConsumed,signalTimestamp(first)};
        if(residentConfiguration->coherent.enabled||residentConfiguration->coherent.deviceSource){
          if(!liveTemporalIdentity||!liveTemporalIdentity->samplePositionAvailable||!liveTemporalIdentity->captureSamples)
            throw std::invalid_argument("Resident device/fixed source requires measured raw capture endpoints");
          auto interval=*liveTemporalIdentity->captureSamples;
          if(residentConfiguration->coherent.deviceSource){
            if(!residentSourceOffset||first<*residentSourceOffset)
              throw std::invalid_argument("Device-resident window lacks source phase");
            interval[0]=first-*residentSourceOffset;
            interval[1]=resident::wire::add(interval[0],residentConfiguration->coherent.sourceSamplesPerCpi);
            if(interval[1]>(*liveTemporalIdentity->captureSamples)[1])
              throw std::invalid_argument("Device-resident lane claims future capture samples");
          }
          if(interval[1]<=interval[0]||interval[0]>first||first-interval[0]>=decimation)
            throw std::invalid_argument("Resident source capture and channelizer intervals differ");
          const uint64_t offset=first-interval[0];
          if(residentSourceOffset && *residentSourceOffset!=offset)
            throw std::invalid_argument("Resident source channelizer sample offset changed within a capture");
          residentSourceOffset=offset;
          endpoint.source={liveTemporalIdentity->captureEpoch,residentConfiguration->coherent.sourcePlan,
            interval[0],interval[1],qualificationLaneIndex};
        }
        beginResident(endpoint);
        inputProcessing.resident.referenceReadyMs = stageMs + elapsedMs(referenceStart);
        // ReferenceReady carries the GPU-computed 16-byte anchor pilot in
        // readyEvidence (eliminating the 49 MB fullReference readback and CPU
        // scan). Fall back to observedReference() only if a test double omits it.
        if (!residentConfiguration->coherent.enabled && (nativeObserver || config.advanced.coherentIntegration.enabled || config.multiChannelCoherent.enabled || residentConfiguration->replay.maxBytes)) {
          const auto pilotStart = CostClock::now();
          if (const auto anchor = residentFrontend->observedAnchor()) {
            const auto physical = physicalByResidentSlot.empty() ? anchor->inputSlot :
              physicalByResidentSlot.at(anchor->inputSlot);
            if (physical != (config.arrayReference ? config.surveillanceChannels.front() :
                config.referenceChannel))
              throw std::runtime_error("Resident anchor differs from the selected physical reference");
            directPathPilot = anchor->pilot;
          } else if (residentFrontend->hasReferenceObserver()) {
            const auto observed = residentFrontend->observedReference();
            if (observed.size == samples) directPathPilot = preparePilot(IqSampleView{observed.data, observed.size});
          }
          inputProcessing.resident.pilotMs = elapsedMs(pilotStart);
          inputProcessing.pilotAnchorMs += inputProcessing.resident.pilotMs;
        }
        // Prepared, allocation proof and gauge receipt remain mandatory even
        // when no consumer requires the dense host channel-map copy.
        residentPhase = receiveResidentFrame(
          !residentConfiguration->coherent.enabled && !nativeSelectedProjectionOnly(), first, compactResidentPhase);
        if (residentFrontend->config().detector.enabled) {
          std::vector<double> gains;
          if (liveTemporalIdentity) for (const auto channel : config.surveillanceChannels)
            if (channel < liveTemporalIdentity->inputGainDb.size())
              gains.push_back(liveTemporalIdentity->inputGainDb[channel]);
          residentProducts = residentFrontend->format(publicationTimestamp(first),
            config.bearingPublication,config.advanced.bearingManifoldRecorder,
            config.manifoldEvidence,{gains.data(),gains.size()},
            !liveTemporalIdentity||liveTemporalIdentity->samplePositionAvailable,
            config.replayPrimaryParity||bool(qualificationObserver));
          referenceSpectrum = residentProducts->spectrum;
          if (!residentProductRoute || (config.stages.tracking && !residentFrontend->config().tracker.enabled))
            residentDetections = residentFrontend->hostDetections(
              !liveTemporalIdentity||liveTemporalIdentity->samplePositionAvailable);
        }
        else if (referenceSpectrumAnalyser)
          referenceSpectrum = residentFrontend->format(publicationTimestamp(first)).spectrum;
        const auto& prepared = residentFrontend->prepared();
        if (config.advanced.residentDiagnostics)
          residentDiagnostics.emplace(residentConfiguration, residentLogical, residentConsumed, prepared);
        const auto commitStart = CostClock::now();
        residentFrontend->commit();
        // Product strings/maps and diagnostic bytes now own this CPI. Release
        // the device transaction before the next stage; socket errors remain
        // fail-stop and never trigger replay of an already committed frame.
        residentFrontend->published();
        inputProcessing.resident.commitMs = elapsedMs(commitStart);
        if (residentDiagnostics && residentConfiguration->replay.maxBytes &&
            residentLogical <= residentConfiguration->replay.maxFrames) {
          if (!liveTemporalIdentity || !liveTemporalIdentity->samplePositionAvailable)
            throw std::runtime_error("Resident replay snapshot requires exact input lineage");
          residentDiagnostics->snapshot = residentFrontend->snapshot();
        }
        residentExecuted = true;
        clutterGpuExecuted = true;
        clutterCpuExecuted = false;
      } catch (const blah2::RecoverableCpiFault& error) {
        // Recoverable per-CPI input fault (e.g. non-finite IQ sample detected
        // before launching the resident transaction). Preserve the qualified
        // strict resident GPU worker intact, reset adaptive/temporal history,
        // and reject only this CPI so the next valid CPI restores service.
        residentProducts.reset();
        residentDetections.reset();
        residentFmHd = {};
        residentFusedMetricsReady = false;
        resetAdaptiveState("recoverable_cpi_fault");
        reject(first, error.what());
        return;
      } catch (const resident::CapacityRejected& error) {
        if (config.sharedCaptureSource) residentCapacityIsolated = true;
        {
          resident::LaneBudget::ExclusiveLease lease(*residentBudget);
          residentFrontend->stop();
          residentFrontend.reset();
        }
        residentStatus.active = "cpu";
        residentStatus.state = "fallback";
        residentStatus.reason = std::string("Resident lane capacity rejected; state reset: ") + error.what();
        std::cerr << "GPU resident capacity fallback lane=" << gpuDiagnosticString(definition.id)
          << " phase=live reason=" << gpuDiagnosticString(residentStatus.reason) << '\n';
        if (residentFailClosed) throw;
        residentProductRoute = false;
        residentProducts.reset();
        residentDetections.reset();
        residentFmHd = {};
        residentFusedMetricsReady = false;
        resetAdaptiveState("resident_capacity_rejected");
        if (residentRequalifications != UINT64_MAX) ++residentRequalifications;
      } catch (const std::exception& error) {
        // Canonical host IQ is unchanged by the worker. Reset all host temporal
        // state before retrying this CPI; never splice two reference histories.
        {
          resident::LaneBudget::ExclusiveLease lease(*residentBudget);
          residentFrontend->stop();
          residentFrontend.reset();
        }
        residentStatus.active = "cpu";
        residentStatus.state = "fallback";
        residentStatus.reason = std::string("Resident lane failed; state reset: ") + error.what();
        std::cerr << "GPU resident fallback lane=" << gpuDiagnosticString(definition.id)
          << " phase=live reason=" << gpuDiagnosticString(residentStatus.reason) << '\n';
        if (residentFailClosed) throw;
        residentProductRoute = false;
        residentProducts.reset();
        residentDetections.reset();
        residentFmHd = {};
        residentFusedMetricsReady = false;
        resetAdaptiveState("resident_frontend_failure");
        if (residentRequalifications != UINT64_MAX) ++residentRequalifications;
        initializePortableAcceleration();
        qualificationResidentRecovery = true;
        if(replay_gpu_qualification::enabled())
          replay_gpu_qualification::emit("history-reset","resident",qualificationLaneIndex,
            replay_gpu_qualification::current(),{}, {},residentLogical,residentConsumed);
        selectCpuStages();
      }
    }
    if (residentExecuted) return queue_processed_cpi(first, std::move(residentPhase), std::move(compactResidentPhase));
    prepareHost();
    if (!process_loaded_dsp()) {
      reject(first, "clutter_reference_rejected");
      resetAdaptiveState();
      return;
    }
    queue_processed_cpi(first);
    if(qualificationResidentRecovery&&replay_gpu_qualification::enabled())
      replay_gpu_qualification::emit("cpu-recovery-complete","resident",qualificationLaneIndex,
        replay_gpu_qualification::current(),{}, {},residentLogical,residentConsumed);
  }

  void process_loaded_cpi(uint64_t first)
  {
    process_cpi(first,
      [&] { residentFrontend->stageInput(ownedChannels); },
      [&](resident::Frame frame) { residentFrontend->beginStaged(frame); },
      [&](size_t channel,size_t index) {
        return ownedChannels.at(channel)->sample_view().at(index);
      }, [] {}, [&](IqSampleView observed) {
        const uint32_t anchor = config.arrayReference ?
          config.surveillanceChannels.front() : config.referenceChannel;
        return ArrayReferenceSynthesizer::direct_path_anchor_pilot(
          observed, ownedChannels.at(anchor)->sample_view());
      });
  }

  void process_resident_borrowed_cpi(const iq::CoherentSamples& input,
      std::size_t offset,uint64_t first)
  {
    bool hostPrepared=false;
    const auto prepareHost=[&] {
      if(hostPrepared)return;
      const auto started=CostClock::now();
      for(std::size_t channel=0;channel<ownedChannels.size();++channel){
        auto& destination=ownedChannels[channel]->resize_contiguous_for_write(samples);
        input.copyChannelTo(channel,destination.data(),samples,offset);
      }
      if(input.isDouble())
        inputProcessing.copiedSamples+=uint64_t(samples)*ownedChannels.size();
      else
        inputProcessing.widenedSamples+=uint64_t(samples)*ownedChannels.size();
      inputProcessing.contiguousSamples+=uint64_t(samples)*ownedChannels.size();
      inputProcessing.ingestionMs+=elapsedMs(started);
      inputProcessing.path=input.isDouble()?"resident_fallback_contiguous_double":
        "resident_fallback_contiguous_float";
      hostPrepared=true;
    };
    inputProcessing.path=input.isDouble()?"resident_borrowed_double":
      "resident_borrowed_float";
    process_cpi(first,
      [&]{residentFrontend->stageInput(input,offset);},
      [&](resident::Frame frame){residentFrontend->beginStaged(frame);},
      [&](size_t channel,size_t index){
        return input.visitChannel(channel,[&](const auto& values){
          return std::complex<double>(values.at(offset+index));
        });
      },prepareHost,[&](IqSampleView observed) -> std::optional<std::complex<double>> {
        const uint32_t anchor = config.arrayReference ?
          config.surveillanceChannels.front() : config.referenceChannel;
        return input.visitChannel(anchor, [&](const auto& values)
          -> std::optional<std::complex<double>> {
          using View = std::decay_t<decltype(values)>;
          if constexpr (std::is_same_v<View, iq::SampleView>) {
            return ArrayReferenceSynthesizer::direct_path_anchor_pilot(observed,
              iq::SampleView{values.data() + offset, samples});
          } else if (const auto* data = values.data()) {
            return ArrayReferenceSynthesizer::direct_path_anchor_pilot(observed,
              IqSampleView{data + offset, samples});
          } else {
            // A non-contiguous FP64 borrowed view is valid but uncommon.  It
            // cannot alias the resident worker mapping, so retain the exact
            // old materialization only for that representation.
            std::vector<std::complex<double>> anchor(samples);
            values.copy_to(anchor.begin(), samples, offset);
            return ArrayReferenceSynthesizer::direct_path_anchor_pilot(observed,
              IqSampleView{anchor.data(), anchor.size()});
          }
        });
      });
  }

  void prepareStartup()
  {
    if(fullResidentCanonical){
      if(!residentFrontend||nativeObserver||qualificationObserver)
        throw std::invalid_argument("Compact resident mode requires the resident worker and final-product observers");
      try{
        if(!config.offlineReplay&&!config.sharedCaptureSource){
          std::vector<IqData*> input;
          for(auto& channel:ownedChannels)input.push_back(channel.get());
          const auto& coh=residentFrontend->config().coherent;
          const uint64_t stepSamples=coh.sourceSamplesPerCpi?coh.sourceSamplesPerCpi:uint64_t(samples);
          const unsigned warmupFrames=8;
          resident::LaneBudget::ExclusiveLease lease(*residentBudget);
          for(unsigned frame=0;frame<warmupFrames;++frame){
            const auto t0=CostClock::now();
            startup::fillIq(input,samples,frame);
            const uint64_t ts=1000+uint64_t(frame)*samples*1000/definition.outputRateHz;
            const uint64_t firstSample=uint64_t(frame)*stepSamples;
            resident::Frame endpoint{uint64_t(frame)+1,uint64_t(frame)+1,ts,
              {0,coh.sourcePlan,firstSample,firstSample+stepSamples,qualificationLaneIndex}};
            residentFrontend->begin(ownedChannels,endpoint);
            (void)residentFrontend->format(ts,config.bearingPublication,false,{},{},true,false);
            residentFrontend->commit();
            residentFrontend->settleWarmup();
            std::cerr<<"[Startup] resident canonical warmup frame="<<(frame+1)<<"/"<<warmupFrames
              <<" frame_ms="<<std::llround(elapsedMs(t0))<<" publish=0\n";
          }
          residentFrontend->completeWarmup();
          residentSourceOffset.reset();
          residentPilotGroupDelay.reset();
          for(auto& channel:ownedChannels)channel->clear();
        }
        residentStatus=residentFrontend->status();
        residentStatus.requested=config.accelerationMode;
        residentStatus.reason=residentFrontend->config().coherent.selectedCandidateLimit?
          "Qualified full-GPU canonical pipeline (reference/clutter/CAF/fusion/coherent-TBD/CFAR/tracker)":
          "Qualified full-GPU canonical pipeline (reference/clutter/CAF/fusion/power-TBD/CFAR/tracker)";
      }catch(const std::exception& error){
        residentFrontend.reset();
        residentStatus.active="cpu";
        residentStatus.state="fallback";
        residentStatus.reason=std::string("Resident canonical qualification failed: ")+error.what();
        std::cerr<<"GPU resident canonical fallback lane="<<gpuDiagnosticString(definition.id)
          <<" phase=qualify reason="<<gpuDiagnosticString(residentStatus.reason)<<'\n';
        if(residentFailClosed)throw;
        fullResidentCanonical=false;
        residentProductRoute=false;
        products = std::make_unique<pipeline::ProductStages>(RadarPlan(products->config()),
          config.offlineReplay, config.coherentReductionBackend);
        products->tracker.setReplayBirthReceipts(replayBirthReceipts);
        products->preflightCoherent(ambiguity.front()->result()->rows(), ambiguity.front()->result()->cols(),
          coherentFusion ? uint32_t(channels.size()) : 0);
        stages->resetReference();
        for(auto& channel:ownedChannels)channel->clear();
        initializePortableAcceleration();
      }
      return;
    }
    std::vector<IqData*> input;
    for (auto& channel : ownedChannels) input.push_back(channel.get());
    const auto prepareFrame = [&](unsigned frame) {
      startup::fillIq(input, samples, frame);
      // Deliberately stop before detection/tracking/temporal artifact output.
      if (!process_loaded_dsp())
        throw std::runtime_error("Startup clutter reference was rejected");
    };
    if (residentFrontend && residentConfiguration && residentConfiguration->coherent.deviceSource) {
      residentStatus = residentFrontend->status();
      residentStatus.requested = config.accelerationMode;
      residentStatus.reason = residentFrontend->config().detector.enabled
        ? "Shared-source GPU-resident pipeline (wideband/sECA/remod/WH/sparseECA/CAF/ordinary-TBD-CFAR; host MCC/tracker)"
        : "Shared-source GPU-resident pipeline (wideband/sECA/remod/WH/sparseECA/CAF; host products/MCC/tracker)";
      return;
    }
    if (residentFrontend) {
      try {
        resident::LaneBudget::ExclusiveLease lease(*residentBudget);
        pipeline::ProductStages startupProducts{RadarPlan(products->config()), config.offlineReplay};
        residentFrontend->prepareStartup([&](unsigned frame) {
          residentFrontend->fillStartupIq(input, samples, frame);
          residentFrontend->begin(ownedChannels, {uint64_t(frame)+1,
            uint64_t(frame)+1, 1000 + uint64_t(frame) * samples * 1000 /
              definition.outputRateHz});
          if (!process_loaded_dsp(true))
            throw std::runtime_error("Resident lane CPU startup oracle rejected IQ");
          ArrayReferenceSynthesizer::Metrics dedicated;
          residentFrontend->checkReference(config.arrayReference ? reference :
            (((fmHdConditioner && config.fmHdReference.remodulateReferenceForEca &&
               fmHdConditionerMetrics && fmHdConditionerMetrics->applied) ||
              (ofdmConditioner && config.ofdmReference.equalizeReferenceForEca &&
               ofdmConditionerMetrics && ofdmConditionerMetrics->applied))
             ? conditionedReference : *ownedChannels[config.referenceChannel]),
            config.arrayReference ? stages->reference().get_metrics() : dedicated);
          residentFrontend->checkFiltered(channels);
          residentFrontend->checkMaps(ambiguity);
          const auto& output = residentFrontend->prepared();
          if (resident::allocationProof({output.preparedEvidence.data + 256, 832}).limit >
              residentAllocationLimit)
            throw std::runtime_error("Resident lane allocation receipt exceeds reservation");
          if (residentFrontend->config().detector.enabled) {
            const uint64_t timestamp = 1000 + uint64_t(frame) * samples * 1000 / definition.outputRateHz;
            std::vector<Map<std::complex<double>>*> maps;
            for (const auto& processor : ownedAmbiguity) maps.push_back(processor->result());
            std::shared_ptr<Map<std::complex<double>>> oracleMap;
            const auto oracleFusion = residentFrontend->fuseOracle(maps, fusion,
              coherentFusion.get(), oracleMap, stages->reference().get_metrics());
            const auto products = residentFrontend->format(timestamp, config.bearingPublication);
            residentFrontend->checkProducts(products,
              oracleMap,
              startupProducts, timestamp,
              {1, uint64_t(frame) * samples, uint64_t(frame + 1) * samples, timestamp, true},oracleFusion);
          } else if (residentProductRoute) {
            // Spatial fusion remains resident even though canonical host
            // products own detection/tracking. Qualify that actual map too.
            const uint64_t timestamp = 1000 + uint64_t(frame) * samples * 1000 / definition.outputRateHz;
            std::vector<Map<std::complex<double>>*> maps;
            for (const auto& processor : ownedAmbiguity) maps.push_back(processor->result());
            std::shared_ptr<Map<std::complex<double>>> oracleMap;
            residentFrontend->fuseOracle(maps, fusion, coherentFusion.get(), oracleMap,
              stages->reference().get_metrics());
            residentFrontend->checkFrontendProducts(oracleMap->to_json_km(timestamp, definition.outputRateHz),
              residentFrontend->format(timestamp).map);
          } else residentFrontend->checkFrontendProducts();
          residentFrontend->commit();
        }, [&] { stages->resetReference(); clutterRefGuard.reset(); lastClutterGuardUsedRaw = false; lastClutterDeltaCcrDb.reset(); });
        residentStatus = residentFrontend->status();
        residentStatus.requested = config.accelerationMode;
        residentStatus.reason = residentProductRoute && residentFrontend->config().detector.enabled ?
          "Qualified resident coherent products; lane-bound RF/site/calibration; serialized aggregate lease" :
          residentFrontend->config().detector.enabled ?
          "Qualified resident temporal/CFAR; canonical host tracker; serialized aggregate lease" :
          "Qualified resident reference/clutter/CAF/fusion; canonical host products; serialized aggregate lease";
        if (config.accelerationMode == "auto") {
          // No diagnostic transaction may consume the new production namespace.
          residentStatus.cpuMs = 0; residentStatus.gpuMs = 0;
          residentStatus.reason += "; AUTO timing unavailable (private correctness qualification only)";
        }
        std::cerr << "GPU resident qualification complete lane=" << gpuDiagnosticString(definition.id)
          << " temporal=" << residentFrontend->config().detector.enabled
          << " tracker=" << (residentFrontend->config().tracker.enabled ? "resident" : "host") << '\n';
      } catch (const std::exception& error) {
        residentFrontend.reset();
        residentStatus.active = "cpu";
        residentStatus.state = "fallback";
        residentStatus.reason = std::string("Resident lane qualification failed: ") + error.what();
        std::cerr << "GPU resident frontend fallback lane=" << gpuDiagnosticString(definition.id)
          << " phase=qualify reason=" << gpuDiagnosticString(residentStatus.reason) << '\n';
        if (residentFailClosed) throw;
        residentProductRoute = false;
        stages->resetReference();
        initializePortableAcceleration();
        selectCpuStages();
      }
    }
    if (!residentFrontend) {
      if (acceleration && acceleration->startupPending())
      {
        acceleration->prepareStartup(prepareFrame);
        acceleration->retryClutterQualificationAfterStartup();
      }
      else
        prepareFrame(0); // CPU/fallback must also finish first-use DSP work.
    }
    // A resident CAF frontend does not own temporal integration unless its
    // detector is enabled. The separately admitted temporal worker consumes
    // the same canonical host map after resident fusion; suppressing it merely
    // because a resident frontend exists forced the entire 2/4/8 bank back to
    // CPU on array/coherent configurations.
    if (temporalCandidate &&
        (!residentFrontend ||
         (!residentFrontend->config().detector.enabled &&
          !config.multiChannelCoherent.enabled &&
          !residentFrontend->config().reference.atscRemodulation))) {
      try {
        GpuProcessOptions options;
        options.allocationLimitBytes = residentBudget->allocationLimit(qualificationLaneIndex,
          temporalMappingBytes, residentBudget->bytesPerSession - temporalReservationBytes);
        options.startupMs = gpuStartupDeadlineMs(config.cpiSeconds * 1000.0, options.startupMs, config.offlineReplay);
        if (!config.offlineReplay) options.frameMs = gpuCpiFrameDeadlineMs(config.cpiSeconds * 1000.0, options.frameMs);
        options.offlineTransportTrace = config.offlineReplay; options.qualificationLane = qualificationLaneIndex;
        resident::LaneBudget::ExclusiveLease lease(*residentBudget);
        if (!gpu_worker_lifetime::replacementAvailable())
          throw std::runtime_error("Temporal GPU reservation retained by an unreaped worker");
        products->prepareTemporal(*temporalCandidate, options);
        std::cerr << "GPU temporal qualification complete lane=" << gpuDiagnosticString(definition.id)
          << " backend=vulkan-temporal tracker=host fusion=host rows=" << temporalCandidate->dopplerAxis.size()
          << " columns=" << temporalCandidate->delayAxis.size() << '\n';
      } catch (const std::exception& error) {
        std::cerr << "GPU temporal fallback lane=" << gpuDiagnosticString(definition.id)
          << " phase=qualify reason=" << gpuDiagnosticString(error.what()) << '\n';
      }
    }
    selectCpuStages(); // Finish any fallback workspace planning before capture.
    // Reset private reference state before live IQ. FFT planning happens here,
    // while capture is still dormant, and accepted device qualification stays.
    stages->resetReference();
    products->reset("startup_qualification_complete");
    if (residentFrontend && residentFrontend->config().detector.enabled &&
        residentFrontend->config().detector.integrationCpis > 1)
      residentFrontend->resetInput();
    if (atscPilot) atscPilot->reset();
    if (atscPilotProjector) atscPilotProjector->reset();
    if (atscFullRemodulator) atscFullRemodulator->reset();
    atscPilotProjectionMetrics.reset();
    atscRemodulationMetrics.reset();
    ofdmConditionerMetrics.reset();
    fmHdConditionerMetrics.reset();
    lastSparseEcaCdMetrics.reset();
    clutterRefGuard.reset();
    lastClutterGuardUsedRaw = false;
    lastClutterDeltaCcrDb.reset();
    residentClutterGuardUsedRaw = false;
    residentClutterGuardDeltaCcrDb.reset();
    residentFmHd = {};
    lastPreClutterMeanPower = 0.0;
    preCafRfiMonitor.reset();
    reference.clear();
    referenceSpectrum.clear();
    directPathPilot.reset();
    conditionedReference.clear();
    projectedReference.clear();
    qualificationReference.clear();
    qualificationClutter.reset();
    inputProcessing = {};
    for (auto& channel : ownedChannels) channel->clear();
    collectStorageMetrics();
    inputProcessing = {};
  }

  void process_float_cpi(
    const iq::CoherentSamples& input,
    std::size_t offset, uint64_t first)
  {
    applyQualificationCpuReset();
    inputProcessing.path = "native_float_borrowed";
    if(qualificationObserver){++qualificationSequence;
      qualificationObserver->input(qualificationFrame(first),input.channelCount(),samples,
        [&](size_t c,size_t i){return std::complex<double>(input.channel(c).at(offset+i));});}
    const auto* rawReference = input.channel(config.referenceChannel).data() + offset;
    directPathPilot.reset();
    if(referenceSpectrumAnalyser){
      referenceSpectrumAnalyser->process(
        iq::SampleView{rawReference,samples},&reference);
      referenceSpectrum=reference.to_json(publicationTimestamp(first));
    }
    const std::complex<double>* projected = nullptr;
    std::function<void()> prepareReference;
    if ((atscPilot && atscPilotProjector) || nativeObserver ||
        config.advanced.coherentIntegration.enabled ||
        config.multiChannelCoherent.enabled ||
        (qualificationObserver && qualificationObserver->observesSamples()))
      prepareReference = [&] {
        // Clutter reads this same immutable input into private workspaces.
        // Reference preparation can therefore share the existing lane pool;
        // clutter_float joins it before any ambiguity or publication access.
        if (atscPilot && atscPilotProjector) {
          const auto projectionStart = CostClock::now();
          const auto& pilot = atscPilot->metrics();
          atscPilotProjectionMetrics = atscPilotProjector->process(rawReference,
            samples, projectedReferenceContiguous, pilot.cfoHz,
            pilot.available && pilot.pilotCandidate);
          inputProcessing.pilotProjectionMs += elapsedMs(projectionStart);
          if (atscPilotProjectionMetrics->applied)
            projected = projectedReferenceContiguous.data();
        }
        if (nativeObserver || config.advanced.coherentIntegration.enabled ||
            config.multiChannelCoherent.enabled) {
          const auto pilotStart = CostClock::now();
          const auto anchorChannel = config.arrayReference ?
            config.surveillanceChannels.front() : config.referenceChannel;
          const auto anchor = input.channel(anchorChannel);
          const iq::SampleView rawAnchor{anchor.data() + offset, samples};
          directPathPilot = projected ? ArrayReferenceSynthesizer::direct_path_anchor_pilot(
            IqSampleView{projected, samples}, rawAnchor) : ArrayReferenceSynthesizer::direct_path_anchor_pilot(
            iq::SampleView{rawReference, samples}, rawAnchor);
          inputProcessing.pilotAnchorMs += elapsedMs(pilotStart);
        }
        if (qualificationObserver && qualificationObserver->observesSamples()) {
          qualificationReference.resize(samples);
          for (size_t i = 0; i < samples; ++i)
            qualificationReference[i] = projected ? projected[i] : std::complex<double>(rawReference[i]);
        }
      };
    std::vector<const std::complex<float>*> surveillance;
    surveillance.reserve(config.surveillanceChannels.size());
    for (const uint32_t channel : config.surveillanceChannels)
      surveillance.push_back(input.channel(channel).data() + offset);
    clutterMetrics = {};
    lastPreClutterMeanPower = 0.0;
    double refFloatEnergy = 0, preFloatEnergy = 0;
    for (uint32_t i = 0; i < samples; ++i) {
      const std::complex<double> rv(rawReference[i]);
      refFloatEnergy += std::norm(rv);
    }
    for (const auto* channel : surveillance)
      for (uint32_t i = 0; i < samples; ++i) {
        const std::complex<double> sv(channel[i]);
        preFloatEnergy += std::norm(sv);
      }
    const auto profileClutterStart=profileActive?CostClock::now():CostClock::time_point{};
    if (!stages->clutter_float(
          rawReference,
          surveillance, samples, prepareReference, &inputProcessing.referenceClutter)) {
      reject(first, "clutter_reference_rejected");
      resetAdaptiveState();
      return;
    }
    clutterGpuExecuted = false;
    clutterCpuExecuted = true;
    {
      double postFloatEnergy = 0;
      const auto views = stages->borrowed_views();
      for (const auto& view : views)
        for (uint32_t i = 0; i < samples; ++i) postFloatEnergy += std::norm(view.filteredSurveillance[i]);
      clutterMetrics = computeClutterMetrics(refFloatEnergy, preFloatEnergy,
        postFloatEnergy, samples, static_cast<uint32_t>(surveillance.size()),
        !config.arrayReference);
      if (clutterMetrics.available && samples > 0 && !surveillance.empty()) {
        lastPreClutterMeanPower =
          preFloatEnergy / (double(samples) * double(surveillance.size()));
      }
    }
    if(qualificationObserver&&qualificationObserver->observesClutter()){
      const auto views=stages->borrowed_views();
      qualificationClutter=qualification_observer::snapshotClutter(samples,surveillance.size(),
        [&](size_t i){return rawReference[i];},
        [&](size_t c,size_t i){return views.at(c).filteredSurveillance[i];},
        true,config.clutterDelayMin,config.clutterDelayMax,"cpu",false,true);
    }
    const auto profileAmbiguityStart=profileActive?CostClock::now():CostClock::time_point{};
    if(profileActive)profileStages[0]+=stream_profile::ms(profileAmbiguityStart,profileClutterStart);
    process_borrowed_ambiguity(nullptr, projected);
    if(profileActive)profileStages[1]+=stream_profile::ms(CostClock::now(),profileAmbiguityStart);
    queue_processed_cpi(first);
  }

  void process_borrowed_ambiguity(const IqData* qualifiedReference = nullptr,
      const std::complex<double>* contiguousQualifiedReference = nullptr)
  {
    const auto views = stages->borrowed_views();
    if (views.size() != ambiguity.size() || views.empty())
      throw std::logic_error("Borrowed ambiguity view count changed");
    std::vector<const std::complex<double>*> surveillance;
    surveillance.reserve(views.size());
    for (const auto& view : views) {
      if (view.samples != views.front().samples ||
          view.delayMin != views.front().delayMin)
        throw std::logic_error("Borrowed ambiguity geometry changed");
      surveillance.push_back(view.filteredSurveillance);
    }
    const auto runAmbiguity = [&] {
      if (contiguousQualifiedReference)
        stages->ambiguity_borrowed_reference(contiguousQualifiedReference,
          samples, ambiguity);
      else if (qualifiedReference)
        stages->ambiguity_borrowed_reference(*qualifiedReference, ambiguity);
      else
        stages->ambiguity_borrowed(ambiguity);
    };
    const std::complex<double>* accelerationReference =
      contiguousQualifiedReference ? contiguousQualifiedReference : views.front().rotatedReference;
    if (acceleration && qualifiedReference)
    {
      const auto source = qualifiedReference->sample_view();
      accelerationReference = source.data();
      if (!accelerationReference) {
        const auto copyStart = CostClock::now();
        projectedReferenceContiguous.assign(source.begin(), source.end());
        accelerationReference = projectedReferenceContiguous.data();
        inputProcessing.copiedSamples += source.size();
        inputProcessing.ingestionMs += elapsedMs(copyStart);
      }
    }
    if (acceleration)
      acceleration->processBorrowed(accelerationReference,
        surveillance, views.front().samples,
        (qualifiedReference || contiguousQualifiedReference) ? 0 : views.front().delayMin,
        ambiguity, runAmbiguity);
    else
      runAmbiguity();
  }

  StagedCpi stage_processed_cpi(uint64_t first,
      std::unique_ptr<Map<std::complex<double>>> selectedComplex,
      std::shared_ptr<const PhaseSnapshot> compactPhase)
  {
    auto import=std::move(importedCaf);importedCaf.reset();
    const auto stagingStart = CostClock::now();
    inputProcessing.nativeObserverMs = 0;
    stream_profile::Duration profileProducts(profileActive,profileStages[2]);
    std::vector<Map<std::complex<double>>*> maps;
    std::vector<uint32_t> observedBeams;
    const bool retainPhase = nativeObserver || config.advanced.coherentIntegration.enabled ||
      config.multiChannelCoherent.enabled;
    const bool residentFusion = residentExecuted && (residentProductRoute || bool(residentProducts));
    const bool selectedProjectionOnly = nativeSelectedProjectionOnly();
    std::shared_ptr<Map<std::complex<double>>> map;
    std::optional<std::complex<double>> coherentGauge;
    if (!fullResidentCanonical) {
    if (selectedProjectionOnly) {
      if (!residentFusion || !coherentFusion)
        throw std::runtime_error("Selected projection-only observer lost resident coherent fusion");
      const auto& prepared = residentFrontend->prepared();
      const auto fused = prepared.fused;
      const auto complex = prepared.selectedComplex;
      const auto& geometry = residentFrontend->config().geometry;
      const uint64_t cells = uint64_t(geometry.doppler) * geometry.delays;
      if (!fused.data || fused.size != cells || !complex.data || complex.size != cells ||
          residentConfiguration->delayAxis.size() != geometry.delays ||
          residentConfiguration->dopplerAxis.size() != geometry.doppler)
        throw std::runtime_error("Resident selected complex fusion product is unavailable");
      map = std::make_shared<Map<std::complex<double>>>(geometry.doppler, geometry.delays);
      map->delay.assign(residentConfiguration->delayAxis.begin(), residentConfiguration->delayAxis.end());
      map->doppler.assign(residentConfiguration->dopplerAxis.begin(), residentConfiguration->dopplerAxis.end());
      selectedComplex = std::make_unique<Map<std::complex<double>>>(geometry.doppler, geometry.delays);
      selectedComplex->delay = map->delay; selectedComplex->doppler = map->doppler;
      observedBeams.reserve(cells);
      for (size_t cell = 0; cell < cells; ++cell) {
        const double beam = fused.data[cell].imag();
        if (!std::isfinite(beam) || beam < 0 || beam >= config.coherentFusion->beams || beam != std::floor(beam) ||
            !std::isfinite(fused.data[cell].real()) || !std::isfinite(complex.data[cell].real()) ||
            !std::isfinite(complex.data[cell].imag()))
          throw std::runtime_error("Resident selected complex fusion product has invalid phase or beam identity");
        map->data[cell / geometry.delays][cell % geometry.delays] = {fused.data[cell].real(), 0};
        selectedComplex->data[cell / geometry.delays][cell % geometry.delays] = complex.data[cell];
        observedBeams.push_back(uint32_t(beam) + 1);
      }
    } else {
      // The direct phase snapshot already owns the only required channel.
      if (!selectedComplex && !compactPhase && (!residentFusion || needsResidentChannels())) {
        maps.reserve(ambiguity.size());
        for (const auto& processor : ownedAmbiguity) maps.push_back(processor->result());
      }
      if (coherentFusion) {
        const auto& refMetrics = stages->reference().get_metrics();
        const auto& directWeights = residentExecuted ? residentReferenceWeights : refMetrics.directPathWeights;
        if (config.advanced.surveillanceFusionMode == "noise_whitened_beam_bank") {
          if (residentExecuted) {
            if (residentWhiteningValid) coherentFusion->calibrate(directWeights, residentWhiteningScales.data());
            else coherentFusion->calibrate(directWeights);
          } else if (!refMetrics.covariance.empty()) {
            const auto scales = resident_fusion::whiteningScales(
              refMetrics.covariance.data(), directWeights.data(),
              uint32_t(directWeights.size()), config.reference.diagonalLoading, true);
            coherentFusion->calibrate(directWeights, scales.data());
          } else {
            coherentFusion->calibrate(directWeights);
          }
        } else {
          coherentFusion->calibrate(directWeights);
        }
      }
      if (residentFusion) fusedMap = residentFused;
      else {
        if (retainPhase && coherentFusion)
          selectedComplex = std::make_unique<Map<std::complex<double>>>(maps.front()->rows(), maps.front()->cols());
        const CoherentBeamBank::MvdrConfig* mvdrPtr =
          config.advanced.surveillanceFusionMode == "lcmv_beam_bank" ? &config.advanced.lcmv : nullptr;
        pipeline::fuseMaps(maps, fusion, coherentFusion.get(), fusedMap,
          coherentFusion ? &observedBeams : nullptr, selectedComplex.get(), mvdrPtr);
      }
      map = fusedMap;
      if (residentFusion && coherentFusion) {
        const auto& prepared = residentFrontend->prepared();
        const auto fused = prepared.fused;
        const auto complex = prepared.selectedComplex;
        if (retainPhase && (!complex.data || complex.size != fused.size ||
            complex.size != uint64_t(map->rows()) * map->cols()))
          throw std::runtime_error("Resident selected complex fusion product is unavailable");
        if (retainPhase) {
          selectedComplex = std::make_unique<Map<std::complex<double>>>(map->rows(), map->cols());
          selectedComplex->delay = map->delay; selectedComplex->doppler = map->doppler;
        }
        observedBeams.reserve(fused.size);
        for (size_t cell = 0; cell < fused.size; ++cell) {
          const double beam = fused.data[cell].imag();
          if (!std::isfinite(beam) || beam < 0 || beam >= config.coherentFusion->beams || beam != std::floor(beam) ||
              (retainPhase && (!std::isfinite(complex.data[cell].real()) ||
                !std::isfinite(complex.data[cell].imag()))))
            throw std::runtime_error("Resident selected complex fusion product has invalid phase or beam identity");
          if (retainPhase)
            selectedComplex->data[cell / map->cols()][cell % map->cols()] = complex.data[cell];
          observedBeams.push_back(uint32_t(beam) + 1);
        }
      }
    }
    if (selectedComplex && coherentFusion) {
      // Calibration uses the same ordered physical channels as the reference
      // and the pilot is always surveillanceChannels.front(). Restore the
      // reference gauge once, after either CPU or resident beam reduction.
      // Under w -> exp(i theta) w, CAF/pilot -> exp(i theta) CAF/pilot,
      // but w^H CAF is unchanged. This factor makes pilot correction valid.
      coherentGauge=CoherentBeamBank::selectedReferenceGauge(residentExecuted ?
        residentReferenceWeights : stages->reference().get_metrics().directPathWeights,0);
      if (coherentGauge) {
        for (auto& row : selectedComplex->data) for (auto& value : row) value *= *coherentGauge;
      } else {
        // An undefined physical anchor invalidates phase only. Preserve the
        // independently reduced amplitude map, beams, and NC evidence.
        directPathPilot.reset();
      }
    }
    if ((config.advanced.coherentIntegration.enabled || config.multiChannelCoherent.enabled) &&
        !coherentFusion && maps.size() == 1)
      selectedComplex = std::make_unique<Map<std::complex<double>>>(*maps.front());
    if (nativeObserver || (residentDiagnostics && !residentDiagnostics->snapshot.empty())) {
      const auto identity = nativeCafIdentity(first);
      if (residentDiagnostics) residentDiagnostics->retainedCaf = identity;
      if (nativeObserver) {
        NativeCafView view;
        static_cast<NativeCafIdentity&>(view) = identity;
        view.maps.assign(maps.begin(), maps.end()); view.fused = map.get();
        view.selectedComplex = selectedComplex.get();
        view.beamIds = observedBeams;
        view.selectedProjectionOnly = selectedProjectionOnly;
        if (config.arrayReference) {
          view.referenceWeights = residentExecuted ? residentReferenceWeights : stages->reference().get_metrics().weights;
          if (!residentExecuted) view.referenceCovariance = stages->reference().get_metrics().covariance;
        }
        // Failure aborts publication; the latch survives reset so these maps
        // cannot be reused by a caller that catches an observer exception.
        const auto observerStart = CostClock::now();
        nativeObserverFailed = true; nativeObserver(view); nativeObserverFailed = false;
        inputProcessing.nativeObserverMs = elapsedMs(observerStart);
      }
    }
    if(qualificationObserver){
      if(qualificationObserver->observesClutter()){
        if(residentExecuted)qualificationClutter=qualification_observer::residentClutter(
          residentFrontend->config(),residentFrontend->prepared(),residentFrontend->observedReference());
        if(!qualificationClutter)throw std::runtime_error("Production clutter observation missing");
        qualificationObserver->clutter(qualificationFrame(first),*qualificationClutter);
        qualificationClutter.reset();
      }
      auto products=residentExecuted?qualification_observer::residentProducts(
        residentFrontend->config(),residentFrontend->prepared(),
        residentFrontend->observedSharedReservationBytes(),residentBudget.get()):qualification_observer::hostProducts(maps,*map);
      if(residentExecuted&&!residentProductRoute&&!residentFrontend->config().detector.enabled){
        products.fused=[map,columns=map->get_nCols()](size_t i){return map->data.at(i/columns).at(i%columns);};
        products.fusedBeamIdsAvailable=false;
      }
      if(residentExecuted){const auto ref=residentFrontend->observedReference();
        products.referenceSamples=ref.size;products.reference=[ref](size_t i){return ref.data[i];};
        products.referenceWeights=residentReferenceWeights;
      }else{products.referenceSamples=qualificationReference.size();
        products.reference=[&](size_t i){return qualificationReference.at(i);};
        if(config.arrayReference)products.referenceWeights=stages->reference().get_metrics().weights;}
      qualificationObserver->products(qualificationFrame(first),products);
    }
    // Host fusion already computed these exact row-major metrics, and ordinary
    // resident imports fuse the same row-major accumulation during map import.
    // Refresh only when an observer/qualification boundary is active, on
    // selected-projection-only imports, or when fused import deferred a
    // non-finite sample to this established boundary.
    if ((residentFusion && (!residentFusedMetricsReady || selectedProjectionOnly)) ||
        nativeObserver || qualificationObserver) {
      map->set_metrics();
      inputProcessing.nativeMetricRefreshCells += uint64_t(map->rows()) * map->cols();
    }
    }
    const uint64_t end = first + uint64_t(samples - 1) * decimation;
    const uint64_t timestamp = signalTimestamp(first);
    StagedCpi staged;
    staged.selectedProjectionOnly = selectedProjectionOnly;
    // Spatial identity belongs to coherent fusion, not to the optional
    // temporal phase family. Both power and phase arms must use the same
    // beam-aware detector/tracker plan, including on the canonical CPU path.
    staged.coherentBeams = std::move(observedBeams);
    if (!fullResidentCanonical&&config.advanced.coherentIntegration.enabled) {
      staged.coherentComplex = std::move(selectedComplex);
      if (coherentFusion && !maps.empty()) {
        const auto& weights = coherentFusion->calibratedWeights();
        staged.coherentSpatialBeams = uint32_t(weights.size());
        staged.coherentSpatialChannels = weights.empty() ? 0 : uint32_t(weights.front().size());
        staged.coherentSpatialWeights.reserve(
          uint64_t(staged.coherentSpatialBeams) * staged.coherentSpatialChannels);
        for (const auto& beam : weights) {
          if (beam.size() != staged.coherentSpatialChannels)
            throw std::logic_error("Coherent spatial bank channel count changed");
          for (const auto value : beam)
            staged.coherentSpatialWeights.push_back(
              coherentGauge ? value * *coherentGauge : value);
        }
        bool owned=false;
        if(residentExecuted && import)try {
          const auto clock=CostClock::now();
          owned=import->sameMaps(maps,liveTemporalIdentity?liveTemporalIdentity->captureEpoch:processingEpoch,
            residentConsumed,first,first+uint64_t(samples)*decimation);
          if(owned) {
            staged.importedCaf=std::move(import->proof);
            staged.coherentChannelMaps=std::move(import->snapshots);
          }
          std::fprintf(stderr,"caf_import_digest_owners seq=%llu matched=%u compared=%llu us=%.3f\n",
            (unsigned long long)residentConsumed,unsigned(owned),(unsigned long long)import->compared,elapsedMs(clock)*1000);
        }catch(const std::bad_alloc&){owned=false;}
        if(!owned) {
          import.reset();
          staged.coherentChannelMaps.reserve(maps.size());
          for(const auto* source:maps)
            staged.coherentChannelMaps.push_back(std::make_shared<Map<std::complex<double>>>(*source));
        }
      }
      staged.coherentPilot = directPathPilot;
      staged.coherentConditioningIdentity = nativeCafIdentity(first).referenceGaugeIdentity;
    }
    if (!fullResidentCanonical && config.multiChannelCoherent.enabled) {
      // Recheck #6: When coherentFusion is active, selectedComplex comes from
      // per-cell max-power beam selection across CPIs rather than a frozen
      // physical beam projection (unlike single-lane CoherentPathEvidence,
      // which freezes physical beam weights via coherentChannelMaps). Refuse
      // uncalibrated exact-F admission on per-cell winner-selected beams unless
      // explicitly opted in via allowUncalibratedSelectedBeam.
      const bool selectedBeamInput = bool(coherentFusion) || config.coherentFusion.has_value();
      if (selectedBeamInput) {
        staged.frame.coherentInputSelectedBeamNotExactF = true;
      }
      // H7: Bearing calibration establishes angular response only — it must never bypass
      // the selected-beam non-exact-F MCC statistical admission boundary.
      if (!selectedBeamInput || config.multiChannelCoherent.allowUncalibratedSelectedBeam) {
        std::shared_ptr<const Map<std::complex<double>>> snapshotCaf = staged.coherentComplex;
        if (!snapshotCaf && selectedComplex) snapshotCaf = std::move(selectedComplex);
        if (snapshotCaf || compactPhase) {
          const auto nativeId = nativeCafIdentity(first);
          integration::MultiChannelCoherentCombiner::LaneFrame snap;
          snap.laneId = definition.id;
          snap.captureEpoch = liveTemporalIdentity ? liveTemporalIdentity->captureEpoch : processingEpoch;
          snap.sequence = ++multiChannelSequence;
          snap.firstSample = first;
          snap.endSample = first + uint64_t(samples) * decimation;
          snap.captureSampleRateHz = captureRate;
          snap.localDftPhaseOriginTwiceSamples = nativeId.localDftPhaseOriginTwiceSamples;
          snap.pilot = directPathPilot;
          snap.caf = std::move(snapshotCaf);
          snap.compactCaf = std::move(compactPhase);
          snap.referenceConditioningIdentity = selectedBeamInput
            ? (nativeId.referenceGaugeIdentity + ":spatial=selected_beam_non_exact_f")
            : nativeId.referenceGaugeIdentity;
          if (config.multiChannelCoherent.censorDegradedCpis) {
            PreCafExternalRfiMonitor::Telemetry rfiTel;
            if (residentExecuted) {
              const bool haveResClut =
                (residentProducts && residentProducts->clutterEnergyAvailable &&
                 residentProducts->clutterPreMean > 1e-30) ||
                (residentClutterEnergyAvailable && residentClutterPreMean > 1e-30);
              if (haveResClut) {
                rfiTel.hasPrePower = true;
                rfiTel.prePowerLinear =
                  (residentProducts && residentProducts->clutterEnergyAvailable)
                    ? residentProducts->clutterPreMean
                    : residentClutterPreMean;
              }
            } else if (clutterMetrics.available && lastPreClutterMeanPower > 1e-30) {
              rfiTel.hasPrePower = true;
              rfiTel.prePowerLinear = lastPreClutterMeanPower;
            }
            if (atscFullRemodulator) {
              rfiTel.atscRemodRequested = true;
              if (atscRemodulationMetrics) {
                rfiTel.atscRemodObserved = true;
                rfiTel.atscRemodApplied = atscRemodulationMetrics->applied;
                rfiTel.atscRemodLocked = atscRemodulationMetrics->locked;
                rfiTel.atscRemodMerDb = atscRemodulationMetrics->postEqualizerMerDb;
              } else if (residentExecuted) {
                const auto* activeResidentAtsc = (residentProducts && residentProducts->atsc)
                  ? &*residentProducts->atsc
                  : (residentAtscReceipt ? &*residentAtscReceipt : nullptr);
                if (activeResidentAtsc) {
                  rfiTel.atscRemodObserved = true;
                  rfiTel.atscRemodApplied = activeResidentAtsc->projection.applied;
                  rfiTel.atscRemodLocked = activeResidentAtsc->projection.applied;
                  rfiTel.atscRemodMerDb = 0.0;
                }
              }
            }
            const auto rfiDec = preCafRfiMonitor.observe(rfiTel);
            snap.hasExternalRfiFlag = rfiDec.hasExternalRfiFlag;
            snap.externalRfiCensored = rfiDec.externalRfiCensored;
            staged.frame.coherentExternalRfiFlagAvailable = rfiDec.hasExternalRfiFlag;
            staged.frame.coherentExternalRfiCensored = rfiDec.externalRfiCensored;
          }
          staged.multiChannelSnapshot = std::move(snap);
        }
      }
    }
    staged.position = {liveTemporalIdentity ? liveTemporalIdentity->captureEpoch : processingEpoch,
      first, first + uint64_t(samples) * decimation, timestamp,
      !liveTemporalIdentity || liveTemporalIdentity->samplePositionAvailable};
    auto& result = staged.frame;
    result.referenceSpectrum = std::move(referenceSpectrum);
    result.residentDiagnostics = std::move(residentDiagnostics);
    staged.publicationTimestamp = publicationTimestamp(first);
    if (config.advanced.bearingManifoldRecorder && !residentProducts) {
      for (const auto* source : maps)
        staged.manifoldMaps.push_back(std::make_shared<Map<std::complex<double>>>(*source));
      staged.referenceWeights = residentExecuted ? residentReferenceWeights :
        stages->reference().get_metrics().weights;
      if (!liveTemporalIdentity || liveTemporalIdentity->inputGainDb.size() != ownedChannels.size())
        throw std::runtime_error("Manifold evidence requires frame-bound actual gains");
      for (const auto channel : config.surveillanceChannels)
        staged.actualGainDb.push_back(liveTemporalIdentity->inputGainDb[channel]);
    }
    if (residentProducts&&!residentProducts->fixedPublication) {
      result.detectorIntegration = resident::temporalPublication(residentFrontend->config(),
        *residentProducts,staged.position.epoch,
        first,first+uint64_t(samples)*decimation,true);
    }
    if (qualificationObserver) {
      staged.qualification = qualificationFrame(first);
      if (residentProducts) {
        const auto& native=residentFrontend->prepared();
        staged.residentDetectorObserved = native.detectorObserved;
        staged.residentEvaluated = native.evaluatedCells;
        staged.residentCfar = native.cfarCount;
      }
    }
    result.illuminatorId = definition.id;
    result.resolvedProductPlan = products->planIdentity();
    if (definition.frontendPlan) result.resolvedFrontendPlan = definition.frontendPlan->identity();
    result.frequencyHz = definition.frequencyHz;
    if (config.coherentFusion) {
      result.transmitterLocation = definition.transmitterLocation;
      result.directPathAzimuthRad = config.coherentFusion->directPathAzimuthRad;
    }
    result.firstInputSample = first;
    result.endInputSample = end;
    result.publicationSequence = liveTemporalIdentity ? liveTemporalIdentity->publicationSequence : 0;
    result.inputSamplesPerOutput = decimation;
    result.channelIds = config.surveillanceChannels;
    result.referenceChannelIds = config.arrayReference ?
      config.referenceChannels : std::vector<uint32_t>{config.referenceChannel};
    result.sampleRateHz = definition.outputRateHz;
    collectStorageMetrics();
    inputProcessing.nativeStagingMs = std::max(0., elapsedMs(stagingStart) - inputProcessing.nativeObserverMs);
    result.inputProcessing = inputProcessing;
    result.detectionEnabled = config.stages.detection;
    result.trackingEnabled = config.stages.tracking;
    inputProcessing = {};
    result.atscReferenceRequested = definition.atscReferenceMode;
    if (definition.atscReferenceMode == "automatic" && !atscPilot)
      result.atscReferenceReason = definition.standard == "ATSC-3.0" ?
        "atsc3_reconstruction_not_qualified" :
        "pilot_projection_requires_dedicated_reference";
    if (atscFullRemodulator)
    {
      auto* activeResidentAtsc = (residentProducts && residentProducts->atsc)
        ? &*residentProducts->atsc
        : (residentExecuted && residentAtscReceipt ? &*residentAtscReceipt : nullptr);
      if (!atscRemodulationMetrics && activeResidentAtsc)
      {
        if (!residentPilotGroupDelay) throw std::logic_error("ATSC acquisition group delay absent");
        activeResidentAtsc->stampQuality(first, decimation, *residentPilotGroupDelay);
        result.atscPilot = activeResidentAtsc->quality;
        result.atscPilotProjection = activeResidentAtsc->projection;
        result.atscReferenceEffective = activeResidentAtsc->projection.applied ?
          "atsc_remodulation" : "raw";
        result.atscReferenceReason = activeResidentAtsc->projection.reason;
      }
      else
      {
        result.atscRemodulation = atscRemodulationMetrics;
        if (atscRemodulationMetrics && atscRemodulationMetrics->applied)
        {
          result.atscReferenceEffective = "atsc_remodulation";
          result.atscReferenceReason = atscRemodulationMetrics->reason;
        }
        else if (atscPilot)
        {
          result.atscPilot = atscPilot->metrics();
          result.atscPilotProjection = atscPilotProjectionMetrics;
          result.atscReferenceEffective = atscPilotProjectionMetrics &&
            atscPilotProjectionMetrics->applied ? "pilot_aided" : "raw";
          result.atscReferenceReason = atscRemodulationMetrics ?
            atscRemodulationMetrics->reason : "remodulation_not_observed";
        }
        else
        {
          result.atscReferenceEffective = "raw";
          result.atscReferenceReason = atscRemodulationMetrics ?
            atscRemodulationMetrics->reason : "remodulation_not_observed";
        }
      }
      result.atscRemodClutterGuardUsedRaw = residentExecuted
        ? (residentConfiguration &&
           ((residentConfiguration->reference.atscRemodClutterUseRaw &&
             result.atscReferenceEffective == "atsc_remodulation") ||
            (residentConfiguration->reference.atscRemodClutterAuto &&
             ((residentProducts && residentProducts->clutterGuardUsedRaw) ||
              residentClutterGuardUsedRaw))))
        : lastClutterGuardUsedRaw;
      result.atscRemodClutterDeltaCcrDb = residentExecuted
        ? ((residentProducts && residentProducts->clutterGuardDeltaCcrDb)
             ? residentProducts->clutterGuardDeltaCcrDb
             : residentClutterGuardDeltaCcrDb)
        : lastClutterDeltaCcrDb;
      atscRemodulationMetrics.reset();
    }
    else if (atscPilot)
    {
      auto* activeResidentAtsc = (residentProducts && residentProducts->atsc)
        ? &*residentProducts->atsc
        : (residentExecuted && residentAtscReceipt ? &*residentAtscReceipt : nullptr);
      if(activeResidentAtsc){
        if(!residentPilotGroupDelay)throw std::logic_error("ATSC acquisition group delay absent");
        activeResidentAtsc->stampQuality(first,decimation,*residentPilotGroupDelay);
        result.atscPilot=activeResidentAtsc->quality;
        atscPilotProjectionMetrics=activeResidentAtsc->projection;
      }else result.atscPilot=atscPilot->metrics();
      result.atscPilotProjection = atscPilotProjectionMetrics;
      result.atscReferenceEffective = atscPilotProjectionMetrics &&
        atscPilotProjectionMetrics->applied ? "pilot_aided" : "raw";
      result.atscReferenceReason = atscPilotProjectionMetrics ?
        atscPilotProjectionMetrics->reason : "pilot_not_observed";
    }
    if (fmHdConditioner)
    {
      RadarFrame::FmHdReferenceTelemetry fmTelemetry;
      fmTelemetry.configured = true;
      fmTelemetry.hdEnabled = config.fmHdReference.hdEnabled;
      fmTelemetry.hdRateEligible = config.fmHdReference.hdEnabled && definition.outputRateHz >= 400000u;
      fmTelemetry.remodulateEca = config.fmHdReference.remodulateReferenceForEca;
      fmTelemetry.blockFftSize = config.fmHdReference.blockFftSize;
      fmTelemetry.maxHdBoostDb = config.fmHdReference.maxHdBoostDb;
      if (residentExecuted && residentConfiguration &&
          residentConfiguration->reference.fmHdConditioning.enabled)
      {
        fmTelemetry.backend = "gpu-resident";
        const bool fromProducts = residentProducts && residentProducts->fmHdMetricsAvailable;
        const bool hasMetrics = fromProducts || residentFmHd.available;
        const bool detailed = fromProducts ? residentProducts->fmHdDetailed : residentFmHd.detailed;
        if (hasMetrics && detailed)
        {
          const bool applied = fromProducts ? residentProducts->fmHdApplied : residentFmHd.applied;
          const uint8_t mask = fromProducts ? residentProducts->fmHdActiveSubbandMask : residentFmHd.mask;
          const bool peakValid = fromProducts ? residentProducts->fmHdPeakSnrValid : residentFmHd.peakSnrValid;
          fmTelemetry.applied = applied;
          fmTelemetry.status = applied ? "applied" : "passthrough";
          fmTelemetry.detailedMetrics = true;
          fmTelemetry.hdActiveSubbandMask = mask;
          uint32_t activeCount = 0;
          for (uint32_t b = 0; b < conditioning::FmHdReferenceConditioner::kNumHdSubbands; ++b)
            if (mask & (1u << b)) ++activeCount;
          fmTelemetry.hdActiveSubbands = activeCount;
          fmTelemetry.analogAmVarBefore = fromProducts ? residentProducts->fmHdAnalogAmVarBefore : residentFmHd.amVarBefore;
          fmTelemetry.analogAmVarAfter = fromProducts ? residentProducts->fmHdAnalogAmVarAfter : residentFmHd.amVarAfter;
          fmTelemetry.hdPeakSnrDb = (activeCount > 0 && peakValid) ? (fromProducts ? residentProducts->fmHdPeakSnrDb : residentFmHd.peakSnrDb) : 0.0;
        }
        else
        {
          fmTelemetry.applied = std::nullopt;
          fmTelemetry.status = "gpu_resident_unverified";
        }
      }
      else if (fmHdConditionerMetrics)
      {
        fmTelemetry.applied = fmHdConditionerMetrics->applied;
        fmTelemetry.backend = "cpu";
        fmTelemetry.status = fmHdConditionerMetrics->applied ? "applied" : "passthrough";
        fmTelemetry.detailedMetrics = true;
        fmTelemetry.hdActiveSubbandMask = fmHdConditionerMetrics->activeSubbandMask;
        uint32_t activeCount = 0;
        double peakSnr = -100.0;
        for (uint32_t b = 0; b < conditioning::FmHdReferenceConditioner::kNumHdSubbands; ++b)
        {
          if (fmHdConditionerMetrics->activeSubbandMask & (1u << b))
          {
            ++activeCount;
            peakSnr = std::max(peakSnr, fmHdConditionerMetrics->subbandSnrDb[b]);
          }
        }
        fmTelemetry.hdActiveSubbands = activeCount;
        fmTelemetry.analogAmVarBefore = fmHdConditionerMetrics->analogEnvelopeVarianceBefore;
        fmTelemetry.analogAmVarAfter = fmHdConditionerMetrics->analogEnvelopeVarianceAfter;
        fmTelemetry.hdPeakSnrDb = activeCount > 0 ? peakSnr : 0.0;
      }
      else
      {
        fmTelemetry.applied = false;
        fmTelemetry.backend = "none";
        fmTelemetry.status = "inactive";
      }
      result.fmHdReference = std::move(fmTelemetry);
      fmHdConditionerMetrics.reset();
    }
    result.trackerMinimumSnrDb = config.trackerMinimumSnrDb;
    result.trackerMinimumSnrOverridden =
      config.trackerMinimumSnrDbByIlluminator.count(definition.id) != 0;
    result.map = std::move(map);
    result.residentFusionExecuted = residentFusion;
    result.residentProducts = std::move(residentProducts);
    if (result.residentProducts) result.manifoldEvidence = result.residentProducts->manifoldEvidence;
    result.detections = std::move(residentDetections);
    if (atscPilot)
    {
      atscPilot->reset();
      atscPilotProjectionMetrics.reset();
    }
    if (residentExecuted || config.accelerationMode == "gpu-resident" ||
        (!acceleration && residentAttempted))
    {
      result.acceleration = residentStatus;
      result.clutterAcceleration = residentStatus;
      result.acceleration.gpuExecutionBackend = result.clutterAcceleration.gpuExecutionBackend =
        residentGpuCompleted ? "vulkan-resident" : "";
      result.clutterGpuExecuted = result.ambiguityGpuExecuted = residentGpuCompleted;
      result.clutterCpuExecuted = result.ambiguityCpuExecuted = !residentExecuted;
      if (residentExecuted) {
        const bool haveClutter = (result.residentProducts && result.residentProducts->clutterEnergyAvailable) ||
          residentClutterEnergyAvailable;
        const double refMean = (result.residentProducts && result.residentProducts->clutterEnergyAvailable)
          ? result.residentProducts->clutterRefMean : residentClutterRefMean;
        const double preMean = (result.residentProducts && result.residentProducts->clutterEnergyAvailable)
          ? result.residentProducts->clutterPreMean : residentClutterPreMean;
        const double postMean = (result.residentProducts && result.residentProducts->clutterEnergyAvailable)
          ? result.residentProducts->clutterPostMean : residentClutterPostMean;
        result.clutterMetrics = haveClutter
          ? computeClutterMetricsFromMeans(
              refMean, preMean, postMean,
              static_cast<uint32_t>(config.surveillanceChannels.size()),
              !config.arrayReference)
          : RadarFrame::ClutterCancellationMetrics{};
      } else {
        result.clutterMetrics = clutterMetrics;
      }
    }
    else if (acceleration)
    {
      result.acceleration = acceleration->status();
      result.clutterAcceleration = acceleration->clutterStatus();
      if (config.accelerationMode == "auto" && config.stages.clutter) {
        // This owner deliberately omits portable clutter geometry in AUTO.
        // Publish that route decision instead of implying missing config.
        result.clutterAcceleration.state = "selected";
        result.clutterAcceleration.reason =
          "AUTO selected CPU clutter to avoid the portable GPU filtered-IQ round trip";
      }
      if (residentAttempted && !residentFrontend) {
        result.acceleration.reason += "; " + residentStatus.reason;
        result.clutterAcceleration.reason += "; " + residentStatus.reason;
      }
      result.clutterGpuExecuted = clutterGpuExecuted;
      result.clutterCpuExecuted = clutterCpuExecuted;
      result.clutterMetrics = clutterMetrics;
      result.ambiguityGpuExecuted = acceleration->ambiguityGpuExecuted();
      result.ambiguityCpuExecuted = acceleration->ambiguityCpuExecuted();
    }
    else
    {
      result.acceleration.requested = "cpu";
      result.acceleration.active = "cpu";
      result.acceleration.state = "selected";
      result.clutterAcceleration = result.acceleration;
      result.clutterGpuExecuted = false;
      result.clutterCpuExecuted = clutterCpuExecuted;
      result.clutterMetrics = clutterMetrics;
      result.ambiguityGpuExecuted = false;
      result.ambiguityCpuExecuted = true;
    }
    result.slidingEcaMetrics = lastSlidingEcaMetrics;
    lastSlidingEcaMetrics.reset();
    return staged;
  }

  CompletedProduct complete_processed_cpi(StagedCpi staged)
  {
    // Only this ordered product task may access temporal/detector/tracker
    // state. Every frontend-owned value it needs was captured before launch.
    CompletedProduct completed;
    completed.position = staged.position;
    completed.multiChannelSnapshot = std::move(staged.multiChannelSnapshot);
    auto result = std::move(staged.frame);
    stream_profile::WorkScope profile(productProfile, result.firstInputSample,
      staged.position.epoch, result.frequencyHz);
    if(result.residentProducts&&result.residentProducts->fixedPublication){
      result.detections=std::make_unique<Detection>(std::vector<double>{},std::vector<double>{},std::vector<double>{});
      result.tracks=std::make_unique<Track>();result.trackerDiagnostics=result.residentProducts->trackerDiagnostics;
      result.residentTemporalExecuted=true;profile.completed();
      completed.frame = std::move(result);
      return completed;
    }
    if (staged.selectedProjectionOnly) {
      // The pre-temporal observer already consumed the immutable selected
      // winner/fallback/beam products.  Construction forbids every normal
      // map consumer on this offline route, so running ProductStages here
      // would only recreate the intentionally omitted host CAF path.
      result.detections = std::make_unique<Detection>(
        std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
      result.tracks = std::make_unique<Track>();
      profile.completed();
      completed.frame = std::move(result);
      return completed;
    }
    auto& map = result.map;
    pipeline::Products processed;
    detection::CoherentIntegrationInput coherentInput;
    coherentInput.complex = staged.coherentComplex.get();
    coherentInput.importedCaf=staged.importedCaf?&*staged.importedCaf:nullptr;
    coherentInput.complexOwner = staged.coherentComplex;
    coherentInput.beams = staged.coherentBeams.empty() ? nullptr : &staged.coherentBeams;
    coherentInput.channelMaps = staged.coherentChannelMaps.empty() ? nullptr :
      &staged.coherentChannelMaps;
    coherentInput.spatialWeights = staged.coherentSpatialWeights.empty() ? nullptr :
      &staged.coherentSpatialWeights;
    coherentInput.spatialBeams = staged.coherentSpatialBeams;
    coherentInput.spatialChannels = staged.coherentSpatialChannels;
    coherentInput.pilot = staged.coherentPilot;
    coherentInput.captureSampleRateHz = captureRate;
    coherentInput.referenceConditioningIdentity = staged.coherentConditioningIdentity;
    CfarDetector1D::Trials observedTrials;
    const std::vector<uint32_t>* temporalBeams = nullptr;
    std::function<uint32_t(uint32_t, uint32_t)> spatialAt;
    if (!staged.coherentBeams.empty()) {
      if (staged.coherentBeams.size() != uint64_t(map->get_nRows()) * map->get_nCols())
        throw std::runtime_error("Selected coherent beam identities do not match the canonical map");
      temporalBeams = &staged.coherentBeams;
      const auto columns = map->get_nCols();
      spatialAt = [&, columns](uint32_t row, uint32_t column) {
        return staged.coherentBeams.at(uint64_t(row) * columns + column);
      };
    }
    const bool runTrackerNow = !deferTrackerForCoLocated;
    // Single-lane causal chirp decoration now executes inside ProductStages::track()
    // using its owned output.integration (zero moved-from capture risk; Astra #2 & #5).
    const auto processCanonicalProducts = [&] {
      return products->process(map, staged.position, true, {}, temporalBeams, spatialAt,
        staged.qualification ? &observedTrials : nullptr, &stages->executor(), &coherentInput,
        runTrackerNow);
    };
    const bool gpuOrdinaryForMcc =
      usesGpuOrdinaryForMcc(config, bool(coherentFusion), bool(qualificationObserver)) &&
      bool(result.residentProducts) &&
      !result.residentProducts->fixedPublication &&
      bool(result.detections);
    const bool canonicalDetector = !result.residentProducts ||
      (!gpuOrdinaryForMcc &&
       config.advanced.trackBeforeDetect && config.advanced.coherentIntegration.enabled &&
       (config.replayPrimaryParity || qualificationObserver || config.accelerationMode != "gpu-resident" ||
        config.advanced.coherentIntegration.enabled) &&
       usesCanonicalProductOwner(config.advanced));
    // Spatial resident products own serialized detections and private tracker
    // state. Their empty host placeholders are not native primary evidence.
    const bool canonicalPrimaryProducts = canonicalDetector || bool(result.detections);
    const auto productStagesStart = CostClock::now();
    if (canonicalDetector) {
      processed = processCanonicalProducts();
      completed.trackerDeferred = !runTrackerNow;
      if (result.residentProducts) {
        result.residentProducts->trackerOnHost = true;
        // Publication must consume this owner's products, including when an
        // unavailable phase bank selected the power fallback for this CPI.
        result.residentProducts->detections.clear();
        result.residentProducts->tracks.clear();
      }
    } else {
      processed = takeResidentHostProducts(result);
      completed.trackerDeferred = !runTrackerNow;
      if (processed.detections) {
        result.residentProducts->trackerOnHost = true;
        if (runTrackerNow) {
          processed = products->track(map, staged.position, std::move(processed));
          if (processed.tracks)
            result.residentProducts->tracks = processed.tracks->to_json(staged.position.timestampMs);
        } else {
          result.residentProducts->detections.clear();
          result.residentProducts->tracks.clear();
        }
      } else {
        processed.detections = std::make_unique<Detection>(
          std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
        processed.tracks = std::make_unique<Track>();
      }
    }
    result.inputProcessing.productStagesMs = elapsedMs(productStagesStart);
    if (staged.qualification) {
      const auto& identity = *staged.qualification;
      if (!canonicalDetector) {
        if(config.stages.detection&&!staged.residentDetectorObserved)
          throw std::runtime_error("Resident replay lacks evaluated detector population");
        qualificationObserver->detector(identity,config.stages.detection,
          config.stages.detection&&(!processed.integration||processed.integration->ready),
          "vulkan-resident",staged.residentEvaluated,staged.residentCfar);
      } else qualificationObserver->detector(identity,config.stages.detection,
        config.stages.detection&&(!processed.integration||processed.integration->ready),
        products->temporalAccelerated() ? "vulkan-temporal" : "cpu",
        observedTrials.evaluated,observedTrials.accepted,observedTrials.nonfinite);
      if (config.stages.detection && !processed.detections)
        throw std::runtime_error("Qualification replay lacks complete candidate output");
      if (processed.detections)
        qualificationObserver->temporalScores(identity,*processed.detections);
    }
    if (!completed.trackerDeferred && replayBirthReceipts && config.stages.tracking &&
        (canonicalDetector || (result.residentProducts && result.residentProducts->trackerOnHost))) {
      std::fprintf(stderr, "VW_REPLAY_TRACKER owner=%p lane=%s epoch=%llu first=%llu end=%llu host=1 initiated=%llu\n",
        static_cast<void*>(&products->tracker), definition.id.c_str(),
        static_cast<unsigned long long>(staged.position.epoch),
        static_cast<unsigned long long>(staged.position.first),
        static_cast<unsigned long long>(staged.position.end),
        static_cast<unsigned long long>(products->tracker.frame_diagnostics().initiated));
    }
    result.detectorIntegration = std::move(processed.integration);
    result.trackerDiagnostics = completed.trackerDeferred
      ? TrackerFrameDiagnostics{}
      : (result.residentProducts && !result.residentProducts->trackerOnHost ?
          result.residentProducts->trackerDiagnostics : products->tracker.frame_diagnostics());
    result.residentTemporalExecuted = !canonicalDetector &&
      result.detectorIntegration && result.detectorIntegration->availableCpis > 0;
    if (products->temporalAccelerated()) result.temporalDevice = products->temporalDevice();
    result.detections = std::move(processed.detections);
    result.tracks = std::move(processed.tracks);
    if (!staged.manifoldMaps.empty()) {
      std::vector<Map<std::complex<double>>*> maps;
      for (const auto& source : staged.manifoldMaps) maps.push_back(source.get());
      result.manifoldEvidence = manifold_evidence::cpu(staged.publicationTimestamp,
        definition.frequencyHz, definition.outputRateHz, *result.detections, maps,
        staged.referenceWeights, staged.actualGainDb);
    }
    if (!result.detections) result.detections = std::make_unique<Detection>(
      std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    if (!result.tracks) result.tracks = std::make_unique<Track>();
    if (config.replayPrimaryParity) {
      // Hash the actual current map even before temporal support matures.
      // Product-stage execution is independently checked by the paired runner.
      const bool qualifiedGpuMap =
        (config.accelerationMode == "gpu" || config.accelerationMode == "gpu-resident") &&
        result.ambiguityGpuExecuted && !result.ambiguityCpuExecuted &&
        result.acceleration.state == "ready";
      analysis::require_native_primary_products(config.offlineReplay, config.accelerationMode,
        bool(result.map), qualifiedGpuMap, canonicalPrimaryProducts);
      result.primaryParityJson = "{\"schema\":\"native-primary-bytes-v1\",\"map\":\"" +
        analysis::native_map_sha256(*result.map) +
        "\",\"detection\":\"" + result.detections->primary_sha256() + "\",\"track\":\"" +
        result.tracks->primary_sha256() + "\"}";
    }
    if (result.detectorIntegration && result.detectorIntegration->window.newestSequence > 0) {
      completed.evidenceEpoch = result.detectorIntegration->window.epoch;
      completed.evidenceSequence = result.detectorIntegration->window.newestSequence;
    } else if (products && products->singleCpiEvidence().newestSequence > 0) {
      completed.evidenceEpoch = products->singleCpiEvidence().epoch;
      completed.evidenceSequence = products->singleCpiEvidence().newestSequence;
    } else if (completed.multiChannelSnapshot) {
      completed.evidenceEpoch = std::max<uint64_t>(1u, completed.multiChannelSnapshot->captureEpoch);
      completed.evidenceSequence = completed.multiChannelSnapshot->sequence;
    } else {
      completed.evidenceEpoch = std::max<uint64_t>(1u, staged.position.epoch);
    }
    profile.completed();
    completed.frame = std::move(result);
    return completed;
  }

  void queue_processed_cpi(uint64_t first,
      std::unique_ptr<Map<std::complex<double>>> phase = {},
      std::shared_ptr<const PhaseSnapshot> compactPhase = {})
  {
    auto staged = std::make_shared<StagedCpi>(stage_processed_cpi(first, std::move(phase), std::move(compactPhase)));
    // N+1 owns its immutable map and diagnostics before we join N. Only then
    // may N+1 enter the same ordered temporal/detector/tracker owner.
    collectPending();
    completedProduct.reset();
    pendingPublication = staged->frame.publicationSequence;
    const auto queued = CostClock::now();
    auto priorBarrier = priorFinalizeBarrier;
    pendingProduct = productExecutor->submit([this, staged, queued, priorBarrier] {
      if (priorBarrier.valid()) priorBarrier.wait();
      const auto started = CostClock::now();
      auto done = complete_processed_cpi(std::move(*staged));
      done.frame.inputProcessing.productQueueMs =
        std::chrono::duration<double, std::milli>(started - queued).count();
      done.frame.inputProcessing.productTaskMs = elapsedMs(started);
      completedProduct = std::move(done);
    });
  }

  void reject(uint64_t first, std::string reason)
  {
    waitPriorFinalize();
    collectPending();
    if (qualificationObserver)
      qualificationObserver->rejected(qualificationFrame(first), reason);
    ++health.rejectedCpis;
    ++health.consecutiveFaults;
    health.lastFaultTimestampMs = multi_illuminator::lane_health_wall_ms();
    health.healthState = health.consecutiveFaults >= 3 ? "isolated" : "degraded";
    health.hasLastCpi = true;
    health.lastAccepted = false;
    health.lastFirstInputSample = first;
    health.lastEndInputSample = first + uint64_t(samples - 1) * decimation;
    health.lastReason = std::move(reason);
  }
};

RadarBank::~RadarBank()
{
  // Join while all lane state and both executors still exist.
  for (auto& context : contexts_) context->discardPending();
}

void RadarBank::setNativeCafObserver(NativeCafObserver observer)
{
  if (inputStarted_)
    throw std::logic_error("Cannot replace the native CAF observer after input");
  for (const auto& context : contexts_) {
    if (!context->config.nativeCafSelectedProjectionOnly) continue;
    if (!observer || !context->residentFrontend || !context->residentConfiguration ||
        context->residentConfiguration->fusion.mode == resident::FusionMode::noncoherent ||
        !(context->residentConfiguration->presence & resident::bit(resident::Section::selectedComplex)))
      throw std::logic_error(
        "Selected projection-only observer requires the qualified resident selected-complex producer");
  }
  for (auto& context : contexts_) {
    context->nativeObserver = observer;
    if (observer && context->residentFrontend) context->residentFrontend->enableNativeCafObserver();
  }
}

void RadarBank::setQualificationObserver(
  std::shared_ptr<qualification_observer::Observer> observer)
{
  if(inputStarted_||!config_.offlineReplay||!observer)
    throw std::logic_error("Qualification observer requires offline replay before input");
  for(auto& context:contexts_){
    context->qualificationObserver=observer;
    if(context->residentFrontend)context->residentFrontend->enableReplayObserver(true,true,observer->observesClutter());
  }
}

struct RadarBank::CoLocatedCombinerGroup {
  struct PendingContinuation {
    integration::MultiChannelCoherentCombiner::MultiLaneContinuationPrior prior;
    std::shared_ptr<const integration::CausalContinuationCohort> cohort;
    uint32_t totalDepth = 2;
    bool unionNoncoherent = false;
  };
  struct PendingColocatedCue {
    integration::MultiChannelCoherentCombiner::MultiLaneContinuationPrior prior;
    uint32_t totalDepth = 8;
    bool unionNoncoherent = false;
  };
  struct Pending3dCue {
    uint64_t captureEpoch = 0;
    uint64_t frozenEndSample = 0;
    uint64_t dueSequence = 0;
    uint32_t segments = 4;
    uint32_t segmentDepth = 2;
    uint32_t plannedCueCount = 1;
    uint64_t totalSearchedHypotheses = 1;
    double gateDelayHalfKm = 0.5;
    double gateDopplerHalfHz = 6.0;
    double delayStepKm = 0.10;
    double dopplerStepHz = 2.0;
    double gateFamilyPfa = 0.0;
    integration::MultiChannelCoherentCombiner::KinematicHypothesis centerDueHyp{};
    double corrDelayDoppler = 0.0;
    bool useMahalanobisEllipse = false;
  };
  std::vector<std::size_t> laneIndices;
  std::unique_ptr<integration::MultiChannelCoherentCombiner> combiner;
  std::vector<PendingContinuation> pendingContinuations;
  std::vector<PendingColocatedCue> pendingColocatedCues;
  std::vector<Pending3dCue> pending3dCues;
  bool hasTxEnu = false;
  std::array<double, 3> txEnuKm{0.0, 0.0, 0.0};
  uint64_t latestEpoch = 0;
  uint64_t latestSequence = 0;
  uint64_t latestFirstSample = 0;
  uint64_t latestEndSample = 0;
  uint64_t latestHopSamples = 0;
  uint64_t lastFrozenEpoch = 0;
  uint64_t lastFrozenSequence = 0;
  uint64_t lastColocCueFrozenEpoch = 0;
  uint64_t lastColocCueFrozenSequence = 0;
  uint64_t last3dCueFrozenEpoch = 0;
  uint64_t last3dCueFrozenSequence = 0;
  uint64_t fallbackSequence = 0;
};

RadarBank::RadarBank(uint32_t captureRateHz,
  std::size_t channelCount,
  const std::vector<iq::SignalDefinition>& illuminators,
  RadarConfig config, Acceleration::BackendFactory backendFactory)
  : captureRateHz_(captureRateHz), channelCount_(channelCount),
    config_(std::move(config))
{
  if (!captureRateHz_ || !channelCount_ || illuminators.empty() ||
      !std::isfinite(config_.cpiSeconds) || config_.cpiSeconds <= 0)
    throw std::invalid_argument("Multi-illuminator radar configuration is empty");
  config_.stages.validate();
  for (const auto& lane : illuminators)
    if (lane.frontendPlan) lane.frontendPlan->validate(captureRateHz_, channelCount_, lane);
  validateAdvancedFeatures(config_.advanced);
  const auto laneMatches = [&](const std::string& id) {
    return std::count_if(illuminators.begin(), illuminators.end(),
      [&](const auto& lane) { return lane.id == id; });
  };
  if (!std::isfinite(config_.trackerMinimumSnrDb) ||
      config_.trackerMinimumSnrDb < -100 || config_.trackerMinimumSnrDb > 100)
    throw std::invalid_argument("Multi-illuminator tracker birth SNR is invalid");
  for (const auto& threshold : config_.trackerMinimumSnrDbByIlluminator)
    if (laneMatches(threshold.first) != 1 || !std::isfinite(threshold.second) ||
        threshold.second < -100 || threshold.second > 100)
      throw std::invalid_argument("Per-illuminator tracker birth SNR is invalid");
  if (config_.experimentalFmReferenceQualityFilter &&
      std::none_of(illuminators.begin(), illuminators.end(),
        [](const auto& lane) { return lane.standard == "FM"; }))
    throw std::invalid_argument(
      "Experimental FM reference quality filtering requires an FM lane");
  const std::size_t available = blah2::available_cpu_threads();
  const std::size_t outerMaximum = std::min(
    std::max<std::size_t>(1, available - 1), illuminators.size());
  const std::size_t outerWorkers = config_.laneWorkers ?
    std::min(config_.laneWorkers, outerMaximum) : outerMaximum;
  // Frontend and temporal work share each lane's bounded pool; overlap does
  // not allocate another inner DSP pool or increase this FFT worker budget.
  const std::size_t fftWorkers = cap_fft_threads_for_lanes(8, outerWorkers, available);
  const std::size_t legacyClutterSlots = configured_clutter_worker_slots();
  const std::size_t totalClutterWorkers = configured_clutter_total_worker_budget();
  const auto clutterWorkerSlots = resolve_clutter_worker_slots(illuminators.size(),
    legacyClutterSlots, totalClutterWorkers, available);
  const std::size_t frontendWorkers = config_.stages.clutter ?
    std::accumulate(clutterWorkerSlots.begin(), clutterWorkerSlots.end(), std::size_t{}) :
    outerWorkers;
  const std::size_t temporalWorkers = cap_temporal_threads_for_overlap(
    fftWorkers, outerWorkers, std::max(frontendWorkers, outerWorkers), available);
  auto laneConfig = config_;
  laneConfig.workers = std::max<std::size_t>(1,
    std::min(config_.workers, fftWorkers));

  // Resolve selected-beam multi-channel input availability BEFORE reserving
  // hybrid MCC / 3D processing state or PFA budget shares. When coherentFusion
  // is configured without allowUncalibratedSelectedBeam, no exact-F snapshot
  // can enter the combiner, so ordinary + single-lane causalV2 must remain intact.
  // H7: Retain selected-beam statistical admission boundary independently of bearing manifold availability.
  const bool multiChannelInputEligible =
    config_.multiChannelCoherent.enabled &&
    (!config_.coherentFusion.has_value() ||
     config_.multiChannelCoherent.allowUncalibratedSelectedBeam);
  multiChannelInputEligible_ = multiChannelInputEligible;

  using Combiner = integration::MultiChannelCoherentCombiner;
  std::vector<Combiner::LaneDescriptor> mcDescriptors;
  std::vector<std::vector<std::size_t>> mcGroups;
  const auto& rxLoc = config_.manifoldIdentity.receiverLocation;
  const bool rxLocValid =
    std::isfinite(rxLoc[0]) && std::isfinite(rxLoc[1]) && std::isfinite(rxLoc[2]) &&
    (std::abs(rxLoc[0]) > 1e-6 || std::abs(rxLoc[1]) > 1e-6) &&
    std::abs(rxLoc[0]) <= 90.0 && std::abs(rxLoc[1]) <= 180.0;
  if (config_.multiChannelCoherent.enabled && !illuminators.empty()) {
    mcDescriptors.reserve(illuminators.size());
    for (const auto& ill : illuminators) {
      Combiner::LaneDescriptor d;
      d.laneId = ill.id;
      d.frequencyHz = ill.frequencyHz;
      d.sampleRateHz = ill.outputRateHz;
      if (ill.transmitterLocation) {
        d.transmitter.latitudeDeg = (*ill.transmitterLocation)[0];
        d.transmitter.longitudeDeg = (*ill.transmitterLocation)[1];
        d.transmitter.altitudeM = (*ill.transmitterLocation)[2];
        d.transmitter.valid = true;
      }
      mcDescriptors.push_back(std::move(d));
    }
    mcGroups = Combiner::groupCoLocatedLanes(
      mcDescriptors, config_.multiChannelCoherent.coLocationRadiusM);
    if (config_.multiChannelCoherent.causalContinuationHybrid) {
      // Place co-located groups (size >= 2) first, then every remaining standalone
      // lane as a size-1 group so single-tower and single-lane radars all receive
      // Hybrid 4x2 causal continuation.
      std::vector<std::vector<std::size_t>> orderedGroups;
      std::vector<bool> placed(mcDescriptors.size(), false);
      for (auto& g : mcGroups) {
        if (g.size() >= 2) {
          for (const std::size_t idx : g) placed[idx] = true;
          orderedGroups.push_back(std::move(g));
        }
      }
      for (std::size_t i = 0; i < mcDescriptors.size(); ++i) {
        if (!placed[i]) orderedGroups.push_back({i});
      }
      mcGroups = std::move(orderedGroups);
    } else if (mcGroups.empty()) {
      for (std::size_t i = 0; i < mcDescriptors.size(); ++i) mcGroups.push_back({i});
    }

    if (multiChannelInputEligible &&
        config_.multiChannelCoherent.causalContinuationHybrid &&
        config_.multiChannelCoherent.crossTower3dCueing && rxLocValid) {
      std::size_t geolocatedGroups = 0;
      for (const auto& g : mcGroups) {
        if (!g.empty() && illuminators[g.front()].transmitterLocation.has_value())
          ++geolocatedGroups;
      }
      if (geolocatedGroups >= 3) {
        crossTower3dCueingActive_ = true;
      }
    }
  }

  // Astra #14: Resolve all PFA shares once across ordinary per-cell detection,
  // continuation cohorts, co-located partner cues, and cross-tower 3D cues.
  // When both single-lane causalV2 and hybrid MCC are active, hybrid MCC owns
  // the single 25% continuation share across every lane (co-located and
  // standalone). Validate single-lane admission up front, refuse incompatible
  // single-lane observers (dyadic / pinned GPU reduction), and disable
  // duplicate single-lane causalV2 on laneConfig so both GPU ordinary CFAR and
  // CPU ProductStages execute ordinary CFAR at bankPfaShares.ordinary * pfa
  // with zero double-spending and exact CPU/GPU parity.
  const bool causalV2Enabled =
    config_.advanced.coherentIntegration.enabled &&
    config_.advanced.coherentIntegration.policy ==
      detection::CoherentResearchPolicy::causalContinuationV2;
  const bool hybridEnabled =
    multiChannelInputEligible &&
    config_.multiChannelCoherent.causalContinuationHybrid;
  if (hybridEnabled && config_.advanced.coherentIntegration.dyadicExpiryObservation)
    throw std::invalid_argument(
      "dyadic_expiry_observation is incompatible with multi_channel_coherent.causal_continuation_hybrid");
  if (hybridEnabled && config_.advanced.coherentIntegration.requireGpuReduction)
    throw std::invalid_argument(
      "requireGpuReduction is incompatible with multi_channel_coherent.causal_continuation_hybrid");
  const auto bankPfaShares = resolveMultiIlluminatorPfaShares(
    causalV2Enabled, hybridEnabled, false, crossTower3dCueingActive_,
    config_.multiChannelCoherent.crossTower3dCueingPfaFraction);
  crossTower3dPfaFraction_ = bankPfaShares.crossTower3dCue;
  if (mccHybridSupersedesSingleLaneCausalV2(config_, multiChannelInputEligible)) {
    detection::validateCoherentResearchAdmission(
      config_.advanced.coherentIntegration, config_.offlineReplay, false);
    if (!config_.stages.detection || !config_.advanced.trackBeforeDetect ||
        !track_before_detect::validMaximum(config_.advanced.detectorIntegrationCpis))
      throw std::invalid_argument(
        "Phase-coherent qualification requires configured four/eight-CPI temporal detection");
    if (!config_.coherentFusion && config_.surveillanceChannels.size() != 1)
      throw std::invalid_argument(
        "Coherent integration requires single-surveillance or coherent-beam-bank geometry");
    laneConfig.advanced.coherentIntegration.enabled = false;
    laneConfig.pfa = config_.pfa * bankPfaShares.ordinary;
  } else if (hybridEnabled) {
    laneConfig.pfa = config_.pfa * bankPfaShares.detectorPfaScale;
  }
  contexts_.reserve(illuminators.size());
  std::shared_ptr<resident::LaneBudget> residentBudget;
  bool residentSelectable = config_.accelerationMode == "gpu-resident";
  const bool residentRequired = requiresResidentProducts(config_.advanced)||config_.fixedPublicationSourceEpoch||
    (!config_.offlineReplay&&config_.accelerationMode=="gpu-resident");
  (void)selectRequiredResidentRoute(config_.accelerationMode, residentRequired);
  std::string residentDevice = config_.accelerationDevice;
#ifdef VECTORWARP_RESIDENT_GPU
  constexpr bool residentBuilt = true;
#else
  constexpr bool residentBuilt = false;
#endif
  if (residentRequired && !residentBuilt)
    throw std::invalid_argument("Selected radar features require a qualified resident backend; this cohort does not provide it");
  uint64_t effectiveAggregateBytes = config_.residentMemoryMaximumBytes;
  uint64_t queriedDeviceMemoryBytes = 0;
  if (config_.accelerationMode == "gpu-resident" ||
      ((config_.accelerationMode == "auto" || config_.accelerationMode == "gpu") && !backendFactory && residentBuilt)) {
    try {
      // Query the selected GPU before sizing the aggregate lane budget so 6-8 GiB
      // GPUs retain their physical 25% reserve (and unknown VRAM fails closed to
      // 6 GiB) while 128 GiB unified-memory GPUs unlock up to 64 GiB.
      if (config_.accelerationMode != "gpu-resident") {
        const auto selected = selectResidentGpuDeviceInfo(queryGpuDriverStatus(),
          config_.accelerationDevice);
        residentDevice = selected.id;
        queriedDeviceMemoryBytes = selected.memoryBytes;
      } else if (!backendFactory && residentBuilt) {
        try {
          queriedDeviceMemoryBytes = selectResidentGpuDeviceInfo(queryGpuDriverStatus(),
            config_.accelerationDevice).memoryBytes;
        } catch (const std::exception&) {
          queriedDeviceMemoryBytes = 0;
        }
      }
      residentSelectable = true;
    } catch (const std::exception& error) {
      if (config_.accelerationMode == "gpu-resident" || residentRequired) throw;
      std::cerr << "GPU resident capability unavailable reason=" << gpuDiagnosticString(error.what()) << '\n';
      // Portable-stage AUTO retains its own precise device/fallback receipt.
    }
  }
  if (!backendFactory)
    effectiveAggregateBytes = clampResidentAggregateBytes(effectiveAggregateBytes, queriedDeviceMemoryBytes);
  if (config_.sharedCaptureSource && config_.sharedCaptureSource->allocationLimitBytes() > 0)
    effectiveAggregateBytes = std::min(effectiveAggregateBytes, config_.sharedCaptureSource->allocationLimitBytes());
  if (config_.accelerationMode != "cpu") {
    residentBudget = std::make_shared<resident::LaneBudget>(uint32_t(illuminators.size()),
      config_.residentMaximumSessions, effectiveAggregateBytes);
    if (config_.sharedCaptureSource && config_.sharedCaptureSource->mappingBytes() > 0)
      residentBudget->reserveSharedMapping(config_.sharedCaptureSource->mappingBytes());
  }
  for (std::size_t lane = 0; lane < illuminators.size(); ++lane)
    contexts_.push_back(std::make_unique<Context>(captureRateHz_,
      channelCount_, illuminators[lane], laneConfig, backendFactory, residentBudget,
      uint32_t(contexts_.size()), residentSelectable, residentDevice, temporalWorkers,
      clutterWorkerSlots[lane]));
  executor_ = std::make_unique<utility::FixedExecutor>(outerWorkers);
  productExecutor_ = std::make_unique<utility::FixedExecutor>(outerWorkers);
  if (multiChannelInputEligible && !mcGroups.empty()) {
    const bool overlapsRemod = config_.sharedCaptureSource &&
      config_.multiChannelCoherent.causalContinuationHybrid &&
      std::any_of(contexts_.begin(), contexts_.end(), [](const auto& lane) {
        const auto& cfg = lane->residentConfiguration;
        return cfg && cfg->coherent.deviceSource && cfg->reference.hasAtscConditioning();
      });
    const auto mccWorkers = coherent_finalize_workers(available, overlapsRemod);
    mccExecutor_ = std::make_unique<utility::FixedExecutor>(mccWorkers);
  }
  for (auto& context : contexts_) {
    context->productExecutor = productExecutor_.get();
    // The frontend and ordered product owners already use separate bounded
    // executors.  Let CPI N products overlap CPI N+1 frontend work; serializing
    // the two cohorts adds a full product-bank delay to every live CPI and can
    // make an otherwise cadence-safe plan accumulate input.  Per-lane product
    // ordering remains protected by Context::collectPending().
  }
  if (config_.multiChannelCoherent.enabled && !mcGroups.empty()) {
    for (auto& groupIdx : mcGroups) {
      if (groupIdx.empty()) continue;
      auto& refCtx = *contexts_[groupIdx.front()];
      Combiner::Config mc;
      mc.maximumCpis = config_.multiChannelCoherent.causalContinuationHybrid ? 8u
        : std::max<uint32_t>(2u, std::min<uint32_t>(8u, config_.multiChannelCoherent.integrationDepth));
      if (mc.maximumCpis != 2 && mc.maximumCpis != 4 && mc.maximumCpis != 8)
        mc.maximumCpis = 2;
      mc.pfa = config_.pfa;
      mc.guardCells = uint32_t(std::max<int8_t>(0, refCtx.config.guardCells));
      mc.minimumGuardRangeKm = 0.25;
      mc.trainingCells = uint32_t(std::max<int8_t>(1, refCtx.config.trainingCells));
      mc.minimumDelayBin = refCtx.config.minimumDelay;
      mc.minimumAbsDopplerHz = refCtx.config.minimumDopplerHz;
      mc.useCoarsePriorGrid = false;
      mc.coLocationRadiusM = config_.multiChannelCoherent.coLocationRadiusM;
      mc.minimumPilotCoherence = config_.multiChannelCoherent.minimumPilotCoherence;
      mc.minimumPriorLaneSnrLinear = config_.multiChannelCoherent.minimumPriorLaneSnrLinear;
      mc.maximumSubthresholdCandidates = config_.multiChannelCoherent.maximumSubthresholdCandidates;
      mc.minimumSubthresholdSnrLinear = config_.multiChannelCoherent.minimumSubthresholdSnrLinear;
      mc.allowSparseGaps = config_.multiChannelCoherent.allowSparseGaps;
      mc.censorDegradedCpis = config_.multiChannelCoherent.censorDegradedCpis;
      mc.perSegmentStudentized = config_.multiChannelCoherent.perSegmentStudentized;
      std::vector<Combiner::LaneDescriptor> groupLanes;
      groupLanes.reserve(groupIdx.size());
      for (const std::size_t idx : groupIdx) groupLanes.push_back(mcDescriptors[idx]);
      CoLocatedCombinerGroup grp;
      grp.laneIndices = std::move(groupIdx);
      grp.combiner = std::make_unique<Combiner>(mc, std::move(groupLanes));
      if (rxLocValid) {
        multisiteCueTracker_.config.receiverOriginLatLonAltM = rxLoc;
        multisiteCueTracker_.config.hasReceiverOrigin = true;
        multisiteCueTracker_.config.receiverAltitudeKm = rxLoc[2] / 1000.0;
      }
      multisiteCueTracker_.config.enableTwoTowerBearingCue =
        config_.multiChannelCoherent.crossTowerTwoTowerBearingCueing;
      multisiteCueTracker_.config.enableTwoTowerTmaCue =
        config_.multiChannelCoherent.crossTowerTwoTowerTmaCueing;
      if (rxLocValid && !grp.laneIndices.empty() &&
          illuminators[grp.laneIndices.front()].transmitterLocation.has_value()) {
        grp.hasTxEnu = true;
        grp.txEnuKm = integration::ConfirmedMultisiteCueTracker::wgs84ToEnuKm(
          rxLoc, *illuminators[grp.laneIndices.front()].transmitterLocation);
      }
      coLocatedCombiners_.push_back(std::move(grp));
      if (multiChannelInputEligible &&
          (config_.multiChannelCoherent.feedTracker ||
           config_.multiChannelCoherent.causalContinuationHybrid) &&
          !coLocatedCombiners_.back().laneIndices.empty()) {
        refCtx.deferTrackerForCoLocated = true;
        if (config_.multiChannelCoherent.causalContinuationHybrid)
          refCtx.products->tracker.configureMaximumEvidenceDepth(8u);
      }
    }
  }
}

void RadarBank::prepareStartup()
{
  if (inputStarted_)
    throw std::logic_error("Cannot prepare multi-illuminator startup after input");
  if (startupPrepared_) return;
  // Qualify with the same bounded lane concurrency used by live processing.
  // Resident transactions use the aggregate lease; portable workers may
  // overlap within the lane executor and retain independent transaction locks.
  // Independent CPU oracles use those same already-budgeted lane workers. No
  // capture input is admitted until every lane has completed successfully.
  const auto started = std::chrono::steady_clock::now();
  executor_->parallel_for(contexts_.size(),
    [&](std::size_t lane) { contexts_[lane]->prepareStartup(); });
  const auto milliseconds = std::chrono::duration<double, std::milli>(
    std::chrono::steady_clock::now() - started).count();
  std::cout << "[StartupTiming] phase=radar-lane-qualification lanes="
    << contexts_.size() << " workers=" << executor_->size()
    << " elapsed_ms=" << milliseconds << '\n';
  if (config_.multiChannelCoherent.enabled) {
    std::cerr << mccConfigReceipt() << '\n';
  }
  startupPrepared_ = true;
}

bool RadarBank::tryBindAutomaticInputRoles(
  const std::vector<iq::SignalDefinition>& illuminators)
{
  if (!startupPrepared_ || inputStarted_ || illuminators.size() != contexts_.size())
    throw std::logic_error("Automatic lane roles must be bound before radar input");
  std::vector<std::vector<uint32_t>> orders(contexts_.size());
  for (std::size_t i = 0; i < contexts_.size(); ++i) {
    const auto& lane = illuminators[i];
    const auto& context = *contexts_[i];
    if (!lane.automaticInputRoles || !lane.hasInputRoles) continue;
    const auto& old = context.config;
    if (lane.referenceChannel == old.referenceChannel &&
        lane.surveillanceChannels == old.surveillanceChannels) continue;
    if (old.arrayReference || old.coherentFusion || old.advanced.residentDiagnostics ||
        old.surveillanceChannels.size() + 1 != channelCount_ ||
        lane.surveillanceChannels.size() != old.surveillanceChannels.size() ||
        (context.residentConfiguration && !old.sharedCaptureSource) ||
        (old.sharedCaptureSource && !old.sharedCaptureSource->supportsRoleBinding()))
      return false;
    const auto& prepared = context.definition;
    if (!prepared.automaticInputRoles || prepared.hasInputRoles ||
        lane.id != prepared.id || lane.standard != prepared.standard ||
        lane.atscReferenceMode != prepared.atscReferenceMode ||
        lane.transmitterLocation != prepared.transmitterLocation ||
        lane.detectionManifoldFile != prepared.detectionManifoldFile ||
        lane.bearingManifoldFile != prepared.bearingManifoldFile ||
        !prepared.frontendPlan || !lane.frontendPlan ||
        prepared.frontendPlan->sourceCenterHz() != lane.frontendPlan->sourceCenterHz() ||
        prepared.frontendPlan->isChannelized() != lane.frontendPlan->isChannelized())
      throw std::invalid_argument("Only automatic channel roles may change after preparation");
    prepared.frontendPlan->validate(captureRateHz_, channelCount_, lane);
    lane.frontendPlan->validate(captureRateHz_, channelCount_, lane);
    lane.frontendPlan->validateRoles({lane.referenceChannel}, lane.surveillanceChannels);
    auto& order = orders[i];
    order.resize(channelCount_);
    order.at(old.referenceChannel) = lane.referenceChannel;
    for (std::size_t s = 0; s < lane.surveillanceChannels.size(); ++s)
      order.at(old.surveillanceChannels[s]) = lane.surveillanceChannels[s];
    std::vector<bool> seen(channelCount_);
    for (const auto ch : order) {
      if (ch >= channelCount_ || seen[ch])
        throw std::invalid_argument("Automatic lane roles must partition physical channels");
      seen[ch] = true;
    }
  }
  for (std::size_t i = 0; i < contexts_.size(); ++i) {
    if (orders[i].empty()) continue;
    auto& context = *contexts_[i];
    const auto& lane = illuminators[i];
    if (context.config.sharedCaptureSource) {
      context.config.sharedCaptureSource->bindLaneInputOrder(i, orders[i]);
      context.physicalByResidentSlot = std::move(orders[i]);
    }
    context.config.referenceChannel = lane.referenceChannel;
    context.config.surveillanceChannels = lane.surveillanceChannels;
    for (std::size_t s = 0; s < lane.surveillanceChannels.size(); ++s)
      context.channels[s] = context.ownedChannels[lane.surveillanceChannels[s]].get();
    context.definition.hasInputRoles = true;
    context.definition.referenceChannel = lane.referenceChannel;
    context.definition.surveillanceChannels = lane.surveillanceChannels;
    context.definition.frontendPlan = lane.frontendPlan;
  }
  return true;
}

std::string RadarBank::mccConfigReceipt() const
{
  if (!config_.multiChannelCoherent.enabled) return {};
  const auto& mc = config_.multiChannelCoherent;
  const bool causalV2Enabled =
    config_.advanced.coherentIntegration.enabled &&
    config_.advanced.coherentIntegration.policy ==
      detection::CoherentResearchPolicy::causalContinuationV2;
  const bool hybridEnabled = multiChannelInputEligible_ && mc.causalContinuationHybrid;
  bool anyColocatedCueGroup = false;
  for (const auto& grp : coLocatedCombiners_) {
    if (grp.laneIndices.size() >= 2u && mc.colocatedCueing) {
      anyColocatedCueGroup = true;
      break;
    }
  }
  const auto shares = resolveMultiIlluminatorPfaShares(
    causalV2Enabled, hybridEnabled, anyColocatedCueGroup,
    crossTower3dCueingActive_, mc.crossTower3dCueingPfaFraction);
  const uint32_t effPriorDepth = (mc.priorDepth == 4u) ? 4u : 8u;
  const bool xcohActive = mc.crossLaneCoherent || mc.hybridSegmentMode == "mi_xcoh_4x2_chirp";
  const uint32_t effSteps = xcohActive
    ? std::clamp<uint32_t>(mc.crossLanePhaseSteps, 1u, 16u)
    : 0u;
  const uint32_t effDepth = (mc.integrationDepth == 8u || mc.integrationDepth == 4u)
    ? mc.integrationDepth : 2u;

  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << "[RadarBank][MCC] eligible=" << (multiChannelInputEligible_ ? 1 : 0)
      << " groups=" << coLocatedCombiners_.size() << '[';
  for (std::size_t gi = 0; gi < coLocatedCombiners_.size(); ++gi) {
    if (gi > 0) out << ',';
    const auto& lanes = coLocatedCombiners_[gi].laneIndices;
    for (std::size_t li = 0; li < lanes.size(); ++li) {
      if (li > 0) out << '+';
      if (lanes[li] < contexts_.size()) out << contexts_[lanes[li]]->definition.id;
    }
  }
  out << "] hybrid=";
  if (mc.causalContinuationHybrid) out << "1:" << mc.hybridSegmentMode;
  else out << "0:depth" << effDepth;
  out << " prior_depth=" << effPriorDepth
      << " xcoh_steps=" << effSteps
      << " cross_tower_3d=" << (mc.crossTower3dCueing ? 1 : 0)
      << '/' << (crossTower3dCueingActive_ ? 1 : 0)
      << std::fixed << std::setprecision(3)
      << " pfa_split=ord:" << shares.ordinary
      << ",cont:" << shares.primaryContinuation
      << ",coloc:" << shares.colocatedCue
      << ",cue3d:" << shares.crossTower3dCue;
  return out.str();
}

Detection::Evidence makeCueEvidence(uint64_t epoch, uint64_t seq, uint32_t totalDepth)
{
  Detection::Evidence ev{};
  ev.epoch = epoch;
  ev.newestSequence = seq;
  ev.depth = uint8_t(totalDepth);
  ev.bank = uint8_t(totalDepth == 8 ? 7 : totalDepth == 4 ? 6 : totalDepth == 2 ? 5 : 0);
  for (uint32_t a = 0; a < totalDepth && a < 8u && seq > a; ++a)
    ev.sequences[a] = seq - a;
  return ev;
}

std::optional<Detection::Evidence> makeContributingEvidence(
  uint64_t epoch, uint64_t curSeq, uint32_t nominalDepth,
  bool hasAgeZeroSupport, uint32_t contributingDepth,
  const std::array<uint64_t, 8>& contributingSequences)
{
  // Astra #3: Never grant fresh measurement credit to a censored endpoint.
  if (!hasAgeZeroSupport || contributingDepth == 0u || contributingDepth > 8u || curSeq == 0u)
    return std::nullopt;
  if (contributingSequences[0] != curSeq)
    return std::nullopt;
  const uint8_t bank = uint8_t(nominalDepth == 8u ? 7u : nominalDepth == 4u ? 6u : nominalDepth == 2u ? 5u : 0u);
  const uint32_t maxAllowed = (bank >= 5u && bank <= 7u) ? (2u << (bank - 5u)) : 1u;
  if (contributingDepth > maxAllowed) return std::nullopt;
  Detection::Evidence ev{};
  ev.epoch = epoch;
  ev.newestSequence = contributingSequences[0];
  ev.depth = uint8_t(contributingDepth);
  ev.bank = bank;
  ev.sequences[0] = contributingSequences[0];
  for (uint32_t k = 1u; k < contributingDepth; ++k) {
    if (contributingSequences[k] == 0u || contributingSequences[k] >= contributingSequences[k - 1u])
      return std::nullopt;
    ev.sequences[k] = contributingSequences[k];
  }
  return ev;
}

ContinuationSeedPlan planCausalContinuationCohort(
  Tracker& tracker,
  uint64_t curEpoch,
  uint64_t curSeq,
  uint64_t spanSamples,
  uint64_t hopSamples,
  double familyPfa)
{
  // Astra #4: Share the exact credited, measured, ordinary-source seed population
  // from Tracker::continuationSeeds() (excluding COASTING and coherent-only tracks)
  // with current-epoch/sequence freshness matching replay and single-lane causal V2.
  ContinuationSeedPlan plan;
  if (!curEpoch || !curSeq || !spanSamples || !hopSamples ||
      !std::isfinite(familyPfa) || familyPfa <= 0.0 || familyPfa >= 1.0)
    return plan;
  const auto allSeeds = tracker.continuationSeeds();
  plan.seeds.reserve(std::min<std::size_t>(
    allSeeds.size(), integration::CausalContinuationCohort::maximumIdentities));
  for (const auto& sd : allSeeds) {
    if (plan.seeds.size() >= integration::CausalContinuationCohort::maximumIdentities) break;
    if (sd.evidence.epoch != curEpoch || sd.evidence.newestSequence != curSeq) continue;
    plan.seeds.push_back(sd);
  }
  if (plan.seeds.empty()) return plan;
  auto cohort = std::make_shared<integration::CausalContinuationCohort>();
  cohort->epoch = curEpoch;
  cohort->frozenSequence = curSeq;
  cohort->spanSamples = spanSamples;
  cohort->hopSamples = hopSamples;
  cohort->familyPfa = familyPfa;
  cohort->plannedTrackIds.reserve(plan.seeds.size());
  for (const auto& sd : plan.seeds) cohort->plannedTrackIds.push_back(sd.id);
  cohort->reserve();
  if (!cohort->valid() || cohort->reservedTrials == 0u) {
    plan.seeds.clear();
    return plan;
  }
  plan.cohort = std::move(cohort);
  return plan;
}

static bool validCueEvidence(const Detection::Evidence& ev)
{
  return Detection::valid_evidence(ev);
}

void injectCueDetections(
  RadarFrame& frame, uint64_t curEpoch, uint64_t curSeq,
  const std::vector<std::tuple<double, double, double, Detection::Evidence>>& cues)
{
  if (cues.empty()) return;
  std::vector<double> delays, dopplers, snrs;
  std::vector<Detection::Evidence> evidence;
  std::vector<uint32_t> spatial;
  if (frame.detections) {
    delays = frame.detections->get_delay();
    dopplers = frame.detections->get_doppler();
    snrs = frame.detections->get_snr();
    evidence = frame.detections->get_evidence();
    spatial = frame.detections->get_spatial();
  }
  if (!delays.empty() && evidence.empty()) {
    evidence.assign(delays.size(), makeCueEvidence(curEpoch, curSeq, 1u));
  }
  const double dopStepHz = (frame.map && frame.map->doppler.size() >= 2)
    ? std::abs(frame.map->doppler[1] - frame.map->doppler[0])
    : 0.0;
  for (const auto& [dBin, dHz, snrDb, ev] : cues) {
    if (!std::isfinite(dBin) || !std::isfinite(dHz) || !std::isfinite(snrDb)) continue;
    if (!validCueEvidence(ev)) continue;
    bool duplicate = false;
    for (std::size_t k = 0; k < delays.size(); ++k) {
      if (isCueDuplicateOfDetection(delays[k], dopplers[k], dBin, dHz, dopStepHz)) {
        // Recheck #8: Unify duplicate cue merge semantics with replay — skip the
        // duplicate cue and leave the existing ordinary detection and evidence intact.
        duplicate = true;
        break;
      }
    }
    if (!duplicate) {
      delays.push_back(dBin);
      dopplers.push_back(dHz);
      snrs.push_back(snrDb);
      evidence.push_back(ev);
      if (!spatial.empty()) spatial.push_back(0u);
    }
  }
  auto merged = std::make_unique<Detection>(
    std::move(delays), std::move(dopplers), std::move(snrs));
  if (!evidence.empty()) merged->set_evidence(std::move(evidence));
  if (!spatial.empty()) merged->set_spatial(std::move(spatial));
  merged->set_evidence_identity(curEpoch, curSeq);
  frame.detections = std::move(merged);
}

std::vector<RadarFrame> RadarBank::process(
  std::vector<iq::SignalBlock> input,
  std::optional<LiveTemporalIdentity> liveIdentity)
{
  return processImpl(std::move(input), std::move(liveIdentity), false);
}

std::vector<RadarFrame> RadarBank::processPipelined(
  std::vector<iq::SignalBlock> input,
  std::optional<LiveTemporalIdentity> liveIdentity)
{
  return processImpl(std::move(input), std::move(liveIdentity), true);
}

std::vector<RadarFrame> RadarBank::processImpl(
  std::vector<iq::SignalBlock> input,
  std::optional<LiveTemporalIdentity> liveIdentity, bool deferProducts)
{
  try
  {
    for (const auto& context : contexts_)
      if (context->nativeObserverFailed)
        throw std::logic_error("Cannot reuse a lane after a native CAF observer failure");
    if (input.size() != contexts_.size())
      throw std::invalid_argument("Multi-illuminator output set changed");
    inputStarted_ = true;
    lastMccMs_ = 0.0;
    std::unordered_map<std::string, iq::SignalBlock*> byId;
    for (auto& illuminator : input)
      if (!byId.emplace(illuminator.id, &illuminator).second)
        throw std::invalid_argument("Multi-illuminator output IDs are duplicated");
    // Validate the complete identity set before advancing any adaptive context.
    for (const auto& context : contexts_)
    {
      const auto found = byId.find(context->definition.id);
      if (found == byId.end() ||
          found->second->frequencyHz != context->definition.frequencyHz)
        throw std::invalid_argument("Multi-illuminator output identity changed");
      const auto& expected = context->definition.frontendPlan;
      const auto& supplied = found->second->frontendPlan;
      if (bool(expected) != bool(supplied) || (expected && expected->identity() != supplied->identity()))
        throw std::invalid_argument("Canonical signal frontend plan changed");
      if (expected) expected->validate(found->second->samples);
    }
    struct LaneFaultRecord {
      std::exception_ptr error;
      std::string message;
      bool recoverable = false;
    };
    // Deferred-MCC chronology protection across bank-wide capture identity
    // transitions or ALL-lane confirmed sample-position gaps:
    // Context::clear(..., true) resets products->tracker, which would otherwise
    // wipe the tracker BEFORE finalizeCompletedProducts runs the prior CPI's
    // deferred reference tracker (and leak the old CPI's initiated track into
    // the new interval). Finalize all prior complete/pending work (flushing
    // pending sliding-ECA CPIs with zero new IQ, matching clear/drain semantics)
    // under the previous state BEFORE any lane resets. Never touches non-MCC
    // banks or prematurely flushes continuous sibling lanes on partial-lane gaps.
    std::vector<RadarFrame> preResetFrames;
    bool hasDeferredMcc = multiChannelInputEligible_ && !coLocatedCombiners_.empty();
    if (hasDeferredMcc) {
      bool anyDeferredTracker = false;
      bool anyPriorPending = false;
      bool anyIdentityChanged = false;
      bool allPositionedIdentityChanged = true;
      std::size_t allGapCount = 0u;
      for (const auto& ctxPtr : contexts_) {
        const auto& context = *ctxPtr;
        if (context.deferTrackerForCoLocated) anyDeferredTracker = true;
        if (context.pendingProduct.valid() || !context.readyProducts.empty() ||
            context.pendingEcaCpi.has_value()) {
          anyPriorPending = true;
        }
        const auto& previous = context.liveTemporalIdentity;
        if (context.positioned) {
          const bool idChanged =
            bool(previous) != bool(liveIdentity) ||
            (previous && liveIdentity &&
             (previous->captureEpoch != liveIdentity->captureEpoch ||
              previous->inputGainDb != liveIdentity->inputGainDb ||
              previous->samplePositionAvailable != liveIdentity->samplePositionAvailable));
          if (idChanged) anyIdentityChanged = true;
          else allPositionedIdentityChanged = false;
        }
        const auto& samples = byId.at(context.definition.id)->samples;
        const bool topologyOk =
          samples.channelCount() == context.ownedChannels.size() &&
          samples.inputSamplesPerOutput == context.decimation &&
          samples.channelCount() > 0u &&
          bool(samples.deviceRange) == bool(context.config.sharedCaptureSource) &&
          (!samples.deviceRange ||
           (samples.deviceRange->owner.get() == context.config.sharedCaptureSource.get() &&
            samples.deviceRange->lane == context.qualificationLaneIndex &&
            samples.deviceRange->epoch != UINT64_MAX &&
            (!context.config.fixedPublicationSourceEpoch ||
             samples.deviceRange->epoch == *context.config.fixedPublicationSourceEpoch)));
        if (topologyOk && samples.hasFirstInputSample && context.positioned) {
          const auto channelSize = [](const auto& view) { return view.size(); };
          const std::size_t count = samples.deviceRange
            ? samples.deviceRange->count
            : samples.visitChannel(0, channelSize);
          bool paired = count > 0u;
          if (paired && !samples.deviceRange) {
            for (std::size_t ch = 1; ch < samples.channelCount(); ++ch) {
              if (samples.visitChannel(ch, channelSize) != count) { paired = false; break; }
            }
          }
          if (paired &&
              count <= (std::numeric_limits<uint64_t>::max() - samples.firstInputSample) / context.decimation &&
              context.pendingCount <=
                (std::numeric_limits<uint64_t>::max() - context.pendingFirstInputSample) / uint64_t(context.decimation)) {
            const uint64_t expected =
              context.pendingFirstInputSample + context.pendingCount * uint64_t(context.decimation);
            if (samples.firstInputSample != expected) ++allGapCount;
          }
        }
      }
      const bool bankIdentityTransition = anyIdentityChanged && allPositionedIdentityChanged;
      const bool allLanesGap = !contexts_.empty() && allGapCount == contexts_.size();
      if (anyDeferredTracker && anyPriorPending && (bankIdentityTransition || allLanesGap)) {
        std::vector<LaneFaultRecord> preFaults(contexts_.size());
        executor_->parallel_for(contexts_.size(), [&](std::size_t index) {
          auto& context = *contexts_[index];
          const bool isolateArbitraryRuntimeFaults = contexts_.size() > 1 &&
            !context.residentRequired && !context.residentFailClosed;
          try {
            if (context.pendingEcaCpi) {
              context.flushPendingEcaCpi();
            }
            context.collectPending();
          } catch (const blah2::RecoverableCpiFault& error) {
            if (context.nativeObserverFailed) throw;
            preFaults[index].error = std::current_exception();
            preFaults[index].recoverable = true;
            preFaults[index].message = error.what();
          } catch (const std::runtime_error& error) {
            if (!isolateArbitraryRuntimeFaults || context.nativeObserverFailed) throw;
            preFaults[index].error = std::current_exception();
            preFaults[index].message = error.what();
          }
        });
        std::size_t preNonRecoverable = 0;
        for (const auto& fault : preFaults)
          if (fault.error && !fault.recoverable) ++preNonRecoverable;
        if (preNonRecoverable == contexts_.size() && preNonRecoverable > 0) {
          for (const auto& fault : preFaults)
            if (fault.error && !fault.recoverable)
              std::rethrow_exception(fault.error);
        }
        for (std::size_t index = 0; index < contexts_.size(); ++index) {
          if (!preFaults[index].error) continue;
          auto& context = *contexts_[index];
          context.discardPending();
          try { context.clear("lane_pre_reset_fault", true); } catch (...) {}
          ++context.health.rejectedCpis;
          ++context.health.consecutiveFaults;
          context.health.lastFaultTimestampMs = multi_illuminator::lane_health_wall_ms();
          context.health.hasLastCpi = true;
          context.health.lastAccepted = false;
          context.health.lastReason = std::string("lane_pre_reset_fault: ") + preFaults[index].message;
          context.health.healthState = context.health.consecutiveFaults >= 3 ? "isolated" : "degraded";
        }
        std::vector<std::vector<CompletedProduct>> prePerContext(contexts_.size());
        bool anyPreItems = false;
        for (std::size_t index = 0; index < contexts_.size(); ++index) {
          prePerContext[index] = std::move(contexts_[index]->readyProducts);
          contexts_[index]->readyProducts.clear();
          if (!prePerContext[index].empty()) anyPreItems = true;
        }
        if (anyPreItems) {
          preResetFrames = finalizeCompletedProducts(prePerContext);
        }
      }
    }

    // Steady-state pipelined overlap: when every lane already has a completed,
    // non-exception prior product ready and will consume exactly one contiguous
    // shared-GPU device CPI, run the prior immutable cohort's
    // finalizeCompletedProducts (MCC + host tracker) on productExecutor_ +
    // mccExecutor_ in parallel with the current CPI's GPU frontend on executor_.
    // Always joined before return, exception cleanup, lane fault isolation, or
    // any subsequent finalize, preserving exact publication lag and chronology.
    OverlapFinalizeBankState overlapBank;
    overlapBank.deferProducts = deferProducts;
    overlapBank.multiChannelInputEligible = multiChannelInputEligible_;
    overlapBank.hasCombinerGroups = !coLocatedCombiners_.empty();
    overlapBank.causalContinuationHybrid = config_.multiChannelCoherent.causalContinuationHybrid;
    overlapBank.hasProductExecutor = bool(productExecutor_);
    overlapBank.mccExecutorWorkers = mccExecutor_ ? mccExecutor_->size() : 0u;
    overlapBank.laneCount = contexts_.size();

    std::vector<OverlapFinalizeLaneState> overlapLanes;
    if (overlapBank.deferProducts && overlapBank.multiChannelInputEligible &&
        overlapBank.hasCombinerGroups && overlapBank.causalContinuationHybrid &&
        overlapBank.hasProductExecutor && overlapBank.mccExecutorWorkers >= 2u &&
        overlapBank.laneCount > 0u) {
      overlapLanes.resize(contexts_.size());
      for (std::size_t index = 0; index < contexts_.size(); ++index) {
        auto& context = *contexts_[index];
        auto& ls = overlapLanes[index];
        const auto& samples = byId.at(context.definition.id)->samples;
        ls.hasSharedDeviceSource =
          bool(context.residentFrontend) &&
          bool(context.residentConfiguration) &&
          context.residentConfiguration->coherent.deviceSource &&
          bool(context.config.sharedCaptureSource) &&
          bool(samples.deviceRange) &&
          samples.deviceRange->owner.get() == context.config.sharedCaptureSource.get() &&
          samples.deviceRange->lane == context.qualificationLaneIndex &&
          samples.deviceRange->epoch != UINT64_MAX &&
          (!context.config.fixedPublicationSourceEpoch ||
           samples.deviceRange->epoch == *context.config.fixedPublicationSourceEpoch);
        ls.fullResidentCanonical = context.fullResidentCanonical;
        ls.hasCoherentFusion = bool(context.coherentFusion);
        ls.hasNativeObserver = bool(context.nativeObserver) ||
          context.config.nativeCafSelectedProjectionOnly;
        ls.hasQualificationObserver = bool(context.qualificationObserver);
        ls.replayPrimaryParity = context.config.replayPrimaryParity;
        ls.residentDiagnostics = context.config.advanced.residentDiagnostics;
        ls.bearingManifoldRecorder = context.config.advanced.bearingManifoldRecorder;
        ls.hasManifoldCalibration = bool(context.detectionCalibration) ||
          bool(context.bearingCalibration);
        ls.readyProductsEmpty = context.readyProducts.empty();
        ls.pendingProductValid = context.pendingProduct.valid();
        if (ls.pendingProductValid) {
          ls.pendingProductReady =
            context.pendingProduct.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
          // wait_for(0) == ready establishes happens-before with task completion;
          // completedProduct is written only as the final statement on non-throwing return.
          if (ls.pendingProductReady) {
            ls.completedProductPresent = context.completedProduct.has_value();
          }
        }
        const auto& previous = context.liveTemporalIdentity;
        ls.identityCompatible =
          context.positioned &&
          previous.has_value() && liveIdentity.has_value() &&
          previous->captureEpoch == liveIdentity->captureEpoch &&
          previous->inputGainDb == liveIdentity->inputGainDb &&
          previous->samplePositionAvailable && liveIdentity->samplePositionAvailable &&
          liveIdentity->captureSamples.has_value();
        if (ls.hasSharedDeviceSource && ls.identityCompatible &&
            samples.channelCount() == context.ownedChannels.size() &&
            samples.inputSamplesPerOutput == context.decimation &&
            samples.hasFirstInputSample) {
          const std::size_t count = samples.deviceRange->count;
          const bool atscGroupDelayOk =
            !context.residentConfiguration->reference.hasAtscConditioning() ||
            (std::isfinite(samples.groupDelayInputSamples) &&
             samples.groupDelayInputSamples >= 0.0 &&
             (!context.pendingCount ||
              context.residentPilotGroupDelay == samples.groupDelayInputSamples));
          const bool countExactOneCpi =
            count > 0u &&
            context.pendingCount < context.samples &&
            count == (context.samples - context.pendingCount) &&
            count <= (std::numeric_limits<uint64_t>::max() - samples.firstInputSample) / context.decimation &&
            context.pendingCount <=
              (std::numeric_limits<uint64_t>::max() - context.pendingFirstInputSample) / uint64_t(context.decimation) &&
            samples.firstInputSample ==
              context.pendingFirstInputSample + context.pendingCount * uint64_t(context.decimation) &&
            samples.firstInputSample >= samples.deviceRange->rawFirst;
          if (atscGroupDelayOk && countExactOneCpi) {
            const uint64_t effectiveOffset = context.residentSourceOffset
              ? *context.residentSourceOffset
              : (samples.firstInputSample - samples.deviceRange->rawFirst);
            const uint64_t span = context.residentConfiguration->coherent.sourceSamplesPerCpi;
            auto validCaptureInterval = [&](uint64_t cpiFirst,
                                            const std::array<uint64_t, 2>& cap) noexcept {
              if (cap[1] <= cap[0] || cpiFirst < effectiveOffset ||
                  effectiveOffset >= context.decimation) return false;
              const uint64_t interval0 = cpiFirst - effectiveOffset;
              if (interval0 > std::numeric_limits<uint64_t>::max() - span) return false;
              const uint64_t interval1 = interval0 + span;
              return interval1 > interval0 && interval1 <= cap[1];
            };
            if (context.slidingEca) {
              ls.previousEcaReadyIfRequired =
                context.pendingEcaCpi.has_value() &&
                context.pendingEcaCpi->deviceBacked &&
                context.pendingEcaCpi->liveIdentity.has_value() &&
                context.pendingEcaCpi->liveIdentity->samplePositionAvailable &&
                context.pendingEcaCpi->liveIdentity->captureSamples.has_value() &&
                context.pendingEcaCpi->liveIdentity->captureEpoch == liveIdentity->captureEpoch;
              if (ls.previousEcaReadyIfRequired) {
                ls.contiguousCompleteDeviceInterval = validCaptureInterval(
                  context.pendingEcaCpi->firstInputSample,
                  *context.pendingEcaCpi->liveIdentity->captureSamples);
              }
            } else {
              ls.previousEcaReadyIfRequired = true;
              ls.contiguousCompleteDeviceInterval = validCaptureInterval(
                context.pendingFirstInputSample, *liveIdentity->captureSamples);
            }
          }
        }
      }
    }

    const bool overlapPriorFinalize = canOverlapPriorFinalize(overlapBank, overlapLanes);
    std::vector<std::vector<CompletedProduct>> prevPerContext;
    std::vector<RadarFrame> prevFrames;
    std::exception_ptr prevFinalizeError;
    std::future<void> prevFinalizeFuture;
    auto joinPrevFinalize = [&]() noexcept {
      if (prevFinalizeFuture.valid()) {
        try {
          prevFinalizeFuture.get();
        } catch (...) {
          if (!prevFinalizeError) prevFinalizeError = std::current_exception();
        }
      }
      for (auto& context : contexts_) context->priorFinalizeBarrier = {};
    };
    struct PrevFinalizeGuard {
      decltype(joinPrevFinalize)& join;
      ~PrevFinalizeGuard() { join(); }
    } prevFinalizeGuard{joinPrevFinalize};

    if (overlapPriorFinalize) {
      if (!overlapLogged_) {
        overlapLogged_ = true;
        std::cerr << "[RadarBank][MCC] overlap_prior_finalize=active lanes="
                  << contexts_.size() << " mcc_workers="
                  << (mccExecutor_ ? mccExecutor_->size() : 0u) << '\n';
      }
      prevPerContext.resize(contexts_.size());
      for (std::size_t index = 0; index < contexts_.size(); ++index) {
        auto& context = *contexts_[index];
        context.collectPending();
        prevPerContext[index] = std::move(context.readyProducts);
        context.readyProducts.clear();
      }
      auto barrierPromise = std::make_shared<std::promise<void>>();
      std::shared_future<void> barrierFuture = barrierPromise->get_future().share();
      for (auto& context : contexts_) context->priorFinalizeBarrier = barrierFuture;
      prevFinalizeFuture = productExecutor_->submit(
        [this, &prevPerContext, &prevFrames, &prevFinalizeError, barrierPromise] {
          try {
            prevFrames = finalizeCompletedProducts(prevPerContext);
          } catch (...) {
            prevFinalizeError = std::current_exception();
          }
          barrierPromise->set_value();
        });
    }

    std::vector<std::vector<CompletedProduct>> perContext(contexts_.size());
    std::vector<LaneFaultRecord> laneFaults(contexts_.size());
    executor_->parallel_for(contexts_.size(), [&](std::size_t index) {
      auto& context = *contexts_[index];
      const bool isolateArbitraryRuntimeFaults = contexts_.size() > 1 &&
        !context.residentRequired && !context.residentFailClosed;
      try {
        const auto& previous = context.liveTemporalIdentity;
        if (context.positioned && (bool(previous) != bool(liveIdentity) ||
            (previous && liveIdentity &&
             (previous->captureEpoch != liveIdentity->captureEpoch ||
              previous->inputGainDb != liveIdentity->inputGainDb ||
              previous->samplePositionAvailable != liveIdentity->samplePositionAvailable))))
          context.clear("capture_identity_changed", true);
        context.liveTemporalIdentity = liveIdentity;
        perContext[index] = contexts_[index]->consume(
          byId.at(contexts_[index]->definition.id)->samples);
        if (!deferProducts) {
          context.collectPending();
          for (auto& item : context.readyProducts)
            perContext[index].push_back(std::move(item));
          context.readyProducts.clear();
        }
      } catch (const blah2::RecoverableCpiFault& error) {
        if (context.nativeObserverFailed) throw;
        laneFaults[index].error = std::current_exception();
        laneFaults[index].recoverable = true;
        laneFaults[index].message = error.what();
      } catch (const resident::CapacityRejected& error) {
        if (contexts_.size() <= 1 || context.nativeObserverFailed) throw;
        laneFaults[index].error = std::current_exception();
        laneFaults[index].message = error.what();
      } catch (const std::runtime_error& error) {
        if (!isolateArbitraryRuntimeFaults || context.nativeObserverFailed) throw;
        laneFaults[index].error = std::current_exception();
        laneFaults[index].message = error.what();
      }
    });
    // Always join overlapped prior finalization before inspecting faults,
    // rethrowing errors, resetting faulted lanes, or finalizing any extra items.
    joinPrevFinalize();
    if (prevFinalizeError) std::rethrow_exception(prevFinalizeError);

    std::size_t nonRecoverableFaults = 0;
    for (const auto& fault : laneFaults)
      if (fault.error && !fault.recoverable) ++nonRecoverableFaults;
    if (nonRecoverableFaults == contexts_.size() && nonRecoverableFaults > 0) {
      for (const auto& fault : laneFaults)
        if (fault.error && !fault.recoverable)
          std::rethrow_exception(fault.error);
    }
    for (std::size_t index = 0; index < contexts_.size(); ++index) {
      if (!laneFaults[index].error) continue;
      auto& context = *contexts_[index];
      perContext[index].clear();
      try {
        context.clear("lane_runtime_fault", true);
      } catch (...) {
        try { context.clear("lane_runtime_fault", false); } catch (...) {}
      }
      // Move any already-completed prior-CPI products drained by clear(..., true)
      // into this cycle's publication cohort so PublicationFifo stays synchronized
      // and prior healthy frames are never stranded into later CPIs.
      for (auto& item : context.readyProducts)
        perContext[index].push_back(std::move(item));
      context.readyProducts.clear();
      ++context.health.rejectedCpis;
      ++context.health.consecutiveFaults;
      context.health.lastFaultTimestampMs = multi_illuminator::lane_health_wall_ms();
      context.health.hasLastCpi = true;
      context.health.lastAccepted = false;
      context.health.lastReason = std::string("lane_runtime_fault: ") + laneFaults[index].message;
      context.health.healthState = context.health.consecutiveFaults >= 3 ? "isolated" : "degraded";
      std::cerr << "[RadarBank] Isolated runtime fault on lane " << context.definition.id
                << " (consecutive=" << context.health.consecutiveFaults << "): "
                << laneFaults[index].message << '\n';
    }
    if (overlapPriorFinalize) {
      bool anyExtra = false;
      for (const auto& items : perContext) {
        if (!items.empty()) { anyExtra = true; break; }
      }
      if (!anyExtra) return prevFrames;
      auto extraFrames = finalizeCompletedProducts(perContext);
      prevFrames.reserve(prevFrames.size() + extraFrames.size());
      for (auto& frame : extraFrames) prevFrames.push_back(std::move(frame));
      return prevFrames;
    }
    if (!preResetFrames.empty()) {
      bool anyCurrent = false;
      for (const auto& items : perContext) {
        if (!items.empty()) { anyCurrent = true; break; }
      }
      if (!anyCurrent) return preResetFrames;
      auto curFrames = finalizeCompletedProducts(perContext);
      preResetFrames.reserve(preResetFrames.size() + curFrames.size());
      for (auto& frame : curFrames) preResetFrames.push_back(std::move(frame));
      return preResetFrames;
    }
    return finalizeCompletedProducts(perContext);
  }
  catch (...)
  {
    reset();
    throw;
  }
}

std::vector<RadarFrame> RadarBank::finalizeCompletedProducts(
  std::vector<std::vector<CompletedProduct>>& perContext)
{
  // Astra #1: Join completed lane products strictly by exact (captureEpoch,
  // firstSample, endSample) in chronological order, and execute push -> eval ->
  // track -> freeze ONCE per interval so 1-at-a-time, batched, and pipelined
  // deliveries produce identical sequences, evidence, and tracker states with
  // zero future-frame leakage and zero duplicate continuation cohorts.
  using IntervalKey = std::tuple<uint64_t, uint64_t, uint64_t>;
  auto intervalKeyOf = [](const CompletedProduct& item) -> IntervalKey {
    return {item.position.epoch, item.position.first, item.position.end};
  };

  if (multiChannelInputEligible_ && !coLocatedCombiners_.empty()) {
    const auto mccStart = CostClock::now();
    using Combiner = integration::MultiChannelCoherentCombiner;
    const bool causalV2Enabled =
      config_.advanced.coherentIntegration.enabled &&
      config_.advanced.coherentIntegration.policy ==
        detection::CoherentResearchPolicy::causalContinuationV2;
    const uint32_t depth = (config_.multiChannelCoherent.integrationDepth == 8 ||
      config_.multiChannelCoherent.integrationDepth == 4)
      ? config_.multiChannelCoherent.integrationDepth : 2u;
    const auto& hybMode = config_.multiChannelCoherent.hybridSegmentMode;
    const bool hybCrossLaneAlias = (hybMode == "mi_xcoh_4x2_chirp");
    const bool hybAdaptiveCoh = (hybMode == "adaptive_coh");
    const bool hybUnionNoncoh = (hybMode == "union_4x2_8x1");
    const std::pair<uint32_t, uint32_t> hybSlot =
      (hybMode == "1x8") ? std::pair<uint32_t, uint32_t>{1u, 8u} :
      (hybMode == "2x4" || hybMode == "2x4_fsearch" || hybMode == "2x4_chirp")
        ? std::pair<uint32_t, uint32_t>{2u, 4u} :
      (hybMode == "8x1") ? std::pair<uint32_t, uint32_t>{8u, 1u} :
                           std::pair<uint32_t, uint32_t>{4u, 2u};
    const uint32_t hybFreqHalfSteps =
      (hybMode == "4x2_fsearch" || hybMode == "4x2_chirp" ||
       hybMode == "union_4x2_8x1" || hybCrossLaneAlias) ? 2u :
      (hybMode == "2x4_fsearch" || hybMode == "2x4_chirp") ? 4u : 0u;
    const double hybFreqStepHz =
      (hybMode == "4x2_fsearch" || hybMode == "4x2_chirp" ||
       hybMode == "union_4x2_8x1" || hybCrossLaneAlias) ? 0.50 :
      (hybMode == "2x4_fsearch" || hybMode == "2x4_chirp") ? 0.25 : 0.0;
    const uint32_t hybAccelHalfSteps =
      (hybMode == "4x2_chirp" || hybMode == "2x4_chirp" || hybCrossLaneAlias) ? 1u : 0u;
    const double hybAccelStepHzS =
      (hybMode == "4x2_chirp" || hybMode == "2x4_chirp" || hybCrossLaneAlias) ? 0.25 : 0.0;
    const uint32_t priorDepth =
      (config_.multiChannelCoherent.priorDepth == 4u) ? 4u : 8u;
    auto configureHybridSlotPrior = [&](Combiner::MultiLaneContinuationPrior& pr,
                                        uint32_t totalDepth) -> bool {
      if (config_.multiChannelCoherent.crossLaneCoherent || hybCrossLaneAlias) {
        pr.crossLaneCoherent = true;
        pr.crossLanePhaseSteps = std::clamp<uint32_t>(
          config_.multiChannelCoherent.crossLanePhaseSteps, 1u, 16u);
      }
      if (totalDepth != 8u) return false;
      if (hybAdaptiveCoh) {
        Combiner::selectCausalAdaptiveSlot(
          pr.priorTemporalCoherence, pr.priorPairCoherence,
          pr.segments, pr.segmentDepth,
          pr.residualFreqHalfSteps, pr.residualFreqStepHz,
          pr.residualAccelHalfSteps, pr.residualAccelStepHzS);
        return false;
      }
      if (hybFreqHalfSteps > 0u && hybFreqStepHz > 0.0) {
        pr.residualFreqHalfSteps = hybFreqHalfSteps;
        pr.residualFreqStepHz = hybFreqStepHz;
      }
      if (hybAccelHalfSteps > 0u && hybAccelStepHzS > 0.0) {
        pr.residualAccelHalfSteps = hybAccelHalfSteps;
        pr.residualAccelStepHzS = hybAccelStepHzS;
      }
      return hybUnionNoncoh;
    };

    // Index every lane's completed items by exact (captureEpoch, firstSample, endSample)
    // and gather all distinct intervals in strict chronological order.
    std::vector<std::map<IntervalKey, CompletedProduct*>> laneByKey(contexts_.size());
    std::vector<IntervalKey> sortedIntervals;
    for (std::size_t idx = 0; idx < perContext.size(); ++idx) {
      for (auto& item : perContext[idx]) {
        const auto key = intervalKeyOf(item);
        laneByKey[idx][key] = &item;
        sortedIntervals.push_back(key);
      }
    }
    std::sort(sortedIntervals.begin(), sortedIntervals.end());
    sortedIntervals.erase(
      std::unique(sortedIntervals.begin(), sortedIntervals.end()),
      sortedIntervals.end());

    const std::size_t groupCount = coLocatedCombiners_.size();
    std::vector<uint64_t> groupTimestamps(groupCount, 0u);
    std::vector<uint64_t> groupMaxSeqs(groupCount, 0u);
    std::vector<bool> groupPushed(groupCount, false);
    utility::FixedExecutor* mccPool =
      (mccExecutor_ && mccExecutor_->size() >= 2u) ? mccExecutor_.get() : executor_.get();
    auto runFlatParallel = [&](std::size_t count, const std::function<void(std::size_t)>& fn) {
      if (count >= 2u && mccPool && mccPool->size() >= 2u) {
        mccPool->parallel_for(count, fn);
      } else {
        for (std::size_t i = 0; i < count; ++i) fn(i);
      }
    };

    struct GroupIntervalState {
      bool active = false;
      CompletedProduct* refItem = nullptr;
      Context* refCtx = nullptr;
      uint64_t curEpoch = 0;
      uint64_t curSeq = 0;
      bool pushed = false;
      bool trackerWork = false;
      bool hybridWork = false;
      double refBinKm = 0.0;
      double refFreqHz = 0.0;
      double kmSPerHz = 0.0;
      bool hasColocatedCueing = false;
      MultiIlluminatorPfaShares groupShares{};
      double primaryFamilyPfa = 0.0;
      std::unordered_map<std::string, std::vector<Tracker::Continuation>> dueAcceptedByTrack;
      std::vector<std::tuple<double, double, double, Detection::Evidence>> acceptedCueDets;
      ContinuationSeedPlan seedPlan;
      std::vector<std::pair<std::string, Combiner::KinematicHypothesis>> uncoveredPartnerCues;
    };
    struct DueEvalTask {
      std::size_t gi = 0;
      std::size_t pendIdx = 0;
    };
    struct ColocCueEvalTask {
      std::size_t gi = 0;
      std::size_t pendIdx = 0;
    };
    struct Cue3dEvalTask {
      std::size_t gi = 0;
      std::size_t pendIdx = 0;
    };
    struct ScanTask {
      std::size_t gi = 0;
    };
    struct PrimaryFreezeTask {
      std::size_t gi = 0;
      std::size_t seedIdx = 0;
      uint32_t model = 0;
      Combiner::KinematicHypothesis seedHyp{};
    };
    struct ColocFreezeTask {
      std::size_t gi = 0;
      std::size_t cueIdx = 0;
      uint32_t model = 0;
      double cueTokenPfa = 0.0;
    };

    for (const auto& intervalKey : sortedIntervals) {
      std::fill(groupTimestamps.begin(), groupTimestamps.end(), 0u);
      std::fill(groupMaxSeqs.begin(), groupMaxSeqs.end(), 0u);
      std::fill(groupPushed.begin(), groupPushed.end(), false);

      std::vector<GroupIntervalState> states(groupCount);
      std::vector<DueEvalTask> dueTasks;
      std::vector<ColocCueEvalTask> colocCueTasks;
      std::vector<Cue3dEvalTask> cue3dTasks;
      std::vector<ScanTask> scanTasks;

      // Phase A (fast, sequential over groups): push this single synchronized
      // interval cohort per group and gather flat const-evaluable work items.
      for (std::size_t gi = 0; gi < groupCount; ++gi) {
        auto& group = coLocatedCombiners_[gi];
        if (group.laneIndices.empty() || !group.combiner) continue;
        const std::size_t refIdx = group.laneIndices.front();
        const auto refIt = laneByKey[refIdx].find(intervalKey);
        if (refIt == laneByKey[refIdx].end()) continue;
        auto& st = states[gi];
        st.active = true;
        st.refItem = refIt->second;
        st.refCtx = contexts_[refIdx].get();
        CompletedProduct& refItem = *st.refItem;
        auto& refCtx = *st.refCtx;
        groupTimestamps[gi] = refItem.position.timestampMs;

        st.curEpoch = refItem.evidenceEpoch > 0
          ? refItem.evidenceEpoch
          : std::max<uint64_t>(1u, refItem.position.epoch);
        st.curSeq = refItem.evidenceSequence > 0
          ? refItem.evidenceSequence
          : ++group.fallbackSequence;

        // (a) Push ONLY this single synchronized interval cohort to group.combiner.
        bool allLanesPresent = true;
        std::vector<Combiner::LaneFrame> cohort;
        cohort.reserve(group.laneIndices.size());
        for (const std::size_t idx : group.laneIndices) {
          const auto it = laneByKey[idx].find(intervalKey);
          if (it == laneByKey[idx].end() || !it->second->multiChannelSnapshot) {
            allLanesPresent = false;
            break;
          }
          auto snap = *it->second->multiChannelSnapshot;
          snap.captureEpoch = st.curEpoch;
          snap.sequence = st.curSeq;
          cohort.push_back(std::move(snap));
        }
        if (allLanesPresent && cohort.size() == group.laneIndices.size()) {
          const bool tracePush = vw_trace::enabled();
          const uint64_t tPush0 = tracePush ? vw_trace::nowNs() : 0u;
          st.pushed = group.combiner->pushCohort(cohort);
          if (tracePush) {
            uint16_t compactCnt = 0u;
            for (const auto& lane : cohort) {
              if (lane.compactCaf) ++compactCnt;
            }
            vw_trace::recordHostHistoryPush(
              static_cast<uint32_t>(gi), static_cast<uint32_t>(cohort.size()), st.curSeq,
              st.pushed, compactCnt, tPush0, vw_trace::nowNs());
          }
          groupPushed[gi] = st.pushed;
          if (st.pushed && !cohort.empty()) {
            if (refCtx.compactHistoryEnabled && !refCtx.compactHistoryReported) {
              const auto compact = std::find_if(cohort.begin(), cohort.end(),
                [](const auto& lane) { return bool(lane.compactCaf); });
              if (compact != cohort.end()) {
                std::clog << "MCC experiment VW_OPT_HISTORY lane=" << compact->laneId
                          << " cells=" << uint64_t(compact->compactCaf->rows()) * compact->compactCaf->cols()
                          << " bytes_per_cell=" << sizeof(std::complex<float>) << '\n';
                refCtx.compactHistoryReported = true;
              }
            }
            const auto& front = cohort.front();
            if (group.latestFirstSample > 0 && front.firstSample > group.latestFirstSample &&
                front.captureEpoch == group.latestEpoch) {
              group.latestHopSamples = front.firstSample - group.latestFirstSample;
            } else if (front.captureEpoch != group.latestEpoch) {
              group.latestHopSamples = 0;
            }
            group.latestEpoch = front.captureEpoch;
            group.latestSequence = front.sequence;
            group.latestFirstSample = front.firstSample;
            group.latestEndSample = front.endSample;
            groupMaxSeqs[gi] = group.latestSequence;
          }
          if (!config_.multiChannelCoherent.causalContinuationHybrid &&
              st.pushed && group.combiner->availableCpis() >= depth) {
            scanTasks.push_back({gi});
          }
        }

        if (!refItem.trackerDeferred) continue;
        st.trackerWork = true;
        st.refBinKm = Combiner::kSpeedOfLightKmS / double(refCtx.definition.outputRateHz);
        st.refFreqHz = double(refCtx.definition.frequencyHz);
        st.kmSPerHz = Combiner::kSpeedOfLightKmS / st.refFreqHz;
        st.hasColocatedCueing =
          group.laneIndices.size() >= 2 && config_.multiChannelCoherent.colocatedCueing;
        st.groupShares = resolveMultiIlluminatorPfaShares(
          causalV2Enabled,
          config_.multiChannelCoherent.causalContinuationHybrid,
          st.hasColocatedCueing,
          crossTower3dCueingActive_,
          config_.multiChannelCoherent.crossTower3dCueingPfaFraction);

        if (!config_.multiChannelCoherent.causalContinuationHybrid) continue;
        st.hybridWork = true;
        st.primaryFamilyPfa = config_.pfa * st.groupShares.primaryContinuation;

        // Collect admitted due primary continuation tokens.
        std::array<const integration::CausalContinuationCohort*, 3> depthCohorts{};
        std::array<uint64_t, 3> endpointMasks{};
        std::vector<std::size_t> admittedDueIdx;
        for (std::size_t pi = 0; pi < group.pendingContinuations.size(); ++pi) {
          const auto& pend = group.pendingContinuations[pi];
          if (pend.prior.dueSequence != st.curSeq || pend.prior.captureEpoch != st.curEpoch)
            continue;
          if (!pend.cohort) continue;
          if (integration::CausalContinuationCohort::admitEndpoint(
                depthCohorts, endpointMasks, pend.cohort.get(), pend.totalDepth,
                pend.prior.trackId, pend.prior.endpointModel) != nullptr) {
            continue;
          }
          admittedDueIdx.push_back(pi);
        }
        double endpointChargePfa = 0.0;
        uint64_t endpointChargeTrials = 0;
        const bool endpointBudgetValid = admittedDueIdx.empty() ||
          integration::CausalContinuationCohort::endpointCharge(
            depthCohorts, st.curEpoch, st.curSeq, st.primaryFamilyPfa,
            endpointChargePfa, endpointChargeTrials);
        if (endpointBudgetValid) {
          for (const std::size_t pi : admittedDueIdx) {
            dueTasks.push_back({gi, pi});
          }
        }
        if (st.hasColocatedCueing) {
          for (std::size_t pi = 0; pi < group.pendingColocatedCues.size(); ++pi) {
            const auto& pend = group.pendingColocatedCues[pi];
            if (pend.prior.dueSequence != st.curSeq || pend.prior.captureEpoch != st.curEpoch)
              continue;
            colocCueTasks.push_back({gi, pi});
          }
        }
        if (crossTower3dCueingActive_ && !group.pending3dCues.empty()) {
          for (std::size_t pi = 0; pi < group.pending3dCues.size(); ++pi) {
            const auto& pend = group.pending3dCues[pi];
            if (pend.dueSequence != st.curSeq || pend.captureEpoch != st.curEpoch)
              continue;
            cue3dTasks.push_back({gi, pi});
          }
        }
      }

      // Phase B (100% const flat parallel over ALL due evaluations & scans across ALL groups).
      const std::size_t nDue = dueTasks.size();
      const std::size_t nColoc = colocCueTasks.size();
      const std::size_t n3d = cue3dTasks.size();
      const std::size_t nScan = scanTasks.size();
      std::vector<Combiner::MultiLaneContinuationResult> dueResults(nDue);
      std::vector<Combiner::MultiLaneContinuationResult> colocCueResults(nColoc);
      std::vector<Combiner::CuedGateResult> cue3dResults(n3d);
      std::vector<Combiner::CohortScanResult> scanResults(nScan);
      const std::size_t totalEvalTasks = nDue + nColoc + n3d + nScan;
      runFlatParallel(totalEvalTasks, [&](std::size_t idx) {
        if (idx < nDue) {
          const auto& task = dueTasks[idx];
          const auto& group = coLocatedCombiners_[task.gi];
          const auto& pend = group.pendingContinuations[task.pendIdx];
          dueResults[idx] = pend.unionNoncoherent
            ? group.combiner->evaluateMultiLaneContinuationUnionWithNoncoherent(pend.prior, true)
            : group.combiner->evaluateMultiLaneContinuation(pend.prior, true);
        } else if (idx < nDue + nColoc) {
          const std::size_t j = idx - nDue;
          const auto& task = colocCueTasks[j];
          const auto& group = coLocatedCombiners_[task.gi];
          const auto& pend = group.pendingColocatedCues[task.pendIdx];
          colocCueResults[j] = pend.unionNoncoherent
            ? group.combiner->evaluateMultiLaneContinuationUnionWithNoncoherent(pend.prior, true)
            : group.combiner->evaluateMultiLaneContinuation(pend.prior, true);
        } else if (idx < nDue + nColoc + n3d) {
          const std::size_t k = idx - nDue - nColoc;
          const auto& task = cue3dTasks[k];
          const auto& group = coLocatedCombiners_[task.gi];
          const auto& pend = group.pending3dCues[task.pendIdx];
          Combiner::CuedGateConfig gcfg;
          gcfg.segments = pend.segments;
          gcfg.segmentDepth = pend.segmentDepth;
          gcfg.gateDelayHalfKm = pend.gateDelayHalfKm;
          gcfg.gateDopplerHalfHz = pend.gateDopplerHalfHz;
          gcfg.delayStepKm = pend.delayStepKm;
          gcfg.dopplerStepHz = pend.dopplerStepHz;
          gcfg.gateFamilyPfa = pend.gateFamilyPfa;
          gcfg.plannedCueCount = pend.plannedCueCount;
          gcfg.totalSearchedHypotheses = pend.totalSearchedHypotheses;
          gcfg.corrDelayDoppler = pend.corrDelayDoppler;
          gcfg.useMahalanobisEllipse = pend.useMahalanobisEllipse;
          cue3dResults[k] = group.combiner->evaluateCuedSearchGate(
            pend.centerDueHyp, pend.frozenEndSample, gcfg, /*enforceSourceDomain=*/true);
        } else {
          const std::size_t m = idx - nDue - nColoc - n3d;
          const auto& group = coLocatedCombiners_[scanTasks[m].gi];
          scanResults[m] = group.combiner->scanReferenceGrid(
            depth, config_.multiChannelCoherent.maxScanCells);
        }
      });

      // Deterministically assemble evaluation results in exact original index order.
      for (std::size_t i = 0; i < nDue; ++i) {
        const auto& task = dueTasks[i];
        auto& st = states[task.gi];
        const auto& pend = coLocatedCombiners_[task.gi].pendingContinuations[task.pendIdx];
        const auto& eval = dueResults[i];
        if (!eval.valid || !eval.causalDisjoint || !eval.detected) continue;
        // Astra #3: Require genuine age-0 support and build non-fabricated evidence.
        const auto evOpt = makeContributingEvidence(
          st.curEpoch, st.curSeq, pend.totalDepth,
          eval.hasAgeZeroSupport, eval.contributingDepth, eval.contributingSequences);
        if (!evOpt) continue;
        const double dueDelayBins = eval.bestDueState.excessKm / st.refBinKm;
        const double dueDopplerHz = -eval.bestDueState.rangeRateKmS / st.kmSPerHz;
        const double pinnedDopplerHz = -pend.prior.pinnedDueState.rangeRateKmS / st.kmSPerHz;
        const bool hasTransportedBaseline =
          !(eval.transportedDueState.excessKm == 0.0 &&
            eval.transportedDueState.rangeRateKmS == 0.0);
        const double transportedDueDopplerHz =
          hasTransportedBaseline
            ? (-eval.transportedDueState.rangeRateKmS / st.kmSPerHz)
            : pinnedDopplerHz;
        const double baselineDopplerHz =
          std::isfinite(transportedDueDopplerHz) ? transportedDueDopplerHz : pinnedDopplerHz;
        const double residualFreqShiftHz =
          (std::isfinite(dueDopplerHz) && std::isfinite(baselineDopplerHz))
            ? (dueDopplerHz - baselineDopplerHz) : 0.0;
        // Astra #5: Distinguish fitted increment vs absolute rate and require
        // genuine identifiable MeasuredFit provenance before overwriting acceleration.
        const bool hasMeasuredRate =
          eval.rateIdentifiable &&
          eval.rateProvenance == Combiner::RateProvenance::MeasuredFit &&
          std::isfinite(eval.absoluteDopplerRateHzS);
        const double residualRateHzS =
          std::isfinite(eval.residualDopplerRateHzS) ? eval.residualDopplerRateHzS : 0.0;
        const double absoluteRateHzS =
          hasMeasuredRate ? eval.absoluteDopplerRateHzS : 0.0;
        Detection meas(std::vector<double>{dueDelayBins},
                       std::vector<double>{dueDopplerHz},
                       std::vector<double>{eval.equivalentSnrDb});
        meas.set_evidence({*evOpt});
        Tracker::Continuation tc{std::move(meas), pend.prior.frozenSequence,
          st.refItem->position.timestampMs, 0u, 0u, pend.prior.endpointModel, pend.cohort,
          residualRateHzS, residualFreqShiftHz,
          hasMeasuredRate, absoluteRateHzS};
        st.dueAcceptedByTrack[pend.prior.trackId].push_back(std::move(tc));
      }
      for (std::size_t j = 0; j < nColoc; ++j) {
        const auto& task = colocCueTasks[j];
        auto& st = states[task.gi];
        const auto& pend = coLocatedCombiners_[task.gi].pendingColocatedCues[task.pendIdx];
        const auto& eval = colocCueResults[j];
        if (!eval.valid || !eval.causalDisjoint || !eval.detected) continue;
        const auto evOpt = makeContributingEvidence(
          st.curEpoch, st.curSeq, pend.totalDepth,
          eval.hasAgeZeroSupport, eval.contributingDepth, eval.contributingSequences);
        if (!evOpt) continue;
        const double dueDelayBins = eval.bestDueState.excessKm / st.refBinKm;
        const double dueDopplerHz = -eval.bestDueState.rangeRateKmS / st.kmSPerHz;
        st.acceptedCueDets.emplace_back(dueDelayBins, dueDopplerHz, eval.equivalentSnrDb, *evOpt);
      }
      for (std::size_t k = 0; k < n3d; ++k) {
        const auto& task = cue3dTasks[k];
        auto& st = states[task.gi];
        const auto& pend = coLocatedCombiners_[task.gi].pending3dCues[task.pendIdx];
        const auto& gateRes = cue3dResults[k];
        if (!gateRes.valid || !gateRes.causalDisjoint || !gateRes.detected) continue;
        const uint32_t totD = pend.segments * pend.segmentDepth;
        const auto evOpt = makeContributingEvidence(
          st.curEpoch, st.curSeq, totD,
          gateRes.hasAgeZeroSupport, gateRes.contributingDepth, gateRes.contributingSequences);
        if (!evOpt) continue;
        const double bestDelayBins = gateRes.bestHyp.excessKm / st.refBinKm;
        const double bestDopplerHz = -gateRes.bestHyp.rangeRateKmS / st.kmSPerHz;
        st.acceptedCueDets.emplace_back(bestDelayBins, bestDopplerHz, gateRes.equivalentSnrDb, *evOpt);
      }
      for (std::size_t m = 0; m < nScan; ++m) {
        auto& scan = scanResults[m];
        if (!scan.ready) continue;
        auto& frame = states[scanTasks[m].gi].refItem->frame;
        frame.coLocatedCoherentDetections = std::move(scan.detections);
        frame.subthresholdCoherentCandidates = std::move(scan.subthresholdCandidates);
        frame.coherentSearchSpaceCells =
          scan.evaluatedCells * std::max<uint64_t>(1u, scan.motionSearchTrials);
      }

      // Prune evaluated/expired pending tokens & prepare tracker inputs per group.
      std::vector<std::size_t> trackGroups;
      trackGroups.reserve(groupCount);
      for (std::size_t gi = 0; gi < groupCount; ++gi) {
        auto& st = states[gi];
        if (!st.trackerWork) continue;
        auto& group = coLocatedCombiners_[gi];
        auto& frame = st.refItem->frame;
        if (st.hybridWork) {
          group.pendingContinuations.erase(
            std::remove_if(group.pendingContinuations.begin(), group.pendingContinuations.end(),
              [&](const auto& p) { return p.prior.captureEpoch != st.curEpoch || p.prior.dueSequence <= st.curSeq; }),
            group.pendingContinuations.end());
          if (st.hasColocatedCueing) {
            group.pendingColocatedCues.erase(
              std::remove_if(group.pendingColocatedCues.begin(), group.pendingColocatedCues.end(),
                [&](const auto& p) { return p.prior.captureEpoch != st.curEpoch || p.prior.dueSequence <= st.curSeq; }),
              group.pendingColocatedCues.end());
          }
          if (crossTower3dCueingActive_ && !group.pending3dCues.empty()) {
            group.pending3dCues.erase(
              std::remove_if(group.pending3dCues.begin(), group.pending3dCues.end(),
                [&](const auto& p) { return p.captureEpoch != st.curEpoch || p.dueSequence <= st.curSeq; }),
              group.pending3dCues.end());
          }
          if (frame.detections && frame.detections->get_nDetections() > 0 &&
              frame.detections->get_evidence().empty()) {
            std::vector<Detection::Evidence> ordEv(frame.detections->get_nDetections());
            for (auto& e : ordEv) {
              e.epoch = st.curEpoch;
              e.newestSequence = st.curSeq;
              e.depth = 1u;
              e.bank = 0u;
              e.sequences[0] = st.curSeq;
            }
            frame.detections->set_evidence(std::move(ordEv));
          }
          injectCueDetections(frame, st.curEpoch, st.curSeq, st.acceptedCueDets);
        } else if (!frame.coLocatedCoherentDetections.empty() && frame.map) {
          std::vector<std::tuple<double, double, double, Detection::Evidence>> colocCues;
          colocCues.reserve(frame.coLocatedCoherentDetections.size());
          for (const auto& det : frame.coLocatedCoherentDetections) {
            // Recheck #3-pipeline: Require genuine age-0 support and construct
            // truthful evidence strictly from actual contributing sequences;
            // never fabricate consecutive [curSeq, curSeq-1, ...] on censored frames.
            if (!det.hasAgeZeroSupport) continue;
            const uint32_t nominalDepth =
              (det.coherentDepth == 8u || det.coherentDepth == 4u ||
               det.coherentDepth == 2u || det.coherentDepth == 1u)
                ? det.coherentDepth
                : depth;
            const auto evOpt = makeContributingEvidence(
              st.curEpoch, st.curSeq, nominalDepth,
              det.hasAgeZeroSupport, det.contributingDepth, det.contributingSequences);
            if (!evOpt) continue;
            colocCues.emplace_back(det.delayBin, det.dopplerHz, det.snrDb, *evOpt);
          }
          injectCueDetections(frame, st.curEpoch, st.curSeq, colocCues);
        }
        trackGroups.push_back(gi);
      }

      // (c) Run refCtx.products->track(...) per group (independent across groups).
      runFlatParallel(trackGroups.size(), [&](std::size_t idx) {
        const std::size_t gi = trackGroups[idx];
        auto& st = states[gi];
        auto& refItem = *st.refItem;
        auto& refCtx = *st.refCtx;
        auto& frame = refItem.frame;
        pipeline::Products trkIn;
        trkIn.detections = std::move(frame.detections);
        trkIn.integration = std::move(frame.detectorIntegration);
        pipeline::Products trkOut;
        if (st.hybridWork) {
          Tracker::Remeasure remeasure = [&](const std::string& id) {
            const auto it = st.dueAcceptedByTrack.find(id);
            if (it == st.dueAcceptedByTrack.end())
              return std::vector<Tracker::Continuation>{};
            return it->second;
          };
          trkOut = refCtx.products->track(frame.map, refItem.position, std::move(trkIn), std::move(remeasure));
        } else {
          trkOut = refCtx.products->track(frame.map, refItem.position, std::move(trkIn));
        }
        frame.detections = std::move(trkOut.detections);
        frame.detectorIntegration = std::move(trkOut.integration);
        frame.tracks = trkOut.tracks ? std::move(trkOut.tracks) : std::make_unique<Track>();
        frame.trackerDiagnostics = refCtx.products->tracker.frame_diagnostics();
        if (refCtx.replayBirthReceipts && refCtx.config.stages.tracking) {
          std::fprintf(stderr, "VW_REPLAY_TRACKER owner=%p lane=%s epoch=%llu first=%llu end=%llu host=1 initiated=%llu\n",
            static_cast<void*>(&refCtx.products->tracker), refCtx.definition.id.c_str(),
            static_cast<unsigned long long>(refItem.position.epoch),
            static_cast<unsigned long long>(refItem.position.first),
            static_cast<unsigned long long>(refItem.position.end),
            static_cast<unsigned long long>(frame.trackerDiagnostics.initiated));
        }
        refItem.trackerDeferred = false;
      });

      // Phase C (plan cohorts + partner cues sequentially, flat-parallel freeze ALL
      // (gi, seedIdx, model) jobs across ALL groups, deterministically retarget & push).
      const std::array<std::pair<uint32_t, uint32_t>, 3> segSpecs{{{1u, 2u}, {1u, 4u}, hybSlot}};
      std::vector<PrimaryFreezeTask> primaryFreezeTasks;
      std::vector<ColocFreezeTask> colocFreezeTasks;
      for (std::size_t gi = 0; gi < groupCount; ++gi) {
        auto& st = states[gi];
        if (!st.hybridWork) continue;
        auto& group = coLocatedCombiners_[gi];
        auto& refItem = *st.refItem;
        auto& refCtx = *st.refCtx;
        auto& frame = refItem.frame;

        // (d) Freeze at most ONE continuation cohort for (curEpoch, curSeq)
        //     using the exact credited, measured, ordinary-source seed population
        //     (Astra #1 duplicate-cohort guard + Astra #4 aligned seeds + retargetPriorHorizon).
        if (st.pushed && st.curSeq > 0 &&
            (group.lastFrozenEpoch != st.curEpoch || group.lastFrozenSequence != st.curSeq)) {
          const uint64_t spanSamples = refItem.position.end - refItem.position.first;
          const uint64_t hopSamples = (group.latestHopSamples > 0 && group.latestHopSamples <= spanSamples)
            ? group.latestHopSamples : spanSamples;
          st.seedPlan = planCausalContinuationCohort(
            refCtx.products->tracker, st.curEpoch, st.curSeq, spanSamples, hopSamples, st.primaryFamilyPfa);
          if (st.seedPlan.cohort && !st.seedPlan.seeds.empty()) {
            group.lastFrozenEpoch = st.curEpoch;
            group.lastFrozenSequence = st.curSeq;
            for (std::size_t seedIdx = 0; seedIdx < st.seedPlan.seeds.size(); ++seedIdx) {
              const auto& sd = st.seedPlan.seeds[seedIdx];
              const Combiner::KinematicHypothesis seedHyp{
                sd.delay * st.refBinKm, -sd.doppler * st.kmSPerHz, -sd.acceleration * st.kmSPerHz};
              for (uint32_t model = 0; model < integration::CausalContinuationCohort::endpointModels; ++model) {
                primaryFreezeTasks.push_back({gi, seedIdx, model, seedHyp});
              }
            }
          }
        }

        // (d2) Freeze co-located partner cues for THIS exact interval under groupShares.colocatedCue.
        if (st.pushed && st.hasColocatedCueing && st.curSeq > 0 && st.groupShares.colocatedCue > 0.0 &&
            (group.lastColocCueFrozenEpoch != st.curEpoch || group.lastColocCueFrozenSequence != st.curSeq)) {
          auto& uncoveredPartnerCues = st.uncoveredPartnerCues;
          constexpr std::size_t kMaxColocCues = 16;
          for (std::size_t li = 1; li < group.laneIndices.size() && uncoveredPartnerCues.size() < kMaxColocCues; ++li) {
            const std::size_t pIdx = group.laneIndices[li];
            const auto pIt = laneByKey[pIdx].find(intervalKey);
            if (pIt == laneByKey[pIdx].end() || !pIt->second->frame.tracks) continue;
            const auto& pCtx = *contexts_[pIdx];
            auto& pTracks = *pIt->second->frame.tracks;
            const double pBinKm = Combiner::kSpeedOfLightKmS / double(pCtx.definition.outputRateHz);
            const double pKmSPerHz = Combiner::kSpeedOfLightKmS / double(pCtx.definition.frequencyHz);
            for (uint64_t pti = 0; pti < pTracks.get_n() && uncoveredPartnerCues.size() < kMaxColocCues; ++pti) {
              const auto pst = pTracks.get_state(pti);
              if (pst != "ACTIVE" && pst != "ASSOCIATED") continue;
              auto pDet = pTracks.get_current(pti);
              if (pDet.get_nDetections() == 0) continue;
              const double pExcessKm = pDet.get_delay().front() * pBinKm;
              const double pRateKmS = -pDet.get_doppler().front() * pKmSPerHz;
              const double pAccKmS2 = pTracks.get_acceleration_estimated(pti)
                ? (-pTracks.get_acceleration(pti) * pKmSPerHz) : 0.0;
              const double pRefDopHz = -pRateKmS / st.kmSPerHz;
              bool covered = false;
              if (frame.tracks) {
                for (uint64_t rti = 0; rti < frame.tracks->get_n(); ++rti) {
                  const auto rst = frame.tracks->get_state(rti);
                  if (rst != "ACTIVE" && rst != "ASSOCIATED")
                    continue;
                  auto rDet = frame.tracks->get_current(rti);
                  if (rDet.get_nDetections() == 0) continue;
                  const double rExcessKm = rDet.get_delay().front() * st.refBinKm;
                  const double rDopHz = rDet.get_doppler().front();
                  if (std::abs(pExcessKm - rExcessKm) <= 0.40 &&
                      std::abs(pRefDopHz - rDopHz) <= 6.0) {
                    covered = true;
                    break;
                  }
                }
              }
              if (covered) continue;
              for (const auto& existing : uncoveredPartnerCues) {
                if (std::abs(pExcessKm - existing.second.excessKm) <= 0.30 &&
                    std::abs(pRateKmS - existing.second.rangeRateKmS) <= 0.015) {
                  covered = true;
                  break;
                }
              }
              if (!covered) {
                uncoveredPartnerCues.emplace_back(
                  pCtx.definition.id + ":" + pTracks.get_id(pti),
                  Combiner::KinematicHypothesis{pExcessKm, pRateKmS, pAccKmS2});
              }
            }
          }
          if (!uncoveredPartnerCues.empty()) {
            group.lastColocCueFrozenEpoch = st.curEpoch;
            group.lastColocCueFrozenSequence = st.curSeq;
            const double colocCueFamilyPfa = config_.pfa * st.groupShares.colocatedCue;
            const uint64_t totalCueTrials = uint64_t(uncoveredPartnerCues.size()) *
              uint64_t(integration::CausalContinuationCohort::endpointModels);
            const double cueTokenPfa = std::min(
              0.5, colocCueFamilyPfa / double(std::max<uint64_t>(1u, totalCueTrials)));
            for (std::size_t cueIdx = 0; cueIdx < uncoveredPartnerCues.size(); ++cueIdx) {
              for (uint32_t model = 0; model < integration::CausalContinuationCohort::endpointModels; ++model) {
                colocFreezeTasks.push_back({gi, cueIdx, model, cueTokenPfa});
              }
            }
          }
        }
      }

      const std::size_t nPrimFreeze = primaryFreezeTasks.size();
      const std::size_t nColocFreeze = colocFreezeTasks.size();
      std::vector<Combiner::MultiLaneContinuationPrior> primaryFreezeResults(nPrimFreeze);
      std::vector<Combiner::MultiLaneContinuationPrior> colocFreezeResults(nColocFreeze);
      runFlatParallel(nPrimFreeze + nColocFreeze, [&](std::size_t idx) {
        if (idx < nPrimFreeze) {
          const auto& task = primaryFreezeTasks[idx];
          const auto& group = coLocatedCombiners_[task.gi];
          const auto& st = states[task.gi];
          const auto& sd = st.seedPlan.seeds[task.seedIdx];
          primaryFreezeResults[idx] = group.combiner->freezeMultiLaneContinuationPrior(
            sd.id, task.seedHyp, priorDepth, segSpecs[0].first, segSpecs[0].second,
            task.model, st.seedPlan.cohort->testPfa, true);
        } else {
          const std::size_t j = idx - nPrimFreeze;
          const auto& task = colocFreezeTasks[j];
          const auto& group = coLocatedCombiners_[task.gi];
          const auto& cue = states[task.gi].uncoveredPartnerCues[task.cueIdx];
          colocFreezeResults[j] = group.combiner->freezeMultiLaneContinuationPrior(
            cue.first, cue.second, priorDepth, hybSlot.first, hybSlot.second,
            task.model, task.cueTokenPfa, true);
        }
      });

      // Deterministically retarget and push in exact original (gi, seedIdx, model, si) order.
      for (std::size_t k = 0; k < nPrimFreeze; ++k) {
        const auto& task = primaryFreezeTasks[k];
        const auto& basePrior = primaryFreezeResults[k];
        if (!basePrior.valid) continue;
        auto& group = coLocatedCombiners_[task.gi];
        const auto& st = states[task.gi];
        const auto& sd = st.seedPlan.seeds[task.seedIdx];
        for (std::size_t si = 0; si < segSpecs.size(); ++si) {
          const auto& sp = segSpecs[si];
          const uint32_t totalDepth = sp.first * sp.second;
          auto pr = (si == 0)
            ? basePrior
            : group.combiner->retargetPriorHorizon(
                basePrior, sp.first, sp.second, st.seedPlan.cohort->testPfa);
          const bool useUnion = configureHybridSlotPrior(pr, totalDepth);
          if (pr.valid && st.seedPlan.cohort->permitsToken(
                sd.id, pr.captureEpoch, pr.frozenSequence, pr.dueSequence,
                totalDepth, task.model, st.seedPlan.cohort->familyPfa)) {
            const bool dupToken = std::any_of(
              group.pendingContinuations.begin(), group.pendingContinuations.end(),
              [&](const auto& existing) {
                return existing.prior.captureEpoch == pr.captureEpoch &&
                       existing.prior.dueSequence == pr.dueSequence &&
                       existing.prior.trackId == pr.trackId &&
                       existing.prior.endpointModel == pr.endpointModel &&
                       existing.totalDepth == totalDepth;
              });
            if (!dupToken) {
              group.pendingContinuations.push_back(
                {std::move(pr), st.seedPlan.cohort, totalDepth, useUnion});
            }
          }
        }
      }
      const uint32_t hybTotalDepth = hybSlot.first * hybSlot.second;
      for (std::size_t k = 0; k < nColocFreeze; ++k) {
        const auto& task = colocFreezeTasks[k];
        auto pr = std::move(colocFreezeResults[k]);
        const bool useUnion = configureHybridSlotPrior(pr, hybTotalDepth);
        if (pr.valid) {
          coLocatedCombiners_[task.gi].pendingColocatedCues.push_back(
            {std::move(pr), hybTotalDepth, useUnion});
        }
      }

      uint64_t intervalTimestampMs = 0u;
      uint64_t intervalMaxGroupSequence = 0u;
      for (std::size_t gi = 0; gi < groupCount; ++gi) {
        intervalTimestampMs = std::max(intervalTimestampMs, groupTimestamps[gi]);
        intervalMaxGroupSequence = std::max(intervalMaxGroupSequence, groupMaxSeqs[gi]);
      }

      // (e) Cross-tower confirmed 3D multi-site tracker update & delayed disjoint gate
      //     scheduling for THIS chronological interval under resolved crossTower3dPfaFraction_.
      if (crossTower3dCueingActive_ && crossTower3dPfaFraction_ > 0.0 && intervalMaxGroupSequence > 0) {
        using CueTracker = integration::ConfirmedMultisiteCueTracker;
        std::vector<CueTracker::SiteTrackObs> siteObs;
        for (std::size_t gi = 0; gi < coLocatedCombiners_.size(); ++gi) {
          const auto& grp = coLocatedCombiners_[gi];
          if (!grp.hasTxEnu || grp.laneIndices.empty()) continue;
          std::vector<CueTracker::SiteTrackObs> grpObs;
          for (const std::size_t idx : grp.laneIndices) {
            const auto it = laneByKey[idx].find(intervalKey);
            if (it == laneByKey[idx].end() || !it->second->frame.tracks) continue;
            const auto& ctx = *contexts_[idx];
            auto& trks = *it->second->frame.tracks;
            const double binKm = Combiner::kSpeedOfLightKmS / double(ctx.definition.outputRateHz);
            const double kmSPerHz = Combiner::kSpeedOfLightKmS / double(ctx.definition.frequencyHz);
            for (uint64_t ti = 0; ti < trks.get_n(); ++ti) {
              if (trks.get_state(ti) != "ACTIVE") continue;
              auto det = trks.get_current(ti);
              if (det.get_nDetections() == 0) continue;
              const double exKm = det.get_delay().front() * binKm;
              const double rrKmS = -det.get_doppler().front() * kmSPerHz;
              const double accKmS2 = trks.get_acceleration_estimated(ti)
                ? (-trks.get_acceleration(ti) * kmSPerHz) : 0.0;
              bool dup = false;
              for (const auto& existing : grpObs) {
                if (std::abs(exKm - existing.excessKm) <= 0.30 &&
                    std::abs(rrKmS - existing.rangeRateKmS) <= 0.015) {
                  dup = true;
                  break;
                }
              }
              if (!dup) {
                // H12: Lane-qualify co-located native track IDs so independent lane trackers emitting "0000" never collide.
                const std::string obsTrackId = (grp.laneIndices.size() > 1u)
                  ? (ctx.definition.id + ":" + trks.get_id(ti))
                  : trks.get_id(ti);
                grpObs.push_back(CueTracker::SiteTrackObs{
                  int(gi), grp.txEnuKm, exKm, rrKmS, accKmS2, obsTrackId});
              }
            }
          }
          for (auto& o : grpObs) siteObs.push_back(std::move(o));
        }

        std::vector<CueTracker::BearingObs> bearingObs;
        // (1) Extract calibrated local bearing estimates from any lane with loaded bearing calibration
        for (std::size_t gi = 0; gi < coLocatedCombiners_.size(); ++gi) {
          for (const std::size_t idx : coLocatedCombiners_[gi].laneIndices) {
            const auto& laneCtx = *contexts_[idx];
            const bool laneCalibrated =
              !laneCtx.definition.bearingManifoldFile.empty() || !config_.bearingManifoldFile.empty();
            if (!laneCalibrated) continue;
            const auto it = laneByKey[idx].find(intervalKey);
            if (it == laneByKey[idx].end() || !it->second->frame.residentProducts ||
                it->second->frame.residentProducts->bearing.empty()) continue;
            rapidjson::Document bdoc;
            bdoc.Parse(it->second->frame.residentProducts->bearing.c_str());
            if (bdoc.HasParseError() || !bdoc.IsObject()) continue;
            if (bdoc.HasMember("available") && bdoc["available"].IsBool() && !bdoc["available"].GetBool()) continue;
            if (bdoc.HasMember("calibrated") && bdoc["calibrated"].IsBool() && !bdoc["calibrated"].GetBool()) continue;
            if (!bdoc.HasMember("data") || !bdoc["data"].IsArray()) continue;
            const uint64_t frameTsMs = (bdoc.HasMember("timestamp") && bdoc["timestamp"].IsNumber())
              ? uint64_t(std::max(0.0, bdoc["timestamp"].GetDouble())) : intervalTimestampMs;
            for (const auto& row : bdoc["data"].GetArray()) {
              if (!row.IsObject()) continue;
              if (!row.HasMember("state") || !row["state"].IsString()) continue;
              const std::string stStr = row["state"].GetString();
              if (stStr != "ACTIVE" && stStr != "ASSOCIATED" && stStr != "CONFIRMED") continue;
              if (!row.HasMember("resolved") || !row["resolved"].IsBool() || !row["resolved"].GetBool()) continue;
              if (row.HasMember("publishable") && row["publishable"].IsBool() && !row["publishable"].GetBool()) continue;
              if (row.HasMember("stationary_clutter") && row["stationary_clutter"].IsBool() && row["stationary_clutter"].GetBool()) continue;
              if (row.HasMember("temporal_consistency") && row["temporal_consistency"].IsNumber() &&
                  row["temporal_consistency"].GetDouble() < 0.75) continue;
              if (row.HasMember("consistent_samples") && row["consistent_samples"].IsNumber() &&
                  row["consistent_samples"].GetDouble() < 3.0) continue;
              if (row.HasMember("current_peak_separation_db") && row["current_peak_separation_db"].IsNumber() &&
                  row["current_peak_separation_db"].GetDouble() < 3.0) continue;
              if (row.HasMember("peak_separation_db") && row["peak_separation_db"].IsNumber() &&
                  row["peak_separation_db"].GetDouble() < 3.0) continue;
              if (row.HasMember("candidates") && row["candidates"].IsArray() && row["candidates"].Size() > 1) {
                const auto& cands = row["candidates"].GetArray();
                if (cands[0].IsObject() && cands[1].IsObject() &&
                    cands[0].HasMember("support") && cands[0]["support"].IsNumber() &&
                    cands[1].HasMember("support") && cands[1]["support"].IsNumber() &&
                    cands[0]["support"].GetDouble() > 0.0 &&
                    cands[1]["support"].GetDouble() >= 0.50 * cands[0]["support"].GetDouble())
                  continue;
              }
              // Prefer instantaneous current_bearing_deg_true over 100-CPI historical circular mean (H1)
              const bool hasCurr = row.HasMember("current_bearing_deg_true") && row["current_bearing_deg_true"].IsNumber();
              const bool hasMean = row.HasMember("bearing_deg_true") && row["bearing_deg_true"].IsNumber();
              if (!hasCurr && !hasMean) continue;
              if (!row.HasMember("uncertainty_deg") || !row["uncertainty_deg"].IsNumber()) continue;
              const double bDeg = hasCurr ? row["current_bearing_deg_true"].GetDouble() : row["bearing_deg_true"].GetDouble();
              double uDeg = row["uncertainty_deg"].GetDouble();
              if (hasCurr && hasMean) {
                double diff = std::fmod(bDeg - row["bearing_deg_true"].GetDouble() + 540.0, 360.0) - 180.0;
                uDeg = std::hypot(uDeg, 0.5 * std::abs(diff));
              }
              if (!std::isfinite(bDeg) || !std::isfinite(uDeg) || !(uDeg > 0.0)) continue;
              CueTracker::BearingObs bo;
              bo.bearingDegTrue = bDeg;
              bo.sigmaDeg = uDeg;
              bo.ageSec = 0.0;
              bo.sourceSiteIndex = int(gi);
              if (row.HasMember("id") && row["id"].IsString()) bo.trackId = row["id"].GetString();
              else if (row.HasMember("track_id") && row["track_id"].IsString()) bo.trackId = row["track_id"].GetString();
              // H12: Match lane-qualified co-located RF track IDs when multiple lanes share a tower group.
              if (!bo.trackId.empty() && coLocatedCombiners_[gi].laneIndices.size() > 1u) {
                bo.trackId = laneCtx.definition.id + ":" + bo.trackId;
              }
              bo.acquisitionKey = "local:" + laneCtx.definition.id + ":" + bo.trackId + ":" + std::to_string(frameTsMs);
              bearingObs.push_back(std::move(bo));
            }
          }
        }
        // (2) Poll external/federated calibrated KrakenSDR bearing snapshot file safely (C2 / M3 / Subagent #1,#3,#7)
        if (!config_.multiChannelCoherent.externalBearingCueFile.empty() &&
            !config_.offlineReplay && multisiteCueTracker_.config.hasReceiverOrigin) {
          std::error_code ec;
          const std::filesystem::path bPath(config_.multiChannelCoherent.externalBearingCueFile);
          const auto st = std::filesystem::symlink_status(bPath, ec);
          if (ec || !std::filesystem::is_regular_file(st)) {
            cachedExternalBearings_.clear();
            lastExternalBearingMtimeNs_ = 0;
          } else {
            const auto fsize = std::filesystem::file_size(bPath, ec);
            const auto ftime = std::filesystem::last_write_time(bPath, ec);
            if (ec || fsize > 262144u) {
              // M9: Never keep stale cached bearings alive when replaced by an unreadable or oversized file.
              cachedExternalBearings_.clear();
              lastExternalBearingMtimeNs_ = 0;
            } else {
              const int64_t mtimeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                ftime.time_since_epoch()).count();
              if (mtimeNs != lastExternalBearingMtimeNs_) {
                std::ifstream bfs(bPath, std::ios::binary);
                bool parsedOk = false;
                if (bfs) {
                  std::string content(std::size_t(fsize), '\0');
                  bfs.read(content.data(), std::streamsize(fsize));
                  rapidjson::Document edoc;
                  edoc.Parse(content.c_str());
                  if (!edoc.HasParseError() && edoc.IsObject()) {
                    parsedOk = true;
                    std::vector<CachedExternalBearing> parsed;
                    const uint64_t docTsMs = (edoc.HasMember("timestamp_ms") && edoc["timestamp_ms"].IsNumber())
                      ? uint64_t(std::max(0.0, edoc["timestamp_ms"].GetDouble())) : 0u;
                    if (edoc.HasMember("bearings") && edoc["bearings"].IsArray()) {
                      for (const auto& row : edoc["bearings"].GetArray()) {
                        if (!row.IsObject()) continue;
                        if (row.HasMember("replay") && row["replay"].IsBool() && row["replay"].GetBool()) continue;
                        if (!row.HasMember("calibrated") || !row["calibrated"].IsBool() || !row["calibrated"].GetBool()) continue;
                        if (!row.HasMember("resolved") || !row["resolved"].IsBool() || !row["resolved"].GetBool()) continue;
                        if (row.HasMember("stationary_clutter") && row["stationary_clutter"].IsBool() && row["stationary_clutter"].GetBool()) continue;
                        if (row.HasMember("temporal_consistency") && row["temporal_consistency"].IsNumber() &&
                            row["temporal_consistency"].GetDouble() < 0.75) continue;
                        if (row.HasMember("consistent_samples") && row["consistent_samples"].IsNumber() &&
                            row["consistent_samples"].GetDouble() < 3.0) continue;
                        // M2: Consistent 3.0 dB peak separation across JS exporter, local native, and external native paths.
                        if (row.HasMember("peak_separation_db") && row["peak_separation_db"].IsNumber() &&
                            row["peak_separation_db"].GetDouble() < 3.0) continue;
                        if (!row.HasMember("bearing_deg_true") || !row["bearing_deg_true"].IsNumber()) continue;
                        if (!row.HasMember("uncertainty_deg") || !row["uncertainty_deg"].IsNumber()) continue;
                        // Require valid remote receiver coordinates (never default missing RX to local origin, M3/Subagent #7)
                        if (!row.HasMember("receiver") || !row["receiver"].IsObject()) continue;
                        const auto& rxObj = row["receiver"];
                        if (!rxObj.HasMember("latitude") || !rxObj["latitude"].IsNumber() ||
                            !rxObj.HasMember("longitude") || !rxObj["longitude"].IsNumber() ||
                            !rxObj.HasMember("altitude") || !rxObj["altitude"].IsNumber()) continue;
                        const double lat = rxObj["latitude"].GetDouble();
                        const double lon = rxObj["longitude"].GetDouble();
                        const double alt = rxObj["altitude"].GetDouble();
                        if (!std::isfinite(lat) || !std::isfinite(lon) || !std::isfinite(alt) ||
                            std::abs(lat) > 90.0 || std::abs(lon) > 180.0) continue;
                        // Require valid per-row or document acquisition timestamp (C2)
                        const uint64_t rowTsMs = (row.HasMember("timestamp_ms") && row["timestamp_ms"].IsNumber() &&
                            row["timestamp_ms"].GetDouble() > 0.0)
                          ? uint64_t(row["timestamp_ms"].GetDouble()) : docTsMs;
                        if (rowTsMs == 0u) continue;
                        const double bDeg = row["bearing_deg_true"].GetDouble();
                        const double uDeg = row["uncertainty_deg"].GetDouble();
                        if (!std::isfinite(bDeg) || !std::isfinite(uDeg) || !(uDeg > 0.0)) continue;
                        CueTracker::BearingObs bo;
                        bo.bearingDegTrue = bDeg;
                        bo.sigmaDeg = uDeg;
                        bo.rxEnuKm = CueTracker::wgs84ToEnuKm(
                          multisiteCueTracker_.config.receiverOriginLatLonAltM, {lat, lon, alt});
                        if (row.HasMember("track_id") && row["track_id"].IsString())
                          bo.trackId = row["track_id"].GetString();
                        const std::string nodeIdStr = (row.HasMember("node_id") && row["node_id"].IsString())
                          ? std::string(row["node_id"].GetString()) : std::string("ext");
                        const uint64_t acqIdTs = (row.HasMember("source_timestamp_ms") && row["source_timestamp_ms"].IsNumber() &&
                            row["source_timestamp_ms"].GetDouble() > 0.0)
                          ? uint64_t(row["source_timestamp_ms"].GetDouble()) : rowTsMs;
                        const std::string laneIdStr = (row.HasMember("lane_id") && row["lane_id"].IsString())
                          ? std::string(row["lane_id"].GetString()) : std::string();
                        bo.acquisitionKey = nodeIdStr + ":" + laneIdStr + ":" + bo.trackId + ":" + std::to_string(acqIdTs);
                        parsed.push_back({std::move(bo), rowTsMs});
                      }
                    }
                    cachedExternalBearings_ = std::move(parsed);
                    lastExternalBearingMtimeNs_ = mtimeNs;
                  }
                }
                if (!parsedOk) {
                  // M9: Malformed replacement invalidates stale cache immediately.
                  cachedExternalBearings_.clear();
                  lastExternalBearingMtimeNs_ = mtimeNs;
                }
              }
            }
            // H10: Evaluate bearing age relative to the processed CPI's Unix-epoch timestamp when available
            // (eliminates pipeline-latency displacement between CPI event time and wall-clock time).
            const int64_t wallEpochMs = std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch()).count();
            const int64_t refEpochMs = (intervalTimestampMs > 1000000000000ull)
              ? int64_t(intervalTimestampMs) : wallEpochMs;
            for (const auto& entry : cachedExternalBearings_) {
              if (entry.acquisitionTimestampMs == 0u) continue;
              const double ageSec = (double(refEpochMs) - double(entry.acquisitionTimestampMs)) * 1e-3;
              if (ageSec >= -0.25 && ageSec <= multisiteCueTracker_.config.bearingMaxAgeSec) {
                auto bo = entry.obs;
                bo.ageSec = ageSec;
                bearingObs.push_back(std::move(bo));
              }
            }
          }
        }

        double dtSec = config_.cpiSeconds;
        if (lastMultisiteTimestampMs_ > 0 && intervalTimestampMs > lastMultisiteTimestampMs_) {
          dtSec = double(intervalTimestampMs - lastMultisiteTimestampMs_) * 1e-3;
        }
        if (intervalTimestampMs > 0) lastMultisiteTimestampMs_ = intervalTimestampMs;
        ++cueStatsCpis_;
        cueStatsExtBearingsRead_ += uint64_t(bearingObs.size());
        multisiteCueTracker_.update(intervalMaxGroupSequence, dtSec, siteObs, bearingObs);

        const auto confirmed3d = multisiteCueTracker_.confirmedTracks();
        for (const auto& trk3d : confirmed3d) {
          if (trk3d.isMirrorAlt) continue;
          if (trk3d.source == CueTracker::CueSource::Triple3D) ++cueStatsTracks3d_;
          else if (trk3d.source == CueTracker::CueSource::TwoTowerBearing) ++cueStatsTracks2tBearing_;
          else if (trk3d.source == CueTracker::CueSource::TwoTowerTma) ++cueStatsTracks2tTma_;
        }
        if (!confirmed3d.empty()) {
          const uint32_t hybTotalDepth = hybSlot.first * hybSlot.second;
          const double gateFamilyPfa = config_.pfa * crossTower3dPfaFraction_;
          const double maxGateDelayKm = config_.multiChannelCoherent.crossTower3dGateDelayKm;
          const double maxGateDopHz = config_.multiChannelCoherent.crossTower3dGateDopplerHz;
          const double covDelayTolKm = std::max(0.5, maxGateDelayKm);
          const double covDopTolHz = std::max(6.0, maxGateDopHz);
          constexpr double kSigmaGate = 2.5;
          constexpr std::size_t kMax3dCuesPerGroup = 8;
          constexpr std::size_t kMaxTmaCuesPerGroup = 2;

          for (std::size_t gi = 0; gi < groupCount; ++gi) {
            auto& grp = coLocatedCombiners_[gi];
            // Recheck #7: Guard against stale 3D cue gate budget — only schedule
            // for target group `gi` when `gi` genuinely pushed a current-interval
            // cohort and has not already frozen a 3D cue batch at this sequence.
            if (!groupPushed[gi]) continue;
            if (!grp.hasTxEnu || !grp.combiner || grp.laneIndices.empty() ||
                grp.latestSequence == 0 || grp.latestEndSample <= grp.latestFirstSample)
              continue;
            if (grp.last3dCueFrozenEpoch == grp.latestEpoch &&
                grp.last3dCueFrozenSequence == grp.latestSequence)
              continue;
            const std::size_t refIdx = grp.laneIndices.front();
            const auto refIt = laneByKey[refIdx].find(intervalKey);
            if (refIt == laneByKey[refIdx].end()) continue;
            const auto& refCtx = *contexts_[refIdx];
            const auto& refFrame = refIt->second->frame;
            const double refBinKm = Combiner::kSpeedOfLightKmS / double(refCtx.definition.outputRateHz);
            const double kmSPerHz = Combiner::kSpeedOfLightKmS / double(refCtx.definition.frequencyHz);
            Track* refTracks = refFrame.tracks ? refFrame.tracks.get() : nullptr;
            const double delayStepKm = std::max(0.10, refBinKm);
            const double dopStepHz = (refFrame.map && refFrame.map->doppler.size() >= 2)
              ? std::max(0.5, std::abs(refFrame.map->doppler[1] - refFrame.map->doppler[0]))
              : 2.0;

            const uint64_t spanSamples = grp.latestEndSample - grp.latestFirstSample;
            const auto schedule3d = resolveFuture3dCueSchedule(
              spanSamples, grp.latestHopSamples, captureRateHz_,
              config_.cpiSeconds, hybTotalDepth);
            const uint64_t dueOffsetCpis = schedule3d.dueOffsetCpis;
            const double leadSec = schedule3d.leadSec;

            struct Planned3dGate
            {
              Combiner::KinematicHypothesis dueHyp;
              double gateDelayHalfKm;
              double gateDopplerHalfHz;
              double corrDelayDoppler;
              bool useMahalanobisEllipse;
              uint64_t cells;
              CueTracker::CueSource source;
            };
            std::vector<Planned3dGate> plannedGates;
            std::set<uint64_t> admittedPrimaryIds;
            uint64_t totalSearchedHyps = 0;
            std::size_t tmaGatesPlanned = 0;
            // Priority-ordered two-pass gate planning: Triple3D -> TwoTowerBearing -> TwoTowerTma (capped at 2)
            // so wide TMA strips never crowd out or Bonferroni-dilute high-precision 3D/bearing cues,
            // and mirror altTracks are NEVER scheduled without their primary branch (R2 HIGH-2).
            for (const auto tier : {CueTracker::CueSource::Triple3D, CueTracker::CueSource::TwoTowerBearing, CueTracker::CueSource::TwoTowerTma}) {
            for (int pass = 0; pass < 2; ++pass) {
            for (const auto& trk3d : confirmed3d) {
              if (plannedGates.size() >= kMax3dCuesPerGroup) break;
              if (trk3d.source != tier) continue;
              if (tier == CueTracker::CueSource::TwoTowerTma && tmaGatesPlanned >= kMaxTmaCuesPerGroup) break;
              if ((pass == 0) == trk3d.isMirrorAlt) continue;
              if (trk3d.isMirrorAlt && !admittedPrimaryIds.count(trk3d.mirrorPrimaryId)) continue;
              const auto nowHyp = CueTracker::projectState(
                trk3d.posEnuKm, trk3d.velEnuKmS, grp.txEnuKm, 0.0);
              const double nowDopHz = -nowHyp.rangeRateKmS / kmSPerHz;
              bool covered = false;
              if (refTracks) {
                for (uint64_t rti = 0; rti < refTracks->get_n(); ++rti) {
                  const auto rst = refTracks->get_state(rti);
                  if (rst != "ACTIVE" && rst != "ASSOCIATED" && rst != "COASTING" && rst != "TENTATIVE")
                    continue;
                  auto rDet = refTracks->get_current(rti);
                  if (rDet.get_nDetections() == 0) continue;
                  const double rExcessKm = rDet.get_delay().front() * refBinKm;
                  const double rDopHz = rDet.get_doppler().front();
                  if (std::abs(nowHyp.excessKm - rExcessKm) <= covDelayTolKm &&
                      std::abs(nowDopHz - rDopHz) <= covDopTolHz) {
                    covered = true;
                    break;
                  }
                }
              }
              if (covered) continue;

              const auto proj = CueTracker::projectStateWithUncertainty(
                trk3d, grp.txEnuKm, refCtx.definition.frequencyHz, leadSec,
                multisiteCueTracker_.config.propagationAccelSigmaKmS2);
              if (!proj.valid) continue;
              const double reqDelayKm = kSigmaGate * proj.sigmaDelayKm;
              const double reqDopHz = kSigmaGate * proj.sigmaDopplerHz;
              const bool isTwoTowerAssisted = (trk3d.source != CueTracker::CueSource::Triple3D);
              const double effMaxDelayKm = isTwoTowerAssisted
                ? config_.multiChannelCoherent.crossTowerStripGateDelayKm
                : maxGateDelayKm;
              const double effMaxDopHz = isTwoTowerAssisted
                ? config_.multiChannelCoherent.crossTowerStripGateDopplerHz
                : maxGateDopHz;
              if (!std::isfinite(reqDelayKm) || !std::isfinite(reqDopHz) ||
                  reqDelayKm > effMaxDelayKm || reqDopHz > effMaxDopHz)
                continue;
              const bool useEllipse = isTwoTowerAssisted || std::abs(proj.corrDelayDoppler) >= 0.15;
              const uint64_t cells = Combiner::cuedGateCellCount(
                reqDelayKm, reqDopHz, delayStepKm, dopStepHz, proj.corrDelayDoppler, useEllipse);
              if (cells == 0) continue;
              if (isTwoTowerAssisted && cells > uint64_t(config_.multiChannelCoherent.crossTowerStripMaxCells))
                continue;
              if (!trk3d.isMirrorAlt) admittedPrimaryIds.insert(trk3d.id);
              if (trk3d.source == CueTracker::CueSource::TwoTowerTma) ++tmaGatesPlanned;
              plannedGates.push_back({proj.hyp, reqDelayKm, reqDopHz, proj.corrDelayDoppler, useEllipse, cells, trk3d.source});
              totalSearchedHyps += cells;
            }
            }
            }
            if (!plannedGates.empty() && totalSearchedHyps > 0) {
              const uint32_t plannedCount = uint32_t(plannedGates.size());
              const uint64_t dueSeq = grp.latestSequence + dueOffsetCpis;
              // Enforce one complete 3D gate budget per (group, curEpoch, dueSequence).
              const bool dueAlreadyScheduled = std::any_of(
                grp.pending3dCues.begin(), grp.pending3dCues.end(),
                [&](const auto& existing) {
                  return existing.captureEpoch == grp.latestEpoch &&
                         existing.dueSequence == dueSeq;
                });
              if (!dueAlreadyScheduled) {
                grp.last3dCueFrozenEpoch = grp.latestEpoch;
                grp.last3dCueFrozenSequence = grp.latestSequence;
                for (const auto& pg : plannedGates) {
                  if (pg.source == CueTracker::CueSource::Triple3D) ++cueStatsGates3d_;
                  else if (pg.source == CueTracker::CueSource::TwoTowerBearing) ++cueStatsGates2tBearing_;
                  else if (pg.source == CueTracker::CueSource::TwoTowerTma) ++cueStatsGates2tTma_;
                  grp.pending3dCues.push_back(CoLocatedCombinerGroup::Pending3dCue{
                    grp.latestEpoch, grp.latestEndSample, dueSeq,
                    hybSlot.first, hybSlot.second, plannedCount, totalSearchedHyps,
                    pg.gateDelayHalfKm, pg.gateDopplerHalfHz, delayStepKm, dopStepHz,
                    gateFamilyPfa, pg.dueHyp, pg.corrDelayDoppler, pg.useMahalanobisEllipse});
                }
              }
            }
          }
        }
        const bool firstTwoTowerHit = !cueStatsFirstTwoTowerLogged_ &&
          (cueStatsGates2tBearing_ > 0 || cueStatsGates2tTma_ > 0 || cueStatsExtBearingsRead_ > 0);
        if (firstTwoTowerHit || (cueStatsCpis_ > 0 && (cueStatsCpis_ % 600u) == 0u)) {
          if (firstTwoTowerHit) cueStatsFirstTwoTowerLogged_ = true;
          std::cout << "[RadarBank][MCC][CueStats] cpis=" << cueStatsCpis_
                    << " ext_bearings=" << cueStatsExtBearingsRead_
                    << " trk(3d=" << cueStatsTracks3d_
                    << ",2t_brg=" << cueStatsTracks2tBearing_
                    << ",2t_tma=" << cueStatsTracks2tTma_ << ")"
                    << " gates(3d=" << cueStatsGates3d_
                    << ",2t_brg=" << cueStatsGates2tBearing_
                    << ",2t_tma=" << cueStatsGates2tTma_ << ")" << std::endl;
        }
      }
    }
    lastMccMs_ = elapsedMs(mccStart);
  }

  // Defensive sweep: complete any still-deferred tracker items not covered by a group.
  for (std::size_t idx = 0; idx < perContext.size(); ++idx) {
    auto& ctx = *contexts_[idx];
    for (auto& item : perContext[idx]) {
      if (!item.trackerDeferred) continue;
      pipeline::Products trkIn;
      trkIn.detections = std::move(item.frame.detections);
      trkIn.integration = std::move(item.frame.detectorIntegration);
      auto trkOut = ctx.products->track(item.frame.map, item.position, std::move(trkIn));
      item.frame.detections = std::move(trkOut.detections);
      item.frame.detectorIntegration = std::move(trkOut.integration);
      item.frame.tracks = trkOut.tracks ? std::move(trkOut.tracks) : std::make_unique<Track>();
      item.frame.trackerDiagnostics = ctx.products->tracker.frame_diagnostics();
      if (ctx.replayBirthReceipts && ctx.config.stages.tracking) {
        std::fprintf(stderr, "VW_REPLAY_TRACKER owner=%p lane=%s epoch=%llu first=%llu end=%llu host=1 initiated=%llu\n",
          static_cast<void*>(&ctx.products->tracker), ctx.definition.id.c_str(),
          static_cast<unsigned long long>(item.position.epoch),
          static_cast<unsigned long long>(item.position.first),
          static_cast<unsigned long long>(item.position.end),
          static_cast<unsigned long long>(item.frame.trackerDiagnostics.initiated));
      }
      item.trackerDeferred = false;
    }
  }

  std::vector<RadarFrame> result;
  if (multiChannelInputEligible_ && !coLocatedCombiners_.empty()) {
    struct EmitRef {
      IntervalKey key;
      std::size_t lane;
      std::size_t slot;
    };
    std::vector<EmitRef> emitOrder;
    for (std::size_t lane = 0; lane < perContext.size(); ++lane) {
      for (std::size_t slot = 0; slot < perContext[lane].size(); ++slot) {
        emitOrder.push_back({intervalKeyOf(perContext[lane][slot]), lane, slot});
      }
    }
    std::stable_sort(emitOrder.begin(), emitOrder.end(),
      [](const EmitRef& a, const EmitRef& b) { return a.key < b.key; });
    result.reserve(emitOrder.size());
    for (const auto& ref : emitOrder)
      result.push_back(std::move(perContext[ref.lane][ref.slot].frame));
    return result;
  }
  for (auto& items : perContext)
    for (auto& item : items) result.push_back(std::move(item.frame));
  return result;
}

std::vector<RadarFrame> RadarBank::drain()
{
  try {
    struct LaneFaultRecord {
      std::exception_ptr error;
      std::string message;
      bool recoverable = false;
    };
    std::vector<LaneFaultRecord> laneFaults(contexts_.size());
    executor_->parallel_for(contexts_.size(), [&](std::size_t index) {
      auto& context = *contexts_[index];
      const bool isolateArbitraryRuntimeFaults = contexts_.size() > 1 &&
        !context.residentRequired && !context.residentFailClosed;
      try {
        if (context.pendingEcaCpi) {
          context.flushPendingEcaCpi();
        }
        context.collectPending();
      } catch (const blah2::RecoverableCpiFault& error) {
        if (context.nativeObserverFailed) throw;
        laneFaults[index].error = std::current_exception();
        laneFaults[index].recoverable = true;
        laneFaults[index].message = error.what();
      } catch (const std::runtime_error& error) {
        if (!isolateArbitraryRuntimeFaults || context.nativeObserverFailed) throw;
        laneFaults[index].error = std::current_exception();
        laneFaults[index].message = error.what();
      }
    });
    std::size_t nonRecoverableFaults = 0;
    for (const auto& fault : laneFaults)
      if (fault.error && !fault.recoverable) ++nonRecoverableFaults;
    if (nonRecoverableFaults == contexts_.size() && nonRecoverableFaults > 0) {
      for (const auto& fault : laneFaults)
        if (fault.error && !fault.recoverable)
          std::rethrow_exception(fault.error);
    }
    for (std::size_t index = 0; index < contexts_.size(); ++index) {
      if (!laneFaults[index].error) continue;
      auto& context = *contexts_[index];
      context.discardPending();
      try { context.clear("lane_drain_fault", true); } catch (...) {}
      ++context.health.rejectedCpis;
      ++context.health.consecutiveFaults;
      context.health.lastFaultTimestampMs = multi_illuminator::lane_health_wall_ms();
      context.health.hasLastCpi = true;
      context.health.lastAccepted = false;
      context.health.lastReason = std::string("lane_drain_fault: ") + laneFaults[index].message;
      context.health.healthState = context.health.consecutiveFaults >= 3 ? "isolated" : "degraded";
      std::cerr << "[RadarBank] Isolated deferred product fault on lane " << context.definition.id
                << " (consecutive=" << context.health.consecutiveFaults << "): "
                << laneFaults[index].message << '\n';
    }
    std::vector<std::vector<CompletedProduct>> perContext(contexts_.size());
    for (std::size_t index = 0; index < contexts_.size(); ++index) {
      perContext[index] = std::move(contexts_[index]->readyProducts);
      contexts_[index]->readyProducts.clear();
    }
    return finalizeCompletedProducts(perContext);
  } catch (...) { reset(); throw; }
}

std::vector<uint64_t> RadarBank::pendingPublicationSequences() const
{
  std::vector<uint64_t> result;
  for (const auto& context : contexts_) {
    if (context->pendingProduct.valid()) result.push_back(context->pendingPublication);
    if (context->pendingEcaCpi && context->pendingEcaCpi->liveIdentity)
      result.push_back(context->pendingEcaCpi->liveIdentity->publicationSequence);
    for (const auto& item : context->readyProducts)
      result.push_back(item.frame.publicationSequence);
  }
  return result;
}

std::vector<LaneHealthStatus> RadarBank::laneHealth() const
{
  std::vector<LaneHealthStatus> result;
  result.reserve(contexts_.size());
  for (const auto& context : contexts_) result.push_back(context->health);
  return result;
}

uint64_t RadarBank::requalificationCount() const noexcept
{
  uint64_t result = 0;
  for (const auto& context : contexts_) {
    const uint64_t counters[]{context->residentRequalifications,
      context->acceleration ? context->acceleration->requalificationCount() : 0};
    for (const auto value : counters) {
      if (value > UINT64_MAX - result) return UINT64_MAX;
      result += value;
    }
  }
  return result;
}

bool RadarBank::prefersNativeFloatCapture() const
{
  return startupPrepared_ && !contexts_.empty() &&
    std::all_of(contexts_.begin(), contexts_.end(),
    [](const auto& context) { return bool(context->residentFrontend); });
}

std::vector<uint32_t> RadarBank::combinerAvailableCpis() const
{
  std::vector<uint32_t> counts;
  counts.reserve(coLocatedCombiners_.size());
  for (const auto& group : coLocatedCombiners_)
    counts.push_back(group.combiner ? group.combiner->availableCpis() : 0u);
  return counts;
}

std::vector<std::size_t> RadarBank::pending3dCueCounts() const
{
  std::vector<std::size_t> counts;
  counts.reserve(coLocatedCombiners_.size());
  for (const auto& group : coLocatedCombiners_)
    counts.push_back(group.pending3dCues.size());
  return counts;
}

std::vector<std::vector<RadarBank::Pending3dCueSummary>> RadarBank::pending3dCues() const
{
  std::vector<std::vector<Pending3dCueSummary>> out;
  out.reserve(coLocatedCombiners_.size());
  for (const auto& group : coLocatedCombiners_) {
    std::vector<Pending3dCueSummary> items;
    items.reserve(group.pending3dCues.size());
    for (const auto& cue : group.pending3dCues) {
      items.push_back({
        cue.captureEpoch,
        cue.frozenEndSample,
        cue.dueSequence,
        cue.centerDueHyp.excessKm,
        cue.centerDueHyp.rangeRateKmS,
        cue.gateDelayHalfKm,
        cue.gateDopplerHalfHz
      });
    }
    out.push_back(std::move(items));
  }
  return out;
}

void RadarBank::reset()
{
  for (auto& context : contexts_) {
    context->clear();
    context->multiChannelSequence = 0;
  }
  for (auto& group : coLocatedCombiners_) {
    if (group.combiner) group.combiner->reset();
    group.pendingContinuations.clear();
    group.pendingColocatedCues.clear();
    group.pending3dCues.clear();
    group.latestEpoch = 0;
    group.latestSequence = 0;
    group.latestFirstSample = 0;
    group.latestEndSample = 0;
    group.latestHopSamples = 0;
    group.lastFrozenEpoch = 0;
    group.lastFrozenSequence = 0;
    group.lastColocCueFrozenEpoch = 0;
    group.lastColocCueFrozenSequence = 0;
    group.last3dCueFrozenEpoch = 0;
    group.last3dCueFrozenSequence = 0;
    group.fallbackSequence = 0;
  }
  multisiteCueTracker_.reset();
  lastMultisiteTimestampMs_ = 0;
  lastExternalBearingMtimeNs_ = 0;
  cachedExternalBearings_.clear();
  lastMccMs_ = 0.0;
}

} // namespace blah2::pipeline
