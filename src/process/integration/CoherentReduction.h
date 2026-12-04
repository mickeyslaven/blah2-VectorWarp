#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace blah2::integration {

// Execution and bounded immutable transport caching only. CoherentPathEvidence owns histories,
// physical path construction, phase policy, stable ordering and source lineage.
// No detector, calibration, tracker or receiver state crosses this boundary.
struct CoherentReduction {
  static constexpr uint32_t version = 3;
  static constexpr uint32_t backendAbi = 7; // Sealed source-slice acknowledgements; arithmetic remains canonical.
  static constexpr uint64_t maximumBytes = 256ULL << 20;
  static constexpr uint32_t maximumCells = 1u << 20;
  static constexpr uint32_t maximumProjectionRetainedSources = 3;
  enum class Status { completed, unsupported, numericalRejection, unavailable };
  struct Path {
    uint32_t row = 0, first = 0, end = 0;
    int32_t delayMotion = 0, dopplerMotion = 0;
    std::array<int32_t, 8> shift{};
    std::array<uint64_t, 8> source{};
    std::array<std::complex<double>, 8> phase{};
    double whiteNoiseGain = 1;
  };
  struct Cell {
    std::complex<double> amplitude{};
    double coherence = 0, phaseOffsetHz = 0, whiteNoiseGain = 0;
    int32_t delayMotion = 0, dopplerMotion = 0;
    // Integer flags have the same representation in CPU, IPC and GPU output;
    // malformed wire flags never create an invalid C++ bool representation.
    uint32_t valid = 0, reserved = 0;
  };
  static_assert(std::is_trivially_copyable<Cell>::value && std::is_standard_layout<Cell>::value);
  static_assert(sizeof(Cell) == 56 && offsetof(Cell, amplitude) == 0 && offsetof(Cell, coherence) == 16 &&
    offsetof(Cell, phaseOffsetHz) == 24 && offsetof(Cell, whiteNoiseGain) == 32 &&
    offsetof(Cell, delayMotion) == 40 && offsetof(Cell, dopplerMotion) == 44 &&
    offsetof(Cell, valid) == 48 && offsetof(Cell, reserved) == 52, "Coherent cell wire layout changed");
  template<class T> struct View {
    const T* pointer = nullptr; size_t count = 0;
    const T* data() const { return pointer; }
    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    const T* begin() const { return pointer; }
    const T* end() const { return pointer ? pointer + count : nullptr; }
    const T& operator[](size_t i) const { return pointer[i]; }
    const T& front() const { return pointer[0]; }
    const T& back() const { return pointer[count - 1]; }
    void validate() const {
      if ((count && !pointer) || (pointer && uintptr_t(pointer) % alignof(T)))
        throw std::invalid_argument("Coherent borrowed storage alignment invalid");
    }
  };
  // Optional preparation capability; physical path/guide ownership remains
  // with CoherentPathEvidence. Each synchronous request owns immutable bytes.
  struct ProjectionProfile {
    uint64_t source = 0;
    uint32_t channelStride = 0, taps = 0; // 0: direct sample; 16: ordered FIR.
    int32_t first = 0;
    uint32_t reserved = 0;
    std::array<std::complex<double>, 16> coefficients{};
  };
  struct ProjectionPoint {
    uint32_t profile = 0, column = 0, weightBase = 0, reserved = 0;
    std::complex<double> phase{1, 0};
  };
  struct ProjectionCell {
    std::complex<double> value{};
    uint32_t repair = 0, reserved = 0;
  };
  static_assert(sizeof(ProjectionProfile) == 280 && sizeof(ProjectionPoint) == 32 &&
    sizeof(ProjectionCell) == 24, "Projection wire layout differs");
  // Immutable FP64 row slice, sealed by its canonical frame owner. Seals and
  // generations are never reused in the parent process; worker acknowledgements
  // are scoped to the existing nonce/transaction lifetime, never raw pointers.
  struct ProjectionSourceSlice {
    uint64_t seal = 0, generation = 0, epoch = 0, sequence = 0;
    uint64_t firstSample = 0, endSample = 0, sourceOffset = 0, samples = 0;
    uint32_t firstRow = 0, rows = 0, columns = 0, channels = 0;
    bool operator==(const ProjectionSourceSlice& b) const {
      return seal == b.seal && generation == b.generation && epoch == b.epoch &&
        sequence == b.sequence && firstSample == b.firstSample && endSample == b.endSample &&
        sourceOffset == b.sourceOffset && samples == b.samples && firstRow == b.firstRow &&
        rows == b.rows && columns == b.columns && channels == b.channels;
    }
    bool sameSource(const ProjectionSourceSlice& b) const {
      auto a = *this, other = b; a.sourceOffset = other.sourceOffset = 0;
      return a == other; // Age/order may change, but every immutable source field must match.
    }
  };
  static_assert(sizeof(ProjectionSourceSlice) == 80, "Projection source slice layout differs");
  struct ProjectionRequest {
    uint32_t channels = 0;
    uint64_t epoch = 0, sequence = 0;
    std::array<ProjectionSourceSlice, 8> sourceSlices{};
    uint32_t sourceSliceCount = 0, sourcePayloadMask = 0;
    std::array<uint64_t, 8> firstSamples{}, endSamples{};
    std::vector<std::complex<double>> sourceSamples, weights;
    std::vector<ProjectionProfile> profiles;
    std::vector<ProjectionPoint> points;
    View<std::complex<double>> borrowedSource, borrowedWeights;
    View<ProjectionProfile> borrowedProfiles;
    View<ProjectionPoint> borrowedPoints;
    View<std::complex<double>> sourceValues() const { return borrowedSource.pointer || borrowedSource.count ? borrowedSource : View<std::complex<double>>{sourceSamples.data(), sourceSamples.size()}; }
    View<std::complex<double>> weightValues() const { return borrowedWeights.pointer || borrowedWeights.count ? borrowedWeights : View<std::complex<double>>{weights.data(), weights.size()}; }
    View<ProjectionProfile> profileValues() const { return borrowedProfiles.pointer || borrowedProfiles.count ? borrowedProfiles : View<ProjectionProfile>{profiles.data(), profiles.size()}; }
    View<ProjectionPoint> pointValues() const { return borrowedPoints.pointer || borrowedPoints.count ? borrowedPoints : View<ProjectionPoint>{points.data(), points.size()}; }
    uint64_t bytes() const { return descriptorBytes(sourceValues().size()); }
    void validate() const { validateDescriptors(sourceValues().size()); }
    // The producer owns the samples. Normal backends still demand their
    // actual owned or borrowed source through validate().
    uint64_t validateResidentDescriptors(uint64_t sourceCount) const {
      if (!sourceSamples.empty() || borrowedSource.pointer || borrowedSource.count)
        throw std::invalid_argument("Resident geometry unexpectedly carries source data");
      validateDescriptors(sourceCount);
      return descriptorBytes(sourceCount);
    }
    template<class PointRange>
    uint64_t validateDerivedResidentDescriptors(uint64_t sourceCount, const PointRange& point) const {
      if (!sourceSamples.empty() || borrowedSource.pointer || borrowedSource.count ||
          !points.empty() || borrowedPoints.pointer || borrowedPoints.count)
        throw std::invalid_argument("Derived projection has a second point or source owner");
      validateDescriptorRange(sourceCount,point);
      return descriptorBytes(sourceCount,point.size());
    }
  private:
    uint64_t descriptorBytes(uint64_t sourceCount) const {
      return descriptorBytes(sourceCount,pointValues().size());
    }
    uint64_t descriptorBytes(uint64_t sourceCount, size_t pointCount) const {
      // Bound counts before multiplication/addition or dereferencing borrowed
      // storage. Each contribution is now <= maximumBytes, so summing is safe.
      if (sourceCount > maximumBytes / 16 || weightValues().size() > maximumBytes / 16 ||
          profileValues().size() > maximumBytes / sizeof(ProjectionProfile) ||
          pointCount > maximumBytes / (sizeof(ProjectionPoint) + sizeof(ProjectionCell))) return maximumBytes + 1;
      return sizeof(ProjectionRequest) + sourceCount * uint64_t(16) + weightValues().size() * uint64_t(16) +
        profileValues().size() * uint64_t(sizeof(ProjectionProfile)) +
        pointCount * uint64_t(sizeof(ProjectionPoint) + sizeof(ProjectionCell));
    }
    void validateDescriptors(uint64_t sourceCount) const {
      validateDescriptorRange(sourceCount,pointValues());
    }
    template<class PointRange>
    void validateDescriptorRange(uint64_t sourceCount, const PointRange& point) const {
      borrowedSource.validate(); borrowedWeights.validate(); borrowedProfiles.validate(); borrowedPoints.validate();
      if ((borrowedSource.pointer && !sourceSamples.empty()) || (borrowedWeights.pointer && !weights.empty()) ||
          (borrowedProfiles.pointer && !profiles.empty()) || (borrowedPoints.pointer && !points.empty()) ||
          !channels || channels > 8 || descriptorBytes(sourceCount,point.size()) > maximumBytes)
        throw std::invalid_argument("Coherent projection ownership/capacity invalid");
      const auto weight = weightValues();
      const auto profile = profileValues();
      const auto finite = [](std::complex<double> z) { return std::isfinite(z.real()) && std::isfinite(z.imag()); };
      for (size_t age = 0; age < firstSamples.size(); ++age)
        if (endSamples[age] < firstSamples[age]) throw std::invalid_argument("Coherent projection provenance invalid");
      for (const auto z : weight) if (!finite(z)) throw std::invalid_argument("Coherent projection weight invalid");
      for (const auto& p : profile) {
        if (p.reserved || (p.taps != 0 && p.taps != 16) || !p.channelStride)
          throw std::invalid_argument("Coherent projection profile invalid");
        if (p.taps) for (const auto z : p.coefficients)
          if (!finite(z)) throw std::invalid_argument("Coherent projection coefficient invalid");
      }
      for (const auto& p : point) {
        if (p.reserved || p.profile >= profile.size() || !finite(p.phase) ||
            uint64_t(p.weightBase) + channels > weight.size())
          throw std::invalid_argument("Coherent projection point invalid");
        const auto& f = profile[p.profile];
        const int64_t first = int64_t(p.column) + (f.taps ? f.first : 0);
        const int64_t last = first + (f.taps ? f.taps - 1 : 0);
        if (first < 0 || last < first || uint64_t(last) >= f.channelStride ||
            f.source >= sourceCount || uint64_t(channels - 1) * f.channelStride + uint64_t(last) >= sourceCount - f.source)
          throw std::invalid_argument("Coherent projection source span invalid");
      }
      if (sourceSliceCount > sourceSlices.size() ||
          sourcePayloadMask & ~((1u << sourceSliceCount) - 1u))
        throw std::invalid_argument("Coherent projection source mask invalid");
      uint64_t nextSource = 0;
      for (uint32_t i = 0; i < sourceSliceCount; ++i) {
        const auto& slice = sourceSlices[i];
        if (!slice.seal || !slice.generation || slice.epoch != epoch || slice.sequence > sequence ||
            slice.firstSample != firstSamples[i] || slice.endSample != endSamples[i] ||
            slice.endSample <= slice.firstSample || slice.channels != channels || !slice.rows || !slice.columns ||
            uint64_t(slice.rows) * slice.columns > maximumBytes / (16 * channels) ||
            slice.samples != uint64_t(slice.rows) * slice.columns * channels ||
            slice.sourceOffset != nextSource || slice.samples > sourceCount - nextSource ||
            (i && (slice.generation != sourceSlices[0].generation ||
              slice.sequence >= sourceSlices[i - 1].sequence || slice.firstSample >= sourceSlices[i - 1].firstSample)) ||
            uint64_t(slice.firstRow) + slice.rows > UINT32_MAX)
          throw std::invalid_argument("Coherent projection source seal geometry invalid");
        for (uint32_t j = 0; j < i; ++j)
          if (slice.seal == sourceSlices[j].seal)
            throw std::invalid_argument("Coherent projection duplicate source seal");
        nextSource += slice.samples;
      }
      if (sourceSliceCount && nextSource != sourceCount)
        throw std::invalid_argument("Coherent projection source seals do not partition input");
      // Only referenced profiles constrain a sealed source row. A GPU slot
      // remap must never let one age's channels/taps cross into another age.
      if (sourceSliceCount) for (const auto& p : point) {
        const auto& f = profile[p.profile]; bool enclosed = false;
        for (uint32_t i = 0; i < sourceSliceCount; ++i) {
          const auto& slice = sourceSlices[i];
          if (f.source < slice.sourceOffset || f.source >= slice.sourceOffset + slice.samples) continue;
          const uint64_t relative = f.source - slice.sourceOffset;
          const uint64_t last = uint64_t(int64_t(p.column) + (f.taps ? f.first + int32_t(f.taps) - 1 : 0));
          enclosed = f.channelStride == slice.columns && relative % (uint64_t(channels) * slice.columns) == 0 &&
            uint64_t(channels - 1) * f.channelStride + last < slice.samples - relative;
          break;
        }
        if (!enclosed) throw std::invalid_argument("Coherent projection footprint crosses sealed row");
      }
      // Unused halo values need not be finite. The backend checks only taps
      // selected by points and requests exact CPU repair on an exception.
    }
  };
  struct ProjectionResult {
    Status status = Status::unsupported;
    std::vector<ProjectionCell> cells;
    uint32_t retainedSourceMask = 0, sourceAccountingAvailable = 0, sourceCacheMiss = 0, sourceRetries = 0;
    uint64_t sourceUploadBytes = 0, sourceReuseBytes = 0, sourceResidentBytes = 0, sourceIpcBytes = 0, sourceSnapshotBytes = 0, sourceVerificationBytes = 0, sourceParentVerificationBytes = 0, sourceSnapshotCopiedBytes = 0;
  };
  static std::complex<double> projectPointScalar(const ProjectionRequest& request, const ProjectionPoint& point) {
    if (request.sourceSliceCount && request.sourcePayloadMask != ((1u << request.sourceSliceCount) - 1u))
      throw std::invalid_argument("Scalar projection requires complete source payload");
    const auto source = request.sourceValues(); const auto weights = request.weightValues();
    const auto& profile = request.profileValues()[point.profile];
    std::complex<double> value{};
    for (uint32_t channel = 0; channel < request.channels; ++channel) {
      const uint64_t base = profile.source + uint64_t(channel) * profile.channelStride;
      std::complex<double> sampled{};
      if (!profile.taps) sampled = source[base + point.column];
      else {
        for (uint32_t tap = 0; tap < profile.taps; ++tap) {
          const auto z = source[base + uint64_t(int64_t(point.column) + profile.first + tap)];
          if (!std::isfinite(z.real()) || !std::isfinite(z.imag()))
            throw std::invalid_argument("Complex interpolation input is not finite");
          sampled += z * profile.coefficients[tap];
        }
        if (!std::isfinite(sampled.real()) || !std::isfinite(sampled.imag()))
          throw std::invalid_argument("Complex interpolation result is not finite");
      }
      value += weights[point.weightBase + channel] * sampled;
    }
    return value * point.phase;
  }
  struct DirectFirSpan {
    uint32_t sourceFirstTap, destination, count, coefficientBase;
  };
  struct DirectFirInput {
    uint64_t generation = 0;
    View<DirectFirSpan> spans;
    View<std::complex<double>> sources, coefficients;
    std::array<uint32_t, 3> samplePrefixes{};
    uint64_t bytes() const {
      return uint64_t(spans.size()) * sizeof(DirectFirSpan) +
        uint64_t(sources.size() + coefficients.size()) * sizeof(std::complex<double>);
    }
  };
  struct Request {
    uint32_t abi = version, rows = 0, columns = 0, depth = 0, phaseTrials = 0, beamCount = 0;
    double minimumCoherence = 0, rootDepth = 0;
    // Phase trial order is explicit: zero, negative endpoint through -1, then
    // positive bins. Backends must not reorder equal maxima.
    std::array<double, 16> offsetsHz{};
    std::array<std::array<std::complex<double>, 8>, 16> residualPhase{};
    std::vector<Path> paths; // Canonical row, Doppler-motion, delay-motion order.
    std::vector<std::complex<double>> samples; // Complete immutable source rows.
    // Optional canonical beam identity at each packed sample. Equal nonzero
    // identity is required across the entire selected integer-motion path.
    std::vector<uint32_t> beams;
    // Optional one-word-per-output-cell motion guide. Low bytes are signed
    // delay/Doppler motion; bit 16 marks an unsupported power cell. The GPU
    // still receives canonical path spans and merely skips nonmatching paths
    // before source loads.
    std::vector<uint32_t> guidedMotion;
    // Optional ordered dense-cell indices. The reducer dispatches and returns
    // only these cells; the canonical owner expands them before admission.
    // This removes empty array-beam histories from GPU work/readback without
    // changing a single evaluated statistic or its dense map identity.
    std::vector<uint32_t> activeCells;
    // Worker-local views into its validated, immutable IPC request. The caller
    // owns the mapping through the completed fence/readback. No pointer is sent
    // over the wire or retained by the backend after this synchronous call.
    View<Path> borrowedPaths;
    View<std::complex<double>> borrowedSamples;
    View<uint32_t> borrowedBeams;
    View<uint32_t> borrowedGuidedMotion;
    View<uint32_t> borrowedActiveCells;
    Cell* outputCells = nullptr; size_t outputCount = 0;
    View<Path> pathValues() const { return borrowedPaths.pointer || borrowedPaths.count ? borrowedPaths : View<Path>{paths.data(), paths.size()}; }
    View<std::complex<double>> sampleValues() const {
      return borrowedSamples.pointer || borrowedSamples.count ? borrowedSamples : View<std::complex<double>>{samples.data(), samples.size()};
    }
    View<uint32_t> beamValues() const { return borrowedBeams.pointer || borrowedBeams.count ? borrowedBeams : View<uint32_t>{beams.data(), beams.size()}; }
    View<uint32_t> guideValues() const { return borrowedGuidedMotion.pointer || borrowedGuidedMotion.count ?
      borrowedGuidedMotion : View<uint32_t>{guidedMotion.data(), guidedMotion.size()}; }
    View<uint32_t> activeValues() const { return borrowedActiveCells.pointer || borrowedActiveCells.count ?
      borrowedActiveCells : View<uint32_t>{activeCells.data(), activeCells.size()}; }
    uint64_t outputCellsCount() const { const auto active = activeValues();
      return active.empty() ? uint64_t(rows) * columns : active.size(); }

    uint64_t bytes() const { return bytesForSamples(sampleValues().size()); }
    uint64_t bytesForSamples(uint64_t count) const {
      return count * sizeof(std::complex<double>) + uint64_t(beamValues().size()) * sizeof(uint32_t) +
        uint64_t(guideValues().size() + activeValues().size()) * sizeof(uint32_t) +
        uint64_t(pathValues().size()) * sizeof(Path) +
        outputCellsCount() * sizeof(Cell) + sizeof(Request);
    }
    // A resident producer separately proves finite values and pins the real
    // device generation through execution. This entry checks original metadata
    // and declared extent; it does not certify source content or device ownership.
    void validateResidentMetadata(uint64_t sampleCount) const {
      if (!samples.empty() || borrowedSamples.pointer || borrowedSamples.count)
        throw std::invalid_argument("Resident sample metadata cannot also own host samples");
      validateWithSamples(sampleCount, [] {});
    }
    void validate() const {
      const auto source = sampleValues();
      validateWithSamples(source.size(), [&] {
        for (auto value : source) if (!std::isfinite(value.real()) || !std::isfinite(value.imag()))
          throw std::invalid_argument("Coherent reduction sample is nonfinite");
      });
    }
  private:
    template<class CheckFinite> void validateWithSamples(uint64_t sampleCount, const CheckFinite& checkFinite) const {
      borrowedPaths.validate(); borrowedSamples.validate(); borrowedBeams.validate(); borrowedGuidedMotion.validate(); borrowedActiveCells.validate();
      if ((borrowedPaths.pointer && !paths.empty()) || (borrowedSamples.pointer && !samples.empty()) ||
          (borrowedBeams.pointer && !beams.empty()) || (borrowedGuidedMotion.pointer && !guidedMotion.empty()) ||
          (borrowedActiveCells.pointer && !activeCells.empty()) ||
          (outputCells ? outputCount != outputCellsCount() || uintptr_t(outputCells) % alignof(Cell) : outputCount != 0))
        throw std::invalid_argument("Coherent borrowed storage ownership invalid");
      const auto paths = pathValues(); const auto beams = beamValues();
      const auto guide = guideValues(); const auto active = activeValues();
      const auto finite = [](std::complex<double> value) {
        return std::isfinite(value.real()) && std::isfinite(value.imag());
      };
      if (abi != version || !rows || !columns || uint64_t(rows) * columns > maximumCells ||
          (depth != 2 && depth != 4 && depth != 8) ||
          (phaseTrials != 1 && phaseTrials != 2 * depth) ||
          beamCount > 360 || (beamCount ? beams.size() != sampleCount : !beams.empty()) ||
          (!guide.empty() && guide.size() != uint64_t(rows) * columns) ||
          !std::isfinite(minimumCoherence) || minimumCoherence < 0 || minimumCoherence > 1 ||
          rootDepth != std::sqrt(double(depth)) ||
          sampleCount > maximumBytes / sizeof(samples.front()) ||
          paths.size() > maximumBytes / sizeof(paths.front()) || bytesForSamples(sampleCount) > maximumBytes)
        throw std::invalid_argument("Coherent reduction capability dimensions or precision contract invalid");
      for (uint32_t trial = 0; trial < phaseTrials; ++trial) {
        if (!std::isfinite(offsetsHz[trial]))
          throw std::invalid_argument("Coherent reduction residual frequency invalid");
        for (uint32_t age = 0; age < depth; ++age)
          if (!finite(residualPhase[trial][age]))
            throw std::invalid_argument("Coherent reduction residual phase invalid");
      }
      for (size_t index = 0; index < paths.size(); ++index) {
        const auto& path = paths[index];
        if (path.row >= rows || path.first >= path.end || path.end > columns ||
            !std::isfinite(path.whiteNoiseGain) || path.whiteNoiseGain <= 0 ||
            (index && (paths[index - 1].row > path.row ||
              (paths[index - 1].row == path.row &&
                (paths[index - 1].dopplerMotion > path.dopplerMotion ||
                  (paths[index - 1].dopplerMotion == path.dopplerMotion &&
                    (paths[index - 1].delayMotion > path.delayMotion ||
                     (paths[index - 1].delayMotion == path.delayMotion &&
                      paths[index - 1].end > path.first))))))))
          throw std::invalid_argument("Coherent reduction path order or support invalid");
        for (uint32_t age = 0; age < depth; ++age)
          if (!finite(path.phase[age]) || path.source[age] > sampleCount ||
              int64_t(path.first) + path.shift[age] < 0 ||
              int64_t(path.end) + path.shift[age] > columns ||
              uint64_t(int64_t(path.end) + path.shift[age]) > sampleCount - path.source[age])
            throw std::invalid_argument("Coherent reduction path sample span invalid");
      }
      checkFinite();
      for (auto beam : beams) if (beam > beamCount)
        throw std::invalid_argument("Coherent reduction beam identity invalid");
      for (auto motion : guide) if (motion & 0xfffe0000u)
        throw std::invalid_argument("Coherent reduction motion guide invalid");
      for (size_t index = 0; index < active.size(); ++index)
        if (active[index] >= uint64_t(rows) * columns ||
            (index && active[index - 1] >= active[index]))
          throw std::invalid_argument("Coherent reduction active-cell order invalid");
    }
  };
  using Batch = std::vector<const Request*>;
  struct Result {
    Status status = Status::unsupported; std::vector<Cell> cells;
    View<Cell> borrowedCells;
    View<Cell> values() const { return borrowedCells.pointer || borrowedCells.count ? borrowedCells : View<Cell>{cells.data(), cells.size()}; }
  };
  struct Statistics {
    uint64_t exchanges = 0, submissions = 0, fences = 0, banks = 0;
    double packingMilliseconds = 0, gpuMilliseconds = 0, readbackMilliseconds = 0;
    double workerPackingMilliseconds = 0, workerReadbackMilliseconds = 0;
    uint64_t ipcInputBytes = 0, workerDecodedInputBytes = 0, deviceUploadBytes = 0,
      deviceReadbackBytes = 0, workerEncodedOutputBytes = 0, ipcOutputBytes = 0;
  };
  static void validateBatch(const Batch& requests) {
    if (requests.empty() || requests.size() > 3) throw std::invalid_argument("Coherent batch count invalid");
    uint64_t bytes = 0;
    for (const auto* request : requests) {
      if (!request) throw std::invalid_argument("Coherent batch request absent");
      request->validate(); bytes += request->bytes();
    }
    if (bytes > maximumBytes) throw std::invalid_argument("Coherent batch capacity exceeded");
  }
  static void validateDirectBatch(const Batch& requests, const DirectFirInput& input) {
    input.sources.validate(); input.coefficients.validate(); input.spans.validate();
    constexpr size_t sampleBytes = sizeof(std::complex<double>);
    if (!input.generation || requests.empty() || requests.size() > 3 || !requests.front() ||
        !requests.front()->columns || input.spans.empty() ||
        input.spans.size() > maximumBytes / sizeof(DirectFirSpan) ||
        input.sources.size() > maximumBytes / sampleBytes || input.coefficients.size() > maximumBytes / sampleBytes)
      throw std::invalid_argument("Coherent FIR source or generation invalid");
    const uint32_t columns = requests.front()->columns;
    const uint64_t extent = uint64_t(columns) * input.spans.size();
    if (input.sources.size() % columns || extent > maximumBytes / sampleBytes || input.samplePrefixes[requests.size() - 1] != extent)
      throw std::invalid_argument("Coherent FIR destination extent invalid");
    for (size_t index = 0; index < input.spans.size(); ++index) {
      const auto& span = input.spans[index];
      const bool copy = span.coefficientBase == UINT32_MAX;
      const uint64_t end = uint64_t(span.sourceFirstTap) + span.count + (copy ? 0u : 15u);
      if (!span.count || span.destination / columns != index ||
          uint64_t(span.destination % columns) + span.count > columns ||
          uint64_t(span.sourceFirstTap % columns) + span.count + (copy ? 0u : 15u) > columns ||
          end > input.sources.size() || (!copy && uint64_t(span.coefficientBase) + 16 > input.coefficients.size()))
        throw std::invalid_argument("Coherent FIR source, coefficients or row support invalid");
    }
    // Each complex product adds two real products. Even 16 terms at the
    // admitted bound stay finite before the reducer can mask an overflow.
    const auto checkValues = [](View<std::complex<double>> values) {
      for (auto value : values)
        if (!(std::abs(value.real()) <= 1e150 && std::abs(value.imag()) <= 1e150))
          throw std::invalid_argument("Coherent FIR source or coefficient exceeds finite input domain");
    };
    checkValues(input.sources); checkValues(input.coefficients);
    uint64_t bytes = input.bytes() + extent * sampleBytes;
    uint32_t previous = 0;
    for (size_t i = 0; i < requests.size(); ++i) {
      const auto* r = requests[i];
      const uint32_t prefix = input.samplePrefixes[i];
      if (!r || r->columns != columns || r->beamCount || !r->sampleValues().empty() ||
          prefix < previous || prefix > extent || prefix % columns)
        throw std::invalid_argument("Coherent FIR bank prefix invalid");
      r->validateResidentMetadata(prefix);
      for (const auto& path : r->pathValues()) for (uint32_t age = 0; age < r->depth; ++age) {
        const uint64_t base = path.source[age];
        if (base % columns || base >= prefix)
          throw std::invalid_argument("Coherent FIR path row base invalid");
        const auto& span = input.spans[base / columns];
        const uint64_t first = base + uint64_t(int64_t(path.first) + path.shift[age]);
        const uint64_t end = base + uint64_t(int64_t(path.end) + path.shift[age]);
        if (first < span.destination || end > uint64_t(span.destination) + span.count)
          throw std::invalid_argument("Coherent FIR path reads outside produced support");
      }
      bytes += r->bytes(); previous = prefix;
    }
    for (size_t i = requests.size(); i < input.samplePrefixes.size(); ++i)
      if (input.samplePrefixes[i]) throw std::invalid_argument("Coherent FIR unused prefix invalid");
    if (bytes > maximumBytes) throw std::invalid_argument("Coherent FIR batch capacity exceeded");
  }
  // Optional module capability. Original request layout and backend ABI remain valid.
  struct DirectFirStatistics {
    uint64_t batches = 0, banks = 0, preparedSamples = 0, inputBytes = 0, reducedReadbackBytes = 0;
    void add(const DirectFirStatistics& other) {
      batches += other.batches; banks += other.banks; preparedSamples += other.preparedSamples;
      inputBytes += other.inputBytes; reducedReadbackBytes += other.reducedReadbackBytes;
    }
  };
  class DirectBackend {
  public:
    virtual ~DirectBackend() = default;
    virtual bool directFirAvailable() const noexcept = 0;
    virtual DirectFirStatistics directFirStatistics() const = 0;
    virtual std::vector<Result> executeDirectBatch(const Batch&, const DirectFirInput&, DirectFirStatistics& receipt) = 0;
  };
  class Backend {
  public:
    virtual ~Backend() = default;
    // False declines only this reduction; unrelated GPU stages stay enabled.
    virtual bool exactFloat64Available() const noexcept = 0;
    virtual bool spatialProjectionAvailable() const noexcept { return false; }
    virtual ProjectionResult projectSpatial(const ProjectionRequest&) { return {}; }
    // Output is staged. Nothing is published unless the complete request is
    // accepted. A precision/tie/threshold ambiguity requests CPU recomputation.
    virtual Status execute(const Request&, std::vector<Cell>&) = 0;
    // Unsupported batch capability declines narrowly; never silently performs
    // multiple synchronous driver exchanges. Canonical CPU admission remains
    // the sole fallback owner.
    virtual std::vector<Result> executeBatch(const Batch& requests) {
      return std::vector<Result>(requests.size());
    }
    virtual Statistics statistics() const { return {}; }
  };
};

} // namespace blah2::integration
