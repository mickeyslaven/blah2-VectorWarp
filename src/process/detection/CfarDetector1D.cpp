#include "CfarDetector1D.h"
#include "data/Map.h"
#include "process/detection/IntegratedCfar.h"
#include "process/integration/EvidenceWorkBudget.h"

#include <iostream>
#include <vector>
#include <cmath>
#include <stdexcept>
#include <algorithm>
#include <limits>
#include <utility>

namespace {
bool strongerObservation(const CfarDetector1D::Observation& a, const CfarDetector1D::Observation& b) {
  if (a.ratio != b.ratio) return a.ratio > b.ratio;
  return std::make_pair(a.row, a.column) < std::make_pair(b.row, b.column);
}
double cutRatio(double power, double threshold) {
  return threshold > 0 ? std::min(std::numeric_limits<double>::max(), power / threshold) :
    power > 0 ? std::numeric_limits<double>::max() : 0.;
}
void observe(CfarDetector1D::Trials& trials, double power, double threshold, double ratio,
    uint32_t row, uint32_t column, uint32_t columns) {
  ++trials.evaluated;
  if (!std::isfinite(power) || !std::isfinite(threshold)) ++trials.nonfinite;
  if (power > threshold) ++trials.accepted;
  if (!std::isfinite(power) || !std::isfinite(threshold) || threshold < 0) return;
  trials.maximumCutToThreshold = std::max(trials.maximumCutToThreshold, ratio);
  if (!trials.maximumObservations || (trials.observationCells &&
      !(*trials.observationCells)[uint64_t(row) * columns + column])) return;
  ++trials.observationEligible;
  const CfarDetector1D::Observation observed{row, column, power, threshold, ratio};
  auto& top = trials.strongest;
  if (top.size() < trials.maximumObservations) {
    top.push_back(observed); std::push_heap(top.begin(), top.end(), strongerObservation);
  } else if (strongerObservation(observed, top.front())) {
    std::pop_heap(top.begin(), top.end(), strongerObservation); top.back() = observed;
    std::push_heap(top.begin(), top.end(), strongerObservation);
  }
}
double detectedSnr(const std::complex<double>& amplitude, double noisePower) {
  return (double)10 * std::log10(std::abs(amplitude)) - noisePower;
}
}

// constructor
CfarDetector1D::CfarDetector1D(double _pfa, int8_t _nGuard, int8_t _nTrain,
  int32_t _minDelay, double _minDoppler, uint32_t _integrationCpis)
{
  if (!std::isfinite(_pfa) || _pfa <= 0 || _pfa >= 1 || _nGuard < 0 ||
      _nTrain <= 0 || !std::isfinite(_minDoppler) || _minDoppler < 0 ||
      (_integrationCpis != 1 && _integrationCpis != 2 &&
       _integrationCpis != 4 && _integrationCpis != 8))
    throw std::invalid_argument("Invalid CFAR probability, training window or minimum Doppler");
  // input
  pfa = _pfa;
  nGuard = _nGuard;
  nTrain = _nTrain;
  minDelay = _minDelay;
  minDoppler = _minDoppler;
  integrationCpis = _integrationCpis;
}

CfarDetector1D::~CfarDetector1D()
{
}

double CfarDetector1D::matchedThreshold(const Training& training) const {
  if (integrationCpis != 1 || !training.count || !std::isfinite(training.sum) || training.sum < 0)
    throw std::invalid_argument("Fixed-hypothesis CFAR requires finite exponential training");
  const double threshold = training.count * (std::pow(pfa, -1.0 / training.count) - 1) *
    (training.sum / training.count);
  if (!std::isfinite(threshold))
    throw std::invalid_argument("Fixed-hypothesis CFAR threshold overflow");
  return threshold;
}

CfarDetector1D::MatchedDecision CfarDetector1D::processMatchedCut(const Map<std::complex<double>>& map,
    uint32_t row, uint32_t column, const Training& training, Trials& trials,
    const blah2::integration::EvidenceWorkBudget* budget) const {
  if (budget) budget->check();
  if (row >= map.rows() || column >= map.cols() || map.delay.size() != map.cols() ||
      map.doppler.size() != map.rows() || map.data.size() != map.rows() || map.data[row].size() != map.cols())
    throw std::invalid_argument("CFAR matched CUT dimensions differ");
  if (trials.maximumObservations > 256 ||
      (trials.observationCells && trials.observationCells->size() != uint64_t(map.rows()) * map.cols()))
    throw std::invalid_argument("CFAR matched CUT observation dimensions differ");
  if (trials.maximumObservations) trials.strongest.clear();
  MatchedDecision result;
  result.power = std::norm(map.data[row][column]);
  if (!std::isfinite(result.power)) throw std::invalid_argument("CFAR temporal power is not finite and nonnegative");
  const double threshold = matchedThreshold(training);
  result.ratio = cutRatio(result.power, threshold);
  if (map.delay[column] < minDelay || std::abs(map.doppler[row]) < minDoppler) return result;
  const auto trainingOnSide = [&](uint32_t available) {
    return available > uint32_t(nGuard) ? std::min(uint32_t(nTrain), available - uint32_t(nGuard)) : 0u;
  };
  if (training.count > trainingOnSide(column) + trainingOnSide(map.cols() - column - 1))
    throw std::invalid_argument("CFAR matched training is not a valid geometric power sum");
  observe(trials, result.power, threshold, result.ratio, row, column, map.cols());
  if (result.power > threshold) {
    result.detection = std::make_unique<Detection>(
      double(int(column) + map.delay[0]), map.doppler[row], detectedSnr(map.data[row][column], map.noisePower));
  }
  return result;
}

CfarDetector1D::FixedTraining CfarDetector1D::fixedHypothesisTraining(
    const Map<std::complex<double>>& map, const std::vector<uint8_t>& valid,
    uint64_t maximumRepairs, const blah2::integration::EvidenceWorkBudget* budget) const {
  const uint32_t rows = map.rows(), columns = map.cols();
  const uint64_t cells = uint64_t(rows) * columns;
  if (integrationCpis != 1 || !rows || !columns || cells > 65536 || columns > 4096 ||
      valid.size() != cells || map.data.size() != rows || maximumRepairs > 4096)
    throw std::invalid_argument("Fixed-hypothesis CFAR exceeds offline capacity");
  FixedTraining result; result.power.resize(cells); result.training.resize(cells);
  uint32_t padded = 1; while (padded < columns) padded *= 2;
  std::vector<double> prefix(padded);
  std::vector<uint32_t> counts(columns + 1);
  for (uint32_t row = 0; row < rows; ++row) {
    if (budget) budget->check();
    if (map.data[row].size() != columns) throw std::invalid_argument("Fixed-hypothesis CFAR row differs");
    std::fill(prefix.begin(), prefix.end(), 0); counts[0] = 0;
    for (uint32_t column = 0; column < columns; ++column) {
      const auto cell = uint64_t(row) * columns + column;
      const double power = std::norm(map.data[row][column]);
      if (valid[cell] > 1 || (valid[cell] && !std::isfinite(power)))
        throw std::invalid_argument("Fixed-hypothesis CFAR power/support invalid");
      result.power[cell] = valid[cell] ? power : 0;
      prefix[column] = result.power[cell]; counts[column + 1] = counts[column] + valid[cell];
    }
    // Blelloch tree: independent additions at each level, fixed FP64 order.
    // Rows/hypotheses run in the caller's bounded pool; no O(training) loop
    // occurs per CUT except explicitly charged near-threshold repair.
    for (uint32_t stride = 1; stride < padded; stride *= 2)
      for (uint32_t end = 2 * stride - 1; end < padded; end += 2 * stride)
        prefix[end] += prefix[end - stride];
    const double total = prefix.back();
    if (!std::isfinite(total)) throw std::invalid_argument("Fixed-hypothesis CFAR training overflow");
    prefix.back() = 0;
    for (uint32_t stride = padded / 2; stride; stride /= 2)
      for (uint32_t end = 2 * stride - 1; end < padded; end += 2 * stride) {
        const double left = prefix[end - stride]; prefix[end - stride] = prefix[end]; prefix[end] += left;
      }
    const auto sumTo = [&](uint32_t column) { return column == columns ? total : prefix[column]; };
    // Conservative absolute envelope covers both trees, subtractions, the
    // reference ordered <=254-term sum, threshold arithmetic and underflow.
    const double error = std::numeric_limits<double>::epsilon() *
      double(4 * padded + 4 * nTrain + 64) * total + std::numeric_limits<double>::min();
    for (uint32_t column = 0; column < columns; ++column) {
      const auto cell = uint64_t(row) * columns + column;
      if (!valid[cell]) continue;
      const uint32_t lb = uint32_t(std::max(0, int(column) - nGuard - nTrain));
      const uint32_t le = uint32_t(std::max(0, int(column) - nGuard));
      const uint32_t rb = std::min(columns, column + uint32_t(nGuard) + 1);
      const uint32_t re = std::min(columns, column + uint32_t(nGuard) + uint32_t(nTrain) + 1);
      auto& training = result.training[cell];
      training.count = counts[le] - counts[lb] + counts[re] - counts[rb];
      if (!training.count) continue;
      training.sum = std::max(0., (sumTo(le) - sumTo(lb)) + (sumTo(re) - sumTo(rb)));
      const double threshold = matchedThreshold(training), power = result.power[cell];
      const double thresholdError = matchedThreshold({error, training.count}) +
        8 * std::numeric_limits<double>::epsilon() * std::max(power, threshold);
      if (power > 0 && std::abs(power - threshold) <= thresholdError) {
        if (++result.repairs > maximumRepairs)
          throw std::invalid_argument("Fixed-hypothesis CFAR ordered-repair capacity exceeded");
        training.sum = 0;
        for (uint32_t neighbor = lb; neighbor < le; ++neighbor)
          training.sum += result.power[uint64_t(row) * columns + neighbor];
        for (uint32_t neighbor = rb; neighbor < re; ++neighbor)
          training.sum += result.power[uint64_t(row) * columns + neighbor];
      }
    }
  }
  return result;
}

std::unique_ptr<Detection> CfarDetector1D::process(Map<std::complex<double>> *x,
  const std::vector<std::vector<double>>* cellBackgroundPower,
  const blah2::integration::EvidenceWorkBudget* budget,
  std::size_t maximumDetections, uint64_t* truncatedDetections, Trials* trials,
  const std::vector<double>* detectorPower, const std::vector<double>* trainingPower,
  const std::vector<Training>* matchedTraining)
{
  return process(x, std::vector<uint8_t>{}, cellBackgroundPower, budget,
    maximumDetections, truncatedDetections, trials, detectorPower, trainingPower, matchedTraining);
}

std::unique_ptr<Detection> CfarDetector1D::process(Map<std::complex<double>> *x,
  const std::vector<uint8_t>& validCells,
  const std::vector<std::vector<double>>* cellBackgroundPower,
  const blah2::integration::EvidenceWorkBudget* budget,
  std::size_t maximumDetections, uint64_t* truncatedDetections, Trials* trials,
  const std::vector<double>* detectorPower, const std::vector<double>* trainingPower,
  const std::vector<Training>* matchedTraining)
{
  if (!maximumDetections)
    throw std::invalid_argument("CFAR maximum detections must be positive");
  if (truncatedDetections) *truncatedDetections = 0;
  int32_t nDelayBins = x->get_nCols();
  int32_t nDopplerBins = x->get_nRows();
  if (!validCells.empty() && validCells.size() != uint64_t(nDopplerBins) * nDelayBins)
    throw std::invalid_argument("CFAR validity dimensions differ");
  if (detectorPower && detectorPower->size() != uint64_t(nDopplerBins) * nDelayBins)
    throw std::invalid_argument("CFAR power dimensions differ");
  if (trainingPower && (trainingPower->size() != uint64_t(nDopplerBins) * nDelayBins ||
      cellBackgroundPower))
    throw std::invalid_argument("CFAR training power dimensions or background contract differ");
  if (matchedTraining && (matchedTraining->size() != uint64_t(nDopplerBins) * nDelayBins ||
      cellBackgroundPower || trainingPower || integrationCpis != 1))
    throw std::invalid_argument("CFAR matched training dimensions or exponential contract differ");
  if (trials && trials->maximumObservations > 256) {
    // A masked single row may retain its complete horizontal-peak prefix.
    // Other observers retain their existing bound. Ranking never changes CFAR.
    const uint64_t horizontalPeakBound = (uint64_t(nDelayBins) + 1) / 2;
    if (nDopplerBins != 1 || !trials->observationCells ||
        trials->maximumObservations > std::min<uint64_t>(4096, horizontalPeakBound))
      throw std::invalid_argument("CFAR observation count exceeds bounded candidate contract");
  }
  if (trials && trials->observationCells && trials->observationCells->size() != uint64_t(nDopplerBins) * nDelayBins)
    throw std::invalid_argument("CFAR observation mask dimensions differ");
  if (trials && trials->maximumObservations) trials->strongest.clear();
  if (cellBackgroundPower && cellBackgroundPower->size() !=
      static_cast<std::size_t>(nDopplerBins))
    throw std::invalid_argument("CFAR background has the wrong row count");
  if (cellBackgroundPower)
    for (const auto& row : *cellBackgroundPower)
      if (row.size() != static_cast<std::size_t>(nDelayBins))
        throw std::invalid_argument("CFAR background has the wrong column count");

  std::vector<double> mapRowSquare(nDelayBins);
  std::vector<double> mapRowRawPower(nDelayBins);
  std::vector<double> trainingSums;
  struct Window {
    int leftBegin, leftEnd, rightBegin, rightEnd, count;
    double alpha;
  };
  // Thread-local cache keeps concurrent calls on one CfarDetector1D instance
  // race-free while avoiding per-CPI pow/bisection rebuilds.
  struct WindowCache {
    int nDelayBins = -1;
    int8_t nGuard = -1;
    int8_t nTrain = -1;
    uint32_t integrationCpis = 0;
    double pfa = -1.0;
    std::vector<Window> windows;
    std::vector<double> integratedAlpha;
  };
  static thread_local WindowCache cache;
  // The training geometry and false-alarm factor depend on delay, not Doppler.
  // Preserve the original left-then-right summation order: rolling/prefix sums
  // can round differently at the detection threshold.
  if (cache.nDelayBins != nDelayBins || cache.nGuard != nGuard ||
      cache.nTrain != nTrain || cache.integrationCpis != integrationCpis ||
      cache.pfa != pfa) {
    cache.integratedAlpha.assign(std::size_t(2 * nTrain + 1),
      std::numeric_limits<double>::quiet_NaN());
    cache.windows.clear();
    cache.windows.reserve(nDelayBins);
    for (int j = 0; j < nDelayBins; ++j) {
      const int leftBegin = std::max(0, j - nGuard - nTrain);
      const int leftEnd = std::max(0, j - nGuard);
      const int rightBegin = std::min(nDelayBins, j + nGuard + 1);
      const int rightEnd = std::min(nDelayBins, j + nGuard + nTrain + 1);
      const int count = leftEnd - leftBegin + rightEnd - rightBegin;
      double alpha = 0;
      if (count) {
        if (integrationCpis == 1)
          alpha = count * (pow(pfa, -1.0 / count) - 1);
        else {
          auto& cached = cache.integratedAlpha.at(std::size_t(count));
          if (!std::isfinite(cached))
            cached = blah2::detection::integrated_cfar::alpha(
              pfa, uint32_t(count), integrationCpis);
          alpha = cached;
        }
      }
      cache.windows.push_back({leftBegin, leftEnd, rightBegin, rightEnd, count, alpha});
    }
    cache.nDelayBins = nDelayBins;
    cache.nGuard = nGuard;
    cache.nTrain = nTrain;
    cache.integrationCpis = integrationCpis;
    cache.pfa = pfa;
  }
  auto& integratedAlpha = cache.integratedAlpha;
  const auto& windows = cache.windows;

  // store detections temporarily
  std::vector<double> delay;
  std::vector<double> doppler;
  std::vector<double> snr;
  struct Peak { double delay, doppler, snr; };
  std::vector<Peak> bounded;
  const bool boundedOutput = maximumDetections !=
    std::numeric_limits<std::size_t>::max();
  if (boundedOutput) bounded.reserve(maximumDetections);
  const auto weakerFirst = [](const Peak& left, const Peak& right) {
    return left.snr > right.snr;
  };
  uint64_t totalDetections = 0;

  // loop over every cell
  for (int i = 0; i < nDopplerBins; i++)
  { 
    if (budget) budget->check();
    // skip if less than min Doppler
    if (std::abs(x->doppler[i]) < minDoppler)
    {
      continue;
    } 
    const auto& mapRow = x->data[i];
    const auto* validRow = validCells.empty() ? nullptr :
      validCells.data() + uint64_t(i) * nDelayBins;
    const auto valid = [validRow](int column) {
      return !validRow || validRow[column] != 0;
    };
    for (int j = 0; j < nDelayBins; j++)
    {
      if (budget && (j & 31) == 0) budget->check();
      if (trainingPower) {
        const double power = (*trainingPower)[uint64_t(i) * nDelayBins + j];
        if (valid(j) && (!std::isfinite(power) || power < 0))
          throw std::invalid_argument("CFAR training power is not finite and nonnegative");
        mapRowRawPower[j] = power;
      }
      if (detectorPower) {
        const double rawPower = (*detectorPower)[uint64_t(i) * nDelayBins + j];
        if (valid(j) && (!std::isfinite(rawPower) || rawPower < 0))
          throw std::invalid_argument("CFAR temporal power is not finite and nonnegative");
        if (!trainingPower) mapRowRawPower[j] = rawPower;
        mapRowSquare[j] = cellBackgroundPower ?
          std::max(0.0, rawPower - (*cellBackgroundPower)[i][j]) : rawPower;
        continue;
      }
      if (!cellBackgroundPower) {
        // The default detector is a compatibility boundary: retain the exact
        // legacy operation order, including its Inf/NaN behavior and rounding
        // at a strict threshold.  The optional background statistic must not
        // perturb callers that did not request it.
        const auto value = mapRow[j];
        // Bootstrap/temporal maps are real amplitudes.  For finite real input,
        // abs(z*z) is exactly real*real (also at underflow/overflow); avoid the
        // complex-multiply recovery path without changing nonfinite behavior.
        if (value.imag() == 0 && std::isfinite(value.real()))
          mapRowSquare[j] = value.real() * value.real();
        else {
          const auto square = value * value;
          mapRowSquare[j] = square.imag() == 0 ?
            std::abs(square.real()) : std::abs(square);
        }
        continue;
      }
      const double rawPower = std::norm(mapRow[j]);
      mapRowRawPower[j] = rawPower;
      const double background = (*cellBackgroundPower)[i][j];
      mapRowSquare[j] = std::max(0.0, rawPower - background);
    }
    if (!validRow && !matchedTraining)
      blah2::detection::integrated_cfar::orderedTrainingSums(
        cellBackgroundPower || trainingPower ? mapRowRawPower : mapRowSquare,
        nGuard, nTrain, trainingSums, budget);
    for (int j = 0; j < nDelayBins; j++)
    {
      if (!valid(j)) continue;
      // skip if less than min delay
      if (x->delay[j] < minDelay)
      {
        continue;
      } 
      // compute threshold
      const auto& window = windows[j];
      int nCells = window.count;
      if (nCells == 0) continue;
      double trainNoise = validRow || matchedTraining ? 0 : trainingSums[j];
      if (matchedTraining) {
        const auto& matched = (*matchedTraining)[uint64_t(i) * nDelayBins + j];
        if (matched.count > uint32_t(window.count) || !std::isfinite(matched.sum) || matched.sum < 0 ||
            (!matched.count && matched.sum != 0))
          throw std::invalid_argument("CFAR matched training is not a valid geometric power sum");
        nCells = int(matched.count); trainNoise = matched.sum;
      } else if (validRow) {
        for (int k = window.leftBegin; k < window.leftEnd; ++k) {
          if (!valid(k)) { --nCells; continue; }
          trainNoise += cellBackgroundPower || trainingPower ? mapRowRawPower[k] : mapRowSquare[k];
        }
        for (int k = window.rightBegin; k < window.rightEnd; ++k) {
          if (!valid(k)) { --nCells; continue; }
          trainNoise += cellBackgroundPower || trainingPower ? mapRowRawPower[k] : mapRowSquare[k];
        }
      }
      if (nCells == 0) continue;
      trainNoise /= nCells;
      double alpha = window.alpha;
      if (nCells != window.count) {
        if (integrationCpis == 1)
          alpha = nCells * (pow(pfa, -1.0 / nCells) - 1);
        else {
          auto& cached = integratedAlpha.at(std::size_t(nCells));
          if (!std::isfinite(cached))
            cached = blah2::detection::integrated_cfar::alpha(
              pfa, uint32_t(nCells), integrationCpis);
          alpha = cached;
        }
      }
      double threshold = alpha * trainNoise;

      if (trials) {
        const double ratio = std::isfinite(mapRowSquare[j]) && std::isfinite(threshold) && threshold >= 0 ?
          cutRatio(mapRowSquare[j], threshold) : 0.;
        observe(*trials, mapRowSquare[j], threshold, ratio, uint32_t(i), uint32_t(j), uint32_t(nDelayBins));
      }

      // detection if over threshold
      if (mapRowSquare[j] > threshold)
      {
        const Peak peak{double(j + x->delay[0]), x->doppler[i],
          detectedSnr(mapRow[j], x->noisePower)};
        ++totalDetections;
        if (!boundedOutput) {
          delay.push_back(peak.delay); doppler.push_back(peak.doppler);
          snr.push_back(peak.snr);
        } else if (bounded.size() < maximumDetections) {
          bounded.push_back(peak);
          std::push_heap(bounded.begin(), bounded.end(), weakerFirst);
        } else if (peak.snr > bounded.front().snr) {
          std::pop_heap(bounded.begin(), bounded.end(), weakerFirst);
          bounded.back() = peak;
          std::push_heap(bounded.begin(), bounded.end(), weakerFirst);
        }
      }
    }
  }

  if (trials && trials->maximumObservations)
    std::sort(trials->strongest.begin(), trials->strongest.end(), strongerObservation);

  if (boundedOutput) {
    std::sort(bounded.begin(), bounded.end(), [](const Peak& left,
      const Peak& right) {
      if (left.snr != right.snr) return left.snr > right.snr;
      if (left.delay != right.delay) return left.delay < right.delay;
      return left.doppler < right.doppler;
    });
    delay.reserve(bounded.size()); doppler.reserve(bounded.size());
    snr.reserve(bounded.size());
    for (const auto& peak : bounded) {
      delay.push_back(peak.delay); doppler.push_back(peak.doppler);
      snr.push_back(peak.snr);
    }
    if (truncatedDetections)
      *truncatedDetections = totalDetections - bounded.size();
  }
  // create detection
  return std::make_unique<Detection>(delay, doppler, snr);
}
