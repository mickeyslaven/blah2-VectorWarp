/// Wiener-Hopf clutter cancellation with reusable full/block FFT workspaces.
#pragma once

#include "data/IqData.h"
#include <armadillo>
#include <complex>
#include <cstdint>
#include <fftw3.h>
#include <memory>
#include <vector>

class WienerHopf {
  struct Impl;
  std::unique_ptr<Impl> impl_;
public:
  // An immutable, rotated reference CPI shared by concurrent surveillance
  // paths. Filtering still uses each path's private FFT workspaces.
  class PreparedReference {
    friend class WienerHopf;
    int32_t delayMin_;
    uint32_t taps_, samples_, filterLength_;
    double relativeDiagonalLoading_ = 0;
    std::vector<std::complex<double>> rotated_, spectrum_, paddedSpectrum_;
    arma::cx_mat cholesky_;
    arma::cx_vec correlation_;
    fftw_plan referencePlan_ = nullptr;
    fftw_plan correlationPlan_ = nullptr;
    fftw_plan paddedPlan_ = nullptr;
    double energy_ = 0;
    bool valid_ = false;
  public:
    // Replay/CPU-only numerical conditioning. Zero preserves the historical
    // covariance exactly; positive values add lambda * real(R00) to its diagonal.
    PreparedReference(int32_t delayMin, int32_t delayMax, uint32_t nSamples,
      double relativeDiagonalLoading = 0);
    ~PreparedReference();
    PreparedReference(const PreparedReference&) = delete;
    PreparedReference& operator=(const PreparedReference&) = delete;
    bool prepare(const IqData& reference);
    // Replay diagnostic only: factor pivot spread, NOT a reciprocal condition number.
    double cholesky_diagonal_ratio() const;
  };

  struct FilteredView {
    const std::complex<double>* rotatedReference;
    const std::complex<double>* filteredSurveillance;
    uint32_t samples;
    int32_t delayMin;
    uint64_t generation;
  };

  struct ClutterMetrics {
    bool available = false;
    bool referenceAvailable = false;
    double ccrDb = 0;
    double prePowerDb = 0;
    double postPowerDb = 0;
    double referencePowerDb = 0;
    double directPathIsolationDb = 0;
    double preEnergy = 0;
    double postEnergy = 0;
    double referenceEnergy = 0;
  };

  enum class Workspace { Pi, SharedReference };
  WienerHopf(int32_t delayMin, int32_t delayMax, uint32_t nSamples,
             Workspace workspace = Workspace::Pi,
             double relativeDiagonalLoading = 0,
             uint32_t workerSlots = 0);
  ~WienerHopf();
  WienerHopf(const WienerHopf&) = delete;
  WienerHopf& operator=(const WienerHopf&) = delete;
  uint32_t filter_fft_length() const;
  // Includes the caller; reports the actual bounded blocked-transform team.
  uint32_t worker_slots() const;
  bool process(IqData* reference, IqData* surveillance, bool borrowOutput = false);
  bool process_float(const std::complex<float>* reference,
    const std::complex<float>* surveillance, uint32_t samples);
  bool process(const PreparedReference& reference, IqData* surveillance);
  FilteredView filtered_view() const;
  ClutterMetrics last_metrics() const;
  std::vector<std::complex<double>> last_weights() const;
};
