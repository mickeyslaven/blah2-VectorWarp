/// @file SpectrumAnalyser.h
/// @class SpectrumAnalyser
/// @brief A class to generate frequency spectrum plots.
/// @details Simple decimate and FFT on CPI IQ data for frequency spectrum.
/// @author 30hours
/// @todo Potentially create k spectrum plots from sub-CPIs.
/// @todo FFT with HammingNumber class.

#ifndef SPECTRUMANALYSER_H
#define SPECTRUMANALYSER_H

#include "data/IqData.h"
#include "data/CanonicalSignal.h"
#include <stdint.h>
#include <fftw3.h>
#include <vector>

class SpectrumAnalyser
{
private:
  /// @brief Number of samples on input.
  uint32_t n;

  /// @brief Minimum bandwidth of frequency bin (Hz).
  double bandwidth;

  /// @brief Capture center frequency (Hz).
  double centerFrequency;

  /// @brief Decimation factor.
  uint32_t decimation;

  /// @brief FFTW plans for ambiguity processing.
  fftw_plan fftX;

  /// @brief FFTW storage for ambiguity processing.
  std::complex<double> *dataX;

  /// @brief Number of samples to perform FFT.
  uint32_t nfft;

  /// @brief Number of samples in decimated spectrum.
  uint32_t nSpectrum;

  /// @brief Resolution of spectrum (Hz).
  double resolution;

  // A divisible, sparse output grid can use a shorter folded transform while
  // producing the exact bins selected by the legacy full transform.
  bool folded = false;
  std::vector<std::complex<double>> blockPhase;
  std::vector<std::complex<double>> binPhase;

  template<class Samples>
  void processSamples(const Samples& samples, IqData* output, uint32_t maxWorkers);

public:
  /// @brief Constructor.
  /// @param n Number of samples on input.
  /// @param bandwidth Minimum bandwidth of frequency bin (Hz).
  /// @return The object.
  SpectrumAnalyser(uint32_t n, double bandwidth, double centerFrequency, double sampleRate);
  SpectrumAnalyser(const SpectrumAnalyser&) = delete;
  SpectrumAnalyser& operator=(const SpectrumAnalyser&) = delete;

  /// @brief Destructor.
  /// @return Void.
  ~SpectrumAnalyser();

  /// @brief Process spectrum data.
  /// @param x Reference samples.
  /// @param maxWorkers Optional upper bound on internal folding threads (0 = automatic).
  /// @return Void.
  void process(IqData *x, uint32_t maxWorkers = 0);

  // Borrow the current native capture CPI only for this call. Widen each
  // sample at its existing FP64 arithmetic use, without materializing an
  // entire FP64 CPI. Only output's spectrum/frequency fields are updated.
  void process(const std::vector<std::complex<float>>& samples, IqData* output,
    uint32_t maxWorkers = 0);
  void process(const std::vector<std::complex<double>>& samples, IqData* output,
    uint32_t maxWorkers = 0);
  void process(blah2::iq::SampleView samples, IqData* output, uint32_t maxWorkers = 0);
};

#endif
