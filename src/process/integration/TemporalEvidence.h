#ifndef TEMPORAL_EVIDENCE_H
#define TEMPORAL_EVIDENCE_H

#include "data/Map.h"
#include "process/integration/EvidenceWorkBudget.h"
#include "../../../core/TrackBeforeDetect.private.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace blah2::integration
{

struct EvidenceLineage
{
  uint64_t epoch = 0;
  uint64_t newestSequence = 0;
  uint8_t depth = 0;
  int8_t delayMotion = 0;
  int8_t dopplerMotion = 0;
  std::array<uint64_t, 8> sequences{};
  // Exact raw-capture intervals when the producer has them.  Generic
  // temporal evidence may leave these zero, but a replay adapter must carry
  // them so confirmation cannot treat overlapping raw IQ as independent CPIs.
  std::array<uint64_t, 8> firstSamples{}, endSamples{};

  std::vector<uint64_t> supportSequences() const
  {
    return {sequences.begin(), sequences.begin() + depth};
  }
};

struct EvidenceMotion
{
  int8_t delay = 0;
  int8_t doppler = 0;
};

// Opt-in replay ablation: every temporal tap in the post-migration map, not
// only the newest output, must lie in this immutable searchable domain. This
// does not constrain raw-CAF support inside migration. Defaults preserve live math.
struct EvidenceSourceDomain
{
  bool enabled = false;
  int minimumDelay = 0;
  double minimumAbsDopplerHz = 0;
  bool allowsDoppler(double hz) const
  { return !enabled || std::abs(hz) >= minimumAbsDopplerHz; }
  bool contains(int delay, double hz) const
  { return !enabled || (delay >= minimumDelay && allowsDoppler(hz)); }
  void validate(const std::deque<int>& delay, const std::deque<double>& doppler,
    uint32_t rows, uint32_t columns) const
  {
    if (!enabled) return;
    if (!std::isfinite(minimumAbsDopplerHz) || minimumAbsDopplerHz < 0 ||
        delay.size() != columns || doppler.size() != rows ||
        std::any_of(doppler.begin(), doppler.end(), [](double hz) { return !std::isfinite(hz); }))
      throw std::invalid_argument("Source domain requires finite explicit axes");
    for (uint32_t column = 1; column < columns; ++column)
      if (int64_t(delay[column]) != int64_t(delay[0]) + column)
        throw std::invalid_argument("Source domain requires contiguous delay bins");
  }
  int firstColumn(const std::deque<int>& delay) const
  { return enabled ? int(std::lower_bound(delay.begin(), delay.end(), minimumDelay) - delay.begin()) : 0; }
};

// Experimental confirmation may credit only disjoint CPI windows. This is
// deliberately stricter than finding one new CPI in a rolling window: one old
// impulse plus fresh background must not manufacture persistence.
class ConfirmationLedger
{
public:
  explicit ConfirmationLedger(std::size_t maximumTracks = 1024,
    uint64_t historyCpis = 256)
    : maximumTracks_(maximumTracks), historyCpis_(historyCpis)
  {
    if (!maximumTracks_ || historyCpis_ < 8)
      throw std::invalid_argument("Confirmation ledger bounds are invalid");
  }

  bool credit(const std::string& track, const EvidenceLineage& lineage)
  {
    if (track.empty() || !lineage.depth || lineage.depth > 8) return false;
    if (lineage.newestSequence != lineage.sequences[0]) return false;
    for (uint32_t index = 1; index < lineage.depth; ++index)
      if (lineage.sequences[index - 1] == 0 ||
          lineage.sequences[index] + 1 != lineage.sequences[index - 1])
        return false;
    auto found = tracks_.find(track);
    if (found == tracks_.end())
    {
      if (tracks_.size() >= maximumTracks_) return false;
      found = tracks_.emplace(track, State{}).first;
    }
    auto& state = found->second;
    if (state.initialized && lineage.epoch < state.epoch) return false;
    if (!state.initialized || state.epoch != lineage.epoch)
    {
      state = State{};
      state.epoch = lineage.epoch;
      state.initialized = true;
    }
    else if (lineage.newestSequence <= state.highWaterSequence) return false;
    const uint64_t floor = lineage.newestSequence > historyCpis_ ?
      lineage.newestSequence - historyCpis_ : 0;
    for (auto iterator = state.credited.begin();
         iterator != state.credited.end();)
      if (*iterator < floor) iterator = state.credited.erase(iterator);
      else ++iterator;
    const auto support = lineage.supportSequences();
    if (std::any_of(support.begin(), support.end(), [&](uint64_t sequence) {
          return state.credited.count(sequence) != 0;
        }))
      return false;
    const bool hasRanges = lineage.firstSamples[0] || lineage.endSamples[0];
    if (hasRanges)
    {
      for (uint32_t index = 0; index < lineage.depth; ++index)
      {
        const auto first = lineage.firstSamples[index];
        const auto end = lineage.endSamples[index];
        if (end <= first) return false;
        for (const auto& prior : state.ranges)
          if (first < prior.end && prior.first < end) return false;
      }
    }
    state.credited.insert(support.begin(), support.end());
    if (hasRanges)
      for (uint32_t index = 0; index < lineage.depth; ++index)
        state.ranges.push_back({lineage.sequences[index], lineage.firstSamples[index], lineage.endSamples[index]});
    state.ranges.erase(std::remove_if(state.ranges.begin(), state.ranges.end(),
      [&](const State::Range& range) { return range.sequence < floor; }), state.ranges.end());
    state.highWaterSequence = lineage.newestSequence;
    return true;
  }

  void erase(const std::string& track) { tracks_.erase(track); }
  void clear() { tracks_.clear(); }

private:
  struct State
  {
    uint64_t epoch = 0;
    uint64_t highWaterSequence = 0;
    bool initialized = false;
    std::unordered_set<uint64_t> credited;
    struct Range { uint64_t sequence, first, end; };
    std::vector<Range> ranges;
  };
  std::size_t maximumTracks_;
  uint64_t historyCpis_;
  std::unordered_map<std::string, State> tracks_;
};

class TemporalEvidence
{
public:
  enum class Input { complexAmplitude, realPower };
  struct Config
  {
    uint32_t maximumCpis = 8;
    uint32_t delayMotionBins = 2;
    uint32_t dopplerMotionBins = 4;
    double delayDriftPerHz = 0;
    uint32_t beamCount = 0, beamTolerance = UINT32_MAX;
    EvidenceSourceDomain sourceDomain{};
  };

  struct BankResult
  {
    std::string name;
    uint32_t depth = 0;
    bool ready = false;
    std::unique_ptr<Map<std::complex<double>>> map;
    // CFAR consumes the exact FP64 mean, not norm(sqrt(mean)): that extra
    // rounding can reverse a strict threshold decision by one ULP. The map
    // remains an amplitude representation for display/interpolation only.
    std::vector<double> detectorPower;
    // Epoch and CPI window are identical for every cell in a bank. Store them
    // once and retain only the per-cell selected motion.
    EvidenceLineage window;
    std::vector<EvidenceMotion> motion;
    // Empty means every cell is valid. Allocate only if a complete motion
    // path is unavailable; invalid cells are not measured zero-power noise.
    std::vector<uint8_t> validCells;

    EvidenceLineage lineageAt(uint64_t cell) const
    {
      if (!ready || cell >= motion.size() ||
          (!validCells.empty() &&
            (cell >= validCells.size() || !validCells[cell]))) return {};
      auto result = window;
      result.delayMotion = motion[cell].delay;
      result.dopplerMotion = motion[cell].doppler;
      return result;
    }
  };

  struct Result
  {
    std::unique_ptr<Map<std::complex<double>>> map;
    std::shared_ptr<Map<std::complex<double>>> currentMap;
    // 0=current, 1=baseline2, 2=motion2, 3=motion4, 4=motion8.
    std::vector<uint8_t> selectedBank;
    // Separate baseline2/motion2/4/8 banks retain depth-specific CFAR calibration.
    std::array<BankResult, 4> banks;
    uint64_t epoch = 0;
    uint64_t sequence = 0;
    uint32_t availableCpis = 0;
    EvidenceLineage lineageAt(uint64_t cell) const
    {
      if (cell >= selectedBank.size()) return {};
      const auto selected = selectedBank[cell];
      if (selected > 0 && selected <= banks.size())
        return banks[selected - 1].lineageAt(cell);
      return {epoch, sequence, 1, 0, 0, {sequence}};
    }
  };

  // Native geometry and exact admitted support, without any reduced power
  // maps. Sparse causal consumers can share this contract across backends.
  struct PriorGuide {
    uint32_t rows = 0, columns = 0, availableCpis = 0;
    std::deque<int> delay;
    std::deque<double> doppler;
    std::array<EvidenceLineage, 3> windows{};
  };

  PriorGuide priorGuide() const {
    PriorGuide result{rows_, columns_, uint32_t(frames_.size()), delay_, doppler_, {}};
    for (uint32_t index = 0; index < result.windows.size(); ++index) {
      const uint32_t depth = 2u << index;
      if (depth <= frames_.size() && depth <= config_.maximumCpis)
        result.windows[index] = lineage(depth, 0, 0);
    }
    return result;
  }

  TemporalEvidence() : TemporalEvidence(Config{}) {}

  explicit TemporalEvidence(Config config) : config_(config)
  {
    if ((config_.maximumCpis != 2 && config_.maximumCpis != 4 &&
         config_.maximumCpis != 8) ||
        config_.delayMotionBins > 2 || config_.dopplerMotionBins > 16 ||
        !std::isfinite(config_.delayDriftPerHz) || config_.delayDriftPerHz > 0 ||
        (config_.beamTolerance != UINT32_MAX && (!config_.beamCount ||
          config_.beamTolerance > config_.beamCount / 2)))
      throw std::invalid_argument("Temporal evidence configuration invalid");
  }

  void reset()
  {
    frames_.clear();
    rows_ = columns_ = 0;
    delay_.clear();
    doppler_.clear();
  }

  struct PathAudit {
    std::array<double, 8> samples{};
    std::array<uint64_t, 8> cells{};
    double mean = -1;
    bool valid = false;
  };
  // Read-only, bounded fail-path oracle. The reader supplies exact input power
  // and the one-based beam (zero means unknown), not display-map magnitudes.
  template<class Reader>
  PathAudit auditPathWith(uint64_t cell, uint32_t depth, int dr, int dc,
    bool baseline, Reader&& read) const
  {
    PathAudit result;
    if ((depth != 2 && depth != 4 && depth != 8) || depth > frames_.size() ||
        cell >= uint64_t(rows_) * columns_ || dr < -int(config_.dopplerMotionBins) ||
        dr > int(config_.dopplerMotionBins) || dc < -int(config_.delayMotionBins) ||
        dc > int(config_.delayMotionBins) || (baseline && (depth != 2 || dr || dc)))
      return result;
    const uint32_t row = cell / columns_, column = cell % columns_;
    const auto newest = read(0, cell);
    double sum = 0;
    for (uint32_t age = 0; age < depth; ++age) {
      const int rr = int(row) - dr * int(age);
      if (rr < 0 || rr >= int(rows_)) return result;
      const int cc = track_before_detect::delayPathColumn(int(column), dc, age,
        baseline ? 0 : config_.delayDriftPerHz, doppler_[row], doppler_[rr]);
      if (cc < 0 || cc >= int(columns_)) return result;
      if (config_.sourceDomain.enabled && !config_.sourceDomain.contains(delay_[cc], doppler_[rr])) return result;
      const uint64_t source = uint64_t(rr) * columns_ + uint32_t(cc);
      const auto sample = read(age, source);
      if (!std::isfinite(sample.first) || sample.first < 0) return result;
      if (config_.beamTolerance != UINT32_MAX && newest.second && sample.second) {
        if (newest.second > config_.beamCount || sample.second > config_.beamCount) return result;
        const uint32_t delta = newest.second > sample.second ?
          newest.second - sample.second : sample.second - newest.second;
        if (std::min(delta, config_.beamCount - delta) > config_.beamTolerance) return result;
      }
      result.cells[age] = source; result.samples[age] = sample.first;
      sum += sample.first;
    }
    result.valid = std::isfinite(sum);
    if (result.valid) result.mean = sum / depth;
    return result;
  }
  PathAudit auditPath(uint64_t cell, uint32_t depth, int dr, int dc, bool baseline) const
  {
    return auditPathWith(cell, depth, dr, dc, baseline, [&](uint32_t age, uint64_t source) {
      const auto& frame = frames_[frames_.size() - 1 - age];
      return std::make_pair(frame.power[source], frame.beams.empty() ? 0u : frame.beams[source]);
    });
  }

  // Reuse the canonical power/path oracle when a downstream sampler cannot
  // support the original winner. This readout never changes the NC bank.
  template<class Supports>
  std::optional<EvidenceMotion> supportedMotion(uint64_t cell,
      const EvidenceLineage& expected, Supports&& supports) const {
    const uint32_t depth = expected.depth;
    if ((depth != 2 && depth != 4 && depth != 8) || depth > frames_.size() ||
        expected.epoch != frames_.back().epoch || expected.newestSequence != frames_.back().sequence)
      throw std::invalid_argument("Supported motion guide history differs");
    for (uint32_t age = 0; age < depth; ++age)
      if (expected.sequences[age] != frames_[frames_.size() - 1 - age].sequence)
        throw std::invalid_argument("Supported motion guide sequence differs");
    std::optional<EvidenceMotion> selected;
    double best = -1;
    for (int dr = -int(config_.dopplerMotionBins); dr <= int(config_.dopplerMotionBins); ++dr)
      for (int dc = -int(config_.delayMotionBins); dc <= int(config_.delayMotionBins); ++dc) {
        const EvidenceMotion motion{int8_t(dc), int8_t(dr)};
        if (!supports(motion)) continue;
        const auto path = auditPath(cell, depth, dr, dc, false);
        if (path.valid && track_before_detect::temporalPathBetter(path.mean, best, false)) {
          best = path.mean; selected = motion;
        }
      }
    return selected;
  }

  // Retain exact detector input powers once. This is also the ingestion step
  // of the dense CPU implementation; no display magnitude is reconstructed.
  void retain(const Map<std::complex<double>>& map, uint64_t epoch,
    uint64_t sequence, const EvidenceWorkBudget* budget = nullptr,
    const std::vector<uint32_t>* beams = nullptr,
    Input input = Input::complexAmplitude)
  {
    const uint32_t rows = map.rows(), columns = map.cols();
    if (!rows || !columns || (!frames_.empty() &&
        (rows != rows_ || columns != columns_ || map.delay != delay_ ||
         map.doppler != doppler_ || epoch != frames_.back().epoch ||
         sequence != frames_.back().sequence + 1)))
      throw std::invalid_argument(
        "Temporal evidence epoch, sequence, or geometry changed");
    config_.sourceDomain.validate(map.delay, map.doppler, rows, columns);
    rows_ = rows;
    columns_ = columns;
    delay_ = map.delay;
    doppler_ = map.doppler;
    if (config_.delayDriftPerHz)
      track_before_detect::validateDelayDrift(config_.delayDriftPerHz,
        std::vector<double>(doppler_.begin(), doppler_.end()));
    const bool beamGated = config_.beamTolerance != UINT32_MAX;
    if (beamGated && (!beams || beams->size() != uint64_t(rows) * columns ||
        std::any_of(beams->begin(), beams->end(), [&](uint32_t beam) {
          return beam > config_.beamCount;
        })))
      throw std::invalid_argument("Temporal beam history is absent or outside the configured bank");
    Frame current{epoch, sequence,
      std::vector<double>(uint64_t(rows) * columns), beamGated ? *beams : std::vector<uint32_t>{}};
    const auto copyPower = [&](std::size_t row) {
      for (uint32_t column = 0; column < columns; ++column)
      {
        if (budget && column % 32 == 0) budget->check();
        // Sealed replay exports already hold FP64 power. Avoid a sqrt/norm
        // round trip, which can change strict detector decisions by one ULP.
        const auto value = map.data[row][column];
        if (input == Input::realPower && value.imag() != 0)
          throw std::invalid_argument("Temporal power input must be real");
        const double power = input == Input::realPower ? value.real() : std::norm(value);
        if (!(power >= 0) || !std::isfinite(power))
          throw std::invalid_argument("Temporal evidence input is not finite");
        current.power[uint64_t(row) * columns + column] = power;
      }
    };
    if (budget && budget->executor) budget->forEach(rows, copyPower);
    else for (uint32_t row = 0; row < rows; ++row) copyPower(row);
    frames_.push_back(std::move(current));
    while (frames_.size() > config_.maximumCpis) frames_.pop_front();
  }

  Result process(Map<std::complex<double>>& map, uint64_t epoch,
    uint64_t sequence, const EvidenceWorkBudget* budget = nullptr,
    const std::vector<uint32_t>* beams = nullptr,
    Input input = Input::complexAmplitude)
  {
    retain(map, epoch, sequence, budget, beams, input);
    const uint32_t rows = rows_, columns = columns_;
    const bool beamGated = config_.beamTolerance != UINT32_MAX;

    Result result;
    result.epoch = epoch;
    result.sequence = sequence;
    result.availableCpis = static_cast<uint32_t>(frames_.size());
    result.map = makeMap(rows, columns);
    result.selectedBank.resize(uint64_t(rows) * columns, 0);
    const std::array<const char*, 4> names{
      "baseline2", "motion2", "motion4", "motion8"};
    const std::array<uint32_t, 4> depths{2, 2, 4, 8};
    for (std::size_t bank = 0; bank < result.banks.size(); ++bank)
    {
      auto& output = result.banks[bank];
      output.name = names[bank];
      output.depth = depths[bank];
      output.ready = depths[bank] <= frames_.size() &&
        depths[bank] <= config_.maximumCpis;
      if (output.ready)
      {
        output.map = makeMap(rows, columns);
        output.detectorPower.resize(uint64_t(rows) * columns);
        output.window = lineage(output.depth, 0, 0);
        output.motion.resize(uint64_t(rows) * columns);
      }
    }

    std::array<const double*, 8> powerByAge{};
    std::array<const uint32_t*, 8> beamByAge{};
    for (std::size_t age = 0; age < frames_.size(); ++age)
    {
      powerByAge[age] = frames_[frames_.size() - 1 - age].power.data();
      beamByAge[age] = frames_[frames_.size() - 1 - age].beams.data();
    }
    const auto compatible = [&](uint64_t cell, uint32_t age, uint64_t older) {
      if (config_.sourceDomain.enabled && !config_.sourceDomain.contains(
          delay_[older % columns], doppler_[older / columns])) return false;
      if (!beamGated) return true;
      const uint32_t left = beamByAge[0][cell], right = beamByAge[age][older];
      if (!left || !right) return true;
      const uint32_t delta = left > right ? left - right : right - left;
      return std::min(delta, config_.beamCount - delta) <= config_.beamTolerance;
    };
    const uint32_t readyDepth = frames_.size() >= 8 ? 8 : frames_.size() >= 4 ? 4 : 2;
    const bool stationary = !config_.delayMotionBins &&
      !config_.dopplerMotionBins && config_.delayDriftPerHz == 0 && !beamGated &&
      !config_.sourceDomain.enabled;
    const int firstSourceColumn = config_.sourceDomain.firstColumn(delay_);
    if (stationary && result.banks[0].ready) {
      writeStationary(result, powerByAge, rows, columns, budget);
      return result;
    }
    using Metrics = Map<std::complex<double>>::MetricAccumulator;
    Metrics selectedMetrics;
    std::array<Metrics, 4> bankMetrics{};
    const bool parallel = budget && budget->executor;
    // Workers own disjoint rows. Allocate validity before dispatch so a first
    // invalid path cannot resize shared storage; restore the empty/all-valid
    // representation after joining. Metrics still reduce in row-major order.
    if (parallel)
      for (auto& bank : result.banks)
        if (bank.ready) bank.validCells.resize(uint64_t(rows) * columns, 1);
    const auto compute = [&](uint32_t begin, uint32_t end, double* levels) {
    // Visit contiguous columns while preserving each cell's age and path
    // order. Beam compatibility can leave holes: a byte per column retains
    // rejection for the rest of that path without scalar cell/path traversal.
    const bool pathMajor = result.banks[1].ready &&
      uint64_t(columns) * (sizeof(double) + (beamGated ? sizeof(uint8_t) : 0)) <=
        temporalTileScratchBytes / 8;
    const bool hasDrift = config_.delayDriftPerHz != 0;
    std::vector<double> pathSums(pathMajor && readyDepth > 2 ? columns : 0);
    std::vector<uint8_t> pathValid(pathMajor && beamGated && readyDepth > 2 ? columns : 0);
    std::vector<double> age0Normalized;
    std::array<std::array<int, 8>, 33> delayOffsets;
    const int first0 = std::max(0, firstSourceColumn);
    for (uint32_t row = begin; row < end; ++row)
    {
      // The Q16 displacement depends on row/path/age, not delay column or
      // residual delay motion. Compute it once with the scalar oracle. Keep
      // this row-local and bounded (33 paths * 8 ages), with no cached epoch
      // state and no change to power summation order or path tie-breaking.
      if (result.banks[1].ready) {
        if (!hasDrift) {
          if (!std::isfinite(doppler_[row]))
            throw std::invalid_argument("Fractional delay path invalid");
          for (int dr = -int(config_.dopplerMotionBins);
               dr <= int(config_.dopplerMotionBins); ++dr)
            for (uint32_t age = 1; age < readyDepth; ++age) {
              const int rr = int(row) - dr * int(age);
              if (rr < 0 || rr >= int(rows)) break;
              if (!std::isfinite(doppler_[rr]))
                throw std::invalid_argument("Fractional delay path invalid");
            }
        } else {
          // Validate age-0 once per row; its displacement is always zero.
          (void)track_before_detect::delayPathColumn(0, 0, 0,
            config_.delayDriftPerHz, doppler_[row], doppler_[row]);
          for (int dr = -int(config_.dopplerMotionBins);
               dr <= int(config_.dopplerMotionBins); ++dr) {
            const int drIdx = dr + int(config_.dopplerMotionBins);
            delayOffsets[drIdx][0] = 0;
            for (uint32_t age = 1; age < readyDepth; ++age) {
              const int rr = int(row) - dr * int(age);
              if (rr < 0 || rr >= int(rows)) break;
              delayOffsets[drIdx][age] =
                track_before_detect::delayPathColumn(0, 0, age,
                  config_.delayDriftPerHz, doppler_[row], doppler_[rr]);
            }
          }
        }
      }
      if (pathMajor) {
        const uint64_t rowCell = uint64_t(row) * columns;
        for (std::size_t bank = 1; bank < result.banks.size(); ++bank)
          if (result.banks[bank].ready)
            std::fill_n(result.banks[bank].detectorPower.data() + rowCell, columns, -1.);
        const bool rowAllowed = config_.sourceDomain.allowsDoppler(doppler_[row]) &&
          first0 < int(columns);
        if (!rowAllowed) {
          if (budget) budget->check();
        } else {
          // Reuse the identical age-0 row contribution across every (dr, dc)
          // motion hypothesis instead of zeroing scratch buffers and re-adding
          // age-0 for each path. Normalize -0.0 once per row only if present so
          // age0[c] + age1[...] matches (0.0 + age0[c]) + age1[...] bit-for-bit.
          const double* age0 = powerByAge[0] + rowCell;
          bool hasNegativeZero = false;
          for (int column = first0; column < int(columns); ++column) {
            if (std::signbit(age0[column])) { hasNegativeZero = true; break; }
          }
          if (hasNegativeZero) {
            age0Normalized.resize(columns);
            for (int column = first0; column < int(columns); ++column)
              age0Normalized[column] = 0.0 + age0[column];
            age0 = age0Normalized.data();
          }
          auto* best2 = result.banks[1].detectorPower.data() + rowCell;
          auto* motion2 = result.banks[1].motion.data() + rowCell;
          auto* best4 = readyDepth >= 4 ? result.banks[2].detectorPower.data() + rowCell : nullptr;
          auto* motion4 = readyDepth >= 4 ? result.banks[2].motion.data() + rowCell : nullptr;
          auto* best8 = readyDepth >= 8 ? result.banks[3].detectorPower.data() + rowCell : nullptr;
          auto* motion8 = readyDepth >= 8 ? result.banks[3].motion.data() + rowCell : nullptr;
          const auto* newestBeams = beamGated ? beamByAge[0] + rowCell : nullptr;
          for (int dr = -int(config_.dopplerMotionBins);
               dr <= int(config_.dopplerMotionBins); ++dr) {
            const int drIdx = dr + int(config_.dopplerMotionBins);
            uint32_t validAges = 1;
            std::array<const double*, 8> sourceByAge{};
            std::array<const uint32_t*, 8> beamsByAge{};
            for (uint32_t age = 1; age < readyDepth; ++age) {
              const int rr = int(row) - dr * int(age);
              if (rr < 0 || rr >= int(rows)) break;
              if (!config_.sourceDomain.allowsDoppler(doppler_[rr])) break;
              const uint64_t srcRow = uint64_t(rr) * columns;
              sourceByAge[age] = powerByAge[age] + srcRow;
              if (beamGated) beamsByAge[age] = beamByAge[age] + srcRow;
              validAges = age + 1;
            }
            const uint32_t maxDepth = validAges >= 8 ? 8u : validAges >= 4 ? 4u : validAges >= 2 ? 2u : 0u;
            if (!maxDepth) continue;
            const auto* source1 = sourceByAge[1];
            const auto* beams1 = beamsByAge[1];
            const int drift1 = hasDrift ? delayOffsets[drIdx][1] : 0;
            for (int dc = -int(config_.delayMotionBins);
                 dc <= int(config_.delayMotionBins); ++dc) {
              if (budget) budget->check();
              const int shift1 = -dc + drift1;
              int first = std::max(first0, firstSourceColumn - shift1);
              int last = std::min(int(columns), int(columns) - shift1);
              if (first >= last) continue;
              const EvidenceMotion candidateMotion{int8_t(dc), int8_t(dr)};
              // Age 1 (depth 2): initialize directly from age0 + age1, avoiding
              // per-path scratch zero-fill and fusing the depth-2 max update.
              if (beamGated) {
                if (maxDepth == 2) {
                  for (int column = first; column < last; ++column) {
                    const uint32_t left = newestBeams[column], right = beams1[column + shift1];
                    const uint32_t delta = left > right ? left - right : right - left;
                    if (left && right && std::min(delta, config_.beamCount - delta) >
                        config_.beamTolerance) continue;
                    const double mean = (age0[column] + source1[column + shift1]) * 0.5;
                    if (track_before_detect::temporalPathBetter(mean, best2[column], false)) {
                      best2[column] = mean;
                      motion2[column] = candidateMotion;
                    }
                  }
                } else {
                  for (int column = first; column < last; ++column) {
                    const uint32_t left = newestBeams[column], right = beams1[column + shift1];
                    const uint32_t delta = left > right ? left - right : right - left;
                    if (left && right && std::min(delta, config_.beamCount - delta) >
                        config_.beamTolerance) {
                      pathValid[column] = 0;
                    } else {
                      pathValid[column] = 1;
                      const double sum = age0[column] + source1[column + shift1];
                      pathSums[column] = sum;
                      const double mean = sum * 0.5;
                      if (track_before_detect::temporalPathBetter(mean, best2[column], false)) {
                        best2[column] = mean;
                        motion2[column] = candidateMotion;
                      }
                    }
                  }
                }
              } else {
                if (maxDepth == 2) {
                  for (int column = first; column < last; ++column) {
                    const double mean = (age0[column] + source1[column + shift1]) * 0.5;
                    if (track_before_detect::temporalPathBetter(mean, best2[column], false)) {
                      best2[column] = mean;
                      motion2[column] = candidateMotion;
                    }
                  }
                } else {
                  for (int column = first; column < last; ++column) {
                    const double sum = age0[column] + source1[column + shift1];
                    pathSums[column] = sum;
                    const double mean = sum * 0.5;
                    if (track_before_detect::temporalPathBetter(mean, best2[column], false)) {
                      best2[column] = mean;
                      motion2[column] = candidateMotion;
                    }
                  }
                }
              }
              for (uint32_t age = 2; age < maxDepth; ++age) {
                if (budget) budget->check();
                const int shift = -dc * int(age) + (hasDrift ? delayOffsets[drIdx][age] : 0);
                first = std::max(first, firstSourceColumn - shift);
                last = std::min(last, int(columns) - shift);
                if (first >= last) break;
                const auto* source = sourceByAge[age];
                if (age == 3) {
                  // Depth 4: fuse accumulation and bank update; skip writing
                  // scratch back when depth 8 is unreachable for this dr.
                  if (beamGated) {
                    const auto* sourceBeams = beamsByAge[3];
                    if (maxDepth == 4) {
                      for (int column = first; column < last; ++column) {
                        if (!pathValid[column]) continue;
                        const uint32_t left = newestBeams[column], right = sourceBeams[column + shift];
                        const uint32_t delta = left > right ? left - right : right - left;
                        if (left && right && std::min(delta, config_.beamCount - delta) >
                            config_.beamTolerance) continue;
                        const double mean = (pathSums[column] + source[column + shift]) * 0.25;
                        if (track_before_detect::temporalPathBetter(mean, best4[column], false)) {
                          best4[column] = mean;
                          motion4[column] = candidateMotion;
                        }
                      }
                    } else {
                      for (int column = first; column < last; ++column) {
                        if (!pathValid[column]) continue;
                        const uint32_t left = newestBeams[column], right = sourceBeams[column + shift];
                        const uint32_t delta = left > right ? left - right : right - left;
                        if (left && right && std::min(delta, config_.beamCount - delta) >
                            config_.beamTolerance) {
                          pathValid[column] = 0;
                        } else {
                          const double sum = pathSums[column] + source[column + shift];
                          pathSums[column] = sum;
                          const double mean = sum * 0.25;
                          if (track_before_detect::temporalPathBetter(mean, best4[column], false)) {
                            best4[column] = mean;
                            motion4[column] = candidateMotion;
                          }
                        }
                      }
                    }
                  } else if (maxDepth == 4) {
                    for (int column = first; column < last; ++column) {
                      const double mean = (pathSums[column] + source[column + shift]) * 0.25;
                      if (track_before_detect::temporalPathBetter(mean, best4[column], false)) {
                        best4[column] = mean;
                        motion4[column] = candidateMotion;
                      }
                    }
                  } else {
                    for (int column = first; column < last; ++column) {
                      const double sum = pathSums[column] + source[column + shift];
                      pathSums[column] = sum;
                      const double mean = sum * 0.25;
                      if (track_before_detect::temporalPathBetter(mean, best4[column], false)) {
                        best4[column] = mean;
                        motion4[column] = candidateMotion;
                      }
                    }
                  }
                } else if (age == 7) {
                  // Depth 8: final age, no need to write pathSums/pathValid back.
                  if (beamGated) {
                    const auto* sourceBeams = beamsByAge[7];
                    for (int column = first; column < last; ++column) {
                      if (!pathValid[column]) continue;
                      const uint32_t left = newestBeams[column], right = sourceBeams[column + shift];
                      const uint32_t delta = left > right ? left - right : right - left;
                      if (left && right && std::min(delta, config_.beamCount - delta) >
                          config_.beamTolerance) continue;
                      const double mean = (pathSums[column] + source[column + shift]) * 0.125;
                      if (track_before_detect::temporalPathBetter(mean, best8[column], false)) {
                        best8[column] = mean;
                        motion8[column] = candidateMotion;
                      }
                    }
                  } else {
                    for (int column = first; column < last; ++column) {
                      const double mean = (pathSums[column] + source[column + shift]) * 0.125;
                      if (track_before_detect::temporalPathBetter(mean, best8[column], false)) {
                        best8[column] = mean;
                        motion8[column] = candidateMotion;
                      }
                    }
                  }
                } else if (beamGated) {
                  const auto* sourceBeams = beamsByAge[age];
                  for (int column = first; column < last; ++column) {
                    if (!pathValid[column]) continue;
                    const uint32_t left = newestBeams[column], right = sourceBeams[column + shift];
                    const uint32_t delta = left > right ? left - right : right - left;
                    if (left && right && std::min(delta, config_.beamCount - delta) >
                        config_.beamTolerance) pathValid[column] = 0;
                    else pathSums[column] += source[column + shift];
                  }
                } else {
                  for (int column = first; column < last; ++column)
                    pathSums[column] += source[column + shift];
                }
              }
            }
          }
        }
      }
      for (uint32_t column = 0; column < columns; ++column)
      {
        const uint64_t cell = uint64_t(row) * columns + column;
        if (budget && column % 32 == 0) budget->check();
        double selected = powerByAge[0][cell];
        uint8_t selectedBank = 0;
        std::complex<double> selectedAmplitude{};
        std::array<double, 4> bankLevels{};
        if (result.banks[0].ready)
        {
          const bool valid = compatible(cell, 1, cell);
          const double baseline = valid ? .5 * (powerByAge[0][cell] + powerByAge[1][cell]) : 0;
          if (!std::isfinite(baseline))
            throw std::logic_error("Temporal evidence bank is not finite");
          const std::complex<double> baselineAmp{std::sqrt(std::max(0.0, baseline)), 0};
          result.banks[0].map->data[row][column] = baselineAmp;
          result.banks[0].detectorPower[cell] = baseline;
          bankLevels[0] = Metrics::level(baselineAmp);
          if (valid) { if (!levels) bankMetrics[0].addLevel(bankLevels[0]); }
          else {
            auto& validity = result.banks[0].validCells;
            if (validity.empty()) validity.resize(uint64_t(rows) * columns, 1);
            validity[cell] = 0;
          }
          selected = std::max(0.0, baseline);
          selectedAmplitude = baselineAmp;
          selectedBank = 1;
        }
        // A path's 2/4/8-CPI statistics share the same newest-to-oldest
        // prefix. Sum each source sample once, in exactly the former order,
        // and snapshot its mean at each depth. Do not use rolling subtraction:
        // that would change rounding and strict-threshold decisions.
        std::array<double, 3> bestPower{-1, -1, -1};
        std::array<EvidenceMotion, 3> bestMotion{};
        if (!pathMajor && result.banks[1].ready && compatible(cell, 0, cell)) {
          const double age0 = 0.0 + powerByAge[0][cell];
          for (int dr = -int(config_.dopplerMotionBins);
               dr <= int(config_.dopplerMotionBins); ++dr) {
            const int drIdx = dr + int(config_.dopplerMotionBins);
            for (int dc = -int(config_.delayMotionBins);
                 dc <= int(config_.delayMotionBins); ++dc)
            {
              double sum = age0;
              for (uint32_t age = 1; age < readyDepth; ++age)
              {
                const int rr = int(row) - dr * int(age);
                if (rr < 0 || rr >= int(rows)) break;
                const int cc = int(column) - dc * int(age) +
                  (hasDrift ? delayOffsets[drIdx][age] : 0);
                if (cc < 0 || cc >= int(columns)) break;
                if (!compatible(cell, age, uint64_t(rr) * columns + uint32_t(cc))) break;
                sum += powerByAge[age][uint64_t(rr) * columns + uint32_t(cc)];
                const uint32_t depth = age + 1;
                if (depth == 2 || depth == 4 || depth == 8) {
                  const std::size_t bank = depth == 2 ? 0 : depth == 4 ? 1 : 2;
                  const double mean = sum / depth;
                  if (track_before_detect::temporalPathBetter(mean, bestPower[bank], false)) {
                    bestPower[bank] = mean;
                    bestMotion[bank] = {int8_t(dc), int8_t(dr)};
                  }
                }
              }
            }
          }
        }
        for (std::size_t bank = 1; bank < result.banks.size(); ++bank)
        {
          auto& output = result.banks[bank];
          if (!output.ready) continue;
          double best = pathMajor ? output.detectorPower[cell] : bestPower[bank - 1];
          // Fractional drift can leave every complete path outside the map.
          // Retain a finite placeholder, but exclude it from metrics, CFAR,
          // and lineage rather than treating it as measured background.
          if (best < 0) {
            if (output.validCells.empty())
              output.validCells.resize(uint64_t(rows) * columns, 1);
            output.validCells[cell] = 0;
            best = 0;
            if (pathMajor) output.detectorPower[cell] = 0;
          }
          if (!std::isfinite(best))
            throw std::logic_error("Temporal evidence bank is not finite");
          const std::complex<double> bankAmp{std::sqrt(std::max(0.0, best)), 0};
          output.map->data[row][column] = bankAmp;
          if (!pathMajor) {
            output.detectorPower[cell] = best;
            output.motion[cell] = bestMotion[bank - 1];
          }
          if (output.validCells.empty() || output.validCells[cell]) {
            bankLevels[bank] = Metrics::level(bankAmp);
            if (!levels) bankMetrics[bank].addLevel(bankLevels[bank]);
          }
          if (best > selected)
          {
            selected = best;
            selectedAmplitude = bankAmp;
            selectedBank = static_cast<uint8_t>(bank + 1);
          }
        }
        result.map->data[row][column] = selectedBank ? selectedAmplitude :
          std::complex<double>{std::sqrt(std::max(0.0, selected)), 0};
        result.selectedBank[cell] = selectedBank;
        // Selection copies one complete bank cell, so its level is exactly
        // that bank's level. Each map still reduces in row-major order.
        const double selectedLevel = selectedBank ? bankLevels[selectedBank - 1] :
          Metrics::level(result.map->data[row][column]);
        if (levels) {
          const uint64_t at = (uint64_t(row - begin) * columns + column) * 5;
          levels[at] = selectedLevel;
          for (std::size_t bank = 0; bank < bankLevels.size(); ++bank)
            levels[at + bank + 1] = bankLevels[bank];
        } else selectedMetrics.addLevel(selectedLevel);
      }
    }
    };
    if (parallel)
      orderedRowTiles(rows, columns, 5, *budget, compute,
        [&](uint32_t begin, uint32_t end, const double* levels) {
          for (uint64_t offset = 0; offset < uint64_t(end - begin) * columns; ++offset) {
            selectedMetrics.addLevel(levels[5 * offset]);
            const uint64_t cell = uint64_t(begin) * columns + offset;
            for (std::size_t bank = 0; bank < result.banks.size(); ++bank)
              if (result.banks[bank].ready && result.banks[bank].validCells[cell])
                bankMetrics[bank].addLevel(levels[5 * offset + bank + 1]);
          }
        });
    else compute(0, rows, nullptr);
    if (parallel)
      for (auto& bank : result.banks)
        if (std::all_of(bank.validCells.begin(), bank.validCells.end(),
            [](uint8_t valid) { return valid != 0; })) bank.validCells.clear();
    selectedMetrics.apply(*result.map);
    for (std::size_t bank = 0; bank < result.banks.size(); ++bank)
      if (result.banks[bank].ready) bankMetrics[bank].apply(*result.banks[bank].map);
    return result;
  }

private:
  static void writeStationary(Result& result,
      const std::array<const double*, 8>& power, uint32_t rows,
      uint32_t columns, const EvidenceWorkBudget* budget) {
    // Zero motion makes baseline2 and motion2 identical. Reuse their exact
    // value/metric, and the selected bank's value, without approximating sums
    // or adding a cache whose contents could survive a failed CPI.
    using Metrics = Map<std::complex<double>>::MetricAccumulator;
    Metrics selectedMetrics, twoMetrics, fourMetrics, eightMetrics;
    const bool four = result.banks[2].ready, eight = result.banks[3].ready;
    const auto compute = [&](uint32_t begin, uint32_t end, double* levels) {
    for (uint32_t row = begin; row < end; ++row) {
      if (!std::isfinite(result.map->doppler[row]))
        throw std::invalid_argument("Fractional delay path invalid");
      auto* selectedRow = result.map->data[row].data();
      auto* baselineRow = result.banks[0].map->data[row].data();
      auto* twoRow = result.banks[1].map->data[row].data();
      auto* fourRow = four ? result.banks[2].map->data[row].data() : nullptr;
      auto* eightRow = eight ? result.banks[3].map->data[row].data() : nullptr;
      for (uint32_t column = 0; column < columns; ++column) {
        if (budget && column % 32 == 0) budget->check();
        const uint64_t cell = uint64_t(row) * columns + column;
        double sum = power[0][cell] + power[1][cell];
        double selectedPower = sum / 2;
        if (!std::isfinite(selectedPower))
          throw std::logic_error("Temporal evidence bank is not finite");
        std::complex<double> selected{std::sqrt(std::max(0.0, selectedPower)), 0};
        double selectedLevel = Metrics::level(selected);
        const uint64_t levelCell = (uint64_t(row - begin) * columns + column) * 3;
        if (levels) levels[levelCell] = selectedLevel;
        else twoMetrics.addLevel(selectedLevel);
        baselineRow[column] = twoRow[column] = selected;
        result.banks[0].detectorPower[cell] = selectedPower;
        result.banks[1].detectorPower[cell] = selectedPower;
        uint8_t selectedBank = 1;
        if (four) {
          sum += power[2][cell]; sum += power[3][cell];
          const double mean = sum / 4;
          if (!std::isfinite(mean))
            throw std::logic_error("Temporal evidence bank is not finite");
          const std::complex<double> value{std::sqrt(std::max(0.0, mean)), 0};
          const double level = Metrics::level(value);
          if (levels) levels[levelCell + 1] = level;
          else fourMetrics.addLevel(level);
          fourRow[column] = value;
          result.banks[2].detectorPower[cell] = mean;
          if (mean > selectedPower) {
            selected = value; selectedPower = mean;
            selectedLevel = level; selectedBank = 3;
          }
        }
        if (eight) {
          for (uint32_t age = 4; age < 8; ++age) sum += power[age][cell];
          const double mean = sum / 8;
          if (!std::isfinite(mean))
            throw std::logic_error("Temporal evidence bank is not finite");
          const std::complex<double> value{std::sqrt(std::max(0.0, mean)), 0};
          const double level = Metrics::level(value);
          if (levels) levels[levelCell + 2] = level;
          else eightMetrics.addLevel(level);
          eightRow[column] = value;
          result.banks[3].detectorPower[cell] = mean;
          if (mean > selectedPower) {
            selected = value; selectedLevel = level; selectedBank = 4;
          }
        }
        selectedRow[column] = selected;
        result.selectedBank[cell] = selectedBank;
        if (!levels) selectedMetrics.addLevel(selectedLevel);
      }
    }
    };
    if (budget && budget->executor)
      orderedRowTiles(rows, columns, 3, *budget, compute,
        [&](uint32_t begin, uint32_t end, const double* levels) {
          for (uint64_t cell = 0; cell < uint64_t(end - begin) * columns; ++cell) {
            const auto selected = result.selectedBank[uint64_t(begin) * columns + cell];
            selectedMetrics.addLevel(levels[3 * cell + (selected == 1 ? 0 : selected - 2)]);
            twoMetrics.addLevel(levels[3 * cell]);
            if (four) fourMetrics.addLevel(levels[3 * cell + 1]);
            if (eight) eightMetrics.addLevel(levels[3 * cell + 2]);
          }
        });
    else compute(0, rows, nullptr);
    selectedMetrics.apply(*result.map);
    twoMetrics.apply(*result.banks[0].map);
    twoMetrics.apply(*result.banks[1].map);
    if (four) fourMetrics.apply(*result.banks[2].map);
    if (eight) eightMetrics.apply(*result.banks[3].map);
  }

  struct Frame
  {
    uint64_t epoch;
    uint64_t sequence;
    std::vector<double> power;
    std::vector<uint32_t> beams;
  };

  std::unique_ptr<Map<std::complex<double>>> makeMap(
    uint32_t rows, uint32_t columns) const
  {
    auto result = std::make_unique<Map<std::complex<double>>>(rows, columns);
    result->delay = delay_;
    result->doppler = doppler_;
    return result;
  }

  EvidenceLineage lineage(uint32_t depth, int delayMotion,
    int dopplerMotion) const
  {
    EvidenceLineage result;
    result.epoch = frames_.back().epoch;
    result.newestSequence = frames_.back().sequence;
    result.depth = uint8_t(depth);
    result.delayMotion = int8_t(delayMotion);
    result.dopplerMotion = int8_t(dopplerMotion);
    for (uint32_t age = 0; age < depth; ++age)
      result.sequences[age] = frames_[frames_.size() - 1 - age].sequence;
    return result;
  }

  static void write(BankResult& output, uint64_t cell, uint32_t row,
    uint32_t column, double power, const EvidenceMotion& motion)
  {
    output.map->data[row][column] = {std::sqrt(std::max(0.0, power)), 0};
    output.detectorPower[cell] = power;
    output.motion[cell] = motion;
  }

  Config config_;
  uint32_t rows_ = 0, columns_ = 0;
  std::deque<int> delay_;
  std::deque<double> doppler_;
  std::deque<Frame> frames_;
};

} // namespace blah2::integration

#endif
