#pragma once

#include "data/Map.h"
#include <array>
#include <limits>
#include <memory>
#include <utility>

namespace blah2::integration {

// Fractional-delay Lanczos-8 profile kernel (shared with live coherent
// integration) and CPU offline range-migration replay helper.
// Ambiguity stores FFTshift(DFT_b sum_n y[n] conj(x[n-delay])). Positive
// Doppler is exp(+i*2*pi*f*t); positive rate is increasing excess delay.
// A trial samples r[b, delay + rate*(b-(B-1)/2)*nCorr/fs], then repeats
// Ambiguity's forward DFT. Delay coordinates refer to the CPI block midpoint.
// This corrects inter-block walk, NOT motion within a correlation block.
class RangeMigrationReplay {
public:
  using Complex = std::complex<double>;
  struct Kernel { int64_t first; std::array<double, 16> weights{}; };
  struct Bank {
    double delayRateBinsPerSecond = 0;
    // Fixed-cell white range-noise variance relative to the zero-rate CAF.
    // Keep raw canonical amplitudes; compare |z|^2 / whiteNoiseGain.
    double whiteNoiseGain = 1;
    std::vector<Complex> cells; // Centered Doppler, then valid delay column.
  };
  struct Result {
    uint32_t firstColumn = 0, columns = 0, rows = 0;
    uint64_t complexMacBound = 0, evaluatedCells = 0;
    std::vector<Bank> banks; // All trials; no target-selected winner.
  };
  static constexpr uint32_t radius = 8, maximumTrials = 9;
  static constexpr uint64_t maximumMacs = 1u << 28;
  // Versioned stateless execution boundary. The canonical owner still builds
  // coordinates, interpolation/gauge factors, noise gains and trial ordering.
  struct PreparedKernel {
    int64_t first = 0;
    std::array<Complex, 2 * radius> weights{};
  };
  struct Request {
    static constexpr uint32_t version = 1;
    static constexpr uint64_t maximumBytes = 256ULL << 20, maximumWork = 1ULL << 30;
    uint32_t abi = version, rows = 0, columns = 0, firstColumn = 0, outputColumns = 0;
    std::vector<double> rates;
    std::vector<Complex> caf, inverse; // Centered frequency-major; time/frequency-major.
    std::vector<std::vector<PreparedKernel>> kernels; // Rate, then time.
    uint64_t work() const {
      return uint64_t(rows) * rows * columns + rates.size() * uint64_t(rows) * outputColumns * (rows + 2 * radius);
    }
    uint64_t bytes() const {
      return (uint64_t(caf.size()) + inverse.size() + rates.size() * uint64_t(rows) * outputColumns) * sizeof(Complex) +
        rates.size() * uint64_t(rows) * sizeof(PreparedKernel);
    }
    void validate() const {
      if (abi != version || rows < 3 || rows > 1023 || rows % 2 != 1 || columns > 4096 ||
          columns <= 2 * radius || uint64_t(rows) * columns > (1u << 20) ||
          !firstColumn || uint64_t(2) * firstColumn >= columns || outputColumns != columns - 2 * firstColumn ||
          rates.empty() || rates.size() > maximumTrials || kernels.size() != rates.size() ||
          caf.size() != uint64_t(rows) * columns || inverse.size() != uint64_t(rows) * rows ||
          work() > maximumWork || bytes() > maximumBytes)
        throw std::invalid_argument("Range migration execution dimensions invalid");
      const auto finite = [](Complex z) { return std::isfinite(z.real()) && std::isfinite(z.imag()); };
      for (auto z : caf) if (!finite(z) || std::abs(z) > 1e100)
        throw std::invalid_argument("Range migration execution CAF invalid");
      for (auto z : inverse) if (!finite(z))
        throw std::invalid_argument("Range migration execution transform invalid");
      bool baseline = false;
      for (size_t trial = 0; trial < rates.size(); ++trial) {
        if (!std::isfinite(rates[trial]) || kernels[trial].size() != rows ||
            std::find(rates.begin(), rates.begin() + trial, rates[trial]) != rates.begin() + trial)
          throw std::invalid_argument("Range migration execution trial invalid");
        baseline |= rates[trial] == 0;
        for (const auto& kernel : kernels[trial]) {
          if (kernel.first < -int64_t(firstColumn) ||
              kernel.first > int64_t(columns) - firstColumn - outputColumns - (2 * radius - 1))
            throw std::invalid_argument("Range migration execution support invalid");
          for (auto z : kernel.weights) if (!finite(z))
            throw std::invalid_argument("Range migration execution kernel invalid");
        }
      }
      if (!baseline) throw std::invalid_argument("Range migration execution lacks baseline");
    }
  };
  class Backend {
  public:
    virtual ~Backend() = default;
    virtual bool exactFloat64Available() const noexcept = 0;
    virtual bool execute(const Request&, std::vector<std::vector<Complex>>& bankCells) = 0;
  };

  // Prepared once per constant fractional shift, then reused across a row.
  // Construction is closed: callers cannot supply inconsistent taps or gain.
  class ProfileKernel {
    friend class RangeMigrationReplay;
    double shift_ = 0, whiteNoiseGain_ = 0;
    int64_t first_ = 0;
    std::array<Complex, 2 * radius> weights_{};
    ProfileKernel() = default;
  public:
    double shift() const { return shift_; }
    double whiteNoiseGain() const { return whiteNoiseGain_; }
    int64_t firstOffset() const { return first_; }
    int64_t lastOffset() const { return first_ + 2 * radius - 1; }
    const std::array<Complex, 2 * radius>& weights() const { return weights_; }
  };

  // SAME finite-support Lanczos owner as migration. centerHz is the known
  // heterodyne range ramp, not target Doppler. Output retains the ramp at the
  // SAMPLED coordinate (integer column + shift). To express it at the integer
  // output column instead, the caller applies exp(-i*2*pi*centerHz*shift/fs)
  // once per path, not once per cell. No nearest-cell selection or phase fit.
  static ProfileKernel prepareProfile(double shift, double centerHz, uint32_t sampleRate) {
    if (!sampleRate || !std::isfinite(shift) || !std::isfinite(centerHz) ||
        std::abs(shift) > std::numeric_limits<uint32_t>::max())
      throw std::invalid_argument("Complex interpolation kernel is invalid");
    const auto scalar = interpolation(shift);
    ProfileKernel kernel;
    kernel.shift_ = shift;
    kernel.first_ = scalar.first;
    for (size_t tap = 0; tap < kernel.weights_.size(); ++tap) {
      const double phase = -2 * std::acos(-1.) * (centerHz / sampleRate) *
        (double(scalar.first + int64_t(tap)) - shift);
      if (!std::isfinite(phase))
        throw std::invalid_argument("Complex interpolation phase is not finite");
      kernel.weights_[tap] = scalar.weights[tap] * std::polar(1., phase);
      kernel.whiteNoiseGain_ += scalar.weights[tap] * scalar.weights[tap];
    }
    return kernel;
  }

  static Complex sampleProfile(const std::vector<Complex>& profiles, uint32_t columns,
      uint32_t row, uint32_t column, const ProfileKernel& kernel,
      const Complex* sourceCorrection = nullptr) {
    const int64_t first = int64_t(column) + kernel.firstOffset();
    const int64_t last = int64_t(column) + kernel.lastOffset();
    if (!columns || profiles.size() % columns || row >= profiles.size() / columns ||
        first < 0 || last >= columns)
      throw std::invalid_argument("Complex coordinate lacks interpolation support");
    Complex value{};
    for (size_t tap = 0; tap < kernel.weights_.size(); ++tap) {
      const auto source = int64_t(column) + kernel.first_ + int64_t(tap);
      const auto raw = profiles[uint64_t(row) * columns + size_t(source)];
      // Apply an immutable source gauge before each tap, exactly as for an
      // eagerly corrected profile; moving it after the sum changes FP64 bits.
      const auto z = sourceCorrection ? raw * *sourceCorrection : raw;
      if (!std::isfinite(z.real()) || !std::isfinite(z.imag()))
        throw std::invalid_argument("Complex interpolation input is not finite");
      value += z * kernel.weights_[tap];
    }
    if (!std::isfinite(value.real()) || !std::isfinite(value.imag()))
      throw std::invalid_argument("Complex interpolation result is not finite");
    return value;
  }

  static Complex sampleProfile(const std::vector<Complex>& profiles, uint32_t columns,
      uint32_t row, double column, double centerHz, uint32_t sampleRate) {
    if (!std::isfinite(column) || column < 0 ||
        column > std::numeric_limits<uint32_t>::max())
      throw std::invalid_argument("Complex interpolation coordinate is invalid");
    const auto base = uint32_t(std::floor(column));
    return sampleProfile(profiles, columns, row, base,
      prepareProfile(column - base, centerHz, sampleRate));
  }

  static Result process(const Map<Complex>& caf, uint32_t sampleRate,
      uint32_t correlationSamples, const std::vector<double>& rates,
      std::shared_ptr<Backend> backend = {}) {
    const auto rows = caf.data.size(), columns = caf.delay.size();
    const bool accelerated = backend && backend->exactFloat64Available();
    if (!sampleRate || !correlationSamples || rows < 3 || rows > (accelerated ? 1023u : 511u) ||
        rows % 2 != 1 || columns <= 2 * radius || columns > 4096 ||
        rows * columns > (accelerated ? 1048576u : 65536u) || caf.doppler.size() != rows ||
        rates.empty() || rates.size() > maximumTrials)
      throw std::invalid_argument("Range migration requires a bounded full complex CAF");
    const double dt = double(correlationSamples) / sampleRate;
    const double spacing = 1.0 / (dt * rows), middle = caf.doppler[rows / 2];
    for (size_t row = 0; row < rows; ++row) {
      const double expected = middle + (double(row) - double(rows / 2)) * spacing;
      if (caf.data[row].size() != columns || !std::isfinite(caf.doppler[row]) ||
          std::abs(caf.doppler[row] - expected) > spacing * 1e-8)
        throw std::invalid_argument("Range migration rejects cropped/nonuniform Doppler axes");
      for (const auto value : caf.data[row])
        if (!std::isfinite(value.real()) || !std::isfinite(value.imag()) ||
            std::abs(value) > 1e100)
          throw std::invalid_argument("Range migration CAF sample invalid");
    }
    for (size_t column = 1; column < columns; ++column)
      if (int64_t(caf.delay[column]) != int64_t(caf.delay[0]) + int64_t(column))
        throw std::invalid_argument("Range migration needs contiguous sample-delay bins");
    double maximumShift = 0;
    bool hasBaseline = false;
    for (size_t trial = 0; trial < rates.size(); ++trial) {
      const auto rate = rates[trial];
      if (!std::isfinite(rate) || std::abs(rate) * dt > .25 ||
          std::find(rates.begin(), rates.begin() + trial, rate) != rates.begin() + trial)
        throw std::invalid_argument("Range migration rate duplicated or exceeds quarter-bin/block bound");
      hasBaseline |= rate == 0;
      maximumShift = std::max(maximumShift, std::abs(rate) * dt * (rows - 1) / 2);
    }
    if (!hasBaseline || maximumShift > 32)
      throw std::invalid_argument("Range migration needs zero-rate baseline and bounded walk");
    Result result;
    result.firstColumn = radius + uint32_t(std::ceil(maximumShift));
    if (2 * result.firstColumn >= columns)
      throw std::invalid_argument("Range migration has no common interpolation support");
    result.rows = uint32_t(rows);
    result.columns = uint32_t(columns) - 2 * result.firstColumn;
    result.evaluatedCells = rates.size() * rows * result.columns;
    result.complexMacBound = rows * rows * columns + rates.size() *
      rows * result.columns * (rows + 2 * radius);
    const bool cpuAdmitted = rows <= 511 && rows * columns <= 65536 && result.complexMacBound <= maximumMacs;
    if (!cpuAdmitted && (!accelerated || result.complexMacBound > Request::maximumWork))
      throw std::invalid_argument("Range migration exceeds offline work bound");

    // A small direct DFT avoids another FFT planner/worker lifecycle. The
    // declared operation ceiling is checked before any transform allocation.
    std::vector<Complex> inverse(rows * rows);
    const double tau = 2 * std::acos(-1.0);
    for (size_t time = 0; time < rows; ++time)
      for (size_t frequency = 0; frequency < rows; ++frequency)
        inverse[time * rows + frequency] = std::polar(1.0,
          tau * (double(frequency) - double(rows / 2)) * double(time) / rows);
    if (accelerated) {
      Request request;
      request.rows = uint32_t(rows); request.columns = uint32_t(columns);
      request.firstColumn = result.firstColumn; request.outputColumns = result.columns;
      request.rates = rates; request.inverse = inverse; request.caf.reserve(rows * columns);
      for (const auto& row : caf.data) request.caf.insert(request.caf.end(), row.begin(), row.end());
      for (double rate : rates) {
        Bank bank; bank.delayRateBinsPerSecond = rate; bank.whiteNoiseGain = rate ? 0 : 1;
        std::vector<PreparedKernel> prepared; prepared.reserve(rows);
        for (size_t time = 0; time < rows; ++time) {
          const auto kernel = interpolation(rate * dt * (double(time) - double(rows - 1) / 2));
          PreparedKernel output; output.first = kernel.first; double norm = 0;
          for (size_t tap = 0; tap < output.weights.size(); ++tap) {
            norm += kernel.weights[tap] * kernel.weights[tap];
            output.weights[tap] = kernel.weights[tap] * std::polar(1.0,
              -tau * middle * double(kernel.first + int64_t(tap)) / sampleRate);
          }
          if (rate) bank.whiteNoiseGain += norm / rows;
          prepared.push_back(output);
        }
        request.kernels.push_back(std::move(prepared)); result.banks.push_back(std::move(bank));
      }
      request.validate();
      std::vector<std::vector<Complex>> output; bool accepted = false;
      try { accepted = backend->execute(request, output); }
      catch (const std::exception&) { accepted = false; }
      accepted = accepted && output.size() == rates.size();
      if (accepted) for (size_t trial = 0; trial < rates.size(); ++trial) {
        accepted = accepted && output[trial].size() == rows * result.columns;
        if (!accepted) break;
        for (size_t row = 0; row < rows; ++row) for (size_t col = 0; col < result.columns; ++col) {
          const auto z = output[trial][row * result.columns + col];
          accepted = accepted && std::isfinite(z.real()) && std::isfinite(z.imag()) &&
            (rates[trial] != 0 || z == caf.data[row][result.firstColumn + col]);
        }
      }
      if (accepted) {
        for (size_t trial = 0; trial < rates.size(); ++trial) result.banks[trial].cells = std::move(output[trial]);
        return result;
      }
      result.banks.clear();
      if (!cpuAdmitted)
        throw std::runtime_error("Range migration accelerated capacity unavailable; CPU bound unchanged");
    }
    std::vector<Complex> profiles(rows * columns);
    for (size_t time = 0; time < rows; ++time)
      for (size_t frequency = 0; frequency < rows; ++frequency)
        for (size_t column = 0; column < columns; ++column)
          profiles[time * columns + column] += caf.data[frequency][column] *
            (inverse[time * rows + frequency] / double(rows));

    for (const double rate : rates) {
      Bank bank;
      bank.delayRateBinsPerSecond = rate;
      bank.cells.resize(rows * result.columns);
      if (rate == 0) {
        for (size_t row = 0; row < rows; ++row)
          std::copy_n(caf.data[row].begin() + result.firstColumn, result.columns,
            bank.cells.begin() + row * result.columns);
      } else {
        bank.whiteNoiseGain = 0;
        for (size_t time = 0; time < rows; ++time) {
          const double shift = rate * dt * (double(time) - double(rows - 1) / 2);
          const auto kernel = interpolation(shift);
          std::array<Complex, 2 * radius> weights;
          double norm = 0;
          for (size_t tap = 0; tap < weights.size(); ++tap) {
            norm += kernel.weights[tap] * kernel.weights[tap];
            // Reference heterodyning leaves exp(+i*2*pi*middle*delay/fs)
            // on the range correlation. De-ramp before interpolation and
            // re-ramp at the OUTPUT delay to avoid inventing Doppler motion.
            weights[tap] = kernel.weights[tap] * std::polar(1.0,
              -tau * middle * double(kernel.first + int64_t(tap)) / sampleRate);
          }
          bank.whiteNoiseGain += norm / rows;
          for (size_t column = 0; column < result.columns; ++column) {
            Complex aligned{};
            for (size_t tap = 0; tap < kernel.weights.size(); ++tap) {
              const auto source = int64_t(column + result.firstColumn) + kernel.first + int64_t(tap);
              aligned += weights[tap] * profiles[time * columns + size_t(source)];
            }
            for (size_t frequency = 0; frequency < rows; ++frequency)
              bank.cells[frequency * result.columns + column] += aligned *
                std::conj(inverse[time * rows + frequency]);
          }
        }
      }
      result.banks.push_back(std::move(bank));
    }
    return result;
  }

private:
  static Kernel interpolation(double shift) {
    Kernel result{int64_t(std::floor(shift)) - int64_t(radius) + 1, {}};
    if (shift == std::round(shift)) {
      result.weights[radius - 1] = 1;
      return result;
    }
    const auto sinc = [](double x) {
      if (x == 0) return 1.0;
      const double angle = std::acos(-1.0) * x;
      return std::sin(angle) / angle;
    };
    double sum = 0;
    for (size_t tap = 0; tap < result.weights.size(); ++tap) {
      const double delta = shift - double(result.first + int64_t(tap));
      result.weights[tap] = sinc(delta) * sinc(delta / radius);
      sum += result.weights[tap];
    }
    // DC-preserving Lanczos-8 interpolation. Noise gain is reported, never
    // mistaken for a physical reduction of noise or a CFAR calibration.
    for (auto& weight : result.weights) weight /= sum;
    return result;
  }
};
} // namespace blah2::integration
