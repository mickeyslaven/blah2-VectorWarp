#include "SpectrumAnalyser.h"
#include "process/utility/ComplexMath.h"
#include "process/utility/FftwThreads.h"
#include <complex>
#include <iostream>
#include <deque>
#include <vector>
#include <math.h>
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <thread>

// constructor
SpectrumAnalyser::SpectrumAnalyser(uint32_t _n, double _bandwidth,
  double _centerFrequency, double sampleRate)
{
  if (_n == 0 || _n > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
      !std::isfinite(_bandwidth) || _bandwidth <= 0 || !std::isfinite(sampleRate) ||
      sampleRate <= 0 || !std::isfinite(_centerFrequency))
    throw std::invalid_argument("Invalid reference spectrum sample rate, size or bandwidth");
  // input
  n = _n;
  bandwidth = _bandwidth;
  centerFrequency = _centerFrequency;

  // compute nfft
  nfft = n;
  resolution = sampleRate / nfft;
  decimation = static_cast<uint32_t>(std::min<double>(nfft,
    std::max(1.0, std::ceil(bandwidth / resolution))));
  nSpectrum = 1 + (nfft - 1) / decimation;

  // For a regularly sampled subset of full-FFT bins, folding decimation-sized
  // input blocks produces exactly the same selected DFT values.  Preserve the
  // existing full-CPI transform for a partial last group: its output shape and
  // frequency labels intentionally include that final bin.
  folded = decimation >= 8 && nfft % decimation == 0;
  const uint32_t transformLength = folded ? nSpectrum : nfft;
  if (folded)
  {
    const uint32_t shift = (nfft + 1) / 2;
    const uint32_t remainder = shift % decimation;
    const double phase = -2.0 * std::acos(-1.0) * remainder;
    blockPhase.resize(decimation);
    binPhase.resize(nSpectrum);
    for (uint32_t block = 0; block < decimation; ++block)
      blockPhase[block] = std::polar(1.0, phase * block / decimation);
    for (uint32_t bin = 0; bin < nSpectrum; ++bin)
      binPhase[bin] = std::polar(1.0, phase * bin / nfft);
  }

  // compute FFTW plans in constructor
  dataX = static_cast<std::complex<double>*>(
    fftw_malloc(sizeof(std::complex<double>) * transformLength));
  if (!dataX) throw std::bad_alloc();
  {
    std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
    fftX = fftw_plan_dft_1d(transformLength, reinterpret_cast<fftw_complex *>(dataX),
                             reinterpret_cast<fftw_complex *>(dataX), FFTW_FORWARD, FFTW_ESTIMATE);
  }
  if (!fftX) {
    fftw_free(dataX);
    throw std::runtime_error("Could not create reference spectrum FFT plan");
  }
}

SpectrumAnalyser::~SpectrumAnalyser()
{
  {
    std::lock_guard<std::mutex> lock(blah2::fftw_planner_mutex());
    if (fftX) fftw_destroy_plan(fftX);
  }
  fftw_free(dataX);
}

void SpectrumAnalyser::process(IqData *x, uint32_t maxWorkers)
{
  processSamples(x->view_data(), x, maxWorkers);
}

void SpectrumAnalyser::process(const std::vector<std::complex<float>>& samples,
  IqData* output, uint32_t maxWorkers)
{
  processSamples(samples, output, maxWorkers);
}

void SpectrumAnalyser::process(const std::vector<std::complex<double>>& samples,
  IqData* output, uint32_t maxWorkers)
{
  processSamples(samples, output, maxWorkers);
}

void SpectrumAnalyser::process(blah2::iq::SampleView samples, IqData* output,
  uint32_t maxWorkers)
{
  processSamples(samples, output, maxWorkers);
}

template<class Samples>
void SpectrumAnalyser::processSamples(const Samples& data, IqData* output,
  uint32_t maxWorkers)
{
  // load data and FFT
  uint32_t i;
  if (!output || data.size() < nfft)
    throw std::invalid_argument("Not enough samples for the reference spectrum");
  if (folded)
  {
    std::fill(dataX, dataX + nSpectrum, std::complex<double>{});
    const uint32_t defaultWorkers = (decimation >= 64 && nfft >= 1000000) ?
      std::min<uint32_t>(4u, std::max<uint32_t>(1u, std::thread::hardware_concurrency())) : 1u;
    const uint32_t workers = maxWorkers > 0u ?
      std::min<uint32_t>(defaultWorkers, maxWorkers) : defaultWorkers;
    if (workers > 1u)
    {
      std::vector<std::vector<std::complex<double>>> partials(
        workers, std::vector<std::complex<double>>(nSpectrum, std::complex<double>{}));
      std::vector<std::thread> threads;
      threads.reserve(workers - 1u);
      const auto runSlice = [&](uint32_t t) {
        const uint32_t b0 = (decimation * t) / workers;
        const uint32_t b1 = (decimation * (t + 1u)) / workers;
        auto* dst = partials[t].data();
        for (uint32_t block = b0; block < b1; ++block)
        {
          const uint64_t offset = uint64_t(block) * nSpectrum;
          const double pr = blockPhase[block].real();
          const double pi = blockPhase[block].imag();
          for (uint32_t bin = 0; bin < nSpectrum; ++bin)
          {
            const std::complex<double> sample(data[offset + bin]);
            dst[bin] += std::complex<double>{
              sample.real() * pr - sample.imag() * pi,
              sample.real() * pi + sample.imag() * pr};
          }
        }
      };
      for (uint32_t t = 1u; t < workers; ++t) threads.emplace_back(runSlice, t);
      runSlice(0u);
      for (auto& th : threads) th.join();
      for (uint32_t t = 0u; t < workers; ++t)
        for (uint32_t bin = 0; bin < nSpectrum; ++bin)
          dataX[bin] += partials[t][bin];
    }
    else
    {
      for (uint32_t block = 0; block < decimation; ++block)
      {
        const uint64_t offset = uint64_t(block) * nSpectrum;
        const double pr = blockPhase[block].real();
        const double pi = blockPhase[block].imag();
        for (uint32_t bin = 0; bin < nSpectrum; ++bin)
        {
          const std::complex<double> sample(data[offset + bin]);
          dataX[bin] += std::complex<double>{
            sample.real() * pr - sample.imag() * pi,
            sample.real() * pi + sample.imag() * pr};
        }
      }
    }
    for (uint32_t bin = 0; bin < nSpectrum; ++bin)
      dataX[bin] = blah2::math::cmul(dataX[bin], binPhase[bin]);
  }
  else
    for (i = 0; i < nfft; i++) dataX[i] = std::complex<double>(data[i]);
  fftw_execute(fftX);

  // Select the shifted bins directly; no full-size shifted copy is needed.
  std::vector<std::complex<double>> spectrum;
  spectrum.reserve(nSpectrum);
  if (folded)
  {
    const uint32_t shift = ((nfft + 1) / 2) / decimation;
    for (i = 0; i < nSpectrum; ++i)
      spectrum.push_back(dataX[(shift + i) % nSpectrum] / static_cast<double>(nfft));
  }
  else
    for (i = 0; i < nfft; i += decimation)
      spectrum.push_back(dataX[(i + (nfft + 1) / 2) % nfft] / static_cast<double>(nfft));
  output->update_spectrum(spectrum);

  // update frequency
  std::vector<double> frequency;
  frequency.reserve(nSpectrum);
  for (i = 0; i < nfft; i += decimation)
  {
    const double basebandBin = static_cast<double>(i) - nfft / 2;
    frequency.push_back((basebandBin * resolution + centerFrequency) / 1000);
  }
  output->update_frequency(frequency);

  return;
}
