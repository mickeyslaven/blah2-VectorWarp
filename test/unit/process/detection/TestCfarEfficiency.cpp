#include "LegacyCfar.h"
#include "process/detection/CfarDetector1D.h"
#include "process/detection/IntegratedCfar.h"
#include "process/detection/EmpiricalNullCalibrator.h"
#include "process/integration/EvidenceWorkBudget.h"
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>

namespace {
void require(bool condition, const char* reason) {
  if (!condition) throw std::runtime_error(reason);
}
void equal(const std::vector<double>& a, const std::vector<double>& b) {
  require(a.size() == b.size(), "CFAR detection count changed");
  for (size_t i = 0; i < a.size(); ++i)
    require(std::memcmp(&a[i], &b[i], sizeof(double)) == 0,
      "CFAR detection value/order changed");
}
void compare(Detection& a, Detection& b) {
  equal(a.get_delay(), b.get_delay());
  equal(a.get_doppler(), b.get_doppler());
  equal(a.get_snr(), b.get_snr());
}
void fill(Map<std::complex<double>>& map, unsigned seed) {
  std::mt19937 random(seed);
  std::normal_distribution<double> noise;
  for (unsigned i = 0; i < map.get_nCols(); ++i) map.delay.push_back(int(i) - 10);
  for (unsigned i = 0; i < map.get_nRows(); ++i) {
    map.doppler.push_back((int(i) - int(map.get_nRows() / 2)) * 5.0);
    for (unsigned j = 0; j < map.get_nCols(); ++j) {
      const double scale = ((i * map.get_nCols() + j) % 41 == 0) ? 1e3 : 1;
      map.data[i][j] = scale * std::complex<double>(noise(random), noise(random));
    }
  }
  map.noisePower = 1.25;
}
// Deliberately retain the original complex-square operation and scalar,
// left-then-right training adds.  This independently checks the real-amplitude
// shortcut with the actual valid-cell count used by integrated CFAR.
std::unique_ptr<Detection> maskedReference(Map<std::complex<double>>& map,
    const std::vector<uint8_t>& validCells, unsigned cpis, int guard, int train,
    double pfa) {
  std::vector<double> delay, doppler, snr;
  std::vector<double> alphas(2 * train + 1,
    std::numeric_limits<double>::quiet_NaN());
  const int columns = map.get_nCols();
  for (unsigned row = 0; row < map.get_nRows(); ++row) {
    const auto valid = [&](int column) {
      return validCells.empty() || validCells[row * columns + column] != 0;
    };
    for (int column = 0; column < columns; ++column) {
      if (!valid(column)) continue;
      int count = 0;
      double sum = 0;
      for (int k = std::max(0, column - guard - train);
          k < std::max(0, column - guard); ++k) {
        if (!valid(k)) continue;
        sum += std::abs(map.data[row][k] * map.data[row][k]);
        ++count;
      }
      for (int k = std::min(columns, column + guard + 1);
          k < std::min(columns, column + guard + train + 1); ++k) {
        if (!valid(k)) continue;
        sum += std::abs(map.data[row][k] * map.data[row][k]);
        ++count;
      }
      if (!count) continue;
      double& alpha = alphas.at(count);
      if (!std::isfinite(alpha))
        alpha = blah2::detection::integrated_cfar::alpha(pfa, count, cpis);
      const auto value = map.data[row][column];
      if (std::abs(value * value) > alpha * (sum / count)) {
        delay.push_back(column + map.delay[0]);
        doppler.push_back(map.doppler[row]);
        snr.push_back(10.0 * std::log10(std::abs(value)) - map.noisePower);
      }
    }
  }
  return std::make_unique<Detection>(delay, doppler, snr);
}
size_t integratedRegression() {
  size_t cases = 0;
  for (unsigned cpis : {2, 4, 8}) for (unsigned columns : {1, 3, 33, 65}) {
    Map<std::complex<double>> map(3, columns);
    fill(map, 7419 + columns);
    const auto original = map.data;
    for (unsigned fixture = 0; fixture < 5; ++fixture) {
      map.data = original;
      for (unsigned row = 0; row < map.get_nRows(); ++row)
        for (unsigned column = 0; column < columns; ++column) {
          auto& value = map.data[row][column];
          if (fixture != 0) value = {value.real(), row % 2 ? -0.0 : 0.0};
          if (fixture == 2) {
            // Finite real inputs include underflow, overflow, and signed zero.
            const double values[] = {-0.0, 0.0, 1e-200, -1e-200,
              1e200, -1e200, 1.0, -3.0};
            value.real(values[column % 8]);
          } else if (fixture == 3 && column % 7 == 0) {
            value.real(column % 2 ? std::numeric_limits<double>::infinity() :
              std::numeric_limits<double>::quiet_NaN());
          } else if (fixture == 4) {
            value = {0.0, -0.0};
          }
        }
      for (unsigned mask = 0; mask < 4; ++mask) {
        std::vector<uint8_t> validCells;
        if (mask) validCells.resize(map.get_nRows() * columns, mask == 3 ? 0 : 1);
        if (mask == 2)
          for (size_t i = 0; i < validCells.size(); ++i)
            validCells[i] = (i % 3) != 0;
        for (const auto& window : {std::pair<int, int>{0, 1}, {1, 3}, {7, 16}}) {
          CfarDetector1D detector(.001, window.first, window.second, -10, 0, cpis);
          auto expected = maskedReference(map, validCells, cpis,
            window.first, window.second, .001);
          auto actual = detector.process(&map, validCells);
          compare(*actual, *expected);
          ++cases;
        }
      }
    }
  }
  Map<std::complex<double>> threshold(1, 5);
  threshold.delay = {0, 1, 2, 3, 4}; threshold.doppler = {10};
  threshold.noisePower = 0;
  for (unsigned cpis : {2, 4, 8}) {
    for (const std::vector<uint8_t>& validCells : {
        std::vector<uint8_t>{}, {1, 1, 1, 1, 1}, {0, 1, 1, 1, 0}}) {
      const unsigned count = validCells.empty() || validCells[0] ? 4 : 2;
      const double center = std::sqrt(
        blah2::detection::integrated_cfar::alpha(.001, count, cpis));
      for (double value : {std::nextafter(center, 0.0), center,
          std::nextafter(center, std::numeric_limits<double>::infinity())}) {
        threshold.data[0] = {{1, 0}, {1, -0.0}, {value, 0}, {1, 0}, {1, 0}};
        CfarDetector1D detector(.001, 0, 2, 0, 0, cpis);
        auto expected = maskedReference(threshold, validCells, cpis, 0, 2, .001);
        auto actual = detector.process(&threshold, validCells);
        compare(*actual, *expected);
        ++cases;
      }
    }
  }
  CfarDetector1D detector(.001, 0, 2, 0, 0, 8);
  bool rejected = false;
  try { detector.process(&threshold, std::vector<uint8_t>{1}); }
  catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "CFAR accepted a malformed validity mask");
  return cases + 1;
}
void matchedSingleCutRegression() {
  Map<std::complex<double>> map(3, 17);
  fill(map, 772);
  CfarDetector1D detector(.5, 0, 6, -9, 1);
  const size_t cells = map.rows() * map.cols();
  std::vector<uint8_t> cuts(cells), routing(cells);
  std::vector<double> powers(cells);
  std::vector<CfarDetector1D::Training> training(cells);
  size_t cases = 0;
  for (uint32_t row : {0u, 1u, 2u}) for (uint32_t column : {0u, 1u, 8u, 16u})
    for (uint32_t count : {1u, 6u}) for (double sum : {0., 1., 6.})
      for (double value : {0., std::nextafter(1., 0.), 1., std::nextafter(1., 2.), 2.})
        for (bool routed : {false, true}) {
          const size_t cut = size_t(row) * map.cols() + column;
          std::fill(cuts.begin(), cuts.end(), 0);
          cuts[cut] = 1; routing[cut] = routed;
          map.data[row][column] = {value, -0.};
          powers[cut] = std::norm(map.data[row][column]);
          training[cut] = {sum, count};
          CfarDetector1D::Trials expected, actual;
          expected.maximumObservations = 1; expected.observationCells = &routing;
          expected.evaluated = 7; expected.accepted = 4; expected.maximumCutToThreshold = .5;
          expected.strongest.push_back({0, 0, 100., 1., 100.});
          actual = expected;
          auto reference = detector.process(&map, cuts, nullptr, nullptr, 2, nullptr, &expected,
            &powers, nullptr, &training);
          const auto decision = detector.processMatchedCut(map, row, column, training[cut], actual);
          const double threshold = detector.matchedThreshold(training[cut]);
          const double expectedRatio = threshold > 0 ? std::min(std::numeric_limits<double>::max(),
            powers[cut] / threshold) : powers[cut] > 0 ? std::numeric_limits<double>::max() : 0.;
          require(decision.power == powers[cut] && decision.ratio == expectedRatio &&
            bool(decision.detection) == (reference->get_nDetections() > 0), "Matched CUT decision changed");
          if (decision.detection) compare(*decision.detection, *reference);
          require(actual.evaluated == expected.evaluated && actual.accepted == expected.accepted &&
            actual.nonfinite == expected.nonfinite && actual.maximumCutToThreshold == expected.maximumCutToThreshold &&
            actual.observationEligible == expected.observationEligible && actual.strongest.size() == expected.strongest.size(),
            "Matched CUT counters changed");
          if (!expected.strongest.empty()) {
            const auto& a = actual.strongest.front(); const auto& b = expected.strongest.front();
            require(a.row == b.row && a.column == b.column && a.power == b.power &&
              a.threshold == b.threshold && a.ratio == b.ratio, "Matched CUT observation changed");
          }
          ++cases;
        }
  CfarDetector1D::Trials trials;
  // Geometric validation belongs to the enabled native detector domain.
  const auto gated = detector.processMatchedCut(map, 1, 0, {1., 99}, trials);
  require(!trials.evaluated && !gated.detection, "Gated matched CUT was charged");
  for (const CfarDetector1D::Training malformed : {CfarDetector1D::Training{0., 0},
      {1., 99}, {-1., 1}, {std::numeric_limits<double>::infinity(), 1}}) {
    bool refused = false;
    try { detector.processMatchedCut(map, 0, 8, malformed, trials); }
    catch (const std::invalid_argument&) { refused = true; }
    require(refused, "Matched CUT accepted invalid positive-count training");
  }
  const blah2::integration::EvidenceWorkBudget expired{std::chrono::steady_clock::time_point::min()};
  bool expiredRefused = false;
  try { detector.processMatchedCut(map, 0, 8, {1., 1}, trials, &expired); }
  catch (const std::runtime_error&) { expiredRefused = true; }
  require(expiredRefused && !trials.evaluated, "Expired matched CUT was charged");
  std::cout << "Single matched CUT exact-output cases passed: " << cases << '\n';
}
void observationRegression() {
  Map<std::complex<double>> map(3,5);
  map.delay={0,1,2,3,4};map.doppler={-10,0,10};map.noisePower=0;
  for(auto& row:map.data)row={{1,0},{1,0},{100,0},{1,0},{1,0}};
  CfarDetector1D detector(.001,0,1,1,5);
  CfarDetector1D::Trials trials;
  auto observed=detector.process(&map,nullptr,nullptr,
    std::numeric_limits<std::size_t>::max(),nullptr,&trials);
  auto ordinary=detector.process(&map);compare(*observed,*ordinary);
  require(trials.evaluated==8&&trials.accepted==2&&!trials.nonfinite,
    "Observed population ignored delay/Doppler gates or pre-centroid decisions");
  trials={};uint64_t truncated=0;
  auto bounded=detector.process(&map,nullptr,nullptr,1,&truncated,&trials);
  require(bounded->get_nDetections()==1&&truncated==1&&trials.accepted==2,
    "Observed false-alarm population used truncated published candidates");
  std::vector<uint8_t> valid(15,0);valid[2]=valid[12]=1;trials={};
  detector.process(&map,valid,nullptr,nullptr,
    std::numeric_limits<std::size_t>::max(),nullptr,&trials);
  require(!trials.evaluated&&!trials.accepted,
    "CUTs with no valid training cells invented evaluated exposure");
  valid[1]=valid[11]=1;trials={};
  detector.process(&map,valid,nullptr,nullptr,
    std::numeric_limits<std::size_t>::max(),nullptr,&trials);
  require(trials.evaluated==4&&trials.accepted==2,
    "Masked CUT/training population was not measured");
  map.data[0][2]={std::numeric_limits<double>::infinity(),0};trials={};
  detector.process(&map,nullptr,nullptr,
    std::numeric_limits<std::size_t>::max(),nullptr,&trials);
  require(trials.nonfinite>0,"Nonfinite trials were silently counted as finite negatives");
}
void apertureTrainingRegression() {
  Map<std::complex<double>> map(1,5);
  map.delay={0,1,2,3,4}; map.doppler={10}; map.noisePower=0;
  for (auto& value : map.data[0]) value={2,0};
  const double threshold=blah2::detection::integrated_cfar::alpha(.01,4,1);
  map.data[0][2]={std::sqrt(threshold*1.1),0};
  CfarDetector1D detector(.01,0,2,0,0);
  require(detector.process(&map)->get_nDetections()==0,
    "Phase-max fixture no longer rejects under its inflated background");
  std::vector<double> training(5,1);
  CfarDetector1D::Trials trials;
  const auto detected=detector.process(&map,nullptr,nullptr,
    std::numeric_limits<std::size_t>::max(),nullptr,&trials,nullptr,&training);
  require(detected->get_nDetections()==1&&detected->get_delay()[0]==2&&
    std::abs(trials.maximumCutToThreshold-1.1)<1e-12,
    "CFAR did not use the separate aperture training statistic");
  for (const auto& malformed : {std::vector<double>{1},
      std::vector<double>{1,1,-1,1,1},
      std::vector<double>{1,1,std::numeric_limits<double>::quiet_NaN(),1,1}}) {
    bool rejected=false;
    try { detector.process(&map,nullptr,nullptr,std::numeric_limits<std::size_t>::max(),
      nullptr,nullptr,nullptr,&malformed); }
    catch (const std::invalid_argument&) { rejected=true; }
    require(rejected,"CFAR accepted malformed aperture training power");
  }
  std::vector<CfarDetector1D::Training> matched(5); matched[2] = {4, 4};
  const std::vector<uint8_t> selected{0,0,1,0,0};
  CfarDetector1D::Trials observed; observed.maximumObservations = 2;
  require(detector.process(&map,selected,nullptr,nullptr,
    std::numeric_limits<std::size_t>::max(),nullptr,&observed,nullptr,nullptr,&matched)->get_nDetections()==1 &&
    observed.evaluated==1 && observed.strongest.size()==1 && observed.strongest[0].column==2,
    "Matched training was conditioned on neighboring CUT-selection masks");
  for (const auto malformed : {CfarDetector1D::Training{4,5}, {-1,4},
      {std::numeric_limits<double>::quiet_NaN(),4}, {1,0}}) {
    matched[2] = malformed; bool rejected = false;
    try { detector.process(&map,selected,nullptr,nullptr,
      std::numeric_limits<std::size_t>::max(),nullptr,nullptr,nullptr,nullptr,&matched); }
    catch (const std::invalid_argument&) { rejected=true; }
    require(rejected,"CFAR accepted malformed matched-hypothesis training");
  }
  CfarDetector1D::Trials ranked; ranked.maximumObservations = 2;
  detector.process(&map,nullptr,nullptr,1,nullptr,&ranked,nullptr,&training);
  require(ranked.strongest.size()==2 && ranked.strongest[0].column==2 &&
    ranked.strongest[0].ratio >= ranked.strongest[1].ratio,
    "Bounded CFAR candidate ranking lost strongest-ratio order");
}
// Independent statistical oracle for the coherent detector's PFA allocation.
// These alternatives are deliberately test-only: a Gaussian null simulation is
// not retained-IQ or false-track qualification and cannot select live policy.
void coherentPolicyRegression() {
  constexpr unsigned training = 12, cells = training + 1, depths[] = {2, 4, 8};
  constexpr unsigned calibrationCount = 4096, nullCount = 8192, positiveCount = 1024;
  constexpr double familyPfa = .05, declaredTrials = 4 + 8 + 16;
  const auto alpha = [](double p, unsigned depth = 1) {
    return blah2::detection::integrated_cfar::alpha(p, training, depth);
  };
  const double currentAlpha = alpha(familyPfa / 2);
  const double coherentAlpha = alpha(familyPfa / (2 * declaredTrials));
  const double hybridCoherentAlpha = alpha(familyPfa / (4 * declaredTrials));
  std::array<double, 3> depthAlpha{}, hybridPowerAlpha{};
  double commonAllocation = 0, depthAllocation = 0, hybridAllocation = familyPfa / 2;
  for (unsigned d = 0; d < 3; ++d) {
    depthAlpha[d] = alpha(familyPfa / (6 * (2 * depths[d])));
    hybridPowerAlpha[d] = alpha(familyPfa / 12, depths[d]);
    commonAllocation += 2 * depths[d] * familyPfa / (2 * declaredTrials);
    depthAllocation += 2 * depths[d] * familyPfa / (6 * (2 * depths[d]));
    hybridAllocation += familyPfa / 12 + 2 * depths[d] * familyPfa / (4 * declaredTrials);
  }
  require(std::abs(commonAllocation - familyPfa / 2) < 1e-15 &&
    std::abs(depthAllocation - familyPfa / 2) < 1e-15 &&
    std::abs(hybridAllocation - familyPfa) < 1e-15,
    "Coherent depth/phase or hybrid allocation exceeded the declared PFA");

  std::array<std::array<std::array<std::complex<double>, 8>, 16>, 3> rotations{};
  for (unsigned d = 0; d < 3; ++d)
    for (unsigned phase = 0; phase < 2 * depths[d]; ++phase)
      for (unsigned age = 0; age < depths[d]; ++age)
        rotations[d][phase][age] = std::polar(1.,
          2 * std::acos(-1.) * phase * age / (2 * depths[d]));
  struct Scores {
    double current = 0;
    std::array<double, 3> coherent{}, power{}, currentTraining{}, apertureTraining{}, matchedTraining{}, phaseUnion{};
    double maximum() const { return *std::max_element(coherent.begin(), coherent.end()); }
  };
  std::mt19937 generator(275698);
  std::normal_distribution<double> normal(0, std::sqrt(.5));
  const auto sample = [&](bool positive, bool fallingNoise, bool correlated = false) {
    std::array<std::array<std::complex<double>, cells>, 8> samples{};
    for (unsigned age = 0; age < 8; ++age)
      for (unsigned cell = 0; cell < cells; ++cell) {
        const double scale = fallingNoise && age ? 10. : 1.;
        samples[age][cell] = correlated && age ? samples[0][cell] :
          scale * std::complex<double>{normal(generator), normal(generator)};
        if (positive && cell == 0 && (!correlated || !age)) samples[age][cell] += 1.25;
      }
    double currentNoise = 0;
    for (unsigned cell = 1; cell < cells; ++cell) currentNoise += std::norm(samples[0][cell]);
    currentNoise /= training;
    Scores result;
    result.current = std::norm(samples[0][0]) / currentNoise;
    for (unsigned d = 0; d < 3; ++d) {
      std::array<double, cells> coherent{}, power{};
      std::array<std::array<double, cells>, 16> phasePower{}; unsigned winner = 0;
      for (unsigned cell = 0; cell < cells; ++cell) {
        for (unsigned age = 0; age < depths[d]; ++age)
          power[cell] += std::norm(samples[age][cell]) / depths[d];
        for (unsigned phase = 0; phase < 2 * depths[d]; ++phase) {
          std::complex<double> sum{};
          for (unsigned age = 0; age < depths[d]; ++age)
            sum += samples[age][cell] * rotations[d][phase][age];
          phasePower[phase][cell] = std::norm(sum) / depths[d];
          if (!cell && phasePower[phase][cell] > coherent[cell]) winner = phase;
          coherent[cell] = std::max(coherent[cell], phasePower[phase][cell]);
        }
      }
      double coherentNoise = 0, powerNoise = 0;
      for (unsigned cell = 1; cell < cells; ++cell) {
        coherentNoise += coherent[cell] / training;
        powerNoise += power[cell] / training;
      }
      result.coherent[d] = coherent[0] / coherentNoise;
      result.power[d] = power[0] / powerNoise;
      result.currentTraining[d] = coherent[0] / currentNoise;
      result.apertureTraining[d] = coherent[0] / powerNoise;
      for (unsigned phase = 0; phase < 2 * depths[d]; ++phase) {
        double noise = 0;
        for (unsigned cell = 1; cell < cells; ++cell) noise += phasePower[phase][cell] / training;
        const double ratio = noise > 0 ? phasePower[phase][0] / noise : 0;
        if (phase == winner) result.matchedTraining[d] = ratio;
        result.phaseUnion[d] = std::max(result.phaseUnion[d], ratio);
      }
    }
    return result;
  };
  blah2::detection::EmpiricalNullCalibrator empirical(calibrationCount, calibrationCount);
  for (unsigned i = 0; i < calibrationCount; ++i)
    empirical.add("max-2-4-8", sample(false, false).maximum());
  empirical.freeze();
  require(empirical.minimumResolvableP("max-2-4-8") > 1e-5 / 2,
    "A small max-statistic calibration incorrectly claimed operational rare-tail resolution");
  const auto decisions = [&](const Scores& scores) {
    const bool current = scores.current > currentAlpha;
    std::array<bool, 9> result{current, current, current, current, current, current, current, current, current};
    result[2] |= empirical.upperTailP("max-2-4-8", scores.maximum()) <= familyPfa / 2;
    for (unsigned d = 0; d < 3; ++d) {
      result[0] |= scores.coherent[d] > coherentAlpha;
      result[1] |= scores.coherent[d] > depthAlpha[d];
      result[3] |= scores.coherent[d] > hybridCoherentAlpha || scores.power[d] > hybridPowerAlpha[d];
      result[4] |= scores.currentTraining[d] > coherentAlpha;
      result[5] |= scores.apertureTraining[d] > coherentAlpha;
      result[6] |= scores.apertureTraining[d] > hybridCoherentAlpha || scores.power[d] > hybridPowerAlpha[d];
      result[7] |= scores.matchedTraining[d] > hybridCoherentAlpha;
      result[8] |= scores.phaseUnion[d] > hybridCoherentAlpha;
    }
    return result;
  };
  std::array<unsigned, 9> nulls{}, positives{}, falling{}, correlated{};
  for (unsigned i = 0; i < nullCount; ++i) {
    const auto ordinary = decisions(sample(false, false));
    const auto adversarial = decisions(sample(false, true));
    const auto repeated = decisions(sample(false, false, true));
    for (unsigned policy = 0; policy < nulls.size(); ++policy) {
      nulls[policy] += ordinary[policy]; falling[policy] += adversarial[policy];
      correlated[policy] += repeated[policy];
    }
  }
  for (unsigned i = 0; i < positiveCount; ++i) {
    const auto detected = decisions(sample(true, false));
    for (unsigned policy = 0; policy < positives.size(); ++policy) positives[policy] += detected[policy];
  }
  const double tolerance = 4 * std::sqrt(familyPfa * (1 - familyPfa) / nullCount);
  for (unsigned policy = 0; policy < nulls.size(); ++policy)
    require(double(nulls[policy]) / nullCount < familyPfa + tolerance,
      "Coherent allocation exceeded the stationary null PFA regression bound");
  require(double(falling[0]) / nullCount < familyPfa + tolerance,
    "Aperture training failed the falling-noise null regression");
  require(double(falling[4]) / nullCount > 4 * familyPfa,
    "Current-only training adversary no longer exposes its unqualified noise-scale assumption");
  for (unsigned policy : {5u, 6u})
    require(double(falling[policy]) / nullCount < familyPfa + tolerance,
      "Power-aperture training failed the changing-noise null bound");
  require(positives[5] > positives[0] && positives[6] > positives[3],
    "Power-aperture training did not recover phase-coherent sensitivity");
  require(double(correlated[5]) / nullCount > 4 * familyPfa,
    "Identical-across-ages null no longer exposes the power-mean training scale error");
  for (unsigned policy : {7u, 8u}) {
    require(double(correlated[policy]) / nullCount < familyPfa + tolerance &&
      double(falling[policy]) / nullCount < familyPfa + tolerance,
      "Exact fixed-hypothesis complex training failed correlated/changing-noise null");
    require(positives[policy] > positives[0], "Exact matched training did not recover coherent sensitivity");
  }
  require(positives[8] >= positives[7], "Per-phase normalized union lost the numerator winner");
  // Second exact method, retained as a bounded research ablation: the best
  // numerator need not have the best CUT/training ratio. Charge the same
  // complete phase bank when testing each normalized hypothesis separately.
  double largestCut = -1, numeratorWinnerRatio = 0, normalizedWinnerRatio = 0;
  for (unsigned phase = 0; phase < 4; ++phase) {
    const auto rotation = std::polar(1., 2 * std::acos(-1.) * phase / 4);
    const double cut = std::norm(3. + rotation) / 2;
    const double noise = std::norm(10.1 + 9.9 * rotation) / 2;
    const double ratio = cut / noise;
    if (cut > largestCut) { largestCut = cut; numeratorWinnerRatio = ratio; }
    normalizedWinnerRatio = std::max(normalizedWinnerRatio, ratio);
  }
  require(numeratorWinnerRatio < hybridCoherentAlpha && normalizedWinnerRatio > hybridCoherentAlpha,
    "Per-hypothesis normalized-union fixture no longer recovers the non-numerator winner");
  // Research ablation only: this power-mean Laplace bound additionally needs
  // temporal independence, disproved by the correlated null above. It is not
  // an automatic production acceptance route.
  // Exact Gaussian null tail with independent temporal variance weights. The
  // ordinary one-look coefficient is conservative; the most concentrated
  // aperture reaches its bound, so Gamma-L coefficients are not justified.
  for (const auto& weights : {std::array<double, 8>{1,1,1,1,1,1,1,1},
      std::array<double, 8>{1,100,100,100,100,100,100,100},
      std::array<double, 8>{100,1,1,1,1,1,1,1},
      std::array<double, 8>{1,0,0,0,0,0,0,0}}) {
    double total = 0, survival = 1;
    for (double weight : weights) total += weight;
    for (double weight : weights)
      survival *= std::pow(1 + hybridCoherentAlpha * weight / (training * total), -double(training));
    require(survival <= familyPfa / (4 * declaredTrials) * (1 + 1e-12),
      "Aperture-power Laplace-product bound exceeded the charged trial probability");
  }
  const char* names[] = {"declared_trials", "equal_depth", "empirical_max", "budgeted_hybrid", "current_training",
    "aperture_power_rejected_correlated_null", "aperture_power_union_rejected_correlated_null",
    "cut_matched_complex", "per_phase_matched_complex_union"};
  std::cout << "coherent_policy,null/" << nullCount << ",positive/" << positiveCount
    << ",falling_noise_null/" << nullCount << ",identical_age_null/" << nullCount << '\n';
  for (unsigned policy = 0; policy < nulls.size(); ++policy)
    std::cout << names[policy] << ',' << nulls[policy] << ',' << positives[policy] << ',' << falling[policy]
      << ',' << correlated[policy] << '\n';
}
void regression() {
  matchedSingleCutRegression();
  observationRegression();
  apertureTrainingRegression();
  coherentPolicyRegression();
  size_t cases = 0;
  for (const unsigned columns : {1, 2, 3, 7, 32, 256}) {
    Map<std::complex<double>> map(7, columns);
    fill(map, 7301 + columns);
    const auto original = map.data;
    for (int fixture = 0; fixture < 5; ++fixture) {
      map.data = original;
      if (fixture == 1) {
        for (auto& row : map.data) for (auto& sample : row) sample = {0, 0};
      } else if (fixture == 2) {
        for (auto& row : map.data) for (auto& sample : row) sample *= 1e-100;
      } else if (fixture == 3) {
        for (auto& row : map.data) {
          row[0] = {std::numeric_limits<double>::infinity(), 0};
          if (columns > 1) row[1] = {std::numeric_limits<double>::quiet_NaN(), 0};
        }
      } else if (fixture == 4) {
        for (auto& row : map.data)
          for (size_t column = 0; column < row.size(); ++column)
            row[column] = {row[column].real(), column % 2 ? -0.0 : 0.0};
      }
      for (int guard : {0, 1, 8, 127}) for (int train : {1, 3, 127})
        for (double pfa : {1e-12, .001, .9}) for (int minDelay : {-10, 0, 100})
          for (double minDoppler : {0., 5., 20.}) {
            CfarDetector1D detector(pfa, guard, train, minDelay, minDoppler);
            auto expected = legacyCfar(map, pfa, guard, train, minDelay, minDoppler);
            auto actual = detector.process(&map);
            compare(*actual, *expected);
            ++cases;
          }
    }
  }
  // Values adjacent to the strict threshold must not change acceptance.
  Map<std::complex<double>> threshold(1, 5);
  threshold.delay = {0, 1, 2, 3, 4}; threshold.doppler = {10};
  threshold.noisePower = 0;
  const double center = std::sqrt(4.0 * (std::pow(.001, -1.0 / 4) - 1));
  for (double value : {std::nextafter(center, 0.), center,
      std::nextafter(center, std::numeric_limits<double>::infinity())}) {
    threshold.data[0] = {{1, 0}, {1, 0}, {value, 0}, {1, 0}, {1, 0}};
    CfarDetector1D detector(.001, 0, 2, 0, 0);
    auto expected = legacyCfar(threshold, .001, 0, 2, 0, 0);
    auto actual = detector.process(&threshold);
    compare(*actual, *expected);
  }
  std::cout << "CFAR exact-output fixtures passed: " << cases + 3 +
    integratedRegression() << '\n';
}
void benchmark() {
  using Clock = std::chrono::steady_clock;
  std::cout << "rows,delay_bins,legacy_ms,optimized_ms\n";
  for (unsigned rows : {321, 961, 1921}) {
    Map<std::complex<double>> map(rows, 256);
    fill(map, 4281);
    CfarDetector1D detector(.0001, 2, 8, -10, 0);
    double legacyMs = 0, optimizedMs = 0;
    for (unsigned repeat = 0; repeat < 8; ++repeat) {
      std::unique_ptr<Detection> legacy, optimized;
      for (unsigned order = 0; order < 2; ++order) {
        const bool baseline = ((repeat + order) % 2) == 0;
        const auto begin = Clock::now();
        if (baseline) legacy = legacyCfar(map, .0001, 2, 8, -10, 0);
        else optimized = detector.process(&map);
        const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        if (baseline) legacyMs += elapsed;
        else optimizedMs += elapsed;
      }
      compare(*legacy, *optimized);
    }
    std::cout << rows << ",256," << legacyMs / 8 << ',' << optimizedMs / 8 << '\n';
  }
}
}
int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string(argv[1]) == "--benchmark") benchmark();
    else regression();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n'; return 1;
  }
}
