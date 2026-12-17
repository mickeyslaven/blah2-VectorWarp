#include "Ambiguity.h"
#include "RangeRowWorker.h"
#include "RangeFft.h"
#include "process/utility/ComplexMath.h"
#include "data/CanonicalSignal.h"
#include "process/utility/FftwThreads.h"
#include <complex>
#include <iostream>
#include <deque>
#include <vector>
#include <numeric>
#include <math.h>
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <limits>
#include <string>

namespace {
std::mutex& fftw_planner_mutex() { return blah2::fftw_planner_mutex(); }
bool fftw_threads_ready() {
  static std::once_flag once;
  static bool ready = false;
  std::call_once(once, [] { ready = fftw_init_threads() != 0; });
  return ready;
}
struct RestoreFftwThreads {
  const int saved = blah2::fftw_planner_threads();
  ~RestoreFftwThreads() { blah2::set_fftw_planner_threads(saved); }
};
unsigned fftw_plan_flags() {
  const char* mode = std::getenv("VECTORWARP_FFTW_PLAN");
  if (!mode || std::string(mode) == "estimate") return FFTW_ESTIMATE;
  if (std::string(mode) == "measure") return FFTW_MEASURE;
  throw std::invalid_argument("VECTORWARP_FFTW_PLAN must be estimate or measure");
}
}

// constructor
Ambiguity::Ambiguity(int32_t _delayMin, int32_t _delayMax, 
  int32_t _dopplerMin, int32_t _dopplerMax, uint32_t _fs, 
  uint32_t _n, bool _roundHamming)
{
  const int64_t delayBins = static_cast<int64_t>(_delayMax) - _delayMin + 1;
  if (!_fs || !_n || _dopplerMin > _dopplerMax || delayBins < 1 ||
      delayBins > std::numeric_limits<uint16_t>::max())
    throw std::invalid_argument("Invalid delay-Doppler geometry");
  // init
  delayMin = _delayMin;
  delayMax = _delayMax;
  dopplerMin = _dopplerMin;
  dopplerMax = _dopplerMax;
  fs = _fs;
  nSamples = _n;
  nDelayBins = static_cast<uint16_t>(delayBins);
  dopplerMiddle = (static_cast<int64_t>(_dopplerMin) + _dopplerMax) / 2.0;
  
  // Exact integer Doppler step count: floor((dopplerMax - dopplerMin) * N / (2 * Fs)).
  const uint64_t dopplerSpan = static_cast<uint64_t>(
    static_cast<int64_t>(_dopplerMax) - static_cast<int64_t>(_dopplerMin));
  const uint64_t positiveSteps = static_cast<uint64_t>(
    (static_cast<unsigned __int128>(dopplerSpan) * _n) / (static_cast<unsigned __int128>(2) * _fs));
  if (positiveSteps > (std::numeric_limits<uint16_t>::max() - 1u) / 2u)
    throw std::invalid_argument("Doppler bin count exceeds the processor limit");
  nDopplerBins = static_cast<uint16_t>(1u + 2u * positiveSteps);
  if (const char* setting = std::getenv("VECTORWARP_BENCH_RANGE_WORKERS")) {
    const std::string mode(setting);
    if (mode == "0") rangeWorkers = 0;
    else if (mode == "1") rangeWorkers = 1;
    else if (mode == "2") rangeWorkers = 2;
    else throw std::invalid_argument("VECTORWARP_BENCH_RANGE_WORKERS must be 0, 1, or 2");
  }
  if (rangeWorkers == 2 && nDopplerBins < 2)
    throw std::invalid_argument("Two range workers require at least two Doppler rows");

  // batches constants
  const uint32_t correlationSamples = _n / nDopplerBins;
  if (!correlationSamples || correlationSamples > std::numeric_limits<uint16_t>::max())
    throw std::invalid_argument("Correlation length exceeds the processor limit");
  const uint64_t totalSamples = uint64_t(nDopplerBins) * correlationSamples;
  const uint64_t negLag = delayMin < 0 ? uint64_t(-int64_t(delayMin)) : 0;
  const uint64_t posLag = delayMax > 0 ? uint64_t(delayMax) : 0;
  if (negLag >= totalSamples || posLag >= totalSamples)
    throw std::invalid_argument("Delay limits exceed the CPI length; reduce the delay range");
  nCorr = correlationSamples;
  const bool overlapped = int64_t(delayMin) <= -int64_t(nCorr) || int64_t(delayMax) >= int64_t(nCorr);
  const uint64_t minFft = uint64_t(nCorr) + (overlapped ? negLag + posLag : std::max(negLag, posLag));
  if (minFft > std::numeric_limits<uint16_t>::max())
    throw std::invalid_argument("Correlation FFT exceeds the processor limit; widen the Doppler span");
  nfft = static_cast<uint32_t>(minFft);
  if (_roundHamming) nfft = next_hamming(nfft);
  nfft = blah2::selectedRangeFftLength(nfft);
  // The qualified two-channel, 500 ms profile uses the same 4096-point
  // range transform for both CPU-only and mixed AUTO candidates.
  if (_fs == 2000000 && _n == 1000000 && _dopplerMin == -300 &&
      _dopplerMax == 300 && nDopplerBins == 301 && nCorr == 3322 &&
      delayMin == -10 && nDelayBins == 411 && dopplerMiddle == 0)
    nfft = 4096;
  if (nfft > std::numeric_limits<uint16_t>::max())
    throw std::invalid_argument("Correlation FFT exceeds the processor limit; widen the Doppler span");
  cpi = (static_cast<double>(nCorr) * nDopplerBins) / fs;
  if (_fs == 2000000 && _n == 1000000 &&
      _dopplerMin == -300 && _dopplerMax == 300 &&
      nDopplerBins == 301 && nCorr == 3322 && nfft == 4096 &&
      delayMin == -10 && nDelayBins == 411 && dopplerMiddle == 0)
    rangeWorkers = 2;

  // update doppler bins to true cpi time
  const double resolutionDoppler = 1.0 / cpi;

  // create ambiguity map
  map = std::make_unique<Map<Complex>>(nDopplerBins, nDelayBins);

  // delay calculations
  map->delay.resize(nDelayBins);
  std::iota(map->delay.begin(), map->delay.end(), delayMin);

  map->doppler.push_front(dopplerMiddle);
  int i = 1;
  while (map->doppler.size() < nDopplerBins)
  {
    map->doppler.push_back(dopplerMiddle + (i * resolutionDoppler));
    map->doppler.push_front(dopplerMiddle - (i * resolutionDoppler));
    i++;
  }

  // compute FFTW plans in constructor
  // The two forward inputs are contiguous so one plan_many execution replaces
  // the former separate reference and surveillance launches.
  dataXi.resize(static_cast<std::size_t>(nfft) * 2);
  dataZi.resize(nfft);
  // This transform runs across time batches, not range samples. Wide Doppler
  // windows can have more bins than the range FFT and must not overrun storage.
  dataDoppler.resize(nDopplerBins);
  std::unique_lock<std::mutex> plannerLock(fftw_planner_mutex());
  if (!fftw_threads_ready())
    throw std::runtime_error("FFTW thread initialization failed");
  RestoreFftwThreads restoreThreads;
  unsigned planFlags = fftw_plan_flags();
  if (_fs == 2000000 && _n == 1000000 &&
      _dopplerMin == -300 && _dopplerMax == 300 &&
      nDopplerBins == 301 && nCorr == 3322 && nfft == 4096 &&
      delayMin == -10 && nDelayBins == 411)
    planFlags = FFTW_MEASURE;
  try {
    int rangeLength = static_cast<int>(nfft);
    if (nfft <= 4096)
      blah2::set_fftw_planner_threads(std::min(std::max(restoreThreads.saved, 1), 2));
    fftXi = fftw_plan_many_dft(1, &rangeLength, 2,
      reinterpret_cast<fftw_complex *>(dataXi.data()), nullptr, 1, rangeLength,
      reinterpret_cast<fftw_complex *>(dataXi.data()), nullptr, 1, rangeLength,
      FFTW_FORWARD, planFlags);
    fftZi = fftw_plan_dft_1d(nfft, reinterpret_cast<fftw_complex *>(dataZi.data()),
                             reinterpret_cast<fftw_complex *>(dataZi.data()), FFTW_BACKWARD, planFlags);
    blah2::set_fftw_planner_threads(restoreThreads.saved);
    if (!fftXi || !fftZi)
      throw std::runtime_error("Could not create ambiguity range FFT plan");

    if (nDopplerBins <= 1024) blah2::set_fftw_planner_threads(1);
    fftDoppler = fftw_plan_dft_1d(nDopplerBins, reinterpret_cast<fftw_complex *>(dataDoppler.data()),
                                  reinterpret_cast<fftw_complex *>(dataDoppler.data()), FFTW_FORWARD, planFlags);
    blah2::set_fftw_planner_threads(restoreThreads.saved);
    if (!fftDoppler)
      throw std::runtime_error("Could not create ambiguity Doppler FFT plan");
  } catch (...) {
    if (fftXi) { fftw_destroy_plan(fftXi); fftXi = nullptr; }
    if (fftZi) { fftw_destroy_plan(fftZi); fftZi = nullptr; }
    if (fftDoppler) { fftw_destroy_plan(fftDoppler); fftDoppler = nullptr; }
    throw;
  }

  plannerLock.unlock();
  try {
    if (rangeWorkers) {
      rangeRows.resize(uint64_t(nDopplerBins)*nDelayBins);
      rangeCaller = std::make_unique<RangeRowWorker>(nfft, planFlags,
        fftw_planner_mutex(), false);
      if (rangeWorkers == 2)
        rangeThread = std::make_unique<RangeRowWorker>(nfft, planFlags,
          fftw_planner_mutex(), true);
    }
    if (const char* path = std::getenv("VECTORWARP_BENCH_RANGE_LOG")) {
      rangeLog.open(path, std::ios::app);
      if (!rangeLog) throw std::runtime_error("Ambiguity range timing log open failed");
    }
  } catch (...) {
    rangeThread.reset(); rangeCaller.reset();
    plannerLock.lock();
    if (fftXi) fftw_destroy_plan(fftXi);
    if (fftZi) fftw_destroy_plan(fftZi);
    if (fftDoppler) fftw_destroy_plan(fftDoppler);
    fftXi=fftZi=fftDoppler=nullptr;
    throw;
  }
  // RestoreFftwThreads is destroyed before plannerLock on normal exit.
  // Reacquire the planner mutex so its global thread-budget write is guarded.
  plannerLock.lock();

}

Ambiguity::~Ambiguity()
{
  rangeThread.reset();
  rangeCaller.reset();
  std::lock_guard<std::mutex> plannerLock(fftw_planner_mutex());
  fftw_destroy_plan(fftXi);
  fftw_destroy_plan(fftZi);
  fftw_destroy_plan(fftDoppler);
}

Map<std::complex<double>> *Ambiguity::process(IqData *x, IqData *y)
{
  return process(x->sample_view(), y);
}

Map<std::complex<double>> *Ambiguity::process(
  const std::deque<Complex>& x, IqData *y, bool preserveSurveillance)
{
  return process(IqSampleView(x), y, preserveSurveillance);
}

Map<std::complex<double>> *Ambiguity::process(
  IqSampleView x, IqData *y, bool preserveSurveillance)
{
  return process_impl(x, y, nullptr, nullptr, 0, 0, preserveSurveillance);
}

Map<std::complex<double>> *Ambiguity::process_borrowed(
  const std::deque<Complex>& originalReference, IqData* surveillanceOwner,
  const Complex* rotatedReference, const Complex* filteredSurveillance,
  uint32_t fullSamples, int32_t clutterDelayMin, bool preserveSurveillance)
{
  return process_borrowed(IqSampleView(originalReference), surveillanceOwner,
    rotatedReference, filteredSurveillance, fullSamples, clutterDelayMin, preserveSurveillance);
}

Map<std::complex<double>> *Ambiguity::process_borrowed(
  IqSampleView originalReference, IqData* surveillanceOwner,
  const Complex* rotatedReference, const Complex* filteredSurveillance,
  uint32_t fullSamples, int32_t clutterDelayMin, bool preserveSurveillance)
{
  if (!filteredSurveillance || fullSamples < nDopplerBins * uint64_t(nCorr) ||
      (rotatedReference &&
       (clutterDelayMin <= -int64_t(fullSamples) || clutterDelayMin >= int64_t(fullSamples))))
    throw std::invalid_argument("Invalid borrowed CPI geometry");
  return process_impl(originalReference, surveillanceOwner, rotatedReference,
    filteredSurveillance, fullSamples, clutterDelayMin, preserveSurveillance);
}

Map<std::complex<double>> *Ambiguity::process_impl(
  IqSampleView x, IqData *y,
  const Complex* rotatedReference, const Complex* filteredSurveillance,
  uint32_t fullSamples, int32_t clutterDelayMin, bool preserveSurveillance)
{
  const uint64_t requiredSamples = uint64_t(nDopplerBins) * uint64_t(nCorr);
  if (requiredSamples > std::numeric_limits<uint32_t>::max())
    throw std::overflow_error("Ambiguity sample count exceeds uint32_t");
  if (!rotatedReference && x.size() < requiredSamples)
    throw std::runtime_error("Reference CPI is shorter than ambiguity input");

  // range processing
  nSamples = uint32_t(requiredSamples);
  if (!filteredSurveillance &&
      (!y || y->sample_view().size() < nSamples))
    throw std::runtime_error("Surveillance CPI is shorter than ambiguity input");
  const auto surveillanceData = y ? y->sample_view() : IqSampleView{};
  auto surveillanceIt = surveillanceData.cbegin();
  uint32_t referenceIndex = 0;
  const auto rangePhaseStarted = std::chrono::steady_clock::now();
  if (rangeWorkers) {
    {
    const auto rangeStarted = std::chrono::steady_clock::now();
    const uint32_t split = rangeWorkers == 2 ? nDopplerBins/2 : nDopplerBins;
    RangeRowWorker::Job job{x,surveillanceData,&rangeRows,0,split,nCorr,nfft,
      nDelayBins,fs,delayMin,dopplerMiddle};
    job.rotatedX=rotatedReference; job.filteredY=filteredSurveillance;
    job.fullSamples=fullSamples; job.rotation=clutterDelayMin; job.totalSamples=nSamples;
    bool started = false;
    if (rangeThread) {
      auto second = job; second.first = split; second.last = nDopplerBins;
      rangeThread->start(second); started = true;
    }
    const auto submitted = std::chrono::steady_clock::now();
    try { rangeCaller->executeCaller(job); }
    catch (...) {
      if (started) try { rangeThread->finish(); } catch (...) {}
      throw;
    }
    const auto callerFinished = std::chrono::steady_clock::now();
    if (started) rangeThread->finish();
    const auto joined = std::chrono::steady_clock::now();
    for (uint32_t row=0;row<nDopplerBins;++row)
      std::copy_n(rangeRows.begin()+uint64_t(row)*nDelayBins,
        nDelayBins, map->data[row].begin());
    if (rangeLog) {
      auto milliseconds=[](auto a,auto b){return std::chrono::duration<double,std::milli>(b-a).count();};
      rangeLog << "{\"frame\":" << ++rangeFrame << ",\"workers\":" << rangeWorkers
        << ",\"rows\":" << nDopplerBins << ",\"split\":" << split
        << ",\"fft\":" << nfft << ",\"submit_ms\":" << milliseconds(rangeStarted,submitted)
        << ",\"caller_ms\":" << milliseconds(submitted,callerFinished)
        << ",\"join_wait_ms\":" << milliseconds(callerFinished,joined)
        << ",\"range_total_ms\":" << milliseconds(rangeStarted,std::chrono::steady_clock::now())
        << "}\n" << std::flush;
    }
    }
  } else {
    const bool hasDopplerShift = dopplerMiddle != 0;
    const double dopplerStep = hasDopplerShift ? (2.0 * M_PI * dopplerMiddle / fs) : 0.0;
    const std::complex<double> dopplerRotStep = hasDopplerShift
      ? std::polar(1.0, dopplerStep) : std::complex<double>{1.0, 0.0};
    const bool pow2Fft = (nfft & (nfft - 1)) == 0;
    const double invNfft = 1.0 / double(nfft);
    const int64_t delayMax = int64_t(delayMin) + nDelayBins - 1;
    const uint32_t negLag = delayMin < 0 ? uint32_t(-int64_t(delayMin)) : 0u;
    const uint32_t posLag = delayMax > 0 ? uint32_t(delayMax) : 0u;
    const bool overlapped = int64_t(delayMin) <= -int64_t(nCorr) || delayMax >= int64_t(nCorr);
    const auto refAt = [&](uint64_t idx) -> std::complex<double> {
      std::complex<double> v = rotatedReference ? rotatedReference[uint32_t(
        ((int64_t(idx) + clutterDelayMin) % int64_t(fullSamples) + int64_t(fullSamples)) % int64_t(fullSamples))] : x[idx];
      return hasDopplerShift ? blah2::math::cmul(v, std::polar(1.0, dopplerStep * double(idx))) : v;
    };
    for (uint16_t i = 0; i < nDopplerBins; i++)
    {
      if (overlapped) {
        const uint64_t base = uint64_t(i) * nCorr;
        for (uint32_t j = 0; j < nCorr; j++)
          dataXi[nfft + j] = filteredSurveillance ? filteredSurveillance[base + j] : *surveillanceIt++;
        for (uint32_t j = nCorr; j < nfft; j++) dataXi[nfft + j] = {0, 0};
        for (uint32_t u = 0; u < uint32_t(nCorr) + negLag; u++)
          dataXi[u] = base + u < nSamples ? refAt(base + u) : std::complex<double>{0, 0};
        for (uint32_t u = uint32_t(nCorr) + negLag; u < nfft - posLag; u++) dataXi[u] = {0, 0};
        for (uint32_t u = nfft - posLag; u < nfft; u++) {
          const uint64_t d = nfft - u;
          dataXi[u] = base >= d ? refAt(base - d) : std::complex<double>{0, 0};
        }
        referenceIndex += nCorr;
      } else {
        uint32_t rotatedIndex = 0;
        if (rotatedReference) {
          const int64_t at = (int64_t(referenceIndex) + clutterDelayMin) % fullSamples;
          rotatedIndex = uint32_t(at < 0 ? at + fullSamples : at);
        }
        if (!hasDopplerShift) {
          for (uint16_t j = 0; j < nCorr; j++)
          {
            dataXi[j] = rotatedReference ? rotatedReference[rotatedIndex] : x[referenceIndex];
            if (rotatedReference && ++rotatedIndex == fullSamples) rotatedIndex = 0;
            referenceIndex++;
            dataXi[nfft + j] = filteredSurveillance ? filteredSurveillance[referenceIndex-1] : *surveillanceIt++;
          }
        } else {
          std::complex<double> osc = std::polar(1.0, dopplerStep * static_cast<double>(referenceIndex));
          for (uint16_t j = 0; j < nCorr; j++)
          {
            if (j && (j & 4095u) == 0u)
              osc = std::polar(1.0, dopplerStep * static_cast<double>(referenceIndex));
            const std::complex<double> ref = rotatedReference ? rotatedReference[rotatedIndex] : x[referenceIndex];
            if (rotatedReference && ++rotatedIndex == fullSamples) rotatedIndex = 0;
            dataXi[j] = blah2::math::cmul(ref, osc);
            osc = blah2::math::cmul(osc, dopplerRotStep);
            referenceIndex++;
            dataXi[nfft + j] = filteredSurveillance ? filteredSurveillance[referenceIndex-1] : *surveillanceIt++;
          }
        }
        for (uint32_t j = nCorr; j < nfft; j++)
        {
          dataXi[j] = {0, 0};
          dataXi[nfft + j] = {0, 0};
        }
      }

      fftw_execute(fftXi);

      // compute correlation
      if (pow2Fft) {
        for (uint32_t j = 0; j < nfft; j++)
          dataZi[j] = blah2::math::cscale(
            blah2::math::cmul_conj(dataXi[nfft + j], dataXi[j]), invNfft);
      } else {
        for (uint32_t j = 0; j < nfft; j++)
          dataZi[j] = blah2::math::cmul_conj(dataXi[nfft + j], dataXi[j]) / (double)nfft;
      }

      fftw_execute(fftZi);

      // Extract signed lags directly, including the full unrounded FFT window.
      for (uint16_t j = 0; j < nDelayBins; j++)
      {
        const int32_t lag = delayMin + j;
        const uint32_t index = lag < 0 ? static_cast<int64_t>(nfft) + lag : lag;
        map->data[i][j] = dataZi[index];
      }
    }
  }
  if (!rangeWorkers && rangeLog) {
    const double total = std::chrono::duration<double,std::milli>(
      std::chrono::steady_clock::now()-rangePhaseStarted).count();
    rangeLog << "{\"frame\":" << ++rangeFrame << ",\"workers\":0"
      << ",\"rows\":" << nDopplerBins << ",\"fft\":" << nfft
      << ",\"range_total_ms\":" << total << "}\n" << std::flush;
  }

  if (!preserveSurveillance) {
    if (y && y->sample_view().size() >= nSamples) y->discard_front(nSamples);
    // The legacy path retains the filtered short tail after consuming the
    // ambiguity rows. Copy only that tail; the next CPI replaces this deque.
    if (filteredSurveillance && y)
      y->assign_complex(filteredSurveillance+nSamples, fullSamples-nSamples);
  }

  // doppler processing
  const uint16_t dopplerShift = uint16_t((int(nDopplerBins / 2) + 1) % nDopplerBins);
  const uint16_t dopplerTail = uint16_t(nDopplerBins - dopplerShift);
  for (uint16_t i = 0; i < nDelayBins; i++)
  {
    for (uint16_t j = 0; j < nDopplerBins; j++)
    {
      dataDoppler[j] = map->data[j][i];
    }

    fftw_execute(fftDoppler);

    for (uint16_t j = 0; j < dopplerTail; j++)
      map->data[j][i] = dataDoppler[j + dopplerShift];
    for (uint16_t j = dopplerTail; j < nDopplerBins; j++)
      map->data[j][i] = dataDoppler[j - dopplerTail];
  }

  // O(nDelayBins) DFT-row finiteness BIST: any NaN/Inf in any column cell
  // propagates across every Doppler FFT bin of that column.
  if (nDopplerBins > 0) {
    for (uint16_t j = 0; j < nDelayBins; ++j) {
      if (!std::isfinite(map->data[0][j].real()) || !std::isfinite(map->data[0][j].imag())) {
        for (auto& row : map->data)
          std::fill(row.begin(), row.end(), Complex{0.0, 0.0});
        throw blah2::RecoverableCpiFault("Ambiguity produced non-finite output from invalid IQ input");
      }
    }
  }

  return map.get();
}

double Ambiguity::get_doppler_middle() const {
  return dopplerMiddle;
}

uint16_t Ambiguity::get_n_delay_bins() const {
  return nDelayBins;
}

uint16_t Ambiguity::get_n_doppler_bins() const {
  return nDopplerBins;
}

uint16_t Ambiguity::get_n_corr() const {
  return nCorr;
}

double Ambiguity::get_cpi() const {
  return cpi;
}

uint32_t Ambiguity::get_nfft() const {
  return nfft;
}

uint32_t Ambiguity::get_n_samples() const {
  return nSamples;
}

Map<Ambiguity::Complex>* Ambiguity::import_gpu(const std::complex<float>* output) {
  for (uint16_t delay = 0; delay < nDelayBins; ++delay) {
    for (uint16_t d = 0; d < nDopplerBins; ++d)
      map->data[d][delay] = output[size_t(delay) * nDopplerBins +
        (d + nDopplerBins / 2 + 1) % nDopplerBins];
  }
  // O(nDelayBins) DFT-row finiteness BIST: any NaN/Inf in any column cell
  // propagates across every Doppler FFT bin of that column.
  if (nDopplerBins > 0) {
    for (uint16_t j = 0; j < nDelayBins; ++j) {
      if (!std::isfinite(map->data[0][j].real()) || !std::isfinite(map->data[0][j].imag())) {
        for (auto& row : map->data)
          std::fill(row.begin(), row.end(), Complex{0.0, 0.0});
        throw blah2::RecoverableCpiFault("Ambiguity produced non-finite output from invalid IQ input");
      }
    }
  }

  return map.get();
}
