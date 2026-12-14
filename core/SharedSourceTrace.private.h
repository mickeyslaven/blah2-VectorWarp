#pragma once
// Buffered, lock-free-I/O SharedSource & Resident timing ring buffer.
// Activated ONLY when VW_TRACE_SHARED_SOURCE=1 (default OFF = zero overhead).
// NEVER performs fprintf/cerr inside any mutex or critical path; all records
// are buffered in bounded per-thread memory rings and flushed ONLY after drain
// or shutdown once locks are released.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace blah2::vw_trace {

inline bool enabled() noexcept {
  static const bool on = []() noexcept {
    const char* v = std::getenv("VW_TRACE_SHARED_SOURCE");
    return v && v[0] == '1' && v[1] == '\0';
  }();
  return on;
}

inline uint64_t nowNs() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

enum class EventKind : uint16_t {
  ParentPushRaw = 1,
  WorkerSourceOp = 2,
  WorkerLaneOp = 3,
  WidebandDispatch = 4,
  AtscSubmit = 5,
  AtscExecSummary = 6,
  AtscHostPhase = 7,
  RadarSpan = 8,
  HostImport = 9,
  SparseSubsteps = 10,
  DeferredAtscRef = 11,
  HostHistoryPush = 12,
  SparseSelectDiag = 13,
};

struct Record {
  uint64_t t0 = 0;
  uint64_t t1 = 0;
  uint64_t t2 = 0;
  uint64_t t3 = 0;
  uint64_t t4 = 0;
  uint64_t t5 = 0;
  uint64_t t6 = 0;
  uint64_t t7 = 0;
  uint64_t t8 = 0;
  uint64_t t9 = 0;
  uint64_t a0 = 0;
  uint64_t a1 = 0;
  uint32_t u0 = 0;
  uint32_t u1 = 0;
  uint16_t kind = 0;
  uint16_t flags = 0;
  const char* tag = nullptr;
};

constexpr size_t kSlotsPerThread = 8192u;
constexpr size_t kMaxThreads = 64u;

struct ThreadRing {
  uint32_t threadIndex = 0;
  std::atomic<uint64_t> written{0};
  uint64_t flushed = 0;
  std::array<Record, kSlotsPerThread> slots{};
};

class Registry {
public:
  Registry() = default;
  ~Registry() {
    if (enabled()) flush("atexit");
    const size_t n = std::min<size_t>(count_.load(std::memory_order_acquire), kMaxThreads);
    for (size_t i = 0; i < n; ++i) {
      ThreadRing* r = rings_[i].exchange(nullptr, std::memory_order_acq_rel);
      delete r;
    }
  }
  Registry(const Registry&) = delete;
  Registry& operator=(const Registry&) = delete;

  ThreadRing* registerThread() noexcept {
    const size_t idx = count_.fetch_add(1u, std::memory_order_acq_rel);
    if (idx >= kMaxThreads) return nullptr;
    ThreadRing* r = new (std::nothrow) ThreadRing();
    if (!r) return nullptr;
    r->threadIndex = static_cast<uint32_t>(idx);
    rings_[idx].store(r, std::memory_order_release);
    return r;
  }

  void flush(const char* scope) noexcept {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(flushMutex_);
    const long pid = static_cast<long>(getpid());
    const size_t n = std::min<size_t>(count_.load(std::memory_order_acquire), kMaxThreads);
    uint64_t totalPrinted = 0;
    uint64_t totalDropped = 0;
    // Check sink BEFORE formatting bulk payload so an untrusted pipe/FIFO/socket
    // without VW_TRACE_FILE never issues blocking multi-KB writes.
    const SinkKind sink = probeSink();
    if (sink == SinkKind::UntrustedPipeOrSocket) {
      uint64_t skipped = 0;
      for (size_t i = 0; i < n; ++i) {
        ThreadRing* r = rings_[i].load(std::memory_order_acquire);
        if (!r) continue;
        const uint64_t end = r->written.load(std::memory_order_acquire);
        if (end <= r->flushed) continue;
        const uint64_t delta = end - r->flushed;
        if (delta > kSlotsPerThread) {
          totalDropped += delta - kSlotsPerThread;
          skipped += kSlotsPerThread;
        } else {
          skipped += delta;
        }
        r->flushed = end;
      }
      if (skipped > 0 || totalDropped > 0) {
        skippedOnPipe_.fetch_add(skipped, std::memory_order_relaxed);
      }
      return;
    }

    std::string out;
    out.reserve(65536u);
    for (size_t i = 0; i < n; ++i) {
      ThreadRing* r = rings_[i].load(std::memory_order_acquire);
      if (!r) continue;
      const uint64_t end = r->written.load(std::memory_order_acquire);
      if (end <= r->flushed) continue;
      uint64_t start = r->flushed;
      if (end - start > kSlotsPerThread) {
        totalDropped += (end - start) - kSlotsPerThread;
        start = end - kSlotsPerThread;
      }
      for (uint64_t seq = start; seq < end; ++seq) {
        const Record& rec = r->slots[static_cast<size_t>(seq % kSlotsPerThread)];
        appendRecord(out, pid, r->threadIndex, rec);
        ++totalPrinted;
      }
      r->flushed = end;
    }
    if (totalPrinted > 0 || totalDropped > 0) {
      char tail[192];
      const int tailLen = std::snprintf(
          tail, sizeof(tail),
          "VW_TRACE_FLUSH scope=%s pid=%ld printed=%llu dropped=%llu\n",
          scope ? scope : "unknown", pid,
          static_cast<unsigned long long>(totalPrinted),
          static_cast<unsigned long long>(totalDropped));
      if (tailLen > 0) out.append(tail, static_cast<size_t>(std::min<int>(tailLen, int(sizeof(tail) - 1))));
      writeOutput(sink, out.data(), out.size());
    }
  }

  uint64_t skippedOnPipeCount() const noexcept {
    return skippedOnPipe_.load(std::memory_order_relaxed);
  }

private:
  enum class SinkKind : uint8_t {
    OwnedRegularFile = 0,
    StderrRegularOrChar = 1,
    UntrustedPipeOrSocket = 2,
  };

  static SinkKind probeSink() noexcept {
    const char* traceFile = std::getenv("VW_TRACE_FILE");
    if (traceFile && traceFile[0] != '\0') {
      return SinkKind::OwnedRegularFile;
    }
    struct stat st{};
    if (::fstat(STDERR_FILENO, &st) != 0) {
      return SinkKind::UntrustedPipeOrSocket;
    }
    if (S_ISREG(st.st_mode) || S_ISCHR(st.st_mode)) {
      return SinkKind::StderrRegularOrChar;
    }
    return SinkKind::UntrustedPipeOrSocket;
  }

  static void writeAllRegularFd(int fd, const char* data, size_t len) noexcept {
    size_t off = 0;
    while (off < len) {
      const ssize_t w = ::write(fd, data + off, len - off);
      if (w > 0) {
        off += static_cast<size_t>(w);
        continue;
      }
      if (w < 0 && errno == EINTR) continue;
      break;
    }
  }

  void writeOutput(SinkKind sink, const char* data, size_t len) noexcept {
    if (!data || !len) return;
    if (sink == SinkKind::OwnedRegularFile) {
      const char* traceFile = std::getenv("VW_TRACE_FILE");
      if (traceFile && traceFile[0] != '\0') {
        const int fd = ::open(traceFile, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NONBLOCK, 0644);
        if (fd >= 0) {
          struct stat st{};
          if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
            const int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
            writeAllRegularFd(fd, data, len);
          } else {
            skippedOnPipe_.fetch_add(1u, std::memory_order_relaxed);
          }
          ::close(fd);
          return;
        }
      }
      // If VW_TRACE_FILE failed to open, never fall back to a blocking pipe.
      skippedOnPipe_.fetch_add(1u, std::memory_order_relaxed);
      return;
    }
    if (sink == SinkKind::StderrRegularOrChar) {
      (void)std::fwrite(data, 1, len, stderr);
      std::fflush(stderr);
    }
  }

  static double nsToMs(uint64_t ns) noexcept {
    return static_cast<double>(ns) * 1e-6;
  }
  static double spanMs(uint64_t a, uint64_t b) noexcept {
    return (b >= a) ? (static_cast<double>(b - a) * 1e-6) : 0.0;
  }

  static void appendRecord(std::string& out, long pid, uint32_t tid, const Record& rec) noexcept {
    char buf[768];
    int len = 0;
    switch (static_cast<EventKind>(rec.kind)) {
      case EventKind::ParentPushRaw:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=parent_push_raw pid=%ld tid=%u seq=%llu first=%llu samples=%u ch=%u "
            "bytes=%llu t0_ns=%llu t_end_ns=%llu fill_ms=%.3f send_ms=%.3f ack_wait_ms=%.3f total_ms=%.3f\n",
            pid, tid,
            static_cast<unsigned long long>(rec.a0),
            static_cast<unsigned long long>(rec.a1),
            rec.u0, rec.u1,
            static_cast<unsigned long long>(rec.t5),
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t4),
            nsToMs(rec.t1), nsToMs(rec.t2), nsToMs(rec.t3),
            spanMs(rec.t0, rec.t4));
        break;
      case EventKind::WorkerSourceOp:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=worker_source pid=%ld tid=%u cmd=%u seq=%llu first=%llu count=%u "
            "t_recv_ns=%llu t_lock_ns=%llu t_unlock_ns=%llu t_ack_ns=%llu "
            "lock_wait_ms=%.3f lock_hold_ms=%.3f push_raw_ms=%.3f ack_send_ms=%.3f\n",
            pid, tid, rec.u0,
            static_cast<unsigned long long>(rec.a0),
            static_cast<unsigned long long>(rec.a1),
            rec.u1,
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t1),
            static_cast<unsigned long long>(rec.t2),
            static_cast<unsigned long long>(rec.t5),
            spanMs(rec.t0, rec.t1), spanMs(rec.t1, rec.t2),
            nsToMs(rec.t3), nsToMs(rec.t4));
        break;
      case EventKind::WorkerLaneOp:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=worker_lane pid=%ld tid=%u lane=%u op=%u req=%llu logical=%llu "
            "t_read_ns=%llu t_lock_ns=%llu t_unlock_ns=%llu "
            "lock_wait_ms=%.3f lock_hold_ms=%.3f prep_ref_ms=%.3f finish_radar_ms=%.3f reply_ms=%.3f\n",
            pid, tid, rec.u1, rec.u0,
            static_cast<unsigned long long>(rec.a0),
            static_cast<unsigned long long>(rec.a1),
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t1),
            static_cast<unsigned long long>(rec.t2),
            spanMs(rec.t0, rec.t1), spanMs(rec.t1, rec.t2),
            nsToMs(rec.t3), nsToMs(rec.t4), nsToMs(rec.t5));
        break;
      case EventKind::WidebandDispatch:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=wideband pid=%ld tid=%u first=%llu samples=%u chunks=%u chunked=%u ts_valid=%u "
            "t0_ns=%llu t1_ns=%llu copy_in_ms=%.3f submit_ms=%.3f wait_fence_ms=%.3f "
            "gpu_copy_ms=%.3f gpu_fft_ms=%.3f total_ms=%.3f\n",
            pid, tid,
            static_cast<unsigned long long>(rec.a0),
            rec.u0, rec.u1,
            static_cast<unsigned>(rec.flags & 1u),
            static_cast<unsigned>((rec.flags >> 1u) & 1u),
            static_cast<unsigned long long>(rec.t6),
            static_cast<unsigned long long>(rec.t7),
            nsToMs(rec.t0), nsToMs(rec.t1), nsToMs(rec.t2),
            nsToMs(rec.t3), nsToMs(rec.t4), nsToMs(rec.t5));
        break;
      case EventKind::AtscSubmit:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=atsc_submit pid=%ld tid=%u wait_idx=%u total_waits=%llu samples=%u deferred=%u "
            "phase=\"%s\" host_gap_ms=%.3f submit_ms=%.3f wait_ms=%.3f t_done_ns=%llu\n",
            pid, tid, rec.u0,
            static_cast<unsigned long long>(rec.a0),
            rec.u1, static_cast<unsigned>(rec.flags & 1u),
            rec.tag ? rec.tag : "",
            nsToMs(rec.t0), nsToMs(rec.t1), nsToMs(rec.t2),
            static_cast<unsigned long long>(rec.t3));
        break;
      case EventKind::AtscExecSummary:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=atsc_exec pid=%ld tid=%u atsc_waits=%u total_waits=%llu samples=%u applied=%u deferred=%u "
            "total_ms=%.3f host_gap_sum_ms=%.3f submit_sum_ms=%.3f wait_sum_ms=%.3f\n",
            pid, tid, rec.u0,
            static_cast<unsigned long long>(rec.a0),
            rec.u1,
            static_cast<unsigned>(rec.flags & 1u),
            static_cast<unsigned>((rec.flags >> 1u) & 1u),
            nsToMs(rec.t0), nsToMs(rec.t1), nsToMs(rec.t2), nsToMs(rec.t3));
        break;
      case EventKind::AtscHostPhase:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=atsc_host pid=%ld tid=%u samples=%u unlocked=%u phase=\"%s\" "
            "t0_ns=%llu t1_ns=%llu dur_ms=%.3f bytes=%llu\n",
            pid, tid, rec.u0, static_cast<unsigned>(rec.flags & 1u),
            rec.tag ? rec.tag : "",
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t1),
            spanMs(rec.t0, rec.t1),
            static_cast<unsigned long long>(rec.a0));
        break;
      case EventKind::RadarSpan:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=radar_span pid=%ld tid=%u lane=%u frame=%llu opt_queue=%u unlocked=%u phase=\"%s\" "
            "t0_ns=%llu t1_ns=%llu dur_ms=%.3f sparse_gpu_ms=%.3f subtract_pack_gpu_ms=%.3f "
            "d2h_copy_gpu_ms=%.3f bytes=%llu\n",
            pid, tid, rec.u0,
            static_cast<unsigned long long>(rec.a0),
            static_cast<unsigned>(rec.flags & 1u),
            static_cast<unsigned>((rec.flags >> 1u) & 1u),
            rec.tag ? rec.tag : "",
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t1),
            spanMs(rec.t0, rec.t1),
            nsToMs(rec.t2), nsToMs(rec.t3), nsToMs(rec.t4),
            static_cast<unsigned long long>(rec.a1));
        break;
      case EventKind::HostImport:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=host_import pid=%ld tid=%u lane=%u real_only=%u omit_display=%u compact=%u tiled=%u "
            "t0_ns=%llu t1_ns=%llu dur_ms=%.3f phase_copy_ms=%.3f fused_expand_ms=%.3f metrics_accum_ms=%.3f "
            "bytes=%llu readback_bytes=%llu dest_bytes=%llu\n",
            pid, tid, rec.u0,
            static_cast<unsigned>(rec.flags & 1u),
            static_cast<unsigned>((rec.flags >> 1u) & 1u),
            static_cast<unsigned>((rec.flags >> 2u) & 1u),
            static_cast<unsigned>((rec.flags >> 3u) & 1u),
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t1),
            spanMs(rec.t0, rec.t1),
            nsToMs(rec.t2), nsToMs(rec.t3), nsToMs(rec.t4),
            static_cast<unsigned long long>(rec.a0),
            static_cast<unsigned long long>(rec.t5),
            static_cast<unsigned long long>(rec.t6));
        break;
      case EventKind::SparseSubsteps:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=sparse_substeps pid=%ld tid=%u lane=%u frame=%llu samples=%llu k=%u "
            "ts_valid=%u k_valid=%u solved=%u rollback=%u batch_bc=%u tail=%u rotate=%u "
            "early_select=%u retain_a=%u "
            "pack_ref_ms=%.3f pack_bc_ms=%.3f fft_fwd_ms=%.3f xspec_acc_ms=%.3f corr_ifft_ms=%.3f "
            "rank_select_ms=%.3f gram_rhs_ms=%.3f solve_ms=%.3f subtract_ms=%.3f total_ms=%.3f\n",
            pid, tid, rec.u0,
            static_cast<unsigned long long>(rec.a0),
            static_cast<unsigned long long>(rec.a1),
            rec.u1,
            static_cast<unsigned>(rec.flags & 1u),
            static_cast<unsigned>((rec.flags >> 1u) & 1u),
            static_cast<unsigned>((rec.flags >> 2u) & 1u),
            static_cast<unsigned>((rec.flags >> 3u) & 1u),
            static_cast<unsigned>((rec.flags >> 4u) & 1u),
            static_cast<unsigned>((rec.flags >> 5u) & 1u),
            static_cast<unsigned>((rec.flags >> 6u) & 1u),
            static_cast<unsigned>((rec.flags >> 7u) & 1u),
            static_cast<unsigned>((rec.flags >> 8u) & 1u),
            nsToMs(rec.t8), nsToMs(rec.t1), nsToMs(rec.t2), nsToMs(rec.t6), nsToMs(rec.t7),
            nsToMs(rec.t0), nsToMs(rec.t3), nsToMs(rec.t4), nsToMs(rec.t5), nsToMs(rec.t9));
        break;
      case EventKind::SparseSelectDiag: {
        auto u32ToF32 = [](uint32_t bits) noexcept {
          float v = 0.0f;
          std::memcpy(&v, &bits, sizeof(v));
          return v;
        };
        const float medianE = u32ToF32(static_cast<uint32_t>(rec.t8 >> 32u));
        const float maxLagE = u32ToF32(static_cast<uint32_t>(rec.t8 & 0xffffffffu));
        const float minPickedE = u32ToF32(static_cast<uint32_t>(rec.t9 >> 32u));
        const float threshold = u32ToF32(static_cast<uint32_t>(rec.t9 & 0xffffffffu));
        const double maxRatio = (medianE > 0.0f) ? (double(maxLagE) / double(medianE)) : 0.0;
        const double minPickedRatio =
            (rec.u1 > 0u && medianE > 0.0f) ? (double(minPickedE) / double(medianE)) : 0.0;
        const uint32_t chunkIdx = static_cast<uint32_t>(rec.flags >> 8u);
        const uint32_t chunkCnt = std::min<uint32_t>(static_cast<uint32_t>(rec.flags & 0xffu), 16u);
        const uint64_t packed[8] = {rec.t0, rec.t1, rec.t2, rec.t3, rec.t4, rec.t5, rec.t6, rec.t7};
        int pos = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=sparse_select_diag pid=%ld tid=%u lane=%u frame=%llu k=%u chunk=%u "
            "median_e=%.6g max_e=%.6g min_picked_e=%.6g max_ratio=%.4f min_picked_ratio=%.4f thresh=%.6g "
            "def_pack=%u def_scatter=%u lags=[",
            pid, tid, rec.u0,
            static_cast<unsigned long long>(rec.a0),
            rec.u1, chunkIdx,
            double(medianE), double(maxLagE), double(minPickedE),
            maxRatio, minPickedRatio, double(threshold),
            static_cast<unsigned>(rec.a1 >> 32u),
            static_cast<unsigned>(rec.a1 & 0xffffffffu));
        if (pos > 0 && static_cast<size_t>(pos) < sizeof(buf)) {
          for (uint32_t i = 0u; i < chunkCnt; ++i) {
            const uint64_t word = packed[i >> 1u];
            const uint32_t raw = static_cast<uint32_t>((i & 1u) ? (word >> 32u) : (word & 0xffffffffu));
            const int32_t lag = static_cast<int32_t>(raw);
            const int added = std::snprintf(
                buf + pos, sizeof(buf) - static_cast<size_t>(pos),
                "%s%d", (i > 0u ? "," : ""), lag);
            if (added <= 0 || static_cast<size_t>(pos + added) >= sizeof(buf)) break;
            pos += added;
          }
          if (static_cast<size_t>(pos + 2) < sizeof(buf)) {
            buf[pos++] = ']';
            buf[pos++] = '\n';
            buf[pos] = '\0';
          }
        }
        len = pos;
        break;
      }
      case EventKind::DeferredAtscRef: {
        const uint64_t wallNs = (rec.t1 >= rec.t0) ? (rec.t1 - rec.t0) : 0u;
        const uint64_t accountedNs = rec.t2 + rec.t3 + rec.t4 + rec.t5 + rec.t6;
        const uint64_t residualNs = (wallNs > accountedNs) ? (wallNs - accountedNs) : 0u;
        const uint64_t atscSubSum = rec.t9 + rec.a1;
        const uint64_t atscReduceAlignNs = (rec.t7 > atscSubSum) ? (rec.t7 - atscSubSum) : 0u;
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=deferred_atsc_ref pid=%ld tid=%u frame=%llu samples=%u deferred=%u "
            "atsc_ts_valid=%u ref_ts_valid=%u t0_ns=%llu t1_ns=%llu total_ms=%.3f "
            "submit_ms=%.3f wait_ms=%.3f complete_reset_ms=%.3f status_commit_ms=%.3f "
            "query_log_ms=%.3f residual_ms=%.3f atsc_stage7_gpu_ms=%.3f atsc_blank_rrc_gpu_ms=%.3f "
            "atsc_whiten_fft_gpu_ms=%.3f atsc_reduce_align_gpu_ms=%.3f ref_cmd_gpu_ms=%.3f ref_pack_gpu_ms=%.3f\n",
            pid, tid,
            static_cast<unsigned long long>(rec.a0),
            rec.u1,
            static_cast<unsigned>(rec.flags & 1u),
            static_cast<unsigned>((rec.flags >> 1u) & 1u),
            static_cast<unsigned>((rec.flags >> 2u) & 1u),
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t1),
            nsToMs(wallNs),
            nsToMs(rec.t2), nsToMs(rec.t3), nsToMs(rec.t4), nsToMs(rec.t5),
            nsToMs(rec.t6), nsToMs(residualNs),
            nsToMs(rec.t7), nsToMs(rec.t9), nsToMs(rec.a1), nsToMs(atscReduceAlignNs),
            nsToMs(rec.t8), static_cast<double>(rec.u0) * 1e-3);
        break;
      }
      case EventKind::HostHistoryPush:
        len = std::snprintf(
            buf, sizeof(buf),
            "VW_TRACE kind=host_history_push pid=%ld tid=%u group=%u lanes=%u seq=%llu pushed=%llu "
            "compact=%u t0_ns=%llu t1_ns=%llu history_push_ms=%.3f\n",
            pid, tid, rec.u0, rec.u1,
            static_cast<unsigned long long>(rec.a0),
            static_cast<unsigned long long>(rec.a1),
            static_cast<unsigned>(rec.flags),
            static_cast<unsigned long long>(rec.t0),
            static_cast<unsigned long long>(rec.t1),
            spanMs(rec.t0, rec.t1));
        break;
    }
    if (len > 0) {
      out.append(buf, static_cast<size_t>(std::min<int>(len, int(sizeof(buf) - 1))));
    }
  }

  std::mutex flushMutex_;
  std::atomic<size_t> count_{0};
  std::atomic<uint64_t> skippedOnPipe_{0};
  std::array<std::atomic<ThreadRing*>, kMaxThreads> rings_{};
};

inline Registry& registry() noexcept {
  static Registry instance;
  return instance;
}

inline ThreadRing* threadRing() noexcept {
  if (!enabled()) return nullptr;
  thread_local ThreadRing* ring = nullptr;
  thread_local bool attempted = false;
  if (!attempted) {
    attempted = true;
    ring = registry().registerThread();
  }
  return ring;
}

inline void push(const Record& rec) noexcept {
  ThreadRing* ring = threadRing();
  if (!ring) return;
  const uint64_t seq = ring->written.load(std::memory_order_relaxed);
  ring->slots[static_cast<size_t>(seq % kSlotsPerThread)] = rec;
  ring->written.store(seq + 1u, std::memory_order_release);
}

inline void flush(const char* scope) noexcept {
  if (!enabled()) return;
  registry().flush(scope);
}

inline void recordParentPushRaw(uint64_t seq, uint64_t first, uint32_t samples, uint32_t channels,
                                uint64_t bytes, uint64_t tStartNs, uint64_t fillNs,
                                uint64_t sendNs, uint64_t ackWaitNs, uint64_t tEndNs) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::ParentPushRaw);
  r.t0 = tStartNs;
  r.t1 = fillNs;
  r.t2 = sendNs;
  r.t3 = ackWaitNs;
  r.t4 = tEndNs;
  r.t5 = bytes;
  r.a0 = seq;
  r.a1 = first;
  r.u0 = samples;
  r.u1 = channels;
  push(r);
}

inline void recordWorkerSourceOp(uint32_t cmd, uint64_t seq, uint64_t first, uint32_t count,
                                 uint64_t tRecvNs, uint64_t tLockNs, uint64_t tUnlockNs,
                                 uint64_t pushRawNs, uint64_t ackSendNs, uint64_t tAckNs) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::WorkerSourceOp);
  r.t0 = tRecvNs;
  r.t1 = tLockNs;
  r.t2 = tUnlockNs;
  r.t3 = pushRawNs;
  r.t4 = ackSendNs;
  r.t5 = tAckNs;
  r.a0 = seq;
  r.a1 = first;
  r.u0 = cmd;
  r.u1 = count;
  push(r);
}

inline void recordWorkerLaneOp(uint32_t op, uint32_t lane, uint64_t reqId, uint64_t logicalId,
                               uint64_t tReadNs, uint64_t tLockNs, uint64_t tUnlockNs,
                               uint64_t prepRefNs, uint64_t finishRadarNs, uint64_t replyNs) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::WorkerLaneOp);
  r.t0 = tReadNs;
  r.t1 = tLockNs;
  r.t2 = tUnlockNs;
  r.t3 = prepRefNs;
  r.t4 = finishRadarNs;
  r.t5 = replyNs;
  r.a0 = reqId;
  r.a1 = logicalId;
  r.u0 = op;
  r.u1 = lane;
  push(r);
}

inline void recordWidebandDispatch(uint64_t first, uint32_t samples, uint32_t chunks,
                                   bool chunked, bool tsValid, uint64_t copyInNs,
                                   uint64_t submitNs, uint64_t waitFenceNs,
                                   uint64_t gpuCopyNs, uint64_t gpuFftNs, uint64_t totalNs,
                                   uint64_t tStartNs = 0u, uint64_t tEndNs = 0u) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::WidebandDispatch);
  r.flags = static_cast<uint16_t>((chunked ? 1u : 0u) | (tsValid ? 2u : 0u));
  r.t0 = copyInNs;
  r.t1 = submitNs;
  r.t2 = waitFenceNs;
  r.t3 = gpuCopyNs;
  r.t4 = gpuFftNs;
  r.t5 = totalNs;
  r.t6 = tStartNs;
  r.t7 = tEndNs;
  r.a0 = first;
  r.u0 = samples;
  r.u1 = chunks;
  push(r);
}

inline void recordAtscHostPhase(const char* phase, uint32_t samples, bool unlocked,
                                uint64_t t0Ns, uint64_t t1Ns, uint64_t bytes = 0u) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::AtscHostPhase);
  r.flags = unlocked ? 1u : 0u;
  r.t0 = t0Ns;
  r.t1 = t1Ns;
  r.a0 = bytes;
  r.u0 = samples;
  r.tag = phase;
  push(r);
}

inline void recordRadarSpan(const char* phase, uint32_t lane, uint64_t frame,
                            bool optQueue, bool unlocked, uint64_t t0Ns, uint64_t t1Ns,
                            uint64_t sparseGpuNs = 0u, uint64_t subtractPackGpuNs = 0u,
                            uint64_t d2hCopyGpuNs = 0u, uint64_t bytes = 0u) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::RadarSpan);
  r.flags = static_cast<uint16_t>((optQueue ? 1u : 0u) | (unlocked ? 2u : 0u));
  r.t0 = t0Ns;
  r.t1 = t1Ns;
  r.t2 = sparseGpuNs;
  r.t3 = subtractPackGpuNs;
  r.t4 = d2hCopyGpuNs;
  r.a0 = frame;
  r.a1 = bytes;
  r.u0 = lane;
  r.tag = phase;
  push(r);
}

inline void recordHostImport(uint32_t lane, bool realOnly, bool omitDisplay, bool compact,
                             uint64_t t0Ns, uint64_t t1Ns, uint64_t bytes,
                             uint64_t phaseCopyNs = 0u, uint64_t fusedExpandNs = 0u,
                             uint64_t metricsAccumNs = 0u, uint64_t readbackBytes = 0u,
                             uint64_t destBytes = 0u, bool tiled = false) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::HostImport);
  r.flags = static_cast<uint16_t>((realOnly ? 1u : 0u) | (omitDisplay ? 2u : 0u) |
                                  (compact ? 4u : 0u) | (tiled ? 8u : 0u));
  r.t0 = t0Ns;
  r.t1 = t1Ns;
  r.t2 = phaseCopyNs;
  r.t3 = fusedExpandNs;
  r.t4 = metricsAccumNs;
  r.t5 = readbackBytes;
  r.t6 = destBytes;
  r.a0 = bytes;
  r.u0 = lane;
  push(r);
}

inline void recordSparseSubsteps(uint32_t lane, uint64_t frame, uint64_t samples, uint32_t selectedK,
                                 bool tsValid, bool kValid, bool solvedOk, bool rollback,
                                 bool batchBc, bool tailOpt, bool rotate,
                                 uint64_t packRefNs, uint64_t packBcNs, uint64_t fftFwdNs,
                                 uint64_t xspecAccNs, uint64_t corrIfftNs, uint64_t rankSelectNs,
                                 uint64_t gramRhsNs, uint64_t solveNs, uint64_t subtractNs,
                                 uint64_t totalNs,
                                 bool earlySelect = false, bool earlyRetainA = false) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::SparseSubsteps);
  r.flags = static_cast<uint16_t>((tsValid ? 1u : 0u) | (kValid ? 2u : 0u) |
                                  (solvedOk ? 4u : 0u) | (rollback ? 8u : 0u) |
                                  (batchBc ? 16u : 0u) | (tailOpt ? 32u : 0u) |
                                  (rotate ? 64u : 0u) | (earlySelect ? 128u : 0u) |
                                  (earlyRetainA ? 256u : 0u));
  r.t0 = rankSelectNs;
  r.t1 = packBcNs;
  r.t2 = fftFwdNs;
  r.t3 = gramRhsNs;
  r.t4 = solveNs;
  r.t5 = subtractNs;
  r.t6 = xspecAccNs;
  r.t7 = corrIfftNs;
  r.t8 = packRefNs;
  r.t9 = totalNs;
  r.a0 = frame;
  r.a1 = samples;
  r.u0 = lane;
  r.u1 = selectedK;
  push(r);
}

inline void recordSparseSelectDiag(uint32_t lane, uint64_t frame, uint32_t selectedK,
                                   const int32_t* lags, float medianE, float maxLagE,
                                   float minPickedE, float threshold,
                                   uint32_t defPackDispatches = 0u,
                                   uint32_t defScatterDispatches = 0u) noexcept {
  auto f32ToU32 = [](float v) noexcept {
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
  };
  const uint32_t clampedK = std::min<uint32_t>(selectedK, 32u);
  const uint32_t numChunks = (clampedK > 16u) ? 2u : 1u;
  for (uint32_t c = 0u; c < numChunks; ++c) {
    Record r{};
    r.kind = static_cast<uint16_t>(EventKind::SparseSelectDiag);
    const uint32_t base = c * 16u;
    const uint32_t cnt = (clampedK > base) ? std::min<uint32_t>(16u, clampedK - base) : 0u;
    r.flags = static_cast<uint16_t>((c << 8u) | (cnt & 0xffu));
    r.a0 = frame;
    r.a1 = (uint64_t(defPackDispatches) << 32u) | uint64_t(defScatterDispatches);
    r.u0 = lane;
    r.u1 = selectedK;
    r.t8 = (uint64_t(f32ToU32(medianE)) << 32u) | uint64_t(f32ToU32(maxLagE));
    r.t9 = (uint64_t(f32ToU32(minPickedE)) << 32u) | uint64_t(f32ToU32(threshold));
    uint64_t packed[8]{};
    if (lags) {
      for (uint32_t i = 0u; i < cnt; ++i) {
        const uint32_t raw = static_cast<uint32_t>(lags[base + i]);
        if (i & 1u) {
          packed[i >> 1u] |= (uint64_t(raw) << 32u);
        } else {
          packed[i >> 1u] |= uint64_t(raw);
        }
      }
    }
    r.t0 = packed[0]; r.t1 = packed[1]; r.t2 = packed[2]; r.t3 = packed[3];
    r.t4 = packed[4]; r.t5 = packed[5]; r.t6 = packed[6]; r.t7 = packed[7];
    push(r);
  }
}

inline void recordDeferredAtscRef(uint64_t frame, uint32_t samples, bool deferred,
                                  bool atscTsValid, bool refTsValid,
                                  uint64_t t0Ns, uint64_t t1Ns,
                                  uint64_t submitNs, uint64_t waitNs,
                                  uint64_t completeResetNs, uint64_t statusCommitNs,
                                  uint64_t queryLogNs, uint64_t atscStage7GpuNs,
                                  uint64_t atscBlankRrcGpuNs, uint64_t atscWhitenFftGpuNs,
                                  uint64_t refCmdGpuNs, double refPackGpuMs) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::DeferredAtscRef);
  r.flags = static_cast<uint16_t>((deferred ? 1u : 0u) | (atscTsValid ? 2u : 0u) |
                                  (refTsValid ? 4u : 0u));
  r.t0 = t0Ns;
  r.t1 = t1Ns;
  r.t2 = submitNs;
  r.t3 = waitNs;
  r.t4 = completeResetNs;
  r.t5 = statusCommitNs;
  r.t6 = queryLogNs;
  r.t7 = atscStage7GpuNs;
  r.t8 = refCmdGpuNs;
  r.t9 = atscBlankRrcGpuNs;
  r.a0 = frame;
  r.a1 = atscWhitenFftGpuNs;
  r.u0 = (refPackGpuMs > 0.0) ? static_cast<uint32_t>(std::min<double>(refPackGpuMs * 1e3, 4e9)) : 0u;
  r.u1 = samples;
  push(r);
}

inline void recordHostHistoryPush(uint32_t groupIdx, uint32_t laneCount, uint64_t sequence,
                                  bool pushed, uint16_t compactCount,
                                  uint64_t t0Ns, uint64_t t1Ns) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::HostHistoryPush);
  r.flags = compactCount;
  r.t0 = t0Ns;
  r.t1 = t1Ns;
  r.a0 = sequence;
  r.a1 = pushed ? 1u : 0u;
  r.u0 = groupIdx;
  r.u1 = laneCount;
  push(r);
}

inline void recordAtscSubmit(const char* phase, uint32_t waitIdx, uint64_t totalWaits,
                             uint32_t samples, bool deferred, uint64_t hostGapNs,
                             uint64_t submitNs, uint64_t waitNs, uint64_t tDoneNs) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::AtscSubmit);
  r.flags = deferred ? 1u : 0u;
  r.t0 = hostGapNs;
  r.t1 = submitNs;
  r.t2 = waitNs;
  r.t3 = tDoneNs;
  r.a0 = totalWaits;
  r.u0 = waitIdx;
  r.u1 = samples;
  r.tag = phase;
  push(r);
}

inline void recordAtscExecSummary(uint32_t execWaits, uint64_t totalWaits, uint32_t samples,
                                  bool applied, bool deferred, uint64_t totalNs,
                                  uint64_t hostGapSumNs, uint64_t submitSumNs,
                                  uint64_t waitSumNs) noexcept {
  Record r{};
  r.kind = static_cast<uint16_t>(EventKind::AtscExecSummary);
  r.flags = static_cast<uint16_t>((applied ? 1u : 0u) | (deferred ? 2u : 0u));
  r.t0 = totalNs;
  r.t1 = hostGapSumNs;
  r.t2 = submitSumNs;
  r.t3 = waitSumNs;
  r.a0 = totalWaits;
  r.u0 = execWaits;
  r.u1 = samples;
  push(r);
}

} // namespace blah2::vw_trace
