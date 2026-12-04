#pragma once

#include "process/integration/CoherentPathEvidence.h"
#include "process/integration/RangeMigrationReplay.h"
#include "capture/Sha256.h"
#include "process/integration/DirectPathCoherentReplay.h"
#include "process/ambiguity/GpuResidentWire.h"
#include "capture/Recording.h"
#include "process/pipeline/CanonicalRadar.h"
#include "process/detection/CoherentCfarUnion.h"

#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

namespace blah2::integration {

// Replay-only adapter from actual complex channel CAFs to the existing path
// integrator. One immutable, unit-norm spatial hypothesis owns each instance.
// The accepted power map is borrowed unchanged; coherent scores are a separate
// uncalibrated statistic and must never be fed into its Gamma(L) CFAR threshold.
class DirectPathCoherentExperiment {
public:
  using Complex = std::complex<double>;
  using ComplexMap = Map<Complex>;
  static constexpr const char* dyadicAuditSelectionPolicy =
    "frozen-native-nc8-motion-fixed-projection-zero-residual-phase-v1";
  static constexpr const char* dyadicPhaseFamilyPolicy = "fixed-nc8-all-16-residual-phases-v1";
  struct Config {
    CoherentPathEvidence::Config temporal;
    std::vector<uint32_t> channelIds;
    std::vector<Complex> spatialCoefficients; // z = sum(coefficient[c] * CAF[c]).
    // Physical pilot gauge, not a CAF projection channel. A dedicated raw
    // reference is intentionally absent from surveillance channelIds.
    uint32_t anchorChannelId = 0;
    uint32_t declaredSpatialTrials = 1;
    bool selectedBeamProjection = false; // Canonical cellwise beam maximum, not a fixed linear projection.
    // Offline paired experiment only: derive the noncoherent statistic from
    // this exact fixed complex projection instead of resident beam-max power.
    bool matchedProjectionPower = false;
    uint64_t maximumCells = 65536;
    double minimumPilotCoherence = .25; // Squared normalized correlation.
    uint32_t fallbackBeamCount = 0, fallbackBeamTolerance = UINT32_MAX;
    std::vector<double> migrationRates; // Reader-only immutable intra-CPI trials.
    // Bound by the canonical migration adapter before constructing each history.
    uint32_t migrationRateIndex = UINT32_MAX, migrationRateCount = 0;
    double migrationRate = 0;
    std::string upstreamPlanSha256;
    std::optional<detection::CoherentCfarUnion::Config> fixedHypothesisCfar;
    // Frozen before audit history construction from native current/NC power.
    // The audit observes exactly this sequence; it never nominates detections.
    struct FixedAudit {
      std::vector<uint64_t> cells;
      uint64_t sequence = 0;
      std::string snapshotSha256, inputSha256;
      std::vector<double> curvatureRates{}; // Explicit residual Hz/s, zero first; replay audit only.
      // Aligned with cells and frozen before replay from native NC8 motion;
      // physical projection and residual phase stay fixed across segments.
      std::vector<CoherentPathEvidence::FixedHypothesis> dyadicHypotheses{};
      // Offline ablation: enumerate all 16 phase trials on each frozen NC8
      // trajectory. No child refits, winner publication or null calibration.
      bool dyadicPhaseFamily = false;
      std::vector<CoherentPathEvidence::TrajectoryTrial> trajectoryTrials{};
    };
    std::optional<FixedAudit> fixedHypothesisAudit;
  };
  struct ProducerIdentity {
    uint32_t rateIndex = UINT32_MAX, rateCount = 0;
    double rate = 0;
    bool rateCorrectedFallback = false;
    uint64_t perRateTrials = 0, combinedTrials = 0;
    std::string configurationSha256, upstreamPlanSha256;
  };
  struct Frame {
    uint64_t captureEpoch = 0, sequence = 0;
    uint64_t firstSample = 0, endSample = 0; // Exact [first,end) capture range.
    uint64_t tuningHz = 0, gainCalibrationEpoch = 0;
    uint32_t sampleRateHz = 0;
    bool samplePositionAvailable = false, inputValid = false;
    bool gainCalibrationEpochAvailable = false; // Live acquisition epochs may truthfully begin at zero.
  };
  struct Pilot {
    Frame frame;
    uint32_t anchorChannelId = 0;
    Complex normalizedCorrelation{};
    double coherence = 0;
  };
  struct Result {
    std::array<CoherentPathEvidence::Bank, 3> banks;
    TemporalEvidence::Result noncoherent;
    double noncoherentMilliseconds = 0, coherentMilliseconds = 0;
    std::optional<detection::CoherentCfarUnion::Result> fixedHypothesisCfar;
    std::optional<detection::CoherentCfarUnion::AuditResult> fixedHypothesisAudit;
    // Exact newest-first capture ranges for either selected family. Overlap
    // between rolling banks remains visible to the shared ConfirmationLedger.
    std::array<Frame, 8> sources{};
    uint32_t sourceCount = 0;
    const ComplexMap* powerFallback = nullptr; // Borrowed real FP64 power, not amplitude.
    std::string reason;
    const ProducerIdentity& producer() const { return producer_; }
    uint64_t declaredPerCellTrials = 0;
    // Calibration includes path/beam maxima, depths, pilot and target-coherence
    // gates, and fallback family. A trial count alone does not establish PFA.
    bool nullCalibrated = false;
    bool usePowerFallback(std::size_t bank, uint64_t cell) const {
      return bank >= banks.size() || !banks[bank].lineageAt(cell).depth;
    }
    struct Cell {
      Complex amplitude{};
      double power = 0;
      EvidenceLineage lineage;
      bool coherent = false;
      bool valid = false;
    };
    // Independent uncalibrated families. Consumers must not compare raw power
    // or replace NC merely because a coherent path is numerically available.
    Cell coherentAt(std::size_t bank, uint64_t cell) const {
      if (usePowerFallback(bank, cell)) return {};
      const auto lineage = banks[bank].lineageAt(cell);
      if (!lineage.depth) return {};
      const auto columns = banks[bank].map->get_nCols();
      const auto storage = evidenceStorageIndex(banks[bank].terminalCells, cell);
      const auto value = banks[bank].map->data[storage / columns][storage % columns];
      const double power = std::norm(value);
      return std::isfinite(power) ? Cell{value, power, lineage, true, true} : Cell{};
    }
    Cell noncoherentAt(std::size_t bank, uint64_t cell) const {
      if (bank >= banks.size()) return {};
      const auto& fallback = noncoherent.banks[bank + 1];
      auto lineage = fallback.lineageAt(cell);
      if (!lineage.depth) return {};
      attachRanges(lineage);
      const auto columns = fallback.map->get_nCols();
      return {fallback.map->data[cell / columns][cell % columns],
        fallback.detectorPower[cell], lineage, false, true};
    }
    // Legacy availability-based view, not a maximum or a calibrated detector.
    // Retained for exact frozen replay compatibility; new comparisons retain
    // both families and calibrate their full joint statistic independently.
    Cell hybridAt(std::size_t bank, uint64_t cell) const {
      const auto coherent = coherentAt(bank, cell);
      return coherent.valid ? coherent : noncoherentAt(bank, cell);
    }
  private:
    friend class DirectPathCoherentExperiment;
    ProducerIdentity producer_; // Writable only by the immutable producing owner.
    void attachRanges(EvidenceLineage& lineage) const {
      for (uint32_t index = 0; index < lineage.depth; ++index)
        for (uint32_t source = 0; source < sourceCount; ++source)
          if (sources[source].sequence == lineage.sequences[index]) {
            lineage.firstSamples[index] = sources[source].firstSample;
            lineage.endSamples[index] = sources[source].endSample;
            break;
          }
    }
  public:
  };

  static std::string planSha256(const resident_replay::Hash& bytes) {
    constexpr char hex[] = "0123456789abcdef"; std::string text;
    for (uint8_t byte : bytes) { text += hex[byte >> 4]; text += hex[byte & 15]; }
    return text;
  }
  // Frozen, radar-only sparse readout policy. Ranking is newest selected-channel
  // power, with lower source cell as the exact tie-breaker. This selection is
  // NOT covered by the existing prescribed-cell selector calibration.
  static constexpr const char* terminalSelectionPolicy = "power-descending-cell-ascending-v1";
  static std::vector<uint64_t> selectTerminals(const ComplexMap& map,
      const EvidenceSourceDomain& domain, uint32_t maximum, bool inputIsPower = false,
      const std::vector<uint8_t>* valid = nullptr);
  // Bounded radar-only nomination from current power and canonical ready NC
  // 2/4/8 detectorPower. Round-robin rank strata prevent current-CPI peaks from
  // consuming every slot. This is incomplete selection, not a Pd/PFA claim.
  static std::vector<uint64_t> selectNativeAuditCells(const Result& result,
      const EvidenceSourceDomain& domain, uint32_t maximum);
  // One serialization for selector admission and the producing owner; the
  // replay seam supplies the canonical upstream plan and active migration bank.
  static std::string configurationSha256(const Config& c) {
    const auto& t = c.temporal;
    std::ostringstream s; s.imbue(std::locale::classic()); s << std::hexfloat;
    s << "direct-path-experiment-v3-local-dft-phase-origin " << t.maximumCpis << ' ' << t.delayMotionBins << ' '
      << t.dopplerMotionBins << ' ' << t.cpiHopSeconds << ' ' << t.minimumCoherence << ' '
      << t.phaseDirection << ' ' << t.delayDriftPerHz << ' ' << t.beamCount << ' '
      << t.refineDopplerPhase << ' ' << t.interpolateDelay << ' ' << t.heterodyneCenterHz << ' '
      << t.delaySampleRateHz << ' ' << t.localDftPhaseOriginTwiceSamples << ' '
      << t.measureTiming << ' ' << t.sourceDomain.enabled << ' ' << t.sourceDomain.minimumDelay << ' '
      << t.sourceDomain.minimumAbsDopplerHz << ' ' << c.anchorChannelId << ' '
      << c.declaredSpatialTrials << ' ' << c.matchedProjectionPower << ' '
      << c.maximumCells << ' ' << c.minimumPilotCoherence << ' '
      << c.fallbackBeamCount << ' ' << c.fallbackBeamTolerance << ' ' << c.migrationRateIndex << ' '
      << c.migrationRateCount << ' ' << c.migrationRate << ' ' << c.upstreamPlanSha256
      << " channels ";
    for (auto value : c.channelIds) s << value << ' ';
    s << "weights "; for (auto value : c.spatialCoefficients) s << value.real() << ' ' << value.imag() << ' ';
    s << "rates "; for (double value : c.migrationRates) s << value << ' ';
    if (t.dyadicMinimumCoherence)
      s << CoherentPathEvidence::dyadicPartitionPolicy << ' ' << *t.dyadicMinimumCoherence << ' ';
    if (c.fixedHypothesisAudit && c.fixedHypothesisAudit->dyadicPhaseFamily)
      s << dyadicPhaseFamilyPolicy << ' ';
    if (c.selectedBeamProjection) s << "canonical-selected-beam-integer-v1 ";
    if (c.fixedHypothesisCfar) {
      const auto& f = *c.fixedHypothesisCfar;
      s << "fixed-hypothesis-cfar-coherent-winner-power-priority-cpu-v5 " << f.pfa << ' ' << f.guard << ' ' << f.training << ' '
        << f.minimumDelay << ' ' << f.minimumAbsDopplerHz << ' ' << f.spatialTrials << ' ' << f.workers << ' '
        << f.maximumWork << ' ' << f.maximumBytes << ' ' << f.maximumRepairs << ' '
        << f.familyPfaFraction << ' ' << f.selectedCandidateLimit << ' ';
    }
    if (c.fixedHypothesisAudit) {
      const auto& a = *c.fixedHypothesisAudit;
      s << "native-final-current-nc-stratified-cell-audit-v1 " << a.sequence << ' '
        << a.snapshotSha256 << ' ' << a.inputSha256 << ' ';
      for (const auto cell : a.cells) s << cell << ' ';
      if (!a.curvatureRates.empty()) {
        s << "fixed-same-cell-residual-curvature-audit-v1 ";
        for (double rate : a.curvatureRates) s << rate << ' ';
      }
      if (!a.dyadicHypotheses.empty()) {
        s << dyadicAuditSelectionPolicy << ' ';
        for (const auto& h : a.dyadicHypotheses)
          s << h.depth << ' ' << h.beam << ' ' << h.phase << ' '
            << int(h.motion.delay) << ' ' << int(h.motion.doppler) << ' ';
      }
      if (!a.trajectoryTrials.empty()) {
        s << CoherentPathEvidence::trajectoryPolicy << ' ' << CoherentPathEvidence::trajectoryMaximumWork << ' '
          << CoherentPathEvidence::trajectoryDeadlineMilliseconds << ' ';
        for (const auto& trial : a.trajectoryTrials) s << trial.frequencyCyclesPerHop << ' '
          << trial.curvatureCyclesPerHopSquared << ' ' << trial.delayBinsPerHop << ' ';
      }
    }
    const auto text = s.str(); Sha256 hash; hash.update(text.data(), text.size()); return hash.finish();
  }

  DirectPathCoherentExperiment(Config config, bool replayInput,
      std::shared_ptr<CoherentReduction::Backend> reduction = {})
    : config_(std::move(config)), configurationHash_(configurationSha256(config_)), coherent_(config_.temporal, std::move(reduction)),
      noncoherent_({config_.temporal.maximumCpis, config_.temporal.delayMotionBins,
        config_.temporal.dopplerMotionBins, config_.temporal.delayDriftPerHz,
        config_.fallbackBeamCount, config_.fallbackBeamTolerance, config_.temporal.sourceDomain}) {
    if (!replayInput || !config_.migrationRates.empty())
      throw std::invalid_argument("Direct-path coherent experiment is replay-only");
    if (config_.channelIds.empty() || config_.channelIds.size() > 8 ||
        (config_.selectedBeamProjection ? !config_.spatialCoefficients.empty() :
          config_.spatialCoefficients.size() != config_.channelIds.size()) ||
        !config_.declaredSpatialTrials || config_.declaredSpatialTrials > 360 ||
        (config_.selectedBeamProjection && config_.matchedProjectionPower) ||
        !config_.maximumCells || config_.maximumCells > (1u << 20) ||
        !std::isfinite(config_.minimumPilotCoherence) ||
        config_.minimumPilotCoherence <= 0 || config_.minimumPilotCoherence > 1 ||
        (!config_.selectedBeamProjection && config_.temporal.beamCount) || !std::isfinite(config_.migrationRate) ||
        (config_.selectedBeamProjection && (!config_.temporal.beamCount ||
          config_.temporal.beamCount != config_.declaredSpatialTrials ||
          config_.fallbackBeamCount != config_.temporal.beamCount || config_.fallbackBeamTolerance != 0 ||
          config_.temporal.interpolateDelay || config_.temporal.delayDriftPerHz != 0 ||
          config_.migrationRateCount)) ||
        (config_.migrationRateCount && config_.fallbackBeamCount) ||
        config_.migrationRateCount > RangeMigrationReplay::maximumTrials ||
        (config_.migrationRateCount ? config_.migrationRateIndex >= config_.migrationRateCount :
          config_.migrationRateIndex != UINT32_MAX || config_.migrationRate != 0) ||
        (!config_.upstreamPlanSha256.empty() &&
          (config_.upstreamPlanSha256.size() != 64 ||
           config_.upstreamPlanSha256.find_first_not_of("0123456789abcdef") != std::string::npos)))
      throw std::invalid_argument("Direct-path coherent experiment configuration invalid");
    auto ids = config_.channelIds;
    std::sort(ids.begin(), ids.end());
    // The ingress authenticates this gauge against retained reference/gain
    // lineage; requiring membership in the CAF channels excludes dedicated
    // references. process() still requires the pilot's exact physical ID.
    if (std::adjacent_find(ids.begin(), ids.end()) != ids.end() ||
        config_.anchorChannelId == UINT32_MAX)
      throw std::invalid_argument("Direct-path coherent experiment channel identity invalid");
    double norm = 0;
    for (const auto weight : config_.spatialCoefficients) {
      if (!finite(weight)) throw std::invalid_argument("Nonfinite spatial coefficient");
      norm += std::norm(weight);
    }
    if (!config_.selectedBeamProjection && std::abs(norm - 1) > 1e-9)
      throw std::invalid_argument("Spatial coefficients must have unit norm");
    if (config_.fixedHypothesisCfar) {
      if (config_.migrationRateCount || config_.fixedHypothesisCfar->spatialTrials != config_.declaredSpatialTrials)
        throw std::invalid_argument("Offline CFAR union requires one declared rate and matching spatial trials");
      fixedHypothesisCfar_ = std::make_unique<detection::CoherentCfarUnion>(*config_.fixedHypothesisCfar);
    }
    if (config_.fixedHypothesisAudit) {
      const auto& a = *config_.fixedHypothesisAudit;
      if (!config_.fixedHypothesisCfar || !a.sequence || a.cells.empty() || a.cells.size() > 64 ||
          a.snapshotSha256.size() != 64 || a.snapshotSha256.find_first_not_of("0123456789abcdef") != std::string::npos ||
          a.inputSha256.size() != 64 || a.inputSha256.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::invalid_argument("Offline cell audit requires a frozen native snapshot and 1..64 cells");
      validateEvidenceTerminals(&a.cells, config_.maximumCells);
      detection::CoherentCfarUnion::validateCurvatureRates(a.curvatureRates);
      if (!a.trajectoryTrials.empty()) {
        CoherentPathEvidence::validateTrajectoryTrials(a.trajectoryTrials);
        if (a.dyadicHypotheses.empty()) throw std::invalid_argument("Trajectory audit requires frozen NC8 hypotheses");
      }
      if (a.dyadicPhaseFamily && (a.dyadicHypotheses.empty() || !config_.temporal.refineDopplerPhase))
        throw std::invalid_argument("Dyadic phase family requires frozen NC8 hypotheses and 16 declared phases");
      if (!a.dyadicHypotheses.empty() && (!config_.temporal.dyadicMinimumCoherence ||
          config_.temporal.maximumCpis != 8 || a.dyadicHypotheses.size() != a.cells.size() ||
          config_.selectedBeamProjection || std::any_of(a.dyadicHypotheses.begin(), a.dyadicHypotheses.end(),
            [&](const auto& h) { return h.depth != 8 || h.beam || h.phase ||
              std::abs(int(h.motion.delay)) > int(config_.temporal.delayMotionBins) ||
              std::abs(int(h.motion.doppler)) > int(config_.temporal.dopplerMotionBins); })))
        throw std::invalid_argument("Dyadic audit requires one frozen NC8 motion and zero residual phase per cell");
    }
  }

  TemporalEvidence::PathAudit auditPowerPath(uint64_t cell, uint32_t depth,
    int dr, int dc) const { return noncoherent_.auditPath(cell, depth, dr, dc, false); }

  struct TrajectoryAudit {
    std::vector<CoherentPathEvidence::TrajectoryResult> results;
    uint64_t declaredTrials = 0, projectionWorkBound = 0;
  };
  TrajectoryAudit trajectoryAudit(EvidenceWorkBudget budget) const {
    budget.deadline = std::min(budget.deadline, std::chrono::steady_clock::now() +
      std::chrono::milliseconds(CoherentPathEvidence::trajectoryDeadlineMilliseconds));
    budget.check();
    if (!config_.fixedHypothesisAudit || config_.fixedHypothesisAudit->trajectoryTrials.empty())
      throw std::invalid_argument("Trajectory audit was not declared before replay");
    const auto& audit = *config_.fixedHypothesisAudit;
    TrajectoryAudit result;
    result.declaredTrials = CoherentPathEvidence::validateTrajectoryTrials(audit.trajectoryTrials) * audit.cells.size();
    if (!budget.executor && result.declaredTrials > 32)
      throw std::invalid_argument("Trajectory families above 32 trials require a bounded parallel executor");
    result.results.reserve(size_t(result.declaredTrials));
    for (size_t cell = 0; cell < audit.cells.size(); ++cell) for (uint32_t depth : {2u, 4u, 8u})
      for (const auto& trial : audit.trajectoryTrials) {
        budget.check();
        if (depth == 2 && trial.curvatureCyclesPerHopSquared != 0) continue;
        auto hypothesis = audit.dyadicHypotheses.at(cell); hypothesis.depth = depth;
        const auto work = coherent_.trajectoryProjectionWorkBound(hypothesis, trial);
        if (work > CoherentPathEvidence::trajectoryMaximumWork - result.projectionWorkBound)
          throw std::invalid_argument("Trajectory audit exceeds aggregate projection work capacity");
        result.projectionWorkBound += work;
        CoherentPathEvidence::TrajectoryResult item; item.cell = audit.cells[cell];
        item.hypothesis = hypothesis; item.trial = trial; result.results.push_back(item);
      }
    // Parallelize complete independent trajectories. Each task has at most
    // eight small strips; do not recursively borrow this same executor.
    auto inner = budget; inner.executor = nullptr;
    budget.forEach(result.results.size(), [&](size_t index) {
      const auto item = result.results[index];
      result.results[index] = coherent_.trajectoryReadout(item.hypothesis, item.cell, item.trial, &inner);
    });
    budget.check(); return result;
  }

  // Explicit offline readout only; threshold/policy are bound by the same
  // producer configuration hash as the source history, never detector input.
  CoherentPathEvidence::DyadicResult dyadicCoherenceExpiry(
      const CoherentPathEvidence::FixedHypothesis& hypothesis, uint64_t cell,
      const EvidenceWorkBudget* budget = nullptr) const {
    auto result = coherent_.dyadicCoherenceExpiry(hypothesis, cell, budget);
    const bool singletons = std::any_of(result.segments.begin(),
      result.segments.begin() + result.segmentCount, [](const auto& segment) { return segment.length == 1; });
    if (result.valid && config_.matchedProjectionPower) {
      const auto native = noncoherent_.auditPath(cell, 8, hypothesis.motion.doppler, hypothesis.motion.delay, false);
      if (sources_.size() < 8)
        throw std::invalid_argument("Dyadic canonical NC8 source lineage is unavailable");
      for (uint32_t age = 0; age < 8; ++age)
        if (sources_[age].captureEpoch != result.lineage.epoch ||
            sources_[age].sequence != result.lineage.sequences[age] ||
            sources_[age].firstSample != result.lineage.firstSamples[age] ||
            sources_[age].endSample != result.lineage.endSamples[age])
          throw std::invalid_argument("Dyadic singleton canonical NC8 source lineage differs");
      result.canonicalNcComparable = native.valid && result.sourceCells == native.cells;
      // Fractional complex samples remain valid same-trajectory evidence,
      // but cannot be relabeled as the canonical nearest-cell NC statistic.
      if (!result.canonicalNcComparable) return result;
      result.matchedNoncoherentScore = native.mean;
      if (!singletons) return result;
      result.score = 0;
      for (uint32_t group = 0; group < result.segmentCount; ++group) {
        auto& segment = result.segments[group];
        if (segment.length == 1) {
          segment.power = native.samples[segment.firstAge];
        }
        // Preserve the dyadic statistic's sample weighting after replacing an
        // exact native singleton. Equal group weighting would over-count short
        // expired segments and no longer match the eight-sample comparator.
        result.score += segment.power * (segment.length / 8.);
      }
      if (result.segmentCount == 8) result.score = native.mean;
      if (!std::isfinite(result.score))
        throw std::invalid_argument("Dyadic canonical singleton score is nonfinite");
    }
    return result;
  }
  const std::string& configurationSha256() const { return configurationHash_; }

  // Use ONE fixed physical raw channel before cancellation. Multiplying this
  // correlation by the learned eigenvector would cancel the reference gauge
  // that the pilot must measure. No target cell, truth coordinate, or phase
  // maximization participates in estimating this phasor.
  static std::optional<Pilot> estimatePilot(const Complex* reference,
    const Complex* rawAnchor, std::size_t count, const Frame& frame,
    uint32_t anchorChannelId) {
    if (!reference || !rawAnchor || !validFrame(frame) ||
        uint64_t(count) != frame.endSample - frame.firstSample)
      return std::nullopt;
    Complex cross{}; double referencePower = 0, anchorPower = 0;
    for (std::size_t sample = 0; sample < count; ++sample) {
      if (!finite(reference[sample]) || !finite(rawAnchor[sample]))
        return std::nullopt;
      cross += rawAnchor[sample] * std::conj(reference[sample]);
      referencePower += std::norm(reference[sample]);
      anchorPower += std::norm(rawAnchor[sample]);
    }
    const double normalization = std::sqrt(referencePower) * std::sqrt(anchorPower);
    if (!(normalization > 0) || !std::isfinite(normalization) || !finite(cross))
      return std::nullopt;
    const auto value = cross / normalization;
    if (!finite(value) || !(std::norm(value) > 0)) return std::nullopt;
    return Pilot{frame, anchorChannelId, value, std::min(1.0, std::norm(value))};
  }

  Result process(const std::vector<ComplexMap*>& channels,
    const std::vector<uint32_t>& channelIds, const Frame& frame,
    const std::optional<Pilot>& pilot, ComplexMap& powerFallback,
    const std::vector<uint32_t>* fallbackBeams = nullptr,
    const EvidenceWorkBudget* budget = nullptr,
    const std::vector<uint64_t>* terminals = nullptr, const ComplexMap* selectedComplex = nullptr,
    utility::FixedExecutor* familyExecutor = nullptr) {
    return processReadOnly({channels.begin(), channels.end()}, channelIds, frame,
      pilot, powerFallback, fallbackBeams, budget, terminals, selectedComplex, familyExecutor);
  }
  Result processReadOnly(const std::vector<const ComplexMap*>& channels,
    const std::vector<uint32_t>& channelIds, const Frame& frame,
    const std::optional<Pilot>& pilot, ComplexMap& powerFallback,
    const std::vector<uint32_t>* fallbackBeams = nullptr,
    const EvidenceWorkBudget* budget = nullptr,
    const std::vector<uint64_t>* terminals = nullptr, const ComplexMap* selectedComplex = nullptr,
    utility::FixedExecutor* familyExecutor = nullptr) {
    if (familyExecutor && (familyExecutor->size() < 2 || (budget && budget->executor == familyExecutor)))
      throw std::invalid_argument("Independent evidence families require a spare executor worker");
    if (budget) budget->check();
    Result result;
    auto& producer = result.producer_;
    producer.configurationSha256 = configurationHash_;
    producer.upstreamPlanSha256 = config_.upstreamPlanSha256;
    producer.rateIndex = config_.migrationRateIndex; producer.rateCount = config_.migrationRateCount;
    producer.rate = config_.migrationRate;
    producer.rateCorrectedFallback = config_.migrationRateCount && !config_.fallbackBeamCount;
    for (std::size_t bank = 0; bank < result.banks.size(); ++bank)
      result.banks[bank].depth = 2u << bank;
    result.powerFallback = &powerFallback;
    result.declaredPerCellTrials = uint64_t(config_.declaredSpatialTrials) *
      CoherentPathEvidence::totalPhaseTrials(config_.temporal) *
      (2u * config_.temporal.delayMotionBins + 1u) *
      (2u * config_.temporal.dopplerMotionBins + 1u);
    const uint64_t fallbackSpatialTrials = config_.migrationRateCount ?
      config_.declaredSpatialTrials : std::max(1u, config_.fallbackBeamCount);
    producer.perRateTrials = result.declaredPerCellTrials +
      (config_.temporal.maximumCpis == 8 ? 3u : config_.temporal.maximumCpis == 4 ? 2u : 1u) *
      (2u * config_.temporal.delayMotionBins + 1u) *
      (2u * config_.temporal.dopplerMotionBins + 1u) * fallbackSpatialTrials;
    producer.combinedTrials = std::max(1u, producer.rateCount) * producer.perRateTrials;
    const auto fail = [&](const char* reason) {
      reset(); result.reason = reason; return std::move(result);
    };
    if (!validFrame(frame)) return fail("capture_lineage_unavailable");
    const bool selectedProjection = config_.selectedBeamProjection;
    if (channelIds != config_.channelIds ||
        (!selectedProjection && (channels.size() != channelIds.size() ||
          channels.empty() || !channels.front())) ||
        (selectedProjection && !channels.empty() && channels.size() != channelIds.size()))
      return fail("channel_identity");
    // The selected-beam adapter may deliberately omit raw channel CAFs after
    // the canonical winner was already chosen.  Its selected complex map is
    // then the sole geometry owner; ordinary and spatial-sum paths retain the
    // established first-channel geometry owner.
    const ComplexMap* geometry = selectedProjection ? selectedComplex : channels.front();
    if (!geometry) return fail("canonical_selected_complex_or_beam_identity_unavailable");
    const uint32_t rows = geometry->rows();
    const uint32_t columns = geometry->cols();
    if (!rows || !columns || uint64_t(rows) * columns > config_.maximumCells)
      return fail("map_capacity");
    validateEvidenceTerminals(terminals, uint64_t(rows) * columns);
    const auto validMap = [&](const ComplexMap& map) {
      return map.data.size() == rows && map.delay == geometry->delay &&
        map.doppler == geometry->doppler &&
        std::all_of(map.data.begin(), map.data.end(), [&](const auto& row) {
          return row.size() == columns &&
            std::all_of(row.begin(), row.end(), [](auto value) { return finite(value); });
        });
    };
    if (powerFallback.get_nRows() != rows || powerFallback.get_nCols() != columns ||
        !validMap(powerFallback) ||
        std::any_of(channels.begin(), channels.end(), [&](const auto* map) {
          return !map || !validMap(*map);
        }) || geometry->doppler.size() != rows ||
        (geometry->delay.size() != columns && geometry->delay.size() != 2) ||
        std::any_of(geometry->doppler.begin(), geometry->doppler.end(),
          [](double value) { return !std::isfinite(value); }))
      return fail("map_invalid");
    if (config_.selectedBeamProjection && (!selectedComplex || !validMap(*selectedComplex) || !fallbackBeams ||
        fallbackBeams->size() != uint64_t(rows) * columns ||
        std::any_of(fallbackBeams->begin(), fallbackBeams->end(), [&](uint32_t beam) {
          return !beam || beam > config_.temporal.beamCount;
        }))) return fail("canonical_selected_complex_or_beam_identity_unavailable");
    bool restarted = false;
    if (previous_) {
      if (frame.captureEpoch == previous_->captureEpoch &&
          (frame.sequence <= previous_->sequence || frame.firstSample <= previous_->firstSample)) {
        coherent_.reset(); noncoherent_.reset(); sources_.clear(); hopSamples_ = 0;
        result.reason = "capture_reordered"; return result;
      }
      const bool sameIdentity = frame.captureEpoch == previous_->captureEpoch &&
        frame.tuningHz == previous_->tuningHz &&
        frame.gainCalibrationEpoch == previous_->gainCalibrationEpoch &&
        frame.gainCalibrationEpochAvailable == previous_->gainCalibrationEpochAvailable &&
        frame.sampleRateHz == previous_->sampleRateHz;
      const bool sameSamples = frame.endSample - frame.firstSample ==
        previous_->endSample - previous_->firstSample;
      const double declaredHop = config_.temporal.cpiHopSeconds * frame.sampleRateHz;
      if (!sameIdentity || !sameSamples || frame.sequence != previous_->sequence + 1 ||
          frame.firstSample <= previous_->firstSample ||
          (config_.temporal.cpiHopSeconds > 0 &&
            double(frame.firstSample - previous_->firstSample) != declaredHop) ||
          (hopSamples_ && frame.firstSample - previous_->firstSample != hopSamples_)) {
        reset(); restarted = true;
      }
    }
    std::exception_ptr powerError, phaseError;
    const auto powerWork = [&] {
      const auto began = std::chrono::steady_clock::now();
      try {
        result.noncoherent = noncoherent_.process(powerFallback, frame.captureEpoch,
          frame.sequence, budget, fallbackBeams, TemporalEvidence::Input::realPower);
        if (config_.temporal.measureTiming) result.noncoherentMilliseconds =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
      } catch (...) { powerError = std::current_exception(); }
    };
    const auto phaseWork = [&] {
      if (previous_ && !hopSamples_) hopSamples_ = frame.firstSample - previous_->firstSample;
      previous_ = frame;
      sources_.push_front(frame);
      while (sources_.size() > config_.temporal.maximumCpis) sources_.pop_back();
      result.sourceCount = uint32_t(sources_.size());
      std::copy(sources_.begin(), sources_.end(), result.sources.begin());
      const auto phaseFail = [&](const char* reason) {
        coherent_.reset(); result.reason = reason;
      };
      if (!pilot || !sameFrame(frame, pilot->frame) ||
          pilot->anchorChannelId != config_.anchorChannelId)
        return phaseFail("pilot_identity_unavailable");
      const double pilotPower = std::norm(pilot->normalizedCorrelation);
      const auto pilotCorrection = CoherentPathEvidence::pilotCorrection(
        pilot->normalizedCorrelation, config_.minimumPilotCoherence);
      if (!pilotCorrection ||
          !std::isfinite(pilot->coherence) || pilotPower > 1 + 1e-9 ||
          std::abs(pilot->coherence - std::min(1.0, pilotPower)) > 1e-9 ||
          pilot->coherence < config_.minimumPilotCoherence)
        return phaseFail("pilot_quality");
      ComplexMap spatial(rows, columns);
      spatial.delay = geometry->delay; spatial.doppler = geometry->doppler;
      const Complex correction = *pilotCorrection;
      for (uint32_t row = 0; row < rows; ++row) {
        if (budget) budget->check();
        for (uint32_t column = 0; column < columns; ++column) {
          Complex value = config_.selectedBeamProjection ? selectedComplex->data[row][column] : Complex{};
          if (!config_.selectedBeamProjection) for (std::size_t channel = 0; channel < channels.size(); ++channel)
            value += config_.spatialCoefficients[channel] * channels[channel]->data[row][column];
          spatial.data[row][column] = value * correction;
        }
      }
      const auto coherentStarted = config_.temporal.measureTiming ? std::chrono::steady_clock::now() :
        std::chrono::steady_clock::time_point{};
      try {
        result.banks = coherent_.process(spatial, frame.captureEpoch, frame.sequence,
          frame.firstSample, frame.sampleRateHz, config_.selectedBeamProjection ? fallbackBeams : nullptr,
          frame.endSample, budget, terminals);
      } catch (const std::invalid_argument&) {
        // A prespecified offline audit must expose its original numerical or
        // lineage refusal. Resetting here and invoking the final audit on an
        // empty owner only replaces the actionable cause with `cells=0`.
        if (config_.fixedHypothesisAudit) throw;
        return phaseFail("coherent_lineage_or_numeric_rejection");
      }
      if (config_.temporal.measureTiming) result.coherentMilliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - coherentStarted).count();
      result.reason = restarted ? "lineage_reset" : result.banks[0].ready ?
        "uncalibrated_coherent_scores" : "warmup";
    };
    // These owners share read-only maps and beams, never temporal state. The
    // recording scheduler lends one spare worker; all work joins before a
    // reset, publication or next CPI. NC retains first-rejection precedence.
    std::future<void> pending;
    try {
      if (familyExecutor) pending = familyExecutor->submit(powerWork);
      else powerWork();
      if (pending.valid() || !powerError) {
        try { phaseWork(); } catch (...) { phaseError = std::current_exception(); }
      }
      if (pending.valid()) pending.get();
      if (powerError) {
        try { std::rethrow_exception(powerError); }
        catch (const std::exception&) {
          for (size_t bank = 0; bank < result.banks.size(); ++bank) {
            result.banks[bank] = {}; result.banks[bank].depth = 2u << bank;
          }
          result.noncoherent = {}; result.sources = {}; result.sourceCount = 0;
          result.noncoherentMilliseconds = result.coherentMilliseconds = 0;
          return fail("power_lineage_or_numeric_rejection");
        }
      }
      if (phaseError) std::rethrow_exception(phaseError);
      // Candidate nomination reads complete NC results after both canonical
      // owners have joined; never race their parallel history preparation.
      if (fixedHypothesisCfar_) {
        const auto began = std::chrono::steady_clock::now();
        if (config_.fixedHypothesisAudit) {
          const auto& a = *config_.fixedHypothesisAudit;
          if (frame.sequence == a.sequence)
            result.fixedHypothesisAudit = fixedHypothesisCfar_->auditCells(coherent_, result.banks, a.cells, budget,
              a.curvatureRates);
        } else result.fixedHypothesisCfar = fixedHypothesisCfar_->process(coherent_, result.banks, budget);
        if (config_.temporal.measureTiming) result.coherentMilliseconds +=
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
      }
    } catch (...) {
      if (pending.valid()) pending.wait();
      reset(); throw;
    }
    return result;
  }

  void reset() {
    coherent_.reset(); noncoherent_.reset(); sources_.clear(); previous_.reset(); hopSamples_ = 0;
  }

private:
  static bool finite(Complex value) {
    return std::isfinite(value.real()) && std::isfinite(value.imag());
  }
  static bool validFrame(const Frame& frame) {
    return frame.samplePositionAvailable && frame.inputValid && frame.sampleRateHz &&
      frame.tuningHz && (frame.gainCalibrationEpoch || frame.gainCalibrationEpochAvailable) && frame.endSample > frame.firstSample;
  }
  static bool sameFrame(const Frame& left, const Frame& right) {
    return left.captureEpoch == right.captureEpoch && left.sequence == right.sequence &&
      left.firstSample == right.firstSample && left.endSample == right.endSample &&
      left.tuningHz == right.tuningHz && left.gainCalibrationEpoch == right.gainCalibrationEpoch &&
      left.gainCalibrationEpochAvailable == right.gainCalibrationEpochAvailable &&
      left.sampleRateHz == right.sampleRateHz &&
      left.samplePositionAvailable == right.samplePositionAvailable && left.inputValid == right.inputValid;
  }
  Config config_;
  std::string configurationHash_;
  CoherentPathEvidence coherent_;
  std::unique_ptr<detection::CoherentCfarUnion> fixedHypothesisCfar_;
  TemporalEvidence noncoherent_;
  std::deque<Frame> sources_;
  std::optional<Frame> previous_;
  uint64_t hopSamples_ = 0;
};

} // namespace blah2::integration

// Bounded retained-product reader. File and live canonical ingress use distinct
// provenance admission before sharing the same pre-detector numerical owner.
namespace blah2::integration::coherent_replay {
// Shared decoder preserves the native channel-major, shifted-Doppler layout.
inline std::vector<DirectPathCoherentExperiment::ComplexMap> channelMaps(const ValidatedSnapshot&);

// Parser and in-memory adapter. No detector/PFA state is accepted or emitted.
class ExperimentReader {
  struct DecodedFrame;
public:
  // An immutable, pre-winner/pre-sum linear data product.
  struct FrameInput {
    Sidecar source; // Exact raw span; sealed file identity only for recorded origins.
    std::optional<resident::Config> sourceConfig; // Present only for an actual native snapshot.
    std::optional<pipeline::NativeCafIdentity> canonicalSource;
    std::optional<DerivedIqLineage> derived;
    uint64_t sequence = 0, firstSample = 0, endSample = 0;
    uint32_t correlationSamples = 0, sampleRateHz = 0;
    uint32_t integrationMotionBins = 0, integrationBeamTolerance = UINT32_MAX, beamCount = 0;
    uint32_t processingSampleRateHz() const { return sampleRateHz ? sampleRateHz : source.sampleRateHz; }
    uint64_t processingTuningHz() const { return canonicalSource ? canonicalSource->frequencyHz : source.tuningHz; }
    double carrierHz = 0, referenceConditioningBandwidthHz = NAN;
    std::vector<DirectPathCoherentExperiment::ComplexMap> caf;
    std::vector<resident_replay::Hash> blockHashes; // Ordered BlockKind 1..20.
    std::optional<DirectPathCoherentExperiment::Pilot> pilot;
    RetainedAdmission admission;
  };
  struct RateResult {
    uint32_t rateIndex = 0, firstColumn = 0;
    double delayRateBinsPerSecond = 0, heterodyneCenterHz = 0, whiteNoiseGain = 1;
    uint64_t declaredPerCellTrials = 0, combinedPerCellTrials = 0;
    uint32_t correlationSamples = 0;
    uint64_t hopSamples = 0; // Zero until the second sealed frame locks the hop.
    double delayDriftPerHz = 0;
    Sidecar source; // Exact raw span; file hashes stay empty for the explicit live origin below.
    std::optional<pipeline::NativeCafIdentity> canonicalSource;
    std::optional<DirectPathCoherentExperiment::Pilot> measuredPilot;
    bool rateCorrectedFallback = false;
    RetainedAdmission admission;
    // Recorded native beam choices on the common crop, retained as provenance.
    // Migration fallback is one fixed spatial projection, not these choices.
    std::vector<uint32_t> recordedBeams;
    std::unique_ptr<DirectPathCoherentExperiment::ComplexMap> fallback;
    DirectPathCoherentExperiment::Result result;
    RateResult() = default;
    RateResult(RateResult&&) = default;
    RateResult& operator=(RateResult&&) = default;
    RateResult(const RateResult&) = delete;
    RateResult& operator=(const RateResult&) = delete;
  };
  // Owned recording-only handoff. Authentication and bounded CAF copies finish
  // while the canonical view is valid; temporal history advances only on append.
  class PreparedFrame {
    friend class ExperimentReader;
    const ExperimentReader* owner_;
    std::shared_ptr<DecodedFrame> frame_;
    PreparedFrame(const ExperimentReader* owner, std::shared_ptr<DecodedFrame> frame)
      : owner_(owner), frame_(std::move(frame)) {}
  public:
    PreparedFrame(PreparedFrame&&) = default;
    PreparedFrame& operator=(PreparedFrame&&) = default;
    PreparedFrame(const PreparedFrame&) = delete;
    PreparedFrame& operator=(const PreparedFrame&) = delete;
  };
  explicit ExperimentReader(DirectPathCoherentExperiment::Config,
    std::shared_ptr<CoherentReduction::Backend> reduction = {},
    std::shared_ptr<RangeMigrationReplay::Backend> migration = {});
  static RetainedAdmission admission(const ValidatedSnapshot&);
  DirectPathCoherentExperiment::Result append(const std::filesystem::path& snapshot);
  DirectPathCoherentExperiment::Result append(const ValidatedSnapshot& snapshot);
  std::vector<RateResult> appendAll(const std::filesystem::path& snapshot);
  std::vector<RateResult> appendAll(const ValidatedSnapshot& snapshot);
  std::vector<RateResult> appendAll(const pipeline::NativeCafView&, Sidecar, const RecordingProvenance&);
  std::vector<RateResult> appendAll(const pipeline::NativeCafView&); // Actual live ingress; no file hashes.
  PreparedFrame prepareRecorded(const pipeline::NativeCafView&, Sidecar, const RecordingProvenance&) const;
  std::vector<RateResult> appendPrepared(PreparedFrame, utility::FixedExecutor* familyExecutor = nullptr);
  CoherentPathEvidence::DyadicResult dyadicCoherenceExpiry(const RateResult&,
    const CoherentPathEvidence::FixedHypothesis&, uint64_t cell,
    const EvidenceWorkBudget* budget = nullptr) const;
  DirectPathCoherentExperiment::TrajectoryAudit trajectoryAudit(const RateResult&,
    const EvidenceWorkBudget&) const;
private:
  bool usesSpatialSum() const {
    return std::count_if(config_.spatialCoefficients.begin(), config_.spatialCoefficients.end(),
      [](const auto coefficient) { return coefficient != DirectPathCoherentExperiment::Complex{}; }) > 1;
  }
  struct DecodedFrame : FrameInput {
    std::unique_ptr<DirectPathCoherentExperiment::ComplexMap> power;
    std::unique_ptr<DirectPathCoherentExperiment::ComplexMap> selectedComplex;
    std::vector<uint32_t> beams;
    DirectPathCoherentExperiment::Frame frame;
  };
  DecodedFrame decode(const ValidatedSnapshot&) const;
  DecodedFrame decodeCanonical(const pipeline::NativeCafView&, Sidecar, RetainedAdmission) const;
  std::vector<RateResult> appendDecoded(DecodedFrame, utility::FixedExecutor* familyExecutor = nullptr);
  DirectPathCoherentExperiment::Config config_;
  void validateAuditReadout(const RateResult&, uint64_t cell) const;
  std::shared_ptr<CoherentReduction::Backend> reduction_;
  std::shared_ptr<RangeMigrationReplay::Backend> migration_;
  std::vector<std::unique_ptr<DirectPathCoherentExperiment>> experiments_;
  // First-frame prepared inputs only, released as soon as the immutable raw
  // hop is known. No raw IQ or upstream rate winner is retained here.
  std::vector<DecodedFrame> bootstrap_;
  uint64_t hopSamples_ = 0;
  std::unique_ptr<DirectPathCoherentExperiment::ComplexMap> fallback_;
  std::optional<Sidecar> previous_;
  std::optional<DirectPathCoherentExperiment::Frame> previousFrame_;
  std::optional<pipeline::NativeCafIdentity> previousCanonical_;
  DirectPathCoherentExperiment::Config producerBinding(const FrameInput&, double,
    uint32_t, uint32_t, double) const;
};

// Offline recording orchestration only; no runtime registration or live ingress.
// Exactly one owned frame may be pending. The next canonical CPI can execute
// while its predecessor is evaluated, but must join it before copying/admitting
// another CAF. Any prepare, numerical or consumer failure permanently stops this
// window. Destruction joins before reader/consumer state can be released.
class OrderedRecordingExperiment {
public:
  using Clock = std::chrono::steady_clock;
  struct Timing {
    double decodeMilliseconds = 0, workMilliseconds = 0, evidenceLatencyMilliseconds = 0;
  };
  struct Statistics {
    uint64_t admitted = 0, completed = 0, maximumPending = 0;
    double joinMilliseconds = 0;
  };
  using Consumer = std::function<void(std::vector<ExperimentReader::RateResult>, const Timing&)>;
  OrderedRecordingExperiment(ExperimentReader&, Consumer);
  ~OrderedRecordingExperiment();
  void admit(const pipeline::NativeCafView& view, Sidecar source, const RecordingProvenance& recorded,
      Clock::time_point cpiStarted = Clock::now());
  void finish();
  const Statistics& statistics() const { return statistics_; }
private:
  static double milliseconds(Clock::duration);
  void rethrowFailure() const;
  void join();
  ExperimentReader& reader_;
  Consumer consumer_;
  utility::FixedExecutor executor_;
  std::future<void> pending_;
  std::exception_ptr failure_;
  std::vector<ExperimentReader::RateResult> results_;
  Timing timing_;
  Statistics statistics_;
  bool finished_ = false;
};

} // namespace blah2::integration::coherent_replay

namespace blah2::integration::coherent_replay {
using resident::wire::Reader;
using resident::wire::require;
namespace experiment_detail {
inline bool same(const Sidecar& a, const Sidecar& b) {
  return a.captureEpoch == b.captureEpoch && a.identity.epoch == b.identity.epoch &&
    a.identity.configHash == b.identity.configHash &&
    a.identity.moduleHash == b.identity.moduleHash &&
    a.identity.deviceHash == b.identity.deviceHash &&
    a.sourceHash == b.sourceHash && a.rfHash == b.rfHash &&
    a.tuningHz == b.tuningHz &&
    a.gainCalibrationEpoch == b.gainCalibrationEpoch &&
    a.sampleRateHz == b.sampleRateHz && a.actualGainDb == b.actualGainDb &&
    sameRetainedLineage(a.retainedLineage, b.retainedLineage);
}
inline bool sameCanonical(const std::optional<pipeline::NativeCafIdentity>& a,
    const std::optional<pipeline::NativeCafIdentity>& b) {
  if (bool(a) != bool(b)) return false;
  if (!a) return true;
  if (a->processingBackendIdentity != b->processingBackendIdentity || a->illuminatorId != b->illuminatorId ||
      a->frequencyHz != b->frequencyHz || a->sampleRateHz != b->sampleRateHz || a->samples != b->samples ||
      a->correlationSamples != b->correlationSamples || a->inputSamplesPerOutput != b->inputSamplesPerOutput ||
      a->localDftPhaseOriginTwiceSamples != b->localDftPhaseOriginTwiceSamples ||
      !(a->referenceConditioningBandwidthHz == b->referenceConditioningBandwidthHz ||
        (std::isnan(a->referenceConditioningBandwidthHz) && std::isnan(b->referenceConditioningBandwidthHz))) ||
      a->integrationMotionBins != b->integrationMotionBins || a->integrationBeamTolerance != b->integrationBeamTolerance ||
      a->beamCount != b->beamCount || bool(a->liveAcquisition) != bool(b->liveAcquisition)) return false;
  if (!a->liveAcquisition) return true;
  const auto& x = *a->liveAcquisition; const auto& y = *b->liveAcquisition;
  return x.sessionId == y.sessionId && x.resetGeneration == y.resetGeneration &&
    x.metadata && y.metadata &&
    x.metadata->context.configurationSha256 == y.metadata->context.configurationSha256 &&
    x.metadata->context.codeSha256 == y.metadata->context.codeSha256 &&
    x.metadata->gainProvenance == y.metadata->gainProvenance;
}
inline DirectPathCoherentExperiment::ComplexMap channelMap(const resident_replay::ResidentReplaySnapshot& snapshot,
  const resident::Config& config, uint32_t channel) {
  const uint32_t rows = config.geometry.doppler, columns = config.geometry.delays;
  const uint64_t cells = uint64_t(rows) * columns;
  require(channel < config.geometry.channels && cells <= (1u << 20), "Replay channel map bounds invalid");
  const auto& bytes = snapshot.blocks.at(uint32_t(resident_replay::BlockKind::channelMaps) - 1).bytes;
  const Reader r{{bytes.data(), bytes.size()}};
  DirectPathCoherentExperiment::ComplexMap result(rows, columns);
  result.delay.assign(config.delayAxis.begin(), config.delayAxis.end());
  result.doppler.assign(config.dopplerAxis.begin(), config.dopplerAxis.end());
  for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column) {
    const uint64_t index = uint64_t(channel) * cells + uint64_t(column) * rows + ((row + rows / 2 + 1) % rows);
    const auto real = r.f32(size_t(index) * 8), imag = r.f32(size_t(index) * 8 + 4);
    require(std::isfinite(real) && std::isfinite(imag), "Replay complex channel map is nonfinite");
    result.data[row][column] = {real, imag};
  }
  return result;
}
}
inline ExperimentReader::ExperimentReader(DirectPathCoherentExperiment::Config config,
    std::shared_ptr<CoherentReduction::Backend> reduction,
    std::shared_ptr<RangeMigrationReplay::Backend> migration)
  : config_(std::move(config)), reduction_(std::move(reduction)), migration_(std::move(migration)) {
  require(!config_.migrationRateCount && config_.migrationRateIndex == UINT32_MAX && config_.migrationRate == 0,
    "Reader binds active migration identity from canonical banks, not caller labels");
  require(!config_.selectedBeamProjection || (config_.migrationRates.empty() &&
    !config_.temporal.interpolateDelay && config_.temporal.delayDriftPerHz == 0),
    "Cellwise beam maximum refuses fractional migration");
  if (!config_.migrationRates.empty()) {
    require(config_.migrationRates.size() <= RangeMigrationReplay::maximumTrials &&
      std::find(config_.migrationRates.begin(), config_.migrationRates.end(), 0.) != config_.migrationRates.end(),
      "Migration rates require a bounded bank including zero");
    for (size_t i = 0; i < config_.migrationRates.size(); ++i)
      require(std::isfinite(config_.migrationRates[i]) &&
        std::find(config_.migrationRates.begin(), config_.migrationRates.begin() + i, config_.migrationRates[i]) == config_.migrationRates.begin() + i,
        "Migration rates must be finite and unique");
  }
}
inline DirectPathCoherentExperiment::Result ExperimentReader::append(const std::filesystem::path& path) {
  return append(loadValidatedSnapshot(path));
}
inline CoherentPathEvidence::DyadicResult ExperimentReader::dyadicCoherenceExpiry(
    const RateResult& rate, const CoherentPathEvidence::FixedHypothesis& hypothesis, uint64_t cell,
    const EvidenceWorkBudget* budget) const {
  require(config_.temporal.dyadicMinimumCoherence.has_value(), "Dyadic expiry was not declared");
  validateAuditReadout(rate, cell);
  const auto& audit = *config_.fixedHypothesisAudit;
  const auto index = size_t(std::lower_bound(audit.cells.begin(), audit.cells.end(), cell) - audit.cells.begin());
  require(audit.dyadicHypotheses.size() == audit.cells.size(), "Dyadic audit hypotheses were not frozen");
  const auto& frozen = audit.dyadicHypotheses[index];
  require(hypothesis.depth == frozen.depth && hypothesis.beam == frozen.beam &&
    (hypothesis.phase == frozen.phase || (audit.dyadicPhaseFamily && hypothesis.phase < 16)) &&
    hypothesis.motion.delay == frozen.motion.delay && hypothesis.motion.doppler == frozen.motion.doppler,
    "Dyadic audit hypothesis differs from its frozen trajectory");
  return experiments_[rate.rateIndex]->dyadicCoherenceExpiry(hypothesis, cell, budget);
}
inline void ExperimentReader::validateAuditReadout(const RateResult& rate, uint64_t cell) const {
  require(config_.fixedHypothesisAudit && previous_ &&
    rate.rateIndex < experiments_.size() &&
    rate.source.snapshotHash != resident_replay::Hash{} && rate.source.snapshotHash == previous_->snapshotHash &&
    rate.source.identity.logicalFrame == previous_->identity.logicalFrame &&
    rate.source.identity.logicalFrame == config_.fixedHypothesisAudit->sequence &&
    rate.source.captureEpoch == previous_->captureEpoch && rate.source.firstSample == previous_->firstSample &&
    rate.source.endSample == previous_->endSample &&
    DirectPathCoherentExperiment::planSha256(rate.source.snapshotHash) == config_.fixedHypothesisAudit->snapshotSha256 &&
    rate.result.producer().configurationSha256 == experiments_[rate.rateIndex]->configurationSha256() &&
    std::binary_search(config_.fixedHypothesisAudit->cells.begin(), config_.fixedHypothesisAudit->cells.end(), cell),
    "Offline audit has stale frame, snapshot, producer or cell identity");
}
inline DirectPathCoherentExperiment::TrajectoryAudit ExperimentReader::trajectoryAudit(
    const RateResult& rate, const EvidenceWorkBudget& budget) const {
  require(config_.fixedHypothesisAudit && !config_.fixedHypothesisAudit->trajectoryTrials.empty(),
    "Trajectory audit was not declared");
  for (uint64_t cell : config_.fixedHypothesisAudit->cells) validateAuditReadout(rate, cell);
  return experiments_[rate.rateIndex]->trajectoryAudit(budget);
}
inline std::vector<DirectPathCoherentExperiment::ComplexMap> channelMaps(const ValidatedSnapshot& frame) {
  std::vector<DirectPathCoherentExperiment::ComplexMap> result;
  result.reserve(frame.config.geometry.channels);
  for (uint32_t channel = 0; channel < frame.config.geometry.channels; ++channel)
    result.push_back(experiment_detail::channelMap(frame.snapshot, frame.config, channel));
  return result;
}
inline DirectPathCoherentExperiment::Config ExperimentReader::producerBinding(const FrameInput& input,
    double drift, uint32_t rateIndex, uint32_t rateCount, double rate) const {
  const auto& sidecar = input.source;
  auto bound = config_; bound.migrationRates.clear();
  bound.upstreamPlanSha256 = sidecar.retainedLineage &&
    std::any_of(sidecar.retainedLineage->radarPlanHash.begin(), sidecar.retainedLineage->radarPlanHash.end(),
      [](uint8_t byte) { return byte != 0; }) ?
    DirectPathCoherentExperiment::planSha256(sidecar.retainedLineage->radarPlanHash) : std::string{};
  bound.temporal.delayDriftPerHz = drift;
  bound.temporal.interpolateDelay = drift != 0;
  bound.temporal.heterodyneCenterHz = 0; // Corrected maps have already removed it.
  require(input.correlationSamples && input.processingSampleRateHz(),
    "Coherent producer has no local DFT phase-origin sample geometry");
  require(!bound.temporal.delaySampleRateHz ||
      bound.temporal.delaySampleRateHz == double(input.processingSampleRateHz()),
    "Coherent producer processed sample rate differs from its retained geometry");
  bound.temporal.delaySampleRateHz = double(input.processingSampleRateHz());
  uint64_t localDftPhaseOriginTwiceSamples = 0;
  if (!input.caf.empty())
    localDftPhaseOriginTwiceSamples =
      uint64_t(input.caf.front().rows() - 1) * input.correlationSamples;
  else if (input.sourceConfig)
    localDftPhaseOriginTwiceSamples =
      uint64_t(input.sourceConfig->geometry.doppler - 1) * input.correlationSamples;
  else if (input.canonicalSource)
    localDftPhaseOriginTwiceSamples = input.canonicalSource->localDftPhaseOriginTwiceSamples;
  require(localDftPhaseOriginTwiceSamples,
    "Coherent producer has no local DFT phase-origin row geometry");
  if (input.canonicalSource)
    require(!input.canonicalSource->localDftPhaseOriginTwiceSamples ||
      input.canonicalSource->localDftPhaseOriginTwiceSamples == localDftPhaseOriginTwiceSamples,
      "Coherent producer local DFT phase-origin identity differs from its retained geometry");
  bound.temporal.localDftPhaseOriginTwiceSamples = localDftPhaseOriginTwiceSamples;
  bound.fallbackBeamCount = 0;
  bound.fallbackBeamTolerance = input.integrationBeamTolerance;
  if (config_.selectedBeamProjection) {
    require(input.beamCount == config_.declaredSpatialTrials && !drift && !rateCount,
      "Selected-beam producer requires its exact integer-path fusion plan");
    bound.temporal.beamCount = bound.fallbackBeamCount = input.beamCount;
    bound.fallbackBeamTolerance = 0;
  }
  bound.migrationRateIndex = rateCount ? rateIndex : UINT32_MAX; bound.migrationRateCount = rateCount;
  bound.migrationRate = rateCount ? rate : 0;
  return bound;
}
inline DirectPathCoherentExperiment::Result ExperimentReader::append(const ValidatedSnapshot& validated) {
  require(config_.migrationRates.empty(), "Migration requires appendAll; upstream rate winners are forbidden");
  auto all = appendAll(validated);
  fallback_ = std::move(all.front().fallback);
  return std::move(all.front().result);
}
inline std::vector<ExperimentReader::RateResult> ExperimentReader::appendAll(const std::filesystem::path& path) {
  return appendAll(loadValidatedSnapshot(path));
}
inline RetainedAdmission ExperimentReader::admission(const ValidatedSnapshot& source) {
  auto result = admitRetained(source.sidecar, RetainedLineage::Representation::complexFloat32,
    source.config.surveillanceChannels);
  if (!result.coherent) return result;
  const auto& p = *source.sidecar.retainedLineage; const auto& c = source.config;
  // Native snapshots retain FP32 CAF even though the replay decoder widens
  // those values to FP64. The resident configuration is backend identity only.
  const bool dedicated = c.reference.mode == resident::ReferenceMode::capturedDedicated;
  if (p.referenceChannelIds != c.reference.channels ||
      (p.reference == RetainedLineage::Reference::dedicated) != dedicated ||
      p.canonicalSampleRateHz != source.sidecar.sampleRateHz ||
      p.canonicalFirstSample != source.sidecar.firstSample || p.canonicalEndSample != source.sidecar.endSample ||
      source.sidecar.identity.configHash != resident::wire::configHash(c) ||
      source.sidecar.sourceHash != c.replay.sourceHash || source.sidecar.rfHash != c.replay.rfHash ||
      source.sidecar.actualGainDb != c.replay.actualGainDb)
    return {false, false, "retained_native_lineage_mismatched", "retained_native_lineage_mismatched"};
  for (size_t channel = 0; channel < c.surveillanceChannels.size(); ++channel) {
    const auto id = std::find(p.gainChannelIds.begin(), p.gainChannelIds.end(), c.surveillanceChannels[channel]);
    if (channel >= c.replay.actualGainDb.size() || id == p.gainChannelIds.end() ||
        p.actualGainDb[size_t(id - p.gainChannelIds.begin())] != c.replay.actualGainDb[channel])
      return {false, false, "retained_native_gain_lineage_mismatched", "retained_native_gain_lineage_mismatched"};
  }
  return result;
}
inline ExperimentReader::DecodedFrame ExperimentReader::decode(const ValidatedSnapshot& validated) const {
  const auto& sidecar = validated.sidecar; const auto& config = validated.config;
  const auto& snapshot = validated.snapshot;
  const auto& a = sidecar.identity; const auto& b = snapshot.identity;
  require(a.epoch == b.epoch && a.logicalFrame == b.logicalFrame && a.generation == b.generation &&
    a.consumedSequence == b.consumedSequence && a.signalTimestampMs == b.signalTimestampMs &&
    a.trackerTransaction == b.trackerTransaction && a.configHash == b.configHash &&
    a.moduleHash == b.moduleHash && a.rawIqHash == b.rawIqHash && a.deviceHash == b.deviceHash,
    "Replay coherent snapshot/sidecar identity differs");
  require(sidecar.endSample > sidecar.firstSample &&
    sidecar.endSample - sidecar.firstSample == config.geometry.clutterSamples &&
    sidecar.sampleRateHz == config.sampleRate &&
    sidecar.identity.configHash == resident::wire::configHash(config), "Replay raw span or configuration lineage differs");
  require(config.surveillanceChannels == config_.channelIds, "Replay spatial channel identity differs");
  require(config_.upstreamPlanSha256.empty() || (sidecar.retainedLineage && config_.upstreamPlanSha256 ==
    DirectPathCoherentExperiment::planSha256(sidecar.retainedLineage->radarPlanHash)), "Replay upstream radar plan identity differs");
  DecodedFrame decoded; decoded.admission = admission(validated); decoded.caf = channelMaps(validated);
  decoded.source = sidecar; decoded.sourceConfig = config; decoded.sequence = sidecar.identity.logicalFrame;
  decoded.firstSample = sidecar.firstSample; decoded.endSample = sidecar.endSample; decoded.sampleRateHz = sidecar.sampleRateHz;
  decoded.correlationSamples = config.correlation; decoded.carrierHz = config.temporalCarrierHz();
  decoded.referenceConditioningBandwidthHz = config.reference.bandwidthHz;
  decoded.integrationMotionBins = config.detector.integrationMotionBins;
  decoded.integrationBeamTolerance = config.detector.integrationBeamTolerance; decoded.beamCount = config.fusion.beams;
  for (const auto& block : snapshot.blocks) {
    Sha256 hash; hash.update(block.bytes.data(), block.bytes.size()); decoded.blockHashes.push_back(hash.finishBytes());
  }
  if (sidecar.retainedLineage && sidecar.retainedLineage->referenceGaugeChannelId != config_.anchorChannelId)
    decoded.admission = {false, false, "reference_gauge_channel_mismatched", "reference_gauge_channel_mismatched"};
  decoded.power = std::make_unique<DirectPathCoherentExperiment::ComplexMap>(config.geometry.doppler, config.geometry.delays);
  decoded.power->delay.assign(config.delayAxis.begin(), config.delayAxis.end());
  decoded.power->doppler.assign(config.dopplerAxis.begin(), config.dopplerAxis.end());
  const auto& currentPower = snapshot.blocks.at(
    uint32_t(resident_replay::BlockKind::currentPower) - 1).bytes;
  const Reader powerReader{{currentPower.data(), currentPower.size()}};
  const auto& fused = snapshot.blocks.at(uint32_t(resident_replay::BlockKind::fused) - 1).bytes;
  const Reader fusedReader{{fused.data(), fused.size()}};
  decoded.beams.resize(size_t(config.geometry.doppler) * config.geometry.delays);
  for (uint32_t row = 0; row < config.geometry.doppler; ++row)
    for (uint32_t column = 0; column < config.geometry.delays; ++column) {
      const size_t cell = size_t(row) * config.geometry.delays + column;
      decoded.power->data[row][column] = DirectPathCoherentExperiment::Complex(
        powerReader.f64(cell * 8), 0);
      decoded.beams[cell] = config.fusion.beams ? uint32_t(fusedReader.f64(cell * 16 + 8)) + 1 : 0;
    }
  // Compare coherent and noncoherent integration on the exact same immutable
  // spatial projection. Resident currentPower may be the cellwise beam-bank
  // winner, which is not the fixed projection consumed by this experiment.
  // Using it as the fallback made the paired test mathematically mismatched.
  if (decoded.admission.coherent && config_.matchedProjectionPower &&
      !config_.selectedBeamProjection)
    for (uint32_t row = 0; row < config.geometry.doppler; ++row)
    for (uint32_t column = 0; column < config.geometry.delays; ++column) {
      DirectPathCoherentExperiment::Complex projected{};
      for (size_t channel = 0; channel < decoded.caf.size(); ++channel)
        projected += config_.spatialCoefficients[channel] * decoded.caf[channel].data[row][column];
      decoded.power->data[row][column] = {std::norm(projected), 0};
    }
  decoded.frame = {sidecar.captureEpoch,sidecar.identity.logicalFrame,sidecar.firstSample,sidecar.endSample,sidecar.tuningHz,sidecar.gainCalibrationEpoch,sidecar.sampleRateHz,true,true};
  const auto anchor = std::find(config.surveillanceChannels.begin(), config.surveillanceChannels.end(), config_.anchorChannelId);
  require(anchor != config.surveillanceChannels.end(), "Replay experiment anchor channel unavailable");
  const auto anchorIndex = size_t(std::distance(config.surveillanceChannels.begin(), anchor));
  const auto& raw = snapshot.blocks.at(uint32_t(resident_replay::BlockKind::rawIq) - 1).bytes;
  const auto& reference = snapshot.blocks.at(uint32_t(resident_replay::BlockKind::referenceIq) - 1).bytes;
  const auto samples = config.geometry.clutterSamples; require(raw.size() == size_t(samples) * config.geometry.channels * 16 && reference.size() == size_t(samples) * 16, "Replay IQ pilot layout differs");
  const Reader rawReader{{raw.data(), raw.size()}}, referenceReader{{reference.data(), reference.size()}}; std::vector<DirectPathCoherentExperiment::Complex> pilotReference(samples), pilotAnchor(samples);
  for (uint32_t sample = 0; sample < samples; ++sample) { pilotReference[sample] = {referenceReader.f64(size_t(sample) * 16), referenceReader.f64(size_t(sample) * 16 + 8)}; const size_t offset = (anchorIndex * size_t(samples) + sample) * 16; pilotAnchor[sample] = {rawReader.f64(offset), rawReader.f64(offset + 8)}; }
  decoded.pilot = DirectPathCoherentExperiment::estimatePilot(pilotReference.data(), pilotAnchor.data(), samples,
    decoded.frame, config_.anchorChannelId);
  if (!decoded.admission.coherent || (usesSpatialSum() && !decoded.admission.spatial)) decoded.pilot.reset();
  return decoded;
}
inline std::vector<ExperimentReader::RateResult> ExperimentReader::appendAll(const ValidatedSnapshot& validated) {
  require(!config_.selectedBeamProjection, "Snapshot has no authenticated selected complex projection");
  return appendDecoded(decode(validated));
}
inline std::vector<ExperimentReader::RateResult> ExperimentReader::appendAll(const pipeline::NativeCafView& view,
    Sidecar source, const RecordingProvenance& recorded) {
  return appendPrepared(prepareRecorded(view, std::move(source), recorded));
}
inline std::vector<ExperimentReader::RateResult> ExperimentReader::appendAll(const pipeline::NativeCafView& view) {
  require(bool(view.liveAcquisition), "Live retained ingress unavailable");
  const auto& live = *view.liveAcquisition;
  // Only the common numeric source fields are normalized. No recording,
  // resident-config, binary, raw-IQ or snapshot hash is invented for live IQ.
  Sidecar source; source.captureEpoch = live.captureEpoch; source.firstSample = live.firstSample;
  source.endSample = live.endSample; source.sampleRateHz = live.sampleRateHz; source.tuningHz = live.tuningHz;
  source.gainCalibrationEpoch = live.captureEpoch;
  source.identity.logicalFrame = source.identity.consumedSequence = view.publicationSequence;
  if (live.metadata) source.actualGainDb = live.metadata->perChannelGainDb;
  source.retainedLineage = canonicalRetainedLineage(view, RetainedLineage::Representation::complexFloat64);
  const auto admitted = admitRetained(view, RetainedLineage::Representation::complexFloat64);
  return appendDecoded(decodeCanonical(view, std::move(source), admitted));
}
inline std::vector<ExperimentReader::RateResult> ExperimentReader::appendDecoded(DecodedFrame decoded,
    utility::FixedExecutor* familyExecutor) {
  require((config_.selectedBeamProjection || !decoded.caf.empty()) && decoded.frame.endSample > decoded.frame.firstSample &&
    decoded.frame.sampleRateHz && decoded.frame.sampleRateHz == decoded.sampleRateHz,
    "Retained canonical sample support unavailable");
  const auto& sidecar = decoded.source;
  if (previous_) {
    require(experiment_detail::same(*previous_, sidecar) &&
      experiment_detail::sameCanonical(previousCanonical_, decoded.canonicalSource), "Replay coherent lineage identity changed");
    const bool live = decoded.canonicalSource && decoded.canonicalSource->liveAcquisition;
    require(sidecar.identity.logicalFrame == previous_->identity.logicalFrame + 1 &&
      (live || sidecar.identity.generation == previous_->identity.generation + 1) &&
      sidecar.identity.consumedSequence > previous_->identity.consumedSequence && sidecar.firstSample > previous_->firstSample &&
      previousFrame_ && decoded.frame.firstSample > previousFrame_->firstSample,
      "Replay coherent sidecars reordered or discontinuous");
  }
  require(config_.migrationRates.empty() || !previousFrame_ || decoded.frame.firstSample <= previousFrame_->endSample,
    "Migration history cannot cross a canonical-IQ gap");
  require(!previousFrame_ || !hopSamples_ || decoded.frame.firstSample - previousFrame_->firstSample == hopSamples_,
    "Replay coherent canonical-sample hop changed");
  require(config_.upstreamPlanSha256.empty() || (sidecar.retainedLineage && config_.upstreamPlanSha256 ==
    DirectPathCoherentExperiment::planSha256(sidecar.retainedLineage->radarPlanHash)), "Replay upstream radar plan identity differs");
  require(!decoded.caf.empty() || (config_.selectedBeamProjection && decoded.selectedComplex),
    "Selected projection-only frame lacks its canonical complex winner");
  const auto& geometry = decoded.caf.empty() ? *decoded.selectedComplex : decoded.caf.front();
  const auto rows = geometry.rows(), columns = geometry.cols();
  const auto delayAxis = geometry.delay;
  const auto dopplerAxis = geometry.doppler;
  const auto channels = decoded.caf.size(); const uint64_t samples = decoded.frame.endSample - decoded.frame.firstSample;
  const bool migration = !config_.migrationRates.empty();
  const size_t count = migration ? config_.migrationRates.size() : 1;
  std::vector<RangeMigrationReplay::Result> corrected;
  if (migration) {
    const uint64_t processed = uint64_t(rows) * decoded.correlationSamples;
    require(processed && processed <= samples && samples - processed < rows,
      "Migration raw sample span is incompatible with correlation blocks");
    require(config_.spatialCoefficients.size() == channels, "Migration projection channel count differs");
    corrected.resize(channels); size_t firstActive = channels;
    for (size_t channel = 0; channel < channels; ++channel) {
      if (config_.spatialCoefficients[channel] == DirectPathCoherentExperiment::Complex{}) continue;
      corrected[channel] = RangeMigrationReplay::process(decoded.caf[channel], decoded.sampleRateHz,
        decoded.correlationSamples, config_.migrationRates, migration_);
      if (firstActive == channels) firstActive = channel;
    }
    require(firstActive != channels, "Migration projection has no active channel");
    // Exact-zero coefficients cannot contribute to this immutable projection.
    // Preserve the full channel topology/shape while skipping their transforms.
    for (auto& channel : corrected) if (channel.banks.empty()) {
      const auto& geometry = corrected[firstActive];
      channel.rows = geometry.rows; channel.columns = geometry.columns; channel.firstColumn = geometry.firstColumn;
      for (const auto& source : geometry.banks) {
        RangeMigrationReplay::Bank bank; bank.delayRateBinsPerSecond = source.delayRateBinsPerSecond;
        bank.whiteNoiseGain = source.whiteNoiseGain; bank.cells.resize(uint64_t(channel.rows) * channel.columns);
        channel.banks.push_back(std::move(bank));
      }
    }
  }
  const auto motion = track_before_detect::decodeMotionBins(decoded.integrationMotionBins);
  require(!config_.selectedBeamProjection || (!motion.fractionalDelay &&
    motion.delay == config_.temporal.delayMotionBins && motion.doppler == config_.temporal.dopplerMotionBins),
    "Selected-beam replay requires the exact declared integer-motion plan");
  const uint64_t observedHop = previousFrame_ ? decoded.frame.firstSample - previousFrame_->firstSample : 0;
  require(observedHop <= UINT32_MAX, "Replay coherent sample hop exceeds drift bounds");
  const double drift = motion.fractionalDelay && observedHop ?
    track_before_detect::delayDriftPerHz(uint32_t(observedHop), decoded.carrierHz) : 0;
  const bool bindHop = previous_ && !hopSamples_;
  const auto& preparedMigration = corrected;
  if (experiments_.empty() || bindHop) {
    auto bound = producerBinding(decoded, drift, 0, 0, 0);
    // CPI span is not the hop when capture windows overlap. The first call
    // has no multi-CPI output; seed final immutable engines once lineage locks
    // the hop, preserving both complex and canonical nearest-cell histories.
    if (!migration) {
      bound.temporal.interpolateDelay = motion.fractionalDelay;
      bound.temporal.heterodyneCenterHz = dopplerAxis.at(rows / 2);
      bound.fallbackBeamCount = decoded.beamCount;
    }
    std::vector<std::unique_ptr<DirectPathCoherentExperiment>> initialized;
    if (bindHop) require(bootstrap_.size() == count, "Replay coherent first-frame bootstrap unavailable");
    for (size_t index = 0; index < count; ++index) {
      if (migration) {
        bound = producerBinding(decoded, drift, uint32_t(index), uint32_t(count),
          preparedMigration.front().banks[index].delayRateBinsPerSecond);
      }
      auto engine = std::make_unique<DirectPathCoherentExperiment>(bound, true, reduction_);
      if (bindHop) {
        auto& first = bootstrap_[index];
        std::vector<DirectPathCoherentExperiment::ComplexMap*> pointers;
        for (auto& map : first.caf) pointers.push_back(&map);
        const auto* auditCells = bound.fixedHypothesisAudit ?
          &bound.fixedHypothesisAudit->cells : nullptr;
        engine->process(pointers, config_.channelIds, first.frame, first.pilot,
          *first.power, migration ? nullptr : &first.beams, nullptr, auditCells,
          first.selectedComplex.get());
      }
      initialized.push_back(std::move(engine));
    }
    experiments_ = std::move(initialized);
  }
  std::vector<RateResult> results;
  try { for (size_t index = 0; index < count; ++index) {
    RateResult item; item.rateIndex = uint32_t(index); item.source = sidecar; item.canonicalSource = decoded.canonicalSource;
    item.admission = decoded.admission;
    item.measuredPilot = decoded.pilot;
    item.hopSamples = observedHop; item.delayDriftPerHz = drift;
    item.correlationSamples = decoded.correlationSamples; item.rateCorrectedFallback = migration;
    auto maps = migration ? std::vector<DirectPathCoherentExperiment::ComplexMap>{} : std::move(decoded.caf);
    if (migration) {
      const auto& geometry = preparedMigration.front();
      item.delayRateBinsPerSecond = geometry.banks[index].delayRateBinsPerSecond; item.firstColumn = geometry.firstColumn;
      item.heterodyneCenterHz = dopplerAxis.at(geometry.rows / 2);
      item.whiteNoiseGain = geometry.banks[index].whiteNoiseGain;
      for (const auto& channel : preparedMigration) {
        maps.emplace_back(geometry.rows, geometry.columns); auto& map = maps.back();
        map.doppler.assign(dopplerAxis.begin(), dopplerAxis.end());
        map.delay.assign(delayAxis.begin() + geometry.firstColumn,
          delayAxis.begin() + geometry.firstColumn + geometry.columns);
        for (uint32_t row = 0; row < geometry.rows; ++row)
          for (uint32_t col = 0; col < geometry.columns; ++col)
            map.data[row][col] = channel.banks[index].cells[uint64_t(row) * geometry.columns + col] *
              std::polar(1., -2 * std::acos(-1.) * item.heterodyneCenterHz * map.delay[col] / decoded.sampleRateHz);
      }
      item.fallback = std::make_unique<DirectPathCoherentExperiment::ComplexMap>(geometry.rows, geometry.columns);
      item.fallback->delay = maps.front().delay; item.fallback->doppler = maps.front().doppler;
      for (uint32_t row = 0; row < geometry.rows; ++row)
        for (uint32_t col = 0; col < geometry.columns; ++col) {
          DirectPathCoherentExperiment::Complex spatial{};
          for (size_t channel = 0; channel < maps.size(); ++channel)
            spatial += config_.spatialCoefficients[channel] * maps[channel].data[row][col];
          item.fallback->data[row][col] = {std::norm(spatial), 0};
          item.recordedBeams.push_back(decoded.beams[size_t(row) * columns + geometry.firstColumn + col]);
        }
    } else { item.fallback = std::move(decoded.power); item.recordedBeams = std::move(decoded.beams); }
    std::vector<DirectPathCoherentExperiment::ComplexMap*> pointers;
    for (auto& map : maps) pointers.push_back(&map);
    const auto* auditCells = config_.fixedHypothesisAudit ?
      &config_.fixedHypothesisAudit->cells : nullptr;
    item.result = experiments_[index]->process(pointers, config_.channelIds, decoded.frame,
      decoded.pilot, *item.fallback, migration ? nullptr : &item.recordedBeams, nullptr, auditCells,
      decoded.selectedComplex.get(), familyExecutor);
    if (!decoded.admission.coherent) item.result.reason = decoded.admission.coherentUnavailable;
    else if (usesSpatialSum() && !decoded.admission.spatial)
      item.result.reason = decoded.admission.spatialUnavailable;
    if (!previous_) {
      require(item.result.sourceCount == 1, "Replay coherent first-frame input rejected");
      DecodedFrame first; first.caf = std::move(maps);
      first.power = std::make_unique<DirectPathCoherentExperiment::ComplexMap>(*item.fallback);
      first.beams = item.recordedBeams; first.frame = decoded.frame; first.pilot = decoded.pilot;
      if (decoded.selectedComplex)
        first.selectedComplex = std::make_unique<DirectPathCoherentExperiment::ComplexMap>(*decoded.selectedComplex);
      bootstrap_.push_back(std::move(first));
    }
    item.declaredPerCellTrials = item.result.producer().perRateTrials;
    item.combinedPerCellTrials = item.result.producer().combinedTrials;
    results.push_back(std::move(item));
  }} catch (...) { experiments_.clear(); bootstrap_.clear(); throw; }
  if (bindHop) { hopSamples_ = observedHop; bootstrap_.clear(); }
  previous_ = sidecar; previousFrame_ = decoded.frame; previousCanonical_ = decoded.canonicalSource;
  return results;
}

} // namespace blah2::integration::coherent_replay
