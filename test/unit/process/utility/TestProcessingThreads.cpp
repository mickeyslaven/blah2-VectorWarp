#include "process/utility/ProcessingThreads.h"
#include <algorithm>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>

void check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

int main() {
  try {
    for (std::size_t cpus : {1U, 2U, 4U, 8U, 16U, 32U, 64U, 256U})
      for (std::size_t paths = 1; paths <= 8; ++paths)
        for (std::size_t workers : {0U, 1U, 2U, 4U, 8U})
          for (std::size_t fft : {0U, 1U, 2U, 4U, 8U, 256U}) {
            const auto plan = blah2::choose_processing_threads(paths, workers, fft, cpus);
            check(plan.workers >= 1 && plan.workers <= paths, "Worker bounds");
            check(plan.fftThreads >= 1, "FFTW never receives zero threads");
            if (workers) check(plan.workers == std::min(paths, workers), "Preserve manual workers");
            if (fft) check(plan.fftThreads == fft, "Preserve manual FFT count");
            else check(plan.fftThreads <= 4, "Bound automatic FFT overhead");
            if (!workers && !fft)
              check(plan.workers * plan.fftThreads <= std::max<std::size_t>(1, cpus - 1), "Auto oversubscribed available CPU budget");
          }
    check(blah2::atsc_remod_workers(1) == 1 && blah2::atsc_remod_workers(2) == 2 &&
          blah2::atsc_remod_workers(3) == 2 && blah2::atsc_remod_workers(10) == 5 &&
          blah2::atsc_remod_workers(64) == 6, "Remodulator budget includes its caller");
    for (std::size_t cpus = 1; cpus <= 256; ++cpus) {
      const auto front = blah2::atsc_remod_workers(cpus);
      const auto combined = blah2::coherent_finalize_workers(cpus, true);
      check(combined >= 1 && combined <= 8, "Finalizer width bounds");
      check(blah2::coherent_finalize_workers(cpus, false) ==
          std::clamp<std::size_t>(cpus - 1, 1, 8), "Preserve non-overlapping width");
      if (cpus >= 4) check(front + combined < cpus, "Reserve acquisition CPU");
      if (cpus < 5) check(combined == 1, "Disable overlap when both teams cannot fit");
    }
    check(blah2::coherent_finalize_workers(10, true) == 4, "Shared executor budget");
    const auto roomy = blah2::choose_processing_threads(5, 0, 0, 32);
    check(roomy.workers == 5 && roomy.fftThreads == 4, "Use capacity across workers and FFT teams");
    const auto small = blah2::choose_processing_threads(8, 0, 0, 4);
    check(small.workers == 3 && small.fftThreads == 1, "Small host needs room for acquisition");
    const auto manual = blah2::choose_processing_threads(1, 1, 4, 2);
    check(manual.workers == 1 && manual.fftThreads == 4, "Legacy explicit defaults must not change");
    const auto missing = blah2::choose_processing_threads(1, 0, 0, 0);
    check(missing.workers == 1 && missing.fftThreads == 1, "Unknown CPU count must be safe");
    check(blah2::cap_fft_threads_for_lanes(4, 2, 8) == 3,
      "Two B210 lanes share the reserved CPU budget");
    check(blah2::cap_fft_threads_for_lanes(4, 4, 8) == 1,
      "Four B210 lanes cannot each start four FFT threads");
    check(blah2::cap_fft_threads_for_lanes(1, 16, 32) == 1,
      "Kraken one-thread plans remain unchanged");
    check(blah2::cap_fft_threads_for_lanes(8, 2, 2) == 1,
      "Small hosts retain one runnable FFT thread per lane");
    check(blah2::cap_temporal_threads_for_overlap(5, 3, 6, 16) == 3,
      "Three overlapping frontends and temporal banks share one host budget");
    check(blah2::cap_temporal_threads_for_overlap(8, 1, 1, 16) == 8,
      "A single lane retains its qualified temporal width");
    check(blah2::cap_temporal_threads_for_overlap(8, 4, 4, 8) == 1,
      "Small multilane hosts retain one temporal worker per lane");
    bool invalidOverlap = false;
    try { (void)blah2::cap_temporal_threads_for_overlap(8, 3, 0, 16); }
    catch (const std::invalid_argument&) { invalidOverlap = true; }
    check(invalidOverlap, "An empty frontend budget is rejected");
    for (std::size_t cpus = 1; cpus <= 256; ++cpus) {
      const auto budget = std::max<std::size_t>(1, cpus - 1);
      const auto activeLanes = std::min<std::size_t>(3, budget);
      check(activeLanes * blah2::cap_fft_threads_for_lanes(8, activeLanes, cpus) <= budget,
        "Three-lane temporal borrowing preserves the CPUs-minus-one budget");
    }
    check(blah2::choose_illuminator_lane_workers(16, 0, 16) == 3,
      "Sixteen lanes use the measured narrower cache-bound batch");
    check(blah2::choose_illuminator_lane_workers(12, 0, 16) == 4,
      "Twelve lanes retain the measured four-context batch");
    check(blah2::choose_illuminator_lane_workers(8, 0, 8) == 4,
      "Eight-CPU hosts retain enough lane concurrency for the deadline");
    check(blah2::choose_illuminator_lane_workers(8, 6, 16) == 6,
      "Explicit lane workers are preserved within capacity");
    check(blah2::choose_illuminator_lane_workers(2, 8, 16) == 2,
      "Lane workers cannot exceed active illuminators");
    const auto threeLaneClutter = blah2::distribute_clutter_worker_budget(3, 0, 16);
    check(threeLaneClutter == std::vector<std::size_t>{2, 2, 2},
      "Automatic clutter scheduling prefers two slots per active lane");
    check(blah2::distribute_clutter_worker_budget(1, 0, 16) ==
      std::vector<std::size_t>{2}, "Single-lane clutter retains two slots");
    check(blah2::distribute_clutter_worker_budget(3, 8, 16) ==
      std::vector<std::size_t>{3, 3, 2}, "Explicit global clutter budget distributes fairly");
    check(blah2::distribute_clutter_worker_budget(3, 6, 16) ==
      std::vector<std::size_t>{2, 2, 2}, "Explicit six-slot clutter budget distributes fairly");
    check(blah2::distribute_clutter_worker_budget(3, 5, 16) ==
      std::vector<std::size_t>{2, 2, 1}, "Explicit odd clutter budget remains bounded and fair");
    check(blah2::distribute_clutter_worker_budget(3, 8, 4) ==
      std::vector<std::size_t>{1, 1, 1}, "Global clutter budget clamps to the hardware-safe bound");
    check(blah2::distribute_clutter_worker_budget(4, 0, 4) ==
      std::vector<std::size_t>{1, 1, 1, 1}, "Small hosts never assign zero clutter slots");
    check(blah2::resolve_clutter_worker_slots(3, 2, 0, 16) ==
      std::vector<std::size_t>{2, 2, 2}, "Legacy clutter override remains per lane");
    bool rejected = false;
    try { blah2::choose_processing_threads(2, 0, 257, 32); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "Reject unreasonable explicit FFT count");
    rejected = false;
    try { (void)blah2::distribute_clutter_worker_budget(3, 9, 16); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "Reject clutter budgets above the bounded global maximum");
    rejected = false;
    try { (void)blah2::distribute_clutter_worker_budget(3, 2, 16); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "Reject a global clutter budget smaller than active lanes");
    rejected = false;
    try { (void)blah2::resolve_clutter_worker_slots(3, 2, 8, 16); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "Reject ambiguous legacy and global clutter overrides");

    std::map<std::string, std::string> files;
    const auto read = [&](const std::string& path) {
      const auto found = files.find(path);
      return found == files.end() ? std::string() : found->second;
    };
    const std::string mount = "1 0 0:1 / /sys/fs/cgroup rw - cgroup2 cgroup rw\n";
    const std::string group = "0::/parent/radar\n";
    files["/sys/fs/cgroup/parent/radar/cpu.max"] = "max 100000";
    files["/sys/fs/cgroup/parent/cpu.max"] = "150000 100000";
    check(blah2::detail::cgroup_cpu_limit(32, group, mount, read) == 1, "Respect parent and fractional CPU quotas");
    files["/sys/fs/cgroup/parent/cpu.max"] = "400000 100000";
    files["/sys/fs/cgroup/parent/radar/cpu.max"] = "200000 100000";
    check(blah2::detail::cgroup_cpu_limit(32, group, mount, read) == 2, "Use tightest visible quota");
    check(blah2::detail::cgroup_cpu_limit(1, group, mount, read) == 1, "Quota cannot expand affinity");
    files["/sys/fs/cgroup/cpu.max"] = "50000 100000";
    check(blah2::detail::cgroup_cpu_limit(32, "0::/\n", mount, read) == 1, "Namespaced half-CPU container");
    files["/sys/fs/cgroup/cpu.max"] = "max 100000";
    check(blah2::detail::cgroup_cpu_limit(32, "0::/\n", mount, read) == 32, "Unlimited quota");
    files["/sys/fs/cgroup/cpu.max"] = "broken";
    check(blah2::detail::cgroup_cpu_limit(32, "0::/\n", mount, read) == 32, "Unavailable telemetry falls back to affinity");
    const std::string v1Mount = "2 0 0:2 /slice /cpu\\040quota rw - cgroup cgroup rw,cpu,cpuacct\n";
    files["/cpu quota/radar/cpu.cfs_quota_us"] = "250000";
    files["/cpu quota/radar/cpu.cfs_period_us"] = "100000";
    files["/cpu quota/cpu.cfs_quota_us"] = "100000";
    files["/cpu quota/cpu.cfs_period_us"] = "100000";
    check(blah2::detail::cgroup_cpu_limit(32, "2:cpu,cpuacct:/slice/radar\n", v1Mount, read) == 1,
      "Support v1 controller lists, mount roots, escaped mount paths and parent quotas");
    check(blah2::detail::cgroup_cpu_limit(4, "", "", read) == 4, "Non-cgroup host fallback");
    std::cout << "Processing thread policy tests passed; detected CPU capacity="
      << blah2::available_cpu_threads() << "\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << "\n";
    return 1;
  }
}
