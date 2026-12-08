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
};

#endif
