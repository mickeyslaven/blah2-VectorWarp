#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <stdexcept>
#include <vector>

namespace blah2::detection {

// Offline screening-plan contract, exercised by TestMultiIlluminatorRadar.
// This does not replace dense coherent maps: their global noisePower is also
// consumed by SNR/interpolation/tracking. A consumer must preserve that metric
// independently before using this plan to omit coherent reduction work.
struct CoherentCfarScreening {
  struct PowerBounds { double lower = 0, upper = 0; };
  struct Contract {
    double familyPfa = .001;
    uint32_t guard = 1, training = 8;
    int32_t minimumDelay = 0;
    double minimumAbsDopplerHz = 0;
    // Include every declared motion/phase/depth trial, including cells and
    // hypotheses screened out. Detector-family allocation is independent.
    uint64_t declaredCoherentTrials = 0;
    double detectorFamilyDivisor = 2;
    double effectivePfa() const {
      return familyPfa / (detectorFamilyDivisor * double(declaredCoherentTrials));
    }
  };
  struct Plan {
    std::vector<uint8_t> possibleCuts, requiredCells;
    std::vector<uint32_t> activeCells;
    uint64_t eligibleCuts = 0, screenedCuts = 0, declaredCoherentTrials = 0;
  };

  // For z_age on ANY complete admissible motion path, the 2L uniform phase
  // trials obey Parseval and Cauchy:
  //   mean(|z|^2) <= max_phase |sum(z * phase)|^2 / L <= L * mean(|z|^2).
  // Taking maxima over all paths preserves both inequalities. This accepts
  // bounds on that maximum mean, never the noncoherent winning motion. The
  // caller must certify identical samples, normalization, support and beam
  // admission. Interpolated or differently whitened power is not equivalent.
  // absoluteArithmeticError must cover the chosen backend's numerical error,
  // including the detector's complex power operation; no default is assumed.
  static PowerBounds fullPhasePowerBounds(uint32_t depth, uint32_t phaseTrials,
      double minimumCoherence, PowerBounds maximumPathMean, double absoluteArithmeticError) {
    if ((depth != 2 && depth != 4 && depth != 8) || phaseTrials != 2 * depth ||
        minimumCoherence != 0 || !std::isfinite(maximumPathMean.lower) ||
        maximumPathMean.lower < 0 || std::isnan(maximumPathMean.upper) ||
        maximumPathMean.upper < maximumPathMean.lower ||
        !std::isfinite(absoluteArithmeticError) || absoluteArithmeticError < 0)
      throw std::invalid_argument("Coherent screening requires certified complete-phase power bounds");
    const double infinity = std::numeric_limits<double>::infinity();
    const double lower = maximumPathMean.lower - absoluteArithmeticError;
    const double upper = std::nextafter(double(depth) * maximumPathMean.upper, infinity);
    return {lower > 0 ? std::nextafter(lower, 0.) : 0.,
      std::nextafter(upper + absoluteArithmeticError, infinity)};
  }

  // Bounds enclose the EXACT scalar power consumed by canonical CFAR.
  // Validity is the complete unscreened bank's validity, not an active mask.
  // Training follows canonical left-then-right addition; positive arithmetic
  // is monotone, so its lower-bound sum also bounds the rounded threshold.
  // A zero lower bound is safe and simply prevents pruning. Unknown support
  // must be resolved by the caller before planning, never treated as zero.
  static Plan plan(const std::deque<int>& delay, const std::deque<double>& doppler,
      const std::vector<PowerBounds>& bounds, const std::vector<uint8_t>& valid,
      const Contract& contract) {
    const uint64_t cells = uint64_t(delay.size()) * doppler.size();
    const double pfa = contract.effectivePfa();
    if (delay.empty() || doppler.empty() || cells > (1u << 20) ||
        bounds.size() != cells || valid.size() != cells ||
        !std::isfinite(contract.familyPfa) || contract.familyPfa <= 0 || contract.familyPfa >= 1 ||
        !contract.declaredCoherentTrials || !std::isfinite(contract.detectorFamilyDivisor) ||
        contract.detectorFamilyDivisor < 1 || !std::isfinite(pfa) || pfa <= 0 || pfa >= 1 ||
        contract.guard > 127 || !contract.training || contract.training > 127 ||
        !std::isfinite(contract.minimumAbsDopplerHz) || contract.minimumAbsDopplerHz < 0)
      throw std::invalid_argument("Coherent screening CFAR contract invalid");
    for (size_t column = 1; column < delay.size(); ++column)
      if (int64_t(delay[column]) != int64_t(delay[column - 1]) + 1)
        throw std::invalid_argument("Coherent screening requires native contiguous delay bins");
    for (double hz : doppler) if (!std::isfinite(hz))
      throw std::invalid_argument("Coherent screening Doppler axis is nonfinite");
    for (uint64_t cell = 0; cell < cells; ++cell) {
      const auto power = bounds[cell];
      if (valid[cell] > 1 || !std::isfinite(power.lower) || power.lower < 0 ||
          std::isnan(power.upper) || power.upper < power.lower)
        throw std::invalid_argument("Coherent screening power bounds or support invalid");
    }
    Plan result;
    result.possibleCuts.assign(cells, 0); result.requiredCells.assign(cells, 0);
    result.declaredCoherentTrials = contract.declaredCoherentTrials;
    const int columns = int(delay.size());
    // The exact same coefficient operation/order as one-CPI canonical CFAR.
    std::vector<double> alpha(2 * contract.training + 1);
    for (size_t count = 1; count < alpha.size(); ++count)
      alpha[count] = double(count) * (std::pow(pfa, -1.0 / double(count)) - 1);
    for (uint32_t row = 0; row < doppler.size(); ++row) {
      if (std::abs(doppler[row]) < contract.minimumAbsDopplerHz) continue;
      for (int column = 0; column < columns; ++column) {
        const uint64_t cell = uint64_t(row) * columns + column;
        if (!valid[cell] || delay[column] < contract.minimumDelay) continue;
        const int leftBegin = std::max(0, column - int(contract.guard + contract.training));
        const int leftEnd = std::max(0, column - int(contract.guard));
        const int rightBegin = std::min(columns, column + int(contract.guard) + 1);
        const int rightEnd = std::min(columns, column + int(contract.guard + contract.training) + 1);
        uint32_t count = 0; double lowerSum = 0;
        const auto visitTraining = [&](const auto& visit) {
          for (int k = leftBegin; k < leftEnd; ++k) visit(uint64_t(row) * columns + k);
          for (int k = rightBegin; k < rightEnd; ++k) visit(uint64_t(row) * columns + k);
        };
        visitTraining([&](uint64_t trainingCell) {
          if (valid[trainingCell]) { ++count; lowerSum += bounds[trainingCell].lower; }
        });
        if (!count) continue;
        ++result.eligibleCuts;
        const double lowerThreshold = alpha[count] * (lowerSum / count);
        if (std::isfinite(lowerThreshold) && bounds[cell].upper <= lowerThreshold) {
          ++result.screenedCuts; continue;
        }
        result.possibleCuts[cell] = result.requiredCells[cell] = 1;
        visitTraining([&](uint64_t trainingCell) {
          if (valid[trainingCell]) result.requiredCells[trainingCell] = 1;
        });
        // Interpolate may inspect either axis even outside the CUT domain.
        // Guards are excluded from CFAR training but not from these neighbors.
        const auto neighbor = [&](uint64_t at) {
          if (valid[at]) result.requiredCells[at] = 1;
        };
        if (column) neighbor(cell - 1);
        if (column + 1 < columns) neighbor(cell + 1);
        if (row) neighbor(cell - columns);
        if (row + 1 < doppler.size()) neighbor(cell + columns);
      }
    }
    for (uint32_t cell = 0; cell < cells; ++cell)
      if (result.requiredCells[cell]) result.activeCells.push_back(cell);
    // An empty activeCells means no reduction, not the reducer's dense sentinel.
    // Consumers must restrict CUTs to possibleCuts: support cells alone can
    // acquire artificial detections if thresholded with incomplete training.
    return result;
  }
};

} // namespace blah2::detection
