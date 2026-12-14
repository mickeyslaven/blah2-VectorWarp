#pragma once

#include "data/Map.h"
#include <utility>

namespace blah2 {

// Owning, read-only phase samples from a producer whose native output is FP32.
// Geometry is copied before the producer's prepared views expire.
class PhaseSnapshot {
public:
  using Rows = std::vector<std::vector<std::complex<float>>>;

  PhaseSnapshot(const Map<std::complex<double>>& model, Rows data)
    : delay(model.delay), doppler(model.doppler), data(std::move(data)), cols_(model.cols())
  {
    if (rows() != model.rows()) throw std::invalid_argument("Phase snapshot row count differs");
    for (const auto& row : this->data)
      if (row.size() != cols_) throw std::invalid_argument("Phase snapshot column count differs");
  }

  uint32_t rows() const noexcept { return uint32_t(data.size()); }
  uint32_t cols() const noexcept { return cols_; }

  const std::deque<int> delay;
  const std::deque<double> doppler;
  const Rows data;

private:
  const uint32_t cols_;
};

} // namespace blah2
