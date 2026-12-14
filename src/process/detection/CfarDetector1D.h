/// @file CfarDetector1D.h
/// @class CfarDetector1D
/// @brief A class to implement a 1D CFAR detector.
/// @details Converts an AmbiguityMap to DetectionData. 1D CFAR operates across delay, to minimise detections from the zero-Doppler line.
/// @author 30hours

#ifndef CFARDETECTOR1D_H
#define CFARDETECTOR1D_H

#include "data/Map.h"
#include "data/Detection.h"
#include <stdint.h>
#include <complex>
#include <memory>
#include <vector>
#include <limits>
#include "process/detection/IntegratedCfar.h"

namespace blah2::integration { struct EvidenceWorkBudget; }

class CfarDetector1D
{
private:
  /// @brief Probability of false alarm, numeric in [0,1]
  double pfa;

  /// @brief Number of single-sided guard cells.
  int8_t nGuard;

  /// @brief Number of single-sided training cells.
  int8_t nTrain;

  /// @brief Minimum delay to process detections (bins).
  int32_t minDelay;

  /// @brief Minimum absolute Doppler to process detections (Hz).
  double minDoppler;

  /// @brief Number of independent power samples averaged into each map cell.
  uint32_t integrationCpis;

public:
  /// @brief Select training-window evaluation strategy for unmasked rows.
  enum class TrainingMode {
    /// Automatically choose exact shared rejection when profitable, else orderedTrainingSums.
    autoSelect,
    /// Always use the original full orderedTrainingSums reference path.
    orderedReference,
    /// Force exact shared-block lower-bound rejection (for testing/benchmarking).
    sharedRejection
  };

  /// @brief Optional per-call work counters for benchmarking and verification.
  struct Diagnostics {
    uint64_t trainingAdditions = 0;
    uint64_t cutsEvaluated = 0;
    uint64_t cutsRejectedByBound = 0;
    uint64_t cutsFallbackExact = 0;
    uint64_t rowsUsedShared = 0;
    uint64_t rowsUsedReference = 0;
    uint32_t blockWidth = 0;
  };

private:
  TrainingMode trainingMode = TrainingMode::autoSelect;
  uint32_t sharedBlockWidth = 0;
  Diagnostics* diagnostics = nullptr;

public:
  struct Training { double sum = 0; uint32_t count = 0; };
  struct FixedTraining {
    std::vector<double> power;
    std::vector<Training> training;
    uint64_t repairs = 0;
  };
  // Bounded offline fixed-hypothesis preparation. Tree prefixes avoid a new
  // training-window projection at each CUT; uncertain thresholds use the
  // canonical ordered sum. A repair quota refuses the entire coherent arm.
  FixedTraining fixedHypothesisTraining(const Map<std::complex<double>>& map,
    const std::vector<uint8_t>& valid, uint64_t maximumRepairs,
    const blah2::integration::EvidenceWorkBudget* budget = nullptr) const;
  double matchedThreshold(const Training& training) const;
  struct Observation {
    uint32_t row = 0, column = 0;
    double power = 0, threshold = 0, ratio = 0;
  };
  // Optional replay observation at the actual pre-centroid comparison. Counts
  // include each ready temporal-bank CUT once, never the display-grid size.
  struct Trials {
    uint64_t evaluated = 0, accepted = 0, nonfinite = 0;
    double maximumCutToThreshold = 0;
    // Optional bounded strongest-ratio diagnostic/routing sample. Admission
    // still charges every configured trial, not this selected subset.
    uint32_t maximumObservations = 0;
    // Routing only: never changes CUT acceptance or training support.
    const std::vector<uint8_t>* observationCells = nullptr;
    uint64_t observationEligible = 0; // Finite CFAR CUTs admitted by routing only.
    std::vector<Observation> strongest;
  };
  struct MatchedDecision {
    double power = 0, ratio = 0;
    std::unique_ptr<Detection> detection;
  };
  // One enabled CUT with positive-count, ordered training. Keep the
  // comparison receipt on every call and only construct a detection on acceptance.
  MatchedDecision processMatchedCut(const Map<std::complex<double>>& map, uint32_t row,
    uint32_t column, const Training& training, Trials& trials,
    const blah2::integration::EvidenceWorkBudget* budget = nullptr) const;
  /// @brief Constructor.
  /// @param pfa Probability of false alarm, numeric in [0,1].
  /// @param nGuard Number of single-sided guard cells.
  /// @param nTrain Number of single-sided training cells.
  /// @param minDelay Minimum delay to process detections (bins).
  /// @param minDoppler Minimum absolute Doppler to process detections (Hz).
  /// @return The object.
  CfarDetector1D(double pfa, int8_t nGuard, int8_t nTrain, int32_t minDelay,
    double minDoppler, uint32_t integrationCpis = 1);

  /// @brief Destructor.
  /// @return Void.
  ~CfarDetector1D();
  uint32_t guardCells() const { return uint32_t(nGuard); }
  uint32_t trainingCells() const { return uint32_t(nTrain); }
  double falseAlarmProbability() const { return pfa; }
  int32_t minimumDelay() const { return minDelay; }
  double minimumAbsDoppler() const { return minDoppler; }
  void setTrainingMode(TrainingMode mode, uint32_t blockWidth = 0) {
    trainingMode = mode;
    sharedBlockWidth = blockWidth;
  }
  TrainingMode trainingModeSetting() const { return trainingMode; }
  uint32_t sharedBlockWidthSetting() const { return sharedBlockWidth; }
  void setDiagnostics(Diagnostics* value) { diagnostics = value; }
  std::unique_ptr<CfarDetector1D> forIntegration(uint32_t cpis,
      double trials = 1) const {
    auto detector = std::make_unique<CfarDetector1D>(pfa / trials, nGuard, nTrain,
      minDelay, minDoppler, cpis);
    detector->setTrainingMode(trainingMode, sharedBlockWidth);
    return detector;
  }
  /// @brief Implement the 1D CFAR detector.
  /// @param x Ambiguity map data of IQ samples.
  /// @param detectorPower Optional exact row-major power statistic. Temporal
  /// banks must provide this instead of re-squaring their display amplitudes.
  /// @param trainingPower Optional separate row-major training statistic.
  /// The caller must supply its null contract and matching aperture/support;
  /// this is incompatible with cellBackgroundPower subtraction.
  /// @param matchedTraining Optional per-CUT sum/count of training powers
  /// formed with that CUT's fixed hypothesis. Its geometric support is
  /// independent of validCells (the bounded CUT-selection mask). One-look
  /// exponential CFAR only; no automatic mean-power/Gamma substitution.
  /// @return Detections from the 1D CFAR detector.
  std::unique_ptr<Detection> process(Map<std::complex<double>> *x,
    const std::vector<std::vector<double>>* cellBackgroundPower = nullptr,
    const blah2::integration::EvidenceWorkBudget* budget = nullptr,
    std::size_t maximumDetections = std::numeric_limits<std::size_t>::max(),
    uint64_t* truncatedDetections = nullptr, Trials* trials = nullptr,
    const std::vector<double>* detectorPower = nullptr,
    const std::vector<double>* trainingPower = nullptr,
    const std::vector<Training>* matchedTraining = nullptr);

  /// @brief Exclude unavailable temporal CUTs and training cells. An empty
  /// mask preserves the original detector contract and arithmetic order.
  std::unique_ptr<Detection> process(Map<std::complex<double>> *x,
    const std::vector<uint8_t>& validCells,
    const std::vector<std::vector<double>>* cellBackgroundPower = nullptr,
    const blah2::integration::EvidenceWorkBudget* budget = nullptr,
    std::size_t maximumDetections = std::numeric_limits<std::size_t>::max(),
    uint64_t* truncatedDetections = nullptr, Trials* trials = nullptr,
    const std::vector<double>* detectorPower = nullptr,
    const std::vector<double>* trainingPower = nullptr,
    const std::vector<Training>* matchedTraining = nullptr);
};

#endif
