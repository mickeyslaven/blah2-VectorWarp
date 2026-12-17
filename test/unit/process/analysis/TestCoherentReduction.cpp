#include "process/integration/CoherentPathEvidence.h"
#include "process/ambiguity/Ambiguity.h"
#include <iostream>

using Engine = blah2::integration::CoherentPathEvidence;
using Reduction = blah2::integration::CoherentReduction;
using Migration = blah2::integration::RangeMigrationReplay;
using Complex = std::complex<double>;
namespace blah2::integration {
// Exercise request admission combinations that live routing may precompact.
struct CoherentReductionTestAccess {
  static bool directFirHostArithmetic() { return CoherentPathEvidence::directFirHostArithmetic(); }
  static void interpolationCacheContract() {
    CoherentPathEvidence::GuidedInterpolationCache cache;
    uint32_t calls = 0;
    const auto compute = [&] { ++calls; return std::complex<double>{-0., 3.}; };
    const auto first = cache.get(7, compute), second = cache.get(7, compute);
    if (calls != 1 || first != second || !std::signbit(second.real()))
      throw std::runtime_error("Interpolation cache changed a repeated value");
    cache.get(7 + cache.capacity, compute); cache.get(7, compute);
    if (calls != 3 || cache.computed != 3 || cache.reused != 1)
      throw std::runtime_error("Interpolation cache eviction lost exact-key identity");
    bool refused = false;
    try { cache.get(8, []() -> std::complex<double> { throw std::invalid_argument("fixture"); }); }
    catch (const std::invalid_argument&) { refused = true; }
    cache.get(8, compute);
    if (!refused || calls != 4 || cache.computed != 4)
      throw std::runtime_error("Interpolation cache retained failed computation");
  }

  static bool ownsDirectHistory(const CoherentPathEvidence& engine,
      const Map<std::complex<double>>* newest, uint32_t depth) {
    if (engine.frames_.size() != depth || engine.frames_.back().mapOwner.get() != newest) return false;
    for (const auto& frame : engine.frames_)
      if (!frame.mapOwner || !frame.cells.empty()) return false;
    return true;
  }
  static std::array<CoherentPathEvidence::Bank, 3> spatialGpu(CoherentPathEvidence& engine,
      const Map<std::complex<double>>& map, uint64_t epoch, uint64_t sequence, uint64_t firstSample,
      uint32_t sampleRateHz, const std::vector<uint32_t>* beams, uint64_t endSample,
      const CoherentPathEvidence::SpatialInput* spatial, const TemporalEvidence::Result* guide) {
    return engine.processImpl(map, epoch, sequence, firstSample, sampleRateHz, beams,
      endSample, nullptr, nullptr, spatial, guide, false);
  }
  static bool repair(CoherentPathEvidence& engine, const CoherentReduction::Request& request,
      std::vector<CoherentReduction::Cell>& cells) {
    request.validate(); return engine.repairAmbiguous(request, cells);
  }
  static CoherentReduction::Request independentRequest(CoherentPathEvidence& engine, uint32_t depth) {
    CoherentPathEvidence::Bank bank; bank.depth = depth;
    bank.phaseTrials = CoherentPathEvidence::phaseTrials(depth, engine.config_.refineDopplerPhase);
    std::array<const CoherentPathEvidence::Frame*, 8> history{};
    for (uint32_t age = 0; age < depth; ++age) history[age] = &engine.frames_[engine.frames_.size() - 1 - age];
    CoherentReduction::Request request;
    if (!engine.prepareCapability(bank, history, request, nullptr, CoherentReduction::maximumBytes))
      throw std::runtime_error("Independent preparation fixture exceeded request capacity");
    return request;
  }
  static std::array<uint64_t, 2> independentPreparation(CoherentPathEvidence& engine, uint32_t depth) {
    std::array<const CoherentPathEvidence::Frame*, 8> history{};
    for (uint32_t age = 0; age < depth; ++age) history[age] = &engine.frames_[engine.frames_.size() - 1 - age];
    CoherentPathEvidence::Bank bank; bank.depth = depth;
    for (uint32_t row = 0; row < engine.rows_; ++row)
      engine.accountPreparation(bank, engine.prepareRow(row, depth, history, nullptr), false);
    return {bank.fractionalPreparationProfiles, bank.fractionalPreparationSamples};
  }
  static uint64_t causalWork(uint32_t rows, uint32_t columns, uint32_t channels, uint32_t radius) {
    CoherentPathEvidence::Config config; config.interpolateDelay = true; config.delayDriftPerHz = -.01;
    config.localDftPhaseOriginTwiceSamples = uint64_t(rows - 1) * 4;
    CoherentPathEvidence engine(config); engine.rows_ = rows; engine.columns_ = columns;
    for (uint32_t row = 0; row < rows; ++row) engine.doppler_.push_back(double(row) - rows / 2);
    CoherentPathEvidence::Frame history{}; history.sampleRateHz = rows * 4; history.spatialChannels = channels;
    engine.frames_.push_back(std::move(history));
    return engine.causalProjectionWorkBound(8, radius);
  }
  static std::array<double, 8> causalDopplerEnergy(CoherentPathEvidence& engine, uint64_t id,
      const CoherentPathEvidence::FrozenHypothesis& token) {
    const auto projection = engine.fixedProjection(uint32_t(token.cell() / engine.columns_),
      engine.fixedHypothesisAt(id), token.residualDopplerRateHzPerSecond(), &token);
    std::array<double, 8> energy{};
    for (uint32_t age = 0; age < projection.hypothesis.depth; ++age) {
      const auto& weights = projection.dopplerWeights[age];
      if (!weights || weights->empty()) energy[age] = 1;
      else for (auto weight : *weights) energy[age] += std::norm(weight);
    }
    return energy;
  }
  static bool excessiveCausalWorkRefused() {
    // Geometry-only admission fixture: the work gate must reject before any
    // channel pointer is read or a large source/profile allocation occurs.
    CoherentPathEvidence::Config config; config.minimumCoherence = 0; config.beamCount = 1;
    config.delayMotionBins = config.dopplerMotionBins = 0;
    config.refineDopplerPhase = true;
    config.interpolateDelay = true; config.delayDriftPerHz = -.01;
    config.localDftPhaseOriginTwiceSamples = 1022 * 4;
    CoherentPathEvidence engine(config); engine.rows_ = 1023; engine.columns_ = 511;
    engine.lockedHopSamples_ = 4092;
    for (uint32_t row = 0; row < 1023; ++row) engine.doppler_.push_back(double(row) - 511);
    for (uint32_t column = 0; column < 511; ++column) engine.delay_.push_back(int(column));
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      CoherentPathEvidence::Frame history{}; history.epoch = 73; history.sequence = sequence;
      history.sampleRateHz = 4092; history.firstSample = sequence * 4092; history.endSample = (sequence + 1) * 4092;
      history.spatialChannels = 8; history.spatialBeams = 1; history.spatialWeights.assign(8, {1, 0});
      history.spatialMaps.resize(8); history.sourcePilot = CoherentPathEvidence::SourcePilot{"bounded-work-v1", {1, 0}};
      engine.frames_.push_back(std::move(history));
    }
    engine.validateFixedAxes();
    const auto token = engine.freezeFixedHypothesis(engine.fixedHypothesisIndex({8, 1, 9, {0, 0}}), 511 * 511 + 255);
    for (auto& history : engine.frames_) {
      history.sequence += 8; history.firstSample += 8 * 4092; history.endSample += 8 * 4092;
    }
    try { engine.causalHypothesisPatch(token, 254); }
    catch (const std::invalid_argument& error) {
      return std::string(error.what()) == "Causal projection exceeds bounded finite-DFT work";
    }
    return false;
  }
  static uint64_t freezePreviewCoefficients(CoherentPathEvidence& engine, uint64_t id,
      const CoherentPathEvidence::FrozenHypothesis& token) {
    const auto hypothesis = engine.fixedHypothesisAt(id);
    const auto preview = engine.fixedProjectionGeometry(uint32_t(token.cell() / engine.columns_),
      hypothesis, token.residualDopplerRateHzPerSecond(), &token);
    const auto projected = engine.fixedProjection(uint32_t(token.cell() / engine.columns_),
      hypothesis, token.residualDopplerRateHzPerSecond(), &token);
    if (preview.first != projected.first || preview.end != projected.end || preview.rows != projected.rows ||
        preview.phases != projected.phases || preview.residual != projected.residual)
      throw std::runtime_error("Freeze preview differs from exact physical projection geometry");
    uint64_t coefficients = 0;
    for (uint32_t age = 0; age < hypothesis.depth; ++age) {
      const auto& a = preview.samples[age]; const auto& b = projected.samples[age];
      const auto& previewWeights = preview.dopplerWeights[age];
      const auto& projectedWeights = projected.dopplerWeights[age];
      if ((previewWeights && !previewWeights->empty()) || !preview.profiles[age].empty() ||
          a.shift != b.shift || a.first != b.first || a.end != b.end || a.noiseGain != b.noiseGain ||
          a.phase != b.phase || bool(a.kernel) != bool(b.kernel))
        throw std::runtime_error("Freeze preview built coefficients or changed exact range support");
      coefficients += projectedWeights ? projectedWeights->size() : 0;
    }
    return coefficients;
  }
};
}
namespace {
void check(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }
template<class F> void rejects(F f) {
  bool failed = false; try { f(); } catch (const std::exception&) { failed = true; }
  check(failed, "Invalid execution contract accepted");
}
Map<Complex> frame(uint32_t rows, uint32_t columns, uint64_t sequence = 0) {
  Map<Complex> map(rows, columns);
  for (uint32_t col = 0; col < columns; ++col) map.delay.push_back(int(col));
  for (uint32_t row = 0; row < rows; ++row) {
    map.doppler.push_back(double(row) - rows / 2);
    for (uint32_t col = 0; col < columns; ++col)
      map.data[row][col] = {std::sin(.17 * (sequence + row * columns + col)),
        std::cos(.31 * (sequence + row + col))};
  }
  return map;
}
void equalBank(const Engine::Bank& x, const Engine::Bank& y) {
  check(x.ready == y.ready && x.depth == y.depth && std::string(x.searchPolicy) == y.searchPolicy,
    "Capability changed readiness or declared search exposure");
  if (!x.ready) return;
  check(x.valid == y.valid && x.coherence == y.coherence && x.dopplerOffsetHz == y.dopplerOffsetHz && x.phaseTrial == y.phaseTrial &&
    x.whiteRangeNoiseGain == y.whiteRangeNoiseGain && x.map->data == y.map->data &&
    x.firstSamples == y.firstSamples && x.terminalCells == y.terminalCells &&
    x.map->noisePower == y.map->noisePower && x.map->maxPower == y.map->maxPower,
    "Capability fallback differs from exact CPU");
  for (size_t cell = 0; cell < x.valid.size(); ++cell) {
    const auto identity = x.terminalCells.empty() ? cell : x.terminalCells[cell];
    const auto p = x.lineageAt(identity), q = y.lineageAt(identity);
    check(p.supportSequences() == q.supportSequences() && p.firstSamples == q.firstSamples &&
      p.endSamples == q.endSamples && p.delayMotion == q.delayMotion && p.dopplerMotion == q.dopplerMotion,
      "Capability changed source lineage");
  }
}
void equal(const std::array<Engine::Bank, 3>& a, const std::array<Engine::Bank, 3>& b) {
  for (size_t depth = 0; depth < a.size(); ++depth) equalBank(a[depth], b[depth]);
}
struct Declining : Reduction::Backend {
  int mode = 0; uint64_t calls = 0, batches = 0;
  explicit Declining(int value) : mode(value) {}
  bool exactFloat64Available() const noexcept override { return mode != 0; }
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    ++batches; std::vector<Reduction::Result> results(requests.size());
    for (size_t i = 0; i < requests.size(); ++i) {
      try { results[i].status = execute(*requests[i], results[i].cells); }
      catch (const std::exception&) { results[i].status = Reduction::Status::unavailable; }
    }
    return results;
  }
  Reduction::Status execute(const Reduction::Request& r, std::vector<Reduction::Cell>& out) override {
    ++calls; r.validate();
    if (r.phaseTrials > 1) check(std::abs(r.residualPhase[1][1] -
      std::polar(1., -std::acos(-1.))) < 1e-15, "Negative phase bin converted to unsigned");
    if (mode == 1) return Reduction::Status::unsupported;
    if (mode == 2) return Reduction::Status::numericalRejection;
    if (mode == 3) throw std::runtime_error("Injected worker failure");
    if (mode == 4) return Reduction::Status::completed; // Truncated output.
    out.resize(size_t(r.rows) * r.columns); out[0].valid = true;
    if (mode == 9) {
      for (auto& cell : out) cell.reserved = 1;
      return Reduction::Status::completed;
    }
    if (mode >= 6) {
      out[0].amplitude = {1, 0}; out[0].coherence = 1; out[0].whiteNoiseGain = 1;
      if (mode == 6) out[0].valid = 2;
      if (mode == 7) out[0].reserved = 2; // One is the valid per-cell repair request.
      if (mode == 8) out[0].dopplerMotion = 1; // In bounds, but no row-zero path exists.
      return Reduction::Status::completed;
    }
    out[0].amplitude = {NAN, 0}; return Reduction::Status::completed;
  }
};
// Test-only scalar capability. Physical GPU parity remains a separate test;
// spatial CPU uses this same ordered direct residual sum.
struct Scalar : Reduction::Backend {
  uint64_t calls = 0, batches = 0, guidedCalls = 0, maximumPaths = 0;
  std::array<uint64_t, 3> depthCalls{};
  bool exactFloat64Available() const noexcept override { return true; }
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    ++batches; Reduction::validateBatch(requests); std::vector<Reduction::Result> results(requests.size());
    for (size_t i = 0; i < requests.size(); ++i) results[i].status = execute(*requests[i], results[i].cells);
    return results;
  }
  Reduction::Status execute(const Reduction::Request& r, std::vector<Reduction::Cell>& out) override {
    ++calls; r.validate(); ++depthCalls[r.depth == 2 ? 0 : r.depth == 4 ? 1 : 2];
    const auto samples = r.sampleValues(); const auto beams = r.beamValues();
    const auto guide = r.guideValues();
    if (!r.guidedMotion.empty()) ++guidedCalls;
    maximumPaths = std::max(maximumPaths, uint64_t(r.paths.size()));
    out.resize(size_t(r.rows) * r.columns); std::vector<double> best(out.size(), -1);
    for (const auto& path : r.paths) for (uint32_t col = path.first; col < path.end; ++col) {
      if (!guide.empty()) {
        const auto motion = guide[uint64_t(path.row) * r.columns + col];
        if ((motion & 0x10000u) || (motion & 255u) != (uint32_t(path.delayMotion) & 255u) ||
            ((motion >> 8u) & 255u) != (uint32_t(path.dopplerMotion) & 255u)) continue;
      }
      if (r.beamCount) {
        const auto beam = beams[path.source[0] + col + path.shift[0]]; bool same = beam != 0;
        for (uint32_t age = 1; age < r.depth; ++age)
          same = same && beams[path.source[age] + col + path.shift[age]] == beam;
        if (!same) continue;
      }
      double scale = 0, power = 0;
      std::array<Complex, 8> values{};
      for (uint32_t age = 0; age < r.depth; ++age) {
        const auto z = samples[path.source[age] + col + path.shift[age]];
        scale = std::max(scale, std::max(std::abs(z.real()), std::abs(z.imag())));
      }
      for (uint32_t age = 0; age < r.depth; ++age) {
        const auto z = samples[path.source[age] + col + path.shift[age]];
        const double real = z.real() / (scale > 0 ? scale : 1), imaginary = z.imag() / (scale > 0 ? scale : 1);
        power += real * real + imaginary * imaginary;
        values[age] = Complex{real, imaginary} * path.phase[age];
      }
      if (!(power > 0)) continue;
      double bestPower = -1, coherence = 0; Complex selected{}; uint32_t chosen = 0;
      for (uint32_t trial = 0; trial < r.phaseTrials; ++trial) {
        Complex sum{};
        for (uint32_t age = 0; age < r.depth; ++age)
          sum += r.phaseTrials > 1 ? values[age] * r.residualPhase[trial][age] : values[age];
        const double sumPower = std::norm(sum), candidateCoherence = sumPower / (r.depth * power);
        if (!std::isfinite(candidateCoherence) || candidateCoherence < r.minimumCoherence ||
            candidateCoherence > 1 + 1e-9 || sumPower <= bestPower) continue;
        bestPower = sumPower; coherence = candidateCoherence; selected = sum; chosen = trial;
      }
      if (bestPower < 0) continue;
      const double amplitude = std::sqrt(bestPower / r.depth) * scale; const size_t index = size_t(path.row) * r.columns + col;
      if (!std::isfinite(amplitude) || amplitude <= best[index]) continue;
      best[index] = amplitude; auto& cell = out[index]; cell.valid = true;
      cell.amplitude = selected / r.rootDepth * scale; cell.phaseOffsetHz = r.offsetsHz[chosen];
      cell.coherence = std::min(1., coherence); cell.whiteNoiseGain = path.whiteNoiseGain;
      cell.delayMotion = path.delayMotion; cell.dopplerMotion = path.dopplerMotion;
    }
    if (!r.activeValues().empty()) {
      std::vector<Reduction::Cell> compact; compact.reserve(r.activeValues().size());
      for (auto cell : r.activeValues()) compact.push_back(out[cell]);
      out = std::move(compact);
    }
    return Reduction::Status::completed;
  }
};

void requiredGpuContract() {
  Engine::Config config; config.maximumCpis = 8; config.refineDopplerPhase = true;
  config.requireGpuReduction = true;
  auto missing = std::make_shared<Declining>(0);
  for (const bool fractional : {false, true}) {
    config.interpolateDelay = fractional; config.delayDriftPerHz = fractional ? -.004 : 0;
    Engine unavailable(config, missing);
    rejects([&] { unavailable.executionAdmission(601, 511, 0, 5); });
    auto rejecting = std::make_shared<Declining>(2); Engine required(config, rejecting);
    const auto admission = required.executionAdmission(601, 511, 0, 5);
    check(admission.gpu && !admission.cpu, "Required native GPU admitted CPU fallback");
    // Small work is also fail-closed: a backend refusal must never silently
    // enter the otherwise legal CPU route.
    auto input = frame(3, 37); required.process(input, 7, 1, 0, 1000, nullptr, 1000);
    rejects([&] { required.process(input, 7, 2, 1000, 1000, nullptr, 2000); });
    check(rejecting->calls > 0, "Required GPU fixture never dispatched");
  }
}
struct ForcedRepair : Reduction::Backend {
  uint64_t calls = 0;
  bool exactFloat64Available() const noexcept override { return true; }
  Reduction::Status execute(const Reduction::Request& request, std::vector<Reduction::Cell>& cells) override {
    ++calls; request.validate(); cells.assign(request.outputCellsCount(), {});
    for (auto& cell : cells) cell.reserved = 1;
    return Reduction::Status::completed;
  }
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    std::vector<Reduction::Result> results(requests.size());
    for (size_t i = 0; i < requests.size(); ++i) results[i].status = execute(*requests[i], results[i].cells);
    return results;
  }
};
struct SharedPreparationProbe : ForcedRepair {
  std::vector<Reduction::Request> captured;
  bool rejectSecondTile = false;
  uint64_t batches = 0;
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    ++batches; Reduction::validateBatch(requests);
    const auto* shared = requests.front()->sampleValues().data();
    size_t previousSize = 0;
    for (const auto* request : requests) {
      const auto samples = request->sampleValues();
      check(request->samples.empty() && samples.data() == shared && samples.size() >= previousSize,
        "Fractional banks did not borrow ordered prefixes of one source pool");
      previousSize = samples.size();
      auto copy = *request; copy.borrowedSamples = {};
      copy.samples.assign(samples.begin(), samples.end()); captured.push_back(std::move(copy));
    }
    auto results = ForcedRepair::executeBatch(requests);
    if (rejectSecondTile && !requests.front()->activeCells.empty() && requests.front()->activeCells.front())
      results.front().status = Reduction::Status::unavailable;
    return results;
  }
};
void offlineCpuAdmissionContract() {
  Engine::Config config; config.refineDopplerPhase = true;
  config.interpolateDelay = true; config.delayDriftPerHz = -.004;
  Engine ordinary(config);
  rejects([&] { ordinary.executionAdmission(601, 511); });
  config.offlineCpuWorkers = 4; Engine offline(config);
  const auto admission = offline.executionAdmission(601, 511, 0, 0, 4);
  check(admission.cpu && !admission.gpu && admission.cpuWorkers == 4 &&
    admission.cpuWork == 2940894936ULL && admission.cpuBytes < Reduction::maximumBytes,
    "Native fractional full search lost its exact work, worker or memory bound");
  // The fallback must not multiply an existing FFTW team by its row workers,
  // or change the caller's process-global thread policy while refusing it.
  check(fftw_init_threads() != 0, "Offline FFTW state fixture initialization failed");
  {
    struct Restore {
      int saved = blah2::fftw_planner_threads();
      ~Restore() { blah2::set_fftw_planner_threads(saved); }
    } restore;
    blah2::set_fftw_planner_threads(3);
    rejects([&] { offline.executionAdmission(601, 511, 0, 0, 4); });
    check(blah2::fftw_planner_threads() == 3, "Offline CPU refusal mutated the process FFTW thread state");
  }
  check(blah2::fftw_planner_threads() == 1 && offline.executionAdmission(601, 511, 0, 0, 4).cpu,
    "Standalone FFTW fixture did not restore the exact admitted thread policy");
  rejects([&] { offline.executionAdmission(601, 511, 0, 0, 1); });
  rejects([&] { offline.executionAdmission(601, 511, 0, 0, 2); });
  rejects([&] { offline.executionAdmission(1024, 1024, 0, 0, 16); });
  // Five-channel, twelve-beam guided processing has a separate qualified
  // admission. An offline direct-map option must never enlarge that policy.
  config.beamCount = 12; Engine guided(config);
  rejects([&] { guided.executionAdmission(601, 511, 0, 5, 4); });
  auto available = std::make_shared<Declining>(1); Engine accelerated(config, available);
  const auto spatial = accelerated.executionAdmission(601, 511, 0, 5, 4);
  check(!spatial.cpu && spatial.gpu && spatial.cpuWork == 436013480,
    "Offline direct policy changed native spatial admission");
  config.beamCount = 0; config.delayMotionBins = config.dopplerMotionBins = 0;
  config.interpolateDelay = false; config.refineDopplerPhase = false;
  Engine memoryBound(config);
  rejects([&] { memoryBound.executionAdmission(1024, 1024, 0, 0, 16); });
  config.offlineCpuWorkers = 17; rejects([&] { Engine invalid(config); });
}
void offlineCpuParityContract() {
  blah2::utility::FixedExecutor pool(4);
  blah2::integration::EvidenceWorkBudget budget{
    std::chrono::steady_clock::now() + std::chrono::seconds(15), nullptr, &pool};
  for (bool fractional : {false, true}) for (int direction : {-1, 1}) {
    Engine::Config config; config.refineDopplerPhase = true; config.phaseDirection = direction;
    config.minimumCoherence = .2; config.interpolateDelay = fractional;
    config.delayDriftPerHz = fractional ? -.3 : 0; config.heterodyneCenterHz = 7;
    config.delayMotionBins = config.dopplerMotionBins = 1; config.measureTiming = true;
    Engine serial(config); config.offlineCpuWorkers = 4;
    Engine parallel(config); auto declined = std::make_shared<Declining>(1); Engine fallback(config, declined);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      const auto input = frame(9, 49, sequence);
      const auto expected = serial.process(input, 41, sequence, sequence * 10, 100);
      const auto actual = parallel.process(input, 41, sequence, sequence * 10, 100, nullptr, 0, &budget);
      const auto rejected = fallback.process(input, 41, sequence, sequence * 10, 100, nullptr, 0, &budget);
      equal(expected, actual); equal(expected, rejected);
      for (size_t index = 0; index < actual.size(); ++index) if (actual[index].ready) {
        const auto& a = actual[index]; const auto& e = expected[index];
        check(a.directCpuWorkers == 4 && !a.gpuReductionExecuted &&
          a.fractionalPreparationProfiles == e.fractionalPreparationProfiles &&
          a.fractionalPreparationSamples == e.fractionalPreparationSamples &&
          a.fractionalReusedProfiles == e.fractionalReusedProfiles &&
          a.fractionalReusedSamples == e.fractionalReusedSamples,
          "Parallel direct execution changed canonical preparation accounting");
      }
    }
  }
  Engine::Config preferred; preferred.maximumCpis = 2; preferred.offlineCpuWorkers = 4;
  auto backend = std::make_shared<ForcedRepair>(); Engine gpu(preferred, backend);
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    const auto input = frame(9, 49, sequence);
    const auto result = gpu.process(input, 42, sequence, sequence * 10, 100, nullptr, 0, &budget);
    if (sequence == 2) check(result[0].gpuReductionExecuted && !result[0].directCpuWorkers,
      "Offline CPU option displaced an available qualified reduction");
  }
  Engine cancelled(preferred); auto expired = budget;
  expired.deadline = std::chrono::steady_clock::now();
  rejects([&] { cancelled.process(frame(9, 49), 43, 1, 10, 100, nullptr, 0, &expired); });
}
void offlineCpuPerformance() {
  constexpr uint32_t rows = 601, columns = 511;
  Engine::Config config; config.refineDopplerPhase = true; config.minimumCoherence = .2;
  config.interpolateDelay = true; config.delayDriftPerHz = -.004; config.measureTiming = true;
  Engine prescribed(config); config.offlineCpuWorkers = 4; Engine full(config);
  blah2::utility::FixedExecutor pool(4);
  blah2::integration::EvidenceWorkBudget budget{
    std::chrono::steady_clock::now() + std::chrono::seconds(90), nullptr, &pool};
  const std::vector<uint64_t> terminals{0, 24 * columns + 211, 300 * columns + 1,
    300 * columns + 255, 300 * columns + 510, rows * columns - 1};
  double maximum = 0, total = 0; uint64_t supported = 0;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    const auto input = frame(rows, columns, sequence);
    const auto started = std::chrono::steady_clock::now();
    const auto result = full.process(input, 44, sequence, sequence * 1200000, 2400000, nullptr, 0, &budget);
    const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    total += elapsed; maximum = std::max(maximum, elapsed);
    const auto oracle = prescribed.process(input, 44, sequence, sequence * 1200000, 2400000,
      nullptr, 0, &budget, &terminals);
    for (size_t bank = 0; bank < result.size(); ++bank) if (result[bank].ready) {
      const auto& a = result[bank]; const auto& e = oracle[bank];
      check(a.directCpuWorkers == 4 && !a.gpuReductionExecuted, "Native offline fixture bypassed bounded CPU execution");
      for (size_t index = 0; index < terminals.size(); ++index) {
        const auto cell = terminals[index]; supported += a.valid[cell];
        check(a.valid[cell] == e.valid[index] &&
          a.map->data[cell / columns][cell % columns] == e.map->data[0][index] &&
          a.coherence[cell] == e.coherence[index] && a.phaseTrial[cell] == e.phaseTrial[index] &&
          a.whiteRangeNoiseGain[cell] == e.whiteRangeNoiseGain[index] &&
          a.lineageAt(cell).supportSequences() == e.lineageAt(cell).supportSequences(),
          "Native parallel 2/4/8 values differ from prescribed-cell canonical serial oracle");
      }
    }
  }
  const auto admission = full.executionAdmission(rows, columns, 0, 0, 4);
  std::cout << "offline_cpu_performance rows=" << rows << " columns=" << columns
    << " workers=4 depth=2,4,8 delay_motion=2 doppler_motion=4 fractional=1 work=" << admission.cpuWork
    << " owner_byte_bound=" << admission.cpuBytes << " maximum_frame_ms=" << maximum << " total_ms=" << total << '\n';
  check(supported && maximum < 30000 && total < 90000,
    "Bounded offline fractional execution exceeded its measured frame/window limit");
}
// Compare the submitted native rows and weights to the canonical host FIR
// before forcing op1 ambiguity repair. The separate Vulkan test checks the actual shader.
struct DirectPreparationProbe final : ForcedRepair, Reduction::DirectBackend {
  const std::vector<Reduction::Request>* oracle = nullptr;
  uint64_t previousGeneration = 0, submissions = 0, checkedSamples = 0;
  bool refuse = false;
  bool directFirAvailable() const noexcept override { return true; }
  Reduction::DirectFirStatistics directFirStatistics() const override { return {}; }
  std::vector<Reduction::Result> executeDirectBatch(const Reduction::Batch& batch,
      const Reduction::DirectFirInput& input, Reduction::DirectFirStatistics& receipt) override {
    Reduction::validateDirectBatch(batch, input);
    check(input.generation > previousGeneration, "Direct FIR generation reused");
    previousGeneration = input.generation; ++submissions;
    if (refuse) return std::vector<Reduction::Result>(batch.size());
    check(oracle && oracle->size() == batch.size(), "Direct FIR lost a ready bank");
    std::vector<Complex> prepared(input.samplePrefixes[batch.size() - 1]);
    for (const auto& span : input.spans) {
      for (uint32_t c = 0; c < span.count; ++c) {
        Complex value{};
        if (span.coefficientBase == UINT32_MAX) value = input.sources[span.sourceFirstTap + c];
        else for (uint32_t tap = 0; tap < 16; ++tap)
          value += input.sources[span.sourceFirstTap + c + tap] * input.coefficients[span.coefficientBase + tap];
        prepared.at(span.destination + c) = value;
      }
    }
    std::vector<Reduction::Result> results(batch.size());
    for (size_t n = 0; n < batch.size(); ++n) {
      const auto& actual = *batch[n];
      const auto& expected = oracle->at(n);
      check(actual.sampleValues().empty() && actual.paths.size() == expected.paths.size() &&
        actual.activeCells == expected.activeCells && actual.depth == expected.depth &&
        actual.offsetsHz == expected.offsetsHz && actual.residualPhase == expected.residualPhase,
        "Direct FIR changed phase or motion bank selection");
      for (size_t i = 0; i < actual.paths.size(); ++i) {
        const auto& path = actual.paths[i];
        const auto& other = expected.paths[i];
        check(path.row == other.row && path.delayMotion == other.delayMotion && path.dopplerMotion == other.dopplerMotion &&
          path.first == other.first && path.end == other.end && path.shift == other.shift && path.phase == other.phase &&
          path.whiteNoiseGain == other.whiteNoiseGain, "Direct FIR changed path geometry");
        for (uint32_t age = 0; age < actual.depth; ++age) for (uint32_t c = path.first; c < path.end; ++c) {
          const auto shifted = size_t(int(c) + path.shift[age]);
          const auto& value = prepared.at(path.source[age] + shifted);
          const auto& original = expected.samples.at(other.source[age] + shifted);
          check(std::memcmp(&value, &original, sizeof(value)) == 0, "Direct FIR changed a supported complex sample");
          ++checkedSamples;
        }
      }
      results[n].status = Reduction::Status::completed;
      results[n].cells.resize(actual.outputCellsCount());
      for (auto& cell : results[n].cells) cell.reserved = 1;
    }
    receipt.batches = 1; receipt.banks = batch.size();
    receipt.inputBytes = input.spans.size() * sizeof(Reduction::DirectFirSpan) +
      (input.sources.size() + input.coefficients.size()) * sizeof(Complex);
    for (const auto& span : input.spans) receipt.preparedSamples += span.count;
    return results;
  }
};
void directPreparationContract() {
  if (!blah2::integration::CoherentReductionTestAccess::directFirHostArithmetic()) return;
  Engine::Config config; config.refineDopplerPhase = true;
  config.delayMotionBins = config.dopplerMotionBins = 1; config.minimumCoherence = .2;
  config.interpolateDelay = true; config.delayDriftPerHz = -.3; config.heterodyneCenterHz = 7;
  config.delaySampleRateHz = 80; config.sourceDomain = {true, 2, 1};
  auto host = std::make_shared<SharedPreparationProbe>();
  auto direct = std::make_shared<DirectPreparationProbe>();
  Engine original(config, host), candidate(config, direct);
  for (uint64_t sequence = 1; sequence <= 9; ++sequence) {
    auto map = frame(7, 41, sequence);
    Engine::SourcePilot pilot{"test-direct-source", std::polar(1., .13 * sequence)};
    const auto apply = [&](Engine& engine) {
      return engine.process(map, 81, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10,
        nullptr, nullptr, nullptr, nullptr, &pilot);
    };
    host->captured.clear();
    const auto expected = apply(original);
    direct->oracle = &host->captured;
    direct->refuse = sequence == 9;
    const auto actual = apply(candidate);
    equal(expected, actual);
    for (const auto& bank : actual) if (bank.ready) {
      check(bank.gpuReductionExecuted && bank.directFirAttemptedTiles == 1 &&
        bank.directFirHostPreparedTiles == (direct->refuse ? 1u : 0u) &&
        bank.directFirResidentTiles == (direct->refuse ? 0u : 1u),
        "Direct FIR refusal or repaired tile was attributed to the wrong backend");
      if (!direct->refuse) check(bank.directFirLastGeneration == direct->previousGeneration,
        "Direct FIR bank lost its completed generation");
    }
  }
  check(direct->submissions == 8 && direct->calls == 3 && direct->checkedSamples > 0,
    "Direct FIR never checked resident samples or narrow op1 fallback");
}
void sharedPreparationContract() {
  directPreparationContract();
  using Access = blah2::integration::CoherentReductionTestAccess;
  for (bool refine : {false, true}) for (int direction : {-1, 1}) {
    Engine::Config config; config.refineDopplerPhase = refine; config.phaseDirection = direction;
    config.delayMotionBins = config.dopplerMotionBins = 1; config.minimumCoherence = .2;
    config.interpolateDelay = true; config.delayDriftPerHz = -.3; config.heterodyneCenterHz = 7;
    config.delaySampleRateHz = 80; config.sourceDomain = {true, 2, 1};
    // Cross the 48-row dispatch boundary and the 128-column FFTW boundary.
    // Other variants retain edge/source-domain coverage with a smaller map.
    const uint32_t rows = refine && direction == 1 ? 49 : 7, columns = 131;
    auto backend = std::make_shared<SharedPreparationProbe>(); Engine cpu(config), shared(config, backend);
    auto shortConfig = config; shortConfig.maximumCpis = 2; Engine two(shortConfig);
    shortConfig.maximumCpis = 4; Engine four(shortConfig);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto input = frame(rows, columns, sequence);
      for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column)
        input.data[row][column] *= std::ldexp(1., int((row + column + sequence) % 9) - 4);
      backend->captured.clear();
      const auto expected = cpu.process(input, 81, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      const auto actual = shared.process(input, 81, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      equal(expected, actual);
      const auto shortTwo = two.process(input, 81, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      const auto shortFour = four.process(input, 81, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      equalBank(expected[0], shortTwo[0]); equalBank(expected[1], shortFour[1]);
      uint64_t profiles = 0, interpolated = 0, reusedProfiles = 0, reusedSamples = 0;
      uint64_t independentProfiles = 0, independentSamples = 0, packed = 0, independentPacked = 0, uploaded = 0;
      for (size_t index = 0; index < actual.size(); ++index) {
        const auto& bank = actual[index]; if (!bank.ready) continue;
        check(bank.gpuReductionExecuted, "Shared fractional request fell back to the entire CPU bank");
        check(bank.fractionalPreparationProfiles == expected[index].fractionalPreparationProfiles &&
          bank.fractionalPreparationSamples == expected[index].fractionalPreparationSamples &&
          bank.fractionalReusedProfiles == expected[index].fractionalReusedProfiles &&
          bank.fractionalReusedSamples == expected[index].fractionalReusedSamples,
          "GPU preparation repeated CPU interpolation work across depths");
        const auto independent = Access::independentRequest(shared, bank.depth);
        const auto preparation = Access::independentPreparation(shared, bank.depth);
        independentProfiles += preparation[0]; independentSamples += preparation[1];
        independentPacked += independent.samples.size();
        profiles += bank.fractionalPreparationProfiles; interpolated += bank.fractionalPreparationSamples;
        reusedProfiles += bank.fractionalReusedProfiles; reusedSamples += bank.fractionalReusedSamples;
        packed += bank.reductionPackedSamples; uploaded += bank.reductionRequestSamples;
        size_t pathIndex = 0;
        for (const auto& request : backend->captured) if (request.depth == bank.depth) {
          check(request.offsetsHz == independent.offsetsHz && request.residualPhase == independent.residualPhase,
            "Shared preparation changed residual phase order");
          for (const auto& path : request.paths) {
            check(pathIndex < independent.paths.size(), "Shared preparation added a motion path");
            const auto& oracle = independent.paths[pathIndex++];
            check(path.row == oracle.row && path.first == oracle.first && path.end == oracle.end &&
              path.delayMotion == oracle.delayMotion && path.dopplerMotion == oracle.dopplerMotion &&
              path.shift == oracle.shift && path.phase == oracle.phase && path.whiteNoiseGain == oracle.whiteNoiseGain,
              "Shared preparation changed path order, phase, support or noise gain");
            for (uint32_t age = 0; age < bank.depth; ++age)
              check(std::equal(request.samples.begin() + path.source[age], request.samples.begin() + path.source[age] + columns,
                independent.samples.begin() + oracle.source[age]), "Shared age prefix changed a source-row sample");
          }
        }
        check(pathIndex == independent.paths.size(), "Shared preparation removed a shallower motion path");
      }
      check(profiles + reusedProfiles == independentProfiles && interpolated + reusedSamples == independentSamples,
        "Shared fractional preparation counters do not account for independent-depth work");
      if (sequence >= 4) check(reusedProfiles && reusedSamples && packed < independentPacked && uploaded > packed,
        "Shared preparation/copy work did not fall or remaining per-bank upload was hidden");
      if (sequence == 8 && rows == 49)
        std::cout << "shared-fractional profiles=" << profiles << " independent_profiles=" << independentProfiles
          << " sampled_cells=" << interpolated << " independent_sampled_cells=" << independentSamples
          << " packed_samples=" << packed << " independent_packed_samples=" << independentPacked
          << " upload_samples=" << uploaded << " duplicate_upload_samples=" << uploaded - packed << '\n';
    }
    // A failure after a committed row tile must clear only the failed bank,
    // and canonical fallback must produce the same complete output/lineage.
    if (rows == 49) {
      backend->rejectSecondTile = true; const auto input = frame(rows, columns, 9);
      const auto expected = cpu.process(input, 81, 9, 90, 100);
      const auto actual = shared.process(input, 81, 9, 90, 100); equal(expected, actual);
      check(!actual[0].gpuReductionExecuted && actual[1].gpuReductionExecuted && actual[2].gpuReductionExecuted,
        "A fractional row-tile refusal changed unrelated bank capability execution");
    }
  }
}
void forcedRepairContract() {
  // Compare every published bit and lineage against the ordinary tiled FFTW
  // owner, across both transform signs and all 2/4/8-CPI depths. Columns cross
  // the tile boundary; motion paths have deliberately unequal sample scales.
  for (bool refine : {false, true}) for (int direction : {-1, 1}) {
    Engine::Config config; config.refineDopplerPhase = refine; config.phaseDirection = direction;
    config.delayMotionBins = config.dopplerMotionBins = 1;
    config.minimumCoherence = .2; config.heterodyneCenterHz = 13;
    auto backend = std::make_shared<ForcedRepair>(); Engine cpu(config), repaired(config, backend);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto input = frame(5, 131, sequence);
      for (uint32_t row = 0; row < 5; ++row) for (uint32_t column = 0; column < 131; ++column)
        input.data[row][column] *= std::ldexp(1., int((row + column + sequence) % 9) - 4);
      const auto expected = cpu.process(input, 71, sequence, sequence * 10, 100);
      const auto actual = repaired.process(input, 71, sequence, sequence * 10, 100);
      equal(expected, actual);
      for (const auto& bank : actual) if (bank.ready)
        check(bank.gpuReductionExecuted, "Forced repair silently used whole-bank fallback");
    }
    check(backend->calls == 13, "Forced repair changed history advancement");
  }

  Engine::Config config; config.maximumCpis = 2; config.minimumCoherence = 0;
  config.delayMotionBins = config.dopplerMotionBins = 0; config.refineDopplerPhase = true;
  // Near equal phase peaks depend on FFTW rounding. Scalar DFT replacement
  // must not change the selected trial, complex amplitude or coherence.
  for (double delta : {-8 * std::numeric_limits<double>::epsilon(), 0.,
      8 * std::numeric_limits<double>::epsilon()}) {
    auto backend = std::make_shared<ForcedRepair>(); Engine cpu(config), repaired(config, backend);
    for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
      auto input = frame(1, 1); input.doppler = {0};
      input.data[0][0] = sequence == 1 ? std::polar(1., std::acos(-1.) / 4 + delta) : Complex{1, 0};
      equal(cpu.process(input, 72, sequence, sequence * 10, 100),
        repaired.process(input, 72, sequence, sequence * 10, 100));
    }
  }

  using Access = blah2::integration::CoherentReductionTestAccess;
  Engine owner(config);
  Reduction::Request request; request.rows = 1; request.columns = 1;
  request.depth = 2; request.phaseTrials = 1; request.rootDepth = std::sqrt(2.);
  request.residualPhase[0].fill({1, 0});
  request.samples = {{1, 0}, {1, 0}, {10, 0}, {10, 0}};
  Reduction::Path path; path.end = 1; path.phase.fill({1, 0}); path.source[1] = 1;
  request.paths.push_back(path); path.delayMotion = 1; path.source[0] = 2; path.source[1] = 3;
  request.paths.push_back(path);
  const auto repair = [&] {
    std::vector<Reduction::Cell> output(request.outputCellsCount());
    for (auto& cell : output) cell.reserved = 1;
    check(Access::repair(owner, request, output), "Valid forced repair was rejected");
    return output;
  };
  auto output = repair();
  check(output[0].valid && output[0].delayMotion == 1 &&
    output[0].amplitude == Complex{2 / request.rootDepth * 10, 0},
    "Repair compared normalized path power instead of scaled amplitude");
  request.samples[2] = request.samples[3] = {1, 0}; output = repair();
  check(output[0].delayMotion == 0, "Repair reordered equal-amplitude paths");

  // Arbitrary finite path rotations are legal. The denominator belongs to the
  // pre-rotation normalized samples, including at either side of a threshold.
  request.paths.resize(1); request.samples.resize(2);
  request.paths[0].phase.fill({.5, 0});
  request.minimumCoherence = .25; output = repair();
  check(output[0].valid && output[0].coherence == .25,
    "Repair measured normalized power after path rotation");
  request.minimumCoherence = std::nextafter(.25, 1.); output = repair();
  check(!output[0].valid, "Repair admitted a cell below the coherence threshold");

  // Compact identities cross both a tile and a row boundary. Guides exclude
  // an otherwise stronger path, an unsupported cell, and a nonmatching cell.
  request = {}; request.rows = 2; request.columns = 131; request.depth = 2;
  request.phaseTrials = 1; request.rootDepth = std::sqrt(2.);
  request.residualPhase[0].fill({1, 0});
  request.samples.assign(4 * request.columns, {1, 0});
  for (size_t i = 2 * request.columns; i < request.samples.size(); ++i) request.samples[i] = {10, 0};
  for (uint32_t row = 0; row < 2; ++row) for (int delay : {-1, 0}) {
    path = {}; path.row = row; path.end = request.columns; path.delayMotion = delay;
    path.dopplerMotion = -1; path.phase.fill({1, 0});
    path.source[0] = delay ? 0 : 2 * request.columns;
    path.source[1] = path.source[0] + request.columns; request.paths.push_back(path);
  }
  request.activeCells = {1, 129, 132, 259, 260};
  request.guidedMotion.assign(2 * request.columns, 0xffffu);
  request.guidedMotion[129] = 0x10000u;
  request.guidedMotion[132] = 0xff01u;
  output = repair();
  check(output.size() == 5 && output[0].valid && output[0].delayMotion == -1 &&
    output[0].dopplerMotion == -1 && output[0].amplitude == Complex{2 / request.rootDepth, 0} &&
    !output[1].valid && !output[2].valid && output[3].valid && output[4].valid,
    "Repair lost compact identity or admitted an excluded guide motion");
  // Unflagged cells are not recomputed; compact output never expands.
  output[0].amplitude = {7, -3}; output[3].reserved = 1;
  check(Access::repair(owner, request, output) && output.size() == 5 && output[0].amplitude == Complex{7, -3},
    "Repair changed an unflagged compact cell");
  request.beamCount = 2; request.beams.assign(request.samples.size(), 1);
  request.beams[259] = 2; output = repair();
  check(!output[3].valid && output[4].valid, "Repair admitted an incompatible beam history");
  auto borrowed = request;
  borrowed.borrowedPaths = {request.paths.data(), request.paths.size()}; borrowed.paths.clear();
  borrowed.borrowedSamples = {request.samples.data(), request.samples.size()}; borrowed.samples.clear();
  borrowed.borrowedBeams = {request.beams.data(), request.beams.size()}; borrowed.beams.clear();
  borrowed.borrowedGuidedMotion = {request.guidedMotion.data(), request.guidedMotion.size()}; borrowed.guidedMotion.clear();
  borrowed.borrowedActiveCells = {request.activeCells.data(), request.activeCells.size()}; borrowed.activeCells.clear();
  auto borrowedOutput = output;
  for (auto& cell : borrowedOutput) cell.reserved = 1;
  check(Access::repair(owner, borrowed, borrowedOutput), "Repair rejected borrowed request storage");
  for (size_t i = 0; i < output.size(); ++i)
    check(output[i].valid == borrowedOutput[i].valid && output[i].amplitude == borrowedOutput[i].amplitude &&
      output[i].coherence == borrowedOutput[i].coherence && output[i].delayMotion == borrowedOutput[i].delayMotion &&
      output[i].dopplerMotion == borrowedOutput[i].dopplerMotion && !borrowedOutput[i].reserved,
      "Borrowed sparse repair differs from owned request storage");
}
void reductionContract() {
  // Bounds belong to the shifted source interval, not the output columns.
  // Admit its exact end at the buffer boundary; reject every age independently
  // when either the sample buffer or the source row would be crossed.
  for (uint32_t depth : {2u, 4u, 8u}) for (int32_t shift : {-1, 1}) {
    Reduction::Request shifted;
    shifted.rows = 1; shifted.columns = 4; shifted.depth = depth;
    shifted.phaseTrials = 1; shifted.rootDepth = std::sqrt(double(depth));
    shifted.samples.assign(4, {1, 0}); shifted.residualPhase[0].fill({1, 0});
    Reduction::Path path;
    path.first = shift < 0 ? 1 : 0; path.end = shift < 0 ? 4 : 3;
    path.shift.fill(shift); path.source.fill(shift < 0 ? 1 : 0); path.phase.fill({1, 0});
    shifted.paths.push_back(path); shifted.validate();
    for (uint32_t age = 0; age < depth; ++age) {
      ++shifted.paths[0].source[age];
      rejects([&] { shifted.validate(); });
      --shifted.paths[0].source[age];
      shifted.paths[0].shift[age] += shift;
      rejects([&] { shifted.validate(); });
      shifted.paths[0].shift[age] -= shift;
    }
    auto borrowed = shifted;
    borrowed.borrowedPaths = {shifted.paths.data(), shifted.paths.size()}; borrowed.paths.clear();
    borrowed.borrowedSamples = {shifted.samples.data(), shifted.samples.size()}; borrowed.samples.clear();
    borrowed.validate();
    ++shifted.paths[0].source[depth - 1];
    rejects([&] { borrowed.validate(); });
  }
  // Sparse dispatch is also the exact full-search partitioning primitive. It
  // must not require a noncoherent motion guide: active cells bound transport,
  // while every coherent path in the selected rows remains eligible.
  Reduction::Request sparse;
  sparse.rows = 2; sparse.columns = 3; sparse.depth = 2; sparse.phaseTrials = 1;
  sparse.rootDepth = std::sqrt(2.); sparse.activeCells = {1, 4};
  sparse.validate();
  sparse.activeCells = {4, 1};
  rejects([&] { sparse.validate(); });

  Engine::Config c; c.delayMotionBins = c.dopplerMotionBins = 1; c.refineDopplerPhase = true; c.measureTiming = true;
  for (int mode = 0; mode < 9; ++mode) {
    auto backend = std::make_shared<Declining>(mode); Engine cpu(c), accelerated(c, backend);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto input = frame(7, 25, sequence);
      const auto a = cpu.process(input, 17, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      const auto b = accelerated.process(input, 17, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      equal(a, b); for (const auto& bank : b) check(!bank.gpuReductionExecuted, "Rejected backend published output");
    }
    check(backend->calls == (mode ? 13u : 0u), "FP32-only capability or history depth changed");
    check(backend->batches == (mode ? 7u : 0u), "Ready 2/4/8 banks were serialized");
    accelerated.reset(); auto input = frame(7, 25);
    check(!accelerated.process(input, 18, 1, 0, 100)[0].ready, "Reset retained GPU history");
  }
  c.refineDopplerPhase = false; auto scalar = std::make_shared<Scalar>(); Engine cpu(c), accelerated(c, scalar);
  auto parallelScalar = std::make_shared<Scalar>(); Engine parallel(c, parallelScalar);
  blah2::utility::FixedExecutor executor(2);
  const blah2::integration::EvidenceWorkBudget budget{std::chrono::steady_clock::time_point::max(), nullptr, &executor};
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto input = frame(7, 25, sequence);
    const auto a = cpu.process(input, 17, sequence, sequence * 10, 100);
    const auto b = accelerated.process(input, 17, sequence, sequence * 10, 100);
    const auto p = parallel.process(input, 17, sequence, sequence * 10, 100, nullptr, 0, &budget);
    equal(a, b); equal(b, p);
    for (size_t index = 0; index < b.size(); ++index) if (b[index].ready) {
      const auto& bank = b[index]; const auto& concurrent = p[index];
      check(bank.gpuReductionExecuted && concurrent.gpuReductionExecuted, "Accepted capability bypassed");
      const auto validCells = uint64_t(std::count(bank.valid.begin(), bank.valid.end(), uint8_t(1)));
      check(bank.admissionPathChecks == validCells && concurrent.admissionPathChecks == validCells &&
        bank.admissionIndexedPaths <= 7 * 9 && concurrent.admissionIndexedPaths == bank.admissionIndexedPaths,
        "Admission exceeded one indexed path lookup per valid cell or changed parallel coverage");
      check(std::isfinite(bank.admissionMilliseconds) && bank.admissionMilliseconds >= 0 &&
        std::isfinite(bank.commitMilliseconds) && bank.commitMilliseconds >= 0,
        "Admission/commit boundary timing missing");
    }
  }
  check(scalar->calls == 13, "Accepted path forked temporal owner");
  check(scalar->batches == 7, "Accepted 2/4/8 path used more than one batch per CPI");
  // The noncoherent winner is not an admissible guide for direct coherent
  // integration. A weak coherent path can differ from the maximum-power path,
  // so the coherent statistic must retain its complete declared motion bank.
  auto independentBackend = std::make_shared<Scalar>(); Engine independent(c, independentBackend);
  blah2::integration::TemporalEvidence::Result wrongPowerGuide;
  for (auto& bank : wrongPowerGuide.banks) {
    bank.ready = true; bank.motion.assign(7 * 25, blah2::integration::EvidenceMotion{1, 1});
  }
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    auto input = frame(7, 25, sequence);
    independent.process(input, 19, sequence, sequence * 10, 100, nullptr,
      sequence * 10 + 10, nullptr, nullptr, nullptr, &wrongPowerGuide);
  }
  check(independentBackend->calls == 1 && independentBackend->guidedCalls == 0 &&
    independentBackend->maximumPaths > 7,
    "Direct coherent search inherited the noncoherent winning motion");
  c.beamCount = 12; Engine beamCpu(c), beamAccelerated(c, scalar);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto input = frame(7, 25, sequence); std::vector<uint32_t> beams(7 * 25, 3);
    for (size_t cell = 0; cell < beams.size(); cell += 7) beams[cell] = sequence % 3 ? 4 : 0;
    equal(beamCpu.process(input, 18, sequence, sequence * 10, 100, &beams),
      beamAccelerated.process(input, 18, sequence, sequence * 10, 100, &beams));
  }
  // Indexed packing must distinguish interpolated rows by their output-row
  // context as well as age/source row. Temporary storage can reuse addresses.
  auto fractional = c; fractional.beamCount = 0; fractional.interpolateDelay = true;
  fractional.delayDriftPerHz = -.3; fractional.heterodyneCenterHz = 7;
  Engine fractionalCpu(fractional), fractionalAccelerated(fractional, scalar);
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto input = frame(7, 49, sequence);
    equal(fractionalCpu.process(input, 18, sequence, sequence * 10, 100),
      fractionalAccelerated.process(input, 18, sequence, sequence * 10, 100));
  }
  // Full live geometry and 45 paths exceed the existing CPU ceiling. A
  // rejected GPU request must publish no coherent cells, never spill to CPU.
  c.refineDopplerPhase = true; c.delayMotionBins = 2; c.dopplerMotionBins = 4;
  auto large = frame(601, 511); std::vector<uint32_t> beams(601 * 511, 3);
  Engine boundedCpu(c); rejects([&] { boundedCpu.process(large, 19, 1, 0, 100, &beams); });
  auto decline = std::make_shared<Declining>(2); Engine boundedGpu(c, decline);
  check(!boundedGpu.process(large, 19, 1, 0, 100, &beams)[0].ready, "Large GPU bank skipped warmup");
  const auto rejected = boundedGpu.process(large, 19, 2, 10, 100, &beams);
  check(decline->calls == 1 && rejected[0].ready && !rejected[0].gpuReductionExecuted &&
    std::none_of(rejected[0].valid.begin(), rejected[0].valid.end(), [](uint8_t v) { return v != 0; }),
    "Oversized numerical rejection executed a CPU reduction or published evidence");
}
void matchedTrainingContract() {
  Engine::Config config; config.delayMotionBins = config.dopplerMotionBins = 0;
  config.minimumCoherence = 0; config.refineDopplerPhase = true;
  Engine correlated(config); std::array<Engine::Bank, 3> result;
  auto repeated = frame(1, 9); repeated.doppler = {0};
  for (uint32_t column = 0; column < 9; ++column) repeated.data[0][column] = {1. + .1 * column, .25};
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    result = correlated.process(repeated, 19, sequence, sequence * 10, 100);
  for (const auto& bank : result) {
    const auto training = correlated.matchedPowerTraining(bank, {4}, 0, 2);
    double expected = 0;
    for (uint32_t column : {2u, 3u, 5u, 6u}) expected += bank.depth * std::norm(repeated.data[0][column]);
    check(training.available && training.cells.size() == 1 && training.cells[0].count == 4 &&
      std::abs(training.cells[0].sum - expected) < 1e-10 && bank.phaseTrial[4] == 0,
      "Identical-across-ages noise lost the coherent training scale");
    check(training.projectedSamples == 4 * bank.depth && training.workBound == 16 * bank.depth,
      "Matched training projection work is not bounded by its declared support");
  }
  auto& stale = result[2]; const auto phase = stale.phaseTrial[4];
  stale.phaseTrial[4] = 1;
  rejects([&] { correlated.matchedPowerTraining(stale, {4}, 0, 2); }); stale.phaseTrial[4] = phase;
  ++stale.window.newestSequence;
  rejects([&] { correlated.matchedPowerTraining(stale, {4}, 0, 2); }); --stale.window.newestSequence;
  rejects([&] { correlated.matchedPowerTraining(stale, {}, 0, 2); });
  rejects([&] { correlated.matchedPowerTraining(stale, {4, 4}, 0, 2); });

  // Only the CUT has a beam winner / NC motion guide. Every training neighbor
  // has an unavailable winner and a 50x stronger OTHER beam. Geometric raw
  // support, not those data-selected masks, must own training admission.
  constexpr uint32_t rows = 9, columns = 17, cut = 8 * columns + 10;
  config.beamCount = 2; config.delayMotionBins = config.dopplerMotionBins = 1;
  config.sourceDomain = {true, 1, 0};
  Engine spatial(config); blah2::integration::TemporalEvidence::Result guide;
  for (auto& bank : guide.banks) {
    bank.ready = true; bank.motion.assign(rows * columns, {1, 1});
    bank.validCells.assign(rows * columns, 0); bank.validCells[cut] = 1;
  }
  std::vector<uint32_t> beams(rows * columns, 0); beams[cut] = 1;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto first = frame(rows, columns), other = first;
    std::fill(first.doppler.begin(), first.doppler.end(), 0.);
    other.doppler = first.doppler;
    for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column) {
      first.data[row][column] = std::polar(1. + .01 * row + .03 * column + .02 * sequence,
        .5 * std::acos(-1.) * double(sequence - 1));
      other.data[row][column] = 50. * first.data[row][column];
    }
    Engine::SpatialInput input{{&first, &other}, {}, {{1., 0.}, {}, {}, {1., 0.}}, 2};
    result = spatial.process(first, 20, sequence, sequence * 10, 100, &beams,
      sequence * 10 + 10, nullptr, nullptr, &input, &guide);
  }
  for (const auto& bank : result) {
    check(bank.valid[cut] && bank.dopplerOffsetHz[cut] == 2.5,
      "Moving fixed-beam fixture lost its nonzero winning residual phase");
    const auto training = spatial.matchedPowerTraining(bank, {cut}, 0, 2);
    double expected = 0;
    for (uint32_t neighbor : {8u, 9u, 11u, 12u}) {
      double sum = 0;
      for (uint32_t age = 0; age < bank.depth; ++age)
        sum += 1. + .01 * (8 - age) + .03 * (neighbor - age) + .02 * (8 - age);
      expected += sum * sum / bank.depth;
    }
    check(training.available && training.cells[0].count == 4 &&
      std::abs(training.cells[0].sum - expected) < 1e-9,
      "Matched training changed CUT beam/motion/phase or conditioned on neighbor winners");
  }
  config.delayMotionBins = config.dopplerMotionBins = 0;
  Engine selectedOnly(config);
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    auto input = frame(1, 9); std::vector<uint32_t> selected(9, 1);
    result = selectedOnly.process(input, 21, sequence, sequence * 10, 100, &selected);
  }
  check(!selectedOnly.matchedPowerTraining(result[0], {4}, 0, 2).available,
    "Selected-beam-only history fabricated an unselected neighbor projection");
}

// Offline phase-curvature diagnostic: physical acceleration is split into the
// existing integer row walk and a residual chirp, with a known nonzero residual
// frequency. Direct and changing per-CPI spatial gauges must yield the same
// fixed linear statistic at the CUT and every matched-training sample.
void curvatureProjectionContract() {
  constexpr uint32_t rows = 19, columns = 17, cutRow = 9, cutColumn = 8;
  constexpr uint64_t cell = cutRow * columns + cutColumn;
  constexpr double hop = .5, tau = 6.2831853071795864769, residualHz = .25;
  const auto close = [](Complex a, Complex b) { return std::abs(a - b) < 3e-11 * std::max(1., std::abs(b)); };
  for (int direction : {-1, 1}) for (int motion : {-1, 1}) for (double residualRate : {-.25, .25}) {
    Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
    config.delayMotionBins = 0; config.dopplerMotionBins = 1; config.phaseDirection = direction;
    Engine direct(config); auto spatialConfig = config; spatialConfig.beamCount = 1; Engine spatial(spatialConfig);
    std::vector<uint32_t> beams(rows * columns, 1);
    blah2::integration::TemporalEvidence::Result guide;
    for (auto& bank : guide.banks) {
      bank.ready = true; bank.motion.assign(rows * columns, {0, int8_t(motion)});
      bank.validCells.assign(rows * columns, 1);
    }
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto combined = frame(rows, columns), a = combined, b = combined;
      const double age = double(8 - sequence), time = -age * hop, integerRate = motion / hop;
      const Complex wa = std::polar(.8, .31 * sequence), wb = std::polar(.6, -.27 * sequence);
      for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column) {
        const double newestHz = combined.doppler[row] + motion * age;
        const double cycles = (newestHz + residualHz) * time + .5 * (integerRate + residualRate) * time * time;
        combined.data[row][column] = std::polar(1. + .02 * column, .1 * column + direction * tau * cycles);
        a.data[row][column] = combined.data[row][column] * std::conj(wa);
        b.data[row][column] = combined.data[row][column] * std::conj(wb);
      }
      direct.process(combined, 73, sequence, sequence * 50, 100, nullptr, sequence * 50 + 50);
      Engine::SpatialInput input{{&a, &b}, {}, {wa, wb}, 1};
      spatial.process(combined, 73, sequence, sequence * 50, 100, &beams,
        sequence * 50 + 50, nullptr, nullptr, &input, &guide);
    }
    for (uint32_t depth : {4u, 8u}) {
      const auto family = direct.fixedHypothesisFamily(depth, cell, {0, int8_t(motion)});
      const uint64_t id = family.first + depth + depth / 4;
      const auto baseline = direct.fixedHypothesisPatch(id, cell, 3);
      const auto zero = direct.fixedHypothesisCurvaturePatch(id, cell, 3, 0);
      check(baseline.valid == zero.projection.valid && baseline.map->data == zero.projection.map->data,
        "Zero residual curvature changed the canonical fixed statistic");
      const auto corrected = direct.fixedHypothesisCurvaturePatch(id, cell, 3, residualRate);
      const auto projected = spatial.fixedHypothesisCurvaturePatch(id, cell, 3, residualRate);
      check(corrected.hypothesis == id && corrected.residualDopplerRateHzPerSecond == residualRate &&
        corrected.apertureSeconds == (depth - 1) * hop,
        "Curvature diagnostic lost its fixed hypothesis or aperture identity");
      // The 3-by-7 cross has nine projected cells. Include the eight units
      // per source age used by the exact CUT coherence denominator; changing
      // the residual rate must not change this fully charged work identity.
      check(corrected.projectionWorkBound == 143 * depth && projected.projectionWorkBound == 161 * depth &&
        zero.projectionWorkBound == corrected.projectionWorkBound,
        "Curvature diagnostic omitted coherence work or changed work across rates");
      check(corrected.projection.valid == baseline.valid &&
        corrected.projection.lineage.supportSequences() == baseline.lineage.supportSequences(),
        "Curvature diagnostic changed geometric support or capture lineage");
      for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 7; ++column) {
        const bool valid = row == 1 || column == 3;
        check(bool(corrected.projection.valid[row * 7 + column]) == valid &&
          bool(projected.projection.valid[row * 7 + column]) == valid, "Curvature changed cross support");
        if (!valid) continue;
        const uint32_t nativeColumn = cutColumn - 3 + column;
        const auto expected = std::sqrt(double(depth)) * std::polar(1. + .02 * nativeColumn, .1 * nativeColumn);
        check(close(corrected.projection.map->data[row][column], expected) &&
          close(projected.projection.map->data[row][column], expected),
          "Residual curvature double-counted acceleration, phase sign, spatial gauge, or training rotation");
      }
      if (depth == 8) {
        double bestLinear = 0;
        for (uint32_t phase = 0; phase < family.count; ++phase) {
          const auto fixed = direct.fixedHypothesisPatch(family.first + phase, cell, 3);
          bestLinear = std::max(bestLinear, std::norm(fixed.map->data[1][3]));
        }
        check(bestLinear < .4 * std::norm(corrected.projection.map->data[1][3]),
          "Synthetic residual chirp no longer distinguishes linear and quadratic hypotheses");
        const auto wrong = direct.fixedHypothesisCurvaturePatch(id, cell, 3, -residualRate);
        check(std::norm(wrong.projection.map->data[1][3]) < .8 * std::norm(corrected.projection.map->data[1][3]),
          "Wrong-sign curvature diagnostic spuriously recovered the chirp");
      }
      const auto unchanged = direct.fixedHypothesisPatch(id, cell, 3);
      check(unchanged.map->data == baseline.map->data && unchanged.valid == baseline.valid,
        "Offline curvature diagnostic mutated canonical history");
      rejects([&] { direct.fixedHypothesisCurvaturePatch(id, cell, 3, NAN); });
      rejects([&] { direct.fixedHypothesisCurvaturePatch(id, cell, 3, INFINITY); });
      rejects([&] { direct.fixedHypothesisCurvaturePatch(id, cell, 3, 2. / ((depth - 1) * hop)); });
      rejects([&] { direct.fixedHypothesisCurvaturePatch(id, cell, 0, residualRate); });
      rejects([&] { direct.fixedHypothesisCurvaturePatch(id, rows * columns, 3, residualRate); });
      const blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::time_point::min()};
      rejects([&] { direct.fixedHypothesisCurvaturePatch(id, cell, 3, residualRate, &expired); });
    }
    const auto shortFamily = direct.fixedHypothesisFamily(2, cell, {0, int8_t(motion)});
    rejects([&] { direct.fixedHypothesisCurvaturePatch(shortFamily.first, cell, 3, residualRate); });
    const auto shortBase = direct.fixedHypothesisPatch(shortFamily.first, cell, 3);
    const auto shortZero = direct.fixedHypothesisCurvaturePatch(shortFamily.first, cell, 3, 0);
    check(shortBase.map->data == shortZero.projection.map->data, "Depth-two zero-curvature compatibility failed");
  }
}

// Prior-only curvature estimation and causal transport use the same fixed
// projection as the CUT and every training cell. The analytic maps below are
// generated independently from a continuous quadratic slow-time phase, with
// the declared native-DFT gauge, not from the operator's phase helpers.
void causalCurvatureContract() {
  constexpr uint32_t rows = 65, columns = 17, cutRow = 32, cutColumn = 8;
  constexpr uint64_t futureCell = cutRow * columns + cutColumn;
  constexpr uint32_t sampleRate = 260, hopSamples = 130;
  constexpr double hop = .5, tau = 6.2831853071795864769, origin = 128. / sampleRate;
  for (uint32_t depth : {2u, 4u, 8u}) for (int direction : {-1, 1})
    for (int motion : {-1, 0, 1}) for (double requestedRate : {-.125, 0., .125}) {
      const double rate = depth == 2 ? 0 : requestedRate;
      Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
      config.delayMotionBins = 0; config.dopplerMotionBins = 1; config.phaseDirection = direction;
      config.localDftPhaseOriginTwiceSamples = 256; config.delaySampleRateHz = sampleRate;
      Engine engine(config);
      const uint32_t priorRow = uint32_t(int(cutRow) - motion * int(depth + 1));
      const uint64_t priorCell = priorRow * columns + cutColumn;
      const uint64_t due = 9 + depth;
      const double endpointResidual = rate * (depth + 1) * hop;
      std::optional<Engine::FrozenHypothesis> token, zero, explicitZero;
      uint64_t id = 0, declaredTrials = 0;
      for (uint64_t sequence = 1; sequence <= due; ++sequence) {
        auto map = frame(rows, columns);
        const double age = double(due - sequence), time = -age * hop;
        for (uint32_t row = 0; row < rows; ++row) for (uint32_t column = 0; column < columns; ++column) {
          const double endpointHz = map.doppler[row] + motion * age;
          const double cycles = (endpointHz + endpointResidual) * time +
            .5 * (motion / hop + rate) * time * time - map.doppler[row] * origin;
          map.data[row][column] = std::polar(1. + .02 * column, .1 * column + direction * tau * cycles);
        }
        const Engine::SourcePilot pilot{"causal-curvature-prior-only-v1", {1, 0}};
        engine.process(map, 73, sequence, sequence * hopSamples, sampleRate, nullptr,
          sequence * hopSamples + sampleRate,
          nullptr, nullptr, nullptr, nullptr, &pilot, true);
        if (sequence == 8) {
          declaredTrials = engine.fixedHypothesisPlan().declaredTrials;
          const auto family = engine.fixedHypothesisFamily(depth, priorCell, {0, int8_t(motion)});
          const double estimated = engine.priorResidualDopplerRate(family.first, priorCell);
          check(std::abs(estimated - rate) < 2e-13,
            "Prior curvature estimator double-counted integer motion or changed its physical sign");
          if (rate == 0) check(estimated == 0, "Numerical zero curvature did not retain exact legacy operator");
          double best = -1; uint32_t evaluated = 0;
          engine.forEachFixedPhasePatch(family.first, priorCell, 3,
            [&](uint64_t index, const auto&, const auto& patch) {
              ++evaluated;
              const auto power = std::norm(patch.map->data[1][3]);
              if (power > best) { best = power; id = index; }
            }, nullptr, estimated);
          check(evaluated == family.count && evaluated == 2 * depth && id == family.first,
            "Curvature added a rate/phase trial or failed to select the prior endpoint tangent");
          token = engine.freezeFixedHypothesis(id, futureCell, estimated, priorCell);
          zero = engine.freezeFixedHypothesis(id, futureCell);
          explicitZero = engine.freezeFixedHypothesis(id, futureCell, 0, priorCell);
          check(token->dueSequence() == due && token->frozenSequence() == 8 &&
            token->frozenEndSample() == 10 * hopSamples &&
            std::abs(token->endpointDopplerHz() - endpointResidual) < 2e-12,
            "Causal token changed lineage or failed to transport its prior residual frequency");
          rejects([&] { engine.freezeFixedHypothesis(id, futureCell, NAN, priorCell); });
          rejects([&] { engine.freezeFixedHypothesis(id, futureCell, 100, priorCell); });
          if (depth == 2) rejects([&] { engine.freezeFixedHypothesis(id, futureCell, .125, priorCell); });
          else rejects([&] { engine.freezeFixedHypothesis(id, futureCell, .125); });
        }
      }
      check(bool(token) && engine.fixedHypothesisPlan().declaredTrials == declaredTrials,
        "Causal curvature changed the declared hypothesis family");
      const auto corrected = engine.causalHypothesisPatch(*token, 3);
      const auto legacy = engine.causalHypothesisPatch(*zero, 3);
      const auto zeroPatch = engine.causalHypothesisPatch(*explicitZero, 3);
      check(legacy.valid == zeroPatch.valid && legacy.map->data == zeroPatch.map->data,
        "Explicit zero-rate causal correction changed any legacy CUT/training bit");
      check(corrected.valid == legacy.valid && corrected.lineage.supportSequences() == legacy.lineage.supportSequences(),
        "Curvature changed range/Doppler sample support or fresh causal lineage");
      check(corrected.lineage.firstSamples[depth - 1] >= token->frozenEndSample(),
        "Curvature estimate leaked prior samples into its future aperture");
      // These analytic maps qualify the prior phase estimator only. They are
      // not a physical fractional-Doppler CAF; the native-IQ contract below
      // owns acceptance of the future coordinate/gauge operator.
      if (rate == 0) check(corrected.map->data == legacy.map->data,
        "Estimated zero-rate path lost bit-for-bit legacy parity");
      check(std::abs(token->residualDopplerRateHzPerSecond() - rate) < 2e-13,
        "Future evaluation changed the immutable prior rate");
      const auto repeated = engine.causalHypothesisPatch(*token, 3);
      check(repeated.map->data == corrected.map->data, "Causal curvature projection performed a future adaptive fit");
    }
}

// Physical delayed IQ -> canonical CAF -> one prior-frozen continuous path.
// The oracle correlates the actual finite IQ blocks directly, then evaluates
// their off-grid DFT. It never uses the candidate's Doppler/range/phase helpers.
void causalFractionalIqContract() {
  constexpr uint32_t rows = 33, correlation = 64, fs = rows * correlation;
  constexpr uint32_t columns = 49, cut = 24, freeze = 8;
  constexpr uint64_t originSample = 9007199254741000ULL;
  constexpr double tau = 6.2831853071795864769, carrier = 50. * fs;
  constexpr double centre = double(rows - 1) * correlation / (2. * fs);
  const auto signal = [](double n) {
    Complex value{};
    for (uint32_t tone = 0; tone < 5; ++tone)
      value += std::polar(1. / std::sqrt(5.), tau * (-.19 + .087 * tone) * n + .31 * tone * tone);
    return value;
  };
  const auto sinc = [](double x) { return x == 0 ? 1. : std::sin(tau * .5 * x) / (tau * .5 * x); };
  uint32_t wrongPhaseControls = 0, wrongSignControls = 0, integerControls = 0;
  for (uint32_t depth : {2u, 4u, 8u}) for (int sign : {-1, 1}) for (uint32_t variant : {0u, 1u}) {
    const uint32_t captureRatio = variant ? 1 : 2, hopSamples = variant ? fs : fs / 2;
    const double hop = double(hopSamples) / fs, middle = variant ? 0. : sign * 31.;
    const int motion = variant ? 0 : sign;
    const double residualRate = variant && depth > 2 ? sign * .0625 : 0.;
    const double rate = motion / hop + residualRate, offset = sign * .25 / hop;
    const int priorBin = motion ? -sign * 2 : sign * 3;
    const uint32_t freshHop = (fs + hopSamples - 1) / hopSamples;
    const uint32_t due = freeze + freshHop + depth - 1;
    const double priorTime = (freeze - 1) * hop + centre, endTime = (due - 1) * hop + centre;
    const double initial = middle + priorBin + offset - rate * priorTime;
    const auto cycles = [&](double time, double rowOffset = 0.) {
      return (initial + rowOffset) * time + .5 * rate * time * time;
    };
    const double endpoint = initial + rate * endTime;
    const int futureBin = int(std::llround(priorBin + rate * (endTime - priorTime)));
    const uint64_t priorCell = uint64_t(int(rows / 2) + priorBin) * columns + cut;
    const uint64_t futureCell = uint64_t(int(rows / 2) + futureBin) * columns + cut;
    Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
    config.delayMotionBins = 0; config.dopplerMotionBins = 1;
    config.interpolateDelay = true; config.delayDriftPerHz = -double(hopSamples) / carrier;
    config.delaySampleRateHz = fs; config.heterodyneCenterHz = middle;
    config.localDftPhaseOriginTwiceSamples = uint64_t(rows - 1) * correlation;
    Engine engine(config), owned(config); auto wrongConfig = config; wrongConfig.phaseDirection = -1; Engine wrong(wrongConfig);
    auto spatialConfig = config; spatialConfig.beamCount = 1; Engine spatial(spatialConfig);
    std::vector<uint32_t> beams(rows * columns, 1);
    blah2::integration::TemporalEvidence::Result guide;
    Ambiguity ambiguity(0, columns - 1, int(middle) - 16, int(middle) + 16, fs, fs, true);
    check(ambiguity.get_n_corr() == correlation && ambiguity.get_n_doppler_bins() == rows,
      "Frozen fractional-IQ native geometry differs");
    std::optional<Engine::FrozenHypothesis> token, ownedToken, ownedIntegerToken, wrongToken, integerToken, spatialToken;
    std::deque<std::vector<Complex>> correlations;
    std::deque<Map<Complex>> maps;
    uint64_t id = 0, trials = 0;
    for (uint32_t sequence = 1; sequence <= due; ++sequence) {
      std::deque<Complex> reference; std::vector<Complex> echo(fs); IqData surveillance(fs);
      for (uint32_t n = 0; n < fs; ++n) {
        const double sample = double(sequence - 1) * hopSamples + n, time = sample / fs;
        const double delay = cut + fs / carrier * (cycles(endTime) - cycles(time));
        reference.push_back(signal(sample));
        for (const auto& reflector : {std::pair<double, double>{0., 1.}, {-3., .3}, {3., .2}}) {
          const double position = delay + reflector.first;
          echo[n] += reflector.second * signal(sample - position) * std::polar(1., -tau * carrier * position / fs);
        }
        // A stronger, different physical trajectory enters only after the
        // frozen raw interval. Future maximization would change this oracle.
        if (time >= (freeze - 1) * hop + 1.) {
          const double otherDelay = cut + 1.2 - fs / carrier * (middle + sign * 8.125) * (time - endTime);
          echo[n] += 2.5 * signal(sample - otherDelay) * std::polar(1., -tau * carrier * otherDelay / fs);
        }
        surveillance.push_back(echo[n]);
      }
      const auto map = *ambiguity.process(reference, &surveillance);
      const uint64_t first = originSample + uint64_t(sequence - 1) * hopSamples * captureRatio;
      const auto gauge = std::polar(1., .37 * sequence);
      const Engine::SourcePilot pilot{"native-frozen-fractional-iq-v1", gauge};
      // Every route receives the same raw source phase. The declared pilot
      // corrects it back to the independent, unrotated block-IQ oracle below.
      auto channel = map;
      for (auto& values : channel.data) for (auto& value : values) value *= std::conj(gauge);
      for (auto* owner : {&engine, &wrong}) owner->process(channel, 73, sequence, first, fs * captureRatio,
        nullptr, first + uint64_t(fs) * captureRatio, nullptr, nullptr, nullptr, nullptr, &pilot, true);
      const auto mapOwner = std::make_shared<const Map<Complex>>(channel);
      owned.process(*mapOwner, 73, sequence, first, fs * captureRatio, nullptr,
        first + uint64_t(fs) * captureRatio, nullptr, nullptr, nullptr, nullptr, &pilot, true, mapOwner);
      check(blah2::integration::CoherentReductionTestAccess::ownsDirectHistory(owned,
        mapOwner.get(), std::min(sequence, config.maximumCpis)),
        "Direct causal history copied or flattened its staged owner");
      Engine::SpatialInput input{{&channel}, {}, {gauge}, 1};
      spatial.process(channel, 73, sequence, first, fs * captureRatio, &beams,
        first + uint64_t(fs) * captureRatio, nullptr, nullptr, &input, &guide, &pilot, true);
      if (sequence == freeze) {
        const uint32_t phase = sign > 0 ? depth + depth / 2 : depth + 1 - depth / 2;
        id = engine.fixedHypothesisIndex({depth, 0, phase, {0, int8_t(motion)}});
        token = engine.freezeFixedHypothesis(id, futureCell, residualRate, priorCell);
        ownedToken = owned.freezeFixedHypothesis(id, futureCell, residualRate, priorCell);
        wrongToken = wrong.freezeFixedHypothesis(id, futureCell, residualRate, priorCell);
        spatialToken = spatial.freezeFixedHypothesis(id, futureCell, residualRate, priorCell);
        const auto integerId = engine.fixedHypothesisIndex({depth, 0, 0, {0, int8_t(motion)}});
        integerToken = engine.freezeFixedHypothesis(integerId, futureCell);
        ownedIntegerToken = owned.freezeFixedHypothesis(integerId, futureCell);
        trials = engine.fixedHypothesisPlan().declaredTrials;
        check(token->dueSequence() == due && std::abs(token->endpointDopplerHz() - endpoint) < 1e-12,
          "Frozen frequency did not transport a zero/nonzero-curvature prior tangent");
      }
      if (sequence > due - depth) {
        maps.push_back(map); correlations.emplace_back(rows * columns);
        auto& direct = correlations.back();
        for (uint32_t block = 0; block < rows; ++block) for (uint32_t delay = 0; delay < columns; ++delay)
          for (uint32_t n = delay; n < correlation; ++n) {
            const uint32_t at = block * correlation + n;
            direct[uint64_t(block) * columns + delay] += echo[at] * std::conj(reference[at - delay]) *
              std::polar(1., -tau * middle * (at - delay) / fs);
          }
      }
    }
    check(token && engine.fixedHypothesisPlan().declaredTrials == trials,
      "Continuous trajectory added an uncharged hypothesis");
    const auto projected = engine.causalHypothesisPatch(*token, 3);
    const auto ownedProjected = owned.causalHypothesisPatch(*ownedToken, 3);
    check(owned.fixedHypothesisPlan().declaredTrials == trials &&
      ownedProjected.valid == projected.valid && ownedProjected.map->data == projected.map->data &&
      ownedProjected.map->delay == projected.map->delay && ownedProjected.map->doppler == projected.map->doppler &&
      ownedProjected.lineage.firstSamples == projected.lineage.firstSamples &&
      ownedProjected.lineage.endSamples == projected.lineage.endSamples &&
      ownedProjected.lineage.supportSequences() == projected.lineage.supportSequences(),
      "Owned fractional range/Doppler history changed FP64 samples, trials or source lineage");
    check(std::abs(projected.map->doppler[1] - endpoint) < 1e-12 &&
      std::abs(middle + double(token->cell() / columns) - rows / 2 - endpoint) <= .5 + 1e-12,
      "Frozen physical endpoint identity, native anchor and published Doppler differ");
    const auto spatialProjected = spatial.causalHypothesisPatch(*spatialToken, 3);
    const auto wrongSign = wrong.causalHypothesisPatch(*wrongToken, 3);
    const auto integer = engine.causalHypothesisPatch(*integerToken, 3);
    const auto ownedInteger = owned.causalHypothesisPatch(*ownedIntegerToken, 3);
    check(ownedInteger.valid == integer.valid && ownedInteger.map->data == integer.map->data,
      "Owned integer-Doppler/fractional-range projection changed FP64 samples");
    const auto baseline = engine.fixedHypothesisPatch(engine.fixedHypothesisIndex({depth, 0, 0,
      {0, int8_t(motion)}}), futureCell, 3);
    check(integer.valid == baseline.valid && integer.map->data == baseline.map->data,
      "Exactly unchanged integer trajectory lost bit-for-bit parity"); ++integerControls;
    Complex wrongPhase{};
    for (uint32_t row = 0; row < 3; ++row) for (uint32_t column = 0; column < 7; ++column) {
      if (row != 1 && column != 3) continue;
      const double rowOffset = int(row) - 1, outputColumn = cut + int(column) - 3;
      Complex expected{};
      for (uint32_t age = 0; age < depth; ++age) {
        const double time = endTime - age * hop, hz = initial + rate * time + rowOffset;
        const double integral = cycles(endTime, rowOffset) - cycles(time, rowOffset);
        const double position = outputColumn + fs / carrier * integral;
        const int whole = int(std::floor(position));
        std::array<double, 16> weights{}; double normalization = 0;
        for (uint32_t tap = 0; tap < weights.size(); ++tap) {
          const double distance = position - (whole - 7 + int(tap));
          weights[tap] = sinc(distance) * sinc(distance / 8.); normalization += weights[tap];
        }
        const auto& direct = correlations[depth - 1 - age];
        const auto range = [&](const auto& values, uint32_t at) {
          if (position == std::round(position)) return values[uint64_t(at) * columns + uint32_t(position)];
          Complex result{};
          for (uint32_t tap = 0; tap < weights.size(); ++tap) {
            const int source = whole - 7 + int(tap);
            check(source >= 0 && source < int(columns), "Physical-IQ oracle lost its range halo");
            result += values[uint64_t(at) * columns + uint32_t(source)] * (weights[tap] / normalization) *
              std::polar(1., -tau * middle * (source - position) / fs);
          }
          return result;
        };
        Complex value{};
        for (uint32_t block = 0; block < rows; ++block)
          value += range(direct, block) * std::polar(1., -tau * (hz - middle) * block * correlation / fs);
        const auto rotation = std::polar(1., tau * (integral + (hz - endpoint - rowOffset) * centre) -
          tau * middle * (position - outputColumn) / fs);
        expected += value * rotation;
        if (row == 1 && column == 3) {
          std::vector<Complex> flat;
          for (const auto& cells : maps[depth - 1 - age].data) flat.insert(flat.end(), cells.begin(), cells.end());
          Complex wrongValue{};
          for (uint32_t source = 0; source < rows; ++source) {
            const double distance = middle + int(source) - int(rows / 2) - hz;
            const double kernel = std::abs(distance) < 1e-13 ? 1. :
              std::sin(tau * .5 * distance) / (rows * std::sin(tau * .5 * distance / rows));
            wrongValue += range(flat, source) * kernel;
          }
          wrongPhase += wrongValue * rotation / std::sqrt(double(depth));
        }
      }
      expected /= std::sqrt(double(depth));
      check(projected.valid[row * 7 + column] && std::abs(projected.map->data[row][column] - expected) <
        2e-9 * std::max(1., std::abs(expected)),
        "Native physical IQ differs from frozen continuous CUT/training correlation oracle");
      check(spatialProjected.valid[row * 7 + column] &&
        std::abs(spatialProjected.map->data[row][column] - expected) < 2e-9 * std::max(1., std::abs(expected)),
        "Frozen continuous spatial coefficients or common source-pilot gauge changed");
    }
    const Complex actual = projected.map->data[1][3];
    const auto energy = blah2::integration::CoherentReductionTestAccess::causalDopplerEnergy(engine, id, *token);
    for (uint32_t age = 0; age < depth; ++age)
      check(std::abs(energy[age] - 1) < 2e-12, "Finite-DFT interpolation changed independent-row white-noise gain");
    check(engine.causalProjectionWorkBound(depth, 3) == uint64_t(depth) * 8133,
      "Frozen projection omitted native rows, source strips, channels or interpolation work");
    wrongPhaseControls += std::abs(actual - wrongPhase) > .01 * std::max(1., std::abs(actual));
    wrongSignControls += std::abs(actual - wrongSign.map->data[1][3]) > .01 * std::max(1., std::abs(actual));
    check(projected.lineage.firstSamples[depth - 1] >= token->frozenEndSample() &&
      engine.causalHypothesisPatch(*token, 3).map->data == projected.map->data,
      "Future projection overlapped prior IQ or adapted its frozen parameters");
    const blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::time_point::min()};
    rejects([&] { engine.causalHypothesisPatch(*token, 3, &expired); });
    engine.reset(); rejects([&] { engine.causalHypothesisPatch(*token, 3); });
  }
  check(integerControls == 12 && wrongPhaseControls >= 10 && wrongSignControls >= 10,
    "Physical-IQ fractional controls do not distinguish missing DFT phase or wrong compensation sign");
  std::cout << "causal_fractional_iq depths=2,4,8 direct_block_oracle=1 integer_parity=" << integerControls
    << " owned_bit_exact=1 wrong_dft_phase_controls=" << wrongPhaseControls << " wrong_sign_controls=" << wrongSignControls << '\n';
}

void causalDirectOwnershipContract() {
  Engine::Config config; config.maximumCpis = 8; config.minimumCoherence = 0;
  config.delayMotionBins = config.dopplerMotionBins = 0;
  config.interpolateDelay = true; config.delayDriftPerHz = -.125;
  Engine owned(config), copied(config);
  std::weak_ptr<const Map<Complex>> firstOwner, lastOwner;
  for (uint64_t sequence = 1; sequence <= 10; ++sequence) {
    const auto owner = std::make_shared<const Map<Complex>>(frame(5, 33, sequence));
    const Engine::SourcePilot pilot{"owned-direct-source-v1", std::polar(1., .37 * sequence)};
    if (sequence == 1) firstOwner = owner;
    if (sequence == 10) lastOwner = owner;
    auto different = std::make_shared<const Map<Complex>>(*owner);
    rejects([&] { owned.process(*owner, 91, sequence, sequence * 100, 100, nullptr,
      sequence * 100 + 100, nullptr, nullptr, nullptr, nullptr, &pilot, true, different); });
    auto invalid = std::make_shared<Map<Complex>>(*owner);
    invalid->data.back().back() = {std::numeric_limits<double>::quiet_NaN(), 0};
    rejects([&] { owned.process(*invalid, 91, sequence, sequence * 100, 100, nullptr,
      sequence * 100 + 100, nullptr, nullptr, nullptr, nullptr, &pilot, true, invalid); });
    const auto a = owned.process(*owner, 91, sequence, sequence * 100, 100, nullptr,
      sequence * 100 + 100, nullptr, nullptr, nullptr, nullptr, &pilot, true, owner);
    const auto b = copied.process(*owner, 91, sequence, sequence * 100, 100, nullptr,
      sequence * 100 + 100, nullptr, nullptr, nullptr, nullptr, &pilot, true);
    check(blah2::integration::CoherentReductionTestAccess::ownsDirectHistory(owned, owner.get(),
      uint32_t(std::min(sequence, uint64_t(config.maximumCpis)))), "Direct native owner lifetime differs");
    for (uint32_t bank = 0; bank < a.size(); ++bank)
      check(a[bank].ready == b[bank].ready && a[bank].firstSamples == b[bank].firstSamples &&
        a[bank].window.supportSequences() == b[bank].window.supportSequences(),
        "Direct native owner changed causal warmup/lineage");
    if (sequence <= 8) check(!firstOwner.expired(), "Direct native owner expired before bounded history eviction");
    else check(firstOwner.expired(), "Direct native owner survived bounded history eviction");
  }
  // The same owner may subsequently serve dense offline readout. Its earlier
  // staged frames must still match the contiguous-copy oracle in every cell.
  const auto map = frame(5, 33, 11);
  const Engine::SourcePilot pilot{"owned-direct-source-v1", std::polar(1., .37 * 11)};
  equal(owned.process(map, 91, 11, 1100, 100, nullptr, 1200, nullptr, nullptr, nullptr, nullptr, &pilot),
    copied.process(map, 91, 11, 1100, 100, nullptr, 1200, nullptr, nullptr, nullptr, nullptr, &pilot));
  owned.reset();
  check(lastOwner.expired(), "Direct native owner survived history reset");
  std::cout << "causal_direct_ownership depth=8 flatten_allocations=0 eviction=1 reset=1 dense_readout_parity=1\n";
}

void causalFractionalAdmissionContract() {
  using Access = blah2::integration::CoherentReductionTestAccess;
  {
    // Recorded native geometry: preview support is independent of row count,
    // while actual projection still prepares and charges every DFT coefficient.
    Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
    config.delayMotionBins = config.dopplerMotionBins = 0;
    config.interpolateDelay = true; config.delayDriftPerHz = -.01;
    config.delaySampleRateHz = 2400000; config.localDftPhaseOriginTwiceSamples = 600 * 1996;
    Engine engine(config); auto map = frame(601, 65);
    for (auto& hz : map.doppler) hz *= 2400000. / (601 * 1996);
    const Engine::SourcePilot pilot{"bounded-freeze-preview-v1", {1, 0}};
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      engine.process(map, 73, sequence, sequence * 1200000, 2400000, nullptr,
        sequence * 1200000 + 601 * 1996, nullptr, nullptr, nullptr, nullptr, &pilot, true);
    const uint64_t cell = 310 * 65 + 32;
    const auto id = engine.fixedHypothesisIndex({8, 0, 9, {0, 0}});
    const auto token = engine.freezeFixedHypothesis(id, cell, .01, cell);
    check(Access::freezePreviewCoefficients(engine, id, token) == 601 * 8,
      "Fractional freeze did not preserve all native-DFT coefficients for due projection");
    check(engine.causalFreezePreviewWorkBound(8) == 8 * (128 + 8 * 16) &&
      engine.fixedHypothesisPlan().axisValidationWork == 32 * 601 + 4 * 65,
      "Freeze geometry preparation or immutable axis validation lost its work charge");
    check(engine.causalProjectionWorkBound(token, 3) == engine.causalProjectionWorkBound(8, 3) &&
      engine.causalProjectionWorkBound(token, 3) > 100 * engine.causalFreezePreviewWorkBound(8),
      "Cheap preview silently discounted the complete due-projection work");
    engine.reset();
    map.doppler[3] += .01;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      engine.process(map, 74, sequence, sequence * 1200000, 2400000, nullptr,
        sequence * 1200000 + 601 * 1996, nullptr, nullptr, nullptr, nullptr, &pilot, true);
    rejects([&] { engine.freezeFixedHypothesis(id, cell, .01, cell); });
  }
  // Existing integer-row operators do not need an invertible native DFT.
  // Cover a single row, an incomplete/nonuniform odd axis, and an even axis,
  // including fractional range migration and all supported history depths.
  for (uint32_t rows : {1u, 17u, 36u}) for (uint32_t depth : {2u, 4u, 8u}) {
    Engine::Config config; config.minimumCoherence = 0; config.interpolateDelay = true;
    config.delayDriftPerHz = -.01; config.delayMotionBins = 0; config.dopplerMotionBins = rows == 1 ? 0 : 1;
    config.localDftPhaseOriginTwiceSamples = rows == 17 ? 10 : 0;
    Engine engine(config); auto map = frame(rows, 49);
    if (rows == 17) map.doppler[3] += .01;
    const Engine::SourcePilot pilot{"integer-native-geometry-independent-v1", {1, 0}};
    const uint64_t cell = uint64_t(rows / 2) * 49 + 24;
    std::optional<Engine::FrozenHypothesis> token;
    uint64_t id = 0;
    for (uint64_t sequence = 1; sequence <= 8 + depth; ++sequence) {
      engine.process(map, 73, sequence, sequence * 100, 100, nullptr, (sequence + 1) * 100,
        nullptr, nullptr, nullptr, nullptr, &pilot, true);
      if (sequence == 8) {
        id = engine.fixedHypothesisIndex({depth, 0, 0, {0, int8_t(rows == 1 ? 0 : 1)}});
        token = engine.freezeFixedHypothesis(id, cell);
      }
    }
    const auto actual = engine.causalHypothesisPatch(*token, 3);
    const auto expected = engine.fixedHypothesisPatch(id, cell, 3);
    check(actual.valid == expected.valid && actual.map->data == expected.map->data,
      "Integer causal path lost bit-exact parity on a non-native DFT axis");
    check(engine.causalProjectionWorkBound(*token, 3) == uint64_t(depth) * 564,
      "Integer causal path was charged for an unused finite DFT");
  }
  // A nonzero frozen frequency can land exactly on another stored row. That
  // is still an integer read: compare it with that row's canonical operator.
  {
    Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
    config.delayMotionBins = config.dopplerMotionBins = 0;
    Engine engine(config); auto map = frame(36, 49);
    for (auto& hz : map.doppler) hz *= .25;
    const Engine::SourcePilot pilot{"integer-frequency-translation-v1", {1, 0}};
    const uint64_t cell = 18 * 49 + 24;
    std::optional<Engine::FrozenHypothesis> token;
    for (uint64_t sequence = 1; sequence <= 4; ++sequence) {
      engine.process(map, 73, sequence, sequence * 100, 100, nullptr, (sequence + 1) * 100,
        nullptr, nullptr, nullptr, nullptr, &pilot, true);
      if (sequence == 2)
        token = engine.freezeFixedHypothesis(engine.fixedHypothesisIndex({2, 0, 3, {0, 0}}), cell);
    }
    const auto actual = engine.causalHypothesisPatch(*token, 3);
    const auto expected = engine.fixedHypothesisPatch(engine.fixedHypothesisIndex({2, 0, 0, {0, 0}}), cell + 49, 3);
    check(actual.valid == expected.valid && actual.map->data == expected.map->data,
      "Exact integer frequency translation incorrectly required a complete DFT");
    check(engine.causalProjectionWorkBound(*token, 3) == 858,
      "Exact integer frequency translation was charged for an unused finite DFT");
  }
  check(Access::causalWork(33, 49, 0, 3) == 65064 &&
    Access::causalWork(1023, 511, 8, 254) > (uint64_t(1) << 24) &&
    Access::causalWork(33, 49, 2, 3) > Access::causalWork(33, 49, 1, 3),
    "Finite-DFT admission did not charge native geometry or spatial work");
  check(Access::excessiveCausalWorkRefused(), "Finite-DFT work ceiling did not refuse before source sampling");
  check(Access::causalWork(1201, 1261, 1, 14) < (uint64_t(1) << 24),
    "Wide native Doppler span should fit finite-DFT causal projection work");
  rejects([&] { Access::causalWork(65536, 511, 1, 3); });
  rejects([&] { Access::causalWork(33, 49, 0, 255); });
  for (uint32_t fault = 0; fault < 5; ++fault) {
    Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
    config.delayMotionBins = config.dopplerMotionBins = 0;
    config.delaySampleRateHz = 2112; config.localDftPhaseOriginTwiceSamples = fault == 0 ? 0 : 2048;
    if (fault == 4) config.delayDriftPerHz = -.01; // A rounded range walk cannot claim a continuous trajectory.
    Engine engine(config); auto map = frame(fault == 2 ? 31 : fault == 3 ? 32 : 33, 49);
    if (fault == 1) map.doppler[3] += .01;
    const Engine::SourcePilot pilot{"native-axis-refusal-v1", {1, 0}};
    for (uint64_t sequence = 1; sequence <= 2; ++sequence)
      engine.process(map, 73, sequence, sequence * 2112, 2112, nullptr, (sequence + 1) * 2112,
        nullptr, nullptr, nullptr, nullptr, &pilot, true);
    const auto id = engine.fixedHypothesisIndex({2, 0, 3, {0, 0}});
    rejects([&] { engine.freezeFixedHypothesis(id, uint64_t(map.rows() / 2) * 49 + 24); });
  }
  Engine::Config config; config.minimumCoherence = 0; config.refineDopplerPhase = true;
  config.delayMotionBins = config.dopplerMotionBins = 0; config.interpolateDelay = true;
  config.delayDriftPerHz = -.01; config.delaySampleRateHz = 2112; config.localDftPhaseOriginTwiceSamples = 2048;
  Engine engine(config); const auto map = frame(33, 49);
  const Engine::SourcePilot pilot{"native-support-refusal-v1", {1, 0}};
  for (uint64_t sequence = 1; sequence <= 2; ++sequence)
    engine.process(map, 73, sequence, sequence * 2112, 2112, nullptr, (sequence + 1) * 2112,
      nullptr, nullptr, nullptr, nullptr, &pilot, true);
  const auto positive = engine.fixedHypothesisIndex({2, 0, 3, {0, 0}});
  const auto negative = engine.fixedHypothesisIndex({2, 0, 2, {0, 0}});
  rejects([&] { engine.freezeFixedHypothesis(positive, 32 * 49 + 24); });
  rejects([&] { engine.freezeFixedHypothesis(negative, 24); });
  rejects([&] { engine.freezeFixedHypothesis(positive, 16 * 49); });
  const auto valid = engine.freezeFixedHypothesis(positive, 16 * 49 + 24);
  rejects([&] { engine.causalHypothesisPatch(valid, 3); }); // Not due; no future search.
}

// A local Doppler DFT reports phase at its first range block even though its
// row frequency describes the aperture centre.  Verify the exact DFT phase,
// then verify that the producer-bound centre offset restores a common gauge
// for every 2/4/8 row-walking path without consuming a residual-frequency bin.
void localDftPhaseOriginContract() {
  using Access = blah2::integration::CoherentReductionTestAccess;
  constexpr uint32_t rows = 33, columns = 17, correlation = 64;
  constexpr uint32_t sampleRate = rows * correlation, delay = 8, pulse = 16;
  constexpr uint64_t firstSample = 9007199254741000ULL;
  constexpr double tau = 6.2831853071795864769;
  const auto close = [](Complex a, Complex b) {
    return std::abs(a - b) < 2e-10 * std::max({1., std::abs(a), std::abs(b)});
  };
  // Continuous quadratic slow-time phase, sampled by actual delayed IQ
  // pulses. No corrected CAF phases or private phase helpers seed this oracle.
  for (bool refine : {false, true}) for (int motion : {-1, 0, 1}) for (uint32_t ratio : {1u, 2u}) {
    Ambiguity ambiguity(0, columns - 1, -16, 16, sampleRate, sampleRate, true);
    check(ambiguity.get_n_corr() == correlation && ambiguity.get_n_doppler_bins() == rows,
      "Local DFT IQ regression geometry differs");
    Engine::Config config; config.minimumCoherence = 0; config.delayMotionBins = 0;
    config.dopplerMotionBins = 1; config.delaySampleRateHz = sampleRate;
    config.refineDopplerPhase = refine;
    config.localDftPhaseOriginTwiceSamples = uint64_t(rows - 1) * correlation;
    auto rawConfig = config; rawConfig.localDftPhaseOriginTwiceSamples = 0;
    auto spatialConfig = config; spatialConfig.beamCount = 1;
    auto directBackend = std::make_shared<Scalar>(), spatialBackend = std::make_shared<Scalar>();
    Engine direct(config), raw(rawConfig), accelerated(config, directBackend);
    Engine spatial(spatialConfig), spatialAccelerated(spatialConfig, spatialBackend);
    std::array<Engine::Bank, 3> banks, acceleratedBanks, spatialBanks, spatialAcceleratedBanks;
    std::vector<uint32_t> beams(rows * columns, 1);
    blah2::integration::TemporalEvidence::Result guide;
    for (auto& bank : guide.banks) {
      bank.ready = true; bank.motion.assign(rows * columns, {0, int8_t(motion)});
      bank.validCells.assign(rows * columns, 1);
    }
    const double centre = (double(rows - 1) * correlation / 2. + pulse + delay) / sampleRate;
    const double initialHz = motion ? -3. * motion - motion * centre : 3.;
    const uint32_t newestRow = uint32_t(int(rows / 2) + (motion ? 4 * motion : 3));
    const uint64_t cell = uint64_t(newestRow) * columns + delay;
    Complex newest{};
    for (uint32_t cpi = 0; cpi < 8; ++cpi) {
      std::deque<Complex> reference(sampleRate);
      IqData surveillance(sampleRate);
      for (uint32_t n = 0; n < sampleRate; ++n) {
        reference[n] = n % correlation == pulse ? Complex{1, 0} : Complex{};
        const uint32_t within = n % correlation;
        const double amplitude = within == pulse + delay ? 1. :
          within == pulse + 4 ? .3 : within == pulse + 12 ? .2 : 0.;
        const double time = cpi + double(n - within + pulse + delay) / sampleRate;
        surveillance.push_back(std::polar(amplitude,
          tau * (initialHz * time + .5 * motion * time * time)));
      }
      const auto& map = *ambiguity.process(reference, &surveillance);
      newest = map.data[newestRow][delay];
      const uint64_t first = firstSample + uint64_t(cpi) * sampleRate * ratio;
      const uint64_t end = first + sampleRate * ratio;
      banks = direct.process(map, 91, cpi + 1, first, sampleRate * ratio, nullptr, end);
      raw.process(map, 91, cpi + 1, first, sampleRate * ratio, nullptr, end);
      acceleratedBanks = accelerated.process(map, 91, cpi + 1, first, sampleRate * ratio, nullptr, end);
      Engine::SpatialInput input{{&map}, {}, {{1, 0}}, 1};
      spatialBanks = spatial.process(map, 91, cpi + 1, first, sampleRate * ratio,
        &beams, end, nullptr, nullptr, &input, &guide);
      spatialAcceleratedBanks = Access::spatialGpu(spatialAccelerated, map, 91, cpi + 1,
        first, sampleRate * ratio, &beams, end, &input, &guide);
    }
    for (uint32_t index = 0; index < banks.size(); ++index) {
      const uint32_t depth = 2u << index;
      const Complex expected = std::sqrt(double(depth)) * newest;
      for (const auto* bank : {&banks[index], &acceleratedBanks[index],
          &spatialBanks[index], &spatialAcceleratedBanks[index]}) {
        check(bank->ready && bank->valid[cell] && bank->coherence[cell] > 1 - 1e-12 &&
          bank->motion[cell].doppler == motion && bank->motion[cell].delay == 0 &&
          bank->phaseTrial[cell] == 0 && close(bank->map->data[newestRow][delay], expected),
          "Canonical IQ local-DFT phase lost 2/4/8 gain, physical residual, motion, or newest CAF gauge");
        check(bank->firstSamples[depth - 1] == firstSample + uint64_t(8 - depth) * sampleRate * ratio,
          "Local DFT correction changed exact capture sample lineage");
      }
      for (auto* engine : {&direct, &spatial}) {
        const auto family = engine->fixedHypothesisFamily(depth, cell, {0, int8_t(motion)});
        const auto fixed = engine->fixedHypothesisMap(family.first);
        check(fixed.valid[cell] && close(fixed.map->data[newestRow][delay], expected),
          "Fixed CFAR projection differs from physical IQ coherent gain");
        const auto& bank = engine == &direct ? banks[index] : spatialBanks[index];
        const auto training = engine->matchedPowerTraining(bank, {cell}, 1, 3);
        const double expectedTraining = .13 * std::norm(expected);
        check(training.available && training.cells[0].count == 6 &&
          std::abs(training.cells[0].sum - expectedTraining) < 2e-10 * std::max(1., expectedTraining),
          "Matched CFAR training lost the same local DFT phase correction as its CUT");
      }
      const auto rawFamily = raw.fixedHypothesisFamily(depth, cell, {0, int8_t(motion)});
      const auto uncorrected = raw.fixedHypothesisMap(rawFamily.first);
      const auto corrected = direct.fixedHypothesisMap(rawFamily.first);
      check(motion ? std::norm(uncorrected.map->data[newestRow][delay]) < .01 * std::norm(expected) :
        uncorrected.map->data[newestRow][delay] == corrected.map->data[newestRow][delay],
        "IQ regression did not distinguish missing correction from unchanged constant-row behavior");
      check(acceleratedBanks[index].gpuReductionExecuted && spatialAcceleratedBanks[index].gpuReductionExecuted,
        "Local DFT regression bypassed prepared GPU reduction requests");
    }
  }
}

// Independent scalar Lanczos/range-gauge oracle: deliberately does not call
// RangeMigrationReplay or any coherent path-preparation routine.
bool fractionalOracleSample(const std::vector<Complex>& row, double coordinate,
    double center, double rate, int minimumColumn, Complex& result) {
  result = {};
  if (coordinate < minimumColumn) return false;
  if (coordinate == std::round(coordinate)) {
    if (coordinate < minimumColumn || coordinate >= row.size()) return false;
    result = row[size_t(coordinate)]; return true;
  }
  const int first = int(std::floor(coordinate)) - 7;
  // The centre belongs to the source domain; the interpolation halo only
  // requires stored post-clutter samples, including those below that domain.
  if (first < 0 || first + 15 >= int(row.size())) return false;
  const auto sinc = [](double x) { return x == 0 ? 1. : std::sin(std::acos(-1.) * x) / (std::acos(-1.) * x); };
  double sum = 0;
  for (int tap = 0; tap < 16; ++tap) {
    const double distance = coordinate - first - tap;
    const double weight = sinc(distance) * sinc(distance / 8.);
    sum += weight;
    result += row[size_t(first + tap)] * weight *
      std::polar(1., -2 * std::acos(-1.) * center * (first + tap - coordinate) / rate);
  }
  result /= sum; return true;
}
void fractionalProjectionContract() {
  constexpr uint32_t rows = 7, columns = 65, count = rows * columns;
  constexpr double tau = 6.2831853071795864769, rate = 100, hop = .1;
  const auto close = [](Complex a, Complex b) { return std::abs(a - b) <= 2e-11 * std::max({1., std::abs(a), std::abs(b)}); };
  for (int direction : {-1, 1}) {
    Engine::Config config; config.delayMotionBins = config.dopplerMotionBins = 1;
    config.minimumCoherence = 0; config.interpolateDelay = true; config.refineDopplerPhase = true;
    config.delayDriftPerHz = -.3; config.heterodyneCenterHz = 17; config.phaseDirection = direction;
    config.localDftPhaseOriginTwiceSamples = 37;
    config.sourceDomain = {true, 2, 0};
    Engine direct(config); auto spatialConfig = config; spatialConfig.beamCount = 1;
    Engine spatial(spatialConfig); auto backend = std::make_shared<Scalar>();
    Engine accelerated(spatialConfig, backend);
    std::vector<Map<Complex>> projected;
    std::array<Engine::Bank, 3> directBanks, spatialBanks, acceleratedBanks;
    blah2::integration::TemporalEvidence::Result guide;
    for (auto& bank : guide.banks) {
      bank.ready = true; bank.motion.assign(count, {0, 0}); bank.validCells.assign(count, 1);
    }
    std::vector<uint32_t> beams(count, 1);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto a = frame(rows, columns, sequence), b = frame(rows, columns, 3 * sequence), combined = a;
      const Complex wa = std::polar(.8, .31 * sequence), wb = std::polar(.6, -.27 * sequence);
      // Age-varying physical projection/pilot gauge must not be replaced by
      // the newest CPI's weights, nor be applied twice during interpolation.
      for (uint32_t r = 0; r < rows; ++r) for (uint32_t c = 0; c < columns; ++c) {
        const auto ramp = std::polar(1., tau * config.heterodyneCenterHz * c / rate);
        a.data[r][c] *= ramp; b.data[r][c] *= ramp;
        combined.data[r][c] = wa * a.data[r][c] + wb * b.data[r][c];
      }
      projected.push_back(combined);
      directBanks = direct.process(combined, 91, sequence, sequence * 10, 100, nullptr, sequence * 10 + 10);
      Engine::SpatialInput input{{&a, &b}, {}, {wa, wb}, 1};
      spatialBanks = spatial.process(combined, 91, sequence, sequence * 10, 100, &beams,
        sequence * 10 + 10, nullptr, nullptr, &input, &guide);
      acceleratedBanks = blah2::integration::CoherentReductionTestAccess::spatialGpu(accelerated,
        combined, 91, sequence, sequence * 10, 100, &beams, sequence * 10 + 10, &input, &guide);
      equal(spatialBanks, acceleratedBanks);
    }
    check(!direct.fixedHypothesisPlan().refusal && !spatial.fixedHypothesisPlan().refusal,
      "Fractional fixed projection refused bounded raw channel histories");
    check(std::string(directBanks[2].searchPolicy) == "direct-full-motion-bank-v1" &&
      std::string(spatialBanks[2].searchPolicy) == "spatial-fixed-beam-nc-motion-guide-v1",
      "Direct exhaustive and spatial guided searches were mislabeled as equivalent");
    const auto expected = [&](const Engine::FixedHypothesis& h, uint32_t r, int c, Complex& output) {
      Complex sum{};
      for (uint32_t age = 0; age < h.depth; ++age) {
        const int oldRow = int(r) - h.motion.doppler * int(age);
        if (oldRow < 0 || oldRow >= int(rows)) return false;
        const double newestHz = double(r) - rows / 2, oldHz = double(oldRow) - rows / 2;
        const double shift = -h.motion.delay * int(age) - config.delayDriftPerHz * .5 * (newestHz + oldHz) * age;
        Complex sample;
        if (!fractionalOracleSample(projected[7 - age].data[size_t(oldRow)], c + shift,
            config.heterodyneCenterHz, rate, 2, sample)) return false;
        const int phaseIndex = !h.phase ? 0 : h.phase <= h.depth ? int(h.phase) - int(h.depth) - 1 : int(h.phase) - int(h.depth);
        const double cycles = .5 * (newestHz + oldHz) * age * hop + double(phaseIndex) * age / (2 * h.depth) +
          (oldHz - newestHz) * 37. / (2 * rate);
        sum += sample * std::polar(1., direction * tau * cycles - tau * config.heterodyneCenterHz * shift / rate);
      }
      output = sum / std::sqrt(double(h.depth)); return true;
    };
    for (uint64_t id = 0; id < direct.fixedHypothesisPlan().readyTrials; ++id) {
      const auto h = direct.fixedHypothesisAt(id);
      if (h.phase != 0 && h.phase != h.depth + 1) continue;
      const auto d = direct.fixedHypothesisMap(id), s = spatial.fixedHypothesisMap(id);
      check(d.valid == s.valid, "Direct/spatial fractional geometric support differs");
      for (uint32_t r : {1u, 3u, 5u}) for (int c : {0, 8, 16, 32, 48, 56, 64}) {
        Complex oracle; const bool valid = expected(h, r, c, oracle);
        check(bool(d.valid[r * columns + c]) == valid, "Fractional support differs from scalar geometry");
        if (valid) check(close(d.map->data[r][c], oracle) && close(s.map->data[r][c], oracle),
          "Fractional direct/spatial motion, age gauge, or phase sign differs from independent oracle");
      }
    }
    for (size_t index = 0; index < spatialBanks.size(); ++index) {
      const auto& bank = spatialBanks[index]; const uint32_t cell = columns + 32;
      const auto& directBank = directBanks[index]; Complex directOracle;
      check(directBank.valid[cell] && expected({directBank.depth, 0, directBank.phaseTrial[cell], directBank.motion[cell]},
        1, 32, directOracle) && close(directBank.map->data[1][32], directOracle),
        "Fractional direct row reuse disagrees with scalar source coordinates");
      Engine::FixedHypothesis winner{bank.depth, 1, bank.phaseTrial[cell], {0, 0}};
      Complex oracle; check(expected(winner, 1, 32, oracle) && bank.valid[cell] && close(bank.map->data[1][32], oracle),
        "Fractional guided projection is not the fixed-hypothesis owner");
      double best = -1;
      for (uint32_t phase = 0; phase < bank.phaseTrials; ++phase) {
        winner.phase = phase; expected(winner, 1, 32, oracle); best = std::max(best, std::norm(oracle));
      }
      check(std::abs(best - std::norm(bank.map->data[1][32])) < 1e-10,
        "Fractional guided reducer did not retain the actual phase winner");
      winner.phase = bank.phaseTrial[cell];
      const auto training = spatial.matchedPowerTraining(bank, {cell}, 1, 3);
      double sum = 0;
      for (int neighbor : {28, 29, 30, 34, 35, 36}) {
        check(expected(winner, 1, neighbor, oracle), "Scalar training fixture lost support"); sum += std::norm(oracle);
      }
      check(training.available && training.cells[0].count == 6 && std::abs(training.cells[0].sum - sum) < 1e-9,
        "Fractional CFAR training did not reuse CUT motion/beam/phase/interpolation");
      check(bank.lineageAt(cell).supportSequences().size() == bank.depth &&
        bank.lineageAt(cell).firstSamples[bank.depth - 1] == (9 - bank.depth) * 10,
        "Fractional projection changed aperture lineage");
    }
    rejects([&] { auto f = frame(rows, columns); direct.process(f, 91, 10, 100, 100); });
    // Selected-beam maps have no channel samples for a fractional projection.
    Engine selectedOnly(spatialConfig); auto f = frame(rows, columns);
    rejects([&] { selectedOnly.process(f, 92, 1, 10, 100, &beams); });
    check(backend->calls == 13 && acceleratedBanks[2].gpuReductionExecuted,
      "Fractional spatial capability bypassed the qualified reduction contract");
  }
  // An exact integer physical walk must be the integer method, including edges.
  Engine::Config integer; integer.maximumCpis = 2; integer.delayMotionBins = integer.dopplerMotionBins = 0;
  integer.minimumCoherence = 0; integer.delayDriftPerHz = -1; integer.heterodyneCenterHz = 11;
  auto fraction = integer; fraction.interpolateDelay = true;
  Engine old(integer), exact(fraction);
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    const auto f = frame(3, 33, sequence);
    const auto a = old.process(f, 92, sequence, sequence * 10, 100);
    const auto b = exact.process(f, 92, sequence, sequence * 10, 100); equal(a, b);
  }
  fraction.beamCount = 1;
  Engine bounded(fraction);
  rejects([&] { bounded.executionAdmission(1024, 4096, 0, 8, 1); });
  fraction.maximumCpis = 8; fraction.delayMotionBins = 2; fraction.dopplerMotionBins = 4;
  fraction.refineDopplerPhase = true; Engine workBound(fraction);
  rejects([&] { workBound.executionAdmission(601, 511, 0, 5, 2); });
  Engine::Config phase; phase.delayMotionBins = phase.dopplerMotionBins = 0;
  phase.minimumCoherence = 0; phase.interpolateDelay = true; phase.delayDriftPerHz = -.4;
  phase.heterodyneCenterHz = 19;
  Engine correct(phase); phase.phaseDirection = -1; Engine opposite(phase);
  std::array<Engine::Bank, 3> aligned, wrong;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto f = frame(1, 65); f.doppler[0] = .73;
    for (uint32_t c = 0; c < 65; ++c)
      f.data[0][c] = std::polar(1., tau * (.73 * sequence * hop + 19 * c / rate));
    aligned = correct.process(f, 93, sequence, sequence * 10, 100);
    wrong = opposite.process(f, 93, sequence, sequence * 10, 100);
  }
  check(std::abs(std::norm(aligned[2].map->data[0][32]) - 8.) < 1e-10 &&
    std::norm(wrong[2].map->data[0][32]) < 1.,
    "Fractional analytic echo did not achieve coherent gain with the physical phase sign");
  // Missing support does not become a zero-valued independent measurement.
  check(!aligned[2].valid[0] && !aligned[2].valid[64] &&
    aligned[2].lineageAt(0).supportSequences().empty(), "Fractional support hole fabricated lineage");
  // Explicit search-scope counterexample: common math is not a claim that a
  // power-guided spatial motion can recover every full-search direct path.
  phase.maximumCpis = 2; phase.minimumCoherence = .9; phase.dopplerMotionBins = 1;
  phase.phaseDirection = 1; Engine exhaustive(phase); phase.beamCount = 1; Engine guided(phase);
  blah2::integration::TemporalEvidence::Result stationaryGuide;
  for (auto& bank : stationaryGuide.banks) { bank.ready = true; bank.motion.assign(5 * 33, {0, 0}); }
  std::vector<uint32_t> beam(5 * 33, 1);
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    auto f = frame(5, 33); std::fill(f.doppler.begin(), f.doppler.end(), 0.);
    for (auto& row : f.data) std::fill(row.begin(), row.end(), Complex{});
    f.data[sequence][16] = {1, 0};
    aligned = exhaustive.process(f, 94, sequence, sequence * 10, 100);
    Engine::SpatialInput input{{&f}, {}, {{1, 0}}, 1};
    wrong = guided.process(f, 94, sequence, sequence * 10, 100, &beam, sequence * 10 + 10,
      nullptr, nullptr, &input, &stationaryGuide);
  }
  check(aligned[0].valid[2 * 33 + 16] && !wrong[0].valid[2 * 33 + 16],
    "Spatial guided search silently claimed full-motion parity");
}

void spatialPhaseContract() {
  Engine::Config c; c.delayMotionBins = c.dopplerMotionBins = 0;
  c.beamCount = 1; c.refineDopplerPhase = true; c.minimumCoherence = .99;
  Engine engine(c); blah2::integration::TemporalEvidence::Result guide;
  for (auto& bank : guide.banks) {
    bank.ready = true; bank.motion.assign(1, blah2::integration::EvidenceMotion{});
  }
  std::vector<uint32_t> beams{1}; std::array<Engine::Bank, 3> result;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto input = frame(1, 1, sequence); input.delay = {0}; input.doppler = {0};
    input.data[0][0] = std::polar(1., 2 * std::acos(-1.) * 2.5 * .1 * double(sequence - 1));
    Engine::SpatialInput spatial{{&input}, {}, {{1., 0.}}, 1};
    result = engine.process(input, 20, sequence, sequence * 10, 100, &beams,
      sequence * 10 + 10, nullptr, nullptr, &spatial, &guide);
  }
  for (const auto& bank : result)
    check(bank.ready && bank.valid[0] && std::abs(std::norm(bank.map->data[0][0]) - bank.depth) < 1e-11 &&
      std::abs(bank.dopplerOffsetHz[0] - 2.5) < 1e-12,
      "Spatial coherent reducer charged but did not execute the residual phase bank");

  Engine::Config domainConfig; domainConfig.maximumCpis = 2;
  domainConfig.delayMotionBins = domainConfig.dopplerMotionBins = 0;
  domainConfig.beamCount = 1; domainConfig.minimumCoherence = 0;
  domainConfig.sourceDomain = {true, 1, .5}; Engine domain(domainConfig);
  blah2::integration::TemporalEvidence::Result domainGuide;
  for (auto& bank : domainGuide.banks) {
    bank.ready = true; bank.motion.assign(9, blah2::integration::EvidenceMotion{});
  }
  std::vector<uint32_t> domainBeams(9, 1);
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    auto input = frame(3, 3, sequence); input.delay = {0, 1, 2}; input.doppler = {-1, 0, 1};
    Engine::SpatialInput spatial{{&input}, {}, {{1., 0.}}, 1};
    result = domain.process(input, 21, sequence, sequence * 10, 100, &domainBeams,
      sequence * 10 + 10, nullptr, nullptr, &spatial, &domainGuide);
  }
  check(std::count(result[0].valid.begin(), result[0].valid.end(), uint8_t(1)) == 4 &&
    !result[0].valid[0] && !result[0].valid[3] && !result[0].valid[4],
    "Spatial coherent reducer crossed the configured source domain");
}
void spatialCapabilityContract(bool fractional = false) {
  using Access = blah2::integration::CoherentReductionTestAccess;
  constexpr uint32_t rows = 9, columns = 131, cells = rows * columns;
  for (bool refine : {false, true}) for (int direction : {-1, 1}) {
    Engine::Config c; c.delayMotionBins = c.dopplerMotionBins = 1;
    c.beamCount = 2; c.refineDopplerPhase = refine; c.phaseDirection = direction;
    c.minimumCoherence = .2; c.heterodyneCenterHz = 13; c.sourceDomain = {true, 1, .5};
    if (fractional) { c.interpolateDelay = true; c.delayDriftPerHz = -.013; }
    uint64_t interpolationHits = 0;
    auto backend = std::make_shared<Scalar>(); Engine cpu(c), accelerated(c, backend), preferred(c, backend);
    blah2::integration::TemporalEvidence::Result guide;
    for (auto& bank : guide.banks) {
      bank.ready = true; bank.motion.resize(cells); bank.validCells.assign(cells, 1);
      for (uint32_t cell = 0; cell < cells; ++cell) {
        bank.motion[cell] = {int8_t(int(cell % 3) - 1), int8_t(int((cell / columns) % 3) - 1)};
        if (cell % 11 == 0) bank.validCells[cell] = 0;
        if (cell % 17 == 0) bank.motion[cell].doppler = 2; // Out-of-contract guide.
      }
    }
    std::vector<uint32_t> beams(cells);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto first = frame(rows, columns, sequence), second = frame(rows, columns, sequence + 11);
      for (uint32_t cell = 0; cell < cells; ++cell) {
        beams[cell] = cell % 7 == 0 ? 0 : 1 + uint32_t((cell + sequence) % 2);
        second.data[cell / columns][cell % columns] *= 16.;
      }
      // Beam one is deliberately weaker than beam two, and selected identities
      // change with CPI. Each aperture must retain its admitted newest beam.
      Engine::SpatialInput spatial{{&first, &second}, {},
        {{1., 0.}, {0., 0.}, {0., 0.}, std::polar(1., .1 * sequence)}, 2};
      const auto expected = cpu.process(first, 22, sequence, sequence * 10, 100, &beams,
        sequence * 10 + 10, nullptr, nullptr, &spatial, &guide);
      const auto actual = Access::spatialGpu(accelerated, first, 22, sequence, sequence * 10, 100, &beams,
        sequence * 10 + 10, &spatial, &guide);
      equal(expected, actual);
      const auto selected = preferred.process(first, 22, sequence, sequence * 10, 100, &beams,
        sequence * 10 + 10, nullptr, nullptr, &spatial, &guide);
      equal(expected, selected);
      for (const auto& bank : selected) if (bank.ready) {
        check(bank.spatialCpuExecuted && !bank.gpuReductionExecuted && !bank.reductionRequestBytes,
          "Bounded spatial policy paid the slower GPU packing/dispatch cost");
        check(bank.guidedSupportedCells == uint64_t(std::count(bank.valid.begin(), bank.valid.end(), uint8_t(1))),
          "Parallel spatial accounting differs from accepted cell support");
      }
      for (const auto& bank : actual) if (bank.ready)
        check(bank.gpuReductionExecuted && !bank.spatialCpuExecuted && bank.reductionRequestSamples,
          "Qualified spatial request did not execute its backend");
      uint64_t reused = 0;
      for (const auto& bank : actual) if (bank.ready) {
        interpolationHits += bank.guidedInterpolationReused;
        check(bank.reductionRequestPaths <= uint64_t(rows) * 9 &&
          bank.spatialProjectedSamples + bank.spatialReusedSamples == bank.guidedSupportedCells * bank.depth,
          "Spatial preparation repeated fragmented paths or lost projection accounting");
        reused += bank.spatialReusedSamples;
      }
      if (sequence >= 4) check(reused > 0, "Spatial depths did not reuse newest-CPI projections");
    }
    if (fractional) check(interpolationHits > 0, "Fractional spatial oracle did not exercise interpolation cache hits");
    check(backend->depthCalls == std::array<uint64_t, 3>{7, 5, 1} && backend->batches == 7,
      "Spatial backend did not batch every ready 2/4/8-CPI bank");
  }
  {
    Engine::Config c; c.delayMotionBins = c.dopplerMotionBins = 0; c.beamCount = 1;
    c.minimumCoherence = 0;
    auto backend = std::make_shared<Scalar>(); Engine shared(c, backend);
    blah2::integration::TemporalEvidence::Result guide;
    for (auto& bank : guide.banks) {
      bank.ready = true; bank.motion.assign(16, blah2::integration::EvidenceMotion{});
    }
    const std::vector<uint32_t> beams(16, 1);
    std::array<Engine::Bank, 3> result;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto input = frame(1, 16, sequence); input.doppler = {0};
      Engine::SpatialInput spatial{{&input}, {}, {{1., 0.}}, 1};
      result = Access::spatialGpu(shared, input, 26, sequence, sequence * 10, 100, &beams,
        sequence * 10 + 10, &spatial, &guide);
    }
    uint64_t projected = 0, reused = 0;
    for (const auto& bank : result) {
      projected += bank.spatialProjectedSamples; reused += bank.spatialReusedSamples;
    }
    check(projected == 8 * 16 && reused == 6 * 16,
      "Matching spatial guides did not share the deepest bank's exact age prefixes");
  }
  // Declines, exceptions and corrupt completed results fall back only after
  // full result validation; poisoned cells must never reach the output map.
  for (int mode = 0; mode <= 9; ++mode) {
    Engine::Config c; c.delayMotionBins = c.dopplerMotionBins = 0; c.beamCount = 1;
    c.minimumCoherence = 0; c.refineDopplerPhase = true;
    auto backend = std::make_shared<Declining>(mode); Engine cpu(c), fallback(c, backend);
    blah2::integration::TemporalEvidence::Result guide;
    for (auto& bank : guide.banks) {
      bank.ready = true; bank.motion.assign(4, blah2::integration::EvidenceMotion{});
    }
    const std::vector<uint32_t> beams(4, 1);
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      auto input = frame(2, 2, sequence); Engine::SpatialInput spatial{{&input}, {}, {{1., 0.}}, 1};
      const auto expected = cpu.process(input, 23, sequence, sequence * 10, 100, &beams,
        sequence * 10 + 10, nullptr, nullptr, &spatial, &guide);
      const auto actual = Access::spatialGpu(fallback, input, 23, sequence, sequence * 10, 100, &beams,
        sequence * 10 + 10, &spatial, &guide);
      equal(expected, actual);
      for (const auto& bank : actual) if (bank.ready)
        check(bank.spatialCpuExecuted && !bank.gpuReductionExecuted,
          "Rejected spatial backend output escaped bounded exact CPU fallback");
    }
    check(backend->calls == (mode ? 13u : 0u), "Unavailable spatial backend was invoked or ready banks were skipped");
  }
  Engine::Config c; c.beamCount = 1; c.refineDopplerPhase = true;
  auto backend = std::make_shared<Declining>(2); Engine bounded(c, backend);
  const auto guided = bounded.executionAdmission(601, 511, 0, 5, 4);
  Engine cpuOnly(c);
  check(guided.cpu && guided.gpu && guided.cpuWork == 92049160 &&
    cpuOnly.executionAdmission(601, 511, 0, 5, 4).cpu &&
    !bounded.executionAdmission(601, 511, 0, 5, 1).cpu &&
    !bounded.executionAdmission(1024, 1024, 0, 5, 16).cpu,
    "Spatial admission ignored guided work, available workers or its qualified CPU ceiling");
  rejects([&] { bounded.executionAdmission(601, 511, 0, 9); });
  rejects([&] { bounded.executionAdmission(601, 511, 1, 5); });
  auto input = frame(1024, 1024); const uint64_t count = uint64_t(input.rows()) * input.cols();
  const std::vector<uint32_t> beams(count, 1);
  blah2::integration::TemporalEvidence::Result guide;
  for (auto& bank : guide.banks) {
    bank.ready = true; bank.motion.assign(count, blah2::integration::EvidenceMotion{});
  }
  Engine::SpatialInput spatial{{&input}, {}, {{1., 0.}}, 1};
  bounded.process(input, 24, 1, 0, 100, &beams, 10, nullptr, nullptr, &spatial, &guide);
  const auto rejected = bounded.process(input, 24, 2, 10, 100, &beams, 20, nullptr, nullptr, &spatial, &guide);
  check(backend->calls == 1 && rejected[0].ready && !rejected[0].gpuReductionExecuted &&
    !rejected[0].spatialCpuExecuted &&
    std::none_of(rejected[0].valid.begin(), rejected[0].valid.end(), [](uint8_t value) { return value != 0; }),
    "Oversized spatial rejection executed CPU work or published rejected evidence");
}
struct SpatialPreparationProbe : Reduction::Backend {
  uint64_t calls = 0, batches = 0;
  bool exactFloat64Available() const noexcept override { return true; }
  Reduction::Status execute(const Reduction::Request& request, std::vector<Reduction::Cell>& output) override {
    request.validate(); ++calls; output.resize(request.outputCellsCount());
    check(request.paths.size() <= uint64_t(request.rows) * 45 &&
      !request.guideValues().empty(), "Spatial wrapper expanded fragmented guide cells into individual paths");
    return Reduction::Status::completed;
  }
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    Reduction::validateBatch(requests); ++batches; std::vector<Reduction::Result> results(requests.size());
    for (size_t index = 0; index < requests.size(); ++index)
      results[index].status = execute(*requests[index], results[index].cells);
    return results;
  }
};
void spatialPreparationPerformance() {
  using Access = blah2::integration::CoherentReductionTestAccess;
  // Full wrapper workload with fragmented guide support. This isolates CPU
  // preparation/admission from the separately qualified physical GPU kernel.
  constexpr uint32_t rows = 601, columns = 511, cells = rows * columns;
  Engine::Config config; config.beamCount = 12; config.refineDopplerPhase = true;
  config.measureTiming = true; config.sourceDomain = {true, 1, .5};
  auto backend = std::make_shared<SpatialPreparationProbe>(); Engine engine(config, backend);
  Engine::SpatialInput spatial; spatial.beams = config.beamCount;
  for (uint32_t channel = 0; channel < 5; ++channel) {
    spatial.owners.push_back(std::make_shared<Map<Complex>>(frame(rows, columns, channel)));
    spatial.channels.push_back(spatial.owners.back().get());
  }
  for (uint32_t beam = 0; beam < spatial.beams; ++beam)
    for (uint32_t channel = 0; channel < 5; ++channel)
      spatial.weights.push_back(std::polar(.2, .1 * double(beam * channel)));
  std::vector<uint32_t> beams(cells);
  blah2::integration::TemporalEvidence::Result guide;
  for (size_t index = 0; index < guide.banks.size(); ++index) {
    auto& bank = guide.banks[index]; bank.ready = true; bank.motion.resize(cells);
    for (uint32_t cell = 0; cell < cells; ++cell) {
      beams[cell] = cell % 11 ? 1 + cell % spatial.beams : 0;
      bank.motion[cell] = {int8_t(int((cell + index) % 5) - 2), int8_t(int((cell / 5 + index) % 9) - 4)};
    }
  }
  double maximum = 0; uint64_t paths = 0, bytes = 0, projected = 0, reused = 0;
  for (uint64_t sequence = 1; sequence <= 9; ++sequence) {
    const auto start = std::chrono::steady_clock::now();
    const auto result = Access::spatialGpu(engine, *spatial.channels.front(), 25, sequence, sequence * 10, 100,
      &beams, sequence * 10 + 10, &spatial, &guide);
    const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (sequence >= 8) maximum = std::max(maximum, elapsed);
    if (sequence == 9) for (const auto& bank : result) {
      check(bank.ready && bank.gpuReductionExecuted && !bank.spatialCpuExecuted,
        "Spatial preparation benchmark silently used CPU fallback");
      paths += bank.reductionRequestPaths; bytes += bank.reductionRequestBytes;
      projected += bank.spatialProjectedSamples; reused += bank.spatialReusedSamples;
    }
  }
  std::cout << "spatial_preparation_benchmark rows=" << rows << " columns=" << columns
    << " channels=5 depths=2,4,8 maximum_wall_ms=" << maximum << " paths=" << paths
    << " request_bytes=" << bytes << " projected_samples=" << projected << " reused_samples=" << reused << '\n';
  check(backend->calls == 16 && backend->batches == 8 && reused > 0 && paths <= uint64_t(rows) * 45 * 3,
    "Spatial wrapper lost bounded batched dispatch or shared preparation");
  check(maximum < 500, "Spatial preparation/admission alone exceeded the 500 ms CPI deadline");
}
void supportedSpatialMotionContract() {
  using Power = blah2::integration::TemporalEvidence;
  constexpr uint32_t rows = 3, columns = 65, cell = 18;
  Engine::Config config; config.delayMotionBins = 1; config.dopplerMotionBins = 0;
  config.minimumCoherence = 0; config.beamCount = 1;
  config.interpolateDelay = config.refineDopplerPhase = true;
  config.delayDriftPerHz = -.01; config.sourceDomain = {true, 5, 0};
  Power power({8, 1, 0, -.01, 1}); // Accepted NC math deliberately has no source-domain ablation.
  Engine original(config), corrected(config);
  auto backend = std::make_shared<Scalar>(); Engine accelerated(config, backend);
  std::vector<uint32_t> beams(rows * columns, 1);
  std::array<Engine::Bank, 3> before, actual, gpu;
  Power::Result guide;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    Map<Complex> map(rows, columns);
    for (int column = 0; column < int(columns); ++column) map.delay.push_back(column - 10);
    map.doppler = {-10, 0, 10};
    for (auto& row : map.data) std::fill(row.begin(), row.end(), Complex{1, 0});
    map.data[0][cell] = {10, 0};
    if (sequence == 1) map.data[0][10] = {1000, 0}; // Old near-zero-delay clutter wins NC8 only.
    guide = power.process(map, 17, sequence, nullptr, &beams);
    const auto savedPower = guide.banks[3].detectorPower;
    std::vector<int> savedMotion;
    for (const auto motion : guide.banks[3].motion) savedMotion.push_back(motion.delay);
    Engine::SpatialInput spatial{{&map}, {}, {{1, 0}}, 1};
    before = original.process(map, 17, sequence, sequence * 100, 1000, &beams,
      sequence * 100 + 100, nullptr, nullptr, &spatial, &guide);
    spatial.motionGuideOwner = &power;
    actual = corrected.process(map, 17, sequence, sequence * 100, 1000, &beams,
      sequence * 100 + 100, nullptr, nullptr, &spatial, &guide);
    gpu = blah2::integration::CoherentReductionTestAccess::spatialGpu(accelerated,
      map, 17, sequence, sequence * 100, 1000, &beams, sequence * 100 + 100, &spatial, &guide);
    equal(actual, gpu);
    check(guide.banks[3].detectorPower == savedPower, "Supported guide changed canonical NC power");
    for (size_t at = 0; at < savedMotion.size(); ++at)
      check(guide.banks[3].motion[at].delay == savedMotion[at], "Supported guide changed canonical NC motion");
  }
  check(guide.banks[3].motion[cell].delay == 1 &&
    before[0].valid[cell] && before[1].valid[cell] && !before[2].valid[cell],
    "Excluded old clutter no longer isolates the depth-eight unsupported-guide defect");
  for (size_t bank = 0; bank < 3; ++bank) {
    check(actual[bank].valid[cell] && actual[bank].motion[cell].delay == 0 &&
      std::string(actual[bank].searchPolicy) == Engine::supportedGuidePolicy,
      "Supported motion fallback lost the physical echo or its declared policy");
    check(actual[bank].guidedReselectedMotionCells == gpu[bank].guidedReselectedMotionCells,
      "CPU/GPU supported guide reselection count differs");
    if (bank < 2) check(actual[bank].map->data[0][cell] == before[bank].map->data[0][cell],
      "Supported original guide changed its coherent result");
  }
  check(actual[2].guidedReselectedMotionCells > 0 && actual[2].spatialCpuExecuted && gpu[2].gpuReductionExecuted,
    "Supported guide fixture did not exercise both CPU and accelerator preparation");
  check(!corrected.fixedMotionSupportsCell(8, cell, {1, 0}) &&
    corrected.fixedMotionSupportsCell(8, cell, {0, 0}) &&
    !corrected.fixedMotionSupportsCell(8, 15, {0, 0}),
    "Supported guide admitted an excluded migrated centre or rejected a bounded raw halo");
  // At age seven the zero-motion sample is centred at17.3, with raw taps10..25.
  // Its centre is above the domain boundary15 even though its halo crosses it.
  const auto fixed = corrected.fixedHypothesisPatch(corrected.fixedHypothesisIndex(
    {8, 1, actual[2].phaseTrial[cell], {0, 0}}), cell, 1);
  check(fixed.valid[1] && std::abs(fixed.map->data[0][1] - actual[2].map->data[0][cell]) < 1e-9,
    "Repaired guide differs from canonical fixed projection with bounded raw halo");
  check(!power.supportedMotion(cell, actual[2].window, [](auto) { return false; }),
    "Unsupported motion family invented a fallback");
  auto stale = actual[2].window; ++stale.epoch;
  rejects([&] { power.supportedMotion(cell, stale, [](auto) { return true; }); });
  const auto plain = corrected.executionAdmission(rows, columns, 0, 1);
  const auto repaired = corrected.executionAdmission(rows, columns, 0, 1, 0, true);
  check(repaired.cpuWork == plain.cpuWork + uint64_t(rows) * columns * 14 * 3 * 16,
    "Supported guide omitted its worst-case canonical audit work");
}

struct MigrationDouble : Migration::Backend {
  bool fp64 = true, accept = false, corruptBaseline = false; uint64_t calls = 0;
  std::vector<std::vector<Complex>> cells;
  bool exactFloat64Available() const noexcept override { return fp64; }
  bool execute(const Migration::Request& r, std::vector<std::vector<Complex>>& out) override {
    ++calls; r.validate(); if (!accept) return false;
    out = cells.empty() ? std::vector<std::vector<Complex>>(r.rates.size(), std::vector<Complex>(size_t(r.rows) * r.outputColumns)) : cells;
    if (corruptBaseline) out[0][0] += 1.;
    return true;
  }
};
void migrationContract() {
  auto input = frame(17, 49); auto reference = Migration::process(input, 1088, 64, {0., 2., -2.});
  auto backend = std::make_shared<MigrationDouble>();
  for (const auto& bank : reference.banks) backend->cells.push_back(bank.cells);
  for (int mode = 0; mode < 4; ++mode) {
    backend->fp64 = mode != 0; backend->accept = mode > 1; backend->corruptBaseline = mode == 3;
    const auto result = Migration::process(input, 1088, 64, {0., 2., -2.}, backend);
    for (size_t bank = 0; bank < result.banks.size(); ++bank)
      check(result.banks[bank].cells == reference.banks[bank].cells &&
        result.banks[bank].whiteNoiseGain == reference.banks[bank].whiteNoiseGain,
        "Migration fallback/normalization differs from CPU");
  }
  auto large = frame(601, 511);
  for (uint32_t row = 0; row < 601; ++row) {
    large.doppler[row] = (double(row) - 300) * 2400000. / (1996. * 601);
    std::fill(large.data[row].begin(), large.data[row].end(), Complex{});
  }
  rejects([&] { Migration::process(large, 2400000, 1996, {0., -1., 1.}); });
  backend->fp64 = true; backend->accept = false;
  rejects([&] { Migration::process(large, 2400000, 1996, {0., -1., 1.}, backend); });
  backend->accept = true; backend->corruptBaseline = false; backend->cells.clear();
  const auto result = Migration::process(large, 2400000, 1996, {0., -1., 1.}, backend);
  check(result.rows == 601 && result.columns == 493 && result.firstColumn == 9 && result.banks.size() == 3,
    "Accelerated capacity silently cropped Doppler or changed interpolation support");
  check(result.complexMacBound > Migration::maximumMacs && result.complexMacBound <= Migration::Request::maximumWork,
    "Large capacity did not retain exact work accounting");
  std::cout << "full-domain-capacity rows=601 input_columns=511 output_columns=" << result.columns
    << " source_support_crop_each_side=" << result.firstColumn << " complex_mac_bound=" << result.complexMacBound << '\n';
}
}
int main(int argc, char** argv) try {
  if (argc == 2 && std::string(argv[1]) == "--guided-interpolation-cache-only") {
    blah2::integration::CoherentReductionTestAccess::interpolationCacheContract();
    spatialCapabilityContract(); spatialCapabilityContract(true); supportedSpatialMotionContract();
  }
  else if (argc == 2 && std::string(argv[1]) == "--matched-training-only") matchedTrainingContract();
  else if (argc == 2 && std::string(argv[1]) == "--curvature-projection-only") curvatureProjectionContract();
  else if (argc == 2 && std::string(argv[1]) == "--causal-curvature-only") { causalCurvatureContract(); causalFractionalIqContract(); causalFractionalAdmissionContract(); causalDirectOwnershipContract(); }
  else if (argc == 2 && std::string(argv[1]) == "--causal-fractional-iq-only") { causalFractionalIqContract(); causalFractionalAdmissionContract(); causalDirectOwnershipContract(); }
  else if (argc == 2 && std::string(argv[1]) == "--causal-direct-ownership-only") { causalDirectOwnershipContract(); causalFractionalIqContract(); }
  else if (argc == 2 && std::string(argv[1]) == "--local-dft-phase-only") localDftPhaseOriginContract();
  else if (argc == 2 && std::string(argv[1]) == "--fractional-projection-only") fractionalProjectionContract();
  else if (argc == 2 && std::string(argv[1]) == "--spatial-phase-only") spatialPhaseContract();
  else if (argc == 2 && std::string(argv[1]) == "--spatial-capability-only") spatialCapabilityContract();
  else if (argc == 2 && std::string(argv[1]) == "--supported-spatial-motion-only") supportedSpatialMotionContract();
  else if (argc == 2 && std::string(argv[1]) == "--spatial-preparation-benchmark") spatialPreparationPerformance();
  else if (argc == 2 && std::string(argv[1]) == "--shared-preparation-only") sharedPreparationContract();
  else if (argc == 2 && std::string(argv[1]) == "--offline-cpu-only") { offlineCpuAdmissionContract(); offlineCpuParityContract(); }
  else if (argc == 2 && std::string(argv[1]) == "--offline-cpu-performance") offlineCpuPerformance();
  else { requiredGpuContract(); reductionContract(); sharedPreparationContract(); offlineCpuAdmissionContract(); offlineCpuParityContract(); forcedRepairContract(); matchedTrainingContract(); curvatureProjectionContract(); causalCurvatureContract(); causalFractionalIqContract(); causalFractionalAdmissionContract(); causalDirectOwnershipContract(); localDftPhaseOriginContract(); fractionalProjectionContract(); spatialPhaseContract(); spatialCapabilityContract(); supportedSpatialMotionContract(); migrationContract(); }
  std::cout << "coherent reduction CPU contract passed\n"; return 0;
}
catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
