#pragma once

#include "process/detection/CfarDetector1D.h"
#include "process/detection/Interpolate.h"
#include "process/integration/CoherentPathEvidence.h"
#include <map>

namespace blah2::detection {

// Offline/research consumer of canonical fixed projections, CFAR and
// interpolation. No runtime factory, configuration endpoint or GPU claim.
class CoherentCfarUnion {
public:
  using Engine = integration::CoherentPathEvidence;
  struct Config {
    double pfa = .001, minimumAbsDopplerHz = 0, familyPfaFraction = .25;
    uint32_t guard = 1, training = 8, spatialTrials = 1, workers = 2;
    // Breadth above 256 is an explicit offline efficacy experiment, not a
    // live-cadence qualification. It never discounts omitted hypotheses.
    uint32_t selectedCandidateLimit = 256;
    int32_t minimumDelay = 0;
    uint64_t maximumWork = uint64_t(1) << 27, maximumBytes = 64u << 20;
    uint64_t maximumRepairs = 4096;
  };
  struct Candidate {
    uint64_t cell = 0, hypothesis = UINT64_MAX;
    double delay = 0, doppler = 0, snr = 0, ratio = 0;
    Engine::FixedHypothesis fixed;
  };
  static_assert(sizeof(Candidate) == 64, "Offline union memory admission changed");
  // Bounded radar-only replay evidence. Selection and publication never read
  // this transcript; evaluation truth is joined only after replay completes.
  struct SelectedCut {
    uint64_t cell = 0;
    uint32_t depth = 0, beam = 0, phases = 0, evaluatedPhases = 0;
    uint32_t bestPhase = UINT32_MAX, candidatePhase = UINT32_MAX;
    Engine::FixedHypothesis family;
    double delay = 0, doppler = 0, selectionRatio = 0, coherentRatio = 0;
    double coherentPower = 0, trainingSum = 0;
    uint32_t trainingCells = 0;
    const char* fate = "geometric_support_unavailable";
  };
  struct Result {
    bool available = false, complete = false;
    std::string reason = "warmup";
    const char* selectionPolicy = "all_native_cells";
    // declaredSearchTrials is execution/search exposure, not a map-wide PFA
    // divisor. Canonical configured PFA is a family rate per native CUT.
    uint64_t declaredTrials = 0, declaredSearchTrials = 0, evaluated = 0, acceptedEvents = 0;
    uint64_t selectedCells = 0, omittedCells = 0, selectedSearchTrials = 0, omittedSearchTrials = 0;
    uint64_t projectedHypotheses = 0, matchedGpuFamilies = 0, matchedGpuPhases = 0, matchedCpuFamilies = 0;
    uint32_t gpuRankedBanks = 0;
    uint64_t workBound = 0, byteBound = 0, repairs = 0, candidateCapacity = 0;
    std::array<uint64_t, 3> acceptedCells{}, evaluatedCells{}, selectedBankCells{}, omittedBankCells{};
    std::array<uint64_t, 3> interpolatedEvents{}, interpolationRejected{}, candidateBankCells{};
    std::array<uint64_t, 3> selectedSubthresholdBankCells{};
    std::array<double, 3> maximumCutToThreshold{};
    std::array<integration::EvidenceLineage, 3> windows{};
    std::vector<Candidate> candidates;
    std::vector<SelectedCut> selectedCuts;
    struct RoutingPeak { uint64_t cell; double ratio; };
    // Replay observation only: never consumed by nomination, CFAR or publication.
    bool routingPeakDiagnosticsAvailable = false;
    const char* routingPeakDiagnosticsReason = "dense_or_unavailable";
    std::array<uint64_t, 3> routingPeakTotals{};
    std::array<std::vector<RoutingPeak>, 3> routingPeaks;
    double milliseconds = 0, familyPfa = 0, hypothesisPfa = 0;
  };
  explicit CoherentCfarUnion(Config config) : config_(config) {
    checkedWorkers(config);
    CfarDetector1D validate(config.pfa, int8_t(config.guard), int8_t(config.training),
      config.minimumDelay, config.minimumAbsDopplerHz);
  }
  struct AuditProjection {
    uint64_t hypothesis = UINT64_MAX;
    Engine::FixedHypothesis fixed;
    double power = 0, trainingSum = 0, threshold = 0, ratio = 0;
    uint32_t trainingCells = 0;
    bool accepted = false;
  };
  struct AuditCell {
    uint64_t cell = 0, examined = 0, supported = 0, accepted = 0;
    uint32_t depth = 0;
    integration::EvidenceLineage window;
    AuditProjection maximumRatio, maximumPower, guidedWinner, guidedMaximumRatio;
  };
  struct CurvaturePair {
    AuditProjection zero, best; // Identical fixed hypothesis and CUT/training support.
    double bestRate = 0, apertureSeconds = 0;
    double zeroCoherence = std::numeric_limits<double>::quiet_NaN();
    double bestCoherence = std::numeric_limits<double>::quiet_NaN();
    std::vector<uint64_t> trainingNativeCells;
  };
  struct AuditResult {
    bool available = false, complete = false;
    std::string reason = "warmup";
    uint64_t declaredTrials = 0, readyTrials = 0, workBound = 0, byteBound = 0;
    double hypothesisPfa = 0, milliseconds = 0;
    std::vector<AuditCell> cells;
    uint64_t zeroRateDeclaredTrials = 0, evaluatedRateTrials = 0;
    std::vector<CurvaturePair> curvature;
  };
  static void validateCurvatureRates(const std::vector<double>& rates) {
    if (rates.empty()) return; // Existing audit has no curvature work or policy change.
    if (rates.size() > 9 || rates.front() != 0)
      throw std::invalid_argument("Curvature audit requires zero first and at most nine explicit rates");
    for (size_t index = 0; index < rates.size(); ++index)
      if (!std::isfinite(rates[index]) ||
          std::find(rates.begin(), rates.begin() + index, rates[index]) != rates.begin() + index)
        throw std::invalid_argument("Curvature audit rates must be finite and unique");
  }
  // Offline diagnostic only: enumerate the COMPLETE fixed hypothesis bank at
  // 1..64 prescribed native cells, independent of top-K nomination. Callers
  // freeze radar-only coordinates before replay and join evaluation truth to
  // this output afterward. No audit output is a publication or track vote.
  // The same fixed projection, ordered training and full per-CUT trial charge
  // distinguish guide loss, phase-numerator loss and absent matched-CFAR gain.
  AuditResult auditCells(const Engine& engine, const std::array<Engine::Bank, 3>& maxima,
      const std::vector<uint64_t>& terminals, const integration::EvidenceWorkBudget* budget = nullptr,
      const std::vector<double>& rates = {}) {
    AuditResult result; const auto started = std::chrono::steady_clock::now();
    validateCurvatureRates(rates);
    const auto plan = engine.fixedHypothesisPlan();
    if (terminals.size() > 64 || config_.spatialTrials < plan.beams || config_.spatialTrials % plan.beams)
      throw std::invalid_argument("Fixed audit cell or spatial trial contract invalid");
    result.declaredTrials = plan.declaredTrials / plan.beams * config_.spatialTrials;
    result.readyTrials = plan.readyTrials;
    result.zeroRateDeclaredTrials = result.declaredTrials;
    if (!rates.empty()) {
      // Depth two cannot identify residual curvature separately from frequency.
      // Charge every declared rate at depths four/eight, including unready banks.
      result.declaredTrials = (plan.depthTwoTrials +
        (plan.declaredTrials - plan.depthTwoTrials) * rates.size()) / plan.beams * config_.spatialTrials;
      const auto shallow = std::min(plan.readyTrials, plan.depthTwoTrials);
      result.readyTrials = shallow + (plan.readyTrials - shallow) * rates.size();
    }
    result.hypothesisPfa = config_.pfa * config_.familyPfaFraction / double(result.declaredTrials);
    if (plan.refusal) { result.reason = plan.refusal; return result; }
    if (!plan.readyTrials) return result;
    const uint64_t cells = uint64_t(plan.rows) * plan.columns;
    integration::validateEvidenceTerminals(&terminals, cells);
    const uint64_t width = 2 * (config_.guard + config_.training) + 1;
    const uint64_t jobs = std::min(uint64_t(config_.workers), plan.readyTrials);
    result.workBound = terminals.size() * (plan.projectionPointWork * (width + 2) +
      3 * plan.projectionRowWork + plan.readyTrials * (3 * width * 24 + 256));
    result.byteBound = (jobs + 1) * terminals.size() * 3 * sizeof(AuditCell) +
      jobs * (3 * width * 96 + (128u << 10));
    if (!rates.empty()) {
      // Conservatively include each additional projection, its curvature
      // rotations/coherence denominator, and simultaneous zero/rate patches.
      result.workBound = result.workBound * rates.size() +
        terminals.size() * plan.readyTrials * rates.size() * 8 * 16;
      result.byteBound += (jobs + 1) * terminals.size() * 3 * (sizeof(CurvaturePair) + width * sizeof(uint64_t)) +
        jobs * 3 * width * 96;
    }
    if (result.workBound > config_.maximumWork || result.byteBound > config_.maximumBytes) {
      result.reason = "fixed_audit_work_or_memory_capacity_exceeded"; return result;
    }
    try {
      if (budget) budget->check();
      std::vector<AuditCell> shape;
      std::vector<std::array<uint64_t, 3>> guide(terminals.size(), {UINT64_MAX, UINT64_MAX, UINT64_MAX});
      std::vector<std::array<Engine::FixedFamily, 3>> families(terminals.size());
      const uint32_t readyDepth = engine.fixedHypothesisAt(plan.readyTrials - 1).depth;
      for (size_t bank = 0; bank < 3; ++bank) {
        const auto& maximum = maxima[bank];
        if (maximum.ready != ((2u << bank) <= readyDepth))
          throw std::invalid_argument("Fixed audit maximum readiness differs");
        if (!maximum.ready) continue;
        const bool sparse = !maximum.terminalCells.empty();
        const uint64_t stored = sparse ? maximum.terminalCells.size() : cells;
        if (sparse) integration::validateEvidenceTerminals(&maximum.terminalCells, cells);
        if (!maximum.map || maximum.map->rows() != (sparse ? 1u : plan.rows) ||
            maximum.map->cols() != (sparse ? stored : plan.columns) || maximum.valid.size() != stored ||
            maximum.motion.size() != stored || maximum.phaseTrial.size() != stored || maximum.depth != (2u << bank) ||
            maximum.map->delay.size() != (sparse ? 0u : plan.columns) ||
            maximum.map->doppler.size() != (sparse ? 0u : plan.rows))
          throw std::invalid_argument("Fixed audit maximum geometry differs");
      }
      for (size_t index = 0; index < terminals.size(); ++index) for (size_t bank = 0; bank < 3; ++bank) {
        const auto& maximum = maxima[bank]; if (!maximum.ready) continue;
        AuditCell cell; cell.cell = terminals[index]; cell.depth = maximum.depth; cell.window = maximum.window;
        // Native coordinates own the fixed projections; compact storage owns
        // only the guide's motion/phase. Never reinterpret 1 x N as map axes.
        const auto storage = integration::evidenceStorageIndex(maximum.terminalCells, cell.cell);
        if (storage >= maximum.valid.size())
          throw std::invalid_argument("Fixed audit cell is absent from sparse maximum");
        shape.push_back(cell);
        if (maximum.valid[storage]) {
          const auto family = engine.fixedHypothesisFamily(maximum.depth, cell.cell, maximum.motion[storage]);
          if (family.count == maximum.phaseTrials && family.count && maximum.phaseTrial[storage] < family.count) {
            families[index][bank] = family;
            guide[index][bank] = family.first + maximum.phaseTrial[storage];
          } else throw std::invalid_argument("Fixed audit guided phase differs");
        }
      }
      if (!executor_) executor_ = std::make_unique<utility::FixedExecutor>(config_.workers);
      std::vector<std::vector<AuditCell>> completed(jobs, shape);
      std::vector<std::vector<CurvaturePair>> curved;
      if (!rates.empty()) curved.assign(jobs, std::vector<CurvaturePair>(shape.size()));
      const auto prefer = [](const AuditProjection& value, const AuditProjection& before, bool power) {
        const double a = power ? value.power : value.ratio, b = power ? before.power : before.ratio;
        return before.hypothesis == UINT64_MAX || a > b || (a == b && value.hypothesis < before.hypothesis);
      };
      executor_->parallel_for(jobs, [&](size_t slot) {
        CfarDetector1D detector(result.hypothesisPfa, int8_t(config_.guard), int8_t(config_.training),
          config_.minimumDelay, config_.minimumAbsDopplerHz);
        for (uint64_t id = slot; id < plan.readyTrials; id += jobs) {
          if (budget) budget->check();
          const auto hypothesis = engine.fixedHypothesisAt(id);
          const size_t bank = hypothesis.depth == 2 ? 0 : hypothesis.depth == 4 ? 1 : 2;
          for (auto& cell : completed[slot]) {
            if (cell.depth != hypothesis.depth) continue;
            ++cell.examined;
            Engine::FixedCurvaturePatch zero;
            if (!rates.empty()) zero = engine.fixedHypothesisCurvaturePatch(id, cell.cell,
              config_.guard + config_.training, 0, budget);
            if (!rates.empty() && hypothesis.depth != 2) for (double rate : rates)
              if (std::abs(rate) > zero.maximumAbsRateHzPerSecond)
                throw std::invalid_argument("Curvature audit exceeds slow-time phase capacity");
            const auto fixed = rates.empty() ? engine.fixedHypothesisPatch(id, cell.cell,
              config_.guard + config_.training, budget) : std::move(zero.projection);
            if (cell.window.epoch != fixed.lineage.epoch || cell.window.newestSequence != fixed.lineage.newestSequence ||
                cell.window.depth != fixed.lineage.depth || cell.window.sequences != fixed.lineage.sequences ||
                cell.window.firstSamples != fixed.lineage.firstSamples || cell.window.endSamples != fixed.lineage.endSamples)
              throw std::invalid_argument("Fixed audit maximum aperture differs");
            const uint32_t row = cell.cell / plan.columns ? 1 : 0;
            const uint32_t column = std::min(uint32_t(cell.cell % plan.columns), config_.guard + config_.training);
            if (maxima[bank].terminalCells.empty() &&
                (fixed.map->delay[column] != maxima[bank].map->delay[cell.cell % plan.columns] ||
                 fixed.map->doppler[row] != maxima[bank].map->doppler[cell.cell / plan.columns]))
              throw std::invalid_argument("Fixed audit maximum axes differ");
            if (!fixed.valid[uint64_t(row) * fixed.map->cols() + column] ||
                fixed.map->delay[column] < config_.minimumDelay ||
                std::abs(fixed.map->doppler[row]) < config_.minimumAbsDopplerHz) continue;
            const auto training = orderedPatchTraining(fixed, row, column, config_.guard);
            if (!training.count) continue;
            AuditProjection value; value.hypothesis = id; value.fixed = hypothesis;
            value.power = std::norm(fixed.map->data[row][column]); value.trainingSum = training.sum;
            value.trainingCells = training.count; value.threshold = detector.matchedThreshold(training);
            value.ratio = value.threshold > 0 ? std::min(std::numeric_limits<double>::max(), value.power / value.threshold) :
              value.power > 0 ? std::numeric_limits<double>::max() : 0;
            value.accepted = value.power > value.threshold;
            ++cell.supported; cell.accepted += value.accepted;
            if (prefer(value, cell.maximumRatio, false)) cell.maximumRatio = value;
            if (prefer(value, cell.maximumPower, true)) cell.maximumPower = value;
            const auto index = std::lower_bound(terminals.begin(), terminals.end(), cell.cell) - terminals.begin();
            const uint64_t guided = guide[index][bank];
            if (guided == id) cell.guidedWinner = value;
            // fixedHypothesisFamily supplies the actual declared phase count,
            // including the single-phase policy; never assume refinement.
            const auto family = families[index][bank];
            if (guided != UINT64_MAX && id >= family.first && id < family.first + family.count &&
                prefer(value, cell.guidedMaximumRatio, false)) cell.guidedMaximumRatio = value;
            if (!rates.empty()) {
              auto& paired = curved[slot][size_t(&cell - completed[slot].data())];
              const size_t count = hypothesis.depth == 2 ? 1 : rates.size();
              for (size_t trial = 0; trial < count; ++trial) {
                AuditProjection tested = value; double coherence = zero.coherence;
                if (trial) {
                  const auto curvedPatch = engine.fixedHypothesisCurvaturePatch(id, cell.cell,
                    config_.guard + config_.training, rates[trial], budget);
                  const auto& projected = curvedPatch.projection;
                  if (projected.valid != fixed.valid || projected.map->delay != fixed.map->delay ||
                      projected.map->doppler != fixed.map->doppler ||
                      projected.lineage.epoch != fixed.lineage.epoch ||
                      projected.lineage.newestSequence != fixed.lineage.newestSequence ||
                      projected.lineage.depth != fixed.lineage.depth ||
                      projected.lineage.sequences != fixed.lineage.sequences ||
                      projected.lineage.firstSamples != fixed.lineage.firstSamples ||
                      projected.lineage.endSamples != fixed.lineage.endSamples)
                    throw std::invalid_argument("Curvature audit changed fixed CUT/training support or lineage");
                  const auto matched = orderedPatchTraining(projected, row, column, config_.guard);
                  tested.power = std::norm(projected.map->data[row][column]);
                  tested.trainingSum = matched.sum; tested.trainingCells = matched.count;
                  tested.threshold = detector.matchedThreshold(matched);
                  tested.ratio = tested.threshold > 0 ? std::min(std::numeric_limits<double>::max(), tested.power / tested.threshold) :
                    tested.power > 0 ? std::numeric_limits<double>::max() : 0;
                  tested.accepted = tested.power > tested.threshold; coherence = curvedPatch.coherence;
                }
                if (prefer(tested, paired.best, false)) {
                  paired.zero = value; paired.best = tested; paired.bestRate = rates[trial];
                  paired.apertureSeconds = zero.apertureSeconds;
                  paired.zeroCoherence = zero.coherence; paired.bestCoherence = coherence;
                  paired.trainingNativeCells.clear();
                  paired.trainingNativeCells.reserve(2 * config_.training);
                  for (uint32_t at = 0; at < fixed.map->cols(); ++at)
                    if (std::abs(int(at) - int(column)) > int(config_.guard) &&
                        fixed.valid[uint64_t(row) * fixed.map->cols() + at])
                      paired.trainingNativeCells.push_back(cell.cell - column + at);
                }
              }
            }
          }
        }
      });
      result.cells = std::move(shape);
      if (!rates.empty()) result.curvature.resize(result.cells.size());
      for (size_t index = 0; index < result.cells.size(); ++index) for (const auto& shard : completed) {
        auto& output = result.cells[index]; const auto& input = shard[index];
        output.examined += input.examined; output.supported += input.supported; output.accepted += input.accepted;
        for (const auto member : {&AuditCell::maximumRatio, &AuditCell::maximumPower,
             &AuditCell::guidedWinner, &AuditCell::guidedMaximumRatio}) {
          const auto& value = input.*member; auto& before = output.*member;
          if (value.hypothesis != UINT64_MAX && prefer(value, before, member == &AuditCell::maximumPower)) before = value;
        }
      }
      if (!rates.empty()) for (size_t index = 0; index < result.cells.size(); ++index) {
        for (const auto& shard : curved) if (shard[index].best.hypothesis != UINT64_MAX &&
            prefer(shard[index].best, result.curvature[index].best, false)) result.curvature[index] = shard[index];
        result.evaluatedRateTrials += result.cells[index].supported *
          (result.cells[index].depth == 2 ? 1 : rates.size());
      }
      result.available = result.complete = true; result.reason = "offline_complete_fixed_hypothesis_cell_audit";
    } catch (const std::exception& error) { result.cells.clear(); result.curvature.clear(); result.reason = error.what(); }
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return result;
  }
  Result process(const Engine& engine, const std::array<Engine::Bank, 3>& maxima,
      const integration::EvidenceWorkBudget* budget = nullptr) {
    Result result; const auto started = std::chrono::steady_clock::now();
    const auto plan = engine.fixedHypothesisPlan();
    const uint64_t cells = uint64_t(plan.rows) * plan.columns;
    if (config_.spatialTrials < plan.beams || config_.spatialTrials % plan.beams)
      throw std::invalid_argument("Offline union spatial trial charge differs from producer");
    result.declaredTrials = plan.declaredTrials / plan.beams * config_.spatialTrials;
    result.declaredSearchTrials = result.declaredTrials * cells;
    // No search has executed yet. Warmup and every early refusal retain the
    // complete declared exposure, including unready depths and omitted CUTs.
    result.omittedSearchTrials = result.declaredSearchTrials;
    result.familyPfa = config_.pfa * config_.familyPfaFraction;
    // Match the canonical detector/manifold per-CUT family contract. Charge
    // every hypothesis, including unready depths and omitted selected CUTs;
    // this is not a claim that familyPfa bounds the entire map's false alarms.
    result.hypothesisPfa = result.familyPfa / double(result.declaredTrials);
    const bool selected=requiresSelected(plan,result);
    const uint64_t jobs=std::min<uint64_t>(config_.workers,plan.readyTrials);
    if (plan.refusal) { result.reason = plan.refusal; return result; }
    if (selected) {
      if (plan.readyTrials) return selectedProcess(engine, maxima, plan, result, budget);
      result.reason = "fixed_union_work_or_memory_capacity_exceeded"; return result;
    }
    if (!plan.readyTrials) return result;
    // Canonical interpolation performs two linear axis lookups per candidate.
    // Admit that worst-case work up front; never truncate an overfull hypothesis
    // and call it a complete union. Candidate capacity never discounts trials.
    const uint64_t candidateWork = plan.readyTrials * (2 * (uint64_t(plan.rows) + plan.columns) + 64);
    result.candidateCapacity = std::min({uint64_t(4096), cells,
      (config_.maximumWork - result.workBound) / candidateWork});
    result.workBound += result.candidateCapacity * candidateWork;
    try {
      if (budget) budget->check();
      if (!executor_) executor_ = std::make_unique<utility::FixedExecutor>(config_.workers);
      CfarDetector1D detector(result.hypothesisPfa,
        int8_t(config_.guard), int8_t(config_.training), config_.minimumDelay, config_.minimumAbsDopplerHz);
      result.candidates.resize(3 * cells);
      std::vector<uint8_t> accepted(3 * cells, 0);
      struct Job {
        CfarDetector1D::Trials trials;
        uint32_t bank = 0;
        uint64_t repairs = 0;
        std::vector<uint64_t> rawCells;
        std::vector<Candidate> candidates;
      };
      for (uint64_t first = 0; first < plan.readyTrials; first += jobs) {
        if (budget) budget->check();
        std::vector<Job> completed(std::min(jobs, plan.readyTrials - first));
        const uint64_t remainingRepairs = config_.maximumRepairs - result.repairs;
        executor_->parallel_for(completed.size(), [&](size_t slot) {
          auto& job = completed[slot]; const uint64_t id = first + slot;
          const auto hypothesis = engine.fixedHypothesisAt(id);
          const uint32_t bank = hypothesis.depth == 2 ? 0 : hypothesis.depth == 4 ? 1 : 2;
          job.bank = bank;
          auto fixed = engine.fixedHypothesisMap(id, budget);
          // Keep the existing maximum-map SNR scale independently of CFAR.
          // Interpolate only this accepted fixed projection, never that maximum.
          if (!maxima[bank].ready || !maxima[bank].map || !maxima[bank].terminalCells.empty() ||
              maxima[bank].window.epoch != fixed.lineage.epoch ||
              maxima[bank].window.newestSequence != fixed.lineage.newestSequence ||
              maxima[bank].window.depth != fixed.lineage.depth ||
              maxima[bank].window.sequences != fixed.lineage.sequences ||
              maxima[bank].window.firstSamples != fixed.lineage.firstSamples ||
              maxima[bank].window.endSamples != fixed.lineage.endSamples ||
              !std::isfinite(maxima[bank].map->noisePower) ||
              maxima[bank].map->delay != fixed.map->delay || maxima[bank].map->doppler != fixed.map->doppler)
            throw std::invalid_argument("Offline union maximum-map lineage differs");
          fixed.map->noisePower = maxima[bank].map->noisePower;
          const uint64_t repairQuota = remainingRepairs / completed.size() +
            uint64_t(slot < remainingRepairs % completed.size());
          auto training = detector.fixedHypothesisTraining(*fixed.map, fixed.valid, repairQuota, budget);
          job.repairs = training.repairs;
          uint64_t truncated = 0;
          auto found = detector.process(fixed.map.get(), fixed.valid, nullptr, budget, result.candidateCapacity + 1,
            &truncated, &job.trials, &training.power, nullptr, &training.training);
          if (truncated || found->get_nDetections() > result.candidateCapacity)
            throw std::invalid_argument("Offline union per-hypothesis candidate capacity exceeded");
          const auto delays = found->get_delay(), dopplers = found->get_doppler();
          std::vector<Candidate> raw; raw.reserve(delays.size());
          for (size_t index = 0; index < delays.size(); ++index) {
            const uint32_t column = uint32_t(std::llround(delays[index]) - fixed.map->delay.front());
            const auto row = std::lower_bound(fixed.map->doppler.begin(), fixed.map->doppler.end(), dopplers[index]);
            const uint64_t cell = uint64_t(row - fixed.map->doppler.begin()) * plan.columns + column;
            const double threshold = detector.matchedThreshold(training.training.at(cell));
            const double ratio = threshold > 0 ? std::min(std::numeric_limits<double>::max(),
              training.power.at(cell) / threshold) : std::numeric_limits<double>::max();
            raw.push_back({cell, id, 0, 0, 0, ratio, hypothesis}); job.rawCells.push_back(bank * cells + cell);
          }
          Interpolate interpolate(true, true); std::vector<size_t> source;
          auto refined = interpolate.process(found.get(), fixed.map.get(), &source);
          const auto d = refined->get_delay(), f = refined->get_doppler(), snr = refined->get_snr();
          for (size_t index = 0; index < d.size(); ++index) {
            auto candidate = raw.at(source.at(index));
            candidate.delay = d[index]; candidate.doppler = f[index]; candidate.snr = snr[index];
            job.candidates.push_back(candidate);
          }
        });
        // Ordered, bounded merge; equal ratios preserve hypothesis order.
        for (const auto& job : completed) {
          result.repairs += job.repairs;
          if (result.repairs > config_.maximumRepairs)
            throw std::invalid_argument("Offline union aggregate repair capacity exceeded");
          result.evaluated += job.trials.evaluated; result.acceptedEvents += job.trials.accepted;
          result.evaluatedCells[job.bank] += job.trials.evaluated;
          result.interpolatedEvents[job.bank] += job.candidates.size();
          result.interpolationRejected[job.bank] += job.rawCells.size() - job.candidates.size();
          result.maximumCutToThreshold[job.bank] =
            std::max(result.maximumCutToThreshold[job.bank], job.trials.maximumCutToThreshold);
          for (uint64_t cell : job.rawCells) accepted[cell] = 1;
          for (const auto& candidate : job.candidates) {
            const uint32_t bank = candidate.fixed.depth == 2 ? 0 : candidate.fixed.depth == 4 ? 1 : 2;
            auto& best = result.candidates[bank * cells + candidate.cell];
            if (best.hypothesis == UINT64_MAX || candidate.ratio > best.ratio) best = candidate;
          }
        }
      }
      for (uint32_t bank = 0; bank < 3; ++bank) {
        result.acceptedCells[bank] = std::count(accepted.begin() + bank * cells, accepted.begin() + (bank + 1) * cells, 1);
        result.windows[bank] = maxima[bank].window;
      }
      result.candidates.erase(std::remove_if(result.candidates.begin(), result.candidates.end(),
        [](const auto& candidate) { return candidate.hypothesis == UINT64_MAX; }), result.candidates.end());
      for (const auto& candidate : result.candidates)
        ++result.candidateBankCells[candidate.fixed.depth == 2 ? 0 : candidate.fixed.depth == 4 ? 1 : 2];
      result.available = result.complete = true; result.reason = "offline_fixed_hypothesis_union";
      for (size_t bank = 0; bank < 3; ++bank) if (maxima[bank].ready) {
        result.selectedBankCells[bank] = cells; result.selectedCells += cells;
      }
      result.selectedSearchTrials = cells * plan.readyTrials;
      result.omittedSearchTrials = result.declaredSearchTrials - result.selectedSearchTrials;
      result.projectedHypotheses = plan.readyTrials;
    } catch (const std::exception& error) {
      result.candidates.clear(); result.acceptedCells.fill(0); result.acceptedEvents = result.evaluated = 0;
      result.evaluatedCells.fill(0); result.maximumCutToThreshold.fill(0);
      result.interpolatedEvents.fill(0); result.interpolationRejected.fill(0); result.candidateBankCells.fill(0);
      result.reason = error.what(); // NC owner/history are untouched by refusal.
    }
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return result;
  }
  // Shared ordered matched-training sum for exact fixed-hypothesis consumers.
  static CfarDetector1D::Training orderedPatchTraining(const Engine::FixedMap& fixed,
      uint32_t row, uint32_t column, uint32_t guard) {
    CfarDetector1D::Training result;
    for (uint32_t at = 0; at < fixed.map->cols(); ++at) {
      if (std::abs(int(at) - int(column)) <= int(guard)) continue;
      if (fixed.valid[uint64_t(row) * fixed.map->cols() + at]) {
        result.sum += std::norm(fixed.map->data[row][at]); ++result.count;
      }
    }
    return result;
  }
  bool requiresSelected(const Engine::FixedPlan& plan,Result& result) const {
    const uint64_t cells=uint64_t(plan.rows)*plan.columns;
    const uint64_t jobs = std::min<uint64_t>(config_.workers, plan.readyTrials);
    // Includes scalar projection, tree scan, ordered repair, map/axes storage,
    // bounded canonical Detection copies, and one dense union record per bank.
    // Numerical-buffer capacity excludes immutable input histories and OS
    // worker stacks. Workers are created only after this admission succeeds.
    result.workBound = plan.projectionWork + plan.readyTrials * cells * 24 +
      config_.maximumRepairs * 2 * config_.training;
    result.byteBound = jobs * (64 * cells + 1024 * 4097 + (128u << 10)) +
      3 * cells * (sizeof(Candidate) + 1);
    return cells>65536 || result.workBound>config_.maximumWork || result.byteBound>config_.maximumBytes;
  }
  // One admission calculation owns the selected-CUT work/population budget
  // for CPU and resident implementations. A backend may not expand K merely
  // because its storage or arithmetic implementation differs.
  bool admitSelected(const Engine::FixedPlan& plan,uint64_t readyBanks,Result& result) const {
    result.selectionPolicy = config_.selectedCandidateLimit > 256 ?
      "offline_efficacy_coherent_maximum_ratio_phase_family_top4096_v6" :
      "incomplete_coherent_maximum_ratio_phase_family_v5";
    const uint64_t cells = uint64_t(plan.rows) * plan.columns;
    const uint64_t width = 2 * (config_.guard + config_.training) + 1;
    const bool widePrefix = config_.selectedCandidateLimit > 256 && plan.columns > 511;
    const uint64_t horizontalPeakBound = (uint64_t(plan.columns) + 1) / 2;
    if (widePrefix && horizontalPeakBound > 4096) {
      result.reason = "fixed_selected_rank_prefix_row_capacity"; return false;
    }
    // Adaptive maximum-map nomination is incomplete. Final accepted events
    // remain a subset of the fully charged fixed union; neither the screen nor
    // the winning beam/motion/phase reduces the per-CUT hypothesis PFA divisor.
    // Charge the deterministic scan and worst-case patch work before execution.
    // Full-map histories are immutable borrowed input, as on the dense route.
    const uint64_t selectionWork = readyBanks * cells * (40 + 2 * config_.training);
    const uint64_t beamMotions = uint64_t(plan.beams) * (2 * plan.delayMotionBins + 1) * (2 * plan.dopplerMotionBins + 1);
    const uint64_t patchWork = (plan.projectionPointWork * (width + 2) + 3 * plan.projectionRowWork +
      plan.readyTrials * (3 * width * 24 + 2 * (uint64_t(plan.rows) + plan.columns) + 256)) / beamMotions;
    // Includes selection heaps, task pointers, selected-CUT diagnostics, local
    // and merged candidate maps and their final vector simultaneously alive.
    // The 128 KiB worker allowance also bounds the ephemeral prepared phase
    // cross, enforced by forEachFixedPhasePatch's compile-time size check.
    result.byteBound = config_.workers * (plan.columns * 96 + config_.selectedCandidateLimit * 128 +
      3 * width * 96 + (128u << 10)) +
      3 * config_.selectedCandidateLimit * (1024 + sizeof(SelectedCut)) + (128u << 10);
    result.candidateCapacity = config_.maximumWork > selectionWork && patchWork ?
      std::min(uint64_t(config_.selectedCandidateLimit), (config_.maximumWork - selectionWork) / patchWork) : 0;
    // The same original resource-selected top-K is required. Refuse if the
    // additional comparison and allocation allowance cannot fit that K.
    const uint64_t wideRankWork = widePrefix ? readyBanks * cells * 24 : 0;
    if (widePrefix) result.byteBound += config_.workers * horizontalPeakBound * sizeof(CfarDetector1D::Observation);
    result.workBound = selectionWork + result.candidateCapacity * patchWork + wideRankWork;
    result.omittedCells = readyBanks * cells; result.omittedSearchTrials = result.declaredSearchTrials;
    if (!result.candidateCapacity || result.workBound > config_.maximumWork || result.byteBound > config_.maximumBytes) {
      result.reason = "fixed_selected_work_or_memory_capacity_exceeded"; return false;
    }
    // Horizontal local maxima cannot be adjacent, including the left-winning
    // equal-power tie. Each admitted row retains all such peaks for the
    // optional diagnostic prefix. The primary global ranking remains bounded.
    const uint64_t diagnosticWork = readyBanks * (cells * 24 + config_.workers * 4096 * 24);
    const uint64_t diagnosticBytes = (config_.workers + 1) * 4096 * 64 + 3 * 4096 * sizeof(Result::RoutingPeak);
    const bool fullRowPrefix = plan.columns <= 511 || widePrefix;
    result.routingPeakDiagnosticsReason = fullRowPrefix ? "diagnostic_resource_capacity" : "row_peak_capacity";
    if (fullRowPrefix && diagnosticWork <= config_.maximumWork - result.workBound &&
        diagnosticBytes <= config_.maximumBytes - result.byteBound) {
      result.routingPeakDiagnosticsAvailable = true; result.routingPeakDiagnosticsReason = "complete_top4096_rank_prefix";
      result.workBound += diagnosticWork; result.byteBound += diagnosticBytes;
    }
    return true;
  }

private:
  // GNU ELF selects AVX2 once at load time when available. Other platforms
  // retain the ordinary compiler target and the same independent-bin arithmetic.
#if defined(__x86_64__) && defined(__ELF__) && defined(__GNUC__) && !defined(__clang__)
  __attribute__((target_clones("avx2", "default")))
#endif
  static void supportedRowPowers(const std::vector<std::complex<double>>& amplitudes,
      const std::vector<uint8_t>& valid, std::vector<double>& power) {
    for (size_t next = 0; next < power.size();) {
      while (next < power.size() && !valid[next]) power[next++] = 0.;
      const size_t first = next;
      while (next < power.size() && valid[next]) ++next;
      for (size_t column = first; column < next; ++column)
        power[column] = std::norm(amplitudes[column]);
    }
  }
  Result selectedProcess(const Engine& engine, const std::array<Engine::Bank, 3>& maxima,
      const Engine::FixedPlan& plan, Result result,
      const integration::EvidenceWorkBudget* budget) {
    const auto started = std::chrono::steady_clock::now();
    const uint64_t cells=uint64_t(plan.rows)*plan.columns;
    const uint64_t width=2*(config_.guard+config_.training)+1;
    const bool widePrefix=config_.selectedCandidateLimit>256 && plan.columns>511;
    const uint64_t horizontalPeakBound=(uint64_t(plan.columns)+1)/2;
    const uint64_t readyBanks=std::count_if(maxima.begin(),maxima.end(),[](const auto& bank){return bank.ready;});
    if(!admitSelected(plan,readyBanks,result))return result;
    try {
      if (budget) budget->check();
      if (!executor_) executor_ = std::make_unique<utility::FixedExecutor>(config_.workers);
      struct Peak { uint64_t cell; double ratio; Engine::FixedFamily family{}; };
      std::array<std::vector<Peak>, 3> selected;
      const auto stronger = [](const Peak& left, const Peak& right) {
        return left.ratio != right.ratio ? left.ratio > right.ratio : left.cell < right.cell;
      };
      const auto offerBounded = [&](auto& peaks, Peak peak, uint64_t capacity) {
        if (peaks.size() < capacity) {
          peaks.push_back(peak); std::push_heap(peaks.begin(), peaks.end(), stronger);
        } else if (stronger(peak, peaks.front())) {
          std::pop_heap(peaks.begin(), peaks.end(), stronger); peaks.back() = peak;
          std::push_heap(peaks.begin(), peaks.end(), stronger);
        }
      };
      const auto offer = [&](auto& peaks, Peak peak) { offerBounded(peaks, peak, result.candidateCapacity); };
      // At the complete diagnostic-prefix capacity, nomination and observation
      // rank exactly the same peaks. Share that heap rather than repeating
      // every insertion and merge; their final output orders remain separate.
      const bool sharedRankPrefix = result.routingPeakDiagnosticsAvailable && result.candidateCapacity == 4096;
      auto* rankGpu=engine.matchedPeakBackend();
      CfarDetector1D detector(result.hypothesisPfa,int8_t(config_.guard),int8_t(config_.training),
        config_.minimumDelay,config_.minimumAbsDopplerHz);
      std::vector<double> alphas(2*config_.training+1);
      const bool controlsNearest=std::fegetround()==FE_TONEAREST;
      if(controlsNearest && ((rankGpu && rankGpu->matchedPeakRankAvailable()) || engine.matchedFamilyBackend()))
        for(uint32_t n=1;n<alphas.size();++n) alphas[n]=detector.matchedThreshold({double(n),n});
      for (size_t bank = 0; bank < 3; ++bank) {
        if (!maxima[bank].ready) continue;
        const auto& maximum = maxima[bank];
        if (!maximum.map || maximum.depth != (2u << bank) || !maximum.terminalCells.empty() ||
            maximum.valid.size() != cells || maximum.motion.size() != cells || maximum.phaseTrial.size() != cells ||
            maximum.map->rows() != plan.rows || maximum.map->cols() != plan.columns ||
            maximum.map->delay.size() != plan.columns || maximum.map->doppler.size() != plan.rows)
          throw std::invalid_argument("Fixed selected coherent maximum geometry differs");
        const auto powerAt = [&](uint64_t cell) {
          if (maximum.valid[cell] > 1) throw std::invalid_argument("Fixed selected coherent support invalid");
          if (!maximum.valid[cell]) return -1.;
          const double power = std::norm(maximum.map->data[cell / plan.columns][cell % plan.columns]);
          if (!std::isfinite(power)) throw std::invalid_argument("Fixed selected coherent power is nonfinite");
          return power;
        };
        auto& peaks = selected[bank];
        bool deviceRanked=false;
        if(rankGpu && rankGpu->matchedPeakRankAvailable() && controlsNearest) {
          integration::matched_cfar::RankRequest input;
          const uint32_t limit=widePrefix ? uint32_t(horizontalPeakBound) : 256u;
          input.shape={plan.rows,plan.columns,0,5,config_.guard,config_.training,
            result.routingPeakDiagnosticsAvailable ? limit : std::min(limit,uint32_t(result.candidateCapacity)),
            result.routingPeakDiagnosticsAvailable ? 4096u : uint32_t(result.candidateCapacity),
            config_.minimumDelay,uint32_t(result.candidateCapacity),config_.minimumAbsDopplerHz};
          // The short-lived parent packing buffer has an explicit bound. Worker
          // and device allocations pass their independent fixed allocation gate.
          const uint64_t packedBytes=cells*20+(plan.rows+plan.columns+alphas.size())*8+
            input.shape.keep*sizeof(integration::matched_cfar::Peak);
          if(input.shape.valid() && packedBytes<=config_.maximumBytes-result.byteBound) {
            input.axes.insert(input.axes.end(),maximum.map->delay.begin(),maximum.map->delay.end());
            input.axes.insert(input.axes.end(),maximum.map->doppler.begin(),maximum.map->doppler.end());
            input.axes.insert(input.axes.end(),alphas.begin(),alphas.end());
            std::vector<uint32_t> packed(cells*5);
            for(uint32_t r=0;r<plan.rows;++r) {
              if(budget) budget->check();
              for(uint32_t c=0;c<plan.columns;++c) {
                const uint64_t cell=uint64_t(r)*plan.columns+c;
                std::memcpy(packed.data()+cell*5,&maximum.map->data[r][c],16);
                packed[cell*5+4]=maximum.valid[cell];
              }
            }
            input.maxima=packed.data(); input.words=packed.size();
            integration::matched_cfar::Ranked out;
            if(rankGpu->rankMatchedPeaks(input,out) && integration::matched_cfar::validRanked(input.shape,out)) {
              for(const auto& rec:out.peaks) {
                if(peaks.size()<result.candidateCapacity) peaks.push_back({rec.cell,rec.ratio});
                if(result.routingPeakDiagnosticsAvailable) result.routingPeaks[bank].push_back({rec.cell,rec.ratio});
              }
              if(result.routingPeakDiagnosticsAvailable) result.routingPeakTotals[bank]=out.total;
              deviceRanked=true; ++result.gpuRankedBanks;
            }
          }
        }
        if(!deviceRanked) {
        std::vector<std::vector<Peak>> shards(config_.workers);
        std::vector<std::vector<Peak>> diagnosticShards(config_.workers);
        std::vector<uint64_t> diagnosticTotals(config_.workers, 0);
        executor_->parallel_for(shards.size(), [&](size_t slot) {
        // Routing score only: maximum-map CUT/threshold is not calibrated CFAR.
        // This scan cannot accept events. Only matched fixed training below can.
        CfarDetector1D ranker(result.hypothesisPfa, int8_t(config_.guard), int8_t(config_.training),
          config_.minimumDelay, config_.minimumAbsDopplerHz);
        Map<std::complex<double>> rowMap(1, plan.columns); rowMap.delay = maximum.map->delay;
        rowMap.doppler.resize(1); rowMap.noisePower = maximum.map->noisePower;
        std::vector<double> rowPower(plan.columns);
        std::vector<uint8_t> rowValid, observationCells(plan.columns);
        rowValid.resize(plan.columns);
        for (uint32_t row = uint32_t(slot); row < plan.rows; row += config_.workers) {
          if (budget) budget->check();
          rowMap.doppler[0] = maximum.map->doppler[row]; rowMap.data[0] = maximum.map->data[row];
          std::copy_n(maximum.valid.data() + uint64_t(row) * plan.columns, plan.columns, rowValid.data());
          // Independent, contiguous bins. The peak pass reuses the two horizontal powers.
          supportedRowPowers(rowMap.data[0], rowValid, rowPower);
          for (uint32_t column = 0; column < plan.columns; ++column) {
            const uint64_t cell = uint64_t(row) * plan.columns + column;
            if (rowValid[column] > 1) throw std::invalid_argument("Fixed selected coherent support invalid");
            const double power = rowPower[column];
            if (!std::isfinite(power)) throw std::invalid_argument("Fixed selected coherent power is nonfinite");
            observationCells[column] = 0;
            if (!(power > 0) || maximum.map->delay[column] < config_.minimumDelay ||
                std::abs(maximum.map->doppler[row]) < config_.minimumAbsDopplerHz) continue;
            // Coherent local peaks, including subthreshold routing scores.
            if ((column && rowPower[column - 1] >= power) ||
                (column + 1 < plan.columns && rowPower[column + 1] > power) ||
                (row && powerAt(cell - plan.columns) >= power) ||
                (row + 1 < plan.rows && powerAt(cell + plan.columns) > power)) continue;
            observationCells[column] = 1;
          }
          const uint64_t rowLimit = widePrefix ? horizontalPeakBound : uint64_t(256);
          CfarDetector1D::Trials ranked;
          ranked.maximumObservations = uint32_t(result.routingPeakDiagnosticsAvailable ? rowLimit :
            std::min(rowLimit, result.candidateCapacity));
          if (widePrefix) ranked.strongest.reserve(ranked.maximumObservations);
          ranked.observationCells = &observationCells;
          ranker.process(&rowMap, rowValid, nullptr, budget, 1, nullptr, &ranked, &rowPower);
          for (const auto& value : ranked.strongest) {
            offer(shards[slot], {uint64_t(row) * plan.columns + value.column, value.ratio});
            if (result.routingPeakDiagnosticsAvailable) {
              ++diagnosticTotals[slot];
              if (!sharedRankPrefix)
                offerBounded(diagnosticShards[slot], {uint64_t(row) * plan.columns + value.column, value.ratio}, 4096);
            }
          }
        }
        });
        for (const auto& shard : shards) for (const auto& peak : shard) offer(peaks, peak);
        if (result.routingPeakDiagnosticsAvailable) {
          std::vector<Peak> observed = sharedRankPrefix ? peaks : std::vector<Peak>{};
          if (!sharedRankPrefix)
            for (const auto& shard : diagnosticShards) for (const auto& peak : shard) offerBounded(observed, peak, 4096);
          std::sort(observed.begin(), observed.end(), stronger);
          for (const auto& peak : observed) result.routingPeaks[bank].push_back({peak.cell, peak.ratio});
          for (auto total : diagnosticTotals) result.routingPeakTotals[bank] += total;
        }
        }
        std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.cell < b.cell; });
        for (auto& peak : peaks) {
          peak.family = engine.fixedHypothesisFamily(maximum.depth, peak.cell, maximum.motion[peak.cell]);
          if (!peak.family.count) continue;
          if (maximum.phaseTrials != peak.family.count || maximum.phaseTrial[peak.cell] >= peak.family.count)
            throw std::invalid_argument("Fixed selected coherent winning phase differs");
          // The maximum-map phase nominates this CUT, but it maximizes only
          // signal power. Matched training varies with phase, so a weaker
          // numerator can have the stronger calibrated CUT/training ratio.
          // Evaluate the full phase family already included in patchWork and
          // the declared PFA charge; beam and motion guidance stay fixed.
        }
        peaks.erase(std::remove_if(peaks.begin(), peaks.end(), [](const auto& peak) { return !peak.family.count; }), peaks.end());
        // The callbacks borrow this same immutable maximum map. Its integer delay axis
        // always equals itself; its floating axis does so exactly when it contains no NaN.
        if (!peaks.empty() && (!std::isfinite(maximum.map->noisePower) ||
            std::any_of(maximum.map->doppler.begin(), maximum.map->doppler.end(),
              [](double value) { return std::isnan(value); })))
          throw std::invalid_argument("Offline selected maximum-map lineage differs");
        result.selectedSubthresholdBankCells[bank] = std::count_if(peaks.begin(), peaks.end(), [](const auto& peak) { return peak.ratio <= 1; });
        result.selectedBankCells[bank] = peaks.size(); result.omittedBankCells[bank] = cells - peaks.size();
        result.selectedCells += peaks.size();
      }
      result.omittedCells = readyBanks * cells - result.selectedCells;
      struct Job { std::array<CfarDetector1D::Trials, 3> trials; uint64_t hypotheses = 0;
        uint64_t gpuFamilies = 0, gpuPhases = 0, cpuFamilies = 0;
        std::array<uint64_t, 3> interpolatedEvents{}, interpolationRejected{};
        std::array<std::vector<uint64_t>, 3> accepted; std::map<uint64_t, Candidate> candidates; };
      std::map<uint64_t, Candidate> candidates;
      std::array<std::vector<uint64_t>, 3> accepted;
      const auto remember = [](auto& values, uint64_t key, const Candidate& candidate) {
        auto [at, inserted] = values.emplace(key, candidate);
        if (!inserted && (candidate.ratio > at->second.ratio ||
            (candidate.ratio == at->second.ratio && candidate.hypothesis < at->second.hypothesis)))
          at->second = candidate;
      };
      std::vector<std::pair<uint32_t, const Peak*>> tasks;
      for (uint32_t bank = 0; bank < 3; ++bank) for (const auto& peak : selected[bank]) tasks.emplace_back(bank, &peak);
      result.selectedCuts.resize(tasks.size());
      const uint64_t jobs = std::min(uint64_t(config_.workers), std::max(uint64_t(1), uint64_t(tasks.size())));
      std::vector<Job> completed(jobs);
      // One bounded dispatch, not thousands of tiny synchronous batches.
      // Each worker retains at most one record per selected bank/CUT; stable
      // hypothesis tie-breaking is explicit in both local and final merges.
      auto* gpu=engine.matchedFamilyBackend();
      const bool useGpu=gpu && gpu->matchedFamilyAvailable() && engine.matchedFamilyAxesSupported();
      // Account for staging vector capacity, IPC, worker, and device copies.
      // Insufficient headroom declines only acceleration, preserving top-K.
      const uint64_t packetBudget=std::min<uint64_t>(integration::matched_cfar::maximumBytes,
        (config_.maximumBytes-result.byteBound)/(8*jobs));
      executor_->parallel_for(completed.size(), [&](size_t slot) {
        auto& job = completed[slot];
        auto profileCache = width + 2 <= 32 ? std::make_unique<Engine::FixedFamilyKernelCache>() : nullptr;
        for (uint64_t start=slot;start<tasks.size();) {
          integration::matched_cfar::Batch packet; std::vector<integration::matched_cfar::Phase> phases;
          uint64_t next=start;
          if(useGpu) while(next<tasks.size() && packet.families.size()<integration::matched_cfar::maximumFamilies) {
            const auto [bank,peak]=tasks[next];
            const auto bytes=engine.matchedFamilyByteBound(maxima[bank].depth,peak->family.count,config_.guard+config_.training,config_.training);
            if(bytes>packetBudget || packet.view().counts.bytes()>packetBudget-bytes) break;
            engine.appendMatchedFamily(packet,peak->family.first,peak->cell,config_.guard,config_.training,alphas,
              maxima[bank],budget,nullptr,profileCache.get());
            next+=jobs;
          }
          const auto view=packet.view();
          const bool onDevice=!packet.families.empty() && gpu->evaluateMatchedFamily(view,phases) &&
            phases.size()==packet.outputs && view.validResults(phases.data());
          if(next==start) next+=jobs;
          for(uint64_t task=start;task<next;task+=jobs) {
          if (budget) budget->check();
          const auto bank = tasks[task].first; const auto* chosen = tasks[task].second; const auto& peak = *chosen;
          const auto& maximum = maxima[bank];
          if (!maximum.ready || !maximum.map)
            throw std::invalid_argument("Offline selected ready depth unavailable");
          const auto& powerMap = *maximum.map;
          auto& observed = result.selectedCuts[task];
          observed.cell = peak.cell; observed.depth = maximum.depth;
          observed.family = engine.fixedHypothesisAt(peak.family.first); observed.beam = observed.family.beam;
          observed.phases = peak.family.count; observed.selectionRatio = peak.ratio;
          observed.delay = powerMap.delay[peak.cell % plan.columns];
          observed.doppler = powerMap.doppler[peak.cell / plan.columns];
          job.hypotheses += peak.family.count;
          if(onDevice) {
            const auto& family=packet.families[(task-start)/jobs]; auto& trials=job.trials[bank];
            ++job.gpuFamilies; job.gpuPhases+=family.phases;
            bool acceptedCut=false;
            for(uint32_t phase=0;phase<family.phases;++phase) {
              const auto& p=phases[family.output+phase];
              if(!p.evaluated) continue;
              ++trials.evaluated; ++observed.evaluatedPhases;
              trials.maximumCutToThreshold=std::max(trials.maximumCutToThreshold,p.ratio);
              if(observed.bestPhase==UINT32_MAX || p.ratio>observed.coherentRatio) {
                observed.bestPhase=phase; observed.coherentRatio=p.ratio; observed.coherentPower=p.power;
                observed.trainingSum=p.sum; observed.trainingCells=p.count;
              }
              if(observed.evaluatedPhases==1) observed.fate="below_fixed_cfar_threshold";
              if(!p.accepted) continue;
              ++trials.accepted; acceptedCut=true;
              if(observed.candidatePhase==UINT32_MAX) observed.fate="interpolation_nonpeak";
              if(!p.retained) { ++job.interpolationRejected[bank]; continue; }
              ++job.interpolatedEvents[bank];
              auto hypothesis=observed.family; hypothesis.phase=phase;
              remember(job.candidates,bank*cells+peak.cell,Candidate{peak.cell,peak.family.first+phase,
                p.delay,p.doppler,p.snr,p.ratio,hypothesis});
              observed.candidatePhase=job.candidates.at(bank*cells+peak.cell).fixed.phase;
              observed.fate="publication_candidate";
            }
            if(acceptedCut) job.accepted[bank].push_back(peak.cell);
            continue;
          }
          ++job.cpuFamilies;
          engine.forEachBorrowedFixedPhasePatch(peak.family.first, peak.cell, config_.guard + config_.training,
            [&](uint64_t id, const Engine::FixedHypothesis& hypothesis, const Engine::FixedMap& fixed) {
            if (!maximum.ready || !maximum.map || !maximum.terminalCells.empty() ||
                maximum.window.epoch != fixed.lineage.epoch ||
                maximum.window.newestSequence != fixed.lineage.newestSequence ||
                maximum.window.depth != fixed.lineage.depth || maximum.window.sequences != fixed.lineage.sequences ||
                maximum.window.firstSamples != fixed.lineage.firstSamples ||
                maximum.window.endSamples != fixed.lineage.endSamples)
              throw std::invalid_argument("Offline selected maximum-map lineage differs");
            const uint32_t row = uint32_t(peak.cell / plan.columns), column = uint32_t(peak.cell % plan.columns);
            const uint32_t patchRow = row ? 1 : 0;
            const uint32_t patchColumn = std::min(column, config_.guard + config_.training);
            const uint32_t patchColumns = fixed.map->cols();
            if (fixed.map->delay[patchColumn] != powerMap.delay[column] ||
                fixed.map->doppler[patchRow] != powerMap.doppler[row])
              throw std::invalid_argument("Offline selected native axes differ");
            const uint64_t cut = uint64_t(patchRow) * patchColumns + patchColumn;
            if (!fixed.valid[cut]) return;
            fixed.map->noisePower = maximum.map->noisePower;
            // Canonical left-then-right order with the fixed hypothesis's
            // geometric support, independent of the selected-CUT mask.
            const auto training = orderedPatchTraining(fixed, patchRow, patchColumn, config_.guard);
            if (!training.count) return;
            const auto decision = detector.processMatchedCut(*fixed.map, patchRow, patchColumn, training, job.trials[bank], budget);
            const double ratio = decision.ratio;
            ++observed.evaluatedPhases;
            if (observed.bestPhase == UINT32_MAX || ratio > observed.coherentRatio) {
              observed.bestPhase = hypothesis.phase; observed.coherentRatio = ratio;
              observed.coherentPower = decision.power; observed.trainingSum = training.sum;
              observed.trainingCells = training.count;
            }
            if (observed.evaluatedPhases == 1) observed.fate = "below_fixed_cfar_threshold";
            if (!decision.detection) return;
            auto& acceptedCells = job.accepted[bank];
            if (std::find(acceptedCells.begin(), acceptedCells.end(), peak.cell) == acceptedCells.end())
              acceptedCells.push_back(peak.cell);
            if (observed.candidatePhase == UINT32_MAX) observed.fate = "interpolation_nonpeak";
            Interpolate interpolate(true, true); auto refined = interpolate.process(decision.detection.get(), fixed.map.get());
            job.interpolatedEvents[bank] += refined->get_nDetections();
            job.interpolationRejected[bank] += 1 - refined->get_nDetections();
            if (refined->get_nDetections()) {
              remember(job.candidates, bank * cells + peak.cell,
                Candidate{peak.cell, id, refined->get_delay()[0], refined->get_doppler()[0], refined->get_snr()[0], ratio, hypothesis});
              observed.candidatePhase = job.candidates.at(bank * cells + peak.cell).fixed.phase;
              observed.fate = "publication_candidate";
            }
          }, budget, profileCache.get());
          }
          start=next;
        }
      });
      for (const auto& job : completed) {
        result.selectedSearchTrials += job.hypotheses;
        result.matchedGpuFamilies+=job.gpuFamilies; result.matchedGpuPhases+=job.gpuPhases;
        result.matchedCpuFamilies+=job.cpuFamilies;
        for (size_t bank = 0; bank < 3; ++bank) {
          result.evaluated += job.trials[bank].evaluated; result.acceptedEvents += job.trials[bank].accepted;
          result.evaluatedCells[bank] += job.trials[bank].evaluated;
          result.interpolatedEvents[bank] += job.interpolatedEvents[bank];
          result.interpolationRejected[bank] += job.interpolationRejected[bank];
          result.maximumCutToThreshold[bank] = std::max(result.maximumCutToThreshold[bank], job.trials[bank].maximumCutToThreshold);
          for (uint64_t cell : job.accepted[bank]) {
            auto& values = accepted[bank];
            if (std::find(values.begin(), values.end(), cell) == values.end()) values.push_back(cell);
          }
        }
        for (const auto& candidate : job.candidates) remember(candidates, candidate.first, candidate.second);
      }
      for (size_t bank = 0; bank < 3; ++bank) {
        result.acceptedCells[bank] = accepted[bank].size(); result.windows[bank] = maxima[bank].window;
      }
      for (const auto& item : candidates) {
        result.candidates.push_back(item.second);
        ++result.candidateBankCells[item.second.fixed.depth == 2 ? 0 : item.second.fixed.depth == 4 ? 1 : 2];
      }
      result.omittedSearchTrials = result.declaredSearchTrials - result.selectedSearchTrials;
      result.projectedHypotheses = result.selectedSearchTrials;
      result.available = true; result.reason = "offline_incomplete_fixed_hypothesis_candidates";
    } catch (const std::exception& error) {
      result.candidates.clear(); result.acceptedCells.fill(0); result.acceptedEvents = result.evaluated = 0;
      result.evaluatedCells.fill(0); result.maximumCutToThreshold.fill(0); result.reason = error.what();
      result.selectedCuts.clear();
      result.routingPeakDiagnosticsAvailable = false; result.routingPeakDiagnosticsReason = "primary_refusal";
      result.routingPeakTotals.fill(0); for (auto& peaks : result.routingPeaks) peaks.clear();
      result.interpolatedEvents.fill(0); result.interpolationRejected.fill(0); result.candidateBankCells.fill(0);
    }
    result.omittedSearchTrials = result.declaredSearchTrials - result.selectedSearchTrials;
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return result;
  }
  static uint32_t checkedWorkers(const Config& config) {
    if (!std::isfinite(config.familyPfaFraction) || config.familyPfaFraction <= 0 || config.familyPfaFraction > 1 ||
        !config.workers || config.workers > 4 || config.guard > 127 || !config.training || config.training > 127 ||
        !config.spatialTrials || config.spatialTrials > 360 || !config.selectedCandidateLimit || config.selectedCandidateLimit > 4096 ||
        !config.maximumWork || config.maximumWork > (uint64_t(1) << (config.selectedCandidateLimit > 256 ? 31 : 27)) ||
        !config.maximumBytes || config.maximumBytes > (64u << 20) || config.maximumRepairs > 4096)
      throw std::invalid_argument("Offline coherent union resource contract invalid");
    return config.workers;
  }
  Config config_;
  std::unique_ptr<utility::FixedExecutor> executor_;
};

} // namespace blah2::detection
