#include "process/integration/CoherentReductionBackend.h"
#include "process/integration/CoherentReductionWire.h"
#include <algorithm>
#include <iostream>
#include <limits>
#include <unistd.h>

namespace {
using Reduction = blah2::integration::CoherentReduction;
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
Reduction::Request fixture(uint32_t depth = 2) {
  Reduction::Request r; r.rows = 1; r.columns = 3; r.depth = depth; r.phaseTrials = 1; r.rootDepth = std::sqrt(double(depth));
  r.samples.assign(3 * depth, {1, 0}); Reduction::Path p; p.end = 3;
  for (uint32_t age = 0; age < depth; ++age) p.source[age] = 3 * age;
  p.phase.fill({1, 0});
  r.paths.push_back(p); r.residualPhase[0].fill({1, 0}); return r;
}
class Double final : public Reduction::Backend {
  std::string mode_;
  bool projectionUsable_ = true, baseUsable_ = true;
  uint32_t projectionCalls_ = 0;
  std::vector<std::complex<double>> projectionSources_;
  Reduction::Statistics statistics_;
public:
  explicit Double(std::string mode) : mode_(std::move(mode)) {}
  bool exactFloat64Available() const noexcept override { return mode_ != "unsupported" && baseUsable_; }
  bool spatialProjectionAvailable() const noexcept override { return (mode_ == "projection-loss" || mode_ == "projection-base-loss" || mode_ == "projection-cache") && projectionUsable_; }
  Reduction::ProjectionResult projectSpatial(const Reduction::ProjectionRequest& request) override {
    request.validate();
    if (mode_ == "projection-cache") {
      ++projectionCalls_;
      if (projectionCalls_ == 5) {
        require(request.sourceSliceCount == 0 && request.sourcePayloadMask == 0,
          "Expected unsealed dense eviction control");
        projectionSources_.clear();
        Reduction::ProjectionResult dense;
        dense.status = Reduction::Status::completed; dense.sourceAccountingAvailable = 1;
        dense.sourceUploadBytes = request.sourceValues().size() * 16;
        for (const auto& point : request.pointValues()) {
          Reduction::ProjectionCell cell;
          cell.value = (request.weightValues()[point.weightBase] * request.sourceValues()[point.profile]) * point.phase;
          dense.cells.push_back(cell);
        }
        return dense;
      }
      require(request.sourceSliceCount == 4 && request.sourceValues().size() == 4,
        "Cache process fixture shape changed");
      const uint32_t expectedMask = (projectionCalls_ == 1 || projectionCalls_ == 4 || projectionCalls_ == 6) ? 15u : 8u;
      require(request.sourcePayloadMask == expectedMask, "Process did not omit acknowledged source payload");
      Reduction::ProjectionResult result;
      if (projectionCalls_ == 3) {
        projectionSources_.clear(); result.sourceCacheMiss = 1; return result;
      }
      if (projectionSources_.empty()) projectionSources_.resize(4);
      for (uint32_t i = 0; i < 4; ++i) {
        if (request.sourcePayloadMask & (1u << i)) {
          projectionSources_[i] = request.sourceValues()[i]; result.sourceUploadBytes += 16;
        } else result.sourceReuseBytes += 16;
      }
      for (const auto& point : request.pointValues()) {
        Reduction::ProjectionCell cell;
        cell.value = (request.weightValues()[point.weightBase] * projectionSources_[point.profile]) * point.phase;
        result.cells.push_back(cell);
      }
      result.retainedSourceMask = 7; result.sourceResidentBytes = 48; result.sourceAccountingAvailable = 1;
      result.status = Reduction::Status::completed; return result;
    }
    projectionUsable_ = false;
    if (mode_ == "projection-base-loss") baseUsable_ = false;
    Reduction::ProjectionResult result; result.status = Reduction::Status::unavailable; return result;
  }
  Reduction::Statistics statistics() const override { return statistics_; }
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    Reduction::validateBatch(requests); ++statistics_.submissions; ++statistics_.fences; statistics_.banks += requests.size();
    std::vector<Reduction::Result> results(requests.size());
    for (size_t i = 0; i < requests.size(); ++i) {
      const auto& request = *requests[i];
      require(request.paths.empty() && request.samples.empty() && request.beams.empty() &&
        request.borrowedPaths.data() && request.borrowedSamples.data(), "Worker materialized immutable input copies");
      results[i].status = execute(request, results[i].cells);
      if (mode_ == "borrow-output" && results[i].status == Reduction::Status::completed) {
        require(request.outputCells && request.outputCount == results[i].cells.size(), "Bound IPC output missing");
        std::copy(results[i].cells.begin(), results[i].cells.end(), request.outputCells);
        results[i].borrowedCells = {request.outputCells, request.outputCount}; results[i].cells.clear();
      }
    }
    return results;
  }
  Reduction::Status execute(const Reduction::Request& r, std::vector<Reduction::Cell>& cells) override {
    if (mode_ == "beam-check") require(r.beamCount == 12 && r.beamValues().size() == r.sampleValues().size() &&
      r.beamValues().front() == 12 && r.beamValues().back() == 0, "Beam identity changed across worker transport");
    if (mode_ == "stalled") for (;;) pause();
    if (mode_ == "reject" || (mode_ == "mixed" && r.depth == 4)) return Reduction::Status::numericalRejection;
    cells.assign(uint64_t(r.rows) * r.columns, {});
    for (auto& c : cells) { c.valid = true; c.amplitude = {2, 3}; c.coherence = .75; c.whiteNoiseGain = 1; }
    if (mode_ == "borrow-output") for (auto& c : cells) c.amplitude = {double(r.depth), r.sampleValues()[0].real()};
    if (mode_ == "nonfinite") cells.back().amplitude = {std::numeric_limits<double>::infinity(), 0};
    if (mode_ == "short") cells.pop_back();
    if (mode_ == "invalid-flag") cells.back().valid = 2;
    if (mode_ == "reserved") cells.back().reserved = 2;
    if (mode_ == "repair" || mode_ == "invalid-repair-flag") {
      cells.back().reserved = 1;
      cells.back().amplitude = {std::numeric_limits<double>::quiet_NaN(), 0};
      if (mode_ == "invalid-repair-flag") cells.back().valid = 2;
    }
    return Reduction::Status::completed;
  }
};
}
int main(int argc, char** argv) try {
  if (argc == 2 && std::string(argv[1]) == "--coherent-v1")
    return blah2::integration::coherent_gpu::runWorker([](const std::string& mode) {
      return std::make_unique<Double>(mode);
    });
  require(argc == 1, "Unexpected arguments");
  require(blah2::integration::coherent_gpu::validCapabilities(0) &&
    blah2::integration::coherent_gpu::validCapabilities(1) && blah2::integration::coherent_gpu::validCapabilities(3) &&
    !blah2::integration::coherent_gpu::validCapabilities(2) && !blah2::integration::coherent_gpu::validCapabilities(4) &&
    !blah2::integration::coherent_gpu::validCapabilities(UINT32_MAX), "Projection capability wire mask invalid");
  auto r = fixture(); r.validate();
  const auto wire = blah2::integration::coherent_gpu::descriptor(r);
  require(blah2::integration::coherent_gpu::layout(wire).bytes <= blah2::integration::coherent_gpu::mappingBytes,
    "Bounded fixture exceeded mapping");
  auto corrupt = wire; corrupt.samples = UINT64_MAX;
  bool refused = false; try { (void)blah2::integration::coherent_gpu::layout(corrupt); } catch (const std::invalid_argument&) { refused = true; }
  require(refused, "Overflowed wire allocation accepted");
  refused = false; try { (void)blah2::integration::coherent_gpu::layout(wire, UINT64_MAX); }
  catch (const std::invalid_argument&) { refused = true; }
  require(refused, "Overflowed batch descriptor offset accepted");
  blah2::GpuProcessOptions options; options.executable = argv[0]; options.startupMs = 5000; options.frameMs = 1000;
  std::vector<Reduction::Cell> output(1); output[0].amplitude = {91, 92};
  for (const std::string mode : {"reject", "short", "nonfinite", "invalid-flag", "reserved", "invalid-repair-flag"}) {
    auto backend = blah2::integration::makeCoherentReductionBackend(mode, options);
    require(backend->exactFloat64Available(), "Worker double startup failed");
    const auto status = backend->execute(r, output);
    if (status != Reduction::Status::numericalRejection)
      throw std::runtime_error("Rejected-output mode " + mode + " returned status " +
        std::to_string(unsigned(status)) + " instead of numericalRejection");
    require(output.size() == 1 && output[0].amplitude == std::complex<double>(91, 92), "Rejected request changed output");
  }
  {
    auto projection = blah2::integration::makeCoherentReductionBackend("projection-loss", options);
    Reduction::ProjectionRequest point; point.channels = 1; point.sourceSamples = {{1, 0}}; point.weights = {{1, 0}};
    Reduction::ProjectionProfile profile; profile.channelStride = 1; point.profiles.push_back(profile); point.points.emplace_back();
    require(projection->spatialProjectionAvailable(), "Projection capability missing at startup");
    auto invalid = point; invalid.channels = 0;
    require(projection->projectSpatial(invalid).status == Reduction::Status::unsupported && projection->spatialProjectionAvailable(),
      "Invalid projection request poisoned worker capability");
    require(projection->projectSpatial(point).status == Reduction::Status::unavailable && !projection->spatialProjectionAvailable(),
      "Projection-only loss was not propagated");
    require(projection->projectSpatial(point).status == Reduction::Status::unsupported && projection->exactFloat64Available(),
      "Repeated projection-only loss poisoned reduction capability");
    require(projection->execute(r, output) == Reduction::Status::completed, "Ordinary reduction failed after projection-only loss");
    auto baseLoss = blah2::integration::makeCoherentReductionBackend("projection-base-loss", options);
    require(baseLoss->spatialProjectionAvailable(), "Base-loss fixture missing startup projection capability");
    require(baseLoss->projectSpatial(point).status == Reduction::Status::unavailable &&
      !baseLoss->spatialProjectionAvailable() && !baseLoss->exactFloat64Available(), "Projection reply failed to propagate base capability loss");
    require(baseLoss->execute(r, output) == Reduction::Status::unavailable, "Known unavailable base capability was dispatched");
  }
  {
    auto cache = blah2::integration::makeCoherentReductionBackend("projection-cache", options);
    require(cache->spatialProjectionAvailable(), "Cache process fixture capability absent");
    Reduction::ProjectionRequest point;
    point.channels = 1; point.epoch = 4; point.sequence = 10; point.sourceSliceCount = 4; point.sourcePayloadMask = 15;
    point.weights = {{.5, .25}};
    for (uint32_t age = 0; age < 4; ++age) {
      auto& source = point.sourceSlices[age];
      source.seal = 10 - age; source.generation = 1; source.epoch = 4; source.sequence = 10 - age;
      source.firstSample = source.sequence * 100; source.endSample = source.firstSample + 100;
      source.sourceOffset = age; source.samples = 1; source.rows = source.columns = source.channels = 1;
      point.firstSamples[age] = source.firstSample; point.endSamples[age] = source.endSample;
      point.sourceSamples.emplace_back(double(source.sequence), .5);
      Reduction::ProjectionProfile profile; profile.source = age; profile.channelStride = 1;
      point.profiles.push_back(profile); point.points.push_back({age, 0, 0, 0, {.5, -.25}});
    }
    const auto verify = [&](const Reduction::ProjectionResult& result) {
      require(result.status == Reduction::Status::completed && result.cells.size() == 4 &&
        result.retainedSourceMask == 7 && result.sourceAccountingAvailable == 1 &&
        result.sourceUploadBytes + result.sourceReuseBytes == 64 && result.sourceSnapshotBytes == 48,
        "Process cache receipt or source partition differs");
      for (uint32_t i = 0; i < 4; ++i)
        require(result.cells[i].value == (point.weights[0] * point.sourceSamples[i]) * point.points[i].phase,
          "Process cache output changed across omitted/full retry");
    };
    const auto cold = cache->projectSpatial(point); verify(cold);
    require(cold.sourceIpcBytes == 64 && cold.sourceReuseBytes == 0 && cold.sourceRetries == 0 &&
      cold.sourceSnapshotCopiedBytes == 48, "Cold source transaction not charged");
    const auto hot = cache->projectSpatial(point); verify(hot);
    require(hot.sourceIpcBytes == 16 && hot.sourceReuseBytes == 48 && hot.sourceRetries == 0 &&
      hot.sourceSnapshotCopiedBytes == 0 && hot.sourceParentVerificationBytes == 48,
      "Acknowledged source was retransmitted or verification uncharged");
    const auto retry = cache->projectSpatial(point); verify(retry);
    require(retry.sourceIpcBytes == 80 && retry.sourceRetries == 1 && retry.sourceReuseBytes == 0 &&
      retry.sourceSnapshotCopiedBytes == 48, "Cache miss did not receive one charged full retry");
    auto dense = point; dense.sourceSliceCount = 0; dense.sourcePayloadMask = 0;
    const auto evicted = cache->projectSpatial(dense);
    require(evicted.status == Reduction::Status::completed && evicted.sourceSnapshotBytes == 0,
      "Acknowledged snapshots survived explicit dense cache eviction");
    const auto recold = cache->projectSpatial(point); verify(recold);
    require(recold.sourceRetries == 0 && recold.sourceIpcBytes == 64 && recold.sourceSnapshotCopiedBytes == 48,
      "Explicit eviction caused stale omitted source or redundant full retry");
    point.sourceSamples[0] += std::complex<double>{1, 0};
    require(cache->projectSpatial(point).status == Reduction::Status::numericalRejection && cache->spatialProjectionAvailable(),
      "Mutable parent source rebind reached worker or disabled healthy capability");
  }
  auto unsupported = blah2::integration::makeCoherentReductionBackend("unsupported", options);
  require(!unsupported->exactFloat64Available(), "Missing FP64 capability was advertised");
  // A repair marker is transport data, not a qualified numerical output. The
  // canonical owner recomputes it before publication (forcedRepairContract).
  auto repair = blah2::integration::makeCoherentReductionBackend("repair", options);
  require(repair->execute(r, output) == Reduction::Status::completed && output.size() == 3 &&
    output.back().reserved == 1 && std::isnan(output.back().amplitude.real()),
    "Mandatory canonical repair marker was lost at the process boundary");
  auto accepted = blah2::integration::makeCoherentReductionBackend("accepted", options);
  require(accepted->execute(r, output) == Reduction::Status::completed && output.size() == 3 &&
    output[2].amplitude == std::complex<double>(2, 3), "Complete worker output not published");
  auto bad = r; bad.abi = 0;
  require(accepted->execute(bad, output) == Reduction::Status::unsupported, "Invalid request was dispatched");
  require(accepted->execute(r, output) == Reduction::Status::completed, "Invalid request disabled a healthy worker");
  const auto four = fixture(4), eight = fixture(8);
  auto batched = blah2::integration::makeCoherentReductionBackend("mixed", options);
  const auto results = batched->executeBatch({&r, &four, &eight}); const auto stats = batched->statistics();
  require(results.size() == 3 && results[0].status == Reduction::Status::completed &&
    results[1].status == Reduction::Status::numericalRejection && results[1].cells.empty() &&
    results[2].status == Reduction::Status::completed && results[2].cells[2].amplitude == std::complex<double>(2, 3),
    "Batched numerical rejection poisoned another bank");
  require(stats.exchanges == 1 && stats.submissions == 1 && stats.fences == 1 && stats.banks == 3,
    "Ready 2/4/8 used multiple worker exchanges or fences");
  require(batched->executeBatch({&r, &four, &eight, &r})[0].status == Reduction::Status::unsupported &&
    batched->statistics().exchanges == 1, "Oversized batch reached worker");
  auto borrowed = blah2::integration::makeCoherentReductionBackend("borrow-output", options);
  const auto borrowedResults = borrowed->executeBatch({&r, &four, &eight}); const auto borrowedStats = borrowed->statistics();
  const auto inputBytes = (r.paths.size() + four.paths.size() + eight.paths.size()) * sizeof(Reduction::Path) +
    (r.samples.size() + four.samples.size() + eight.samples.size()) * sizeof(std::complex<double>);
  require(borrowedStats.exchanges == 1 && borrowedStats.fences == 1 && borrowedStats.ipcInputBytes == inputBytes &&
    borrowedStats.workerDecodedInputBytes == 0 && borrowedStats.workerEncodedOutputBytes == 0 &&
    borrowedStats.ipcOutputBytes == 9 * sizeof(Reduction::Cell), "Low-copy byte/fence bound regressed");
  auto changed = r; changed.samples[0] = {9, 0};
  require(borrowed->execute(changed, output) == Reduction::Status::completed && output[0].amplitude == std::complex<double>(2, 9) &&
    borrowedResults[0].cells[0].amplitude == std::complex<double>(2, 1) && borrowedResults[2].cells[0].amplitude == std::complex<double>(8, 1),
    "Borrowed worker storage escaped the synchronous IPC lifetime");
  auto ambiguous = r; ambiguous.borrowedSamples = {r.samples.data(), r.samples.size()};
  require(borrowed->execute(ambiguous, output) == Reduction::Status::unsupported, "Ambiguous input ownership accepted");
  auto beams = r; beams.beamCount = 12; beams.beams.assign(beams.samples.size(), 12); beams.beams.back() = 0;
  auto beamBackend = blah2::integration::makeCoherentReductionBackend("beam-check", options);
  require(beamBackend->execute(beams, output) == Reduction::Status::completed, "Beam identity transport failed");
  options.frameMs = 100;
  auto stalled = blah2::integration::makeCoherentReductionBackend("stalled", options);
  // Native-sized transport must retain the same deadline/refusal guarantee.
  auto native = r; native.rows = 601; native.columns = 511;
  native.samples.assign(uint64_t(native.rows) * native.columns * native.depth, {1, 0});
  native.paths.clear();
  for (uint32_t row = 0; row < native.rows; ++row) {
    Reduction::Path path; path.row = row; path.end = native.columns; path.phase.fill({1, 0});
    for (uint32_t age = 0; age < native.depth; ++age)
      path.source[age] = (uint64_t(age) * native.rows + row) * native.columns;
    native.paths.push_back(path);
  }
  native.validate();
  const auto started = std::chrono::steady_clock::now();
  require(stalled->execute(native, output) == Reduction::Status::unavailable && !stalled->exactFloat64Available(),
    "Stalled worker failed to become unavailable");
  require(std::chrono::steady_clock::now() - started < std::chrono::seconds(3), "Worker deadline was not bounded");
  require(accepted->execute(r, output) == Reduction::Status::completed, "Independent coherent worker disabled by peer failure");
  options.executable = "/nonexistent/vectorwarp-coherent-worker";
  require(!blah2::integration::makeCoherentReductionBackend("auto", options)->exactFloat64Available(),
    "Missing worker advertised FP64");
  std::cout << "Coherent isolated process boundary passed\n";
  return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
