#pragma once

#include <fftw3.h>

#include <atomic>
#include <mutex>
#include <stdexcept>

namespace blah2 {

// FFTW3's planner API (fftw_plan_*, fftw_destroy_plan, fftw_plan_with_nthreads)
// is not thread-safe process-wide; only fftw_execute* is thread-safe. All DSP
// stages must serialize planning and teardown through this single shared lock.
inline std::mutex& fftw_planner_mutex() {
  static std::mutex mutex;
  return mutex;
}

// FFTW 3.3.8 exposes the planner-thread setter but not its getter. Keep the
// process-configured value alongside the setter so planning scopes can restore
// it on every supported FFTW release without duplicating planner state across
// processing stages.
inline std::atomic<int>& fftw_planner_thread_setting() {
  static std::atomic<int> setting{1};
  return setting;
}

inline int fftw_planner_threads() noexcept {
  return fftw_planner_thread_setting().load(std::memory_order_relaxed);
}

inline void set_fftw_planner_threads(int threads) {
  if (threads < 1) throw std::invalid_argument("FFTW planner thread count must be positive");
  fftw_plan_with_nthreads(threads);
  fftw_planner_thread_setting().store(threads, std::memory_order_relaxed);
}

} // namespace blah2
