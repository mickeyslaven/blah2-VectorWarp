#ifndef ATSC_CLUTTER_REFERENCE_GUARD_H
#define ATSC_CLUTTER_REFERENCE_GUARD_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace blah2::conditioning
{

// Strictly causal per-lane Wiener-Hopf ECA reference guard for ATSC full
// remodulation. Decides whether the NEXT CPI uses raw vs remodulated reference
// for clutter cancellation based on a hysteresis-smoothed EMA of
//   deltaCcrDb = whCCR(remod) - whCCR(raw)
// measured on periodic shadow probes. The decision for the current CPI is
// always frozen before the current CPI's clutter cancellation executes.
class AtscClutterReferenceGuard
{
public:
  struct Config
  {
    double switchToRawThresholdDb = -0.35;
    double switchToRemodThresholdDb = 0.15;
    uint32_t confirmProbes = 2u;
    uint32_t startupProbes = 2u;
    uint32_t probeIntervalCpis = 16u;
    uint32_t probePhaseOffsetCpis = 0u;
    double emaAlpha = 0.5;
  };

  static constexpr uint32_t steadyPhaseOffsetForLane(uint32_t laneIndex, uint32_t interval = 16u) noexcept
  {
    return interval > 0u ? ((laneIndex * 3u) % interval) : 0u;
  }

  AtscClutterReferenceGuard() = default;
  explicit AtscClutterReferenceGuard(Config cfg) : config_(cfg) {}

  void reset()
  {
    useRawNextCpi_ = false;
    hasEma_ = false;
    emaDeltaCcrDb_ = 0.0;
    lastDeltaCcrDb_.reset();
    totalProbes_ = 0u;
    cpisSinceProbe_ = 0u;
    consecutiveToRaw_ = 0u;
    consecutiveToRemod_ = 0u;
    switchCount_ = 0u;
  }

  // Strictly causal: returns the decision frozen at the end of prior CPIs.
  bool useRawForCurrentCpi() const noexcept { return useRawNextCpi_; }

  bool shouldProbeAfterCurrentCpi() const noexcept
  {
    return totalProbes_ < config_.startupProbes ||
           cpisSinceProbe_ >= config_.probeIntervalCpis;
  }

  void advanceWithoutProbe() noexcept { ++cpisSinceProbe_; }

  // Observes a completed CPI's shadow probe deltaCcrDb = whCCR_remod - whCCR_raw
  // and updates the decision for NEXT CPI. Returns true iff useRawNextCpi changed.
  bool observeProbe(double deltaCcrDb) noexcept
  {
    if (!std::isfinite(deltaCcrDb)) return false;

    const double alpha = std::clamp(config_.emaAlpha, 0.0, 1.0);
    lastDeltaCcrDb_ = deltaCcrDb;
    emaDeltaCcrDb_ = hasEma_
      ? (alpha * deltaCcrDb + (1.0 - alpha) * emaDeltaCcrDb_)
      : deltaCcrDb;
    hasEma_ = true;
    ++totalProbes_;
    cpisSinceProbe_ = (totalProbes_ == config_.startupProbes && config_.probeIntervalCpis > 0u)
      ? (config_.probePhaseOffsetCpis % config_.probeIntervalCpis)
      : 0u;

    const uint32_t confirmNeeded = std::max<uint32_t>(1u, config_.confirmProbes);
    if (!useRawNextCpi_)
    {
      if (emaDeltaCcrDb_ < config_.switchToRawThresholdDb)
      {
        ++consecutiveToRaw_;
        consecutiveToRemod_ = 0u;
        if (consecutiveToRaw_ >= confirmNeeded)
        {
          useRawNextCpi_ = true;
          consecutiveToRaw_ = 0u;
          ++switchCount_;
          return true;
        }
      }
      else
      {
        consecutiveToRaw_ = 0u;
        consecutiveToRemod_ = 0u;
      }
    }
    else
    {
      if (emaDeltaCcrDb_ > config_.switchToRemodThresholdDb)
      {
        ++consecutiveToRemod_;
        consecutiveToRaw_ = 0u;
        if (consecutiveToRemod_ >= confirmNeeded)
        {
          useRawNextCpi_ = false;
          consecutiveToRemod_ = 0u;
          ++switchCount_;
          return true;
        }
      }
      else
      {
        consecutiveToRemod_ = 0u;
        consecutiveToRaw_ = 0u;
      }
    }
    return false;
  }

  std::optional<double> lastDeltaCcrDb() const noexcept { return lastDeltaCcrDb_; }
  double emaDeltaCcrDb() const noexcept { return emaDeltaCcrDb_; }
  uint64_t totalProbes() const noexcept { return totalProbes_; }
  uint64_t switchCount() const noexcept { return switchCount_; }
  const Config& config() const noexcept { return config_; }

private:
  Config config_{};
  bool useRawNextCpi_ = false;
  bool hasEma_ = false;
  double emaDeltaCcrDb_ = 0.0;
  std::optional<double> lastDeltaCcrDb_;
  uint64_t totalProbes_ = 0u;
  uint64_t cpisSinceProbe_ = 0u;
  uint32_t consecutiveToRaw_ = 0u;
  uint32_t consecutiveToRemod_ = 0u;
  uint64_t switchCount_ = 0u;
};

} // namespace blah2::conditioning

#endif
