#ifndef COHERENT_BEAM_BANK_H
#define COHERENT_BEAM_BANK_H

#include "data/Map.h"

#include <array>
#include <complex>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

class CoherentBeamBank
{
public:
  struct Config
  {
    double frequencyHz = 0;
    uint32_t beams = 12;
    std::vector<std::array<double, 3>> positionsM;
    double directPathAzimuthRad = 0;
    double directPathNullDb = 0;
    // Optional row-major measured responses: beams x positionsM.size().
    std::vector<std::complex<double>> measuredResponses;
    // Fixed-transmitter response is out-of-band from the aircraft beam bank.
    std::vector<std::complex<double>> measuredDirectResponse;
  };

  explicit CoherentBeamBank(const Config& config);

  struct CalibrationRecipe {
    uint32_t channels=0,beams=0;
    double nullFraction=0;
    std::vector<std::complex<double>> target,direct,idealDirect;
  };
  CalibrationRecipe calibrationRecipe() const;
  void calibrate(const std::vector<std::complex<double>>& directPathWeights,
    const double* channelScale = nullptr);

  // A calibrated beam cancels the eigenvector's global phase, whereas the
  // physical-anchor pilot still measures it. Restore this unit phasor to a
  // selected projection before applying that pilot. The index is the fixed
  // physical pilot channel in the calibration vector, never a chosen beam.
  static std::optional<std::complex<double>> selectedReferenceGauge(
    const std::vector<std::complex<double>>& directPathWeights, uint32_t anchorIndex);

  std::unique_ptr<Map<std::complex<double>>> process(
    const std::vector<Map<std::complex<double>> *>& maps) const;

  // Reuse an exclusively owned product matrix across CPIs. The numerical
  // operation and axis propagation are identical to process().
  void process_into(const std::vector<Map<std::complex<double>> *>& maps,
    Map<std::complex<double>>& fused, std::vector<uint32_t>* selectedBeams = nullptr,
    Map<std::complex<double>>* selectedComplex = nullptr) const;

  // Preserve the selected beam's complex CAF value for phase-history
  // experiments.  The accepted production projection above remains a real
  // amplitude, so adding coherent qualification cannot silently change the
  // detector statistic or its calibrated threshold.
  void process_coherent_into(const std::vector<Map<std::complex<double>> *>& maps,
    Map<std::complex<double>>& fused, std::vector<uint32_t>* selectedBeams) const;

  struct MvdrConfig
  {
    // Empirically validated on real 5-ch rooftop UCA RF captures: guard=2 / train=5
    // keeps strong ATSC CAF sidelobes out of the covariance ring, and loading=1.0
    // prevents steering-vector mismatch self-nulling while preserving +0.4..+3.7 dB
    // loaded-AMF gain with near-zero null tail inflation.
    uint32_t guardRadius = 2;
    uint32_t trainingRadius = 5;
    double diagonalLoading = 1.0;
  };

  struct BearingCandidate
  {
    uint32_t beamIndex = 0; // 1-based beam index
    double azimuthRad = 0;
    double power = 0;
    double relativePowerDb = 0;
    bool usedMvdr = false;
  };

  // Frozen spatial beamformer weights captured on a seed/prior CPI and held
  // constant across a multi-CPI (e.g. 4-8 CPI) coherent integration window so
  // per-CPI beam switching or LCMV covariance fluctuations inject zero phase
  // steps while preserving the exact configured direct-path null.
  //
  // Inner-product convention (matching calibratedWeights() / weights_):
  //   weights[c] stores the multiply-then-sum coefficient conj(w_hermitian[c]),
  //   so projection is y = sum_c weights[c] * x[c] = w_hermitian^H * x.
  struct FrozenWindowWeights
  {
    bool valid = false;
    bool usedLcmv = false;
    uint32_t beamIndex = 0; // 1-based selected beam index
    std::vector<std::complex<double>> weights;
    double whiteNoiseGain = 1.0; // sum_c |weights[c]|^2
  };

  // Freeze the winning spatial weight vector at (row, col) on the seed/prior CPI.
  // When mvdr == nullptr, freezes the winning calibrated conventional beam weight
  // vector weights_[bestBeam]. When mvdr != nullptr, freezes the loaded-covariance
  // LCMV weight vector (matching process_mvdr_coherent_into, falling back cleanly
  // to calibrated conventional weights if the covariance ring is ill-conditioned).
  FrozenWindowWeights freezeBeamWeightsAt(
    const std::vector<Map<std::complex<double>> *>& maps,
    uint32_t row, uint32_t col,
    const MvdrConfig* mvdr = nullptr) const;

  // Project a single cell (row, col) using frozen spatial weights:
  //   y = sum_c frozen.weights[c] * maps[c]->data[row][col]
  // Returns std::nullopt if frozen is invalid, dimensions mismatch, (row, col)
  // is out of bounds, or any sample/weight is non-finite.
  std::optional<std::complex<double>> projectCellWithFrozenWeights(
    const std::vector<Map<std::complex<double>> *>& maps,
    uint32_t row, uint32_t col,
    const FrozenWindowWeights& frozen) const;

  // Project an entire ambiguity map using frozen spatial weights, preserving
  // delay and doppler axis metadata. Matches projectCellWithFrozenWeights at
  // every cell.
  void projectMapWithFrozenWeights(
    const std::vector<Map<std::complex<double>> *>& maps,
    const FrozenWindowWeights& frozen,
    Map<std::complex<double>>& out) const;

  // Pre-detection loaded-covariance MVDR / unit-variance Adaptive Matched Filter.
  // Suppresses correlated directional multipath/interference while preserving
  // exact target complex phase for downstream 2/4/8-CPI phase-coherent
  // integration. Safely falls back per cell to calibrated conventional steering
  // if the local covariance matrix is ill-conditioned.
  void process_mvdr_coherent_into(
    const std::vector<Map<std::complex<double>> *>& maps,
    const MvdrConfig& mvdr,
    Map<std::complex<double>>& fused,
    std::vector<uint32_t>* selectedBeams,
    Map<std::complex<double>>* selectedComplex = nullptr,
    bool preservePhase = false) const;

  // Canonical host-side bearing lobe extraction (up to maxPeaks aperture-separated
  // local maxima with parabolic sub-beam refinement) so multi-channel arrays
  // running canonical phase-coherent integration can publish bearing lobes
  // without requiring the resident private tracker.
  std::vector<BearingCandidate> extractBearingCandidates(
    const std::vector<Map<std::complex<double>> *>& maps,
    uint32_t row, uint32_t column,
    uint32_t maxPeaks = 3,
    const MvdrConfig* mvdr = nullptr) const;

  // Offline diagnostics may retain the complete bank, while the production
  // map path below continues to expose only the maximum. Both paths use the
  // exact calibrated weights held by this object.
  std::vector<double> powerBankAt(
    const std::vector<Map<std::complex<double>> *>& maps,
    uint32_t row, uint32_t column) const;
  std::vector<double> powerBank(
    const std::vector<std::complex<double>>& channels) const;
  std::vector<std::complex<double>> complexBank(
    const std::vector<std::complex<double>>& channels) const;

  // Immutable snapshot of the exact calibrated multiply-then-sum bank used
  // for this CPI. Temporal coherent processing must hold one of these physical
  // projections across its aperture; a sequence of independently selected
  // winning phasors does not share a phase gauge.
  const std::vector<std::vector<std::complex<double>>>& calibratedWeights() const noexcept
  { return weights_; }

private:
  std::complex<double> idealRelativeResponse(size_t channel,double targetX,double targetY,
    double directX,double directY) const;
  void processSelected(const std::vector<Map<std::complex<double>> *>& maps,
    Map<std::complex<double>>& fused, std::vector<uint32_t>* selectedBeams,
    bool preservePhase, Map<std::complex<double>>* selectedComplex = nullptr) const;
  double waveNumber_ = 0;
  double directPathAzimuthRad_ = 0;
  double directPathNullDb_ = 0;
  std::vector<std::array<double, 3>> positionsM_;
  std::vector<std::complex<double>> measuredResponses_;
  std::vector<std::complex<double>> measuredDirectResponse_;
  std::vector<std::vector<std::complex<double>>> weights_;
  std::vector<std::complex<double>> flatWeights_;
  // Un-nulled calibrated physical steering vectors a_b (unit L2 norm) and
  // calibrated direct-path steering vector a_dp (unit L2 norm) used by LCMV/MVDR
  // so adaptive nulling preserves exact direct-path attenuation and target phase.
  std::vector<std::vector<std::complex<double>>> physicalSteering_;
  std::vector<std::complex<double>> directPathSteering_;
};

#endif
