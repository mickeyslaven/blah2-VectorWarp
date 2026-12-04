#ifndef COHERENT_PATH_EVIDENCE_H
#define COHERENT_PATH_EVIDENCE_H

#include "data/Map.h"
#include "CafImportedDigest.h"
#include "process/integration/TemporalEvidence.h"
#include "process/integration/RangeMigrationReplay.h"
#include "process/integration/CoherentReduction.h"
#include "process/integration/MatchedFamilyCfar.h"
#include "process/integration/MatchedPeakRank.h"
#include "process/integration/MatchedDescriptorPlan.h"
#include "process/integration/CafRingCausalClient.h"
#include "process/integration/CafRingGuidedClient.h"
#include "process/integration/ResidentGuidedParent.h"
#include "process/utility/FftwThreads.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cfenv>
#include <cmath>
#include <chrono>
#include <cfenv>
#include <cfloat>
#include <cstring>
#include <functional>
#include <complex>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fftw3.h>

namespace blah2::integration
{

// Offline compact readout only. Complete source histories remain available to
// motion paths; production TemporalEvidence and its dense results are unchanged.
inline uint64_t evidenceStorageIndex(const std::vector<uint64_t>& terminals, uint64_t cell) {
  if (terminals.empty()) return cell;
  const auto found = std::lower_bound(terminals.begin(), terminals.end(), cell);
  return found != terminals.end() && *found == cell ? uint64_t(found - terminals.begin()) : UINT64_MAX;
}
inline void validateEvidenceTerminals(const std::vector<uint64_t>* terminals, uint64_t cells) {
  if (terminals && (terminals->empty() || terminals->size() > 256 || terminals->back() >= cells ||
      !std::is_sorted(terminals->begin(), terminals->end()) ||
      std::adjacent_find(terminals->begin(), terminals->end()) != terminals->end())) {
    std::ostringstream detail;
    detail << "Evidence terminals must be 1–256 unique ordered map cells: count="
      << terminals->size() << " cells=" << cells;
    if (!terminals->empty()) detail << " last=" << terminals->back();
    throw std::invalid_argument(detail.str());
  }
}

// Offline replay contract for Doppler-phase-compensated complex integration.
// It is deliberately separate from the accepted noncoherent TBD banks.  A
// result is emitted only when the selected path passes a measured coherence
// floor; every depth/sign combination is a separate empirical-null stratum.
class CoherentPathEvidence
{
public:
  static constexpr const char* supportedGuidePolicy = "spatial-fixed-beam-supported-nc-motion-guide-v2";
  struct Config
  {
    uint32_t maximumCpis = 8;
    uint32_t delayMotionBins = 2;
    uint32_t dopplerMotionBins = 4;
    // Zero derives and then locks the interval from supplied frame lineage.
    // A positive value is an explicit replay contract which every lineage hop
    // must match; CPI duration is never implicitly treated as the hop.
    double cpiHopSeconds = 0;
    double minimumCoherence = .6;
    int phaseDirection = 1;
    double delayDriftPerHz = 0;
    // Zero declares one immutable spatial projection. Selected-beam inputs
    // require a known, identical beam along the entire coherent path.
    uint32_t beamCount = 0;
    // Twofold zero-padded slow-time frequency bank: 4/8/16 trials at 2/4/8
    // CPIs. One Nyquist endpoint only; offsets are aliases modulo 1/hop.
    // Histories remain immutable, and the full bank is charged/calibrated.
    bool refineDopplerPhase = false;
    // Opt-in research sampling, never changes the canonical power baseline.
    // center is the CAF heterodyne range ramp, not a target frequency.
    bool interpolateDelay = false;
    double heterodyneCenterHz = 0;
    // The local Doppler DFT is evaluated from its first range block, while
    // its row frequency describes the aperture centre.  Bind that exact
    // producer phase origin so row-changing paths retain a common gauge.
    // Exact numerator 2*c_D*fs = (B-1)*nCorr for the canonical uncentred
    // B-row DFT. Zero explicitly means an already-centred/phase-neutral map.
    uint64_t localDftPhaseOriginTwiceSamples = 0;
    bool measureTiming = false;
    EvidenceSourceDomain sourceDomain{};
    // Delay bins belong to processed IQ, while frame/sample lineage may be
    // at the pre-channelization capture rate. Zero uses the frame rate.
    uint32_t delaySampleRateHz = 0;
    // Explicit replay execution contract: never substitute a CPU reduction.
    bool requireGpuReduction = false;
    // Explicit offline fallback only. Each worker retains the existing 2^30
    // work allowance; total work/storage remain capped at 2^32/256 MiB.
    // No production configuration maps this opt-in execution policy.
    uint32_t offlineCpuWorkers = 0;
    // Offline fixed-trajectory expiry readout only. Absence disables it;
    // presence binds the measured segment-coherence policy before sampling.
    std::optional<double> dyadicMinimumCoherence{};
  };

  struct Bank
  {
    uint32_t depth = 0;
    bool ready = false;
    std::unique_ptr<Map<std::complex<double>>> map;
    std::vector<double> coherence;
    std::vector<uint8_t> valid;
    std::vector<EvidenceMotion> motion;
    std::vector<double> dopplerOffsetHz;
    // Exact declared residual-phase trial selected by the reducer, never
    // estimated from the phase of its complex output.
    std::vector<uint32_t> phaseTrial;
    std::vector<double> whiteRangeNoiseGain;
    std::vector<uint64_t> terminalCells; // Nonempty: map stores compact 1 x N values, not physical axes.
    EvidenceLineage window;
    std::array<uint64_t, 8> firstSamples{};
    uint32_t sampleRateHz = 0;
    uint32_t phaseTrials = 1;
    // Shared sampling/phase math does not imply identical search exposure:
    // spatial research guides one motion/beam; direct searches all motions.
    const char* searchPolicy = "direct-full-motion-bank-v1";
    double preparationMilliseconds = 0, reductionMilliseconds = 0;
    // Shared guided-GPU preparation wall times, attributed once to the same
    // bank as preparationMilliseconds. False means unmeasured, not zero work.
    bool guidedPreparationMeasured = false;
    double guidedSetupMilliseconds = 0, guidedRowsMilliseconds = 0,
      guidedGatherMilliseconds = 0;
    uint32_t guidedPreparationBankMask = 0, guidedPreparationRows = 0;
    uint64_t guidedPreparationAdmittedWorkers = 0;
    double admissionMilliseconds = 0, commitMilliseconds = 0;
    uint64_t admissionPathChecks = 0, admissionIndexedPaths = 0;
    uint64_t reductionRequestBytes = 0, reductionRequestPaths = 0,
      reductionRequestSamples = 0;
    // Actual interpolation/copy work is charged once to the deepest consumer.
    // Request samples still count every bank's upload, including shared views.
    uint64_t fractionalPreparationProfiles = 0, fractionalPreparationSamples = 0,
      fractionalReusedProfiles = 0, fractionalReusedSamples = 0,
      reductionPackedSamples = 0;
    uint64_t guidedBeamCells = 0, guidedMotionCells = 0, guidedSupportedCells = 0;
    uint64_t guidedReselectedMotionCells = 0;
    uint64_t spatialProjectedSamples = 0, spatialReusedSamples = 0;
    uint64_t guidedInterpolationComputed = 0, guidedInterpolationReused = 0;
    uint64_t guidedInterpolationScratchBytes = 0;
    uint64_t gpuProjectionRequestedTiles = 0, gpuProjectionRequestedPoints = 0,
      gpuProjectionFallbackTiles = 0, gpuProjectionFallbackPoints = 0;
    uint64_t gpuProjectionTiles = 0, gpuProjectionPoints = 0, gpuProjectionRepairs = 0,
      gpuProjectionInputBytes = 0, gpuProjectionOutputBytes = 0, gpuProjectionMaximumRequestBytes = 0;
    uint64_t gpuProjectionSourceUploadedBytes = 0, gpuProjectionSourceReusedBytes = 0,
      gpuProjectionSourceResidentBytes = 0, gpuProjectionSourceIpcBytes = 0,
      gpuProjectionSourceSnapshotBytes = 0, gpuProjectionSourceRetries = 0, gpuProjectionSourceAccountedTiles = 0, gpuProjectionSourceLogicalBytes = 0,
      gpuProjectionSourceVerificationBytes = 0, gpuProjectionSourceParentVerificationBytes = 0, gpuProjectionSourceSnapshotCopiedBytes = 0;
    double gpuProjectionMilliseconds = 0, gpuProjectionPackingMilliseconds = 0;
    bool gpuProjectionExecuted = false;
    std::string reductionFailure;
    bool gpuReductionExecuted = false;
    bool spatialCpuExecuted = false;
    uint32_t directCpuWorkers = 0;
    uint64_t directFirResidentTiles = 0, directFirLastGeneration = 0, directFirHostRepairProfiles = 0;
    uint64_t directFirInputBytes = 0, directFirReducedReadbackBytes = 0;
    // Per-bank tiles. A refused worker attempt can also use full host preparation.
    uint64_t directFirAttemptedTiles = 0, directFirHostPreparedTiles = 0;
    CoherentReduction::Status gpuReductionStatus = CoherentReduction::Status::unsupported;

    EvidenceLineage lineageAt(uint64_t cell) const
    {
      cell = evidenceStorageIndex(terminalCells, cell);
      if (!ready || cell >= motion.size() || !valid[cell]) return {};
      auto result = window;
      result.delayMotion = motion[cell].delay;
      result.dopplerMotion = motion[cell].doppler;
      return result;
    }
  };

  struct SpatialInput
  {
    std::vector<const Map<std::complex<double>>*> channels;
    // Production owns immutable CPI snapshots through the ordered product
    // task. Retaining those owners avoids a second 5-channel full-map copy;
    // bounded tools may omit owners and receive an internal snapshot.
    std::vector<std::shared_ptr<Map<std::complex<double>>>> owners;
    // Row-major [beam][channel], already in the same physical-reference gauge
    // and pilot correction as this CPI's CAFs.
    std::vector<std::complex<double>> weights;
    uint32_t beams = 0;
    // Borrowed only during this call; the canonical NC history owns fallback
    // power ranking when its winning path lacks exact coherent support.
    const TemporalEvidence* motionGuideOwner = nullptr;
    const caf_ring_trial::imported::Proof* importedCaf = nullptr;
  };

  // Source-only common phase correction, measured before CAF/track selection
  // and applied uniformly to CUT and training cells. The identity binds the
  // physical anchor and conditioning recipe, not a fitted target phase. This
  // lineage contract does not establish independence under a colored null.
  struct SourcePilot {
    std::string identity;
    std::complex<double> correction{1, 0};
  };

  CoherentPathEvidence() : CoherentPathEvidence(Config{}) {}

  explicit CoherentPathEvidence(Config config,
      std::shared_ptr<CoherentReduction::Backend> reduction = {})
    : config_(config), reduction_(std::move(reduction))
  {
    if ((config_.maximumCpis != 2 && config_.maximumCpis != 4 && config_.maximumCpis != 8) ||
        config_.delayMotionBins > 2 || config_.dopplerMotionBins > 16 ||
        !(config_.cpiHopSeconds >= 0) || !std::isfinite(config_.cpiHopSeconds) ||
        !(config_.minimumCoherence >= 0 && config_.minimumCoherence <= 1) ||
        !std::isfinite(config_.minimumCoherence) ||
        (config_.phaseDirection != -1 && config_.phaseDirection != 1) ||
        !std::isfinite(config_.delayDriftPerHz) || config_.delayDriftPerHz > 0 ||
        config_.beamCount > 360 || config_.offlineCpuWorkers > 16 ||
        (config_.dyadicMinimumCoherence && (!std::isfinite(*config_.dyadicMinimumCoherence) ||
          *config_.dyadicMinimumCoherence <= 0 || *config_.dyadicMinimumCoherence > 1)) ||
        !std::isfinite(config_.heterodyneCenterHz) ||
        (config_.delaySampleRateHz && std::abs(config_.heterodyneCenterHz) > .5 * config_.delaySampleRateHz))
      throw std::invalid_argument("Coherent temporal evidence configuration invalid");
  }

  static uint32_t phaseTrials(uint32_t depth, bool refine) { return refine ? 2 * depth : 1; }
  static std::optional<std::complex<double>> pilotCorrection(std::complex<double> pilot,
      double minimumCoherence) {
    const double power = std::norm(pilot);
    if (!std::isfinite(minimumCoherence) || minimumCoherence <= 0 || minimumCoherence > 1 ||
        !std::isfinite(pilot.real()) || !std::isfinite(pilot.imag()) ||
        !std::isfinite(power) || power < minimumCoherence || power > 1 + 1e-9)
      return std::nullopt;
    return std::conj(pilot) / std::sqrt(power);
  }
  static uint32_t totalPhaseTrials(const Config& config) {
    uint32_t count = 0;
    for (uint32_t depth : {2u, 4u, 8u})
      if (depth <= config.maximumCpis) count += phaseTrials(depth, config.refineDopplerPhase);
    return count;
  }

  void reset()
  {
    projectionSourceGeneration_ = nextProjectionSourceToken(); projectionSourceConditioning_.clear();
    frames_.clear(); rows_ = columns_ = 0; delay_.clear(); doppler_.clear();
    fixedAxisRefusal_ = "fixed_projection_geometry_exceeds_offline_capacity";
    trajectoryAxisRefusal_ = "Causal continuous trajectory geometry invalid";
    nativeDftAxisRefusal_ = "Causal fractional Doppler requires complete native DFT geometry";
    lockedHopSamples_ = 0;
    ++causalGeneration_;
  }

  // Admission and execution use one work bound. Callers with known native
  // geometry reject an unavailable capability before capture starts.
  struct ExecutionAdmission {
    bool cpu = false, gpu = false;
    uint64_t cpuWork = 0, cpuBytes = 0, cpuWorkerWork = 0;
    uint32_t cpuWorkers = 1;
  };
  // The causal owner retains native complex history but never reduces a dense
  // phase bank. Its later track-local projections have separate work bounds.
  // Count shared channel owners conservatively as retained private FP64 maps.
  ExecutionAdmission historyAdmission(uint32_t rows, uint32_t columns,
      uint32_t spatialChannels = 0) const {
    if (!rows || !columns || columns > 4096 ||
        uint64_t(rows) * columns > CoherentReduction::maximumCells || spatialChannels > 8)
      throw std::invalid_argument("Causal coherent history exceeds native geometry capacity");
    if (config_.requireGpuReduction)
      throw std::invalid_argument("Causal sparse projections have no qualified GPU execution contract");
    const uint64_t channels = std::max(1u, spatialChannels);
    ExecutionAdmission result; result.cpu = true;
    // Include the incoming frame before the oldest retained frame is evicted.
    result.cpuBytes = (config_.maximumCpis + 1) *
      (uint64_t(rows) * columns * (channels * sizeof(std::complex<double>) +
        (config_.beamCount ? sizeof(uint32_t) : 0)) +
       channels * (uint64_t(rows) * 64 + uint64_t(columns) * 16) +
       uint64_t(config_.beamCount) * channels * sizeof(std::complex<double>) + 4096);
    if (result.cpuBytes > CoherentReduction::maximumBytes)
      throw std::invalid_argument("Causal coherent history exceeds 256-MiB retained storage bound");
    return result;
  }
  ExecutionAdmission executionAdmission(uint32_t rows, uint32_t columns,
      uint64_t terminalCount = 0, uint32_t spatialChannels = 0, uint32_t workers = 0,
      bool supportedMotionGuide = false) const {
    // Qualified only in a fresh standalone replay process. Do not mutate a
    // global FFTW setting: other radar owners have independent planner locks.
    if (config_.offlineCpuWorkers && blah2::fftw_planner_threads() != 1)
      throw std::invalid_argument("Offline coherent CPU workers require a fresh standalone process with one FFTW planner thread");
    if (!rows || !columns || uint64_t(rows) * columns > CoherentReduction::maximumCells ||
        terminalCount > 256 || spatialChannels > 8 || (spatialChannels && terminalCount))
      throw std::invalid_argument("Coherent phase bank exceeds native map capacity");
    uint64_t phaseWork = 0, ages = 0;
    for (uint32_t depth : {2u, 4u, 8u})
      if (depth <= config_.maximumCpis) {
        phaseWork += depth * phaseTrials(depth, config_.refineDopplerPhase); ages += depth;
      }
    const uint64_t cells = uint64_t(rows) * columns;
    const uint64_t reductionCells = terminalCount ? std::min(cells, terminalCount * uint64_t(tile)) : cells;
    const uint64_t work = reductionCells * phaseWork *
      (2 * config_.delayMotionBins + 1) * (2 * config_.dopplerMotionBins + 1);
    const uint64_t interpolation = config_.interpolateDelay && config_.delayDriftPerHz ?
      (terminalCount ? std::min(uint64_t(rows), terminalCount) : rows) * columns *
        (2 * config_.dopplerMotionBins + 1) * 14 * (2 * RangeMigrationReplay::radius) : 0;
    ExecutionAdmission result;
    result.cpuWork = work + interpolation;
    uint64_t cpuCeiling = uint64_t(1) << 30;
    if (config_.offlineCpuWorkers && !spatialChannels) {
      const uint32_t available = workers ? workers : std::max(1u, std::thread::hardware_concurrency());
      result.cpuWorkers = std::min({rows, config_.offlineCpuWorkers, available});
      cpuCeiling = std::min(uint64_t(1) << 32, uint64_t(result.cpuWorkers) << 30);
      // Full rows have uniform conservative cost. Sparse terminals may all
      // land in one worker's rows, so they retain the whole-bank allowance.
      result.cpuWorkerWork = terminalCount ? result.cpuWork :
        ((result.cpuWork + rows - 1) / rows) * ((rows + result.cpuWorkers - 1) / result.cpuWorkers);
      // Retained FP64 maps, all ready output fields, private row interpolation,
      // path metadata and three FFT tiles per worker. The 64-byte output and
      // 20-byte history envelopes include axes/metadata and beam identities.
      result.cpuBytes = cells * (config_.maximumCpis * 20 +
        (config_.maximumCpis == 8 ? 3 : config_.maximumCpis == 4 ? 2 : 1) * 64) +
        uint64_t(result.cpuWorkers) * ((2 * config_.dopplerMotionBins + 1) *
          config_.maximumCpis * (uint64_t(columns) * sizeof(std::complex<double>) + 256) +
          (2 * config_.dopplerMotionBins + 1) * (2 * config_.delayMotionBins + 1) * sizeof(Path) + 65536);
    }
    if (spatialChannels) {
      // A spatial guide evaluates one admitted motion per cell, not the full
      // motion search. Charge every phase trial, channel projection, rotation,
      // normalization and per-row phase preparation; exclude reuse savings.
      result.cpuWork = cells * (phaseWork + ages * (spatialChannels + 3)) +
        uint64_t(rows) * (2 * config_.delayMotionBins + 1) *
          (2 * config_.dopplerMotionBins + 1) * ages * 16;
      if (config_.interpolateDelay && config_.delayDriftPerHz)
        result.cpuWork += cells * ages * spatialChannels * (2 * RangeMigrationReplay::radius);
      // Worst-case repair of every guide, using the existing NC path oracle.
      // Geometry/support checks and path samples stay bounded and row-parallel.
      if (supportedMotionGuide)
        result.cpuWork += cells * ages * (2 * config_.delayMotionBins + 1) *
          (2 * config_.dopplerMotionBins + 1) * 16;
      const uint32_t available = workers ? workers : std::max(1u, std::thread::hardware_concurrency());
      // The full-wrapper performance fixture qualifies this bounded parallel
      // regime. Larger guided workloads retain the FP64 backend; no receiver,
      // operating system or device identity enters the selection.
      cpuCeiling = std::min(uint64_t(1) << 27,
        uint64_t(std::min({rows, available, 16u})) << 25);
    }
    result.cpu = result.cpuWork <= cpuCeiling && result.cpuBytes <= CoherentReduction::maximumBytes &&
      result.cpuWorkerWork <= (uint64_t(1) << 30);
    result.gpu = !terminalCount && reduction_ && reduction_->exactFloat64Available() &&
      (spatialChannels ? result.cpuWork : work) <= (uint64_t(1) << 32) &&
      (spatialChannels || interpolation <= (uint64_t(1) << 30));
    if (config_.requireGpuReduction) {
      if (!result.gpu) throw std::runtime_error("Required coherent GPU capability unavailable");
      result.cpu = false;
    }
    if (!result.cpu && !result.gpu)
      throw std::invalid_argument("Coherent phase bank exceeds bounded path work/storage without a qualified FP64 backend or sufficient explicit offline CPU workers");
    return result;
  }

  std::array<Bank, 3> process(const Map<std::complex<double>>& map, uint64_t epoch,
    uint64_t sequence, uint64_t firstSample, uint32_t sampleRateHz,
    const std::vector<uint32_t>* beams = nullptr, uint64_t endSample = 0,
    const EvidenceWorkBudget* budget = nullptr,
    const std::vector<uint64_t>* terminals = nullptr,
    const SpatialInput* spatial = nullptr,
    const TemporalEvidence::Result* powerGuide = nullptr,
    const SourcePilot* sourcePilot = nullptr, bool retainHistoryOnly = false,
    std::shared_ptr<const Map<std::complex<double>>> mapOwner = {})
  {
    return processImpl(map, epoch, sequence, firstSample, sampleRateHz, beams,
      endSample, budget, terminals, spatial, powerGuide, true, sourcePilot, retainHistoryOnly,
      std::move(mapOwner));
  }

private:
  // Qualification can exercise the GPU on otherwise CPU-preferred work using
  // the existing test friend; production has one deterministic admission rule.
  std::array<Bank, 3> processImpl(const Map<std::complex<double>>& map, uint64_t epoch,
    uint64_t sequence, uint64_t firstSample, uint32_t sampleRateHz,
    const std::vector<uint32_t>* beams, uint64_t endSample,
    const EvidenceWorkBudget* budget, const std::vector<uint64_t>* terminals,
    const SpatialInput* spatial, const TemporalEvidence::Result* powerGuide,
    bool preferSpatialCpu, const SourcePilot* sourcePilot = nullptr, bool retainHistoryOnly = false,
    std::shared_ptr<const Map<std::complex<double>>> mapOwner = {})
  {
    EvidenceWorkBudget offlineBudget;
    if (config_.offlineCpuWorkers) {
      if (budget) offlineBudget = *budget;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
      offlineBudget.deadline = budget ? std::min(budget->deadline, deadline) : deadline;
      budget = &offlineBudget;
    }
    if (budget) budget->check();
    const uint32_t rows = map.rows(), columns = map.cols();
    validateEvidenceTerminals(terminals, uint64_t(rows) * columns);
    if(map.data.size()!=rows || std::any_of(map.data.begin(),map.data.end(),
        [&](const auto& row) {return row.size()!=columns;}))
      throw std::invalid_argument("Coherent temporal evidence lineage changed");
    validateHistoryGeometry(rows,columns,map.delay,map.doppler,epoch,sequence,firstSample,sampleRateHz);
    if (config_.interpolateDelay) {
      const bool boundedDense = retainHistoryOnly || config_.offlineCpuWorkers ||
        (reduction_ && reduction_->exactFloat64Available());
      if (columns > 4096 || (!spatial && uint64_t(rows) * columns >
          (terminals || boundedDense ? CoherentReduction::maximumCells : 65536u)) ||
          map.delay.size() != columns)
        throw std::invalid_argument("Coherent interpolation requires bounded explicit range coordinates");
      for (uint32_t column = 1; column < columns; ++column)
        if (int64_t(map.delay[column]) != int64_t(map.delay[0]) + column)
          throw std::invalid_argument("Coherent interpolation requires contiguous sample-delay bins");
    }
    if (retainHistoryOnly && terminals)
      throw std::invalid_argument("Causal history cannot substitute compact terminal storage");
    if (mapOwner && (!retainHistoryOnly || spatial || mapOwner.get() != &map))
      throw std::invalid_argument("Causal direct history owner differs from its source map");
    const auto admission = retainHistoryOnly ? historyAdmission(rows, columns,
      spatial ? uint32_t(spatial->channels.size()) : 0) : executionAdmission(rows, columns, terminals ? terminals->size() : 0,
      spatial ? uint32_t(spatial->channels.size()) : 0,
      budget && budget->executor ? uint32_t(budget->executor->size()) : 0,
      spatial && spatial->motionGuideOwner);
    const bool cpuWorkAdmitted = admission.cpu;
    if (config_.beamCount && (!beams || beams->size() != uint64_t(rows) * columns ||
        std::any_of(beams->begin(), beams->end(), [&](uint32_t beam) {
          return beam > config_.beamCount;
        })))
      throw std::invalid_argument("Coherent temporal evidence beam identity invalid");
    if (config_.interpolateDelay && config_.beamCount && !spatial)
      throw std::invalid_argument("Fractional beam projection requires channel history, not selected-beam cells");
    if (config_.delayDriftPerHz) {
      if (map.doppler.size() != rows)
        throw std::invalid_argument("Coherent delay drift requires an explicit Doppler axis");
      track_before_detect::validateDelayDrift(config_.delayDriftPerHz,
        std::vector<double>(map.doppler.begin(), map.doppler.end()));
    }
    if (endSample && endSample <= firstSample)
      throw std::invalid_argument("Coherent temporal evidence sample range invalid");
    Frame frame{};
    frame.epoch = epoch; frame.sequence = sequence; frame.firstSample = firstSample;
    frame.endSample = endSample; frame.sampleRateHz = sampleRateHz;
    if (!spatial && !mapOwner) frame.cells.resize(uint64_t(rows) * columns);
    if (config_.beamCount) frame.beams = *beams;
    frame.mapOwner = std::move(mapOwner);
    if (sourcePilot) {
      if (sourcePilot->identity.empty() ||
          !std::isfinite(sourcePilot->correction.real()) ||
          !std::isfinite(sourcePilot->correction.imag()) ||
          std::abs(std::norm(sourcePilot->correction) - 1.) > 1e-12)
        throw std::invalid_argument("Coherent source pilot contract invalid");
      frame.sourcePilot = *sourcePilot;
    }
    if (!spatial) {
      for (uint32_t row = 0; row < rows; ++row) {
        if (budget) budget->check();
        for (uint32_t column = 0; column < columns; ++column) {
          const auto value = map.data[row][column];
          if (!std::isfinite(value.real()) || !std::isfinite(value.imag()))
            throw std::invalid_argument("Coherent temporal evidence input invalid");
          // Staged direct history already owns its immutable FP64 snapshot.
          // Keep full admission validation, but correct only the samples later
          // consumed by a projection. Tools without an owner retain a copy.
          if (!frame.mapOwner)
            frame.cells[uint64_t(row) * columns + column] =
              sourcePilot ? value * sourcePilot->correction : value;
        }
      }
    }
    if (spatial) {
      if (!beams || spatial->channels.empty() || spatial->channels.size() > 8 ||
          !spatial->beams || spatial->beams > 360 ||
          spatial->weights.size() != uint64_t(spatial->beams) * spatial->channels.size() ||
          !powerGuide)
        throw std::invalid_argument("Guided coherent spatial input is incomplete");
      frame.spatialChannels = uint32_t(spatial->channels.size());
      frame.spatialBeams = spatial->beams;
      frame.spatialWeights = spatial->weights;
      if (!spatial->owners.empty() && spatial->owners.size() != spatial->channels.size())
        throw std::invalid_argument("Guided coherent spatial ownership differs");
      frame.spatialMaps.reserve(frame.spatialChannels);
      for (uint32_t channel = 0; channel < frame.spatialChannels; ++channel) {
        const auto* source = spatial->channels[channel];
        if (!source || source->rows() != rows || source->cols() != columns ||
            source->delay != map.delay || source->doppler != map.doppler)
          throw std::invalid_argument("Guided coherent channel geometry differs");
        const auto owner = spatial->owners.empty() ?
          std::make_shared<Map<std::complex<double>>>(*source) : spatial->owners[channel];
        if (!owner || owner.get() != (spatial->owners.empty() ? owner.get() : source))
          throw std::invalid_argument("Guided coherent spatial owner differs");
        frame.spatialMaps.push_back(owner);
      }
      if(spatial->importedCaf)frame.importedCaf=*spatial->importedCaf;
      for (const auto value : frame.spatialWeights)
        if (!std::isfinite(value.real()) || !std::isfinite(value.imag()))
          throw std::invalid_argument("Guided coherent spatial weight is nonfinite");
    }
    // Rejected input must not establish a timing contract. Lock the hop only
    // after all samples passed validation, alongside accepting the frame.
    commitHistoryFrame(std::move(frame),rows,columns,map.delay,map.doppler);

    const auto makeBanks = [&] {
      std::array<Bank, 3> result;
      const std::array<uint32_t, 3> depths{2, 4, 8};
      for (std::size_t index = 0; index < result.size(); ++index)
      {
        auto& bank = result[index]; bank.depth = depths[index];
        if (spatial) bank.searchPolicy = spatial->motionGuideOwner ? supportedGuidePolicy :
          "spatial-fixed-beam-nc-motion-guide-v1";
        if (retainHistoryOnly) bank.searchPolicy = "causal-sparse-native-history-v1";
        bank.ready = bank.depth <= config_.maximumCpis && bank.depth <= frames_.size();
        if (!bank.ready) continue;
        bank.window = lineage(bank.depth, 0, 0);
        bank.sampleRateHz = sampleRateHz;
        bank.phaseTrials = phaseTrials(bank.depth, config_.refineDopplerPhase);
        for (uint32_t age = 0; age < bank.depth; ++age)
          bank.firstSamples[age] = frames_[frames_.size() - 1 - age].firstSample;
        if (retainHistoryOnly) continue;
        bank.map = terminals ? std::make_unique<Map<std::complex<double>>>(1, uint32_t(terminals->size())) : makeMap();
        if (terminals) { bank.terminalCells = *terminals; std::fill(bank.map->data[0].begin(), bank.map->data[0].end(), std::complex<double>{}); }
        const auto cells = terminals ? terminals->size() : uint64_t(rows) * columns;
        bank.coherence.assign(cells, 0); bank.valid.assign(cells, 0);
        bank.motion.resize(cells);
        bank.dopplerOffsetHz.assign(cells, 0);
        bank.whiteRangeNoiseGain.assign(cells, 0);
      }
      return result;
    };
    auto result=makeBanks();
    if (retainHistoryOnly) return result;
    // A direct/non-array coherent detector owns its complete configured motion
    // search.  Reusing the noncoherent winner here made a weak coherent echo
    // invisible whenever noise selected a different power path, while the
    // detector still charged every declared motion trial.  Array processing
    // retains the power guide only as the fixed-physical-projection contract:
    // it is needed to choose one reproducible beam gauge across the aperture.
    if (powerGuide && spatial) {
      if (!preferSpatialCpu || !cpuWorkAdmitted) {
        bool residentDone=false;
        const char* mode=std::getenv("VECTORWARP_CAF_RING_GUIDED_REDUCTION");
        const char* endpoint=std::getenv("VECTORWARP_CAF_RING_REQUEST");
        const bool tryResident=mode && !std::strcmp(mode,"1") && endpoint && *endpoint &&
          rows_==caf_ring_trial::rows && columns_==caf_ring_trial::columns &&
          spatial->channels.size()==caf_ring_trial::channels && reduction_ && reduction_->spatialProjectionAvailable();
        if(tryResident) {
          const char* why="unavailable";
          try {
            reduceGuidedWithCapabilities(result,*powerGuide,spatial,budget,true);
            residentDone=std::all_of(result.begin(),result.end(),[](const Bank& bank){
              return !bank.ready || bank.gpuReductionExecuted;
            });
            if(!residentDone)why="incomplete_ready_banks";
          } catch(const caf_ring_trial::direct_points::Refused& e) {
            std::fprintf(stderr,"caf_direct_points_refusal seq=%llu detail=%s\n",
                         (unsigned long long)frames_.back().sequence,e.what());
            why="direct_points_refusal";
          } catch(const resident_guided::Refused& e) {
            std::fprintf(stderr,"caf_guided_refusal seq=%llu detail=%s\n",
                         (unsigned long long)frames_.back().sequence,e.what());
            why="resident_refusal";
          } catch(const std::bad_alloc&) { why="optional_allocation"; }
          if(!residentDone) {
            // Discard every provisional map, result and candidate counter. The
            // history was admitted once above. The ordinary algorithm rebuilds
            // its own fields and source samples from the exact same held frames.
            result={};
            result=makeBanks();
            std::fprintf(stderr,"caf_guided_whole_frame_fallback seq=%llu reason=%s\n",
                         (unsigned long long)frames_.back().sequence,why);
          }
        }
        if(!residentDone)reduceGuidedWithCapabilities(result,*powerGuide,spatial,budget);
      }
    }
    else reduceWithCapabilities(result, budget);
    if (config_.requireGpuReduction)
      for (const auto& bank : result)
        if (bank.ready && !bank.gpuReductionExecuted)
          throw std::runtime_error("Required coherent GPU reduction refused; CPU fallback forbidden");
    // Guided spatial histories retain their fixed-projection owner. An
    // oversized GPU refusal cannot spill into an unbounded CPU reduction.
    if (spatial && cpuWorkAdmitted) reduceSpatialGuidedDirect(result, *powerGuide, spatial, budget);
    if (!spatial && cpuWorkAdmitted) {
      Bank* deepest = nullptr;
      for (auto& bank : result)
        if (bank.ready && !bank.gpuReductionExecuted && !bank.spatialCpuExecuted) deepest = &bank;
      std::array<const Frame*, 8> history{};
      if (deepest) for (uint32_t age = 0; age < deepest->depth; ++age)
        history[age] = &frames_[frames_.size() - 1 - age];
      const uint32_t workers = deepest ? admission.cpuWorkers : 1;
      transforms_.resize(workers);
      if (deepest && config_.refineDopplerPhase)
        for (uint32_t worker = 0; worker < workers; ++worker)
          for (const auto& bank : result)
            if (bank.ready && !bank.gpuReductionExecuted && !bank.spatialCpuExecuted)
              phaseTransform(bank.depth, worker);
      std::vector<std::array<Bank, 3>> accounting(workers);
      const auto reduceRows = [&](size_t worker) {
      for (uint32_t row = uint32_t(worker); deepest && row < rows; row += workers) {
        if (budget) budget->check();
        if (terminals) {
          const auto at = std::lower_bound(terminals->begin(), terminals->end(), uint64_t(row) * columns);
          if (at == terminals->end() || *at >= uint64_t(row + 1) * columns) continue;
        }
        const auto started = config_.measureTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        // Phase depends on row/path/age, never on delay column. Cache the
        // rotations once per row rather than calling sin/cos in every cell.
        const auto rotations = phaseRotations(row, deepest->depth, history);
        const auto preparedRow = prepareRow(row, deepest->depth, history, budget);
        const auto prepared = config_.measureTiming ? std::chrono::steady_clock::now() : started;
        if (config_.measureTiming) accounting[worker][deepest - result.data()].preparationMilliseconds +=
          std::chrono::duration<double, std::milli>(prepared - started).count();
        for (size_t index = 0; index < result.size(); ++index) {
          auto& bank = result[index]; auto& local = accounting[worker][index]; local.depth = bank.depth;
          if (!bank.ready || bank.gpuReductionExecuted || bank.spatialCpuExecuted) continue;
          accountPreparation(local, preparedRow, &bank != deepest);
          const auto begin = config_.measureTiming ? std::chrono::steady_clock::now() : started;
          const auto paths = rowPaths(row, bank.depth, history, preparedRow);
          const auto ready = config_.measureTiming ? std::chrono::steady_clock::now() : started;
          accumulate(bank, row, paths, rotations, budget, uint32_t(worker));
          if (config_.measureTiming) {
            local.preparationMilliseconds += std::chrono::duration<double, std::milli>(ready - begin).count();
            local.reductionMilliseconds += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ready).count();
          }
        }
      }
      };
      if (workers > 1) {
        if (budget && budget->executor) budget->forEach(workers, reduceRows);
        else {
          if (!cpuExecutor_ || cpuExecutor_->size() != workers)
            cpuExecutor_ = std::make_unique<utility::FixedExecutor>(workers);
          cpuExecutor_->parallel_for(workers, reduceRows);
        }
      } else reduceRows(0);
      for (size_t index = 0; index < result.size(); ++index) {
        auto& bank = result[index];
        if (!bank.ready || bank.gpuReductionExecuted || bank.spatialCpuExecuted) continue;
        bank.directCpuWorkers = workers;
        for (const auto& slot : accounting) {
          const auto& local = slot[index];
          bank.preparationMilliseconds += local.preparationMilliseconds;
          bank.reductionMilliseconds += local.reductionMilliseconds;
          bank.fractionalPreparationProfiles += local.fractionalPreparationProfiles;
          bank.fractionalPreparationSamples += local.fractionalPreparationSamples;
          bank.fractionalReusedProfiles += local.fractionalReusedProfiles;
          bank.fractionalReusedSamples += local.fractionalReusedSamples;
        }
      }
    }
    // Unavailable coherent paths are not measured zero-power noise. Including
    // their zero storage would inflate SNR and distort cross-bank centroiding.
    for (auto& bank : result) if (bank.ready) {
      bank.phaseTrial.assign(bank.valid.size(), UINT32_MAX);
      for (size_t cell = 0; cell < bank.valid.size(); ++cell) if (bank.valid[cell]) {
        for (uint32_t trial = 0; trial < bank.phaseTrials; ++trial)
          if (bank.dopplerOffsetHz[cell] == phaseOffsetHz(trial, bank.depth)) {
            bank.phaseTrial[cell] = trial; break;
          }
        if (bank.phaseTrial[cell] == UINT32_MAX)
          throw std::invalid_argument("Coherent winning phase is outside the declared bank");
      }
      bank.map->set_metrics(bank.valid);
    }
    return result;
  }

public:
  // Offline fixed-linear-hypothesis readout. It borrows the same immutable
  // histories and gauge as matched training; no phase/path/beam maximum is
  // substituted at a training cell. The caller owns detector trial allocation.
  struct FixedHypothesis {
    uint32_t depth = 0, beam = 0, phase = 0;
    EvidenceMotion motion{};
  };
  // Explicit offline trajectories relative to one frozen native NC8 guide.
  // Normalized units bind the grid across capture rates and overlap policies.
  // Frequency and curvature change BOTH the sampled Doppler coordinate and
  // its phase integral; residual delay augments the physical range walk.
  struct TrajectoryTrial {
    double frequencyCyclesPerHop = 0, curvatureCyclesPerHopSquared = 0;
    double delayBinsPerHop = 0;
    bool operator==(const TrajectoryTrial& other) const {
      return frequencyCyclesPerHop == other.frequencyCyclesPerHop &&
        curvatureCyclesPerHopSquared == other.curvatureCyclesPerHopSquared &&
        delayBinsPerHop == other.delayBinsPerHop;
    }
  };
  static constexpr const char* trajectoryPolicy = "frozen-nc8-continuous-frequency-curvature-range-248-v1";
  static constexpr uint64_t trajectoryMaximumWork = uint64_t(1) << 29;
  static constexpr uint32_t trajectoryDeadlineMilliseconds = 5000;
  static uint64_t validateTrajectoryTrials(const std::vector<TrajectoryTrial>& trials) {
    if (trials.empty() || trials.size() > 256 || !(trials.front() == TrajectoryTrial{}))
      throw std::invalid_argument("Trajectory grid requires zero first and 1..256 explicit trials");
    uint64_t count = 0;
    for (size_t index = 0; index < trials.size(); ++index) {
      const auto& trial = trials[index];
      if (!std::isfinite(trial.frequencyCyclesPerHop) || trial.frequencyCyclesPerHop < -.5 ||
          trial.frequencyCyclesPerHop >= .5 || !std::isfinite(trial.curvatureCyclesPerHopSquared) ||
          std::abs(trial.curvatureCyclesPerHopSquared) > 1. / 14 ||
          !std::isfinite(trial.delayBinsPerHop) || std::abs(trial.delayBinsPerHop) > .5 ||
          std::find(trials.begin(), trials.begin() + index, trial) != trials.begin() + index)
        throw std::invalid_argument("Trajectory grid has duplicate, nonfinite or out-of-capacity coordinates");
      // Curvature is unidentifiable at two CPIs. No duplicate frequency/rate
      // combinations are evaluated there, and no omitted trial earns a discount.
      count += trial.curvatureCyclesPerHopSquared == 0 ? 3 : 2;
    }
    return count;
  }
  struct TrajectoryResult {
    FixedHypothesis hypothesis;
    TrajectoryTrial trial;
    uint64_t cell = 0, projectionWorkBound = 0;
    std::complex<double> amplitude{};
    double coherence = 0, matchedNoncoherentPower = 0, endpointDopplerHz = 0, rateHzPerSecond = 0;
    std::array<double, 8> sourceRows{}, sourceColumns{}, samplePower{};
    std::array<int, 8> firstColumns{}, lastColumns{};
    std::array<std::complex<double>, 8> correctedSamples{};
    EvidenceLineage lineage;
    bool valid = false;
  };
  // Observation only: one frozen NC8 CUT/motion/physical beam, an explicit
  // frequency grid, then deepest coherent prefix. Selection is same-data and
  // needs empirical-null calibration before any detector/tracker use.
  static constexpr const char* adaptivePolicy = "frozen-nc8-finite-dft-frequency16-deepest-248-v1";
  static constexpr uint32_t adaptiveFrequencyTrials = 16, adaptiveTrials = 48,
    adaptiveMaximumReadouts = 32;
  static constexpr uint32_t adaptiveSourceMaximumRowBlock = 16,
    adaptiveSourceMaximumBlockBytes = 256u << 10;
  static uint32_t adaptiveSourceRowsPerBlock(std::size_t columns) {
    if (!columns || columns > adaptiveMaximumReadouts * 64)
      throw std::invalid_argument("Adaptive streaming source columns exceed bounded support");
    uint32_t rows = adaptiveSourceMaximumRowBlock;
    while (uint64_t(columns) * rows * sizeof(std::complex<double>) > adaptiveSourceMaximumBlockBytes) rows /= 2;
    return rows;
  }
  // One immutable capacity-tier policy, resolved from the supplied executor's
  // pool capacity before admission. Transient idle width never changes it.
  static constexpr const char* adaptiveCapacityPolicy = "executor-capacity-1to3-80ms-4plus-40ms-v1";
  static constexpr uint32_t adaptiveDeadlineMilliseconds = 40;
  static constexpr uint32_t adaptiveLowerResourceDeadlineMilliseconds = 80;
  static bool adaptiveHighCapacity(uint32_t workers) {
    if (!workers) throw std::invalid_argument("Adaptive executor capacity must be nonzero");
    return workers >= 4;
  }
  static const char* adaptiveCapacityTier(uint32_t workers) {
    return adaptiveHighCapacity(workers) ? "capacity-4plus" : "capacity-1to3";
  }
  static uint32_t adaptiveDeadlineForCapacity(uint32_t workers) {
    return adaptiveHighCapacity(workers) ? adaptiveDeadlineMilliseconds : adaptiveLowerResourceDeadlineMilliseconds;
  }
  static constexpr uint64_t adaptiveMaximumWork = uint64_t(1) << 30;
  static TrajectoryTrial adaptiveTrajectory(uint32_t index) {
    if (index >= adaptiveFrequencyTrials) throw std::invalid_argument("Adaptive frequency index invalid");
    // Zero first, then -8..-1 and +1..+7 over 16 cycles/hop; one Nyquist endpoint.
    const int offset = !index ? 0 : index <= 8 ? int(index) - 9 : int(index) - 8;
    return {double(offset) / 16, 0, 0};
  }
  struct AdaptiveTrial {
    const char* status = "not_evaluated";
    double coherence = 0, power = 0, matchedNoncoherentPower = 0;
    bool valid = false;
  };
  struct AdaptiveResult {
    FixedHypothesis hypothesis;
    uint64_t cell = 0, projectionWorkBound = 0;
    EvidenceLineage lineage;
    std::array<AdaptiveTrial, adaptiveTrials> trials{}; // depth-major, then declared frequency order.
    TrajectoryResult selected;
    double canonicalNoncoherentPower = 0, score = 0;
    uint32_t evaluatedTrials = 0, validTrials = 0, selectedDepth = 0, selectedTrial = 0;
    const char* status = "not_evaluated";
    bool sourceIntervalsAvailable = false, valid = false;
  };
  struct AdaptiveTimings {
    struct SourceTask {
      uint64_t work = 0;
      uint32_t age = 0, beam = 0, channels = 0;
    };
    std::atomic<uint64_t> geometryNs{0}, sourceNs{0}, samplingNs{0};
    std::size_t geometryWorkers = 0, sourceWorkers = 0, reductionWorkers = 0;
    uint64_t sourceEquivalentBytes = 0, sourceIntervals = 0;
    uint64_t requestedSourceColumns = 0, uniqueSourceColumns = 0, sourceGroups = 0;
    uint64_t streamingSourceBytes = 0, streamingAccumulatorBytes = 0;
    uint64_t sourceRowBlocks = 0;
    uint32_t minimumSourceRowBlock = 0, maximumSourceRowBlock = 0;
    uint64_t sourceSpans = 0, sourceSpanBytes = 0, sourceSpanTileSplits = 0;
    uint32_t minimumSourceWidth = 0, maximumSourceWidth = 0, maximumSourceSpan = 0;
    // Optional profiling only: dispatch order, not nondeterministic start or
    // completion order. No schedule buffer is allocated by live readouts.
    std::array<SourceTask, adaptiveMaximumReadouts * 8> sourceSchedule{};
  };
  struct FixedPlan {
    uint32_t rows = 0, columns = 0, channels = 0, beams = 1;
    uint32_t maximumCpis = 0, delayMotionBins = 0, dopplerMotionBins = 0;
    uint64_t declaredTrials = 0, readyTrials = 0, projectionWork = 0, depthTwoTrials = 0;
    uint64_t projectionPointWork = 0, projectionRowWork = 0, axisValidationWork = 0;
    const char* refusal = nullptr;
  };
  // A verifier worker owns one cache during a single narrow-cross batch.
  // Only the pure 16-tap profile is shared. Integer shift, clipping, range
  // phase, motion, source weights and samples remain specific to each row.
  class FixedFamilyKernelCache {
    friend class CoherentPathEvidence;
    struct Entry {
      std::optional<RangeMigrationReplay::ProfileKernel> profile;
      uint64_t fractionBits = 0, centerBits = 0;
      uint32_t rate = 0;
    };
    std::array<Entry, 256> slots;
    static uint64_t bits(double value) {
      uint64_t result; std::memcpy(&result, &value, sizeof(result)); return result;
    }
    const RangeMigrationReplay::ProfileKernel& get(double fraction, double center, uint32_t rate) {
      const uint64_t key = bits(fraction), centerKey = bits(center);
      uint64_t hash = key ^ (key >> 30);
      hash *= UINT64_C(0xbf58476d1ce4e5b9);
      auto& entry = slots[(hash ^ (hash >> 27)) & (slots.size() - 1)];
      if (!entry.profile || entry.fractionBits != key || entry.centerBits != centerKey || entry.rate != rate) {
        auto coefficient = RangeMigrationReplay::prepareProfile(fraction, center, rate);
        entry.profile = std::move(coefficient);
        entry.fractionBits = key; entry.centerBits = centerKey; entry.rate = rate;
      }
      return *entry.profile;
    }
  };
  struct FixedMap {
    std::unique_ptr<Map<std::complex<double>>> map;
    std::vector<uint8_t> valid;
    EvidenceLineage lineage;
  };
  static constexpr const char* dyadicPartitionPolicy = "fixed-trajectory-longest-admissible-dyadic-8-v1";
  struct DyadicSegment {
    uint32_t firstAge = 0, length = 0; // Newest-first offsets in the one eight-CPI trajectory.
    double power = 0, coherence = 0;
    EvidenceLineage lineage;
  };
  struct DyadicSupport {
    const char* status = "not_evaluated";
    uint32_t mapRows = 0, mapColumns = 0, ages = 0, rangeAges = 0;
    int minimumColumn = 0, refusedAge = -1;
    double minimumAbsDopplerHz = 0;
    // Native coordinates, not presentation pixels. Inclusive contiguous tap
    // bounds explain fractional samples without inventing one source cell.
    std::array<int, 8> rows{}, firstColumns{}, lastColumns{};
    std::array<double, 8> columns{};
  };
  struct DyadicResult {
    FixedHypothesis hypothesis;
    uint64_t cell = 0;
    const char* partitionPolicy = dyadicPartitionPolicy;
    double minimumCoherence = 0, score = 0, matchedNoncoherentScore = 0;
    double fullWindowCoherence = 0; // Retain the root measurement even when it splits.
    std::array<DyadicSegment, 8> segments{};
    uint32_t segmentCount = 0, examinedSegments = 0;
    // UINT64_MAX denotes interpolation support, not an exact native cell.
    std::array<uint64_t, 8> sourceCells{};
    EvidenceLineage lineage;
    DyadicSupport support;
    bool sourceIntervalsAvailable = false;
    bool valid = false, nullCalibrated = false, canonicalNcComparable = false;
  };
  // Support-only geometry for a pre-CFAR diagnostic routing mask. The caller
  // admits fixedHypothesisPlan once and verifies the chosen physical beam.
  // It reuses rangeSample's exact bounds without constructing interpolation
  // coefficients, reading complex samples, fitting phase or scoring a CUT.
  std::pair<int, int> dyadicColumnDomain(uint32_t row, EvidenceMotion motion) const {
    if (frames_.size() < 8 || row >= rows_ ||
        std::abs(int(motion.delay)) > int(config_.delayMotionBins) ||
        std::abs(int(motion.doppler)) > int(config_.dopplerMotionBins)) return {0, 0};
    int first = 0, end = int(columns_);
    for (uint32_t age = 0; age < 8; ++age) {
      const int older = int(row) - int(motion.doppler) * int(age);
      if (older < 0 || older >= int(rows_) ||
          !config_.sourceDomain.allowsDoppler(dopplerHz(uint32_t(older)))) return {0, 0};
      const auto sample = rangeSample(row, uint32_t(older), motion.delay, age,
        frames_[frames_.size() - 1 - age].sampleRateHz, true);
      first = std::max(first, sample.first); end = std::min(end, sample.end);
    }
    return {first, end};
  }
  // At most eight projected samples and fifteen segment checks per readout.
  // One beam/motion/residual-phase hypothesis supplies every child; no child
  // consults a depth-map winner or refits phase. Disjointness is by CPI, with
  // exact raw intervals retained rather than asserting independent noise.
  // Same-data partition selection needs its own empirical-null calibration.
  DyadicResult dyadicCoherenceExpiry(const FixedHypothesis& hypothesis, uint64_t cell,
      const EvidenceWorkBudget* budget = nullptr) const {
    if (budget) budget->check();
    if (!config_.dyadicMinimumCoherence || hypothesis.depth != 8 ||
        cell >= uint64_t(rows_) * columns_)
      throw std::invalid_argument("Dyadic coherence expiry requires an enabled eight-CPI fixed trajectory");
    (void)fixedHypothesisIndex(hypothesis); // Full fixed-sampler/history admission.
    DyadicResult result; result.hypothesis = hypothesis; result.cell = cell;
    result.minimumCoherence = *config_.dyadicMinimumCoherence;
    result.lineage = lineage(8, hypothesis.motion.delay, hypothesis.motion.doppler);
    result.sourceIntervalsAvailable = true;
    result.sourceCells.fill(UINT64_MAX);
    const auto span = result.lineage.endSamples[0] - result.lineage.firstSamples[0];
    for (uint32_t age = 0; age < 8; ++age)
      if (result.lineage.endSamples[age] <= result.lineage.firstSamples[age] ||
          result.lineage.endSamples[age] - result.lineage.firstSamples[age] != span)
        throw std::invalid_argument("Dyadic coherence expiry requires exact equal-span source intervals");
    const auto projection = fixedProjection(uint32_t(cell / columns_), hypothesis);
    auto& support = result.support;
    support.status = "supported"; support.mapRows = rows_; support.mapColumns = columns_;
    support.minimumColumn = firstSourceColumn_;
    support.minimumAbsDopplerHz = config_.sourceDomain.enabled ? config_.sourceDomain.minimumAbsDopplerHz : 0;
    const auto refuse = [&](uint32_t age, const char* reason) {
      if (support.refusedAge < 0) { support.refusedAge = int(age); support.status = reason; }
    };
    for (uint32_t age = 0; age < 8; ++age) {
      support.ages = age + 1;
      const int row = int(cell / columns_) - int(hypothesis.motion.doppler) * int(age);
      support.rows[age] = row;
      // Geometry stops at an unsupported Doppler row; its remaining range
      // samples are uninitialized and must never be presented as provenance.
      if (row < 0 || row >= int(rows_)) { refuse(age, "source_doppler_outside_map"); break; }
      if (!config_.sourceDomain.allowsDoppler(dopplerHz(uint32_t(row)))) {
        refuse(age, "source_doppler_domain_excluded"); break;
      }
      const auto& sample = projection.samples[age];
      support.rangeAges = age + 1;
      const int source = int(cell % columns_) + sample.shift;
      support.columns[age] = source + (sample.kernel ? sample.kernel->shift() : 0.);
      support.firstColumns[age] = source + (sample.kernel ? int(sample.kernel->firstOffset()) : 0);
      support.lastColumns[age] = source + (sample.kernel ? int(sample.kernel->lastOffset()) : 0);
      if (support.firstColumns[age] < 0 || support.lastColumns[age] >= int(columns_))
        refuse(age, "source_range_outside_map");
      else if (support.firstColumns[age] < firstSourceColumn_)
        refuse(age, "source_delay_domain_excluded");
      else if (!sample.kernel) result.sourceCells[age] = uint64_t(row) * columns_ + uint64_t(source);
    }
    FixedSamples samples; std::array<double, 8> rawPower{};
    if (!fixedProjectionSamples(projection, int(cell % columns_), samples, rawPower.data())) return result;
    for (uint32_t age = 0; age < 8; ++age)
      result.matchedNoncoherentScore += rawPower[age] / 8.;
    if (!std::isfinite(result.matchedNoncoherentScore))
      throw std::invalid_argument("Dyadic matched noncoherent score is nonfinite");
    const auto partition = [&](const auto& self, uint32_t first, uint32_t length) -> void {
      if (budget) budget->check();
      ++result.examinedSegments;
      std::complex<double> sum{}; double energy = 0, scale = 0;
      for (uint32_t age = first; age < first + length; ++age)
        scale = std::max(scale, std::max(std::abs(samples.values[age].real()), std::abs(samples.values[age].imag())));
      if (scale > 0) for (uint32_t age = first; age < first + length; ++age) {
        const auto value = samples.values[age] / scale;
        sum += value * projection.residual[age]; energy += std::norm(value);
      }
      const double coherence = energy > 0 ? std::min(1., std::norm(sum) / (length * energy)) : 0;
      if (length == 8) result.fullWindowCoherence = coherence;
      if (length > 1 && coherence < result.minimumCoherence) {
        self(self, first, length / 2); self(self, first + length / 2, length / 2); return;
      }
      auto& segment = result.segments[result.segmentCount++];
      segment.firstAge = first; segment.length = length; segment.coherence = coherence;
      // Singletons keep unrotated power; longer segments own their scale.
      segment.power = length == 1 ? rawPower[first] :
        std::norm(sum / std::sqrt(double(length)) * scale);
      if (!std::isfinite(segment.power))
        throw std::invalid_argument("Dyadic coherence expiry segment power is nonfinite");
      auto& source = segment.lineage; source.epoch = result.lineage.epoch;
      source.newestSequence = result.lineage.sequences[first]; source.depth = uint8_t(length);
      source.delayMotion = hypothesis.motion.delay; source.dopplerMotion = hypothesis.motion.doppler;
      for (uint32_t age = 0; age < length; ++age) {
        source.sequences[age] = result.lineage.sequences[first + age];
        source.firstSamples[age] = result.lineage.firstSamples[first + age];
        source.endSamples[age] = result.lineage.endSamples[first + age];
      }
    };
    partition(partition, 0, 8);
    // S = (1/8) sum_g |sum_{i in g} z_i|^2. This is the length-weighted
    // combination of each segment's ordinary coherent power, so the all-
    // singleton limit is exact NC8 and mixed partitions do not overweight
    // short groups. Divide each finite segment first to avoid an intermediate
    // unscaled sum that can overflow even when the final score is representable.
    for (uint32_t group = 0; group < result.segmentCount; ++group)
      result.score += result.segments[group].power * (result.segments[group].length / 8.);
    if (!std::isfinite(result.score))
      throw std::invalid_argument("Dyadic coherence expiry score is nonfinite");
    result.valid = true;
    return result;
  }
  // A token can only be made from the owner's present radar history. Its
  // coordinates, motion, numeric spatial coefficients and phase are immutable
  // before future samples arrive. Only the lineage-bound source pilot's common
  // unit phase may vary. Raw sample disjointness is required independently of
  // CPI labels; it does not establish independent noise or authorize a PFA discount.
  class FrozenHypothesis {
    friend class CoherentPathEvidence;
    const CoherentPathEvidence* owner_ = nullptr;
    uint64_t generation_ = 0, epoch_ = 0, frozenSequence_ = 0, frozenEnd_ = 0;
    uint64_t dueSequence_ = 0, firstFreshSample_ = 0, index_ = 0, cell_ = 0;
    uint64_t span_ = 0, hop_ = 0;
    double residualRate_ = 0, residualFrequencyShift_ = 0, endpointDopplerHz_ = 0;
    uint32_t spatialChannels_ = 0;
    std::array<std::complex<double>, 8> spatialWeights_{};
    std::string sourcePilotIdentity_;
    FrozenHypothesis() = default;
  public:
    uint64_t epoch() const { return epoch_; }
    uint64_t spanSamples() const { return span_; }
    uint64_t hopSamples() const { return hop_; }
    uint64_t frozenSequence() const { return frozenSequence_; }
    uint64_t frozenEndSample() const { return frozenEnd_; }
    uint64_t dueSequence() const { return dueSequence_; }
    uint64_t cell() const { return cell_; }
    double residualDopplerRateHzPerSecond() const { return residualRate_; }
    double residualFrequencyShiftHz() const { return residualFrequencyShift_; }
    double endpointDopplerHz() const { return endpointDopplerHz_; }
  };
  std::pair<uint64_t, uint64_t> causalSamplingContract() const {
    if (frames_.size() < 2) return {};
    const auto& newest = frames_.back();
    const auto& previous = frames_[frames_.size() - 2];
    if (newest.endSample <= newest.firstSample || newest.firstSample <= previous.firstSample) return {};
    return {newest.endSample - newest.firstSample, newest.firstSample - previous.firstSample};
  }
  double causalHorizonSeconds(uint32_t depth) const {
    if ((depth != 2 && depth != 4 && depth != 8) || depth > config_.maximumCpis || frames_.size() < 2)
      throw std::invalid_argument("Causal hypothesis has no complete prior sampling contract");
    const auto& newest = frames_.back();
    if (newest.endSample <= newest.firstSample)
      throw std::invalid_argument("Causal hypothesis requires exact raw source interval");
    const uint64_t hop = newest.firstSample - frames_[frames_.size() - 2].firstSample;
    const uint64_t span = newest.endSample - newest.firstSample;
    if (!hop || !span || span > UINT64_MAX - hop + 1)
      throw std::invalid_argument("Causal hypothesis raw interval invalid");
    const uint64_t firstFreshHop = (span + hop - 1) / hop;
    if (firstFreshHop > UINT64_MAX - depth + 1)
      throw std::invalid_argument("Causal hypothesis horizon overflows lineage");
    return double(firstFreshHop + depth - 1) * double(hop) / newest.sampleRateHz;
  }
  FrozenHypothesis freezeFixedHypothesis(uint64_t index, uint64_t cell,
      double residualRate = 0, uint64_t priorCell = UINT64_MAX) const {
    const auto hypothesis = fixedHypothesisAt(index);
    (void)causalHorizonSeconds(hypothesis.depth);
    validateResidualRate(hypothesis.depth, residualRate);
    if (cell >= uint64_t(rows_) * columns_)
      throw std::invalid_argument("Causal hypothesis cell outside native geometry");
    const auto& newest = frames_.back();
    if (!newest.sourcePilot)
      throw std::invalid_argument("Causal hypothesis source pilot contract unavailable");
    const uint64_t hop = newest.firstSample - frames_[frames_.size() - 2].firstSample;
    const uint64_t firstFreshHop = (newest.endSample - newest.firstSample + hop - 1) / hop;
    const uint64_t hops = firstFreshHop + hypothesis.depth - 1;
    if (hops > UINT64_MAX - newest.sequence || hops > (UINT64_MAX - newest.firstSample) / hop)
      throw std::invalid_argument("Causal hypothesis endpoint overflows lineage");
    FrozenHypothesis result; result.owner_ = this; result.generation_ = causalGeneration_;
    result.epoch_ = newest.epoch; result.frozenSequence_ = newest.sequence; result.frozenEnd_ = newest.endSample;
    result.dueSequence_ = newest.sequence + hops;
    result.firstFreshSample_ = newest.firstSample + firstFreshHop * hop;
    result.span_ = newest.endSample - newest.firstSample; result.hop_ = hop;
    if (priorCell != UINT64_MAX || residualRate != 0) {
      if (priorCell >= uint64_t(rows_) * columns_)
        throw std::invalid_argument("Causal curvature requires its prior source cell");
      const uint32_t row = uint32_t(priorCell / columns_);
      const int oldestRow = int(row) - int(hypothesis.motion.doppler) * int(hypothesis.depth - 1);
      if (oldestRow < 0 || oldestRow >= int(rows_))
        throw std::invalid_argument("Causal curvature prior motion leaves native Doppler geometry");
      const double seconds = double(hop) / newest.sampleRateHz;
      const double integerRate = (dopplerHz(row) - dopplerHz(uint32_t(oldestRow))) /
        ((hypothesis.depth - 1) * seconds);
      // The prior fit is residual to the already compensated integer row walk.
      // Transport its endpoint tangent, including the frozen endpoint's row
      // quantization; never estimate a frequency or rate from fresh samples.
      const double forecastSeconds = double(hops) * seconds;
      const double shift = dopplerHz(row) - dopplerHz(uint32_t(cell / columns_)) +
        (integerRate + residualRate) * forecastSeconds;
      if (!std::isfinite(shift)) throw std::invalid_argument("Causal curvature frequency transport overflows");
      result.residualRate_ = residualRate;
      result.residualFrequencyShift_ = shift;
    } // A zero residual rate still transports a supplied prior endpoint.
    result.sourcePilotIdentity_ = newest.sourcePilot->identity;
    result.spatialChannels_ = newest.spatialChannels;
    // Undo only the known common pilot correction. The remaining physical
    // coefficients (including their anchor gauge) are frozen numerically;
    // future calibration/beam adaptation cannot change this token's test.
    for (uint32_t channel = 0; channel < result.spatialChannels_; ++channel)
      result.spatialWeights_[channel] = newest.spatialWeights[
        uint64_t(hypothesis.beam - 1) * result.spatialChannels_ + channel] /
        newest.sourcePilot->correction;
    result.index_ = index;
    const double phaseOffset = phaseOffsetHz(hypothesis.phase, hypothesis.depth);
    result.endpointDopplerHz_ = dopplerHz(uint32_t(cell / columns_)) + phaseOffset +
      result.residualFrequencyShift_;
    if (!std::isfinite(result.endpointDopplerHz_) || result.endpointDopplerHz_ < doppler_.front() ||
        result.endpointDopplerHz_ > doppler_.back() ||
        !config_.sourceDomain.allowsDoppler(result.endpointDopplerHz_))
      throw std::invalid_argument("Causal physical endpoint leaves native Doppler support");
    auto endpoint = std::lower_bound(doppler_.begin(), doppler_.end(), result.endpointDopplerHz_);
    uint32_t endpointRow = uint32_t(endpoint - doppler_.begin());
    if (endpointRow && result.endpointDopplerHz_ - doppler_[endpointRow - 1] <=
        doppler_[endpointRow] - result.endpointDopplerHz_) --endpointRow;
    result.cell_ = uint64_t(endpointRow) * columns_ + cell % columns_;
    result.residualFrequencyShift_ = result.endpointDopplerHz_ - dopplerHz(endpointRow) - phaseOffset;
    // Geometry is frozen without reading a future sample. Every future center
    // and range halo must already be supported by the immutable native axes.
    const auto projection = fixedProjectionGeometry(endpointRow, hypothesis, residualRate, &result);
    if (int(cell % columns_) < projection.first || int(cell % columns_) >= projection.end)
      throw std::invalid_argument("Causal continuous trajectory lacks native support");
    return result;
  }
  // No native-row coefficients or source samples are needed to freeze support.
  // Include the bounded range kernel, phase/gauge and continuous-coordinate
  // preparation at every age. FixedPlan charges immutable axis validation once.
  uint64_t causalFreezePreviewWorkBound(uint32_t depth) const {
    const uint64_t taps = config_.interpolateDelay && config_.delayDriftPerHz ? 2 * RangeMigrationReplay::radius : 1;
    return uint64_t(depth) * (128 + 8 * taps);
  }
  // Conservative units include full finite-DFT coefficient preparation,
  // spatial projection of every raw strip sample, and canonical range taps.
  // Reusing a strip across ordered CUT/training cells is a computational reuse,
  // never a hypothesis/PFA discount. Caller sums this before batch admission.
  uint64_t causalProjectionWorkBound(uint32_t depth, uint32_t radius) const {
    if ((depth != 2 && depth != 4 && depth != 8) || depth > config_.maximumCpis ||
        !radius || radius > 254 || frames_.empty() || !rows_ || rows_ > 1023)
      throw std::invalid_argument("Causal projection work geometry invalid");
    const uint64_t channels = std::max(1u, frames_.back().spatialChannels);
    const uint64_t points = std::min(uint64_t(columns_), uint64_t(2) * radius + 1) + 2;
    const uint64_t taps = config_.interpolateDelay && config_.delayDriftPerHz ? 2 * RangeMigrationReplay::radius : 1;
    const uint64_t stripSamples = points + 3 * (taps - 1);
    return depth * (stripSamples * rows_ * (channels + 1) + points * (taps + channels + 8) +
      3 * uint64_t(rows_) * 40 + 3 * 128);
  }
  uint64_t causalProjectionWorkBound(const FrozenHypothesis& frozen, uint32_t radius) const {
    if (frozen.owner_ != this || frozen.generation_ != causalGeneration_ || frames_.empty() ||
        frozen.epoch_ != frames_.back().epoch || !radius || radius > 254)
      throw std::invalid_argument("Causal projection work token invalid");
    const auto hypothesis = fixedHypothesisAt(frozen.index_);
    if (causalNeedsDopplerInterpolation(hypothesis, frozen))
      return causalProjectionWorkBound(hypothesis.depth, radius);
    // Integer reads, including fractional range-only walks, do not execute a
    // finite-DFT reconstruction and must not inherit its geometry or cost.
    const uint64_t channels = std::max(1u, frames_.back().spatialChannels);
    const uint64_t points = std::min(uint64_t(columns_), uint64_t(2) * radius + 1) + 2;
    const uint64_t taps = config_.interpolateDelay && config_.delayDriftPerHz ? 2 * RangeMigrationReplay::radius : 1;
    return hypothesis.depth * (points * (channels + 4 + channels * (taps - 1)) + 3 * 128);
  }
  FixedMap causalHypothesisPatch(const FrozenHypothesis& frozen, uint32_t radius,
      const EvidenceWorkBudget* budget = nullptr) const {
    if (frozen.owner_ != this || frozen.generation_ != causalGeneration_ || frames_.empty() ||
        frozen.epoch_ != frames_.back().epoch || frozen.dueSequence_ != frames_.back().sequence)
      throw std::invalid_argument("Causal hypothesis stale or belongs to another history");
    const auto hypothesis = fixedHypothesisAt(frozen.index_);
    // The aggregate caller owns its stricter cohort ceiling. This local cap
    // also protects direct unit/replay consumers before allocating any strip.
    if (causalProjectionWorkBound(frozen, radius) > (uint64_t(1) << 24))
      throw std::invalid_argument("Causal projection exceeds bounded finite-DFT work");
    const auto support = lineage(hypothesis.depth, hypothesis.motion.delay, hypothesis.motion.doppler);
    if (support.sequences[hypothesis.depth - 1] <= frozen.frozenSequence_ ||
        support.firstSamples[hypothesis.depth - 1] != frozen.firstFreshSample_ ||
        support.firstSamples[hypothesis.depth - 1] < frozen.frozenEnd_)
      throw std::invalid_argument("Causal hypothesis overlaps its selection samples");
    for (uint32_t age = 0; age < hypothesis.depth; ++age) {
      if (support.firstSamples[age] != frozen.firstFreshSample_ + (hypothesis.depth - 1 - age) * frozen.hop_ ||
          support.endSamples[age] <= support.firstSamples[age] ||
          support.endSamples[age] - support.firstSamples[age] != frozen.span_)
        throw std::invalid_argument("Causal hypothesis raw aperture contract changed");
      const auto& frame = frames_[frames_.size() - 1 - age];
      if (!frame.sourcePilot || frame.sourcePilot->identity != frozen.sourcePilotIdentity_ ||
          frame.spatialChannels != frozen.spatialChannels_)
        throw std::invalid_argument("Causal hypothesis source pilot or spatial contract changed");
    }
    return fixedHypothesisPatchImpl(frozen.index_, frozen.cell_, radius,
      frozen.residualRate_, budget, nullptr, &frozen);
  }
  FixedPlan fixedHypothesisPlan() const {
    FixedPlan result; result.rows = rows_; result.columns = columns_;
    result.axisValidationWork = uint64_t(rows_) * 32 + uint64_t(columns_) * 4;
    result.maximumCpis = config_.maximumCpis; result.delayMotionBins = config_.delayMotionBins;
    result.dopplerMotionBins = config_.dopplerMotionBins;
    result.channels = frames_.empty() ? 0 : frames_.back().spatialChannels;
    result.beams = std::max(1u, config_.beamCount);
    const uint64_t paths = uint64_t(2 * config_.delayMotionBins + 1) * (2 * config_.dopplerMotionBins + 1);
    for (uint32_t depth : {2u, 4u, 8u}) if (depth <= config_.maximumCpis) {
      const uint64_t trials = result.beams * paths * phaseTrials(depth, config_.refineDopplerPhase);
      if (depth == 2) result.depthTwoTrials = trials;
      result.declaredTrials += trials;
      if (depth <= frames_.size()) result.readyTrials += trials;
      // Direct residual sums give no FFT/reuse discount. Include spatial
      // projection, rotations/normalization and bounded per-row preparation.
      const uint64_t taps = config_.interpolateDelay && config_.delayDriftPerHz ? 2 * RangeMigrationReplay::radius : 1;
      result.projectionPointWork += trials * depth *
        (result.channels + 4 + std::max(1u, result.channels) * (taps - 1));
      result.projectionRowWork += trials * depth * 32;
      result.projectionWork += trials * depth *
        (uint64_t(rows_) * columns_ * (result.channels + 4 + std::max(1u, result.channels) * (taps - 1)) +
         uint64_t(rows_) * 32 * (2 * config_.dopplerMotionBins + 1));
    }
    if (config_.minimumCoherence != 0)
      result.refusal = "fixed_projection_requires_no_coherence_gate";
    else if (config_.beamCount && !result.channels)
      result.refusal = "fixed_beam_channel_history_unavailable";
    else result.refusal = fixedAxisRefusal_;
    if (!result.refusal) {
      for (const auto& frame : frames_)
        if (frame.spatialChannels != result.channels || (result.channels &&
            (frame.spatialBeams != result.beams || frame.spatialMaps.size() != (frame.residentGeometry ? 0u : result.channels) ||
             frame.spatialWeights.size() != (frame.deviceSpatial?0u:uint64_t(result.channels)*result.beams))))
          result.refusal = "fixed_projection_spatial_history_changed";
    }
    return result;
  }
  FixedHypothesis fixedHypothesisAt(uint64_t index) const {
    const auto plan = fixedHypothesisPlan();
    if (plan.refusal || index >= plan.readyTrials)
      throw std::invalid_argument("Fixed coherent hypothesis was not admitted");
    const uint32_t width = 2 * config_.delayMotionBins + 1;
    const uint64_t paths = uint64_t(width) * (2 * config_.dopplerMotionBins + 1);
    for (uint32_t depth : {2u, 4u, 8u}) if (depth <= config_.maximumCpis && depth <= frames_.size()) {
      const uint32_t phases = phaseTrials(depth, config_.refineDopplerPhase);
      const uint64_t count = plan.beams * paths * phases;
      if (index >= count) { index -= count; continue; }
      FixedHypothesis result; result.depth = depth; result.phase = uint32_t(index % phases); index /= phases;
      result.beam = config_.beamCount ? uint32_t(index / paths) + 1 : 0;
      result.motion = {int8_t(int(index % width) - int(config_.delayMotionBins)),
        int8_t(int((index % paths) / width) - int(config_.dopplerMotionBins))};
      return result;
    }
    throw std::logic_error("Fixed coherent hypothesis index differs from admission");
  }
  uint64_t fixedHypothesisIndex(const FixedHypothesis& hypothesis) const {
    const auto plan = fixedHypothesisPlan();
    if (plan.refusal || (hypothesis.depth != 2 && hypothesis.depth != 4 && hypothesis.depth != 8) ||
        hypothesis.depth > config_.maximumCpis || hypothesis.depth > frames_.size() ||
        (config_.beamCount ? !hypothesis.beam || hypothesis.beam > plan.beams : hypothesis.beam != 0) ||
        hypothesis.phase >= phaseTrials(hypothesis.depth, config_.refineDopplerPhase) ||
        std::abs(int(hypothesis.motion.delay)) > int(config_.delayMotionBins) ||
        std::abs(int(hypothesis.motion.doppler)) > int(config_.dopplerMotionBins))
      throw std::invalid_argument("Fixed coherent hypothesis exceeds declared family");
    const uint64_t width = 2 * config_.delayMotionBins + 1;
    const uint64_t paths = width * (2 * config_.dopplerMotionBins + 1);
    uint64_t first = 0;
    for (uint32_t depth : {2u, 4u, 8u}) if (depth < hypothesis.depth)
      first += plan.beams * paths * phaseTrials(depth, config_.refineDopplerPhase);
    return first + ((config_.beamCount ? hypothesis.beam - 1 : 0) * paths +
      uint64_t(int(hypothesis.motion.doppler) + int(config_.dopplerMotionBins)) * width +
      uint64_t(int(hypothesis.motion.delay) + int(config_.delayMotionBins))) *
      phaseTrials(hypothesis.depth, config_.refineDopplerPhase) + hypothesis.phase;
  }
  struct FixedFamily { uint64_t first = 0; uint32_t count = 0; };
  // Geometry-only prior guidance: use the identical continuous range walk,
  // source domain and stored interpolation halo as every fixed projection.
  // No beam/phase maximization or complex sample read occurs here.
  bool fixedMotionSupportsCell(uint32_t depth, uint64_t cell, EvidenceMotion motion) const {
    if ((depth != 2 && depth != 4 && depth != 8) || depth > config_.maximumCpis ||
        depth > frames_.size() || cell >= uint64_t(rows_) * columns_ ||
        std::abs(int(motion.delay)) > int(config_.delayMotionBins) ||
        std::abs(int(motion.doppler)) > int(config_.dopplerMotionBins)) return false;
    const auto projection = fixedProjectionGeometry(uint32_t(cell / columns_),
      FixedHypothesis{depth, config_.beamCount ? 1u : 0u, 0, motion});
    const int column = int(cell % columns_);
    return column >= projection.first && column < projection.end;
  }
  // Same radar-only guide as reduceSpatialGuidedDirect: newest canonical
  // winning beam plus this depth's supported NC motion. All residual phase
  // hypotheses remain explicit; unknown beams omit rather than invent.
  FixedFamily fixedHypothesisFamily(uint32_t depth, uint64_t cell, EvidenceMotion motion) const {
    const auto plan = fixedHypothesisPlan();
    if (plan.refusal || cell >= uint64_t(rows_) * columns_ || depth > frames_.size() ||
        depth > config_.maximumCpis || (depth != 2 && depth != 4 && depth != 8) ||
        std::abs(int(motion.delay)) > int(config_.delayMotionBins) ||
        std::abs(int(motion.doppler)) > int(config_.dopplerMotionBins))
      throw std::invalid_argument("Fixed coherent guided family was not admitted");
    uint32_t beam = 0;
    if (config_.beamCount) {
      if (frames_.back().beams.size() != uint64_t(rows_) * columns_)
        throw std::invalid_argument("Fixed coherent canonical beam guide unavailable");
      const uint32_t code = frames_.back().beams[cell];
      if (!code) return {};
      if (code > plan.beams) throw std::invalid_argument("Fixed coherent canonical beam guide invalid");
      beam = code - 1;
    }
    const uint64_t width = 2 * config_.delayMotionBins + 1;
    const uint64_t paths = width * (2 * config_.dopplerMotionBins + 1);
    uint64_t first = 0;
    for (uint32_t prior : {2u, 4u, 8u}) if (prior < depth)
      first += plan.beams * paths * phaseTrials(prior, config_.refineDopplerPhase);
    const uint32_t phases = phaseTrials(depth, config_.refineDopplerPhase);
    first += (uint64_t(beam) * paths + uint64_t(int(motion.doppler) + int(config_.dopplerMotionBins)) * width +
      uint64_t(int(motion.delay) + int(config_.delayMotionBins))) * phases;
    return {first, phases};
  }
  FixedMap fixedHypothesisMap(uint64_t index, const EvidenceWorkBudget* budget = nullptr) const {
    const auto plan = fixedHypothesisPlan();
    if (uint64_t(rows_) * columns_ > 65536 || plan.projectionWork > (uint64_t(1) << 27))
      throw std::invalid_argument("Dense fixed projection exceeds offline capacity");
    const auto hypothesis = fixedHypothesisAt(index);
    FixedMap result; result.map = makeMap(); result.valid.assign(uint64_t(rows_) * columns_, 0);
    result.lineage = lineage(hypothesis.depth, hypothesis.motion.delay, hypothesis.motion.doppler);
    for (uint32_t row = 0; row < rows_; ++row) {
      if (budget) budget->check();
      const auto projection = fixedProjection(row, hypothesis);
      for (uint32_t column = 0; column < columns_; ++column)
        result.valid[uint64_t(row) * columns_ + column] =
          fixedProjectionValue(projection, int(column), result.map->data[row][column]);
    }
    result.map->set_metrics(result.valid);
    return result;
  }
  bool matchedFamilyAxesSupported() const {
    if (std::fegetround()!=FE_TONEAREST) return false;
    for(size_t col=1;col<delay_.size();++col)
      if(int64_t(delay_[col])!=int64_t(delay_[col-1])+1) return false;
    for(size_t row=1;row<doppler_.size();++row)
      if(!std::isfinite(doppler_[row-1]) || !std::isfinite(doppler_[row]) || !(doppler_[row]>doppler_[row-1])) return false;
    return true;
  }
  matched_cfar::PeakBackend* matchedPeakBackend() const noexcept {
    return dynamic_cast<matched_cfar::PeakBackend*>(reduction_.get());
  }
  matched_cfar::Backend* matchedFamilyBackend() const noexcept {
    return dynamic_cast<matched_cfar::Backend*>(reduction_.get());
  }
  // Metadata-only address map for a co-resident, sealed planar CAF aperture.
  // Each native age starts at its own row-major plane; spatial channels may
  // be separated by a larger stride. Borrowed strip packing is the IPC oracle.
  class ResidentGeometry;
  struct MatchedNativeAperture {
    matched_cfar::FrameStamp stamp{};
    uint32_t samples = 0, rows = 0, columns = 0, channels = 0;
    uint64_t epoch = 0;
    std::array<uint64_t,8> sequence{}, first{}, end{};
    std::array<uint32_t,8> source{}, rowStride{}, channelStride{};
    bool float32=false;
  };
  matched_cfar::DescriptorPlan matchedDescriptorPlan(uint32_t depth,uint32_t guard,uint32_t training,
      const std::vector<double>& alphas,const MatchedNativeAperture& native,
      const EvidenceWorkBudget* budget=nullptr,const matched_cfar::DescriptorPlan* reuse=nullptr) const {
    using namespace matched_cfar;
    const auto plan=fixedHypothesisPlan();
    if(plan.refusal || !native.stamp.valid() || native.stamp.batch || native.rows!=rows_ || native.columns!=columns_ ||
        !matchedFamilyAxesSupported() || !native.samples || !training || training>127 || guard>127 ||
        alphas.size()!=2*training+1 || (depth!=2 && depth!=4 && depth!=8) ||
        depth>frames_.size() || depth>config_.maximumCpis || native.epoch!=native.stamp.epoch ||
        native.channels!=std::max(1u,frames_.back().spatialChannels) ||
        native.stamp.sequence!=frames_.back().sequence || native.stamp.firstSample!=frames_.back().firstSample ||
        native.stamp.endSample!=frames_.back().endSample)
      throw std::invalid_argument("Matched descriptor aperture or fixed plan differs");
    DescriptorPlan out; out.float32=native.float32; out.frame=native.stamp;
    auto& s=out.shape; s.rows=rows_; s.columns=columns_; s.depth=depth; s.phases=phaseTrials(depth,config_.refineDopplerPhase);
    s.dx=config_.delayMotionBins; s.df=config_.dopplerMotionBins; s.beams=config_.beamCount;
    s.bank=depth==2 ? 0 : depth==4 ? 1 : 2; s.guard=guard; s.training=training; s.sourceSamples=native.samples;
    out.minimumCoherence=config_.minimumCoherence;
    for(uint32_t trial=0;trial<s.phases;++trial) out.offsetsHz[trial]=phaseOffsetHz(trial,depth);
    const uint64_t records=uint64_t(rows_)*(2*s.dx+1)*(2*s.df+1);
    const uint64_t bound=records*(sizeof(PlanRow)+16+depth*(sizeof(PlanProfile)+17*16))+
      uint64_t(depth)*(native.channels*std::max(s.beams,1u)+1)*16+(rows_+2*training+4+depth*s.phases)*16;
    if(bound>CoherentReduction::maximumBytes) throw std::invalid_argument("Matched descriptor plan exceeds allocation bound");
    const auto put=[&](std::complex<double> x){const auto n=uint32_t(out.pool.size()); out.pool.push_back(x); return n;};
    for(uint32_t age=0;age<depth;++age)put(double(native.source[age]));
    s.root=put(std::sqrt(double(depth))); s.alphas=uint32_t(out.pool.size()); for(double x:alphas) put(x);
    s.residuals=uint32_t(out.pool.size());
    const auto* coeff=depth==2 ? fixedPhaseRows<2>() : depth==4 ? fixedPhaseRows<4>() : fixedPhaseRows<8>();
    out.pool.insert(out.pool.end(),coeff,coeff+depth*s.phases);
    s.axes=put({double(delay_[0]),0}); for(double hz:doppler_) put({hz,0});
    FixedHypothesis h{depth,config_.beamCount?1u:0u,0,{int8_t(-int(s.dx)),int8_t(-int(s.df))}};
    s.firstHypothesis=uint32_t(fixedHypothesisIndex(h));
    std::array<uint32_t,8> weights{},corrections{}; weights.fill(UINT32_MAX); corrections.fill(UINT32_MAX);
    for(uint32_t age=0;age<depth;++age) {
      const auto& f=frames_[frames_.size()-1-age];
      const uint64_t rowEnd=uint64_t(rows_-1)*native.rowStride[age]+columns_;
      const uint64_t channelEnd=uint64_t(native.channels-1)*native.channelStride[age]+columns_;
      const uint64_t extent=rowEnd+channelEnd-columns_;
      if(native.channels>1 && rows_>1 && native.rowStride[age]<channelEnd && native.channelStride[age]<rowEnd)
        throw std::invalid_argument("Matched native channel and row spans overlap");
      for(uint32_t old=0;old<age;++old) {
        const uint64_t prior=uint64_t(rows_-1)*native.rowStride[old]+uint64_t(native.channels-1)*native.channelStride[old]+columns_;
        if(native.source[age]<uint64_t(native.source[old])+prior && native.source[old]<uint64_t(native.source[age])+extent)
          throw std::invalid_argument("Matched native ages share source storage");
      }
      if(f.epoch!=native.epoch || f.sequence!=native.sequence[age] || f.firstSample!=native.first[age] ||
          f.endSample!=native.end[age] || native.rowStride[age]<columns_ ||
          (native.channels>1 && native.channelStride[age]<columns_) ||
          uint64_t(native.source[age])+uint64_t(rows_-1)*native.rowStride[age]+
            uint64_t(native.channels-1)*native.channelStride[age]+columns_>native.samples)
        throw std::invalid_argument("Matched descriptor native age identity or address differs");
      out.sourceAges[age]=f.residentStamp;
      if(f.spatialChannels) {
        weights[age]=uint32_t(out.pool.size());
        if(f.deviceSpatial){
          if(!age)out.nativeWeights=weights[0];
          out.weightsPerAge=f.spatialChannels*s.beams;
          out.pool.resize(out.pool.size()+out.weightsPerAge);
        }else out.pool.insert(out.pool.end(),f.spatialWeights.begin(),f.spatialWeights.end());
      } else if((f.mapOwner || f.residentGeometry) && f.sourcePilot) corrections[age]=put(f.sourcePilot->correction);
    }
    if(reuse && out.reuseGeometry(*reuse)) return out;
    const uint32_t prefix=uint32_t(out.pool.size());
    out.rows.reserve(records);
    FixedFamilyKernelCache cache;
    for(int df=-int(s.df);df<=int(s.df);++df) for(int dx=-int(s.dx);dx<=int(s.dx);++dx) {
      h.motion={int8_t(dx),int8_t(df)};
      for(uint32_t row=0;row<rows_;++row) {
        if(budget && !(row%32)) budget->check();
        const auto g=fixedProjectionGeometry(row,h,0,nullptr,nullptr,&cache); PlanRow r;
        const int first=std::max(0,g.first), end=std::min(int(columns_),g.end);
        if(first<end) {
          double gain=0;
          for(uint32_t age=0;age<depth;++age) gain+=g.samples[age].noiseGain/depth;
          r={uint32_t(first),uint32_t(end),uint32_t(out.profiles.size()),put(gain)};
          for(uint32_t age=0;age<depth;++age) {
            PlanProfile t; auto& p=t.base; const auto& sample=g.samples[age];
            p.source=g.rows[age]*native.rowStride[age]; t.sourceBaseSlot=age+1;
            p.stride=native.channels>1 ? native.channelStride[age] : columns_; p.channels=native.channels;
            p.rotation=put(g.phases[age]); p.weights=weights[age]; p.correction=corrections[age];
            t.shift=sample.shift; t.beamStride=g.channels;
            if(sample.kernel) {
              p.taps=uint32_t(sample.kernel->weights().size()); p.coefficients=uint32_t(out.pool.size());
              t.shift+=sample.kernel->firstOffset();
              out.pool.insert(out.pool.end(),sample.kernel->weights().begin(),sample.kernel->weights().end());
            }
            out.profiles.push_back(t);
          }
        }
        out.rows.push_back(r);
      }
    }
    out.sealGeometry(prefix);
    return out;
  }
  uint64_t matchedFamilyByteBound(uint32_t depth, uint32_t phases, uint32_t radius,
      uint32_t training, bool resident = false) const {
    const uint64_t width = std::min(columns_,2*radius+1), channels=std::max(1u,frames_.back().spatialChannels);
    const uint64_t values=3+2*training+1+phases*depth+3*depth*(2+channels+16) +
      (resident ? 0 : channels*depth*(width+2+3*15));
    return sizeof(matched_cfar::Family)+3*depth*sizeof(matched_cfar::Profile)+values*16+
      (width+2)*phases*16+phases*sizeof(matched_cfar::Phase);
  }
  void appendMatchedFamily(matched_cfar::Batch& batch, uint64_t first, uint64_t cell,
      uint32_t guard, uint32_t training, const std::vector<double>& alphas,
      const Bank& maximum, const EvidenceWorkBudget* budget = nullptr,
      const MatchedNativeAperture* native = nullptr, FixedFamilyKernelCache* cache = nullptr) const {
    using namespace matched_cfar;
    if (budget) budget->check();
    const auto h=fixedHypothesisAt(first); const auto g=fixedPatchGeometry(cell,guard+training);
    if (h.phase || !training || training>127 || guard>127 || alphas.size()!=2*training+1 ||
        batch.families.size()>=maximumFamilies || cell>UINT32_MAX || !maximum.map || !maximum.ready)
      throw std::invalid_argument("Fixed family GPU request not admitted");
    const auto lineageHere=lineage(h.depth,h.motion.delay,h.motion.doppler);
    const auto& w=maximum.window;
    if (w.epoch!=lineageHere.epoch || w.newestSequence!=lineageHere.newestSequence || w.depth!=lineageHere.depth ||
        w.sequences!=lineageHere.sequences || w.firstSamples!=lineageHere.firstSamples || w.endSamples!=lineageHere.endSamples ||
        maximum.depth!=h.depth || maximum.map->delay.at(g.column)!=delay_.at(g.column) ||
        maximum.map->doppler.at(g.row)!=doppler_.at(g.row))
      throw std::invalid_argument("Offline selected maximum-map lineage differs");
    if (native && (!batch.frame.valid() || !batch.frame.batch || !native->stamp.valid() ||
        native->stamp.batch || std::memcmp(&native->stamp,&batch.frame,offsetof(matched_cfar::FrameStamp,batch)) ||
        batch.frame.epoch!=w.epoch || batch.frame.sequence!=w.newestSequence ||
        batch.frame.firstSample!=w.firstSamples[0] || batch.frame.endSample!=w.endSamples[0] || !native->samples || native->rows!=rows_ || native->columns!=columns_ ||
        native->epoch!=w.epoch || native->channels!=std::max(1u,frames_.back().spatialChannels)))
      throw std::invalid_argument("Matched native aperture geometry differs");
    if (!batch.families.empty() && batch.sourceSamples!=(native ? native->samples : 0))
      throw std::invalid_argument("Matched native aperture extent changed");
    batch.sourceSamples=native ? native->samples : 0;
    Family f; f.depth=h.depth; f.phases=phaseTrials(h.depth,config_.refineDopplerPhase);
    f.width=g.endColumn-g.firstColumn; f.center=g.column-g.firstColumn; f.guard=guard; f.training=training;
    f.scratch=batch.scratch; f.output=batch.outputs; f.cell=uint32_t(cell); f.firstLo=uint32_t(first);
    f.firstHi=uint32_t(first>>32); f.bank=h.depth==2 ? 0u : h.depth==4 ? 1u : 2u; f.beam=h.beam;
    const uint64_t required=matchedFamilyByteBound(h.depth,f.phases,guard+training,training,native!=nullptr);
    if (batch.view().counts.bytes()+required>maximumBytes)
      throw std::invalid_argument("Matched family request capacity exceeded");
    f.lineage=(5u+f.bank) | (h.depth<<8) | (uint32_t(uint8_t(h.motion.delay))<<16) |
      (uint32_t(uint8_t(h.motion.doppler))<<24);
    const auto put=[&](std::complex<double> z) {
      const auto offset=uint32_t(batch.pool.size()); batch.pool.push_back(z); return offset;
    };
    f.root=put(std::sqrt(double(f.depth))); f.alphas=uint32_t(batch.pool.size());
    for(double a:alphas) put(a);
    f.residuals=uint32_t(batch.pool.size());
    const auto* residual=h.depth==2 ? fixedPhaseRows<2>() : h.depth==4 ? fixedPhaseRows<4>() : fixedPhaseRows<8>();
    batch.pool.insert(batch.pool.end(),residual,residual+f.phases*f.depth);
    f.axes=put({double(int(f.center)+delay_.at(g.firstColumn)),doppler_.at(g.row)});
    put({g.row+1<rows_ ? doppler_.at(g.row+1)-doppler_.at(g.row) : 0,maximum.map->noisePower});
    for(unsigned band=0;band<3;++band) {
      if ((band==1 && !g.row) || (band==2 && g.row+1>=rows_)) continue;
      const uint32_t row=band==1 ? g.row-1 : band==2 ? g.row+1 : g.row;
      const uint32_t start=band ? g.column : g.firstColumn, end=band ? g.column+1 : g.endColumn;
      const auto proj=fixedProjectionGeometry(row,h,0,nullptr,nullptr,cache);
      const int lo=std::max(int(start),proj.first), hi=std::min(int(end),proj.end);
      if (lo>=hi) continue;
      auto& b=f.bands[band]; b={uint32_t(lo)-start,uint32_t(hi)-start,uint32_t(batch.profiles.size()),0};
      for(uint32_t age=0;age<f.depth;++age) {
        const auto& frame=frames_[frames_.size()-1-age]; const auto& sample=proj.samples[age];
        const uint32_t channels=std::max(1u,proj.channels); const auto& rotation=proj.phases[age];
        Profile p; p.channels=channels; p.rotation=put(rotation);
        if (proj.channels) {
          p.weights=uint32_t(batch.pool.size());
          const auto it=frame.spatialWeights.begin()+uint64_t(h.beam-1)*channels;
          batch.pool.insert(batch.pool.end(),it,it+channels);
        } else if (frame.mapOwner && frame.sourcePilot) p.correction=put(frame.sourcePilot->correction);
        int source=lo+sample.shift;
        if (sample.kernel) {
          p.coefficients=uint32_t(batch.pool.size()); p.taps=uint32_t(sample.kernel->weights().size());
          source+=sample.kernel->firstOffset();
          batch.pool.insert(batch.pool.end(),sample.kernel->weights().begin(),sample.kernel->weights().end());
        }
        const uint32_t span=uint32_t(hi-lo)+(p.taps ? p.taps-1 : 0);
        if (source<0 || uint64_t(source)+span>columns_) throw std::invalid_argument("Matched range support differs");
        if(native) {
          if(native->sequence[age]!=frame.sequence || native->first[age]!=frame.firstSample ||
              native->end[age]!=frame.endSample || frame.epoch!=native->epoch ||
              native->rowStride[age]<columns_ || (channels>1 && native->channelStride[age]<columns_))
            throw std::invalid_argument("Matched native aperture source identity differs");
          const uint64_t base=uint64_t(native->source[age])+uint64_t(proj.rows[age])*native->rowStride[age]+source;
          if(base+uint64_t(channels-1)*native->channelStride[age]+span>native->samples)
            throw std::invalid_argument("Matched native aperture source extent differs");
          p.source=uint32_t(base); p.stride=channels>1 ? native->channelStride[age] : span;
        } else {
          p.source=uint32_t(batch.pool.size()); p.stride=span;
          for(uint32_t ch=0;ch<channels;++ch) {
            const auto& values=proj.channels ? frame.spatialMaps[ch]->data[proj.rows[age]] :
              frame.mapOwner ? frame.mapOwner->data[proj.rows[age]] : frame.cells;
            const size_t offset=(!proj.channels && !frame.mapOwner ? uint64_t(proj.rows[age])*columns_ : 0)+source;
            if(offset+span>values.size()) throw std::invalid_argument("Matched family source extent differs");
            batch.pool.insert(batch.pool.end(),values.begin()+offset,values.begin()+offset+span);
          }
        }
        batch.profiles.push_back(p);
      }
    }
    batch.scratch+=(f.width+2)*f.phases; batch.outputs+=f.phases; batch.families.push_back(f);
  }
  // Compact native-axis neighborhood for one explicitly selected CUT. The
  // center row retains every training/guard tap; neighboring rows retain the
  // exact interpolation taps. Omitted corners are never CFAR CUTs or training.
  FixedMap fixedHypothesisPatch(uint64_t index, uint64_t cell, uint32_t radius,
      const EvidenceWorkBudget* budget = nullptr) const {
    return fixedHypothesisPatchImpl(index, cell, radius, 0, budget);
  }
  // One bounded worker-local cross, reused only across the residual phases
  // of this exact beam/motion/aperture. Sampling and normalization stay in
  // the same canonical owner as the uncached fixed-hypothesis oracle.
  template<class Visitor>
  void forEachFixedPhasePatch(uint64_t first, uint64_t cell, uint32_t radius,
      Visitor&& visitor, const EvidenceWorkBudget* budget = nullptr, double residualRate = 0) const {
    visitFixedPhasePatches<false>(first, cell, radius, std::forward<Visitor>(visitor), budget, residualRate, nullptr);
  }
  // The selected verifier consumes each map synchronously. The axes, support and
  // lineage belong to one family; only its complex values change between visits.
  template<class Visitor>
  void forEachBorrowedFixedPhasePatch(uint64_t first, uint64_t cell, uint32_t radius,
      Visitor&& visitor, const EvidenceWorkBudget* budget = nullptr, FixedFamilyKernelCache* cache = nullptr) const {
    visitFixedPhasePatches<true>(first, cell, radius, std::forward<Visitor>(visitor), budget, 0, cache);
  }
private:
  template<bool Borrowed, class Visitor>
  void visitFixedPhasePatches(uint64_t first, uint64_t cell, uint32_t radius, Visitor&& visitor,
      const EvidenceWorkBudget* budget, double residualRate, FixedFamilyKernelCache* cache) const {
    auto hypothesis = fixedHypothesisAt(first);
    if (hypothesis.phase) throw std::invalid_argument("Fixed phase family must start at its first phase");
    validateResidualRate(hypothesis.depth, residualRate);
    const auto geometry = fixedPatchGeometry(cell, radius);
    const uint32_t phases = phaseTrials(hypothesis.depth, config_.refineDopplerPhase);
    const auto deliver = [&](uint64_t id, FixedMap& patch) {
      if constexpr (Borrowed) visitor(id, hypothesis, std::as_const(patch));
      else visitor(id, hypothesis, std::move(patch));
    };
    if (phases == 1) {
      auto patch = fixedHypothesisPatchImpl(first, cell, radius, residualRate, budget);
      deliver(first, patch); return;
    }
    struct Point { uint32_t row = 0, column = 0; bool valid = false; FixedSamples samples; };
    // Small fixed-CFAR crosses fit in stack scratch. Keep the original
    // samples for wider patches and visitors that change the FP rounding mode.
    std::array<FixedSamples, 32> normalized;
    std::array<FixedSamples, Borrowed ? 32 : 0> spatialStrip;
    static_assert(511 * sizeof(Point) + 3 * sizeof(FixedProjection) + sizeof(normalized) + sizeof(spatialStrip) +
      64 * sizeof(std::complex<double>) <= (128u << 10),
      "Prepared phase-family scratch exceeds its existing per-worker bound");
    std::array<FixedProjection, 3> projections;
    std::vector<Point> points; points.reserve(geometry.endColumn - geometry.firstColumn + 2);
    const bool narrow = geometry.endColumn - geometry.firstColumn + geometry.endRow - geometry.firstRow - 1 <= normalized.size();
    static_assert(34 * sizeof(Point) + 3 * sizeof(FixedProjection) + sizeof(normalized) + sizeof(spatialStrip) +
      64 * sizeof(std::complex<double>) + sizeof(FixedFamilyKernelCache) <= (128u << 10),
      "Prepared narrow family and profile cache exceed their worker budget");
    const int preparedRounding = std::fegetround();
    if (!Borrowed || !narrow || preparedRounding != FE_TONEAREST) cache = nullptr;
    for (uint32_t row = geometry.firstRow; row < geometry.endRow; ++row) {
      if (budget) budget->check();
      auto& projection = projections[row - geometry.firstRow];
      projection = fixedProjection(row, hypothesis, 0, nullptr, nullptr, nullptr, cache);
      // This ordinary spatial family has one contiguous central row. The
      // two vertical neighbors and all other projection modes keep the scalar owner.
      bool strip = Borrowed && narrow && row == geometry.row && projection.channels;
      if constexpr (Borrowed) {
        if (strip) {
          try { fixedSpatialStrip(projection, geometry.firstColumn, geometry.endColumn, spatialStrip); }
          catch (const std::invalid_argument&) {
            // Revisit in canonical column order so simultaneous invalid inputs
            // preserve the original refusal reason and first failing sample.
            strip = false;
          }
        }
      }
      for (uint32_t column = geometry.firstColumn; column < geometry.endColumn; ++column) {
        if (row != geometry.row && column != geometry.column) continue;
        Point point; point.row = row - geometry.firstRow; point.column = column - geometry.firstColumn;
        if (strip) {
          point.valid = int(column) >= projection.first && int(column) < projection.end;
          if (point.valid) point.samples = spatialStrip[column - geometry.firstColumn];
        } else point.valid = fixedProjectionSamples(projection, int(column), point.samples);
        if (narrow && point.valid && point.samples.scale > 0) {
          auto& cached = normalized[points.size()];
          cached.scale = point.samples.scale;
          for (uint32_t age = 0; age < hypothesis.depth; ++age)
            cached.values[age] = point.samples.values[age] / cached.scale;
        }
        points.push_back(std::move(point));
      }
    }
    FixedMap fixed;
    for (uint32_t phase = 0; phase < phases; ++phase) {
      if (budget) budget->check();
      hypothesis.phase = phase;
      // A zero-rate row depends only on depth, phase and direction. Keep
      // other rounding modes and time-dependent curvature on the direct path.
      const std::complex<double>* residual = nullptr;
      std::array<std::complex<double>, 8> direct;
      const int rounding = std::fegetround();
      if (residualRate == 0 && rounding == FE_TONEAREST) {
        const auto* bank = hypothesis.depth == 2 ? fixedPhaseRows<2>() :
          hypothesis.depth == 4 ? fixedPhaseRows<4>() : fixedPhaseRows<8>();
        residual = bank + phase * hypothesis.depth;
      } else {
        for (uint32_t age = 0; age < hypothesis.depth; ++age)
          direct[age] = fixedResidual(hypothesis, age, residualRate);
        residual = direct.data();
      }
      if (!Borrowed || !fixed.map) fixed = makeFixedPatch(geometry, hypothesis);
      const bool useNormalized = narrow && rounding >= 0 && rounding == preparedRounding;
      for (size_t index = 0; index < points.size(); ++index) {
        const auto& point = points[index];
        if (!point.valid) continue;
        fixed.valid[uint64_t(point.row) * fixed.map->cols() + point.column] = 1;
        fixed.map->data[point.row][point.column] = useNormalized ?
          fixedSampleSum<true>(hypothesis.depth, residual, normalized[index]) :
          fixedSampleSum<false>(hypothesis.depth, residual, point.samples);
      }
      deliver(first + phase, fixed);
    }
  }
public:
  // One closed-form prior estimate, not a rate bank. Canonical sample phases
  // have already removed the integer Doppler-row walk and range/gauge terms.
  // Their normalized second differences cancel arbitrary constant/linear
  // phase, leaving exp(i*direction*2*pi*residualRate*hop^2). Inadequate,
  // aliased or unsupported prior data retain the exact zero-rate operator.
  double priorResidualDopplerRate(uint64_t index, uint64_t cell) const {
    const auto hypothesis = fixedHypothesisAt(index);
    if (hypothesis.depth == 2) return 0; // Curvature is not identifiable at depth two.
    if (cell >= uint64_t(rows_) * columns_) throw std::invalid_argument("Causal curvature source cell invalid");
    const auto projection = fixedProjection(uint32_t(cell / columns_), hypothesis);
    FixedSamples samples;
    if (!fixedProjectionSamples(projection, int(cell % columns_), samples)) return 0;
    std::array<std::complex<double>, 8> unit{};
    for (uint32_t age = 0; age < hypothesis.depth; ++age) {
      const double amplitude = std::abs(samples.values[age]);
      if (!(amplitude > 0) || !std::isfinite(amplitude)) return 0;
      unit[age] = samples.values[age] / amplitude;
    }
    std::complex<double> second{};
    for (uint32_t age = 1; age + 1 < hypothesis.depth; ++age)
      second += unit[age - 1] * unit[age + 1] * std::conj(unit[age] * unit[age]);
    if (!(std::abs(second) > 0)) return 0;
    const double angle = std::arg(second);
    if (std::abs(angle) <= 256 * std::numeric_limits<double>::epsilon()) return 0;
    const auto& newest = frames_.back();
    const double hop = double(newest.firstSample - frames_[frames_.size() - 2].firstSample) / newest.sampleRateHz;
    const double rate = angle / (config_.phaseDirection * 2 * std::acos(-1.) * hop * hop);
    if (!std::isfinite(rate) || std::abs(rate) > residualRateLimit(hypothesis.depth)) return 0;
    return rate;
  }
  struct FixedCurvaturePatch {
    FixedMap projection;
    uint64_t hypothesis = 0, projectionWorkBound = 0;
    double residualDopplerRateHzPerSecond = 0, apertureSeconds = 0;
    double maximumAbsRateHzPerSecond = 0;
    double coherence = std::numeric_limits<double>::quiet_NaN();
  };
  uint64_t trajectoryProjectionWorkBound(const FixedHypothesis& hypothesis,
      const TrajectoryTrial& trial) const {
    (void)fixedHypothesisIndex(hypothesis);
    if (hypothesis.phase || (hypothesis.depth == 2 && trial.curvatureCyclesPerHopSquared != 0))
      throw std::invalid_argument("Trajectory requires zero native residual phase and identifiable curvature");
    if (!(trial == TrajectoryTrial{})) validateTrajectoryTrials({{}, trial});
    const uint64_t channels = std::max(1u, frames_.back().spatialChannels);
    const uint64_t taps = trial.delayBinsPerHop != 0 || (config_.interpolateDelay && config_.delayDriftPerHz) ?
      2 * RangeMigrationReplay::radius : 1;
    const bool fractionalDoppler = trial.frequencyCyclesPerHop != 0 || trial.curvatureCyclesPerHopSquared != 0;
    // Full DFT coefficients, raw range strip, complex projection, range taps,
    // trajectory/gauge preparation and scale-free coherence, even if a trial
    // happens to land on exact native rows and performs less work.
    return hypothesis.depth * (fractionalDoppler ?
      taps * rows_ * (channels + 1) + uint64_t(rows_) * 40 + taps * channels + 160 :
      taps * channels + 160);
  }
  // Same-data diagnostic only. Every result is retained; this method has no
  // winner, detector threshold, selection feedback or mutable product output.
  TrajectoryResult trajectoryReadout(const FixedHypothesis& hypothesis, uint64_t cell,
      const TrajectoryTrial& trial, const EvidenceWorkBudget* budget = nullptr) const {
    if (budget) budget->check();
    auto result = trajectoryReadoutIdentity(hypothesis, cell, trial);
    const int column = int(cell % columns_);
    auto projection = fixedProjection(uint32_t(cell / columns_), hypothesis, 0, nullptr, &trial);
    prepareFixedProfiles(projection, column, column + 1, budget);
    return trajectoryReadoutPrepared(std::move(result), projection, budget);
  }
  // The caller freezes the top-K denominator and original NC8 powers first.
  // Frozen path-group x frequency tasks borrow one existing bounded executor;
  // there is no serial heavy fallback or additional live pool. A missed
  // aggregate deadline invalidates every coherent selection, including work
  // completed before the timeout. Trial statuses still describe actual work.
  // Return a batch refusal (nullptr on success), including for zero CUTs.
  const char* adaptiveReadouts(std::vector<AdaptiveResult>& results, const EvidenceWorkBudget& budget,
      AdaptiveTimings* timings = nullptr, uint32_t plannedExecutorCapacity = 0) const {
    if (results.size() > adaptiveMaximumReadouts)
      throw std::invalid_argument("Adaptive observation exceeds top-32 capacity");
    const auto refuse = [&](const char* reason) {
      for (auto& result : results) {
        result.valid = false; result.selectedDepth = result.selectedTrial = 0;
        result.selected = {}; result.score = result.canonicalNoncoherentPower; result.status = reason;
        result.evaluatedTrials = result.validTrials = 0;
        for (auto& trial : result.trials) {
          if (std::string_view(trial.status) == "not_evaluated") trial.status = reason;
          else { ++result.evaluatedTrials; result.validTrials += trial.valid; }
        }
      }
      return reason;
    };
    for (auto& result : results) {
      result.trials = {}; result.projectionWorkBound = 0;
      result.valid = false; result.selectedDepth = result.selectedTrial = 0;
      result.selected = {}; result.evaluatedTrials = result.validTrials = 0;
      result.score = result.canonicalNoncoherentPower; result.status = "not_evaluated";
    }
    // Freeze execution admission even for an empty denominator. Transient
    // borrow() idleness never selects a tier or expands the declared deadline.
    const char* executorRefusal = budget.executor ? nullptr : "parallel_executor_unavailable";
    if (budget.executor && plannedExecutorCapacity &&
        adaptiveHighCapacity(plannedExecutorCapacity) != adaptiveHighCapacity(uint32_t(budget.executor->size())))
      executorRefusal = "executor_plan_refused";
    if (results.empty()) {
      if (executorRefusal) return executorRefusal;
      try { budget.check(); } catch (const std::exception&) { return "deadline_or_execution_refused"; }
      return nullptr;
    }
    if (!budget.executor) return refuse(executorRefusal);
    if (!config_.dyadicMinimumCoherence || frames_.size() < 8) {
      return refuse("native_dft_or_history_unqualified");
    }
    uint64_t work = 0;
    try {
      // Charge all declared work before testing support or inspecting scores.
      // No boundary, warmup, trial refusal, or numerical reuse earns a discount.
      for (auto& result : results) {
        if (result.hypothesis.depth != 8 || result.hypothesis.phase ||
            result.cell >= uint64_t(rows_) * columns_ ||
            !std::isfinite(result.canonicalNoncoherentPower) || result.canonicalNoncoherentPower < 0)
          throw std::invalid_argument("Adaptive frozen NC8 request invalid");
        const auto source = lineage(8, result.hypothesis.motion.delay, result.hypothesis.motion.doppler);
        if (result.lineage.epoch != source.epoch || result.lineage.depth != source.depth ||
            result.lineage.newestSequence != source.newestSequence ||
            result.lineage.delayMotion != source.delayMotion || result.lineage.dopplerMotion != source.dopplerMotion ||
            result.lineage.sequences != source.sequences ||
            !result.sourceIntervalsAvailable || result.lineage.firstSamples != source.firstSamples ||
            result.lineage.endSamples != source.endSamples)
          throw std::invalid_argument("Adaptive complex and NC8 source lineage differ");
        for (uint32_t depth : {2u, 4u, 8u}) for (uint32_t frequency = 0; frequency < adaptiveFrequencyTrials; ++frequency) {
          auto hypothesis = result.hypothesis; hypothesis.depth = depth;
          result.projectionWorkBound += trajectoryProjectionWorkBound(hypothesis, adaptiveTrajectory(frequency));
        }
        work += result.projectionWorkBound;
      }
    } catch (const std::invalid_argument&) { return refuse("projection_or_lineage_refused"); }
    if (work > adaptiveMaximumWork) return refuse("projection_capacity_refused");
    // The live immutable plan binds the resource tier. An offline caller may
    // omit it; live callers must reject stale tiers without changing deadline
    // or discounting any of the declared physical work. Pool capacity is fixed
    // here, not the transient number of workers available to borrow().
    if (executorRefusal) return refuse(executorRefusal);
    if (nativeDftAxisRefusal_ || trajectoryAxisRefusal_) {
      return refuse("native_dft_or_history_unqualified");
    }
    // Prepare independent CUT geometry, then stream sparse age/beam source
    // blocks through every member frequency before parallel trial reduction.
    // No adjacency or repeated terminal row/motion is assumed.
    static_assert(adaptiveMaximumReadouts * adaptiveFrequencyTrials * sizeof(TrajectoryResult) <= (512u << 10),
      "Adaptive readout candidate scratch exceeds 512 KiB");
    std::vector<TrajectoryResult> candidates(results.size() * adaptiveFrequencyTrials);
    DftKernelCache kernelCache;
    std::vector<AdaptivePreparation> prepared(results.size());
    std::vector<FixedSourceGroup> sourceGroups;
    auto inner = budget; inner.executor = nullptr;
    try {
      budget.forEach(results.size(), [&](size_t cut) {
        const auto started = timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        auto& result = results[cut];
        const auto row = uint32_t(result.cell / columns_);
        const auto column = int(result.cell % columns_);
        prepared[cut].column = column;
        auto& projections = prepared[cut].projections;
        for (uint32_t frequency = 0; frequency < adaptiveFrequencyTrials; ++frequency) {
          inner.check();
          const auto trajectory = adaptiveTrajectory(frequency);
          // Prepare the deepest supported operator for this frequency. An
          // unsupported deeper trial is still evaluated/refused below; its
          // supported shorter operator participates in the same streamed batch.
          auto hypothesis = result.hypothesis;
          for (uint32_t depth : {8u, 4u, 2u}) {
            hypothesis.depth = depth;
            projections[frequency] = fixedProjection(row, hypothesis, 0, nullptr, &trajectory, &kernelCache);
            if (column >= projections[frequency].first && column < projections[frequency].end) break;
          }
          projections[frequency].projectedColumn = column;
        }
        prepared[cut].source = prepareFixedSourceStrip(projections, column);
        if (timings) timings->geometryNs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
      }, timings ? &timings->geometryWorkers : nullptr);
      sourceGroups = shareFixedSourceStrips(prepared, budget, timings);
      streamFixedSourceGroups(sourceGroups, budget, timings);
      budget.forEach(results.size(), [&](size_t cut) {
        const auto started = timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        auto& result = results[cut]; auto& projections = prepared[cut].projections;
        const auto row = uint32_t(result.cell / columns_);
        const auto column = int(result.cell % columns_);
        std::vector<std::complex<double>> pointScratch;
        for (uint32_t frequency = 0; frequency < adaptiveFrequencyTrials; ++frequency) {
          const auto trajectory = adaptiveTrajectory(frequency);
          TrajectoryResult measured;
          for (int bank = 2; bank >= 0; --bank) {
            inner.check();
            const uint32_t trialIndex = uint32_t(bank) * adaptiveFrequencyTrials + frequency;
            auto hypothesis = result.hypothesis; hypothesis.depth = 2u << bank;
            auto& summary = result.trials[trialIndex];
            try {
              if (!measured.valid) {
                auto projection = projections[frequency].hypothesis.depth == hypothesis.depth ?
                  std::move(projections[frequency]) :
                  fixedProjection(row, hypothesis, 0, nullptr, &trajectory, &kernelCache);
                prepareFixedProfiles(projection, column, column + 1, &inner, &pointScratch);
                measured = trajectoryReadoutPrepared(
                  trajectoryReadoutIdentity(hypothesis, result.cell, trajectory), projection, &inner);
              } else {
                // Exact sample prefixes retain the canonical phase/range gauge
                // and scale-free reducer. Failed deep support still attempts
                // every shallower trial through the canonical sampler.
                measured.hypothesis = hypothesis;
                measured.lineage = lineage(hypothesis.depth, hypothesis.motion.delay, hypothesis.motion.doppler);
                measured.projectionWorkBound = trajectoryProjectionWorkBound(hypothesis, trajectory);
                FixedProjection projection; projection.hypothesis = hypothesis;
                projection.residual.fill({1, 0}); FixedSamples samples;
                measured.matchedNoncoherentPower = measured.coherence = 0;
                for (uint32_t age = 0; age < hypothesis.depth; ++age) {
                  samples.values[age] = measured.correctedSamples[age];
                  samples.scale = std::max(samples.scale,
                    std::max(std::abs(samples.values[age].real()), std::abs(samples.values[age].imag())));
                  measured.matchedNoncoherentPower += measured.samplePower[age] / hypothesis.depth;
                }
                for (uint32_t age = hypothesis.depth; age < 8; ++age) {
                  measured.correctedSamples[age] = {};
                  measured.samplePower[age] = measured.sourceRows[age] = measured.sourceColumns[age] = 0;
                  measured.firstColumns[age] = measured.lastColumns[age] = 0;
                }
                measured.amplitude = fixedProjectionSum(projection, samples, &measured.coherence);
              }
              summary.status = measured.valid ? "measured" : "source_support_refused";
              summary.valid = measured.valid; summary.coherence = measured.coherence;
              summary.power = std::norm(measured.amplitude);
              summary.matchedNoncoherentPower = measured.matchedNoncoherentPower;
              auto& candidate = candidates[cut * adaptiveFrequencyTrials + frequency];
              if (!candidate.valid && measured.valid && measured.coherence >= *config_.dyadicMinimumCoherence)
                candidate = measured;
            } catch (const std::invalid_argument&) {
              summary.status = "projection_refused"; measured.valid = false;
            }
          }
        }
        if (timings) timings->samplingNs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
      }, timings ? &timings->reductionWorkers : nullptr);
      // Prepared geometry and accumulator cleanup belongs to the deadline too.
      std::vector<AdaptivePreparation>{}.swap(prepared);
      std::vector<FixedSourceGroup>{}.swap(sourceGroups);
      // All executor callbacks have joined. Release shared finite-DFT kernels
      // and their allocation before success can pass the aggregate deadline.
      decltype(kernelCache.entries){}.swap(kernelCache.entries);
      kernelCache.bytes = 0;
      budget.check();
      for (size_t cut = 0; cut < results.size(); ++cut) {
        auto& result = results[cut];
        for (const auto& summary : result.trials) {
          ++result.evaluatedTrials;
          result.validTrials += summary.valid;
        }
        for (uint32_t frequency = 0; frequency < adaptiveFrequencyTrials; ++frequency) {
          auto& candidate = candidates[cut * adaptiveFrequencyTrials + frequency];
          const uint32_t depth = candidate.hypothesis.depth;
          const double power = std::norm(candidate.amplitude);
          if (candidate.valid && (depth > result.selectedDepth || (depth == result.selectedDepth && power > result.score))) {
            result.selectedDepth = depth;
            result.selectedTrial = (depth == 8 ? 2 : depth == 4 ? 1 : 0) * adaptiveFrequencyTrials + frequency;
            result.score = power; result.selected = std::move(candidate);
          }
        }
        result.valid = true;
        result.status = result.selectedDepth ? "coherent_observation" : "noncoherent_fallback";
      }
      std::vector<TrajectoryResult>{}.swap(candidates);
      budget.check();
    } catch (const std::exception&) { return refuse("deadline_or_execution_refused"); }
    return nullptr;
  }
  // Offline, single declared phase-only hypothesis; never a detector maximum.
  // At lookback tau, positive physical df/dt adds -rate*tau^2/2 cycles to
  // the canonical trapezoidal path rotation. The rate is residual to the
  // integer Doppler-motion path, whose acceleration is already compensated.
  // Source rows/support stay fixed: this diagnoses sub-bin phase curvature,
  // not fractional Doppler sampling or intra-CPI chirp correction. Callers
  // must freeze/charge every tested rate for CUT and matched training alike.
  // Depth two cannot distinguish curvature from residual frequency; retain
  // its existing frequency bank. Longer apertures bound the residual
  // frequency excursion to one half slow-time sampling rate.
  FixedCurvaturePatch fixedHypothesisCurvaturePatch(uint64_t index, uint64_t cell,
      uint32_t radius, double rate, const EvidenceWorkBudget* budget = nullptr) const {
    const auto hypothesis = fixedHypothesisAt(index);
    if (!std::isfinite(rate) || (rate != 0 && hypothesis.depth == 2))
      throw std::invalid_argument("Fixed coherent curvature rate invalid or unidentifiable");
    const auto& newest = frames_.back();
    const double hop = double(newest.firstSample - frames_[frames_.size() - 2].firstSample) / newest.sampleRateHz;
    const double span = double(newest.firstSample - frames_[frames_.size() - hypothesis.depth].firstSample) /
      newest.sampleRateHz;
    if (!(hop > 0) || !std::isfinite(hop) || !(span > 0) || !std::isfinite(span) ||
        std::abs(rate) * span > .5 / hop)
      throw std::invalid_argument("Fixed coherent curvature exceeds slow-time phase capacity");
    FixedCurvaturePatch result;
    result.projection = fixedHypothesisPatchImpl(index, cell, radius, rate, budget, &result.coherence);
    result.hypothesis = index; result.residualDopplerRateHzPerSecond = rate; result.apertureSeconds = span;
    result.maximumAbsRateHzPerSecond = .5 / hop / span;
    const uint64_t patchRows = result.projection.map->rows(), patchColumns = result.projection.map->cols();
    const uint64_t channels = frames_.back().spatialChannels;
    const uint64_t taps = config_.interpolateDelay && config_.delayDriftPerHz ? 2 * RangeMigrationReplay::radius : 1;
    // Same conservative projection units as fixedHypothesisPlan, plus one
    // curvature rotation per source age/row and eight units per age for the
    // scale-free CUT coherence denominator. The cross has at most 511 points.
    result.projectionWorkBound = (patchColumns + patchRows - 1) * hypothesis.depth *
      (channels + 4 + std::max(uint64_t(1), channels) * (taps - 1)) +
      patchRows * hypothesis.depth * 33 + hypothesis.depth * 8;
    return result;
  }
private:
  double residualRateLimit(uint32_t depth) const {
    if ((depth != 2 && depth != 4 && depth != 8) || frames_.size() < depth)
      throw std::invalid_argument("Fixed coherent curvature prior aperture unavailable");
    const auto& newest = frames_.back();
    const double hop = double(newest.firstSample - frames_[frames_.size() - 2].firstSample) / newest.sampleRateHz;
    const double span = double(newest.firstSample - frames_[frames_.size() - depth].firstSample) / newest.sampleRateHz;
    if (!(hop > 0) || !std::isfinite(hop) || !(span > 0) || !std::isfinite(span))
      throw std::invalid_argument("Fixed coherent curvature sampling contract invalid");
    return .5 / hop / span;
  }
  void validateResidualRate(uint32_t depth, double rate) const {
    if (!std::isfinite(rate) || (rate != 0 && (depth == 2 || std::abs(rate) > residualRateLimit(depth))))
      throw std::invalid_argument("Fixed coherent curvature rate invalid or beyond slow-time phase capacity");
  }
  struct FixedPatchGeometry {
    uint32_t row, column, firstRow, endRow, firstColumn, endColumn;
  };
  FixedPatchGeometry fixedPatchGeometry(uint64_t cell, uint32_t radius) const {
    if (cell >= uint64_t(rows_) * columns_ || !radius || radius > 254)
      throw std::invalid_argument("Fixed coherent patch geometry invalid");
    const uint32_t row = uint32_t(cell / columns_), column = uint32_t(cell % columns_);
    return {row, column, row ? row - 1 : 0, std::min(rows_, row + 2),
      column > radius ? column - radius : 0, std::min(columns_, column + radius + 1)};
  }
  FixedMap makeFixedPatch(const FixedPatchGeometry& geometry, const FixedHypothesis& hypothesis) const {
    FixedMap result;
    result.map = std::make_unique<Map<std::complex<double>>>(geometry.endRow - geometry.firstRow,
      geometry.endColumn - geometry.firstColumn);
    result.map->delay.assign(delay_.begin() + geometry.firstColumn, delay_.begin() + geometry.endColumn);
    result.map->doppler.assign(doppler_.begin() + geometry.firstRow, doppler_.begin() + geometry.endRow);
    for (auto& row : result.map->data) std::fill(row.begin(), row.end(), std::complex<double>{});
    result.valid.assign(uint64_t(result.map->rows()) * result.map->cols(), 0);
    result.lineage = lineage(hypothesis.depth, hypothesis.motion.delay, hypothesis.motion.doppler);
    return result;
  }
  FixedMap fixedHypothesisPatchImpl(uint64_t index, uint64_t cell, uint32_t radius,
      double residualRate, const EvidenceWorkBudget* budget, double* coherence = nullptr,
      const FrozenHypothesis* frozen = nullptr) const {
    const auto hypothesis = fixedHypothesisAt(index);
    const auto geometry = fixedPatchGeometry(cell, radius);
    auto result = makeFixedPatch(geometry, hypothesis);
    for (uint32_t atRow = geometry.firstRow; atRow < geometry.endRow; ++atRow) {
      if (budget) budget->check();
      auto projection = fixedProjection(atRow, hypothesis, residualRate, frozen);
      if (frozen) prepareFixedProfiles(projection,
        int(atRow == geometry.row ? geometry.firstColumn : geometry.column),
        int(atRow == geometry.row ? geometry.endColumn : geometry.column + 1), budget);
      for (uint32_t atColumn = geometry.firstColumn; atColumn < geometry.endColumn; ++atColumn) {
        auto& value = result.map->data[atRow - geometry.firstRow][atColumn - geometry.firstColumn];
        if (atRow == geometry.row || atColumn == geometry.column)
          result.valid[uint64_t(atRow - geometry.firstRow) * result.map->cols() + atColumn - geometry.firstColumn] =
            fixedProjectionValue(projection, int(atColumn), value,
              atRow == geometry.row && atColumn == geometry.column ? coherence : nullptr);
      }
    }
    if (frozen) for (uint32_t row = geometry.firstRow; row < geometry.endRow; ++row)
      result.map->doppler[row - geometry.firstRow] = frozen->endpointDopplerHz_ +
        (dopplerHz(row) - dopplerHz(geometry.row));
    return result;
  }
public:
  struct MatchedTrainingCell { uint64_t cell = 0; double sum = 0; uint32_t count = 0; };
  struct MatchedTraining {
    bool available = false;
    std::vector<MatchedTrainingCell> cells;
    uint64_t projectedSamples = 0, workBound = 0;
    double milliseconds = 0;
  };
  // Apply the CUT's winning physical beam and canonical motion to neighboring
  // delay cells, including the identical winning residual phase and sqrt(L)
  // normalization. This preserves the null scale even when CPI noise is
  // correlated; a mean of per-age powers would not preserve that scale.
  // Selection of a subset is only a work bound: CFAR must still charge every
  // configured beam/motion/phase/depth hypothesis, including unselected CUTs.
  MatchedTraining matchedPowerTraining(const Bank& bank, const std::vector<uint64_t>& terminals,
      uint32_t guard, uint32_t train, const EvidenceWorkBudget* budget = nullptr) const {
    MatchedTraining result;
    validateEvidenceTerminals(&terminals, uint64_t(rows_) * columns_);
    if (guard > 127 || !train || train > 127 || !bank.ready || !bank.map || frames_.empty() ||
        (bank.depth != 2 && bank.depth != 4 && bank.depth != 8) ||
        !bank.terminalCells.empty() || bank.depth > frames_.size() ||
        bank.valid.size() != uint64_t(rows_) * columns_ || bank.motion.size() != bank.valid.size() ||
        bank.phaseTrial.size() != bank.valid.size() ||
        bank.map->delay != delay_ || bank.map->doppler != doppler_ ||
        bank.window.epoch != frames_.back().epoch || bank.window.newestSequence != frames_.back().sequence)
      throw std::invalid_argument("Matched coherent training geometry or history differs");
    if (config_.minimumCoherence != 0) return result;
    const auto& newest = frames_.back();
    const uint32_t channels = newest.spatialChannels;
    // A selected-beam-only map cannot reconstruct an unselected beam at a
    // neighboring cell. Never substitute that neighbor's winning beam.
    if (!channels && config_.beamCount) return result;
    std::array<const Frame*, 8> history{};
    for (uint32_t age = 0; age < bank.depth; ++age) {
      history[age] = &frames_[frames_.size() - 1 - age];
      const auto& frame = *history[age];
      if (frame.sequence != bank.window.sequences[age] || frame.firstSample != bank.firstSamples[age] ||
          frame.spatialChannels != channels || frame.spatialBeams != newest.spatialBeams ||
          (channels && (frame.spatialMaps.size() != channels ||
            frame.spatialWeights.size() != uint64_t(channels) * newest.spatialBeams)))
        throw std::invalid_argument("Matched coherent training aperture lineage differs");
    }
    const uint64_t taps = config_.interpolateDelay && config_.delayDriftPerHz ? 2 * RangeMigrationReplay::radius : 1;
    result.workBound = uint64_t(terminals.size()) * (2 * train) * bank.depth * (std::max(1u, channels) * taps + 3);
    if (result.workBound > (uint64_t(1) << 24))
      throw std::invalid_argument("Matched coherent training exceeds bounded projection work");
    result.available = true; result.cells.resize(terminals.size());
    const auto started = std::chrono::steady_clock::now();
    std::atomic<uint64_t> projected{0};
    const auto work = [&](size_t index) {
      if (budget) budget->check();
      auto& output = result.cells[index]; output.cell = terminals[index];
      if (!bank.valid[output.cell]) return;
      const uint32_t row = uint32_t(output.cell / columns_), column = uint32_t(output.cell % columns_);
      const auto motion = bank.motion[output.cell];
      if (std::abs(int(motion.delay)) > int(config_.delayMotionBins) ||
          std::abs(int(motion.doppler)) > int(config_.dopplerMotionBins))
        throw std::invalid_argument("Matched coherent training motion exceeds declared search");
      const uint32_t beam = channels ? newest.beams.at(output.cell) : 0;
      if (channels && (!beam || beam > newest.spatialBeams)) return;
      const uint32_t trial = bank.phaseTrial[output.cell];
      if (trial >= bank.phaseTrials || bank.dopplerOffsetHz[output.cell] != phaseOffsetHz(trial, bank.depth))
        throw std::invalid_argument("Matched coherent training phase identity differs");
      const auto projection = fixedProjection(row, FixedHypothesis{bank.depth, beam, trial, motion});
      uint64_t samples = 0;
      const auto add = [&](int neighbor) {
        std::complex<double> value;
        if (!fixedProjectionValue(projection, neighbor, value)) return;
        const double power = std::norm(value); samples += bank.depth;
        if (!std::isfinite(power)) throw std::invalid_argument("Matched coherent training power is nonfinite");
        output.sum += power; ++output.count;
      };
      for (int neighbor = std::max(0, int(column) - int(guard) - int(train));
          neighbor < std::max(0, int(column) - int(guard)); ++neighbor) add(neighbor);
      for (int neighbor = std::min(int(columns_), int(column) + int(guard) + 1);
          neighbor < std::min(int(columns_), int(column) + int(guard) + int(train) + 1); ++neighbor) add(neighbor);
      projected.fetch_add(samples, std::memory_order_relaxed);
    };
    // At most 256 independent candidates; use bounded parallel projection,
    // never one serial dense-map beam/motion scan.
    if (budget && budget->executor) budget->forEach(terminals.size(), work);
    else parallelRows(uint32_t(terminals.size()), work);
    result.projectedSamples = projected.load(std::memory_order_relaxed);
    result.milliseconds = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    return result;
  }

private:
  // Axes and capture rate cannot change within an accepted history. Validate
  // their optional projection contracts once, before any parallel readout;
  // failures remain local to the consumer that requires that contract.
  void validateFixedAxes() {
    fixedAxisRefusal_ = nullptr;
    trajectoryAxisRefusal_ = nullptr; nativeDftAxisRefusal_ = nullptr;
    firstSourceColumn_ = config_.sourceDomain.firstColumn(delay_);
    if (!rows_ || !columns_ || uint64_t(rows_) * columns_ > (1u << 20) || columns_ > 4096 ||
        delay_.size() != columns_ || doppler_.size() != rows_) {
      fixedAxisRefusal_ = "fixed_projection_geometry_exceeds_offline_capacity";
      trajectoryAxisRefusal_ = "Causal continuous trajectory geometry invalid";
      nativeDftAxisRefusal_ = "Causal fractional Doppler requires complete native DFT geometry";
      return;
    }
    for (uint32_t column = 1; column < columns_; ++column)
      if (int64_t(delay_[column]) != int64_t(delay_[0]) + column)
        fixedAxisRefusal_ = "fixed_projection_requires_contiguous_delay";
    if (rows_ < 2 || doppler_.size() != rows_ ||
        (!config_.interpolateDelay && config_.delayDriftPerHz != 0))
      trajectoryAxisRefusal_ = "Causal continuous trajectory geometry invalid";
    trajectorySpacing_ = rows_ > 1 ? (doppler_.back() - doppler_.front()) / (rows_ - 1) : 0;
    if (!trajectoryAxisRefusal_ && (!(trajectorySpacing_ > 0) || !std::isfinite(trajectorySpacing_)))
      trajectoryAxisRefusal_ = "Causal continuous trajectory spacing invalid";
    if (frames_.empty() || rows_ < 3 || rows_ > 1023 || rows_ % 2 != 1 ||
        !config_.localDftPhaseOriginTwiceSamples ||
        config_.localDftPhaseOriginTwiceSamples % (rows_ - 1) ||
        (!config_.interpolateDelay && config_.delayDriftPerHz != 0))
      nativeDftAxisRefusal_ = "Causal fractional Doppler requires complete native DFT geometry";
    if (!nativeDftAxisRefusal_) {
      const uint64_t correlation = config_.localDftPhaseOriginTwiceSamples / (rows_ - 1);
      nativeDftSpacing_ = double(delaySampleRateHz(frames_.back().sampleRateHz)) /
        (double(correlation) * rows_);
      if (!(nativeDftSpacing_ > 0) || !std::isfinite(nativeDftSpacing_))
        nativeDftAxisRefusal_ = "Causal native DFT spacing invalid";
    }
    for (uint32_t row = 0; row < rows_; ++row) {
      if (row && !(doppler_[row] > doppler_[row - 1]))
        fixedAxisRefusal_ = "fixed_projection_requires_ordered_doppler";
      if (!trajectoryAxisRefusal_ && (!std::isfinite(doppler_[row]) ||
          std::abs(doppler_[row] - (doppler_.front() + row * trajectorySpacing_)) > trajectorySpacing_ * 1e-8))
        trajectoryAxisRefusal_ = "Causal continuous trajectory requires a uniform Doppler axis";
      const double expected = doppler_[rows_ / 2] + (double(row) - rows_ / 2) * nativeDftSpacing_;
      if (!nativeDftAxisRefusal_ && (!std::isfinite(doppler_[row]) ||
          std::abs(doppler_[row] - expected) > nativeDftSpacing_ * 1e-8))
        nativeDftAxisRefusal_ = "Causal fractional Doppler rejects cropped/nonuniform native axes";
    }
  }
  double causalTrajectorySpacing() const {
    if (trajectoryAxisRefusal_) throw std::invalid_argument(trajectoryAxisRefusal_);
    return trajectorySpacing_;
  }
  bool causalNeedsDopplerInterpolation(const FixedHypothesis& hypothesis,
      const FrozenHypothesis& frozen) const {
    if (!hypothesis.phase && frozen.residualRate_ == 0 && frozen.residualFrequencyShift_ == 0)
      return false;
    const double spacing = causalTrajectorySpacing();
    for (uint32_t age = 0; age < hypothesis.depth; ++age) {
      const auto& older = frames_[frames_.size() - 1 - age];
      const double seconds = double(frames_.back().firstSample - older.firstSample) / older.sampleRateHz;
      const double offset = (frozen.endpointDopplerHz_ - dopplerHz(uint32_t(frozen.cell_ / columns_)) -
        frozen.residualRate_ * seconds) / spacing;
      if (!std::isfinite(offset) || offset != std::round(offset)) return true;
    }
    return false;
  }
  double causalDopplerSpacing() const {
    if (nativeDftAxisRefusal_) throw std::invalid_argument(nativeDftAxisRefusal_);
    return nativeDftSpacing_;
  }
  // One source-coordinate/gauge owner for direct, spatial, and CFAR training
  // projections. The kernel samples the physical fractional walk; integer
  // residual motion changes only the source column. Exact integer walks never
  // acquire an artificial interpolation halo or a different noise gain.
  struct RangeSample {
    int shift = 0, first = 0, end = 0;
    double noiseGain = 1;
    std::optional<RangeMigrationReplay::ProfileKernel> kernel;
    std::complex<double> phase{1, 0};
  };
  RangeSample rangeSample(uint32_t row, uint32_t olderRow, int delayMotion,
      uint32_t age, uint32_t captureRate, bool geometryOnly = false, FixedFamilyKernelCache* cache = nullptr) const {
    const double physical = config_.interpolateDelay ? -config_.delayDriftPerHz * .5 *
      (dopplerHz(row) + dopplerHz(olderRow)) * age : 0;
    const int residual = config_.interpolateDelay ? -delayMotion * int(age) :
      track_before_detect::delayPathColumn(0, delayMotion, age, config_.delayDriftPerHz,
        dopplerHz(row), dopplerHz(olderRow));
    return rangeSample(physical, residual, captureRate, geometryOnly, cache);
  }
  RangeSample rangeSample(double physical, int residual, uint32_t captureRate, bool geometryOnly = false,
      FixedFamilyKernelCache* cache = nullptr) const {
    RangeSample result;
    if (!std::isfinite(physical) || std::abs(physical) > double(INT32_MAX) - 64)
      throw std::invalid_argument("Coherent fractional walk exceeds coordinate capacity");
    result.shift = residual;
    const double totalShift = physical + result.shift;
    const int firstSource = firstSourceColumn_;
    if (physical == std::round(physical)) {
      result.shift += int(physical);
      result.first = firstSource - result.shift;
      result.end = int(columns_) - result.shift;
    } else {
      // Separate the exact integer translation so a reusable row profile
      // never needs negative intermediate columns when residual motion
      // cancels part of the physical walk.
      const int whole = int(std::floor(physical));
      const double fraction = physical - whole;
      result.shift += whole;
      if (!geometryOnly) {
        const auto rate = delaySampleRateHz(captureRate);
        result.kernel = cache ? cache->get(fraction, config_.heterodyneCenterHz, rate) :
          RangeMigrationReplay::prepareProfile(fraction, config_.heterodyneCenterHz, rate);
      }
      // Every interpolation tap must exist in the stored post-clutter CAF,
      // while the migrated sample centre must remain in the configured
      // evidence domain.  The domain is the detector/CUT admission region,
      // not a second crop of the raw interpolation halo.  Treating it as the
      // latter creates a radius-wide blind strip that the canonical
      // noncoherent path does not have.
      // Derive the bounds with the same floor operation as prepareProfile.
      // A nonintegral physical shift can subtract to exactly 1.0 in FP64
      // (for example, a tiny negative value), moving the 16-tap stencil from
      // [-7,+8] to [-6,+9].  The geometry-only admission must retain that
      // endpoint shift without constructing the interpolation coefficients.
      const int kernelFloor = int(std::floor(fraction));
      const int first = std::max(firstSource,
        int(RangeMigrationReplay::radius) - 1) - kernelFloor;
      const int end = int(columns_) - int(RangeMigrationReplay::radius) - kernelFloor;
      result.first = first - result.shift;
      result.end = end - result.shift;
      if (!geometryOnly) result.noiseGain = result.kernel->whiteNoiseGain();
    }
    if (!geometryOnly) result.phase = std::polar(1., -2 * std::acos(-1.) * config_.heterodyneCenterHz *
      totalShift / delaySampleRateHz(captureRate));
    return result;
  }
  // One row invocation owns this bounded cache. Its key identifies the
  // immutable (Doppler motion, age, channel, translated source column).
  // Delay translation copies the same fractional kernel; beam weighting and
  // path phase remain outside the cache in their original arithmetic order.
  struct GuidedInterpolationCache {
    static constexpr size_t capacity = 4096;
    std::array<uint64_t, capacity> keys;
    std::array<std::complex<double>, capacity> values;
    uint64_t computed = 0, reused = 0;
    GuidedInterpolationCache() { keys.fill(UINT64_MAX); }
    template<class Compute> std::complex<double> get(uint64_t key, Compute compute) {
      const auto slot = key % capacity;
      if (keys[slot] == key) { ++reused; return values[slot]; }
      const auto value = compute(); // Never publish a failed computation.
      values[slot] = value; keys[slot] = key; ++computed;
      return value;
    }
  };
  std::complex<double> sampleRange(const std::vector<std::complex<double>>& values,
      uint32_t row, int column, const RangeSample& sample,
      const std::complex<double>* sourceCorrection = nullptr) const {
    const auto source = uint32_t(column + sample.shift);
    if (sample.kernel) return RangeMigrationReplay::sampleProfile(values, columns_, row,
      source, *sample.kernel, sourceCorrection);
    const auto value = values[uint64_t(row) * columns_ + source];
    return sourceCorrection ? value * *sourceCorrection : value;
  }
  RangeSample translateRangeSample(const RangeSample& base, int residual, uint32_t captureRate) const {
    auto result = base; result.shift += residual; result.first -= residual; result.end -= residual;
    result.phase *= std::polar(1., -2 * std::acos(-1.) * config_.heterodyneCenterHz *
      residual / delaySampleRateHz(captureRate));
    return result;
  }
  struct FixedProjection {
    FixedHypothesis hypothesis;
    const std::complex<double>* frozenWeights = nullptr;
    uint32_t channels = 0;
    int first = 0, end = 0;
    std::array<uint32_t, 8> rows{};
    std::array<double, 8> fractionalRows{};
    std::array<bool, 8> interpolateDoppler{};
    std::array<RangeSample, 8> samples{};
    std::array<std::complex<double>, 8> phases{}, residual{};
    // Empty coefficients retain the exact integer-row read. Fractional rows
    // reconstruct the producer's complete finite DFT, including its complex
    // uncentred phase, then reuse one bounded source strip across range cells.
    std::array<std::shared_ptr<const std::vector<std::complex<double>>>, 8> dopplerWeights{};
    std::array<uint32_t, 8> dopplerWeightOrigins{};
    std::array<std::vector<std::complex<double>>, 8> profiles{};
    std::array<std::optional<std::complex<double>>, 8> projectedSamples{};
    int projectedColumn = -1;
    std::array<int, 8> profileFirst{};
  };
  // The exact finite-DFT kernel is periodic in its integer translation.
  // Cache only the fractional coordinate, never round a physical frequency
  // onto an oversampled grid. Batch-local, bounded, and immutable once shared.
  struct DftKernelCache {
    std::mutex mutex;
    std::vector<std::pair<double, std::shared_ptr<const std::vector<std::complex<double>>>>> entries;
    uint64_t bytes = 0;
  };
  struct FixedSourceStrip {
    std::array<int, 8> first{}, end{};
  };
  struct FixedSourceTarget {
    FixedProjection* projection = nullptr;
    uint32_t firstColumn = 0;
    std::complex<double> sum{};
  };
  struct FixedSourceSpan {
    uint32_t firstColumn = 0, offset = 0, count = 0;
  };
  struct FixedSourceGroup {
    uint32_t age = 0, beam = 0, channels = 0;
    std::vector<int> columns;
    std::vector<FixedSourceSpan> spans;
    std::vector<FixedSourceTarget> targets;
  };
  static uint64_t fixedSourceSchedulingWork(const FixedSourceGroup& group) {
    // Geometry-only relative cost: spatial complex products, range taps and
    // DFT products per source row. All groups visit the same rows. This is a
    // dispatch estimate, never a discount to declared projection/trial work.
    uint64_t work = 2 * uint64_t(group.columns.size()) * std::max(1u, group.channels);
    for (const auto& target : group.targets)
      work += 2 + (target.projection->samples[group.age].kernel ? 2 * RangeMigrationReplay::radius : 1);
    return work;
  }
  struct FixedSamples { std::array<std::complex<double>, 8> values{}; double scale = 0; };
  TrajectoryResult trajectoryReadoutIdentity(const FixedHypothesis& hypothesis, uint64_t cell,
      const TrajectoryTrial& trial) const {
    TrajectoryResult result; result.hypothesis = hypothesis; result.cell = cell; result.trial = trial;
    result.projectionWorkBound = trajectoryProjectionWorkBound(hypothesis, trial);
    if (cell >= uint64_t(rows_) * columns_ || result.projectionWorkBound > trajectoryMaximumWork)
      throw std::invalid_argument("Trajectory cell or work exceeds offline capacity");
    const double hop = double(lockedHopSamples_) / frames_.back().sampleRateHz;
    if (!(hop > 0)) throw std::invalid_argument("Trajectory lacks an exact sampling hop");
    result.endpointDopplerHz = dopplerHz(uint32_t(cell / columns_)) + trial.frequencyCyclesPerHop / hop;
    result.rateHzPerSecond = hypothesis.motion.doppler == 0 ? 0 :
      hypothesis.motion.doppler * causalTrajectorySpacing() / hop;
    result.rateHzPerSecond += trial.curvatureCyclesPerHopSquared / (hop * hop);
    result.lineage = lineage(hypothesis.depth, hypothesis.motion.delay, hypothesis.motion.doppler);
    const auto span = result.lineage.endSamples[0] - result.lineage.firstSamples[0];
    for (uint32_t age = 0; age < hypothesis.depth; ++age)
      if (result.lineage.endSamples[age] <= result.lineage.firstSamples[age] ||
          result.lineage.endSamples[age] - result.lineage.firstSamples[age] != span)
        throw std::invalid_argument("Trajectory requires exact equal-span source intervals");
    return result;
  }
  TrajectoryResult trajectoryReadoutPrepared(TrajectoryResult result, const FixedProjection& projection,
      const EvidenceWorkBudget* budget) const {
    const int column = int(result.cell % columns_);
    FixedSamples samples;
    if (!fixedProjectionSamples(projection, column, samples)) return result;
    result.amplitude = fixedProjectionSum(projection, samples, &result.coherence);
    for (uint32_t age = 0; age < result.hypothesis.depth; ++age) {
      const auto& sample = projection.samples[age];
      result.sourceRows[age] = projection.interpolateDoppler[age] ? projection.fractionalRows[age] : projection.rows[age];
      result.sourceColumns[age] = column + sample.shift + (sample.kernel ? sample.kernel->shift() : 0);
      result.firstColumns[age] = column + sample.shift + (sample.kernel ? int(sample.kernel->firstOffset()) : 0);
      result.lastColumns[age] = column + sample.shift + (sample.kernel ? int(sample.kernel->lastOffset()) : 0);
      result.correctedSamples[age] = samples.values[age] * projection.residual[age];
      result.samplePower[age] = std::norm(samples.values[age]);
      result.matchedNoncoherentPower += result.samplePower[age] / result.hypothesis.depth;
    }
    if (!std::isfinite(result.matchedNoncoherentPower) || !std::isfinite(std::norm(result.amplitude)))
      throw std::invalid_argument("Trajectory power is nonfinite");
    if (budget) budget->check();
    result.valid = true; return result;
  }
  template<uint32_t Depth>
  const std::complex<double>* fixedPhaseRows() const {
    const auto prepare = [&] {
      std::array<std::complex<double>, 2 * Depth * Depth> coefficients;
      FixedHypothesis hypothesis;
      hypothesis.depth = Depth;
      for (uint32_t phase = 0; phase < 2 * Depth; ++phase) {
        hypothesis.phase = phase;
        for (uint32_t age = 0; age < Depth; ++age)
          coefficients[phase * Depth + age] = fixedResidual(hypothesis, age, 0);
      }
      return coefficients;
    };
    // Function-local initialization is thread safe. Each sign owns a separate
    // immutable table, including when a visitor enters another engine.
    if (config_.phaseDirection < 0) {
      static const auto negative = prepare();
      return negative.data();
    }
    static const auto positive = prepare();
    return positive.data();
  }
  std::complex<double> fixedResidual(const FixedHypothesis& hypothesis, uint32_t age, double residualRate) const {
    const int phaseIndex = !hypothesis.phase ? 0 : hypothesis.phase <= hypothesis.depth ?
      int(hypothesis.phase) - int(hypothesis.depth) - 1 : int(hypothesis.phase) - int(hypothesis.depth);
    auto residual = std::polar(1., config_.phaseDirection * 2 * std::acos(-1.) *
      double(phaseIndex) * age / double(2 * hypothesis.depth));
    if (residualRate != 0) {
      const auto& older = frames_[frames_.size() - 1 - age];
      const double seconds = double(frames_.back().firstSample - older.firstSample) / older.sampleRateHz;
      residual *= std::polar(1., -config_.phaseDirection * std::acos(-1.) * residualRate * seconds * seconds);
    }
    return residual;
  }
  FixedProjection fixedProjectionGeometry(uint32_t row, const FixedHypothesis& hypothesis,
      double residualRate = 0, const FrozenHypothesis* frozen = nullptr,
      const TrajectoryTrial* trajectory = nullptr, FixedFamilyKernelCache* familyCache = nullptr) const {
    FixedProjection result; result.hypothesis = hypothesis;
    result.frozenWeights = frozen ? frozen->spatialWeights_.data() : nullptr;
    result.channels = frames_.back().spatialChannels;
    std::array<const Frame*, 8> history{};
    for (uint32_t age = 0; age < hypothesis.depth; ++age)
      history[age] = &frames_[frames_.size() - 1 - age];
    const auto rotations = phaseRotation(row, hypothesis.depth, history, hypothesis.motion.doppler);
    const bool continuous = (trajectory && !(*trajectory == TrajectoryTrial{})) ||
      (frozen && (hypothesis.phase || frozen->residualRate_ != 0 || frozen->residualFrequencyShift_ != 0));
    const double spacing = continuous ? causalTrajectorySpacing() : 0;
    const double hop = continuous ? double(frozen ? frozen->hop_ : lockedHopSamples_) / history[0]->sampleRateHz : 1;
    const double residualFrequency = trajectory ? trajectory->frequencyCyclesPerHop / hop : 0;
    const double continuousResidualRate = trajectory ? trajectory->curvatureCyclesPerHopSquared / (hop * hop) :
      frozen ? frozen->residualRate_ : 0;
    const double endpoint = frozen ? frozen->endpointDopplerHz_ +
      (dopplerHz(row) - dopplerHz(uint32_t(frozen->cell_ / columns_))) : dopplerHz(row) + residualFrequency;
    const double rate = continuous ? hypothesis.motion.doppler * spacing / hop + continuousResidualRate : 0;
    const double origin = double(config_.localDftPhaseOriginTwiceSamples) /
      (2. * delaySampleRateHz(history[0]->sampleRateHz));
    bool nativeDftValidated = false;
    result.end = int(columns_);
    for (uint32_t age = 0; age < hypothesis.depth; ++age) {
      const int olderRow = int(row) - int(hypothesis.motion.doppler) * int(age);
      if (continuous) {
        const double seconds = double(history[0]->firstSample - history[age]->firstSample) /
          history[age]->sampleRateHz;
        const double shift = endpoint - dopplerHz(row) - continuousResidualRate * seconds;
        const double coordinate = olderRow + shift / spacing;
        const double hz = endpoint - rate * seconds;
        if (!std::isfinite(coordinate) || coordinate < 0 || coordinate > rows_ - 1 ||
            !config_.sourceDomain.allowsDoppler(hz)) { result.end = 0; break; }
        result.rows[age] = uint32_t(std::round(coordinate));
        if (coordinate != std::round(coordinate)) {
          // A cropped/even/legacy axis can still provide an exact integer
          // sample. Only an off-grid read needs the complete producer DFT.
          if (!nativeDftValidated) { (void)causalDopplerSpacing(); nativeDftValidated = true; }
          result.fractionalRows[age] = coordinate;
          result.interpolateDoppler[age] = true;
        }
        const double integral = endpoint * seconds - .5 * rate * seconds * seconds;
        result.samples[age] = rangeSample((config_.interpolateDelay ?
          -config_.delayDriftPerHz * integral / hop : 0.) -
          (trajectory ? trajectory->delayBinsPerHop * age : 0.), -int(hypothesis.motion.delay) * int(age),
          history[age]->sampleRateHz);
        result.phases[age] = std::polar(1., config_.phaseDirection * 2 * std::acos(-1.) *
          (integral + (hz - endpoint) * origin)) * result.samples[age].phase;
        result.residual[age] = {1, 0}; // Frequency and curvature are already in integral.
      } else {
        if (olderRow < 0 || olderRow >= int(rows_) ||
            !config_.sourceDomain.allowsDoppler(dopplerHz(uint32_t(olderRow)))) { result.end = 0; break; }
        result.rows[age] = uint32_t(olderRow);
        result.samples[age] = rangeSample(row, uint32_t(olderRow), hypothesis.motion.delay, age,
          history[age]->sampleRateHz, false, familyCache);
        result.phases[age] = rotations[age] * result.samples[age].phase;
        result.residual[age] = fixedResidual(hypothesis, age, residualRate);
      }
      result.first = std::max(result.first, result.samples[age].first);
      result.end = std::min(result.end, result.samples[age].end);
      if (frozen && result.channels) {
        if (!history[age]->sourcePilot) throw std::invalid_argument("Causal spatial source pilot unavailable");
        result.phases[age] *= history[age]->sourcePilot->correction;
      }
    }
    return result;
  }
  std::shared_ptr<const std::vector<std::complex<double>>> finiteDftKernel(
      double fraction, DftKernelCache* cache) const {
    if (cache) {
      std::lock_guard<std::mutex> lock(cache->mutex);
      for (const auto& item : cache->entries) if (item.first == fraction) return item.second;
    }
    auto weights = std::make_shared<std::vector<std::complex<double>>>(rows_);
    for (uint32_t source = 0; source < rows_; ++source) {
      const double x = double(source) - fraction, angle = std::acos(-1.) * x / rows_;
      (*weights)[source] = std::polar(1., (rows_ - 1) * angle) *
        (std::sin(std::acos(-1.) * x) / (rows_ * std::sin(angle)));
    }
    if (cache) {
      std::lock_guard<std::mutex> lock(cache->mutex);
      for (const auto& item : cache->entries) if (item.first == fraction) return item.second;
      const auto bytes = uint64_t(rows_) * sizeof(std::complex<double>);
      if (cache->bytes + bytes <= (8u << 20)) {
        cache->entries.emplace_back(fraction, weights); cache->bytes += bytes;
      }
    }
    return weights;
  }
  FixedProjection fixedProjection(uint32_t row, const FixedHypothesis& hypothesis,
      double residualRate = 0, const FrozenHypothesis* frozen = nullptr,
      const TrajectoryTrial* trajectory = nullptr, DftKernelCache* cache = nullptr,
      FixedFamilyKernelCache* familyCache = nullptr) const {
    auto result = fixedProjectionGeometry(row, hypothesis, residualRate, frozen, trajectory, familyCache);
    for (uint32_t age = 0; age < hypothesis.depth; ++age) if (result.interpolateDoppler[age]) {
      const double coordinate = result.fractionalRows[age];
      const auto origin = uint32_t(std::floor(coordinate));
      const double fraction = coordinate - origin;
      result.dopplerWeightOrigins[age] = origin;
      uint32_t earlier = 0;
      while (earlier < age && (!result.interpolateDoppler[earlier] ||
          result.fractionalRows[earlier] - result.dopplerWeightOrigins[earlier] != fraction)) ++earlier;
      result.dopplerWeights[age] = earlier < age ? result.dopplerWeights[earlier] :
        finiteDftKernel(fraction, cache);
    }
    return result;
  }
  struct AdaptivePreparation {
    std::array<FixedProjection, adaptiveFrequencyTrials> projections;
    FixedSourceStrip source;
    int column = 0;
  };
  FixedSourceStrip prepareFixedSourceStrip(
      const std::array<FixedProjection, adaptiveFrequencyTrials>& projections, int column) const {
    FixedSourceStrip result; uint64_t bytes = 0;
    for (uint32_t age = 0; age < 8; ++age) {
      int first = int(columns_), end = 0;
      for (const auto& projection : projections) {
        if (!projection.dopplerWeights[age] || column < projection.first || column >= projection.end) continue;
        const auto& sample = projection.samples[age];
        first = std::min(first, column + sample.shift + (sample.kernel ? int(sample.kernel->firstOffset()) : 0));
        end = std::max(end, column + sample.shift + (sample.kernel ? int(sample.kernel->lastOffset()) : 0) + 1);
      }
      const auto width = end - first;
      if (first < 0 || end > int(columns_) || width <= 0 || width > 64 ||
          bytes + uint64_t(rows_) * width * sizeof(std::complex<double>) > (8u << 20)) continue;
      result.first[age] = first; result.end[age] = end;
      bytes += uint64_t(rows_) * width * sizeof(std::complex<double>);
    }
    return result;
  }
  std::vector<FixedSourceGroup> shareFixedSourceStrips(std::vector<AdaptivePreparation>& prepared,
      const EvidenceWorkBudget& budget, AdaptiveTimings* timings) const {
    const auto started = timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::vector<FixedSourceGroup> groups;
    for (const auto& item : prepared) for (uint32_t age = 0; age < 8; ++age) {
      budget.check();
      const auto& source = item.source;
      const auto width = source.end[age] - source.first[age];
      if (!width) continue;
      const auto& projection = item.projections.front();
      auto group = std::find_if(groups.begin(), groups.end(), [&](const auto& candidate) {
        return candidate.age == age && candidate.beam == projection.hypothesis.beam &&
          candidate.channels == projection.channels;
      });
      if (group == groups.end()) {
        groups.push_back({age, projection.hypothesis.beam, projection.channels, {}, {}, {}});
        group = groups.end() - 1;
      }
      for (int column = source.first[age]; column < source.end[age]; ++column) group->columns.push_back(column);
      if (timings) {
        if (!timings->sourceIntervals++) timings->minimumSourceWidth = uint32_t(width);
        timings->minimumSourceWidth = std::min(timings->minimumSourceWidth, uint32_t(width));
        timings->maximumSourceWidth = std::max(timings->maximumSourceWidth, uint32_t(width));
        timings->requestedSourceColumns += uint64_t(width);
      }
    }
    uint64_t scratchBytes = 0, spanBytes = 0;
    for (auto& group : groups) {
      budget.check();
      std::sort(group.columns.begin(), group.columns.end());
      group.columns.erase(std::unique(group.columns.begin(), group.columns.end()), group.columns.end());
      scratchBytes += uint64_t(rows_) * group.columns.size() * sizeof(std::complex<double>);
      if (scratchBytes > (64u << 20)) throw std::invalid_argument("Adaptive source scratch exceeds 64 MiB");
      if (timings) timings->uniqueSourceColumns += group.columns.size();
      size_t members = 0;
      for (const auto& item : prepared)
        if (item.projections.front().hypothesis.beam == group.beam &&
            item.projections.front().channels == group.channels &&
            item.source.first[group.age] != item.source.end[group.age]) ++members;
      // Each member contributes one contiguous interval. A sorted union has
      // no more runs than members; cutting at compact 64-column tile edges
      // adds at most floor((columns-1)/64) runs. Bound all span allocation to
      // 6 KiB across 32 CUTs x eight ages, without changing source scratch.
      group.spans.reserve(members + (group.columns.size() - 1) / 64);
      spanBytes += group.spans.capacity() * sizeof(FixedSourceSpan);
      if (spanBytes > (6u << 10)) throw std::invalid_argument("Adaptive source span metadata exceeds 6 KiB");
      for (uint32_t offset = 0; offset < group.columns.size();) {
        const auto first = uint32_t(group.columns[offset]);
        const auto end = std::min(group.columns.size(), size_t(offset / 64 + 1) * 64);
        uint32_t count = 1;
        while (offset + count < end && group.columns[offset + count] == int(first + count)) ++count;
        group.spans.push_back({first, offset, count});
        if (timings) {
          ++timings->sourceSpans;
          timings->maximumSourceSpan = std::max(timings->maximumSourceSpan, count);
          if (offset + count < group.columns.size() && (offset + count) % 64 == 0 &&
              group.columns[offset + count] == int(first + count)) ++timings->sourceSpanTileSplits;
        }
        offset += count;
      }
      group.targets.reserve(members * adaptiveFrequencyTrials);
      for (auto& item : prepared) {
        auto& source = item.source;
        const auto& projection = item.projections.front();
        if (projection.hypothesis.beam != group.beam || projection.channels != group.channels ||
            source.first[group.age] == source.end[group.age]) continue;
        // Each CUT requested a complete integer interval. Its entries remain
        // contiguous in the sparse sorted union even when other intervals do
        // not touch it, so only one exact offset is needed per CUT/age.
        const auto first = std::lower_bound(group.columns.begin(), group.columns.end(), source.first[group.age]);
        const auto width = source.end[group.age] - source.first[group.age];
        if (first == group.columns.end() || *first != source.first[group.age] ||
            group.columns.end() - first < width || first[width - 1] != source.end[group.age] - 1)
          throw std::logic_error("Adaptive sparse source interval is incomplete");
        for (auto& candidate : item.projections) {
          if (group.age >= candidate.hypothesis.depth || !candidate.dopplerWeights[group.age] ||
              item.column < candidate.first || item.column >= candidate.end) continue;
          const auto& sample = candidate.samples[group.age];
          const int begin = item.column + sample.shift + (sample.kernel ? int(sample.kernel->firstOffset()) : 0);
          const auto taps = sample.kernel ? 2 * RangeMigrationReplay::radius : 1;
          if (begin < source.first[group.age] || begin + int(taps) > source.end[group.age])
            throw std::logic_error("Adaptive streamed source target is incomplete");
          const auto column = first + (begin - source.first[group.age]);
          group.targets.push_back({&candidate, uint32_t(column - group.columns.begin()), {}});
        }
      }
      if (timings) {
        const auto rowBlock = adaptiveSourceRowsPerBlock(group.columns.size());
        timings->streamingSourceBytes = std::max(timings->streamingSourceBytes,
          uint64_t(rowBlock) * group.columns.size() * sizeof(std::complex<double>));
        timings->streamingAccumulatorBytes += group.targets.capacity() * sizeof(FixedSourceTarget);
        timings->sourceRowBlocks += (uint64_t(rows_) + rowBlock - 1) / rowBlock;
        if (!timings->minimumSourceRowBlock) timings->minimumSourceRowBlock = rowBlock;
        timings->minimumSourceRowBlock = std::min(timings->minimumSourceRowBlock, rowBlock);
        timings->maximumSourceRowBlock = std::max(timings->maximumSourceRowBlock, rowBlock);
      }
    }
    // Independent age/beam groups write disjoint projectedSamples elements.
    // Put larger groups first for the executor's dynamic index dispatcher;
    // leave every group's target/channel/tap/row arithmetic order untouched.
    // Sort existing storage, with canonical ties independent of CUT order:
    // no extra work queue, cost array, or source/metadata allocation.
    budget.check();
    std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) {
      const auto aWork = fixedSourceSchedulingWork(a), bWork = fixedSourceSchedulingWork(b);
      return aWork != bWork ? aWork > bWork :
        std::tie(a.age, a.beam, a.channels) < std::tie(b.age, b.beam, b.channels);
    });
    budget.check();
    if (timings) {
      for (size_t index = 0; index < groups.size(); ++index) {
        const auto& group = groups[index];
        timings->sourceSchedule[index] = {fixedSourceSchedulingWork(group), group.age, group.beam, group.channels};
      }
      timings->sourceSpanBytes = spanBytes;
      timings->sourceEquivalentBytes = scratchBytes; timings->sourceGroups = groups.size();
      timings->geometryNs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started).count()), std::memory_order_relaxed);
    }
    return groups;
  }
  void streamFixedSourceGroups(std::vector<FixedSourceGroup>& groups,
      const EvidenceWorkBudget& budget, AdaptiveTimings* timings) const {
    static_assert(adaptiveMaximumReadouts * adaptiveFrequencyTrials * 8 * sizeof(FixedSourceTarget) <= (128u << 10),
      "Adaptive streamed accumulators exceed 128 KiB");
    // One task owns one age/beam and visits source rows in ascending blocks.
    // Every spatial value is consumed by ALL member CUT/frequency operators
    // while its compact block is resident. No full source strip is allocated.
    budget.forEach(groups.size(), [&](size_t index) {
      budget.check();
      auto& group = groups[index];
      // Geometry fixes 16 rows, or eight for a wide union, before any source
      // work. Amortize target/tap setup without exceeding 256 KiB per worker.
      const auto rowBlock = adaptiveSourceRowsPerBlock(group.columns.size());
      const auto age = group.age;
      const auto& frame = frames_[frames_.size() - 1 - age];
      std::vector<std::complex<double>> source(group.columns.size() * rowBlock);
      for (uint32_t firstRow = 0; firstRow < rows_; firstRow += rowBlock) {
        budget.check();
        const auto count = std::min(rowBlock, rows_ - firstRow);
        const auto sourceStarted = timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        for (uint32_t offset = 0; offset < count; ++offset) {
          const auto row = firstRow + offset;
          size_t nextSpan = 0;
          for (size_t begin = 0; begin < group.columns.size(); begin += 64) {
            const auto end = std::min(group.columns.size(), begin + 64);
            const auto firstSpan = nextSpan;
            while (nextSpan < group.spans.size() && group.spans[nextSpan].offset < end) ++nextSpan;
            std::array<std::complex<double>, 64> projected{};
            if (group.channels) for (uint32_t channel = 0; channel < group.channels; ++channel) {
              const auto weight = frame.spatialWeights[uint64_t(group.beam - 1) * group.channels + channel];
              const auto* input = frame.spatialMaps[channel]->data[row].data();
              for (size_t span = firstSpan; span < nextSpan; ++span) {
                const auto& run = group.spans[span];
                const auto* values = input + run.firstColumn;
                auto* output = projected.data() + (run.offset - begin);
                // Same ascending channel products and additions for each
                // cell, now with contiguous reads instead of sparse gathers.
                for (uint32_t column = 0; column < run.count; ++column)
                  output[column] += weight * values[column];
              }
            }
            else for (size_t span = firstSpan; span < nextSpan; ++span) {
              const auto& run = group.spans[span];
              for (uint32_t column = 0; column < run.count; ++column)
                projected[run.offset - begin + column] = frame.directCell(row, run.firstColumn + column, columns_);
            }
            for (size_t column = begin; column < end; ++column)
              source[column * rowBlock + offset] = projected[column - begin];
          }
        }
        const auto samplingStarted = timings ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (timings) timings->sourceNs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
          samplingStarted - sourceStarted).count()), std::memory_order_relaxed);
        for (auto& target : group.targets) {
          const auto& projection = *target.projection;
          const auto& sample = projection.samples[age];
          const auto taps = sample.kernel ? 2 * RangeMigrationReplay::radius : 1;
          std::array<std::complex<double>, adaptiveSourceMaximumRowBlock> ranged{};
          // Tap-major within each block: each source row sees precisely the
          // scalar sampler's tap sequence, including its real/complex branch.
          for (uint32_t tap = 0; tap < taps; ++tap) {
            const auto coefficient = sample.kernel ? sample.kernel->weights()[tap] : std::complex<double>{1, 0};
            const auto* input = source.data() + uint64_t(target.firstColumn + tap) * rowBlock;
            if (coefficient.imag() == 0)
              for (uint32_t offset = 0; offset < count; ++offset) ranged[offset] += input[offset] * coefficient.real();
            else for (uint32_t offset = 0; offset < count; ++offset) ranged[offset] += input[offset] * coefficient;
          }
          const auto& weights = *projection.dopplerWeights[age];
          const auto origin = projection.dopplerWeightOrigins[age];
          for (uint32_t offset = 0; offset < count; ++offset) {
            const auto row = firstRow + offset;
            target.sum += weights[row >= origin ? row - origin : rows_ + row - origin] * ranged[offset];
          }
        }
        if (timings) timings->samplingNs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - samplingStarted).count()), std::memory_order_relaxed);
      }
      budget.check();
      for (const auto& target : group.targets) target.projection->projectedSamples[age] = target.sum;
    }, timings ? &timings->sourceWorkers : nullptr);
  }
  std::complex<double> projectFixedPoint(const FixedProjection& projection, uint32_t age, int column,
      const EvidenceWorkBudget* budget,
      std::vector<std::complex<double>>* pointScratch = nullptr) const {
    const auto& frame = frames_[frames_.size() - 1 - age];
    const auto& sample = projection.samples[age];
    const int first = column + sample.shift + (sample.kernel ? int(sample.kernel->firstOffset()) : 0);
    const uint32_t taps = sample.kernel ? 2 * RangeMigrationReplay::radius : 1;
    std::vector<std::complex<double>> ownedScratch;
    auto& ranged = pointScratch ? *pointScratch : ownedScratch;
    // A CUT task retains capacity across ages/frequencies; scalar callers own
    // their scratch. Keep tap-major accumulation and ascending DFT row order.
    ranged.assign(rows_, {});
    for (uint32_t tap = 0; tap < taps; ++tap) {
      if (budget) budget->check();
      const auto coefficient = sample.kernel ? sample.kernel->weights()[tap] : std::complex<double>{1, 0};
      for (uint32_t row = 0; row < rows_; ++row) {
        std::complex<double> value{};
        if (projection.channels) for (uint32_t channel = 0; channel < projection.channels; ++channel)
          value += (projection.frozenWeights ? projection.frozenWeights[channel] :
            frame.spatialWeights[uint64_t(projection.hypothesis.beam - 1) * projection.channels + channel]) *
            frame.spatialMaps[channel]->data[row][first + tap];
        else value = frame.directCell(row, uint32_t(first + tap), columns_);
        ranged[row] += coefficient.imag() == 0 ? value * coefficient.real() : value * coefficient;
      }
    }
    const auto& weights = *projection.dopplerWeights[age];
    const auto origin = projection.dopplerWeightOrigins[age];
    std::complex<double> result{};
    for (uint32_t row = 0; row < rows_; ++row)
      result += weights[row >= origin ? row - origin : rows_ + row - origin] * ranged[row];
    return result;
  }
  void prepareFixedProfiles(FixedProjection& projection, int first, int end,
      const EvidenceWorkBudget* budget,
      std::vector<std::complex<double>>* pointScratch = nullptr) const {
    first = std::max(first, projection.first); end = std::min(end, projection.end);
    if (first >= end) return;
    // Exact separability, not an interpolation approximation: each range
    // coefficient is independent of Doppler source row. One-point readouts
    // apply those coefficients first, then the complete finite-DFT kernel.
    if (end == first + 1) {
      if (projection.projectedColumn != first) projection.projectedSamples = {};
      projection.projectedColumn = first;
      for (uint32_t age = 0; age < projection.hypothesis.depth; ++age)
        if (projection.dopplerWeights[age] && !projection.projectedSamples[age])
          projection.projectedSamples[age] = projectFixedPoint(projection, age, first, budget, pointScratch);
      return;
    }
    struct Strip { uint32_t age; int first, end; };
    std::vector<Strip> strips;
    for (uint32_t age = 0; age < projection.hypothesis.depth; ++age) {
      if (!projection.dopplerWeights[age]) continue;
      const auto& sample = projection.samples[age];
      const int begin = first + sample.shift + (sample.kernel ? int(sample.kernel->firstOffset()) : 0);
      const int finish = end + sample.shift + (sample.kernel ? int(sample.kernel->lastOffset()) : 0);
      if (begin < 0 || finish > int(columns_) || begin >= finish)
        throw std::invalid_argument("Causal finite-DFT strip lacks raw range support");
      projection.profileFirst[age] = begin;
      projection.profiles[age].resize(size_t(finish - begin));
      for (int column = begin; column < finish; column += 16)
        strips.push_back({age, column, std::min(finish, column + 16)});
    }
    const auto work = [&](size_t index) {
      if (budget) budget->check();
      const auto& strip = strips[index];
      const auto& frame = frames_[frames_.size() - 1 - strip.age];
      const auto& weights = *projection.dopplerWeights[strip.age];
      const auto origin = projection.dopplerWeightOrigins[strip.age];
      // Tile columns inside the native row, so adjacent CUTs consume each
      // source cache line together. Each column still sums rows in exactly
      // the scalar order; this does not change floating-point reduction math.
      std::array<std::complex<double>, 16> values{};
      for (uint32_t row = 0; row < rows_; ++row) {
        const auto weight = weights[row >= origin ? row - origin : rows_ + row - origin];
        for (int column = strip.first; column < strip.end; ++column) {
          std::complex<double> spatial{};
          if (projection.channels) for (uint32_t channel = 0; channel < projection.channels; ++channel)
            spatial += (projection.frozenWeights ? projection.frozenWeights[channel] :
              frame.spatialWeights[uint64_t(projection.hypothesis.beam - 1) * projection.channels + channel]) *
              frame.spatialMaps[channel]->data[row][column];
          else spatial = frame.directCell(row, uint32_t(column), columns_);
          values[size_t(column - strip.first)] += weight * spatial;
        }
      }
      for (int column = strip.first; column < strip.end; ++column)
        projection.profiles[strip.age][size_t(column - projection.profileFirst[strip.age])] = values[size_t(column - strip.first)];
    };
    if (budget) budget->forEach(strips.size(), work);
    else parallelRows(uint32_t(strips.size()), work);
  }
  // Each lane is an independent output column. Preserve ascending taps and
  // the original complex multiply, then add, for every column separately.
#if defined(__x86_64__) && defined(__ELF__) && defined(__GNUC__) && !defined(__clang__) && !defined(__FMA__)
  __attribute__((target_clones("avx2", "default")))
#endif
  static void familyStripFir(const std::complex<double>* input,
      const RangeMigrationReplay::ProfileKernel& kernel, uint32_t width, std::complex<double>* accumulated) {
    for (size_t tap = 0; tap < kernel.weights().size(); ++tap) {
      const auto weight = kernel.weights()[tap];
      for (uint32_t index = 0; index < width; ++index) {
#if defined(__x86_64__) && defined(__ELF__) && defined(__GNUC__) && !defined(__clang__) && !defined(__FMA__)
        const auto x = input[tap + index];
        const double real = x.real() * weight.real() - x.imag() * weight.imag();
        const double imaginary = x.real() * weight.imag() + x.imag() * weight.real();
        accumulated[index] += std::complex<double>(real, imaginary);
#else
        accumulated[index] += input[tap + index] * weight;
#endif
      }
    }
  }
  void fixedSpatialStrip(const FixedProjection& projection, int first, int end,
      std::array<FixedSamples, 32>& samples) const {
    const int begin = std::max(first, projection.first);
    const int limit = std::min(end, projection.end);
    if (limit <= begin) return;
    const uint32_t width = uint32_t(limit - begin);
    const auto& h = projection.hypothesis;
    for (uint32_t age = 0; age < h.depth; ++age) {
      const auto& frame = frames_[frames_.size() - 1 - age];
      const auto& sample = projection.samples[age];
      std::array<std::complex<double>, 32> spatial{};
      for (uint32_t channel = 0; channel < projection.channels; ++channel) {
        const auto& source = frame.spatialMaps[channel]->data[projection.rows[age]];
        const auto weight = frame.spatialWeights[uint64_t(h.beam - 1) * projection.channels + channel];
        const int64_t base = int64_t(begin) + sample.shift;
        if (sample.kernel) {
          const auto& kernel = *sample.kernel;
          const int64_t start = base + kernel.firstOffset();
          const int64_t last = int64_t(width) - 1 + base + kernel.lastOffset();
          if (!columns_ || source.size() % columns_ || source.size() < columns_ || start < 0 || last >= columns_)
            throw std::invalid_argument("Complex coordinate lacks interpolation support");
          for (int64_t index = start; index <= last; ++index)
            if (!std::isfinite(source[index].real()) || !std::isfinite(source[index].imag()))
              throw std::invalid_argument("Complex interpolation input is not finite");
          std::array<std::complex<double>, 32> ranged{};
          familyStripFir(source.data() + start, kernel, width, ranged.data());
          for (uint32_t i = 0; i < width; ++i) {
            if (!std::isfinite(ranged[i].real()) || !std::isfinite(ranged[i].imag()))
              throw std::invalid_argument("Complex interpolation result is not finite");
            spatial[i] += weight * ranged[i];
          }
        } else {
          for (uint32_t i = 0; i < width; ++i) spatial[i] += weight * source[base + i];
        }
      }
      for (uint32_t i = 0; i < width; ++i) {
        auto& point = samples[begin - first + i];
        const auto value = spatial[i] * projection.phases[age];
        if (!std::isfinite(value.real()) || !std::isfinite(value.imag()))
          throw std::invalid_argument("Fixed coherent projection sample is nonfinite");
        point.values[age] = value;
        point.scale = std::max(point.scale, std::max(std::abs(value.real()), std::abs(value.imag())));
      }
    }
  }
  bool fixedProjectionSamples(const FixedProjection& projection, int column, FixedSamples& samples, double* rawPower = nullptr) const {
    if (column < projection.first || column >= projection.end) return false;
    const auto& hypothesis = projection.hypothesis;
    for (uint32_t age = 0; age < hypothesis.depth; ++age) {
      const auto& frame = frames_[frames_.size() - 1 - age];
      std::complex<double> value{}, raw{}; bool hasRaw = false;
      if (projection.projectedSamples[age] && projection.projectedColumn == column)
        value = *projection.projectedSamples[age];
      else if (projection.dopplerWeights[age]) {
        const auto& profile = projection.profiles[age];
        const auto& sample = projection.samples[age];
        const int source = column + sample.shift - projection.profileFirst[age];
        if (source < 0 || source >= int(profile.size()))
          throw std::invalid_argument("Causal finite-DFT strip was not prepared");
        value = sample.kernel ? RangeMigrationReplay::sampleProfile(profile, uint32_t(profile.size()),
          0, uint32_t(source), *sample.kernel) : profile[size_t(source)];
      } else if (projection.channels) for (uint32_t channel = 0; channel < projection.channels; ++channel)
        value += (projection.frozenWeights ? projection.frozenWeights[channel] :
          frame.spatialWeights[uint64_t(hypothesis.beam - 1) * projection.channels + channel]) *
          sampleRange(frame.spatialMaps[channel]->data[projection.rows[age]], 0, column, projection.samples[age]);
      else if (frame.mapOwner) {
        const auto& row = frame.mapOwner->data[projection.rows[age]];
        if (rawPower && !projection.samples[age].kernel) { raw = row[uint32_t(column + projection.samples[age].shift)]; hasRaw = true; }
        value = sampleRange(row, 0, column, projection.samples[age], frame.sourcePilot ? &frame.sourcePilot->correction : nullptr);
      } else value = sampleRange(frame.cells, projection.rows[age], column, projection.samples[age]);
      if (rawPower) rawPower[age] = std::norm(hasRaw ? raw : value);
      samples.values[age] = value * projection.phases[age];
      if (!std::isfinite(samples.values[age].real()) || !std::isfinite(samples.values[age].imag()))
        throw std::invalid_argument("Fixed coherent projection sample is nonfinite");
      samples.scale = std::max(samples.scale, std::max(std::abs(samples.values[age].real()), std::abs(samples.values[age].imag())));
    }
    return true;
  }
  template<bool AlreadyNormalized>
  std::complex<double> fixedSampleSum(uint32_t depth, const std::complex<double>* residual, const FixedSamples& samples,
      double* coherence = nullptr) const {
    const auto& values = samples.values; const double scale = samples.scale;
    const auto normalizedValue = [&](uint32_t age) {
      if constexpr (AlreadyNormalized) return values[age];
      else return values[age] / scale;
    };
    std::complex<double> sum{};
    if (scale > 0) for (uint32_t age = 0; age < depth; ++age)
      sum += normalizedValue(age) * residual[age];
    const auto output = sum / std::sqrt(double(depth)) * scale;
    if (!std::isfinite(std::norm(output))) throw std::invalid_argument("Fixed coherent projection power is nonfinite");
    if (coherence && scale > 0) {
      double energy = 0;
      for (uint32_t age = 0; age < depth; ++age) energy += std::norm(normalizedValue(age));
      // Scale-free |sum(z)|^2 / (L sum(|z|^2)), using this exact fixed
      // beam/path's source amplitudes, never a maximum-map denominator.
      *coherence = std::min(1., std::norm(sum) / (depth * energy));
    }
    return output;
  }
  std::complex<double> fixedProjectionSum(const FixedProjection& projection, const FixedSamples& samples,
      double* coherence = nullptr) const {
    return fixedSampleSum<false>(projection.hypothesis.depth, projection.residual.data(), samples, coherence);
  }
  bool fixedProjectionValue(const FixedProjection& projection, int column, std::complex<double>& output,
      double* coherence = nullptr) const {
    FixedSamples samples;
    if (!fixedProjectionSamples(projection, column, samples)) return false;
    output = fixedProjectionSum(projection, samples, coherence); return true;
  }

public:

  // Compatibility entry point for bounded unit tools which declare an
  // explicit fixed hop. Production replay must provide capture lineage above.
  std::array<Bank, 3> process(const Map<std::complex<double>>& map, uint64_t epoch,
    uint64_t sequence)
  {
    if (!(config_.cpiHopSeconds > 0))
      throw std::invalid_argument("Coherent temporal evidence needs frame lineage time");
    constexpr uint32_t compatibilityRate = 1000000000;
    return process(map, epoch, sequence, uint64_t(std::llround(
      config_.cpiHopSeconds * double(sequence) * compatibilityRate)),
      compatibilityRate);
  }

private:
  friend struct CoherentReductionTestAccess;
  // Shared by source seals and reset generations; never use addresses or
  // capture sequence alone (replay seeks and conditioning changes can reuse it).
  static uint64_t nextProjectionSourceToken() {
    static std::atomic<uint64_t> next{1}; auto value = next.load(std::memory_order_relaxed);
    for (;;) {
      if (value == UINT64_MAX) throw std::overflow_error("Coherent source seal space exhausted");
      if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed)) return value;
    }
  }
  struct Frame { uint64_t epoch, sequence, firstSample, endSample; uint32_t sampleRateHz;
    bool residentGeometry=false,deviceSpatial=false;
    matched_cfar::FrameStamp residentStamp{};
    std::vector<std::complex<double>> cells; std::vector<uint32_t> beams;
    std::vector<std::complex<double>> spatialWeights;
    std::vector<std::shared_ptr<Map<std::complex<double>>>> spatialMaps;
    mutable std::optional<caf_ring_trial::Digest> nativeCafAuditDigest;
    std::optional<caf_ring_trial::imported::Proof> importedCaf;
    uint32_t spatialChannels = 0, spatialBeams = 0;
    std::optional<SourcePilot> sourcePilot;
    // Only causal direct histories retain a native owner; dense replay keeps
    // its existing contiguous representation and complete search unchanged.
    std::shared_ptr<const Map<std::complex<double>>> mapOwner;
    uint64_t projectionSourceGeneration = 0;
    mutable std::array<uint32_t, 3> projectionSourceRows{};
    mutable std::array<uint64_t, 3> projectionSourceSeals{};
    uint64_t projectionSourceSeal(uint32_t rows) const {
      for (size_t i = 0; i < projectionSourceRows.size(); ++i)
        if (projectionSourceRows[i] == rows) return projectionSourceSeals[i];
      for (size_t i = 0; i < projectionSourceRows.size(); ++i) if (!projectionSourceSeals[i]) {
        projectionSourceRows[i] = rows; projectionSourceSeals[i] = nextProjectionSourceToken();
        return projectionSourceSeals[i];
      }
      return 0; // Unexpected fourth geometry: retain the uncached numerical path.
    }

    std::complex<double> directCell(uint32_t row, uint32_t column, uint32_t columns) const {
      if (!mapOwner) return cells[uint64_t(row) * columns + column];
      const auto value = mapOwner->data[row][column];
      return sourcePilot ? value * sourcePilot->correction : value;
    }
  };

  void validateHistoryGeometry(uint32_t rows,uint32_t columns,const std::deque<int>& delay,
      const std::deque<double>& doppler,uint64_t epoch,uint64_t sequence,uint64_t first,uint32_t rate) const {
    if(!rows || !columns || (delay.size()!=2 && delay.size()!=columns) ||
        std::any_of(doppler.begin(),doppler.end(),[](double hz){return !std::isfinite(hz);}) ||
        (doppler.size()!=2 && doppler.size()!=rows) ||
        (!frames_.empty() && (rows!=rows_ || columns!=columns_ || delay!=delay_ || doppler!=doppler_ ||
         epoch!=frames_.back().epoch || sequence<=frames_.back().sequence || sequence!=frames_.back().sequence+1 ||
         rate!=frames_.back().sampleRateHz || first<=frames_.back().firstSample ||
         !validHop(first-frames_.back().firstSample,rate))))
      throw std::invalid_argument("Coherent temporal evidence lineage changed");
    if(!rate) throw std::invalid_argument("Coherent temporal evidence sample rate invalid");
    config_.sourceDomain.validate(delay,doppler,rows,columns);
    if(std::abs(config_.heterodyneCenterHz)>.5*delaySampleRateHz(rate))
      throw std::invalid_argument("Coherent range phase center exceeds Nyquist");
  }
  void commitHistoryFrame(Frame frame,uint32_t rows,uint32_t columns,const std::deque<int>& delay,
      const std::deque<double>& doppler) {
    const uint64_t hop=frames_.empty()?0:frame.firstSample-frames_.back().firstSample;
    rows_=rows; columns_=columns; delay_=delay; doppler_=doppler;
    const auto conditioning=frame.sourcePilot ? frame.sourcePilot->identity : std::string{};
    if(conditioning!=projectionSourceConditioning_) {
      projectionSourceGeneration_=nextProjectionSourceToken(); projectionSourceConditioning_=conditioning;
    }
    frame.projectionSourceGeneration=projectionSourceGeneration_;
    frames_.push_back(std::move(frame));
    if(frames_.size()==1) validateFixedAxes();
    if(!lockedHopSamples_) lockedHopSamples_=hop;
    while(frames_.size()>config_.maximumCpis) frames_.pop_front();
  }
  bool validHop(uint64_t hop, uint32_t sampleRateHz) const
  {
    if (!hop || !sampleRateHz) return false;
    if (!lockedHopSamples_)
    {
      if (config_.cpiHopSeconds > 0)
      {
        const double expected = config_.cpiHopSeconds * sampleRateHz;
        if (!std::isfinite(expected) || expected < 1 ||
            std::abs(expected - std::round(expected)) > 1e-9)
          return false;
        // llround has a signed return type; very large explicit contracts
        // must fail closed before conversion rather than overflow that type.
        if (expected >= double(std::numeric_limits<int64_t>::max()))
          return false;
        return hop == uint64_t(std::llround(expected));
      }
      return true;
    }
    return hop == lockedHopSamples_;
  }

  std::unique_ptr<Map<std::complex<double>>> makeMap() const
  {
    auto result = std::make_unique<Map<std::complex<double>>>(rows_, columns_);
    for (auto& row : result->data) std::fill(row.begin(), row.end(), std::complex<double>{});
    result->delay = delay_; result->doppler = doppler_; return result;
  }

  double dopplerHz(uint32_t row) const
  {
    if (doppler_.size() == rows_) return doppler_[row];
    if (rows_ == 1) return doppler_.front();
    return doppler_.front() + (doppler_.back() - doppler_.front()) *
      double(row) / double(rows_ - 1);
  }

  EvidenceLineage lineage(uint32_t depth, int delay, int doppler) const
  {
    EvidenceLineage result; result.epoch = frames_.back().epoch;
    result.newestSequence = frames_.back().sequence; result.depth = uint8_t(depth);
    result.delayMotion = int8_t(delay); result.dopplerMotion = int8_t(doppler);
    for (uint32_t age = 0; age < depth; ++age)
    {
      const auto& frame = frames_[frames_.size() - 1 - age];
      result.sequences[age] = frame.sequence;
      result.firstSamples[age] = frame.firstSample;
      result.endSamples[age] = frame.endSample;
    }
    return result;
  }

  using Rotations = std::vector<std::array<std::complex<double>, 8>>;
  static constexpr uint32_t tile = 128;
  // Same FFTW backend as canonical Ambiguity. One bounded batch per path/tile,
  // cached per immutable depth; no cell-level allocation or phase fitting.
  struct PhaseTransform {
    std::vector<std::complex<double>> values;
    fftw_plan plan = nullptr;
    static std::mutex& plannerMutex() { static std::mutex mutex; return mutex; }
    PhaseTransform(uint32_t depth, int direction) : values(2 * depth * tile) {
      const int length = int(2 * depth);
      auto* data = reinterpret_cast<fftw_complex*>(values.data());
      std::lock_guard<std::mutex> lock(plannerMutex());
      plan = fftw_plan_many_dft(1, &length, int(tile), data, nullptr, int(tile), 1,
        data, nullptr, int(tile), 1, direction > 0 ? FFTW_BACKWARD : FFTW_FORWARD,
        FFTW_ESTIMATE);
      if (!plan) throw std::runtime_error("Coherent slow-time FFT planning failed");
    }
    ~PhaseTransform() { std::lock_guard<std::mutex> lock(plannerMutex()); if (plan) fftw_destroy_plan(plan); }
    PhaseTransform(const PhaseTransform&) = delete;
    PhaseTransform& operator=(const PhaseTransform&) = delete;
  };
  struct Path {
    int dr = 0, dc = 0, first = 0, last = 0;
    std::array<int, 8> shifts{};
    std::array<const std::complex<double>*, 8> values{};
    std::array<const uint32_t*, 8> beams{};
    std::array<std::complex<double>, 8> rangePhase{};
    double noiseGain = 1;
  };
  struct RowPaths {
    std::vector<Path> paths;
    std::vector<std::vector<std::complex<double>>> samples;
  };
  struct PreparedMotion {
    std::array<const std::complex<double>*, 8> values{};
    std::array<int, 8> first{}, last{}, shift{};
    std::array<double, 8> gain{};
    std::array<std::complex<double>, 8> phase{};
  };
  struct DirectProfile {
    const std::vector<std::complex<double>>* source = nullptr;
    const std::complex<double>* correction = nullptr;
    uint32_t sourceRow = 0;
    int first = 0, end = 0;
    std::optional<RangeMigrationReplay::ProfileKernel> kernel;

    const std::complex<double>* native(uint32_t columns) const {
      return source->data() + uint64_t(sourceRow) * columns;
    }
    void materialize(uint32_t columns, std::complex<double>* output) const {
      const auto* raw = native(columns);
      if (!kernel && !correction) { std::copy_n(raw, columns, output); return; }
      for (int column = first; column < end; ++column)
        output[column] = kernel ? RangeMigrationReplay::sampleProfile(*source, columns,
          sourceRow, uint32_t(column), *kernel, correction) : raw[column] * *correction;
    }
  };
  struct PreparedRow {
    std::vector<PreparedMotion> motion;
    std::vector<DirectProfile> deferred;
    std::vector<std::vector<std::complex<double>>> samples;
    std::array<uint64_t, 8> profiles{}, interpolated{};
  };
  static void accountPreparation(Bank& bank, const PreparedRow& row, bool reused) {
    for (uint32_t age = 0; age < bank.depth; ++age) {
      (reused ? bank.fractionalReusedProfiles : bank.fractionalPreparationProfiles) += row.profiles[age];
      (reused ? bank.fractionalReusedSamples : bank.fractionalPreparationSamples) += row.interpolated[age];
    }
  }
  PreparedRow prepareRow(uint32_t row, uint32_t depth,
    const std::array<const Frame*, 8>& history, const EvidenceWorkBudget* budget,
    bool deferInterpolation = false) const
  {
    PreparedRow result;
    result.motion.resize(2 * config_.dopplerMotionBins + 1);
    if (deferInterpolation) result.deferred.resize(result.motion.size() * depth);
    else result.samples.reserve(result.motion.size() * depth);
    for (int dr = -int(config_.dopplerMotionBins); dr <= int(config_.dopplerMotionBins); ++dr) {
      auto& motion = result.motion[dr + int(config_.dopplerMotionBins)];
      auto& values = motion.values; auto& first = motion.first; auto& last = motion.last;
      for (uint32_t age = 0; age < depth; ++age) {
        if (budget) budget->check();
        const int older = int(row) - dr * int(age);
        if (older < 0 || older >= int(rows_)) break;
        if (!config_.sourceDomain.allowsDoppler(dopplerHz(uint32_t(older)))) break;
        const auto sampling = rangeSample(row, uint32_t(older), 0, age, history[age]->sampleRateHz);
        const auto& frame = *history[age];
        const auto& source = frame.mapOwner ? frame.mapOwner->data[uint32_t(older)] : frame.cells;
        const uint32_t sourceRow = frame.mapOwner ? 0 : uint32_t(older);
        const auto* correction = frame.mapOwner && frame.sourcePilot ? &frame.sourcePilot->correction : nullptr;
        values[age] = source.data() + uint64_t(sourceRow) * columns_;
        first[age] = sampling.first; last[age] = sampling.end;
        motion.shift[age] = sampling.shift; motion.gain[age] = sampling.noiseGain;
        motion.phase[age] = sampling.phase;
        if (deferInterpolation || sampling.kernel || correction) {
          DirectProfile profile{&source, correction, sourceRow, sampling.first + sampling.shift,
            sampling.end + sampling.shift, sampling.kernel};
          if (deferInterpolation)
            result.deferred[uint64_t(dr + int(config_.dopplerMotionBins)) * depth + age] = std::move(profile);
          else {
            auto& samples = result.samples.emplace_back(columns_);
            profile.materialize(columns_, samples.data());
            values[age] = samples.data();
          }
        }
        if (sampling.kernel) {
          ++result.profiles[age];
          result.interpolated[age] += uint64_t(std::max(0, last[age] - first[age]));
        }
      }
    }
    return result;
  }
  std::vector<Path> rowPaths(uint32_t row, uint32_t depth,
      const std::array<const Frame*, 8>& history, const PreparedRow& prepared) const {
    std::vector<Path> paths;
    paths.reserve((2 * config_.dopplerMotionBins + 1) * (2 * config_.delayMotionBins + 1));
    for (int dr = -int(config_.dopplerMotionBins); dr <= int(config_.dopplerMotionBins); ++dr) {
      const auto& motion = prepared.motion[dr + int(config_.dopplerMotionBins)];
      const auto& values = motion.values; const auto& first = motion.first; const auto& last = motion.last;
      const auto& gain = motion.gain;
      for (int dc = -int(config_.delayMotionBins); dc <= int(config_.delayMotionBins); ++dc) {
        Path path; path.dr = dr; path.dc = dc; path.last = int(columns_); path.noiseGain = 0;
        for (uint32_t age = 0; age < depth; ++age) {
          const int older = int(row) - dr * int(age);
          if (older < 0 || older >= int(rows_) || !values[age]) { path.last = 0; break; }
          const int residual = -dc * int(age);
          path.first = std::max(path.first, first[age] - residual);
          path.last = std::min(path.last, last[age] - residual);
          path.shifts[age] = motion.shift[age] + residual;
          path.values[age] = values[age]; path.noiseGain += gain[age] / depth;
          // CAF range translation has the same heterodyne phase whether its
          // delay path is sampled fractionally or at an exact integer bin.
          path.rangePhase[age] = motion.phase[age] * std::polar(1., -2 * std::acos(-1.) * config_.heterodyneCenterHz *
            residual / delaySampleRateHz(history[age]->sampleRateHz));
          if (config_.beamCount) path.beams[age] = history[age]->beams.data() + uint64_t(older) * columns_;
        }
        if (path.first < path.last) paths.push_back(path);
      }
    }
    return paths;
  }
  RowPaths rowPaths(uint32_t row, uint32_t depth,
      const std::array<const Frame*, 8>& history, const EvidenceWorkBudget* budget) const {
    auto prepared = prepareRow(row, depth, history, budget);
    auto paths = rowPaths(row, depth, history, prepared);
    return {std::move(paths), std::move(prepared.samples)};
  }
  uint32_t delaySampleRateHz(uint32_t captureRate) const {
    return config_.delaySampleRateHz ? config_.delaySampleRateHz : captureRate;
  }
  double phaseOffsetHz(uint32_t trial, uint32_t depth) const {
    if (!trial) return 0;
    const int index = trial <= depth ? int(trial) - int(depth) - 1 : int(trial) - int(depth);
    return double(index) * frames_.back().sampleRateHz / (double(2 * depth) * double(lockedHopSamples_));
  }
  template <class Work> static void parallelRows(uint32_t rows, Work work,
      std::size_t* admittedWorkers = nullptr) {
    const uint32_t hardware = std::max(1u, std::thread::hardware_concurrency());
    const uint32_t workers = std::min({rows, hardware, 16u});
    if (admittedWorkers) *admittedWorkers = rows ? ((workers <= 1 || rows < 8) ? 1 : workers) : 0;
    if (workers <= 1 || rows < 8) {
      for (uint32_t row = 0; row < rows; ++row) work(row);
      return;
    }
    std::atomic<uint32_t> next{0};
    std::atomic<bool> failed{false};
    std::exception_ptr failure;
    std::mutex failureMutex;
    const auto run = [&] {
      try {
        while (!failed.load(std::memory_order_relaxed)) {
          const uint32_t row = next.fetch_add(1, std::memory_order_relaxed);
          if (row >= rows) break;
          work(row);
        }
      } catch (...) {
        failed.store(true, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(failureMutex);
        if (!failure) failure = std::current_exception();
      }
    };
    std::vector<std::thread> threads;
    threads.reserve(workers - 1);
    for (uint32_t worker = 1; worker < workers; ++worker) threads.emplace_back(run);
    run();
    for (auto& thread : threads) thread.join();
    if (failure) std::rethrow_exception(failure);
  }
  std::array<std::complex<double>, 8> phaseRotation(uint32_t row, uint32_t depth,
    const std::array<const Frame*, 8>& history, int dr) const
  {
    constexpr double pi = 3.14159265358979323846;
    std::array<std::complex<double>, 8> result{};
    double cycles = 0;
    for (uint32_t age = 0; age < depth; ++age) {
      const int older = int(row) - dr * int(age);
      if (older < 0 || older >= int(rows_)) break;
      if (age) cycles += .5 * (dopplerHz(uint32_t(older + dr)) + dopplerHz(uint32_t(older))) *
        double(history[age - 1]->firstSample - history[age]->firstSample) / history[age]->sampleRateHz;
      // Keep the newest raw CAF gauge.  Every older row is translated from
      // the producer's uncentred DFT origin to that same centre-referenced
      // gauge.  A constant-row path is therefore bit-for-bit unchanged.
      // Origin samples belong to processed IQ, independently of the capture
      // sample clock used above for exact inter-CPI hops.
      const double originCycles = (dopplerHz(uint32_t(older)) - dopplerHz(row)) *
        double(config_.localDftPhaseOriginTwiceSamples) /
        (2. * delaySampleRateHz(history[age]->sampleRateHz));
      result[age] = std::polar(1., config_.phaseDirection * 2 * pi *
        (cycles + originCycles));
    }
    return result;
  }
  Rotations phaseRotations(uint32_t row, uint32_t depth,
    const std::array<const Frame*, 8>& history) const {
    Rotations result(2 * config_.dopplerMotionBins + 1);
    for (int dr = -int(config_.dopplerMotionBins); dr <= int(config_.dopplerMotionBins); ++dr)
      result[dr + int(config_.dopplerMotionBins)] = phaseRotation(row, depth, history, dr);
    return result;
  }

  template<class Supports>
  std::optional<EvidenceMotion> supportedGuideMotion(const TemporalEvidence::BankResult& guide,
      uint64_t cell, const TemporalEvidence* owner, const EvidenceLineage& window,
      Supports&& supports) const {
    const auto motion = guide.motion[cell];
    if (supports(motion)) return motion;
    return owner ? owner->supportedMotion(cell, window, std::forward<Supports>(supports)) : std::nullopt;
  }

  void reduceSpatialGuidedDirect(std::array<Bank, 3>& banks,
      const TemporalEvidence::Result& guide, const SpatialInput* spatial, const EvidenceWorkBudget* budget)
  {
    const uint64_t cells = uint64_t(rows_) * columns_;
    const int firstSourceColumn = config_.sourceDomain.firstColumn(delay_);
    const auto& newest = frames_.back();
    if (!newest.spatialChannels || !newest.spatialBeams || newest.beams.size() != cells) return;
    for (size_t index = 0; index < banks.size(); ++index) {
      auto& bank = banks[index];
      if (!bank.ready || bank.gpuReductionExecuted || index + 1 >= guide.banks.size()) continue;
      const auto& motionBank = guide.banks[index + 1];
      if (!motionBank.ready || motionBank.motion.size() != cells ||
          (!motionBank.validCells.empty() && motionBank.validCells.size() != cells)) continue;
      std::array<const Frame*, 8> history{}; bool compatible = true;
      for (uint32_t age = 0; age < bank.depth; ++age) {
        history[age] = &frames_[frames_.size() - 1 - age];
        compatible &= history[age]->spatialChannels == newest.spatialChannels &&
          history[age]->spatialBeams == newest.spatialBeams &&
          history[age]->spatialMaps.size() == newest.spatialChannels &&
          history[age]->spatialWeights.size() == uint64_t(newest.spatialChannels) * newest.spatialBeams;
      }
      if (!compatible) { bank.reductionFailure = "history_incompatible"; continue; }
      std::array<std::array<std::complex<double>, 8>, 16> residualPhase{};
      std::array<double, 16> residualOffsetHz{};
      for (uint32_t trial = 0; trial < bank.phaseTrials; ++trial) {
        const int phaseIndex = !trial ? 0 : trial <= bank.depth ?
          int(trial) - int(bank.depth) - 1 : int(trial) - int(bank.depth);
        residualOffsetHz[trial] = phaseOffsetHz(trial, bank.depth);
        for (uint32_t age = 0; age < bank.depth; ++age)
          residualPhase[trial][age] = std::polar(1., config_.phaseDirection * 2 * std::acos(-1.) *
            double(phaseIndex) * age / double(2 * bank.depth));
      }
      const auto started = std::chrono::steady_clock::now();
      std::atomic<uint64_t> supported{0}, reselected{0};
      const auto rowWork = [&](size_t rowValue) {
        const uint32_t row = uint32_t(rowValue);
        if (!config_.sourceDomain.allowsDoppler(dopplerHz(row))) return;
        uint64_t rowSupported = 0, rowReselected = 0;
        const auto rotations = phaseRotations(row, bank.depth, history);
        struct PreparedMotion {
          bool valid = false;
          std::array<uint32_t, 8> sourceRow{};
          std::array<RangeSample, 8> sample{};
          std::array<std::complex<double>, 8> phase{};
          double noiseGain = 0;
        };
        const uint32_t delayWidth = 2 * config_.delayMotionBins + 1;
        std::vector<PreparedMotion> prepared(delayWidth * (2 * config_.dopplerMotionBins + 1));
        for (int doppler = -int(config_.dopplerMotionBins); doppler <= int(config_.dopplerMotionBins); ++doppler) {
          std::array<RangeSample, 8> base{};
          for (uint32_t age = 0; age < bank.depth; ++age) {
            const int source = int(row) - doppler * int(age);
            if (source >= 0 && source < int(rows_))
              base[age] = rangeSample(row, uint32_t(source), 0, age, history[age]->sampleRateHz);
          }
          for (int delay = -int(config_.delayMotionBins); delay <= int(config_.delayMotionBins); ++delay) {
            auto& path = prepared[uint32_t(doppler + int(config_.dopplerMotionBins)) * delayWidth +
              uint32_t(delay + int(config_.delayMotionBins))];
            path.valid = true;
            for (uint32_t age = 0; age < bank.depth; ++age) {
              const int olderRow = int(row) - doppler * int(age);
              if (olderRow < 0 || olderRow >= int(rows_) ||
                  !config_.sourceDomain.allowsDoppler(dopplerHz(uint32_t(olderRow)))) {
                path.valid = false; break;
              }
              path.sourceRow[age] = uint32_t(olderRow);
              path.sample[age] = translateRangeSample(base[age], -delay * int(age), history[age]->sampleRateHz);
              path.noiseGain += path.sample[age].noiseGain / bank.depth;
              path.phase[age] = rotations[doppler + int(config_.dopplerMotionBins)][age] *
                path.sample[age].phase;
            }
          }
        }
        for (uint32_t column = uint32_t(firstSourceColumn); column < columns_; ++column) {
          const uint64_t cell = uint64_t(row) * columns_ + column;
          if (!motionBank.validCells.empty() && !motionBank.validCells[cell]) continue;
          const uint32_t beam = newest.beams[cell];
          if (!beam || beam > newest.spatialBeams) continue;
          const auto supports = [&](EvidenceMotion motion) {
            if (std::abs(int(motion.delay)) > int(config_.delayMotionBins) ||
                std::abs(int(motion.doppler)) > int(config_.dopplerMotionBins)) return false;
            const auto& path = prepared[uint32_t(int(motion.doppler) + int(config_.dopplerMotionBins)) *
              delayWidth + uint32_t(int(motion.delay) + int(config_.delayMotionBins))];
            if (!path.valid) return false;
            for (uint32_t age = 0; age < bank.depth; ++age)
              if (int(column) < path.sample[age].first || int(column) >= path.sample[age].end) return false;
            return true;
          };
          const auto selected = supportedGuideMotion(motionBank, cell, spatial->motionGuideOwner,
            bank.window, supports);
          if (!selected) continue;
          const auto motion = *selected;
          rowReselected += motion.delay != motionBank.motion[cell].delay ||
            motion.doppler != motionBank.motion[cell].doppler;
          const auto& path = prepared[uint32_t(int(motion.doppler) + int(config_.dopplerMotionBins)) * delayWidth +
            uint32_t(int(motion.delay) + int(config_.delayMotionBins))];
          std::array<std::complex<double>, 8> values{}, normalized{}; double scale = 0;
          for (uint32_t age = 0; age < bank.depth; ++age) {
            for (uint32_t channel = 0; channel < newest.spatialChannels; ++channel)
              values[age] += history[age]->spatialWeights[
                uint64_t(beam - 1) * newest.spatialChannels + channel] *
                sampleRange(history[age]->spatialMaps[channel]->data[path.sourceRow[age]], 0,
                  int(column), path.sample[age]);
            values[age] *= path.phase[age];
            scale = std::max(scale, std::max(std::abs(values[age].real()), std::abs(values[age].imag())));
          }
          if (!(scale > 0) || !std::isfinite(scale)) continue;
          double power = 0;
          for (uint32_t age = 0; age < bank.depth; ++age) {
            normalized[age] = values[age] / scale;
            power += std::norm(normalized[age]);
          }
          if (!(power > 0)) continue;
          double bestPower = -1, bestCoherence = 0, bestOffset = 0;
          std::complex<double> bestSum{};
          for (uint32_t trial = 0; trial < bank.phaseTrials; ++trial) {
            std::complex<double> sum{};
            for (uint32_t age = 0; age < bank.depth; ++age)
              sum += normalized[age] * residualPhase[trial][age];
            const double sumPower = std::norm(sum);
            const double coherence = sumPower / (bank.depth * power);
            if (!std::isfinite(coherence) || coherence < config_.minimumCoherence ||
                coherence > 1 + 1e-9 || sumPower <= bestPower) continue;
            bestPower = sumPower; bestCoherence = coherence; bestSum = sum;
            bestOffset = residualOffsetHz[trial];
          }
          if (bestPower < 0) continue;
          bank.map->data[row][column] = bestSum / std::sqrt(double(bank.depth)) * scale;
          bank.valid[cell] = 1; bank.coherence[cell] = std::min(1., bestCoherence);
          bank.dopplerOffsetHz[cell] = bestOffset;
          bank.motion[cell] = motion; bank.whiteRangeNoiseGain[cell] = path.noiseGain;
          ++rowSupported;
        }
        // Cells are independent; accounting must not contend on one cache
        // line for every accepted sample. Integer addition after each row
        // preserves the exact count without changing any floating-point work.
        supported.fetch_add(rowSupported, std::memory_order_relaxed);
        reselected.fetch_add(rowReselected, std::memory_order_relaxed);
      };
      if (budget && budget->executor) budget->forEach(rows_, rowWork);
      else parallelRows(rows_, rowWork);
      bank.guidedMotionCells = motionBank.validCells.empty() ? cells :
        std::count(motionBank.validCells.begin(), motionBank.validCells.end(), uint8_t(1));
      bank.guidedBeamCells = std::count_if(newest.beams.begin(), newest.beams.end(),
        [](uint32_t beam) { return beam != 0; });
      bank.guidedSupportedCells = supported.load(std::memory_order_relaxed);
      bank.guidedReselectedMotionCells = reselected.load(std::memory_order_relaxed);
      bank.spatialCpuExecuted = true;
      if (config_.measureTiming) bank.reductionMilliseconds +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    }
  }

  void reduceGuidedWithCapabilities(std::array<Bank, 3>& banks,
      const TemporalEvidence::Result& guide, const SpatialInput* spatial,
      const EvidenceWorkBudget* budget, bool resident=false)
  {
    // Sampling/projection is canonical and parallel on the host. The existing
    // GPU contract consumes those exact complex values, not rounded indices.
    if (!spatial || !reduction_ || !reduction_->exactFloat64Available()) return;
    const auto preparationStarted = std::chrono::steady_clock::now();
    const uint64_t cells = uint64_t(rows_) * columns_;
    const int firstSourceColumn = config_.sourceDomain.firstColumn(delay_);
    const auto& newest = frames_.back();
    if (!newest.spatialChannels || !newest.spatialBeams ||
        newest.spatialMaps.size() != newest.spatialChannels || newest.beams.size() != cells) return;
    std::array<CoherentReduction::Request, 3> requests;
    std::array<bool, 3> enabled{};
    std::array<const Frame*, 8> history{};
    uint32_t deepest = 0;
    for (size_t index = 0; index < banks.size(); ++index) {
      auto& bank = banks[index];
      if (!bank.ready || index + 1 >= guide.banks.size()) continue;
      const auto& motion = guide.banks[index + 1];
      if (!motion.ready || motion.motion.size() != cells ||
          (!motion.validCells.empty() && motion.validCells.size() != cells)) {
        bank.reductionFailure = "guide_motion_unavailable"; continue;
      }
      bool compatible = true;
      for (uint32_t age = 0; age < bank.depth; ++age) {
        history[age] = &frames_[frames_.size() - 1 - age];
        compatible &= history[age]->spatialChannels == newest.spatialChannels &&
          history[age]->spatialBeams == newest.spatialBeams &&
          history[age]->spatialMaps.size() == newest.spatialChannels &&
          history[age]->spatialWeights.size() == uint64_t(newest.spatialChannels) * newest.spatialBeams;
      }
      if (!compatible) { bank.reductionFailure = "history_incompatible"; continue; }
      auto& request = requests[index];
      request.rows = rows_; request.columns = columns_; request.depth = bank.depth;
      request.phaseTrials = bank.phaseTrials; request.minimumCoherence = config_.minimumCoherence;
      request.rootDepth = std::sqrt(double(bank.depth));
      // At most one span per row/motion, independently of the guide's spatial
      // fragmentation. Every span borrows the same row/age slab; the existing
      // guide mask admits exactly one path per active terminal cell.
      const uint64_t maximumPaths = uint64_t(rows_) *
        (2 * config_.delayMotionBins + 1) * (2 * config_.dopplerMotionBins + 1);
      const uint64_t maximumBytes = request.bytes() + cells *
        (bank.depth * sizeof(std::complex<double>) + 2 * sizeof(uint32_t)) +
        maximumPaths * sizeof(CoherentReduction::Path);
      if (maximumBytes > CoherentReduction::maximumBytes) {
        bank.reductionFailure = "request_capacity_exceeded"; continue;
      }
      if(!resident)request.samples.resize(cells * bank.depth);
      request.guidedMotion.assign(cells, 0x10000u);
      for (uint32_t trial = 0; trial < bank.phaseTrials; ++trial) {
        request.offsetsHz[trial] = phaseOffsetHz(trial, bank.depth);
        const int residual = !trial ? 0 : trial <= bank.depth ?
          int(trial) - int(bank.depth) - 1 : int(trial) - int(bank.depth);
        for (uint32_t age = 0; age < bank.depth; ++age)
          request.residualPhase[trial][age] = std::polar(1., config_.phaseDirection *
            2 * std::acos(-1.) * double(residual) * age / double(2 * bank.depth));
      }
      enabled[index] = true; deepest = bank.depth;
    }
    if (!deepest) return;
    uint32_t projectionTileRows = std::min(128u, rows_);
    bool gpuProjection = reduction_->spatialProjectionAvailable();
    const uint64_t projectionAges = (enabled[0] ? banks[0].depth : 0) +
      (enabled[1] ? banks[1].depth : 0) + (enabled[2] ? banks[2].depth : 0);
    const uint64_t halo = uint64_t(config_.dopplerMotionBins) * (deepest - 1);
    const auto projectionBytes = [&](uint32_t count) {
      return std::min(uint64_t(rows_), count + 2 * halo) * deepest * newest.spatialChannels * columns_ * 16 +
        uint64_t(count) * columns_ * projectionAges * 64 +
        uint64_t(count) * (2 * config_.dopplerMotionBins + 1) * deepest * sizeof(CoherentReduction::ProjectionProfile) + (2u << 20);
    };
    while (projectionTileRows > 1 && projectionBytes(projectionTileRows) > CoherentReduction::maximumBytes)
      projectionTileRows /= 2;
    if (projectionBytes(projectionTileRows) > CoherentReduction::maximumBytes) gpuProjection = false;
    std::optional<resident_guided::ParentResults> returned;
    if(resident) {
      resident_guided::expect(gpuProjection,"Resident projection capacity refused");
      returned.emplace(cells,enabled);
    }

    size_t projectionOwner = 0;
    for (size_t index = 0; index < enabled.size(); ++index) if (enabled[index]) projectionOwner = index;
    std::vector<std::vector<CoherentReduction::ProjectionProfile>> projectionProfiles(gpuProjection ? rows_ : 0);
    const auto* directMode=std::getenv("VECTORWARP_CAF_DIRECT_POINTS");
    const auto* packedMode=std::getenv("VECTORWARP_CAF_RING_PACKED_POINTS");
    const bool direct=resident && directMode && !std::strcmp(directMode,"1") &&
                      packedMode && !std::strcmp(packedMode,"1");
    std::vector<caf_ring_trial::direct_points::Row> directRows(direct?rows_:0);
    struct PackedRow {
      std::vector<CoherentReduction::Path> paths;
      std::vector<uint32_t> active;
      uint64_t projected = 0, reused = 0, reselected = 0;
      uint64_t interpolationComputed = 0, interpolationReused = 0;
      std::vector<CoherentReduction::ProjectionPoint> projectionPoints;
      std::vector<uint64_t> projectionDestinations;
    };
    std::array<std::vector<PackedRow>, 3> packed;
    for (size_t index = 0; index < banks.size(); ++index) if (enabled[index]) packed[index].resize(rows_);
    const uint32_t delayWidth = 2 * config_.delayMotionBins + 1;
    const uint32_t motionCount = delayWidth * (2 * config_.dopplerMotionBins + 1);
    uint32_t preparationBankMask = 0;
    for (size_t index = 0; index < enabled.size(); ++index)
      if (enabled[index]) preparationBankMask |= uint32_t(1) << index;
    const auto rowWork = [&](size_t rowValue) {
      const uint32_t row = uint32_t(rowValue);
      if (!config_.sourceDomain.allowsDoppler(dopplerHz(row))) return;
      std::unique_ptr<GuidedInterpolationCache> interpolation;
      if (!gpuProjection) interpolation = std::make_unique<GuidedInterpolationCache>();
      const auto rotations = phaseRotations(row, deepest, history);
      struct Motion {
        uint32_t ages = 0;
        std::array<uint32_t, 8> sourceRow{};
        std::array<RangeSample, 8> sample{};
        std::array<std::complex<double>, 8> phase{};
      };
      std::vector<Motion> prepared(motionCount);
      if(direct)directRows[row].motions.resize(motionCount);
      for (int doppler = -int(config_.dopplerMotionBins); doppler <= int(config_.dopplerMotionBins); ++doppler) {
        std::array<RangeSample, 8> base{};
        for (uint32_t age = 0; age < deepest; ++age) {
          const int source = int(row) - doppler * int(age);
          if (source >= 0 && source < int(rows_))
            base[age] = rangeSample(row, uint32_t(source), 0, age, history[age]->sampleRateHz);
        }
        for (int delay = -int(config_.delayMotionBins); delay <= int(config_.delayMotionBins); ++delay) {
          auto& motion = prepared[uint32_t(doppler + int(config_.dopplerMotionBins)) * delayWidth +
            uint32_t(delay + int(config_.delayMotionBins))];
          for (uint32_t age = 0; age < deepest; ++age) {
            const int olderRow = int(row) - doppler * int(age);
            if (olderRow < 0 || olderRow >= int(rows_) ||
                !config_.sourceDomain.allowsDoppler(dopplerHz(uint32_t(olderRow)))) break;
            motion.sourceRow[age] = uint32_t(olderRow);
            motion.sample[age] = translateRangeSample(base[age], -delay * int(age), history[age]->sampleRateHz);
            motion.phase[age] = rotations[doppler + int(config_.dopplerMotionBins)][age] *
              motion.sample[age].phase;
            ++motion.ages;
          }
        }
      }
      if (gpuProjection) {
        auto& profiles = projectionProfiles[row]; profiles.resize((2 * config_.dopplerMotionBins + 1) * deepest);
        if(direct)directRows[row].profileCount=uint32_t(profiles.size());
        for (uint32_t doppler = 0; doppler <= 2 * config_.dopplerMotionBins; ++doppler) {
          const auto& motion = prepared[doppler * delayWidth + config_.delayMotionBins];
          for (uint32_t age = 0; age < motion.ages; ++age) {
            auto& profile = profiles[doppler * deepest + age];
            profile.source = motion.sourceRow[age]; profile.channelStride = columns_;
            if (motion.sample[age].kernel) {
              profile.taps = 16; profile.first = int32_t(motion.sample[age].kernel->firstOffset());
              profile.coefficients = motion.sample[age].kernel->weights();
            }
          }
        }
      }
      std::array<std::array<uint32_t, 165>, 3> first{}, end{};
      for (auto& spans : first) spans.fill(columns_);
      for (uint32_t column = uint32_t(firstSourceColumn); column < columns_; ++column) {
        const uint64_t cell = uint64_t(row) * columns_ + column;
        const uint32_t beam = newest.beams[cell];
        if (!beam || beam > newest.spatialBeams) continue;
        std::complex<double> newestValue{}; bool newestPrepared = false;
        // A matching deeper guide supplies an exact immutable age prefix to
        // shallower banks. Different guide motions still compute independently.
        for (int index = int(banks.size()) - 1; index >= 0; --index) {
          if (!enabled[index]) continue;
          auto& request = requests[index]; auto& local = packed[index][row];
          const auto& motionBank = guide.banks[index + 1];
          if (!motionBank.validCells.empty() && !motionBank.validCells[cell]) continue;
          const auto supports = [&](EvidenceMotion selected) {
            if (std::abs(int(selected.delay)) > int(config_.delayMotionBins) ||
                std::abs(int(selected.doppler)) > int(config_.dopplerMotionBins)) return false;
            const uint32_t key = uint32_t(int(selected.doppler) + int(config_.dopplerMotionBins)) * delayWidth +
              uint32_t(int(selected.delay) + int(config_.delayMotionBins));
            const auto& motion = prepared[key];
            if (motion.ages < request.depth) return false;
            for (uint32_t age = 0; age < request.depth; ++age)
              if (int(column) < motion.sample[age].first || int(column) >= motion.sample[age].end) return false;
            return true;
          };
          const auto choice = supportedGuideMotion(motionBank, cell, spatial->motionGuideOwner,
            banks[index].window, supports);
          if (!choice) continue;
          const auto selected = *choice;
          local.reselected += selected.delay != motionBank.motion[cell].delay ||
            selected.doppler != motionBank.motion[cell].doppler;
          const uint32_t key = uint32_t(int(selected.doppler) + int(config_.dopplerMotionBins)) * delayWidth +
            uint32_t(int(selected.delay) + int(config_.delayMotionBins));
          const auto& motion = prepared[key];
          const uint32_t word = (uint32_t(selected.delay) & 255u) |
            ((uint32_t(selected.doppler) & 255u) << 8u);
          int reuse = -1;
          for (size_t older = size_t(index) + 1; older < banks.size(); ++older)
            if (enabled[older] && requests[older].guidedMotion[cell] == word) { reuse = int(older); break; }
          if (direct) {
            directRows[row].select(uint32_t(cell),unsigned(index),beam,key,delayWidth,deepest,motion);
            local.projected+=request.depth;
          } else for (uint32_t age = 0; age < request.depth; ++age) {
            std::complex<double> value{};
            if (gpuProjection) {
              CoherentReduction::ProjectionPoint point;
              point.profile = (key / delayWidth) * deepest + age;
              point.column = uint32_t(int(column) + motion.sample[age].shift);
              point.weightBase = (age * newest.spatialBeams + beam - 1) * newest.spatialChannels;
              point.phase = motion.phase[age];
              local.projectionPoints.push_back(point);
              local.projectionDestinations.push_back((uint64_t(row) * request.depth + age) * columns_ + column);
              ++local.projected;
            } else if (reuse >= 0) {
              value = requests[reuse].samples[(uint64_t(row) * requests[reuse].depth + age) * columns_ + column];
              ++local.reused;
            } else if (!age && newestPrepared) {
              value = newestValue; ++local.reused;
            } else {
              const auto* frame = history[age];
              for (uint32_t channel = 0; channel < newest.spatialChannels; ++channel) {
                const auto sample = [&] {
                  return sampleRange(frame->spatialMaps[channel]->data[motion.sourceRow[age]], 0,
                    int(column), motion.sample[age]);
                };
                // Each prepared Doppler/age has one immutable kernel and
                // source row; integer delay only translates its coordinate.
                const uint64_t sampleKey = ((uint64_t(key / delayWidth) * deepest + age) *
                  newest.spatialChannels + channel) * columns_ +
                  uint32_t(int(column) + motion.sample[age].shift);
                const auto sampled = motion.sample[age].kernel ?
                  interpolation->get(sampleKey, sample) : sample();
                value += frame->spatialWeights[uint64_t(beam - 1) * newest.spatialChannels + channel] * sampled;
              }
              value *= motion.phase[age]; ++local.projected;
              if (!age) { newestValue = value; newestPrepared = true; }
            }
            if(!resident)request.samples[(uint64_t(row) * request.depth + age) * columns_ + column] = value;
          }
          request.guidedMotion[cell] = word;
          local.active.push_back(uint32_t(cell));
          first[index][key] = std::min(first[index][key], column); end[index][key] = column + 1;
        }
      }
      // Charge cache work once, to the deepest enabled row owner.
      for (size_t index = banks.size(); index-- > 0;) if (enabled[index]) {
        packed[index][row].interpolationComputed = interpolation ? interpolation->computed : 0;
        packed[index][row].interpolationReused = interpolation ? interpolation->reused : 0;
        break;
      }
      for (size_t index = 0; index < banks.size(); ++index) if (enabled[index])
        for (uint32_t key = 0; key < motionCount; ++key) {
          if (!end[index][key]) continue;
          CoherentReduction::Path path;
          path.row = row; path.first = first[index][key]; path.end = end[index][key];
          path.delayMotion = int32_t(key % delayWidth) - int32_t(config_.delayMotionBins);
          path.dopplerMotion = int32_t(key / delayWidth) - int32_t(config_.dopplerMotionBins);
          path.whiteNoiseGain = 0;
          for (uint32_t age = 0; age < requests[index].depth; ++age) {
            path.source[age] = (uint64_t(row) * requests[index].depth + age) * columns_;
            path.phase[age] = {1, 0};
            path.whiteNoiseGain += prepared[key].sample[age].noiseGain / requests[index].depth;
          }
          packed[index][row].paths.push_back(path);
        }
    };
    const auto rowsStarted = std::chrono::steady_clock::now();
    std::size_t admittedWorkers = 0;
    if (!gpuProjection) {
      if (budget && budget->executor) budget->forEach(rows_, rowWork, &admittedWorkers);
      else parallelRows(rows_, rowWork, &admittedWorkers);
    } else for (uint32_t first = 0; first < rows_; first += projectionTileRows) {
      const uint32_t end = std::min(rows_, first + projectionTileRows);
      std::size_t tileWorkers = 0;
      const auto work = [&](size_t at) { rowWork(first + at); };
      if (budget && budget->executor) budget->forEach(end - first, work, &tileWorkers);
      else parallelRows(end - first, work, &tileWorkers);
      admittedWorkers = std::max(admittedWorkers, tileWorkers);
      const auto packingStarted = std::chrono::steady_clock::now();
      CoherentReduction::ProjectionRequest projection;
      projection.channels = newest.spatialChannels; projection.epoch = newest.epoch; projection.sequence = newest.sequence;
      const uint32_t sourceFirst = uint32_t(first > halo ? first - halo : 0);
      const uint32_t sourceEnd = uint32_t(std::min(uint64_t(rows_), uint64_t(end) + halo));
      const uint64_t ageStride = uint64_t(sourceEnd - sourceFirst) * newest.spatialChannels * columns_;
      const uint64_t logicalSamples = ageStride * deepest;
      const char* deferSetting = std::getenv("VECTORWARP_CAF_RING_DEFER_SOURCE");
      const char* ringEndpoint = std::getenv("VECTORWARP_CAF_RING_REQUEST");
      const bool deferSource = resident || (deferSetting && std::strcmp(deferSetting, "1") == 0 &&
        ringEndpoint && *ringEndpoint && rows_ == caf_ring_trial::rows && columns_ == caf_ring_trial::columns &&
        newest.spatialChannels == caf_ring_trial::channels);
      for (uint32_t age = 0; age < deepest; ++age) {
        projection.firstSamples[age] = history[age]->firstSample;
        projection.endSamples[age] = history[age]->endSample;
        projection.weights.insert(projection.weights.end(), history[age]->spatialWeights.begin(), history[age]->spatialWeights.end());
      }
      double hostSourcePackingMs = 0;
      const auto materializeSource = [&] {
        if (!projection.sourceSamples.empty()) return;
        const auto copyStarted = std::chrono::steady_clock::now();
        projection.sourceSamples.reserve(logicalSamples);
        for (uint32_t age = 0; age < deepest; ++age)
          for (uint32_t row = sourceFirst; row < sourceEnd; ++row)
            for (uint32_t channel = 0; channel < newest.spatialChannels; ++channel) {
              const auto& values = history[age]->spatialMaps[channel]->data[row];
              projection.sourceSamples.insert(projection.sourceSamples.end(), values.begin(), values.end());
            }
        hostSourcePackingMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copyStarted).count();
      };
      if (!deferSource) materializeSource();
      // Preserve the existing tile schedule. Only the first tile offers
      // sealed age slices; the backend may acknowledge a bounded subset.
      if (!first) {
        bool compatibleSources = true;
        for (uint32_t age = 0; age < deepest; ++age) {
          const auto& frame = *history[age]; auto& slice = projection.sourceSlices[age];
          slice.seal = frame.projectionSourceSeal(sourceEnd - sourceFirst);
          slice.generation = frame.projectionSourceGeneration;
          slice.epoch = frame.epoch; slice.sequence = frame.sequence;
          slice.firstSample = frame.firstSample; slice.endSample = frame.endSample;
          slice.sourceOffset = age * ageStride; slice.samples = ageStride;
          slice.firstRow = sourceFirst; slice.rows = sourceEnd - sourceFirst;
          slice.columns = columns_; slice.channels = newest.spatialChannels;
          compatibleSources = compatibleSources && slice.seal && slice.endSample > slice.firstSample &&
            slice.generation == newest.projectionSourceGeneration;
        }
        if (compatibleSources) {
          projection.sourceSliceCount = deepest; projection.sourcePayloadMask = (1u << deepest) - 1u;
        }
      }
      struct Destination { size_t bank; uint64_t sample; };
      std::vector<Destination> destinations;
      std::optional<caf_ring_trial::direct_points::Tile> directTile;
      if(direct) {
        directTile.emplace(directRows,first,end,columns_,(2*config_.dopplerMotionBins+1)*deepest,
                           newest.spatialBeams,newest.spatialChannels);
        const auto writeRow=[&](size_t i){directTile->writeRow(first+uint32_t(i));};
        if(budget && budget->executor)budget->forEach(end-first,writeRow);
        else parallelRows(end-first,writeRow);
      }
      for (uint32_t row = first; row < end; ++row) {
        const uint32_t profileBase = uint32_t(projection.profiles.size());
        auto& profiles = projectionProfiles[row];
        for (size_t at = 0; at < profiles.size(); ++at) {
          auto profile = profiles[at];
          // Unused unsupported motion/age profiles never have a point.
          if (!profile.channelStride) { profile.channelStride = columns_; profile.source = 0; }
          else profile.source = uint64_t(at % deepest) * ageStride +
            uint64_t(profile.source - sourceFirst) * newest.spatialChannels * columns_;
          projection.profiles.push_back(profile);
        }
        for (size_t index = 0; index < banks.size(); ++index) if (enabled[index]) {
          auto& local = packed[index][row];
          for (size_t at = 0; at < local.projectionPoints.size(); ++at) {
            auto point = local.projectionPoints[at]; point.profile += profileBase;
            projection.points.push_back(point); destinations.push_back({index, local.projectionDestinations[at]});
          }
          std::vector<CoherentReduction::ProjectionPoint>().swap(local.projectionPoints);
          std::vector<uint64_t>().swap(local.projectionDestinations);
        }
        std::vector<CoherentReduction::ProjectionProfile>().swap(profiles);
      }
      const uint64_t logicalPoints=direct?directTile->size():projection.points.size();
      if (!logicalPoints) {
        if(direct)for(uint32_t row=first;row<end;++row)directRows[row]={};
        continue;
      }
      const uint64_t validatedBytes = direct ? [&] {
        try {return projection.validateDerivedResidentDescriptors(
          logicalSamples,caf_ring_trial::PackedPoints::Decoded{directTile->packed});}
        catch(const std::invalid_argument& e){throw caf_ring_trial::direct_points::Refused(e.what());}
      }() : deferSource ? projection.validateResidentDescriptors(logicalSamples) : projection.bytes();
      if (!deferSource) projection.validate();
      auto& owner = banks[projectionOwner];
      owner.gpuProjectionMaximumRequestBytes = std::max(owner.gpuProjectionMaximumRequestBytes, validatedBytes);
      owner.gpuProjectionPackingMilliseconds += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - packingStarted).count();
      const auto started = std::chrono::steady_clock::now();
      ++owner.gpuProjectionRequestedTiles; owner.gpuProjectionRequestedPoints += logicalPoints;
      const auto recordSource=[&](const CoherentReduction::ProjectionResult& projected) {
        owner.gpuProjectionSourceIpcBytes += projected.sourceIpcBytes;
        owner.gpuProjectionSourceRetries += projected.sourceRetries;
        owner.gpuProjectionSourceVerificationBytes += projected.sourceVerificationBytes;
        owner.gpuProjectionSourceParentVerificationBytes += projected.sourceParentVerificationBytes;
        owner.gpuProjectionSourceSnapshotCopiedBytes += projected.sourceSnapshotCopiedBytes;
        owner.gpuProjectionSourceSnapshotBytes = std::max(owner.gpuProjectionSourceSnapshotBytes, projected.sourceSnapshotBytes);
        if (projected.sourceAccountingAvailable) {
          ++owner.gpuProjectionSourceAccountedTiles;
          owner.gpuProjectionSourceLogicalBytes += logicalSamples * 16;
          owner.gpuProjectionSourceUploadedBytes += projected.sourceUploadBytes;
          owner.gpuProjectionSourceReusedBytes += projected.sourceReuseBytes;
          owner.gpuProjectionSourceResidentBytes = std::max(owner.gpuProjectionSourceResidentBytes, projected.sourceResidentBytes);
        }
      };
      uint64_t attemptedVerification=0;
      if(resident) {
        const auto buildStart=caf_ring_trial::guided_wire::stageNs();
        std::optional<resident_guided::ParentTile> provisional;
        if(direct) provisional.emplace(requests,packed,enabled,first,end,*directTile);
        else provisional.emplace(requests,packed,enabled,first,end,destinations);
        auto& tile=*provisional;
        const auto buildEnd=caf_ring_trial::guided_wire::stageNs();
        auto answer=caf_ring_trial::causalGuidedReduction(projection,history,sourceFirst,sourceEnd,
          rows_,columns_,deepest,logicalSamples,first,end-first,tile.requests,attemptedVerification,direct?&directTile->packed:nullptr);
        if(!answer) {
          std::fprintf(stderr,"caf_guided_tile_refusal seq=%llu first=%u attempted_parent_bytes=%llu\n",
            (unsigned long long)newest.sequence,first,(unsigned long long)attemptedVerification);
          throw resident_guided::Refused("Composed producer tile unavailable");
        }
        const auto appendStart=caf_ring_trial::guided_wire::stageNs();
        returned->append(tile,answer->cells);
        if(buildStart)std::fprintf(stderr,
          "caf_guided_owner_clock seq=%llu first=%u bank_build=%llu bank_ready=%llu append=%llu appended=%llu\n",
          (unsigned long long)newest.sequence,first,(unsigned long long)buildStart,(unsigned long long)buildEnd,
          (unsigned long long)appendStart,(unsigned long long)caf_ring_trial::guided_wire::stageNs());
        recordSource(answer->source);
        const auto& transfer=answer->transfer;
        std::fprintf(stderr,"caf_guided_parent_bytes seq=%llu first=%u projected_d2h=%llu guided_h2d=%llu "
          "reduction_meta_h2d=%llu compact_d2h=%llu status_d2h=%llu row_h2d=%llu descriptor_ipc=%llu result_ipc=%llu "
          "projection_meta_h2d=%llu projection_weights_h2d=%llu projected_heap=%u guided_heap=%u\n",
          (unsigned long long)newest.sequence,first,(unsigned long long)transfer.projectedReadback,
          (unsigned long long)transfer.guidedUpload,(unsigned long long)transfer.reductionMetadataUpload,
          (unsigned long long)transfer.compactReadback,(unsigned long long)transfer.statusReadback,
          (unsigned long long)transfer.rowUpload,(unsigned long long)answer->descriptorIpcBytes,
          (unsigned long long)answer->resultIpcBytes,(unsigned long long)transfer.projectionMetadataUpload,
          (unsigned long long)transfer.projectionWeightUpload,transfer.projectedHeap,transfer.guidedHeap);
        owner.gpuProjectionExecuted=true;++owner.gpuProjectionTiles;
        owner.gpuProjectionPoints+=logicalPoints;
        owner.gpuProjectionInputBytes+=logicalSamples*16+projection.weightValues().size()*16+
          projection.profileValues().size()*sizeof(CoherentReduction::ProjectionProfile)+
          logicalPoints*sizeof(CoherentReduction::ProjectionPoint);
        owner.gpuProjectionOutputBytes+=logicalPoints*sizeof(CoherentReduction::ProjectionCell);
        owner.gpuProjectionMilliseconds+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
        std::fprintf(stderr,"caf_guided_parent_tile seq=%llu first=%u count=%u mask=%u points=%u "
          "guided_samples=%u group_verified=1 source_snapshot_host_bytes=%llu\n",(unsigned long long)newest.sequence,
          first,end-first,tile.geometry.bankMask,tile.geometry.logicalPoints,tile.geometry.sampleCount,
          (unsigned long long)projection.sourceSamples.size()*16);
        if(direct) {
          uint64_t groups=0, groupCapacityBytes=0, motionCapacityBytes=0;
          for(uint32_t row=first;row<end;++row) {
            motionCapacityBytes+=directRows[row].motions.capacity()*sizeof(caf_ring_trial::direct_points::Motion);
            for(const auto& bank:directRows[row].groups) {
              groups+=bank.size();groupCapacityBytes+=bank.capacity()*sizeof(caf_ring_trial::direct_points::Group);
            }
            directRows[row]={};
          }
          std::fprintf(stderr,"caf_direct_points seq=%llu first=%u groups=%llu words=%llu native_point_bytes=0 native_destination_bytes=0 group_capacity_bytes=%llu motion_capacity_bytes=%llu word_capacity_bytes=%llu phase_capacity_bytes=%llu\n",
                       (unsigned long long)newest.sequence,first,(unsigned long long)groups,(unsigned long long)logicalPoints,
                       (unsigned long long)groupCapacityBytes,(unsigned long long)motionCapacityBytes,
                       (unsigned long long)(directTile->packed.words.capacity()*sizeof(uint32_t)),
                       (unsigned long long)(directTile->packed.phases.capacity()*sizeof(caf_ring_trial::PackedPoints::Phase)));
        }
        continue;
      }
      auto fromProducer=caf_ring_trial::causalProjection(projection,history,sourceFirst,sourceEnd,rows_,columns_,deepest,logicalSamples,attemptedVerification);
      if(!fromProducer && deferSource){materializeSource();projection.validate();}
      auto projected=fromProducer ? std::move(*fromProducer) : reduction_->projectSpatial(projection);
      if(!fromProducer)projected.sourceParentVerificationBytes+=attemptedVerification;
      if(const char* verify=std::getenv("VECTORWARP_CAF_RING_FINGERPRINT");verify && std::strcmp(verify,"1")==0 &&
         projected.status==CoherentReduction::Status::completed && projected.cells.size()==projection.points.size()){
        Sha256 hasher;hasher.update(projected.cells.data(),projected.cells.size()*sizeof(CoherentReduction::ProjectionCell));
        const auto sha=hasher.finish();
        std::fprintf(stderr,"caf_ring_tile_digest seq=%llu tile_first=%u source_first=%u depth=%u points=%zu route=%s sha=%s\n",
             (unsigned long long)projection.sequence,first,sourceFirst,deepest,projected.cells.size(),fromProducer?"producer":"ordinary",sha.c_str());
      }
      owner.gpuProjectionMilliseconds += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
      recordSource(projected);
      const bool completed = projected.status == CoherentReduction::Status::completed && projected.cells.size() == projection.points.size();
      if (completed) {
        owner.gpuProjectionExecuted = true; ++owner.gpuProjectionTiles; owner.gpuProjectionPoints += projection.points.size();
        owner.gpuProjectionInputBytes += logicalSamples * 16 + projection.weightValues().size() * 16 +
          projection.profileValues().size() * sizeof(CoherentReduction::ProjectionProfile) + projection.pointValues().size() * sizeof(CoherentReduction::ProjectionPoint);
        owner.gpuProjectionOutputBytes += projection.points.size() * sizeof(CoherentReduction::ProjectionCell);
      }
      if (!completed) { ++owner.gpuProjectionFallbackTiles; owner.gpuProjectionFallbackPoints += projection.points.size(); }
      for (size_t at = 0; at < projection.points.size(); ++at) {
        const auto& point = projection.points[at];
        const bool repair = !completed || projected.cells[at].repair;
        if (completed && (projected.cells[at].reserved || projected.cells[at].repair > 1))
          throw std::runtime_error("Coherent GPU projection result invalid");
        if (completed && repair) ++owner.gpuProjectionRepairs;
        if (repair && deferSource && projection.sourceSamples.empty()) {
          materializeSource();
          projection.validate();
        }
        const auto value = repair ? CoherentReduction::projectPointScalar(projection, point) : projected.cells[at].value;
        requests[destinations[at].bank].samples[destinations[at].sample] = value;
      }
      if(caf_ring_trial::timingArm())caf_ring_trial::hostSourceTotals().add(logicalSamples*16,projection.sourceSamples.size()*16);
      else if(std::getenv("VECTORWARP_CAF_RING_LOG_HOST_SOURCE"))std::fprintf(stderr,"caf_ring_host_source seq=%llu tile=%u requested_bytes=%llu materialized_bytes=%llu materialize_ms=%.6f\n",
          (unsigned long long)projection.sequence,first,(unsigned long long)(logicalSamples*16),
          (unsigned long long)(projection.sourceSamples.size()*16),hostSourcePackingMs);
    }
    const auto gatherStarted = std::chrono::steady_clock::now();
    for (size_t index = banks.size(); index-- > 0;) if (enabled[index]) {
      banks[index].guidedInterpolationScratchBytes = gpuProjection ? 0 : admittedWorkers * sizeof(GuidedInterpolationCache);
      break;
    }
    for (size_t index = 0; index < banks.size(); ++index) if (enabled[index]) {
      auto& request = requests[index]; auto& bank = banks[index];
      uint64_t paths = 0, active = 0;
      for (const auto& row : packed[index]) { paths += row.paths.size(); active += row.active.size(); }
      if (!paths) { enabled[index] = false; bank.reductionFailure = "no_guided_paths"; continue; }
      request.paths.reserve(paths); request.activeCells.reserve(active);
      for (const auto& row : packed[index]) {
        request.paths.insert(request.paths.end(), row.paths.begin(), row.paths.end());
        request.activeCells.insert(request.activeCells.end(), row.active.begin(), row.active.end());
        bank.spatialProjectedSamples += row.projected; bank.spatialReusedSamples += row.reused;
        bank.guidedReselectedMotionCells += row.reselected;
        bank.guidedInterpolationComputed += row.interpolationComputed;
        bank.guidedInterpolationReused += row.interpolationReused;
      }
      if (active == cells) request.activeCells.clear();
      const uint64_t logicalCount=cells*request.depth;
      try { if(resident)request.validateResidentMetadata(logicalCount);else request.validate(); }
      catch (const std::invalid_argument& error) {
        if(resident)throw resident_guided::Refused(error.what());
        enabled[index] = false; bank.reductionFailure = error.what(); continue;
      }
      bank.guidedSupportedCells = active;
      bank.guidedBeamCells = std::count_if(newest.beams.begin(), newest.beams.end(), [](uint32_t beam) { return beam != 0; });
      const auto& valid = guide.banks[index + 1].validCells;
      bank.guidedMotionCells = valid.empty() ? cells : std::count(valid.begin(), valid.end(), uint8_t(1));
      bank.reductionRequestBytes = request.bytesForSamples(logicalCount); bank.reductionRequestPaths = request.paths.size();
      bank.reductionRequestSamples = logicalCount; bank.reductionPackedSamples = request.samples.size();
    }
    if (config_.measureTiming)
      for (size_t index = banks.size(); index-- > 0;) if (enabled[index]) {
        const auto preparationFinished = std::chrono::steady_clock::now();
        auto& bank = banks[index];
        bank.preparationMilliseconds += std::chrono::duration<double, std::milli>(
          preparationFinished - preparationStarted).count();
        bank.guidedPreparationMeasured = true;
        bank.guidedSetupMilliseconds = std::chrono::duration<double, std::milli>(
          rowsStarted - preparationStarted).count();
        bank.guidedRowsMilliseconds = std::chrono::duration<double, std::milli>(
          gatherStarted - rowsStarted).count();
        bank.guidedGatherMilliseconds = std::chrono::duration<double, std::milli>(
          preparationFinished - gatherStarted).count();
        bank.guidedPreparationBankMask = preparationBankMask;
        bank.guidedPreparationRows = rows_;
        bank.guidedPreparationAdmittedWorkers = admittedWorkers;
        break;
      }
    if(resident) {
      unsigned committed=0,mask=0;
      for(unsigned b=0;b<banks.size();++b)if(enabled[b]) {
        const auto values=returned->get(b,requests[b]);
        const char* audit=std::getenv("VECTORWARP_CAF_RING_GUIDED_AUDIT");
        if(audit && !std::strcmp(audit,"1")) {
          auto desc=coherent_gpu::descriptor(requests[b]);desc.samples=cells*requests[b].depth;
          Sha256 meta,output;meta.update(&desc,sizeof(desc));
          const auto add=[&](const auto& span){if(!span.empty())meta.update(span.data(),span.size()*sizeof(span[0]));};
          add(requests[b].pathValues());add(requests[b].beamValues());add(requests[b].guideValues());add(requests[b].activeValues());
          output.update(values.data(),values.size()*sizeof(CoherentReduction::Cell));
          const auto mh=meta.finish(),oh=output.finish();
          std::fprintf(stderr,"caf_guided_parent_bank_audit seq=%llu bank=%u depth=%u cells=%zu metadata_sha=%s output_sha=%s\n",
            (unsigned long long)newest.sequence,b,requests[b].depth,values.size(),mh.c_str(),oh.c_str());
        }
        banks[b].gpuReductionStatus=CoherentReduction::Status::completed;
        if(!acceptCapability(banks[b],requests[b],values,budget))
          throw resident_guided::Refused("Original scientific reduction admission refused");
        ++committed;mask|=1u<<b;
      }
      std::fprintf(stderr,"caf_guided_parent_complete seq=%llu committed=%u mask=%u\n",
                   (unsigned long long)newest.sequence,committed,mask);
      return;
    }
    CoherentReduction::Batch batch; std::vector<size_t> pending; uint64_t bytes = 0;
    const auto flush = [&] {
      if (batch.empty()) return;
      const auto started = std::chrono::steady_clock::now();
      std::vector<CoherentReduction::Result> results;
      try { results = reduction_->executeBatch(batch); } catch (const std::exception&) {}
      if (config_.measureTiming) banks[pending.front()].reductionMilliseconds +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
      for (size_t position = 0; position < pending.size(); ++position) {
        auto& bank = banks[pending[position]]; const auto& request = requests[pending[position]];
        bank.gpuReductionStatus = results.size() == pending.size() ?
          results[position].status : CoherentReduction::Status::unavailable;
        if (bank.gpuReductionStatus != CoherentReduction::Status::completed) continue;
        const auto values = results[position].values();
        bool valid = true;
        try { values.validate(); } catch (const std::invalid_argument&) { valid = false; }
        // Inspect immutable backend output directly; no dense staging copy is
        // needed before the canonical all-or-nothing admission/commit.
        if (!valid || values.size() != request.outputCellsCount() ||
            std::any_of(values.begin(), values.end(), [](const auto& cell) { return cell.reserved != 0; })) {
          bank.gpuReductionStatus = CoherentReduction::Status::numericalRejection; continue;
        }
        acceptCapability(bank, request, values, budget);
      }
      batch.clear(); pending.clear(); bytes = 0;
    };
    for (size_t index = 0; index < banks.size(); ++index) if (enabled[index]) {
      if (!batch.empty() && bytes + requests[index].bytes() > CoherentReduction::maximumBytes) flush();
      batch.push_back(&requests[index]); pending.push_back(index); bytes += requests[index].bytes();
    }
    flush();
  }

  void reduceMotionGuidedWithCapabilities(std::array<Bank, 3>& banks,
      const TemporalEvidence::Result& guide, const EvidenceWorkBudget* budget) {
    if (!reduction_ || !reduction_->exactFloat64Available()) return;
    std::vector<std::unique_ptr<CoherentReduction::Request>> storage;
    CoherentReduction::Batch requests; std::vector<Bank*> pending; uint64_t bytes = 0;
    const auto flush = [&] {
      if (requests.empty()) return;
      const auto started = std::chrono::steady_clock::now();
      std::vector<CoherentReduction::Result> results;
      try { results = reduction_->executeBatch(requests); } catch (const std::exception&) {}
      if (config_.measureTiming) pending.front()->reductionMilliseconds +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
      for (size_t index = 0; index < pending.size(); ++index) {
        auto& bank = *pending[index];
        bank.gpuReductionStatus = results.size() == pending.size() ?
          results[index].status : CoherentReduction::Status::unavailable;
        std::vector<CoherentReduction::Cell> dense;
        if (bank.gpuReductionStatus == CoherentReduction::Status::completed &&
            (!materializeCapability(*requests[index], results[index], dense) ||
             !repairAmbiguous(*requests[index], dense)))
          bank.gpuReductionStatus = CoherentReduction::Status::numericalRejection;
        if (bank.gpuReductionStatus == CoherentReduction::Status::completed)
          acceptCapability(bank, *requests[index], {dense.data(), dense.size()}, budget);
      }
      requests.clear(); pending.clear(); storage.clear(); bytes = 0;
    };
    const uint64_t cells = uint64_t(rows_) * columns_;
    for (size_t index = 0; index < banks.size(); ++index) {
      auto& bank = banks[index];
      if (!bank.ready || index + 1 >= guide.banks.size()) continue;
      const auto& motion = guide.banks[index + 1];
      if (!motion.ready || motion.motion.size() != cells ||
          (!motion.validCells.empty() && motion.validCells.size() != cells)) continue;
      std::array<const Frame*, 8> history{};
      for (uint32_t age = 0; age < bank.depth; ++age)
        history[age] = &frames_[frames_.size() - 1 - age];
      auto request = std::make_unique<CoherentReduction::Request>();
      if (!prepareCapability(bank, history, *request, budget, CoherentReduction::maximumBytes)) continue;
      request->guidedMotion.resize(cells);
      for (uint64_t cell = 0; cell < cells; ++cell) {
        const auto value = motion.motion[cell];
        request->guidedMotion[cell] = uint32_t(uint8_t(value.delay)) |
          (uint32_t(uint8_t(value.doppler)) << 8) |
          ((!motion.validCells.empty() && !motion.validCells[cell]) ? 0x10000u : 0u);
      }
      if (!compactGuidedCells(bank, *request)) continue;
      try { request->validate(); } catch (const std::invalid_argument&) { continue; }
      bank.reductionRequestBytes = request->bytes();
      bank.reductionRequestPaths = request->paths.size();
      bank.reductionRequestSamples = request->samples.size();
      if (request->bytes() > CoherentReduction::maximumBytes) continue;
      if (!requests.empty() && bytes + request->bytes() > CoherentReduction::maximumBytes) flush();
      bytes += request->bytes(); pending.push_back(&bank); requests.push_back(request.get());
      storage.push_back(std::move(request));
    }
    flush();
  }

  void reduceWithCapabilities(std::array<Bank, 3>& banks, const EvidenceWorkBudget* budget) {
    if (!reduction_ || !reduction_->exactFloat64Available()) return;
    if (config_.interpolateDelay && config_.delayDriftPerHz) {
      reduceFractionalWithCapabilities(banks, budget); return;
    }
    std::vector<std::unique_ptr<CoherentReduction::Request>> storage;
    CoherentReduction::Batch requests; std::vector<Bank*> pending; uint64_t bytes = 0;
    const auto flush = [&] {
      if (requests.empty()) return;
      const auto started = std::chrono::steady_clock::now();
      std::vector<CoherentReduction::Result> results;
      try { results = reduction_->executeBatch(requests); } catch (const std::exception&) {}
      // Attribute shared elapsed time once, not once per bank. Preparation and
      // accepted-bank accounting remain per bank in the existing receipts.
      if (config_.measureTiming) pending.front()->reductionMilliseconds +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
      for (size_t i = 0; i < pending.size(); ++i) {
        auto& bank = *pending[i]; bank.gpuReductionStatus = results.size() == pending.size() ?
          results[i].status : CoherentReduction::Status::unavailable;
        std::vector<CoherentReduction::Cell> dense;
        if (bank.gpuReductionStatus == CoherentReduction::Status::completed &&
            (!materializeCapability(*requests[i], results[i], dense) ||
             !repairAmbiguous(*requests[i], dense)))
          bank.gpuReductionStatus = CoherentReduction::Status::numericalRejection;
        if (bank.gpuReductionStatus == CoherentReduction::Status::completed)
          acceptCapability(bank, *requests[i], {dense.data(), dense.size()}, budget);
      }
      requests.clear(); pending.clear(); storage.clear(); bytes = 0;
    };
    const auto executeChunked = [&](Bank& bank, const std::array<const Frame*, 8>& history) {
      // Fractional range migration can make one exact full-motion request much
      // larger than its dense output.  Keep the same global cell/path identity,
      // but dispatch bounded contiguous row sets.  Active cells are a dispatch
      // partition only; no noncoherent guide selects or removes hypotheses.
      constexpr uint32_t preferredRows = 48;
      for (uint32_t begin = 0; begin < rows_;) {
        bool accepted = false;
        uint32_t count = std::min(preferredRows, rows_ - begin);
        while (count) {
          auto request = std::make_unique<CoherentReduction::Request>();
          if (!prepareCapability(bank, history, *request, budget,
                CoherentReduction::maximumBytes, begin, begin + count)) {
            count /= 2; continue;
          }
          bank.reductionRequestBytes += request->bytes();
          bank.reductionRequestPaths += request->paths.size();
          bank.reductionRequestSamples += request->samples.size();
          const auto started = std::chrono::steady_clock::now();
          std::vector<CoherentReduction::Result> results;
          try { results = reduction_->executeBatch({request.get()}); } catch (const std::exception&) {}
          if (config_.measureTiming) bank.reductionMilliseconds +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
          bank.gpuReductionStatus = results.size() == 1 ? results.front().status :
            CoherentReduction::Status::unavailable;
          std::vector<CoherentReduction::Cell> dense;
          if (bank.gpuReductionStatus == CoherentReduction::Status::completed &&
              (!materializeCapability(*request, results.front(), dense) ||
               !repairAmbiguous(*request, dense)))
            bank.gpuReductionStatus = CoherentReduction::Status::numericalRejection;
          if (bank.gpuReductionStatus == CoherentReduction::Status::completed &&
              acceptCapability(bank, *request, {dense.data(), dense.size()}, budget)) {
            begin += count; accepted = true; break;
          }
          count = 0;
        }
        if (!accepted) { clearCapability(bank); return; }
      }
    };
    for (auto& bank : banks) if (bank.ready) {
      std::array<const Frame*, 8> history{};
      for (uint32_t age = 0; age < bank.depth; ++age) history[age] = &frames_[frames_.size() - 1 - age];
      const uint64_t motionRows = 2 * config_.dopplerMotionBins + 1;
      const uint64_t estimatedSamples = config_.interpolateDelay && config_.delayDriftPerHz ?
        uint64_t(bank.depth) * rows_ * columns_ * motionRows :
        uint64_t(bank.depth) * rows_ * columns_;
      const uint64_t estimatedPaths = uint64_t(rows_) * motionRows *
        (2 * config_.delayMotionBins + 1);
      const uint64_t estimatedBytes = estimatedSamples * sizeof(std::complex<double>) +
        estimatedPaths * sizeof(CoherentReduction::Path) +
        uint64_t(rows_) * columns_ * sizeof(CoherentReduction::Cell);
      if (estimatedBytes > (CoherentReduction::maximumBytes * 3) / 4) {
        flush(); executeChunked(bank, history); continue;
      }
      auto request = std::make_unique<CoherentReduction::Request>();
      if (!prepareCapability(bank, history, *request, budget, CoherentReduction::maximumBytes - bytes)) {
        if (requests.empty()) continue;
        // Capacity, not a serial execution preference: keep the original
        // 256MiB ceiling for shapes whose ready banks cannot coexist.
        request.reset(); flush(); request = std::make_unique<CoherentReduction::Request>();
        if (!prepareCapability(bank, history, *request, budget, CoherentReduction::maximumBytes)) continue;
      }
      bytes += capabilityBytes(*request); pending.push_back(&bank); requests.push_back(request.get()); storage.push_back(std::move(request));
    }
    flush();
  }

  static void clearCapability(Bank& bank) {
    for (auto& row : bank.map->data) std::fill(row.begin(), row.end(), std::complex<double>{});
    std::fill(bank.valid.begin(), bank.valid.end(), uint8_t{});
    std::fill(bank.coherence.begin(), bank.coherence.end(), 0.);
    std::fill(bank.motion.begin(), bank.motion.end(), EvidenceMotion{});
    std::fill(bank.dopplerOffsetHz.begin(), bank.dopplerOffsetHz.end(), 0.);
    std::fill(bank.whiteRangeNoiseGain.begin(), bank.whiteRangeNoiseGain.end(), 0.);
    bank.gpuReductionExecuted = false;
    bank.directFirResidentTiles = 0; bank.directFirLastGeneration = 0;
  }

  void initializeCapability(const Bank& bank, CoherentReduction::Request& request,
      uint32_t rowBegin, uint32_t rowEnd) const {
    request.rows = rows_; request.columns = columns_; request.depth = bank.depth;
    request.beamCount = config_.beamCount;
    request.phaseTrials = bank.phaseTrials; request.minimumCoherence = config_.minimumCoherence;
    request.rootDepth = std::sqrt(double(bank.depth));
    if (rowBegin || rowEnd != rows_) {
      request.activeCells.reserve(uint64_t(rowEnd - rowBegin) * columns_);
      for (uint32_t row = rowBegin; row < rowEnd; ++row)
        for (uint32_t column = 0; column < columns_; ++column)
          request.activeCells.push_back(uint32_t(uint64_t(row) * columns_ + column));
    }
    for (uint32_t trial = 0; trial < bank.phaseTrials; ++trial) {
      request.offsetsHz[trial] = phaseOffsetHz(trial, bank.depth);
      const int index = !trial ? 0 : trial <= bank.depth ? int(trial) - int(bank.depth) - 1 : int(trial) - int(bank.depth);
      for (uint32_t age = 0; age < bank.depth; ++age)
        request.residualPhase[trial][age] = std::polar(1., config_.phaseDirection *
          2 * std::acos(-1.) * double(index) * age / double(2 * bank.depth));
    }
  }

  // All row views belong to this call's frame history. The worker consumes
  // immutable values in one synchronous submission; no native address escapes.
  struct DirectTile {
    using Complex = std::complex<double>;
    uint32_t columns;
    std::vector<Complex> nativeSamples, coefficients;
    std::vector<CoherentReduction::DirectFirSpan> spans;
    std::vector<const DirectProfile*> profiles;
    std::vector<std::vector<Complex>> repairRows;
    explicit DirectTile(uint32_t width) : columns(width) {}
    void append(const DirectProfile& profile, std::unordered_map<const Complex*, uint32_t>& ageOffsets,
        uint32_t outputBase) {
      const auto* native = profile.native(columns);
      const auto found = ageOffsets.emplace(native, uint32_t(nativeSamples.size()));
      if (found.second) {
        if (profile.correction) {
          for (uint32_t c = 0; c < columns; ++c) nativeSamples.push_back(native[c] * *profile.correction);
        } else nativeSamples.insert(nativeSamples.end(), native, native + columns);
      }
      int64_t firstTap = int64_t(profile.first);
      uint32_t coefficientBase = UINT32_MAX;
      if (profile.kernel) {
        firstTap += profile.kernel->firstOffset();
        coefficientBase = uint32_t(coefficients.size());
        const auto& weights = profile.kernel->weights();
        coefficients.insert(coefficients.end(), weights.begin(), weights.end());
      }
      if (firstTap < 0 || profile.first < 0 || profile.end <= profile.first || profile.end > int(columns) ||
          firstTap + profile.end - profile.first + (profile.kernel ? 15 : 0) > columns)
        throw std::logic_error("Direct coherent path escaped its immutable source row");
      spans.push_back({found.first->second + uint32_t(firstTap), outputBase + uint32_t(profile.first),
        uint32_t(profile.end - profile.first), coefficientBase});
      profiles.push_back(&profile);
    }
    const Complex* repair(size_t base, uint64_t& computed) {
      const auto row = base / columns;
      const auto& profile = *profiles.at(row);
      if (!profile.kernel && !profile.correction) return profile.native(columns);
      if (repairRows.empty()) repairRows.resize(profiles.size());
      auto& values = repairRows.at(row);
      if (values.empty()) {
        values.resize(columns);
        profile.materialize(columns, values.data());
        ++computed;
      }
      return values.data();
    }
  };

  static bool directFirHostArithmetic() {
    // The canonical complex FIR can be fused or evaluated with excess precision
    // in these builds. Keep its existing host path in that case.
#if defined(__FAST_MATH__) || defined(__NO_SIGNED_ZEROS__) || defined(__FMA__) || defined(__ARM_FEATURE_FMA) || FLT_EVAL_METHOD != 0
    return false;
#else
    volatile double tiny = std::numeric_limits<double>::denorm_min();
    volatile double normal = std::numeric_limits<double>::min();
    const double doubled = tiny + tiny, halved = normal * .5;
    uint64_t doubledBits = 0, halvedBits = 0;
    std::memcpy(&doubledBits, &doubled, sizeof(doubledBits));
    std::memcpy(&halvedBits, &halved, sizeof(halvedBits));
    return std::fegetround() == FE_TONEAREST && doubledBits == 2 && halvedBits == (uint64_t(1) << 51);
#endif
  }

  void reduceFractionalWithCapabilities(std::array<Bank, 3>& banks, const EvidenceWorkBudget* budget) {
    uint32_t maximumDepth = 0, totalDepth = 0, bankCount = 0;
    for (const auto& bank : banks) if (bank.ready && bank.terminalCells.empty()) {
      maximumDepth = bank.depth; totalDepth += bank.depth; ++bankCount;
    }
    if (!maximumDepth) return;
    std::array<const Frame*, 8> history{};
    for (uint32_t age = 0; age < maximumDepth; ++age) history[age] = &frames_[frames_.size() - 1 - age];
    const uint64_t motionRows = 2 * config_.dopplerMotionBins + 1;
    const uint64_t pathsPerRow = motionRows * (2 * config_.delayMotionBins + 1);
    auto* direct = dynamic_cast<CoherentReduction::DirectBackend*>(reduction_.get());
    if (config_.beamCount || !direct || !direct->directFirAvailable() || !directFirHostArithmetic())
      direct = nullptr;
    // Include interpolated scratch, the one copied source pool, all logical
    // upload prefixes, path capacity, output/active cells and indexed metadata.
    // At most 48 output rows survive a synchronous batch; no full-map cache.
    const uint64_t perRow = uint64_t(2 * maximumDepth + totalDepth) * motionRows * columns_ * sizeof(std::complex<double>) +
      bankCount * pathsPerRow * sizeof(CoherentReduction::Path) +
      bankCount * uint64_t(columns_) * 68 + maximumDepth * motionRows *
        (direct ? sizeof(DirectProfile) + 16 * sizeof(std::complex<double>) + 256 : 256);
    const uint32_t rowTile = uint32_t(std::min<uint64_t>(48,
      (CoherentReduction::maximumBytes / 2) / perRow));
    if (!rowTile) return;
    std::array<bool, 3> failed{};
    for (uint32_t begin = 0; begin < rows_; begin += rowTile) {
      if (budget) budget->check();
      const uint32_t count = std::min(rowTile, rows_ - begin);
      Bank* deepest = nullptr;
      for (size_t index = 0; index < banks.size(); ++index)
        if (banks[index].ready && banks[index].terminalCells.empty() && !failed[index]) deepest = &banks[index];
      if (!deepest) break;
      const auto started = std::chrono::steady_clock::now();
      std::array<CoherentReduction::Request, 3> requests;
      for (size_t index = 0; index < banks.size(); ++index)
        if (banks[index].ready && banks[index].terminalCells.empty() && !failed[index]) {
          initializeCapability(banks[index], requests[index], begin, begin + count);
          requests[index].paths.reserve(count * pathsPerRow);
        }
      // Age-major packing makes each depth an immutable prefix of one pool.
      // A shallower depth may need source rows whose older support is absent;
      // build its paths independently before taking the union of source rows.
      const uint64_t sourceCount = uint64_t(deepest->depth) * count * motionRows;
      std::vector<const std::complex<double>*> sources(sourceCount);
      std::vector<const DirectProfile*> deferred(direct ? sourceCount : 0);
      std::vector<uint64_t> offsets(sourceCount, UINT64_MAX);
      std::vector<PreparedRow> preparedRows; preparedRows.reserve(count);
      for (uint32_t local = 0; local < count; ++local) {
        const uint32_t row = begin + local;
        preparedRows.push_back(prepareRow(row, deepest->depth, history, budget, direct != nullptr));
        const auto& prepared = preparedRows.back();
        const auto rotations = phaseRotations(row, deepest->depth, history);
        for (size_t index = 0; index < banks.size(); ++index) {
          auto& bank = banks[index]; if (!bank.ready || !bank.terminalCells.empty() || failed[index]) continue;
          accountPreparation(bank, prepared, &bank != deepest);
          for (const auto& source : rowPaths(row, bank.depth, history, prepared)) {
            CoherentReduction::Path path;
            path.row = row; path.first = uint32_t(source.first); path.end = uint32_t(source.last);
            path.delayMotion = source.dc; path.dopplerMotion = source.dr; path.whiteNoiseGain = source.noiseGain;
            for (uint32_t age = 0; age < bank.depth; ++age) {
              const uint64_t key = (uint64_t(age) * count + local) * motionRows +
                (age ? uint32_t(source.dr + int(config_.dopplerMotionBins)) : 0u);
              if (direct) {
                const auto motion = uint32_t(source.dr + int(config_.dopplerMotionBins));
                deferred[key] = &prepared.deferred[uint64_t(motion) * deepest->depth + age];
              }
              sources[key] = source.values[age]; path.source[age] = key; path.shift[age] = source.shifts[age];
              path.phase[age] = rotations[source.dr + int(config_.dopplerMotionBins)][age] * source.rangePhase[age];
            }
            requests[index].paths.push_back(path);
          }
        }
      }
      using Complex = std::complex<double>;
      std::vector<Complex> samples;
      DirectTile tile(columns_);
      std::array<uint32_t, 8> prefix{};
      const auto poolRows = uint32_t(std::count_if(sources.begin(), sources.end(),
        [](const auto* source) { return source != nullptr; }));
      const uint64_t poolSize = uint64_t(poolRows) * columns_;
      if (poolSize > CoherentReduction::maximumBytes / sizeof(Complex))
        throw std::logic_error("Direct coherent tile exceeds sample address capacity");
      if (direct) {
        tile.spans.reserve(poolRows); tile.profiles.reserve(poolRows);
      } else samples.reserve(poolSize);
      uint32_t outputBase = 0;
      for (uint32_t age = 0; age < deepest->depth; ++age) {
        // One age has one immutable gauge. Different motion rows using the same
        // native spectrum need only one upload and one source-pilot correction.
        std::unordered_map<const Complex*, uint32_t> nativeOffsets;
        for (uint64_t key = uint64_t(age) * count * motionRows; key < uint64_t(age + 1) * count * motionRows; ++key) {
          if (!sources[key]) continue;
          offsets[key] = outputBase;
          if (direct) {
            tile.append(*deferred[key], nativeOffsets, outputBase);
          } else samples.insert(samples.end(), sources[key], sources[key] + columns_);
          outputBase += columns_;
        }
        prefix[age] = outputBase;
      }
      deepest->reductionPackedSamples += outputBase;
      CoherentReduction::Batch batch; std::vector<size_t> indices;
      CoherentReduction::DirectFirInput input{};
      for (size_t index = 0; index < banks.size(); ++index) {
        auto& bank = banks[index]; if (!bank.ready || !bank.terminalCells.empty() || failed[index]) continue;
        auto& request = requests[index];
        for (auto& path : request.paths) for (uint32_t age = 0; age < bank.depth; ++age)
          path.source[age] = offsets[path.source[age]];
        const auto logicalSamples = prefix[bank.depth - 1];
        if (direct) input.samplePrefixes[batch.size()] = logicalSamples;
        else request.borrowedSamples = {samples.data(), logicalSamples};
        bank.reductionRequestBytes += request.bytes(); bank.reductionRequestPaths += request.paths.size();
        bank.reductionRequestSamples += logicalSamples;
        batch.push_back(&request); indices.push_back(index);
      }
      if (direct) {
        if (++directFirGeneration_ == 0) throw std::overflow_error("Direct coherent transaction generation exhausted");
        input.generation = directFirGeneration_;
        input.spans = {tile.spans.data(), tile.spans.size()};
        input.sources = {tile.nativeSamples.data(), tile.nativeSamples.size()};
        input.coefficients = {tile.coefficients.data(), tile.coefficients.size()};
      } else CoherentReduction::validateBatch(batch);
      const auto prepared = std::chrono::steady_clock::now();
      if (config_.measureTiming) deepest->preparationMilliseconds +=
        std::chrono::duration<double, std::milli>(prepared - started).count();
      std::vector<CoherentReduction::Result> results;
      bool resident = false;
      CoherentReduction::DirectFirStatistics receipt{};
      if (direct) {
        try {
          CoherentReduction::validateDirectBatch(batch, input);
          for (auto index : indices) ++banks[index].directFirAttemptedTiles;
          results = direct->executeDirectBatch(batch, input, receipt);
          resident = receipt.batches == 1 && receipt.banks == batch.size() &&
            results.size() == batch.size() && std::all_of(results.begin(), results.end(),
            [](const auto& result) { return result.status == CoherentReduction::Status::completed; });
        } catch (const std::exception&) {}
        if (resident) {
          // One physical transfer receipt for a shared 2/4/8 submission.
          deepest->directFirInputBytes += receipt.inputBytes;
          deepest->directFirReducedReadbackBytes += receipt.reducedReadbackBytes;
        } else {
          // Reuse the original op1 when this tile is outside the device FIR
          // contract. No completed subset or partial output has been published.
          samples.resize(outputBase);
          for (size_t row = 0; row < tile.profiles.size(); ++row) {
            if (budget) budget->check();
            tile.profiles[row]->materialize(columns_, samples.data() + row * columns_);
          }
          for (auto index : indices) requests[index].borrowedSamples = {samples.data(), prefix[banks[index].depth - 1]};
          CoherentReduction::validateBatch(batch);
        }
      }
      if (!resident) {
        for (auto index : indices) ++banks[index].directFirHostPreparedTiles;
        results.clear();
        try { results = reduction_->executeBatch(batch); } catch (const std::exception&) {}
      }
      if (config_.measureTiming) deepest->reductionMilliseconds +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - prepared).count();
      // CPU ambiguity repair consumes the exact original arithmetic. Only rows
      // touched by a flagged cell are materialized, shared across ready banks.
      const std::function<const Complex*(size_t)> repairSource = [&](size_t base) {
        if (budget) budget->check();
        return tile.repair(base, deepest->directFirHostRepairProfiles);
      };
      for (size_t position = 0; position < indices.size(); ++position) {
        const auto index = indices[position]; auto& bank = banks[index]; const auto& request = requests[index];
        bank.gpuReductionStatus = results.size() == batch.size() ? results[position].status : CoherentReduction::Status::unavailable;
        std::vector<CoherentReduction::Cell> dense;
        if (bank.gpuReductionStatus == CoherentReduction::Status::completed &&
            (!materializeCapability(request, results[position], dense) || !repairAmbiguous(request, dense, resident ? &repairSource : nullptr)))
          bank.gpuReductionStatus = CoherentReduction::Status::numericalRejection;
        if (bank.gpuReductionStatus != CoherentReduction::Status::completed ||
            !acceptCapability(bank, request, {dense.data(), dense.size()}, budget)) {
          failed[index] = true; clearCapability(bank);
        } else if (resident) {
          ++bank.directFirResidentTiles; bank.directFirLastGeneration = input.generation;
        }
      }
    }
  }

  static uint64_t capabilityBytes(const CoherentReduction::Request& request) {
    // Retain the admitted 64-byte-per-cell capacity envelope even though the
    // common CPU/IPC/GPU layout now uses 56. Source/path layouts fit this bound.
    static_assert(sizeof(CoherentReduction::Cell) <= 64, "Coherent GPU cell storage allowance changed");
    return request.bytes() + uint64_t(request.rows) * request.columns *
      (64 - sizeof(CoherentReduction::Cell)) + 4096 +
      (request.samples.capacity() - request.samples.size()) * sizeof(std::complex<double>) +
      (request.paths.capacity() - request.paths.size()) * sizeof(CoherentReduction::Path) +
      (request.beams.capacity() - request.beams.size() +
       request.activeCells.capacity() - request.activeCells.size()) * sizeof(uint32_t);
  }

  bool prepareCapability(Bank& bank, const std::array<const Frame*, 8>& history,
      CoherentReduction::Request& request, const EvidenceWorkBudget* budget, uint64_t limit,
      uint32_t rowBegin = 0, uint32_t rowEnd = 0)
  {
    // Unsupported precision/features fall back only here. Histories and the
    // canonical CPU reduction remain untouched, including after GPU failure.
    if (!reduction_ || !reduction_->exactFloat64Available() ||
        !bank.terminalCells.empty() || uint64_t(rows_) * columns_ > CoherentReduction::maximumCells) return false;
    if (!rowEnd) rowEnd = rows_;
    if (rowBegin >= rowEnd || rowEnd > rows_) return false;
    initializeCapability(bank, request, rowBegin, rowEnd);
    const auto allocationLimit = limit;
    const auto overhead = capabilityBytes(request) - request.bytes();
    if (capabilityBytes(request) > limit) return false;
    limit -= overhead;
    const auto started = std::chrono::steady_clock::now();
    // Source histories already have a stable age/row address. An indexed
    // table avoids a tree lookup for every age of every motion path while
    // preserving the first-use packing order and exact source spans.
    std::vector<uint64_t> packed(uint64_t(bank.depth) * rows_, UINT64_MAX);
    const uint64_t maximumSamples = uint64_t(bank.depth) * rows_ * columns_;
    const uint64_t maximumPaths = uint64_t(rows_) * (2 * config_.dopplerMotionBins + 1) *
      (2 * config_.delayMotionBins + 1);
    if (!config_.interpolateDelay && request.bytes() + maximumSamples *
        (sizeof(std::complex<double>) + (config_.beamCount ? sizeof(uint32_t) : 0)) +
        maximumPaths * sizeof(CoherentReduction::Path) <= limit) {
      request.samples.reserve(maximumSamples);
      if (config_.beamCount) request.beams.reserve(maximumSamples);
      request.paths.reserve(maximumPaths);
    }
    for (uint32_t row = rowBegin; row < rowEnd; ++row) {
      if (budget) budget->check();
      const auto rotations = phaseRotations(row, bank.depth, history);
      const auto paths = rowPaths(row, bank.depth, history, budget);
      // Immutable history rows are packed once across all motion paths/rows.
      // Interpolated temporaries may reuse addresses; reset only that case.
      if (config_.interpolateDelay && config_.delayDriftPerHz)
        std::fill(packed.begin(), packed.end(), UINT64_MAX);
      for (const auto& source : paths.paths) {
        CoherentReduction::Path path;
        path.row = row; path.first = uint32_t(source.first); path.end = uint32_t(source.last);
        path.delayMotion = source.dc; path.dopplerMotion = source.dr; path.whiteNoiseGain = source.noiseGain;
        for (uint32_t age = 0; age < bank.depth; ++age) {
          const uint32_t older = uint32_t(int(row) - source.dr * int(age));
          auto& offset = packed[uint64_t(age) * rows_ + older];
          if (offset == UINT64_MAX) {
            if (request.bytes() + uint64_t(columns_) * (sizeof(std::complex<double>) + (config_.beamCount ? sizeof(uint32_t) : 0)) +
                sizeof(CoherentReduction::Path) > limit) return false;
            offset = request.samples.size();
            request.samples.insert(request.samples.end(), source.values[age], source.values[age] + columns_);
            if (config_.beamCount) request.beams.insert(request.beams.end(), source.beams[age], source.beams[age] + columns_);
          }
          path.source[age] = offset; path.shift[age] = source.shifts[age];
          path.phase[age] = rotations[source.dr + int(config_.dopplerMotionBins)][age] * source.rangePhase[age];
        }
        if (request.bytes() + sizeof(path) > limit) return false;
        request.paths.push_back(path);
      }
    }
    request.validate();
    if (capabilityBytes(request) > allocationLimit) return false;
    if (config_.measureTiming) bank.preparationMilliseconds +=
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return true;
  }
  bool compactGuidedCells(Bank& bank, CoherentReduction::Request& request) const {
    const auto guide = request.guideValues(); const auto paths = request.pathValues();
    const auto beams = request.beamValues(); const uint64_t denseCount = uint64_t(request.rows) * request.columns;
    if (guide.size() != denseCount) return false;
    const uint32_t delayWidth = 2 * config_.delayMotionBins + 1;
    const uint32_t motionCount = delayWidth * (2 * config_.dopplerMotionBins + 1);
    request.activeCells.clear(); request.activeCells.reserve(denseCount);
    uint64_t beamSupported = 0, motionSupported = 0;
    size_t first = 0;
    for (uint32_t row = 0; row < request.rows; ++row) {
      while (first < paths.size() && paths[first].row < row) ++first;
      std::array<std::vector<const CoherentReduction::Path*>, 165> byMotion{};
      for (size_t at = first; at < paths.size() && paths[at].row == row; ++at) {
        const auto& path = paths[at];
        const int64_t delay = int64_t(path.delayMotion) + config_.delayMotionBins;
        const int64_t doppler = int64_t(path.dopplerMotion) + config_.dopplerMotionBins;
        if (delay < 0 || doppler < 0 || delay >= delayWidth ||
            uint64_t(doppler) * delayWidth + delay >= motionCount) return false;
        byMotion[uint64_t(doppler) * delayWidth + delay].push_back(&path);
      }
      for (uint32_t column = 0; column < request.columns; ++column) {
        const uint64_t cell = uint64_t(row) * request.columns + column;
        const uint32_t word = guide[cell]; if (word & 0x10000u) continue;
        ++motionSupported;
        const int32_t delay = int8_t(word & 0xffu), doppler = int8_t((word >> 8) & 0xffu);
        const int64_t delayAt = int64_t(delay) + config_.delayMotionBins;
        const int64_t dopplerAt = int64_t(doppler) + config_.dopplerMotionBins;
        if (delayAt < 0 || dopplerAt < 0 || delayAt >= delayWidth ||
            uint64_t(dopplerAt) * delayWidth + delayAt >= motionCount) continue;
        const auto& candidates = byMotion[uint64_t(dopplerAt) * delayWidth + delayAt];
        const auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto* path) {
          return column >= path->first && column < path->end;
        });
        if (found == candidates.end()) continue;
        const auto& path = **found;
        if (request.beamCount) {
          const uint32_t beam = beams[path.source[0] + column + path.shift[0]];
          bool stable = beam != 0;
          for (uint32_t age = 1; age < request.depth && stable; ++age)
            stable = beams[path.source[age] + column + path.shift[age]] == beam;
          if (!stable) continue;
          ++beamSupported;
        }
        request.activeCells.push_back(uint32_t(cell));
      }
    }
    bank.guidedMotionCells = motionSupported;
    bank.guidedBeamCells = request.beamCount ? beamSupported : motionSupported;
    bank.guidedSupportedCells = request.activeCells.size();
    if (request.activeCells.empty()) return false;
    if (request.activeCells.size() == denseCount) request.activeCells.clear();
    return true;
  }

  static bool materializeCapability(const CoherentReduction::Request& request,
      const CoherentReduction::Result& result, std::vector<CoherentReduction::Cell>& cells) {
    const auto values = result.values();
    try { values.validate(); } catch (const std::invalid_argument&) { return false; }
    const auto active = request.activeValues();
    const uint64_t expected = active.empty() ?
      uint64_t(request.rows) * request.columns : active.size();
    if (values.size() != expected) return false;
    cells.assign(values.begin(), values.end());
    return true;
  }

  bool repairAmbiguous(const CoherentReduction::Request& request,
      std::vector<CoherentReduction::Cell>& cells,
      const std::function<const std::complex<double>*(size_t)>* directSource = nullptr) {
    const auto active = request.activeValues();
    const uint64_t expected = active.empty() ?
      uint64_t(request.rows) * request.columns : active.size();
    if (cells.size() != expected) return false;
    const auto paths = request.pathValues(); const auto samples = request.sampleValues();
    const auto beams = request.beamValues(); const auto guide = request.guideValues();
    // Keep compact GPU output compact. Expanding every 48-row partition into
    // a whole 601 x 1261 map caused gigabytes of zero-fill/copy traffic per
    // CPI. Active identity provides the exact global address for validation.
    const auto indexAt = [&](uint64_t local) { return active.empty() ? local : active[local]; };
    PhaseTransform* transform = nullptr;
    for (uint64_t local = 0; local < cells.size();) {
      if (!cells[local].reserved) { ++local; continue; }
      if (cells[local].reserved != 1) return false;
      if (request.phaseTrials > 1 && !transform) transform = phaseTransform(request.depth);
      const uint64_t index = indexAt(local);
      const uint32_t row = uint32_t(index / request.columns);
      const uint32_t begin = uint32_t(index % request.columns) / tile * tile;
      const uint32_t count = std::min(tile, request.columns - begin);
      const uint64_t firstCell = uint64_t(row) * request.columns + begin;
      std::array<uint64_t, tile> outputAt{};
      std::array<uint8_t, tile> activeRepair{};
      std::array<double, tile> best; best.fill(-1);
      while (local < cells.size() && indexAt(local) < firstCell + count) {
        if (cells[local].reserved) {
          if (cells[local].reserved != 1) return false;
          const uint32_t c = uint32_t(indexAt(local) - firstCell);
          outputAt[c] = local; activeRepair[c] = 1; cells[local] = {};
        }
        ++local;
      }
      const auto firstPath = std::lower_bound(paths.begin(), paths.end(), row,
        [](const auto& path, uint32_t value) { return path.row < value; });
      for (auto at = firstPath; at != paths.end() && at->row == row; ++at) {
        const auto& source = *at;
        const int first = int(std::max(begin, source.first) - begin);
        const int last = int(std::min(begin + count, source.end)) - int(begin);
        if (first >= last) continue;
        auto usable = activeRepair;
        bool any = false;
        for (int c = first; c < last; ++c) {
          if (!guide.empty()) {
            const uint32_t motion = guide[firstCell + c];
            usable[c] &= !(motion & 0x10000u) &&
              (motion & 255u) == (uint32_t(source.delayMotion) & 255u) &&
              ((motion >> 8u) & 255u) == (uint32_t(source.dopplerMotion) & 255u);
          }
          any |= usable[c] != 0;
        }
        if (!any) continue;
        Path path;
        for (uint32_t age = 0; age < request.depth; ++age) {
          path.values[age] = directSource ? (*directSource)(source.source[age]) : samples.data() + source.source[age];
          path.shifts[age] = source.shift[age];
          if (request.beamCount) path.beams[age] = beams.data() + source.source[age];
        }
        const auto peaks = reducePathTile(request.depth, request.phaseTrials, request.beamCount,
          request.minimumCoherence, path, source.phase, begin, first, last, usable, transform);
        for (int c = first; c < last; ++c) {
          const auto& peak = peaks[c];
          if (peak.power < 0) continue;
          const double amplitude = std::sqrt(peak.power / double(request.depth)) * peak.scale;
          if (!std::isfinite(amplitude) || amplitude <= best[c]) continue;
          best[c] = amplitude;
          auto& output = cells[outputAt[c]];
          output.amplitude = peak.sum / request.rootDepth * peak.scale;
          output.coherence = std::min(1., peak.coherence);
          output.phaseOffsetHz = request.offsetsHz[peak.trial];
          output.whiteNoiseGain = source.whiteNoiseGain;
          output.delayMotion = source.delayMotion; output.dopplerMotion = source.dopplerMotion;
          output.valid = 1;
        }
      }
      for (uint32_t c = 0; c < count; ++c) if (activeRepair[c]) {
        const auto& output = cells[outputAt[c]];
        if (output.valid && (!std::isfinite(output.amplitude.real()) ||
            !std::isfinite(output.amplitude.imag()))) return false;
      }
    }
    return true;
  }
  bool acceptCapability(Bank& bank, const CoherentReduction::Request& request,
      CoherentReduction::View<CoherentReduction::Cell> cells, const EvidenceWorkBudget* budget) {
    const auto started = std::chrono::steady_clock::now();
    try { cells.validate(); } catch (const std::invalid_argument&) {
      bank.gpuReductionStatus = CoherentReduction::Status::numericalRejection; return false;
    }
    const auto active = request.activeValues();
    const auto guide = request.guideValues();
    const uint64_t expected = active.empty() ? uint64_t(rows_) * columns_ : active.size();
    std::atomic<bool> valid{cells.size() == expected};
    std::atomic<uint64_t> checks{0};
    uint32_t firstRow = 0, lastRow = rows_;
    if (!active.empty()) {
      firstRow = active.front() / columns_;
      lastRow = active.back() / columns_ + 1;
    }
    const bool contiguous = !active.empty() &&
      uint64_t(active.back()) - active.front() + 1 == active.size();
    // Both passes visit each row in increasing column order. Locate its first
    // sparse entry once and then consume the validated, strictly ordered list.
    const auto cellsForRow = [&](size_t row) {
      size_t sparse = 0;
      if (!active.empty() && !contiguous)
        sparse = size_t(std::lower_bound(active.begin(), active.end(), uint32_t(row * columns_)) - active.begin());
      return [&, sparse](uint64_t index) mutable -> const CoherentReduction::Cell* {
        if (active.empty()) return &cells[index];
        if (contiguous)
          return index >= active.front() && index <= active.back() ? &cells[index - active.front()] : nullptr;
        if (sparse == active.size() || active[sparse] != index) return nullptr;
        return &cells[sparse++];
      };
    };
    const auto eachRow = [&](const std::function<void(size_t)>& work) {
      if (budget && budget->executor) budget->forEach(lastRow - firstRow,
        [&](size_t row) { work(firstRow + row); });
      else for (uint32_t row = firstRow; row < lastRow; ++row) {
        if (budget) budget->check();
        work(row);
      }
    };
    const auto validateRow = [&](size_t row) {
      if (!valid.load(std::memory_order_relaxed)) return;
      // One tiny canonical motion table per active row replaces two global
      // binary searches and a linear path scan for every accepted cell.
      std::array<std::vector<const CoherentReduction::Path*>, 165> byMotion{};
      const uint32_t delayWidth = 2 * config_.delayMotionBins + 1;
      const auto first = std::lower_bound(request.paths.begin(), request.paths.end(), row,
        [](const auto& path, size_t value) { return path.row < value; });
      const auto key = [&](int32_t delay, int32_t doppler) {
        return uint32_t(doppler + int32_t(config_.dopplerMotionBins)) * delayWidth +
          uint32_t(delay + int32_t(config_.delayMotionBins));
      };
      for (auto at = first; at != request.paths.end() && at->row == row; ++at) {
        if (std::abs(int64_t(at->delayMotion)) > config_.delayMotionBins ||
            std::abs(int64_t(at->dopplerMotion)) > config_.dopplerMotionBins) { valid = false; return; }
        byMotion[key(at->delayMotion, at->dopplerMotion)].push_back(&*at);
      }
      auto cellAt = cellsForRow(row);
      uint64_t rowChecks = 0;
      for (uint32_t column = 0; column < columns_; ++column) {
        const auto* selected = cellAt(row * columns_ + column);
        if (!selected) continue;
        const auto& cell = *selected;
        if (cell.valid > 1 || cell.reserved) { valid = false; return; }
        if (!cell.valid) continue;
        if (!guide.empty()) {
          const auto motion = guide[row * columns_ + column];
          if ((motion & 0x10000u) || (motion & 255u) != (uint32_t(cell.delayMotion) & 255u) ||
              ((motion >> 8u) & 255u) != (uint32_t(cell.dopplerMotion) & 255u)) {
            valid = false; return;
          }
        }
        if (!std::isfinite(cell.amplitude.real()) || !std::isfinite(cell.amplitude.imag()) ||
            !std::isfinite(cell.coherence) || cell.coherence < config_.minimumCoherence || cell.coherence > 1 ||
            !std::isfinite(cell.whiteNoiseGain) || cell.whiteNoiseGain <= 0 ||
            std::abs(int64_t(cell.delayMotion)) > config_.delayMotionBins ||
            std::abs(int64_t(cell.dopplerMotion)) > config_.dopplerMotionBins ||
            std::find(request.offsetsHz.begin(), request.offsetsHz.begin() + bank.phaseTrials, cell.phaseOffsetHz) ==
              request.offsetsHz.begin() + bank.phaseTrials) { valid = false; return; }
        ++rowChecks;
        const auto& candidates = byMotion[key(cell.delayMotion, cell.dopplerMotion)];
        const auto foundPath = std::find_if(candidates.begin(), candidates.end(), [&](const auto* path) {
          return column >= path->first && column < path->end;
        });
        const auto* path = foundPath == candidates.end() ? nullptr : *foundPath;
        if (!path || path->whiteNoiseGain != cell.whiteNoiseGain) {
          valid = false; return;
        }
        // A conventional request carries per-sample selected-beam identities.
        // A spatial request has already projected every age through the same
        // newest-CPI physical beam and therefore deliberately carries none.
        if (request.beamCount) {
          const auto newest = request.beams[path->source[0] + column + path->shift[0]];
          if (!newest) { valid = false; return; }
          for (uint32_t age = 1; age < bank.depth; ++age)
            if (request.beams[path->source[age] + column + path->shift[age]] != newest) { valid = false; return; }
        }
      }
      checks.fetch_add(rowChecks, std::memory_order_relaxed);
    };
    eachRow(validateRow);
    const auto admitted = std::chrono::steady_clock::now();
    bank.admissionPathChecks += checks.load(); bank.admissionIndexedPaths += request.paths.size();
    if (config_.measureTiming) bank.admissionMilliseconds += std::chrono::duration<double, std::milli>(admitted - started).count();
    if (!valid.load()) { bank.gpuReductionStatus = CoherentReduction::Status::numericalRejection; return false; }
    // Commit only after complete validation. A failed/partial GPU output never
    // mixes with CPU cells or advances history a second time.
    eachRow([&](size_t row) {
      auto cellAt = cellsForRow(row);
      for (uint32_t column = 0; column < columns_; ++column) {
        const size_t index = row * columns_ + column;
        const auto* selected = cellAt(index); if (!selected) continue;
        const auto& cell = *selected;
        if (!cell.valid) continue;
        bank.map->data[row][column] = cell.amplitude;
        bank.valid[index] = 1; bank.coherence[index] = cell.coherence;
        bank.motion[index] = {int8_t(cell.delayMotion), int8_t(cell.dopplerMotion)};
        bank.dopplerOffsetHz[index] = cell.phaseOffsetHz; bank.whiteRangeNoiseGain[index] = cell.whiteNoiseGain;
      }
    });
    if (config_.measureTiming) bank.commitMilliseconds +=
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - admitted).count();
    bank.gpuReductionExecuted = true;
    return true;
  }

  PhaseTransform* phaseTransform(uint32_t depth, uint32_t worker = 0) {
    auto& cached = transforms_[worker][depth == 2 ? 0 : depth == 4 ? 1 : 2];
    if (!cached) cached = std::make_unique<PhaseTransform>(depth, config_.phaseDirection);
    return cached.get();
  }
  struct PathPeak {
    std::complex<double> sum{};
    double power = -1, coherence = 0, scale = 0;
    uint32_t trial = 0;
  };
  // The ordinary CPU bank and ambiguous GPU cells share normalization, FFTW
  // execution, threshold decisions and canonical residual-trial ordering.
  static std::array<PathPeak, tile> reducePathTile(uint32_t depth, uint32_t phaseTrials,
      uint32_t beamCount, double minimumCoherence, const Path& path,
      const std::array<std::complex<double>, 8>& phases, uint32_t begin,
      int first, int last, std::array<uint8_t, tile> usable, PhaseTransform* transform) {
    std::array<std::array<double, tile>, 8> real, imaginary;
    std::array<double, tile> scale{}, power{}, sumReal, sumImaginary;
    std::array<PathPeak, tile> peaks{};
    for (uint32_t age = 0; age < depth; ++age) {
      const auto* source = path.values[age] + int(begin) + first + path.shifts[age];
      for (int c = first; c < last; ++c)
        scale[c] = std::max(scale[c], std::max(std::abs(source[c - first].real()), std::abs(source[c - first].imag())));
      if (beamCount)
        for (int c = first; c < last; ++c) {
          const auto newest = path.beams[0][int(begin) + c + path.shifts[0]];
          usable[c] &= newest && path.beams[age][int(begin) + c + path.shifts[age]] == newest;
        }
    }
    for (uint32_t age = 0; age < depth; ++age) {
      const auto* source = path.values[age] + int(begin) + first + path.shifts[age];
      for (int c = first; c < last; ++c) {
        const double divisor = scale[c] > 0 ? scale[c] : 1.;
        real[age][c] = source[c - first].real() / divisor;
        imaginary[age][c] = source[c - first].imag() / divisor;
        power[c] += real[age][c] * real[age][c] + imaginary[age][c] * imaginary[age][c];
      }
    }
    if (transform) {
      std::fill(transform->values.begin(), transform->values.end(), std::complex<double>{});
      for (uint32_t age = 0; age < depth; ++age)
        for (int c = first; c < last; ++c)
          transform->values[age * tile + c] = std::complex<double>{real[age][c], imaginary[age][c]} * phases[age];
      fftw_execute(transform->plan);
    }
    for (uint32_t trial = 0; trial < phaseTrials; ++trial) {
      sumReal.fill(0); sumImaginary.fill(0);
      if (transform) {
        const int index = !trial ? 0 : trial <= depth ? int(trial) - int(depth) - 1 : int(trial) - int(depth);
        const auto bin = uint32_t((index + int(phaseTrials)) % int(phaseTrials));
        for (int c = first; c < last; ++c) {
          const auto z = transform->values[bin * tile + c];
          sumReal[c] = z.real(); sumImaginary[c] = z.imag();
        }
      } else for (uint32_t age = 0; age < depth; ++age)
        for (int c = first; c < last; ++c) {
          sumReal[c] += real[age][c] * phases[age].real() - imaginary[age][c] * phases[age].imag();
          sumImaginary[c] += real[age][c] * phases[age].imag() + imaginary[age][c] * phases[age].real();
        }
      for (int c = first; c < last; ++c) {
        if (!usable[c] || !(power[c] > 0)) continue;
        const double sumPower = sumReal[c] * sumReal[c] + sumImaginary[c] * sumImaginary[c];
        const double coherence = sumPower / (double(depth) * power[c]);
        if (coherence < minimumCoherence || coherence > 1 + 1e-9 || sumPower <= peaks[c].power) continue;
        peaks[c] = {{sumReal[c], sumImaginary[c]}, sumPower, coherence, scale[c], trial};
      }
    }
    return peaks;
  }

  void accumulate(Bank& bank, uint32_t row,
    const std::vector<Path>& paths, const Rotations& rotations, const EvidenceWorkBudget* budget,
    uint32_t worker = 0)
  {
    // Contiguous columns let the compiler vectorize the bounded reductions.
    // Each cell retains newest-to-oldest addition and dr/dc/trial tie order.
    const double rootDepth = std::sqrt(double(bank.depth));
    auto* transform = config_.refineDopplerPhase ? phaseTransform(bank.depth, worker) : nullptr;
    for (uint32_t begin = 0; begin < columns_; begin += tile) {
      if (budget) budget->check();
      const uint32_t count = std::min(tile, columns_ - begin);
      if (!bank.terminalCells.empty()) {
        const uint64_t firstCell = uint64_t(row) * columns_ + begin;
        const auto at = std::lower_bound(bank.terminalCells.begin(), bank.terminalCells.end(), firstCell);
        if (at == bank.terminalCells.end() || *at >= firstCell + count) continue;
      }
      std::array<double, tile> best; best.fill(-1);
      for (const auto& path : paths) {
        const int first = std::max(int(begin), path.first) - int(begin);
        const int last = std::min(int(begin + count), path.last) - int(begin);
        if (first >= last) continue;
        std::array<std::complex<double>, 8> phases{};
        for (uint32_t age = 0; age < bank.depth; ++age)
          phases[age] = rotations[path.dr + int(config_.dopplerMotionBins)][age] * path.rangePhase[age];
        std::array<uint8_t, tile> usable; usable.fill(1);
        const auto peaks = reducePathTile(bank.depth, bank.phaseTrials, config_.beamCount,
          config_.minimumCoherence, path, phases, begin, first, last, usable, transform);
        for (int c = first; c < last; ++c) {
          const auto& peak = peaks[c];
          if (peak.power < 0) continue;
          const double amplitude = std::sqrt(peak.power / double(bank.depth)) * peak.scale;
          if (!std::isfinite(amplitude) || amplitude <= best[c]) continue;
          best[c] = amplitude;
          const uint64_t cell = uint64_t(row) * columns_ + begin + c;
          const auto storage = evidenceStorageIndex(bank.terminalCells, cell);
          if (storage == UINT64_MAX) continue;
          bank.map->data[bank.terminalCells.empty() ? row : 0][bank.terminalCells.empty() ? begin + c : storage] =
            peak.sum / rootDepth * peak.scale;
          bank.valid[storage] = 1; bank.coherence[storage] = std::min(1., peak.coherence);
          bank.motion[storage] = {int8_t(path.dc), int8_t(path.dr)};
          bank.dopplerOffsetHz[storage] = phaseOffsetHz(peak.trial, bank.depth);
          bank.whiteRangeNoiseGain[storage] = path.noiseGain;
        }
      }
    }
  }

  Config config_;
  std::shared_ptr<CoherentReduction::Backend> reduction_;
  uint32_t rows_ = 0, columns_ = 0;
  std::deque<int> delay_; std::deque<double> doppler_;
  const char* fixedAxisRefusal_ = "fixed_projection_geometry_exceeds_offline_capacity";
  const char* trajectoryAxisRefusal_ = "Causal continuous trajectory geometry invalid";
  const char* nativeDftAxisRefusal_ = "Causal fractional Doppler requires complete native DFT geometry";
  double trajectorySpacing_ = 0, nativeDftSpacing_ = 0;
  int firstSourceColumn_ = 0;
  std::deque<Frame> frames_;
  uint64_t lockedHopSamples_ = 0;
  uint64_t causalGeneration_ = 0, directFirGeneration_ = 0;
  uint64_t projectionSourceGeneration_ = nextProjectionSourceToken();
  std::string projectionSourceConditioning_;
  std::vector<std::array<std::unique_ptr<PhaseTransform>, 3>> transforms_{1};
  std::unique_ptr<utility::FixedExecutor> cpuExecutor_;
};

/// Descriptor-only resident facade. The enclosed history cannot escape to a
/// CPU sampling method: its public consumers are plan admission and geometry.
class CoherentPathEvidence::ResidentGeometry {
  CoherentPathEvidence owner_;
  matched_cfar::FrameStamp last_{};
  struct BankCache {
    // Axes, configuration and sample rate cannot change without reset. Exact
    // adjacent sample hops and the physical storage layout complete the key.
    std::array<uint64_t,8> ageSamples{};
    std::array<uint32_t,8> rowStride{},channelStride{};
    uint32_t pilotMask=0,channels=0;
    matched_cfar::DescriptorPlan plan;
  };
  mutable std::array<BankCache,3> caches_;
public:
  explicit ResidentGeometry(Config config):owner_(std::move(config)) {}
  void reset() {owner_.reset(); last_={}; caches_={};}
  void admit(const matched_cfar::FrameStamp& stamp,uint32_t rate,const std::deque<int>& delay,
      const std::deque<double>& doppler,uint32_t spatialChannels,const std::vector<std::complex<double>>& beamWeights,
      const SourcePilot* pilot=nullptr,bool deviceSpatial=false) {
    const uint64_t nr=doppler.size(),nc=delay.size();
    if(!stamp.valid() || stamp.batch || !nr || !nc || nr>CoherentReduction::maximumCells ||
        nc>4096 || nr*nc>CoherentReduction::maximumCells || spatialChannels>8 ||
        bool(spatialChannels)!=bool(owner_.config_.beamCount) ||
        (deviceSpatial && !spatialChannels) ||
        beamWeights.size()!=(deviceSpatial?0u:uint64_t(spatialChannels)*owner_.config_.beamCount) ||
        (last_.valid() && (last_.lane!=stamp.lane || last_.plan!=stamp.plan)) ||
        std::any_of(beamWeights.begin(),beamWeights.end(),[](auto z){return !std::isfinite(z.real()) || !std::isfinite(z.imag());}))
      throw std::invalid_argument("Matched resident metadata contract differs");
    owner_.validateHistoryGeometry(uint32_t(nr),uint32_t(nc),delay,doppler,stamp.epoch,stamp.sequence,stamp.firstSample,rate);
    for(size_t c=1;c<nc;++c) if(int64_t(delay[c])!=int64_t(delay[c-1])+1)
      throw std::invalid_argument("Matched resident delay axis differs");
    for(size_t r=1;r<nr;++r) if(!(doppler[r]>doppler[r-1]))
      throw std::invalid_argument("Matched resident Doppler axis differs");
    if(owner_.config_.delayDriftPerHz) track_before_detect::validateDelayDrift(owner_.config_.delayDriftPerHz,
      std::vector<double>(doppler.begin(),doppler.end()));
    Frame frame{};frame.deviceSpatial=deviceSpatial;frame.residentStamp=stamp; frame.residentGeometry=true; frame.epoch=stamp.epoch; frame.sequence=stamp.sequence;
    frame.firstSample=stamp.firstSample; frame.endSample=stamp.endSample; frame.sampleRateHz=rate;
    frame.spatialChannels=spatialChannels; frame.spatialBeams=owner_.config_.beamCount; frame.spatialWeights=beamWeights;
    if(pilot) {
      if(pilot->identity.empty() || !std::isfinite(pilot->correction.real()) || !std::isfinite(pilot->correction.imag()) ||
          std::abs(std::norm(pilot->correction)-1.)>1e-12)
        throw std::invalid_argument("Coherent source pilot contract invalid");
      frame.sourcePilot=*pilot;
    }
    owner_.commitHistoryFrame(std::move(frame),uint32_t(nr),uint32_t(nc),delay,doppler); last_=stamp;
  }
  FixedPlan fixedPlan() const {return owner_.fixedHypothesisPlan();}
  matched_cfar::DescriptorPlan descriptorPlan(uint32_t depth,uint32_t guard,uint32_t training,
      const std::vector<double>& alpha,const MatchedNativeAperture& aperture,
      const EvidenceWorkBudget* budget=nullptr) const {
    if(!last_.valid() || std::memcmp(&aperture.stamp,&last_,sizeof(last_)))
      throw std::invalid_argument("Matched resident metadata endpoint differs");
    if((depth!=2 && depth!=4 && depth!=8) || owner_.frames_.size()<depth)
      throw std::invalid_argument("Matched resident bank aperture unavailable");
    auto& saved=caches_[depth==2?0:depth==4?1:2];
    std::array<uint64_t,8> hops{};
    std::array<uint32_t,8> rs{},cs{};
    uint32_t mask=0;
    for(uint32_t age=0;age<depth;++age) {
      const auto& f=owner_.frames_[owner_.frames_.size()-1-age];
      hops[age]=last_.firstSample-f.firstSample;
      rs[age]=aperture.rowStride[age];cs[age]=aperture.channelStride[age];
      if(!f.spatialChannels && f.sourcePilot)mask|=1u<<age;
    }
    const bool same=saved.ageSamples==hops && saved.rowStride==rs && saved.channelStride==cs &&
      saved.pilotMask==mask && saved.channels==aperture.channels;
    auto plan=owner_.matchedDescriptorPlan(depth,guard,training,alpha,aperture,budget,same?&saved.plan:nullptr);
    saved.ageSamples=hops;saved.rowStride=rs;saved.channelStride=cs;
    saved.pilotMask=mask;saved.channels=aperture.channels;saved.plan=plan;
    return plan;
  }
};

} // namespace blah2::integration

#endif
