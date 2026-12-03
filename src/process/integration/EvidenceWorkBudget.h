#pragma once

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <vector>
#include "process/utility/FixedExecutor.h"

namespace blah2::integration {

// Optional cooperative budget and borrowed executor. Production uses an
// unlimited deadline with its already bounded DSP pool; diagnostics may cancel.
struct EvidenceWorkBudget {
  std::chrono::steady_clock::time_point deadline;
  const std::atomic<bool>* stop = nullptr;
  utility::FixedExecutor* executor = nullptr;
  const std::atomic<uint64_t>* generation = nullptr;
  uint64_t expectedGeneration = 0;
  void check() const {
    if (generation && generation->load(std::memory_order_relaxed) != expectedGeneration)
      throw std::runtime_error("Temporal evidence work generation invalidated");
    // Production uses an unlimited deadline and checks this point inside the
    // temporal motion/path loops. Avoid a system clock read for every bounded
    // work quantum while retaining identical cancellation and finite-deadline
    // semantics for qualification and diagnostics.
    if ((stop && stop->load(std::memory_order_relaxed)) ||
        (deadline != std::chrono::steady_clock::time_point::max() &&
         std::chrono::steady_clock::now() >= deadline))
      throw std::runtime_error("Temporal evidence work budget exhausted");
  }
  void forEach(std::size_t count, const std::function<void(std::size_t)>& work,
      std::size_t* admittedWorkers = nullptr) const {
    if (executor) executor->borrow(count, work, [&] { check(); }, admittedWorkers);
    else {
      if (admittedWorkers) *admittedWorkers = count ? 1 : 0;
      for (std::size_t index = 0; index < count; ++index) { check(); work(index); }
    }
  }
};

// Fixed scratch ceiling is part of the existing small-workspace allowance.
// Tiles compute independent levels; only this ordered consumer reduces them.
inline constexpr std::size_t temporalTileScratchBytes = 1u << 20;
template<class Compute, class Reduce>
void orderedRowTiles(uint32_t rows, uint32_t columns, uint32_t fields,
    const EvidenceWorkBudget& budget, Compute compute, Reduce reduce) {
  const std::size_t rowWords = std::size_t(columns) * fields;
  if (!rows || !rowWords)
    throw std::invalid_argument("Temporal row tile exceeds bounded scratch");
  const std::size_t rowCapacity = temporalTileScratchBytes / sizeof(double) / rowWords;
  if (!rowCapacity) { compute(0, rows, nullptr); return; }
  const std::size_t slots = std::min({std::size_t(8), budget.executor->size(),
    std::size_t(rows), rowCapacity});
  const std::size_t tileRows = std::min<std::size_t>((rows + slots - 1) / slots,
    temporalTileScratchBytes / sizeof(double) / rowWords / slots);
  const std::size_t tileWords = tileRows * rowWords;
  std::vector<double> levels(tileWords * slots);
  for (std::size_t first = 0; first < rows; first += tileRows * slots) {
    const auto count = std::min(slots, (rows - first + tileRows - 1) / tileRows);
    budget.forEach(count, [&](std::size_t tile) {
      const auto begin = first + tile * tileRows;
      compute(uint32_t(begin), uint32_t(std::min<std::size_t>(rows, begin + tileRows)),
        levels.data() + tile * tileWords);
    });
    for (std::size_t tile = 0; tile < count; ++tile) {
      budget.check();
      const auto begin = first + tile * tileRows;
      reduce(uint32_t(begin), uint32_t(std::min<std::size_t>(rows, begin + tileRows)),
        levels.data() + tile * tileWords);
    }
  }
}

// Exclude a one-time setup interval without resetting work already charged to
// the observer. This preserves one aggregate deadline for all ordinary work.
inline EvidenceWorkBudget excludeOneTimeSetup(
    EvidenceWorkBudget budget,
    std::chrono::steady_clock::time_point setupStart,
    std::chrono::steady_clock::time_point setupComplete) {
  if (setupComplete > setupStart)
    budget.deadline += setupComplete - setupStart;
  return budget;
}

} // namespace blah2::integration
