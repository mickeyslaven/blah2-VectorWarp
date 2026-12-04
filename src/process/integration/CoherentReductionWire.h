#pragma once
#include "CoherentReduction.h"
#include <climits>
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <type_traits>

namespace blah2::integration::coherent_gpu {
inline constexpr uint32_t protocol = 0x43485237; // CHR7, bounded spatial preparation.
inline bool validCapabilities(uint32_t bits) { return bits == 0 || bits == 1 || bits == 3; }
inline constexpr uint64_t mappingBytes = CoherentReduction::maximumBytes + 4096;
struct Header {
  uint32_t tag = protocol, abi = CoherentReduction::backendAbi;
  uint64_t nonce = 0, bytes = mappingBytes;
  char device[256]{};
};
struct RequestWire {
  uint32_t abi = CoherentReduction::version, rows = 0, columns = 0, depth = 0, trials = 0;
  uint32_t beamCount = 0;
  uint64_t paths = 0, samples = 0, beams = 0, guidedMotion = 0, activeCells = 0;
  double minimumCoherence = 0, rootDepth = 0;
  std::array<double, 16> offsets{};
  std::array<std::array<std::complex<double>, 8>, 16> residual{};
};
// The GPU stores low/high uint32 words for IEEE754 doubles. Supported native
// worker cohorts share this endian/layout contract; stale cohorts fail ABI.
static_assert(CHAR_BIT == 8 && sizeof(uint32_t) == 4 && sizeof(double) == 8 &&
  std::numeric_limits<double>::is_iec559, "Coherent GPU wire requires IEEE754 binary64");
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "Coherent GPU wire requires little endian");
#endif
using CellWire = CoherentReduction::Cell;
static_assert(std::is_trivially_copyable<CoherentReduction::Path>::value &&
  std::is_standard_layout<CoherentReduction::Path>::value);
static_assert(sizeof(CoherentReduction::Path) == 256 && alignof(CoherentReduction::Path) <= 16 &&
  offsetof(CoherentReduction::Path, shift) == 20 && offsetof(CoherentReduction::Path, source) == 56 &&
  offsetof(CoherentReduction::Path, phase) == 120 && offsetof(CoherentReduction::Path, whiteNoiseGain) == 248,
  "Coherent borrowed path layout changed");
static_assert(sizeof(std::complex<double>) == 16 && alignof(std::complex<double>) <= 16 &&
  std::is_trivially_copyable<std::complex<double>>::value, "Coherent complex wire layout changed");
static_assert(std::is_trivially_copyable<RequestWire>::value);
static_assert(sizeof(CellWire) == 56);
// Optional return format, negotiated with an initialized child. Existing op2
// offsets, mapping bounds, public Backend vtable and ABI stay unchanged.
inline constexpr uint32_t compactReturnOperation = 5;
inline constexpr uint64_t compactReturnCapability = UINT64_C(0x43524331);
struct CompactCell {
  std::complex<double> amplitude;
  double coherence;
  uint32_t path, trialAndRepair;
};
static_assert(std::is_trivially_copyable<CompactCell>::value && sizeof(CompactCell) == 32 &&
  offsetof(CompactCell, coherence) == 16 && offsetof(CompactCell, path) == 24 &&
  offsetof(CompactCell, trialAndRepair) == 28, "Compact coherent IPC layout differs");
class CompactReturnBackend {
public:
  virtual ~CompactReturnBackend() = default;
  // Each request's aligned, bounded output region belongs to the worker and
  // remains valid through the fence. Return records start at its original
  // base and occupy exactly outputCellsCount() * sizeof(CompactCell).
  virtual std::vector<CoherentReduction::Result> executeCompact(
    const CoherentReduction::Batch& requests) = 0;
};
struct Layout {
  uint64_t request = sizeof(Header), paths = 0, samples = 0, beams = 0,
    guidedMotion = 0, activeCells = 0, cells = 0, bytes = 0;
};
inline Layout layout(const RequestWire& w, uint64_t request = sizeof(Header)) {
  if (request < sizeof(Header) || request > mappingBytes - sizeof(RequestWire) ||
      w.abi != CoherentReduction::version || !w.rows || !w.columns ||
      uint64_t(w.rows) * w.columns > CoherentReduction::maximumCells ||
      w.paths > CoherentReduction::maximumBytes / sizeof(CoherentReduction::Path) ||
      w.samples > CoherentReduction::maximumBytes / sizeof(std::complex<double>) ||
      (w.beamCount ? w.beams != w.samples : w.beams != 0) ||
      (w.guidedMotion && w.guidedMotion != uint64_t(w.rows) * w.columns) ||
      (w.activeCells && w.activeCells > uint64_t(w.rows) * w.columns))
    throw std::invalid_argument("Coherent GPU wire dimensions invalid");
  Layout l; l.request = request;
  l.paths = (l.request + sizeof(RequestWire) + 15) & ~UINT64_C(15);
  l.samples = l.paths + w.paths * sizeof(CoherentReduction::Path);
  l.beams = l.samples + w.samples * sizeof(std::complex<double>);
  l.guidedMotion = l.beams + w.beams * sizeof(uint32_t);
  l.activeCells = l.guidedMotion + w.guidedMotion * sizeof(uint32_t);
  l.cells = (l.activeCells + w.activeCells * sizeof(uint32_t) + 7) & ~UINT64_C(7);
  const uint64_t outputs = w.activeCells ? w.activeCells : uint64_t(w.rows) * w.columns;
  l.bytes = l.cells + outputs * sizeof(CellWire);
  if (l.bytes > mappingBytes) throw std::invalid_argument("Coherent GPU mapping capacity exceeded");
  return l;
}
struct BatchWire {
  uint32_t count = 0, reserved = 0;
  std::array<uint64_t, 3> request{};
  std::array<uint32_t, 3> status{};
  CoherentReduction::Statistics statistics{};
};
static_assert(std::is_trivially_copyable<BatchWire>::value);
// Direct FIR adds one independently validated native source pool before the
// existing bank records. No process-local handles or prepared samples cross IPC.
// Preserve operation 4 for spatial projection and reserved operation 5 for compact return.
inline constexpr uint32_t directFirOperation = 6;
inline constexpr uint64_t directFirCapability = UINT64_C(1) << 32;
static_assert(directFirOperation != compactReturnOperation);
static_assert((directFirCapability & compactReturnCapability) == 0);
struct DirectWire {
  uint64_t generation = 0, spans = 0, sources = 0, coefficients = 0;
  std::array<uint32_t, 3> prefixes{};
  CoherentReduction::DirectFirStatistics statistics{};
};
static_assert(sizeof(CoherentReduction::DirectFirSpan) == 16 &&
  std::is_trivially_copyable<CoherentReduction::DirectFirSpan>::value);
inline constexpr uint64_t batchData = (sizeof(Header) + sizeof(BatchWire) + 15) & ~UINT64_C(15);
struct DirectLayout { uint64_t spans, sources, coefficients, end; };
inline DirectWire directDescriptor(const CoherentReduction::DirectFirInput& input) {
  return {input.generation, input.spans.size(), input.sources.size(), input.coefficients.size(), input.samplePrefixes, {}};
}
inline DirectLayout directLayout(const DirectWire& w) {
  if (!w.generation || !w.spans || w.spans > mappingBytes / 16 || w.sources > mappingBytes / 16 ||
      w.coefficients > mappingBytes / 16) throw std::invalid_argument("Coherent direct wire dimensions invalid");
  DirectLayout l{};
  l.spans = (batchData + sizeof(DirectWire) + 15) & ~UINT64_C(15);
  l.sources = l.spans + w.spans * sizeof(CoherentReduction::DirectFirSpan);
  l.coefficients = l.sources + w.sources * sizeof(std::complex<double>);
  l.end = l.coefficients + w.coefficients * sizeof(std::complex<double>);
  if (l.end > mappingBytes) throw std::invalid_argument("Coherent direct mapping capacity exceeded");
  return l;
}
inline RequestWire descriptor(const CoherentReduction::Request& r);
inline std::vector<Layout> batchLayout(const CoherentReduction::Batch& requests,
    const CoherentReduction::DirectFirInput* direct = nullptr) {
  if (direct) CoherentReduction::validateDirectBatch(requests, *direct);
  else CoherentReduction::validateBatch(requests);
  std::vector<Layout> result;
  uint64_t offset = direct ? directLayout(directDescriptor(*direct)).end : batchData;
  for (const auto* request : requests) {
    result.push_back(layout(descriptor(*request), offset));
    offset = (result.back().bytes + 15) & ~UINT64_C(15);
  }
  return result;
}
inline RequestWire descriptor(const CoherentReduction::Request& r) {
  RequestWire w;
  w.abi = r.abi; w.rows = r.rows; w.columns = r.columns; w.depth = r.depth; w.trials = r.phaseTrials;
  w.paths = r.pathValues().size(); w.samples = r.sampleValues().size();
  w.beamCount = r.beamCount; w.beams = r.beamValues().size();
  w.guidedMotion = r.guideValues().size();
  w.activeCells = r.activeValues().size();
  w.minimumCoherence = r.minimumCoherence; w.rootDepth = r.rootDepth;
  w.offsets = r.offsetsHz; w.residual = r.residualPhase;
  return w;
}
inline bool validCell(const CellWire& c, const CoherentReduction::Request& r) {
  // reserved==1 is a per-cell request for canonical CPU recomputation. It is
  // not a malformed whole-bank result; the parent repairs it before commit.
  if (c.valid > 1 || c.reserved > 1) return false;
  if (c.reserved == 1) return true;
  if (!c.valid) return true;
  return std::isfinite(c.amplitude.real()) && std::isfinite(c.amplitude.imag()) &&
    std::isfinite(c.coherence) && c.coherence >= r.minimumCoherence && c.coherence <= 1 &&
    std::isfinite(c.phaseOffsetHz) && std::isfinite(c.whiteNoiseGain) && c.whiteNoiseGain > 0;
}
inline bool expandCompact(const CompactCell& packed, const CoherentReduction::Request& request, CellWire& cell) {
  const uint32_t trial = packed.trialAndRepair & UINT32_C(0x7fffffff);
  cell = {packed.amplitude, packed.coherence, 0, 0, 0, 0, 0, packed.trialAndRepair >> 31u};
  if (packed.path != UINT32_MAX) {
    const auto paths = request.pathValues();
    if (packed.path >= paths.size() || trial >= request.phaseTrials) return false;
    const auto& path = paths[packed.path];
    cell.phaseOffsetHz = request.offsetsHz[trial];
    cell.whiteNoiseGain = path.whiteNoiseGain;
    cell.delayMotion = path.delayMotion;
    cell.dopplerMotion = path.dopplerMotion;
    cell.valid = 1;
  } else if (trial != 0) return false;
  return validCell(cell, request);
}
} // namespace blah2::integration::coherent_gpu

namespace blah2::integration::coherent_gpu {
struct ProjectionWire {
  uint32_t abi = CoherentReduction::backendAbi, channels = 0;
  uint64_t epoch = 0, sequence = 0, sources = 0, weights = 0, profiles = 0, points = 0;
  std::array<uint64_t, 8> firstSamples{}, endSamples{};
  std::array<CoherentReduction::ProjectionSourceSlice, 8> sourceSlices{};
  uint32_t sourceSliceCount = 0, sourcePayloadMask = 0;
};
struct ProjectionReceipt {
  uint64_t sourceUploadBytes = 0, sourceReuseBytes = 0, sourceResidentBytes = 0, sourceVerificationBytes = 0;
  uint32_t retainedSourceMask = 0, accountingAvailable = 0, cacheMiss = 0, reserved = 0;
};
struct ProjectionLayout {
  uint64_t request = sizeof(Header), sources = 0, weights = 0, profiles = 0, points = 0, cells = 0, receipt = 0, bytes = 0;
};
inline ProjectionWire descriptor(const CoherentReduction::ProjectionRequest& request) {
  ProjectionWire wire; wire.channels = request.channels; wire.epoch = request.epoch; wire.sequence = request.sequence;
  wire.firstSamples = request.firstSamples; wire.endSamples = request.endSamples;
  wire.sourceSlices = request.sourceSlices; wire.sourceSliceCount = request.sourceSliceCount;
  wire.sourcePayloadMask = request.sourcePayloadMask;
  wire.sources = request.sourceValues().size(); wire.weights = request.weightValues().size();
  wire.profiles = request.profileValues().size(); wire.points = request.pointValues().size(); return wire;
}
inline ProjectionLayout projectionLayout(const ProjectionWire& wire) {
  if (wire.abi != CoherentReduction::backendAbi || !wire.channels || wire.channels > 8 ||
      wire.sources > CoherentReduction::maximumBytes / 16 || wire.weights > CoherentReduction::maximumBytes / 16 ||
      wire.profiles > CoherentReduction::maximumBytes / sizeof(CoherentReduction::ProjectionProfile) ||
      wire.points > CoherentReduction::maximumBytes / sizeof(CoherentReduction::ProjectionPoint))
    throw std::invalid_argument("Coherent projection wire invalid");
  ProjectionLayout result;
  result.sources = (result.request + sizeof(ProjectionWire) + 15) & ~UINT64_C(15);
  result.weights = result.sources + wire.sources * 16;
  result.profiles = result.weights + wire.weights * 16;
  result.points = result.profiles + wire.profiles * sizeof(CoherentReduction::ProjectionProfile);
  result.cells = result.points + wire.points * sizeof(CoherentReduction::ProjectionPoint);
  result.receipt = result.cells + wire.points * sizeof(CoherentReduction::ProjectionCell);
  result.bytes = result.receipt + sizeof(ProjectionReceipt);
  if (result.bytes > mappingBytes) throw std::invalid_argument("Coherent projection mapping exceeded");
  return result;
}
inline bool validProjectionCell(const CoherentReduction::ProjectionCell& cell) {
  return cell.reserved == 0 && cell.repair <= 1 && (cell.repair ||
    (std::isfinite(cell.value.real()) && std::isfinite(cell.value.imag())));
}
} // namespace blah2::integration::coherent_gpu

namespace blah2::integration::coherent_gpu {
// Parent-only immutable acknowledgements, scoped to one worker lifetime. The
// public request owns mutable vectors, so seals alone cannot justify omission.
// Exact byte comparison detects same-token rebinding before touching transport.
class ProjectionSourceAcknowledgements {
  using Reduction = CoherentReduction;
  struct Entry {
    Reduction::ProjectionSourceSlice identity;
    std::shared_ptr<const std::vector<std::complex<double>>> bytes;
  };
  std::vector<Entry> entries_;
public:
  static constexpr uint64_t maximumSnapshotBytes = 32ULL << 20;
  void clear() noexcept { entries_.clear(); }
  uint64_t bytes() const {
    uint64_t result = 0; for (const auto& entry : entries_) result += entry.bytes->size() * 16; return result;
  }
  uint32_t payloadMask(const Reduction::ProjectionRequest& request, uint64_t* verificationBytes = nullptr) const {
    if (verificationBytes) *verificationBytes = 0;
    request.validate();
    uint32_t mask = (1u << request.sourceSliceCount) - 1u;
    const auto source = request.sourceValues();
    for (uint32_t i = 0; i < request.sourceSliceCount; ++i) for (const auto& entry : entries_)
      if (entry.identity.seal == request.sourceSlices[i].seal) {
        const auto& slice = request.sourceSlices[i];
        if (!slice.sameSource(entry.identity) || entry.bytes->size() != slice.samples)
          throw std::invalid_argument("Coherent projection acknowledged source identity was rebound");
        if (verificationBytes) *verificationBytes += slice.samples * 16;
        if (std::memcmp(entry.bytes->data(), source.data() + slice.sourceOffset, slice.samples * 16))
          throw std::invalid_argument("Coherent projection acknowledged source was rebound");
        if (i < Reduction::maximumProjectionRetainedSources) mask &= ~(1u << i);
      }
    return mask;
  }
  // Called only after the matching successful fence/readback and validated
  // receipt. Retire unneeded snapshots before allocation, so old/new live byte
  // storage together stays under the fixed bound. Allocation failure merely
  // disables future omission; it cannot invalidate a completed projection.
  uint64_t remember(const Reduction::ProjectionRequest& request, uint32_t mask) {
    request.validate();
    if (mask & ~((1u << std::min(request.sourceSliceCount, Reduction::maximumProjectionRetainedSources)) - 1u))
      throw std::invalid_argument("Coherent projection acknowledgement mask invalid");
    uint64_t total = 0;
    for (uint32_t i = 0; i < request.sourceSliceCount; ++i) if (mask & (1u << i)) {
      const uint64_t bytes = request.sourceSlices[i].samples * 16;
      if (bytes > maximumSnapshotBytes - total) { clear(); return 0; }
      total += bytes;
    }
    auto retained = [&](const Entry& entry) {
      for (uint32_t i = 0; i < request.sourceSliceCount; ++i)
        if ((mask & (1u << i)) && request.sourceSlices[i].sameSource(entry.identity)) return true;
      return false;
    };
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return !retained(e); }), entries_.end());
    uint64_t copied = 0;
    try {
      entries_.reserve(request.sourceSliceCount);
      for (uint32_t i = 0; i < request.sourceSliceCount; ++i) if (mask & (1u << i)) {
        const auto& slice = request.sourceSlices[i]; bool found = false;
        for (const auto& entry : entries_) if (slice.sameSource(entry.identity)) { found = true; break; }
        if (found) continue;
        auto values = std::make_shared<std::vector<std::complex<double>>>(size_t(slice.samples));
        std::memcpy(values->data(), request.sourceValues().data() + slice.sourceOffset, slice.samples * 16);
        copied += slice.samples * 16;
        entries_.push_back({slice, std::move(values)});
      }
    } catch (const std::bad_alloc&) { clear(); }
    return copied;
  }
};
} // namespace blah2::integration::coherent_gpu
