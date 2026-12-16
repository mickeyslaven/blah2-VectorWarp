#include "capture/Recording.h"
#include "data/Detection.h"
#include "data/Track.h"
#include "process/ambiguity/Acceleration.h"
#include "process/ambiguity/GpuDeviceSelection.h"
#include "process/ambiguity/GpuResidentSharedSource.h"
#include "process/conditioning/AutomaticInputRoles.h"
#include "process/conditioning/IlluminatorChannelizerBank.h"
#include "process/detection/DetectorIntegration.h"
#include "process/pipeline/CanonicalRadar.h"
#include "process/ambiguity/GpuWidebandChannelizer.h"
#include "process/ambiguity/GpuWidebandProcess.h"

#include <rapidjson/document.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace blah2;
using Complex = std::complex<double>;

std::string readText(const std::string& path)
{
  std::ifstream in(path);
  if (!in) throw std::runtime_error("Cannot open " + path);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

struct FlexibleIqReader
{
  std::unique_ptr<RecordingReader> stdReader;
  std::ifstream v1File;
  bool isV1S16 = false;
  uint32_t channels = 0;
  uint64_t totalSamples = 0;
  uint64_t readSamples = 0;

  static uint32_t le32(const uint8_t* p)
  {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
  }
  static uint64_t le64(const uint8_t* p)
  {
    return uint64_t(le32(p)) | (uint64_t(le32(p + 4)) << 32);
  }

  FlexibleIqReader(const std::string& path, const ReplayOptions& ropts)
  {
    std::ifstream probe(path, std::ios::binary);
    uint8_t h[64]{};
    if (probe && probe.read(reinterpret_cast<char*>(h), 64) &&
        std::memcmp(h, "BLAH2IQ\0", 8) == 0 &&
        le32(h + 8) == 1u && le32(h + 12) == 64u && le32(h + 28) == 2u) {
      channels = le32(h + 16);
      const uint32_t sr = le32(h + 20);
      totalSamples = le64(h + 40);
      if (channels != ropts.channels || sr != ropts.sampleRate)
        throw std::runtime_error("v1 BLAH2IQ s16 header channels/sampleRate mismatch");
      isV1S16 = true;
      v1File = std::move(probe);
      return;
    }
    stdReader = std::make_unique<RecordingReader>(path, ropts);
  }

  bool read(IqBlock& block)
  {
    if (!isV1S16) return stdReader->read(block);
    if (readSamples >= totalSamples) { block.clear(); return false; }
    uint8_t bh[16]{};
    if (!v1File.read(reinterpret_cast<char*>(bh), 16)) { block.clear(); return false; }
    const uint32_t count = le32(bh);
    if (!count || count > 262144u) { block.clear(); return false; }
    std::vector<int16_t> raw(size_t(count) * 2u);
    block.resize(channels);
    constexpr float kScale = 1.0f / 32768.0f;
    for (uint32_t ch = 0; ch < channels; ++ch) {
      if (!v1File.read(reinterpret_cast<char*>(raw.data()),
                       std::streamsize(raw.size() * sizeof(int16_t))))
        throw std::runtime_error("Truncated v1 BLAH2IQ s16 block");
      block[ch].resize(count);
      for (uint32_t i = 0; i < count; ++i)
        block[ch][i] = std::complex<float>(float(raw[2u * i]) * kScale,
                                           float(raw[2u * i + 1u]) * kScale);
    }
    readSamples += count;
    return true;
  }

  void seek(uint64_t samplesToSkip)
  {
    if (samplesToSkip == 0) return;
    if (!isV1S16) { stdReader->seek(samplesToSkip); return; }
    IqBlock tmp;
    uint64_t skipped = 0;
    while (skipped < samplesToSkip && read(tmp)) {
      if (!tmp.empty()) skipped += tmp[0].size();
    }
  }
};

struct BackendSummary
{
  std::string requestedBackend;
  std::string laneId;
  std::string executedFrontend;
  std::string atscRequested;
  std::map<std::string, uint32_t> atscEffective;
  std::map<std::string, uint32_t> atscReasons;
  uint32_t refChannel = 0;
  uint32_t survChannel = 0;
  uint32_t cpis = 0;
  uint32_t clutterGpuCpis = 0;
  uint32_t ambiguityGpuCpis = 0;
  uint32_t residentTemporalCpis = 0;
  uint32_t slidingEcaCpis = 0;
  double slidingEcaSumDb = 0.0;
  uint32_t clutterCpis = 0;
  double clutterCcrSumDb = 0.0;
  uint32_t guardRawCpis = 0;
  uint32_t guardDeltaCcrCpis = 0;
  double guardDeltaCcrSumDb = 0.0;
  uint32_t totalDets = 0;
  uint32_t activeTrackCpis = 0;
  uint32_t freshTrackCpis = 0;
  uint32_t coastTrackCpis = 0;
  uint32_t historyResets = 0;
  uint32_t cohResets = 0;
  uint32_t cohCancels = 0;
  std::map<std::string, uint32_t> cohResetReasons;
  double elapsedSec = 0.0;
  double channelizerMs = 0.0;
  double bankProcessMs = 0.0;
  double mccMs = 0.0;
  // Per-stage CPU/GPU timing accumulators (ms summed over CPIs)
  double slidingEcaMsSum = 0.0;
  double pilotProjMsSum = 0.0;
  double clutterCpuMsSum = 0.0;
  double ambiguityCpuMsSum = 0.0;
  double productMsSum = 0.0;
  double resRefReadyMsSum = 0.0;
  double resPilotMsSum = 0.0;
  double resPreparedWaitMsSum = 0.0;
  double resMapImportMsSum = 0.0;
  double resCommitMsSum = 0.0;
  double resEnvelopeMsSum = 0.0;
  double resUnaccountedMsSum = 0.0;
  double resPackGpuMsSum = 0.0;
  double resSubtractPackGpuMsSum = 0.0;
  double resGpuRefMsSum = 0.0;
  double resGpuClutRefMsSum = 0.0;
  double resGpuClutBatchMsSum = 0.0;
  double resGpuClutMsSum = 0.0;
  double resGpuProdMsSum = 0.0;
  std::array<double, 4> resReferenceGpuSum{};
  std::array<double, 3> resClutterRefGpuSum{};
  std::array<double, 9> resClutterBatchGpuSum{};
  std::array<double, 14> resProductGpuSum{};
  std::array<double, 26> resWorkerHostSum{};
  uint32_t resTimingCpis = 0;
  uint64_t mapImportBytesSum = 0;
  // Pipelined benchmark metrics (Item 7 + Benchmark Review #1-3)
  uint32_t inputCpis = 0;
  uint32_t epochWraps = 0;
  double initMs = 0.0;
  double steadyTotalMs = 0.0;
  double drainMs = 0.0;
  double cpiMedianMs = 0.0;
  double cpiP95Ms = 0.0;
  double cpiP99Ms = 0.0;
  double cpiMaxMs = 0.0;
  double cpiMeanMs = 0.0;
  double cadenceMedianMs = 0.0;
  double cadenceP95Ms = 0.0;
  double cadenceP99Ms = 0.0;
  double cadenceMaxMs = 0.0;
  uint32_t cadenceMisses = 0;
  double e2eMedianMs = 0.0;
  double e2eP95Ms = 0.0;
  double e2eP99Ms = 0.0;
  double e2eMaxMs = 0.0;
  uint32_t maxInFlightCpis = 0;
  uint32_t endInFlightCpis = 0;
  double deadlineMs = 500.0;
  uint32_t deadlineMisses = 0;
  double maxBacklogMs = 0.0;
  double endBacklogMs = 0.0;
  uint64_t rawUploadBytes = 0;
  bool pipelinedMode = true;
};

} // namespace

int main(int argc, char** argv)
{
  try {
    std::string iqPath;
    std::string replayJsonPath;
    std::string atscMode = "atsc_remodulation";
    std::string ecaRef = "default";
    std::string coherentPolicy = "causal_v2"; // causal_v2 | fixed_hyp_v1
    std::string laneFilter;
    uint32_t startCpi = 0;
    uint32_t maxCpis = 24;
    uint32_t soakCpis = 0;
    uint32_t workers = 4;
    bool slidingEca = true;
    bool blankSyncs = false;
    bool whitenCaf = false;
    double whitenReg = 0.05;
    bool sparseEcaCd = false;
    bool ofdmRef = false;
    std::string mccMode;
    bool sharedSource = false;
    bool gpuChannelizer = false;
    bool hostProducts = false;
    bool pipelined = true;
    std::string outJsonlPrefix;
    bool runGpu = true;
    bool runCpu = true;

    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      auto next = [&]() -> std::string {
        if (i + 1 >= argc) throw std::invalid_argument("Missing arg for " + arg);
        return argv[++i];
      };
      if (arg == "--iq") iqPath = next();
      else if (arg == "--replay-json") replayJsonPath = next();
      else if (arg == "--atsc-mode") atscMode = next();
      else if (arg == "--eca-ref") ecaRef = next();
      else if (arg == "--policy") coherentPolicy = next();
      else if (arg == "--lane") laneFilter = next();
      else if (arg == "--start-cpi") startCpi = uint32_t(std::stoul(next()));
      else if (arg == "--max-cpis") maxCpis = uint32_t(std::stoul(next()));
      else if (arg == "--soak-cpis") soakCpis = uint32_t(std::stoul(next()));
      else if (arg == "--workers") workers = uint32_t(std::stoul(next()));
      else if (arg == "--sliding-eca") slidingEca = (next() != "off");
      else if (arg == "--blank-syncs") blankSyncs = true;
      else if (arg == "--whiten") whitenCaf = true;
      else if (arg == "--whiten-reg") whitenReg = std::stod(next());
      else if (arg == "--sparse-eca-cd") sparseEcaCd = true;
      else if (arg == "--ofdm-ref") ofdmRef = true;
      else if (arg == "--mcc-mode") mccMode = next();
      else if (arg == "--shared-source") sharedSource = true;
      else if (arg == "--gpu-channelizer") gpuChannelizer = true;
      else if (arg == "--host-products") hostProducts = true;
      else if (arg == "--pipelined") pipelined = true;
      else if (arg == "--no-pipelined") pipelined = false;
      else if (arg == "--out-jsonl-prefix") outJsonlPrefix = next();
      else if (arg == "--gpu-only") { runGpu = true; runCpu = false; }
      else if (arg == "--cpu-only") { runGpu = false; runCpu = true; }
      else throw std::invalid_argument("Unknown arg: " + arg);
    }
    if (iqPath.empty() || replayJsonPath.empty()) {
      std::cerr << "Usage: gpuVsCpuParityCheck --iq <file> --replay-json <json>"
                << " [--atsc-mode atsc_remodulation|pilot_aided|raw] [--eca-ref default|remod|raw|auto]"
                << " [--policy causal_v2|fixed_hyp_v1]"
                << " [--lane <id>] [--sliding-eca on|off] [--start-cpi N] [--max-cpis N]\n";
      return 2;
    }
    if (ecaRef != "default" && ecaRef != "remod" && ecaRef != "raw" && ecaRef != "auto")
      throw std::invalid_argument("Invalid --eca-ref: " + ecaRef);

    rapidjson::Document rdoc;
    rdoc.Parse(readText(replayJsonPath).c_str());
    if (rdoc.HasParseError() || !rdoc.IsObject())
      throw std::runtime_error("Failed to parse replay JSON");

    const auto& cap = rdoc["capture"];
    const uint32_t fs = cap["sample_rate_hz"].GetUint();
    const uint64_t fc = cap["frequency_hz"].GetUint64();
    const uint32_t chCount = cap["channel_count"].GetUint();
    const uint32_t defaultRefCh = cap["reference_channel"].GetUint();
    std::vector<uint32_t> defaultSurvChs;
    for (const auto& c : cap["surveillance_channels"].GetArray())
      defaultSurvChs.push_back(c.GetUint());

    std::vector<double> captureGainDb;
    {
      std::ifstream acqIn(iqPath + ".acquisition.json");
      if (acqIn) {
        std::ostringstream ss; ss << acqIn.rdbuf();
        rapidjson::Document adoc; adoc.Parse(ss.str().c_str());
        if (!adoc.HasParseError() && adoc.IsObject() && adoc.HasMember("acquisition") &&
            adoc["acquisition"].IsObject() && adoc["acquisition"].HasMember("perChannelGainDb")) {
          for (const auto& g : adoc["acquisition"]["perChannelGainDb"].GetArray())
            if (g.IsNumber()) captureGainDb.push_back(g.GetDouble());
        }
      }
    }

    const auto& proc = rdoc["process"];
    const double cpiSeconds = proc["data"]["cpi"].GetDouble();
    const int32_t delayMin = proc["ambiguity"]["delayMin"].GetInt();
    const int32_t delayMax = proc["ambiguity"]["delayMax"].GetInt();
    const double dopplerMin = proc["ambiguity"]["dopplerMin"].GetDouble();
    const double dopplerMax = proc["ambiguity"]["dopplerMax"].GetDouble();
    const uint32_t delayRefRate = proc.HasMember("delay_reference_sample_rate_hz")
      ? proc["delay_reference_sample_rate_hz"].GetUint() : 2000000u;

    std::vector<iq::SignalDefinition> defs;
    const rapidjson::Value* miPtr = proc.HasMember("multi_illuminator")
      ? &proc["multi_illuminator"] : (rdoc.HasMember("multi_illuminator") ? &rdoc["multi_illuminator"] : nullptr);
    if (!miPtr || !miPtr->HasMember("illuminators"))
      throw std::runtime_error("Replay JSON lacks multi_illuminator definitions");
    for (const auto& ill : (*miPtr)["illuminators"].GetArray()) {
      if (ill.HasMember("enabled") && !ill["enabled"].GetBool()) continue;
      const std::string id = ill["id"].GetString();
      if (!laneFilter.empty()) {
        bool matched = false;
        std::stringstream lss(laneFilter);
        std::string tok;
        while (std::getline(lss, tok, ',')) {
          if (tok == id) { matched = true; break; }
        }
        if (!matched) continue;
      }
      iq::SignalDefinition d;
      d.id = id;
      d.standard = ill.HasMember("standard") ? ill["standard"].GetString() : "ATSC-1.0";
      d.frequencyHz = ill["frequency_hz"].GetUint64();
      d.outputRateHz = ill.HasMember("output_sample_rate_hz") ? ill["output_sample_rate_hz"].GetUint() : 6144000u;
      d.occupiedBandwidthHz = ill.HasMember("occupied_bandwidth_hz") ? uint32_t(ill["occupied_bandwidth_hz"].GetDouble()) : 5380000u;
      d.tapsPerPhase = ill.HasMember("filter_taps_per_phase") ? ill["filter_taps_per_phase"].GetUint() : 64u;
      if (ill.HasMember("transmitter") && ill["transmitter"].IsObject()) {
        const auto& tx = ill["transmitter"];
        if (tx.HasMember("latitude") && tx.HasMember("longitude")) {
          d.transmitterLocation = std::array<double, 3>{
            tx["latitude"].GetDouble(),
            tx["longitude"].GetDouble(),
            tx.HasMember("altitude") ? tx["altitude"].GetDouble() : 0.0
          };
        }
      } else if (ill.HasMember("location") && ill["location"].IsObject()) {
        const auto& loc = ill["location"];
        if (loc.HasMember("lat") && loc.HasMember("lon")) {
          d.transmitterLocation = std::array<double, 3>{
            loc["lat"].GetDouble(),
            loc["lon"].GetDouble(),
            loc.HasMember("alt") ? loc["alt"].GetDouble() : 0.0
          };
        }
      }
      d.automaticInputRoles = (chCount >= 2u);
      const bool atsc1 = (d.standard == "ATSC" || d.standard == "ATSC-1.0");
      d.atscReferenceMode = (atsc1 && d.outputRateHz >= 6000000u) ? atscMode : "raw";
      defs.push_back(std::move(d));
    }
    if (defs.empty()) throw std::runtime_error("No lanes matched");

    // Bounded streaming IQ source: reads exactly one CPI block at a time so
    // long continuous or multi-epoch soaks never blow host RAM. Also reads
    // CPI 0 once upfront for deterministic AutomaticInputRoles resolution.
    ReplayOptions ropts;
    ropts.format = "auto"; ropts.channels = chCount; ropts.sampleRate = fs; ropts.frequency = uint32_t(fc);
    const uint64_t cpiSamples = uint64_t(std::llround(double(fs) * cpiSeconds));
    const uint32_t targetCpis = soakCpis > 0 ? soakCpis : maxCpis;

    struct StreamingIqSource {
      std::string path;
      ReplayOptions opts;
      uint32_t chCount;
      uint64_t startCpi;
      uint64_t cpiSamples;
      bool usePrefetch = false;
      bool useLeasePrefetch = false;
      std::unique_ptr<FlexibleIqReader> reader;
      IqBlock pending;
      IqBlock chunk;

      // Bounded 1-CPI double-buffered background reader (<= 1 prefetched CPI in RAM)
      // so disk I/O does not add artificial inter-CPI stalls to steady-state cadence.
      std::mutex mu;
      std::condition_variable cvReady;
      std::condition_variable cvConsumed;
      std::thread worker;
      IqBlock prefetched;
      resident::SharedSource::RawSlotLease leaseBuf;
      bool leaseRequestPending = false;
      bool leaseResultReady = false;
      bool leaseResultOk = false;
      bool hasPrefetched = false;
      bool eofReached = false;
      bool stopWorker = false;
      std::exception_ptr workerError;

      StreamingIqSource(std::string p, ReplayOptions o, uint32_t ch, uint64_t sc, uint64_t cs,
                        bool prefetch = false, bool leasePrefetch = false,
                        std::unique_ptr<FlexibleIqReader> verified = {})
        : path(std::move(p)), opts(std::move(o)), chCount(ch), startCpi(sc), cpiSamples(cs),
          usePrefetch(prefetch), useLeasePrefetch(leasePrefetch), pending(ch) {
        reopen(std::move(verified));
      }
      ~StreamingIqSource() { stopPrefetch(); }
      void stopPrefetch() {
        if (worker.joinable()) {
          {
            std::lock_guard<std::mutex> lk(mu);
            stopWorker = true;
          }
          cvConsumed.notify_all();
          cvReady.notify_all();
          worker.join();
        }
        hasPrefetched = false;
        eofReached = false;
        stopWorker = false;
        workerError = nullptr;
        prefetched.clear();
        leaseBuf.release();
        leaseRequestPending = false;
        leaseResultReady = false;
        leaseResultOk = false;
      }
      bool readOneSync(IqBlock& out) {
        while (pending[0].size() < cpiSamples) {
          chunk.clear();
          if (!reader->read(chunk)) break;
          if (!chunk.empty() && chunk.size() == chCount && !chunk[0].empty()) {
            for (uint32_t c = 0; c < chCount; ++c)
              pending[c].insert(pending[c].end(), chunk[c].begin(), chunk[c].end());
          }
        }
        if (pending[0].size() < cpiSamples) return false;
        out.resize(chCount);
        for (uint32_t c = 0; c < chCount; ++c) {
          out[c].assign(pending[c].begin(), pending[c].begin() + std::ptrdiff_t(cpiSamples));
          pending[c].erase(pending[c].begin(), pending[c].begin() + std::ptrdiff_t(cpiSamples));
        }
        return true;
      }
      bool readOneIntoLease(resident::SharedSource::RawSlotLease& lease) {
        if (!lease.active() || lease.channels != chCount || lease.maxSamples != cpiSamples)
          throw std::invalid_argument("StreamingIqSource raw slot lease geometry mismatch");
        std::vector<std::complex<float>*> dst(chCount, nullptr);
        for (uint32_t c = 0; c < chCount; ++c) dst[c] = lease.channel(c);
        uint64_t written = 0;
        if (!pending[0].empty()) {
          const uint64_t take = std::min<uint64_t>(pending[0].size(), cpiSamples);
          for (uint32_t c = 0; c < chCount; ++c) {
            std::copy_n(pending[c].data(), take, dst[c]);
            if (take == pending[c].size()) pending[c].clear();
            else pending[c].erase(pending[c].begin(), pending[c].begin() + std::ptrdiff_t(take));
          }
          written = take;
        }
        while (written < cpiSamples) {
          chunk.clear();
          if (!reader->read(chunk)) break;
          if (!chunk.empty() && chunk.size() == chCount && !chunk[0].empty()) {
            const uint64_t chunkSamples = chunk[0].size();
            const uint64_t direct = std::min<uint64_t>(cpiSamples - written, chunkSamples);
            for (uint32_t c = 0; c < chCount; ++c) {
              std::copy_n(chunk[c].data(), direct, dst[c] + written);
              if (chunkSamples > direct) {
                pending[c].insert(pending[c].end(),
                  chunk[c].begin() + std::ptrdiff_t(direct), chunk[c].end());
              }
            }
            written += direct;
          }
        }
        return written == cpiSamples;
      }
      void reopen(std::unique_ptr<FlexibleIqReader> verified = {}) {
        stopPrefetch();
        for (auto& c : pending) c.clear();
        chunk.clear();
        if (verified) {
          // Keep the probe's verified file descriptor. Recheck identity and
          // replay options before rewinding, then start prefetch from scratch.
          verified->stdReader->validateReplayOptions(opts);
          verified->stdReader->rewind();
          reader = std::move(verified);
        } else {
          reader = std::make_unique<FlexibleIqReader>(path, opts);
        }
        if (startCpi > 0) reader->seek(startCpi * cpiSamples);
        if (usePrefetch) {
          worker = std::thread([this]() {
            try {
              for (;;) {
                IqBlock buf;
                const bool ok = readOneSync(buf);
                std::unique_lock<std::mutex> lk(mu);
                cvConsumed.wait(lk, [&]() { return stopWorker || !hasPrefetched; });
                if (stopWorker) return;
                if (!ok) {
                  eofReached = true;
                  cvReady.notify_all();
                  return;
                }
                prefetched = std::move(buf);
                hasPrefetched = true;
                cvReady.notify_all();
              }
            } catch (...) {
              std::lock_guard<std::mutex> lk(mu);
              workerError = std::current_exception();
              cvReady.notify_all();
            }
          });
        } else if (useLeasePrefetch) {
          worker = std::thread([this]() {
            for (;;) {
              resident::SharedSource::RawSlotLease job;
              {
                std::unique_lock<std::mutex> lk(mu);
                cvConsumed.wait(lk, [&]() { return stopWorker || leaseRequestPending; });
                if (stopWorker) return;
                job = std::move(leaseBuf);
                leaseRequestPending = false;
              }
              bool ok = false;
              std::exception_ptr err;
              try {
                ok = readOneIntoLease(job);
              } catch (...) {
                err = std::current_exception();
              }
              {
                std::lock_guard<std::mutex> lk(mu);
                leaseBuf = std::move(job);
                leaseResultOk = ok;
                workerError = err;
                leaseResultReady = true;
              }
              cvReady.notify_all();
            }
          });
        }
      }
      void startLeasePrefill(resident::SharedSource::RawSlotLease&& lease) {
        if (!useLeasePrefetch)
          throw std::logic_error("Lease prefill worker not enabled");
        {
          std::lock_guard<std::mutex> lk(mu);
          if (leaseRequestPending || leaseResultReady || leaseBuf.active())
            throw std::logic_error("Duplicate shared raw slot lease prefill");
          leaseBuf = std::move(lease);
          leaseRequestPending = true;
          leaseResultOk = false;
          workerError = nullptr;
        }
        cvConsumed.notify_one();
      }
      bool finishLeasePrefill(resident::SharedSource::RawSlotLease& out) {
        if (!useLeasePrefetch)
          throw std::logic_error("Lease prefill worker not enabled");
        std::unique_lock<std::mutex> lk(mu);
        cvReady.wait(lk, [&]() { return leaseResultReady || stopWorker; });
        std::exception_ptr err = workerError;
        workerError = nullptr;
        const bool ok = leaseResultOk;
        out = std::move(leaseBuf);
        leaseResultReady = false;
        leaseResultOk = false;
        lk.unlock();
        if (err) std::rethrow_exception(err);
        return ok;
      }
      bool nextCpi(IqBlock& out) {
        if (!usePrefetch) return readOneSync(out);
        std::unique_lock<std::mutex> lk(mu);
        cvReady.wait(lk, [&]() { return hasPrefetched || eofReached || workerError != nullptr; });
        if (workerError) std::rethrow_exception(workerError);
        if (!hasPrefetched) return false;
        out.swap(prefetched);
        hasPrefetched = false;
        lk.unlock();
        cvConsumed.notify_one();
        return true;
      }
    };

    // Only reuse the standard reader that verified the acquisition. Legacy
    // packed IQ, later backends and new epochs keep their independent opens.
    std::unique_ptr<FlexibleIqReader> verifiedProbe;
    // Resolve AutomaticInputRoles identically on CPI 0
    {
      StreamingIqSource probeSrc(iqPath, ropts, chCount, startCpi, cpiSamples);
      IqBlock firstBlock;
      if (!probeSrc.nextCpi(firstBlock)) throw std::runtime_error("No IQ blocks loaded");
      const auto sampleAt = [&](std::size_t ch, std::size_t idx) -> Complex {
        return Complex(firstBlock[ch][idx]);
      };
      const auto decisions = conditioning::selectAutomaticInputRolesWideband(
        fc, fs, chCount, cpiSamples, sampleAt, defs, defaultRefCh, 0.5, captureGainDb);
      for (const auto& dec : decisions) {
        for (auto& d : defs) {
          if (d.id != dec.illuminatorId) continue;
          if (dec.referenceChannel != defaultRefCh || dec.surveillanceChannels != defaultSurvChs) {
            d.hasInputRoles = true;
            d.referenceChannel = dec.referenceChannel;
            d.surveillanceChannels = dec.surveillanceChannels;
          }
          std::cout << "[Topology] lane=" << dec.illuminatorId << " ref=" << dec.referenceChannel
                    << " surv=[" << dec.surveillanceChannels.front() << "] margin_db="
                    << std::fixed << std::setprecision(2) << dec.marginDb
                    << " gain_norm=" << (dec.gainNormalized ? 1 : 0) << "\n";
        }
      }
      if (probeSrc.reader->stdReader) verifiedProbe = std::move(probeSrc.reader);
    }

    auto runBackend = [&](const std::string& accelMode) -> std::map<std::string, BackendSummary> {
      const auto t0 = std::chrono::steady_clock::now();
      std::unique_ptr<channelizer::IlluminatorChannelizerBank> chBank;
      std::unique_ptr<wideband_gpu::Backend> gpuChBank;
      std::shared_ptr<resident::SharedSource> shSource;
      std::vector<double> shGroupDelays;
      std::vector<uint32_t> shDecimations;
      pipeline::RadarConfig cfg;
      cfg.cpiSeconds = cpiSeconds;
      cfg.delayMin = delayMin; cfg.delayMax = delayMax;
      cfg.dopplerMin = int32_t(std::llround(dopplerMin));
      cfg.dopplerMax = int32_t(std::llround(dopplerMax));
      cfg.clutterFollowsAmbiguity = true;
      cfg.clutterDelayMin = delayMin; cfg.clutterDelayMax = delayMax;
      if (ecaRef == "raw") {
        cfg.atscRemodClutterReference = "raw";
        cfg.atscRemodClutterUseRaw = true;
      } else if (ecaRef == "auto") {
        cfg.atscRemodClutterReference = "auto";
        cfg.atscRemodClutterUseRaw = false;
      } else {
        cfg.atscRemodClutterReference = "remod";
        cfg.atscRemodClutterUseRaw = false;
      }
      cfg.atscRemodBlankSyncs = blankSyncs;
      cfg.atscRemodWhiten = whitenCaf;
      cfg.atscRemodWhiteningReg = whitenReg;
      if (ofdmRef) {
        cfg.ofdmReference.enabled = true;
      }
      if (sparseEcaCd) {
        cfg.sparseEcaCd.enabled = true;
        cfg.sparseEcaCd.minLag = 9;
        cfg.sparseEcaCd.maxLag = 400;
        cfg.sparseEcaCd.maxLags = 16;
        cfg.sparseEcaCd.dopplerHalfSpanBins = 2;
        cfg.sparseEcaCd.diagonalLoading = 1e-3;
        cfg.sparseEcaCd.minRidgeToMedianRatio = 4.0;
      }
      if (!mccMode.empty()) {
        cfg.multiChannelCoherent.enabled = true;
        cfg.multiChannelCoherent.feedTracker = true;
        cfg.multiChannelCoherent.causalContinuationHybrid = true;
        cfg.multiChannelCoherent.hybridSegmentMode = mccMode;
        cfg.multiChannelCoherent.censorDegradedCpis = true;
        cfg.multiChannelCoherent.allowSparseGaps = true;
        cfg.multiChannelCoherent.priorDepth = 8;
        if (mccMode == "mi_xcoh_4x2_chirp") {
          cfg.multiChannelCoherent.crossLaneCoherent = true;
          cfg.multiChannelCoherent.crossLanePhaseSteps = 4;
          cfg.multiChannelCoherent.integrationDepth = 8;
          cfg.multiChannelCoherent.crossTower3dCueing = true;
          cfg.multiChannelCoherent.colocatedCueing = true;
          cfg.advanced.trackerGpuCapacityConfigured = true;
          if (rdoc.HasMember("location") && rdoc["location"].IsObject() &&
              rdoc["location"].HasMember("rx") && rdoc["location"]["rx"].IsObject()) {
            const auto& rx = rdoc["location"]["rx"];
            if (rx.HasMember("latitude") && rx["latitude"].IsNumber() &&
                rx.HasMember("longitude") && rx["longitude"].IsNumber() &&
                rx.HasMember("altitude") && rx["altitude"].IsNumber()) {
              cfg.manifoldIdentity.receiverLocation = {
                rx["latitude"].GetDouble(), rx["longitude"].GetDouble(), rx["altitude"].GetDouble()};
            }
          }
        }
      }
      cfg.delayReferenceRateHz = delayRefRate;
      if (slidingEca) {
        cfg.slidingEca.enabled = true;
        cfg.slidingEca.minLag = -4; cfg.slidingEca.maxLag = 4;
        cfg.slidingEca.windowMs = 25.0; cfg.slidingEca.stepMs = 2.5;
        cfg.slidingEca.diagonalLoading = 0.001;
      }
      cfg.pfa = 1e-5;
      cfg.guardCells = 2; cfg.trainingCells = 12;
      cfg.minimumDelay = 5; cfg.minimumDopplerHz = 15.0; cfg.centroidRadius = 6;
      cfg.trackerM = 4; cfg.trackerN = 25; cfg.trackerDelete = 10;
      cfg.trackerMaximumAcceleration = 24.0; cfg.trackerMinimumSnrDb = 7.0;
      for (const auto& d : defs) {
        if (d.id == "WPCB-RF28") cfg.trackerMinimumSnrDbByIlluminator.emplace(d.id, 6.0);
        else if (d.id == "WOSC-RF26" || d.id == "WWAT-RF29")
          cfg.trackerMinimumSnrDbByIlluminator.emplace(d.id, 5.0);
      }
      cfg.trackerNormalizedInnovationGate = true;
      cfg.trackerRecovery.stationaryClutter = true;
      cfg.trackerRecovery.persistenceCpis = 12;
      cfg.trackerRecovery.maximumDopplerHz = 0.0;
      cfg.trackerDopplerRidge.enabled = true;
      cfg.trackerDopplerRidge.persistenceCpis = 12;
      cfg.trackerDopplerRidge.toleranceHz = 3.0;
      cfg.trackerDopplerRidge.minimumDelaySeparationKm = 1.5;
      cfg.referenceChannel = defaultRefCh;
      cfg.surveillanceChannels = defaultSurvChs;
      cfg.accelerationMode = accelMode;
      if (accelMode == "gpu-resident") {
        cfg.accelerationDevice = selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
        std::cout << "[GPU] Resolved resident device: " << cfg.accelerationDevice << "\n";
      }
      cfg.workers = workers;
      cfg.laneWorkers = std::min<uint32_t>(workers, uint32_t(defs.size()));
      cfg.offlineReplay = true;
      cfg.liveCanonicalResidentEligible = (accelMode == "gpu-resident" && mccMode.empty() && !hostProducts);
      if (accelMode == "gpu-resident" && !hostProducts && mccMode.empty()) {
        cfg.residentProductTemplate.emplace();
        cfg.residentProductTemplate->tracker.capacity = 256u;
      }
      cfg.stages.clutter = true;
      cfg.stages.detection = true;
      cfg.stages.tracking = true;
      cfg.advanced.trackBeforeDetect = true;
      cfg.advanced.detectorIntegrationCpis = 8u;
      cfg.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(1u, 2u, true);
      cfg.advanced.coherentIntegration.enabled = true;
      cfg.advanced.coherentIntegration.policy = (coherentPolicy == "fixed_hyp_v1")
        ? detection::CoherentResearchPolicy::fixedHypothesisPublicationV1
        : detection::CoherentResearchPolicy::causalContinuationV2;
      cfg.advanced.coherentIntegration.minimumCoherence = 0.0;
      cfg.advanced.coherentIntegration.minimumPilotCoherence = 0.25;

      const auto tInit0 = std::chrono::steady_clock::now();
      const bool useShared = sharedSource && accelMode == "gpu-resident";
      const bool useGpuCh = gpuChannelizer && !useShared;
      if (useShared || useGpuCh) {
        wideband_gpu::Config gcfg;
        gcfg.inputRateHz = fs;
        gcfg.channels = chCount;
        gcfg.maxInputSamples = uint32_t(cpiSamples);
        for (const auto& d : defs) {
          auto taps = wideband_gpu::designFilter(fs, d.outputRateHz, d.occupiedBandwidthHz, d.tapsPerPhase);
          shGroupDelays.push_back((taps.size() - 1) / 2.0);
          shDecimations.push_back(fs / d.outputRateHz);
          gcfg.lanes.push_back({d.frequencyHz, fs / d.outputRateHz,
            double(int64_t(d.frequencyHz) - int64_t(fc)), std::move(taps)});
        }
        GpuProcessOptions opts;
        opts.offlineTransportTrace = true;
        opts.startupMs = 60000u;
        opts.frameMs = 30000u;
        const std::string gpuDev = (cfg.accelerationDevice != "auto" && !cfg.accelerationDevice.empty())
          ? cfg.accelerationDevice
          : selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
        if (useShared) {
          opts.allocationLimitBytes = cfg.residentMemoryMaximumBytes;
          shSource = resident::createSharedSource(gcfg, gpuDev, opts);
          cfg.sharedCaptureSource = shSource;
          std::cout << "[GPU] Using SharedSource zero-spill wideband ingress for " << defs.size()
                    << " lanes (mcc=" << (mccMode.empty() ? "off" : mccMode) << ")\n";
        } else {
          gpuChBank = wideband_gpu::createLeasedProcess(gcfg, gpuDev, opts);
          std::cout << "[GPU] Using Vulkan wideband channelizer (" << gpuChBank->deviceName()
                    << ") for " << defs.size() << " lanes\n";
        }
      } else {
        chBank = std::make_unique<channelizer::IlluminatorChannelizerBank>(fc, fs, chCount, defs);
      }

      std::ofstream jsonlOut, timingOut;
      if (!outJsonlPrefix.empty()) {
        jsonlOut.open(outJsonlPrefix + "_" + accelMode + ".jsonl");
        timingOut.open(outJsonlPrefix + "_" + accelMode + ".timing.csv");
        if (!jsonlOut || !timingOut) throw std::runtime_error("Cannot open replay outputs");
        timingOut << "epoch,submitted,first_sample,channelizer_ms,bank_ms,total_ms,completed_first,completed_last,returned_lanes,event,completions,interval_ms\n";
      }

      auto bank = std::make_unique<pipeline::RadarBank>(fs, chCount, defs, cfg);
      if (accelMode == "gpu-resident") bank->prepareStartup();
      const double initMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tInit0).count();
      std::map<std::string, BackendSummary> summaries;
      double totalChanMs = 0.0;
      double totalBankMs = 0.0;
      double totalMccMs = 0.0;
      uint64_t totalRawUploadBytes = 0;
      const double deadlineMs = cpiSeconds * 1000.0;
      std::vector<double> perCpiMs;
      std::vector<double> cadenceMs;
      std::vector<double> e2eLatencyMs;
      perCpiMs.reserve(targetCpis);
      cadenceMs.reserve(targetCpis);
      e2eLatencyMs.reserve(targetCpis);
      double backlogMs = 0.0;
      double maxBacklogMs = 0.0;
      uint32_t deadlineMisses = 0;
      uint32_t cadenceMisses = 0;
      uint32_t maxInFlight = 0;
      uint32_t submittedCount = 0;
      uint32_t epochWraps = 0;
      uint64_t currentEpoch = 1u;
      uint64_t globalPubSeq = 0;
      uint64_t epochLocalIdx = 0;
      std::map<uint64_t, std::chrono::steady_clock::time_point> submitTimes;
      std::map<uint64_t, uint32_t> completedLanesByPub;
      bool haveLastCompletion = false;
      std::chrono::steady_clock::time_point lastCompletionTime{};
      uint64_t lastCompletionEpoch = 0;

      // Associate the cadence calculation with the exact publications completed
      // by each call. The first publication of an epoch has no prior interval.
      std::vector<std::pair<uint64_t, double>> completed;
      auto writeTiming = [&](const char* event, uint64_t submitted, uint64_t first,
          double channelizerMs, double bankMs, double totalMs,
          const std::vector<pipeline::RadarFrame>& frames) {
        if (!timingOut.is_open()) return;
        timingOut << currentEpoch << ',';
        if (submitted) timingOut << submitted << ',' << first;
        else timingOut << ',';
        timingOut << ',' << channelizerMs << ',' << bankMs << ',' << totalMs
                  << ',' << (frames.empty() ? 0 : frames.front().publicationSequence)
                  << ',' << (frames.empty() ? 0 : frames.back().publicationSequence)
                  << ',' << frames.size() << ',' << event << ',';
        for (std::size_t i = 0; i < completed.size(); ++i) {
          if (i) timingOut << '|';
          timingOut << completed[i].first;
        }
        timingOut << ',';
        for (std::size_t i = 0; i < completed.size(); ++i) {
          if (i) timingOut << '|';
          if (completed[i].second >= 0) timingOut << completed[i].second;
        }
        timingOut << '\n';
      };
      auto ingestFrames = [&](const std::vector<pipeline::RadarFrame>& frames, uint64_t epochTag) {
        const auto emitNow = std::chrono::steady_clock::now();
        completed.clear();
        for (const auto& fr : frames) {
          auto& s = summaries[fr.illuminatorId];
          s.requestedBackend = accelMode;
          s.laneId = fr.illuminatorId;
          s.cpis++;
          s.slidingEcaMsSum += fr.inputProcessing.slidingEcaMs;
          s.pilotProjMsSum += fr.inputProcessing.pilotProjectionMs;
          s.clutterCpuMsSum += fr.inputProcessing.referenceClutter.clutterMs;
          s.ambiguityCpuMsSum += fr.inputProcessing.referenceClutter.referenceMs;
          s.productMsSum += fr.inputProcessing.productStagesMs;
          if (fr.inputProcessing.resident.available) {
            const auto& rt = fr.inputProcessing.resident;
            s.resTimingCpis++;
            s.resRefReadyMsSum += rt.referenceReadyMs;
            s.resPilotMsSum += rt.pilotMs;
            s.resPreparedWaitMsSum += rt.preparedWaitMs;
            s.resMapImportMsSum += rt.mapImportMs;
            s.resCommitMsSum += rt.commitMs;
            s.resEnvelopeMsSum += rt.workerEnvelopeMs;
            s.resUnaccountedMsSum += rt.workerUnaccountedMs;
            s.resPackGpuMsSum += rt.packGpuMs;
            s.resSubtractPackGpuMsSum += rt.subtractPackGpuMs;
            s.mapImportBytesSum += rt.mapImportBytes;
            double refG = 0.0, clutRefG = 0.0, clutBatchG = 0.0, prodG = 0.0;
            for (size_t i = 0; i < rt.referenceGpuMs.size(); ++i) {
              if (rt.referenceGpuMs[i] > 0.0) {
                refG += rt.referenceGpuMs[i];
                s.resReferenceGpuSum[i] += rt.referenceGpuMs[i];
              }
            }
            for (size_t i = 0; i < rt.clutterReferenceGpuMs.size(); ++i) {
              if (rt.clutterReferenceGpuMs[i] > 0.0) {
                clutRefG += rt.clutterReferenceGpuMs[i];
                s.resClutterRefGpuSum[i] += rt.clutterReferenceGpuMs[i];
              }
            }
            for (size_t i = 0; i < rt.clutterBatchGpuMs.size(); ++i) {
              if (rt.clutterBatchGpuMs[i] > 0.0) {
                clutBatchG += rt.clutterBatchGpuMs[i];
                s.resClutterBatchGpuSum[i] += rt.clutterBatchGpuMs[i];
              }
            }
            for (size_t i = 0; i < rt.productGpuMs.size(); ++i) {
              if (rt.productGpuMs[i] > 0.0) {
                prodG += rt.productGpuMs[i];
                s.resProductGpuSum[i] += rt.productGpuMs[i];
              }
            }
            for (size_t i = 0; i < rt.workerHostMs.size(); ++i) {
              s.resWorkerHostSum[i] += rt.workerHostMs[i];
            }
            s.resGpuRefMsSum += refG;
            s.resGpuClutRefMsSum += clutRefG;
            s.resGpuClutBatchMsSum += clutBatchG;
            s.resGpuClutMsSum += clutRefG + clutBatchG;
            s.resGpuProdMsSum += prodG;
          }
          s.atscRequested = fr.atscReferenceRequested;
          s.atscEffective[fr.atscReferenceEffective]++;
          s.atscReasons[fr.atscReferenceReason]++;
          if (!fr.referenceChannelIds.empty()) s.refChannel = fr.referenceChannelIds.front();
          if (!fr.channelIds.empty()) s.survChannel = fr.channelIds.front();
          if (!fr.acceleration.gpuExecutionBackend.empty()) s.executedFrontend = fr.acceleration.gpuExecutionBackend;
          else if (s.executedFrontend.empty()) s.executedFrontend = fr.acceleration.active;
          if (fr.clutterGpuExecuted) s.clutterGpuCpis++;
          if (fr.ambiguityGpuExecuted) s.ambiguityGpuCpis++;
          if (fr.residentTemporalExecuted) s.residentTemporalCpis++;
          if (fr.slidingEcaMetrics && fr.slidingEcaMetrics->applied) {
            s.slidingEcaCpis++;
            s.slidingEcaSumDb += fr.slidingEcaMetrics->reductionDb;
          }
          if (fr.clutterMetrics.available) {
            s.clutterCpis++;
            s.clutterCcrSumDb += fr.clutterMetrics.ccrDb;
          }
          if (fr.atscRemodClutterGuardUsedRaw) s.guardRawCpis++;
          if (fr.atscRemodClutterDeltaCcrDb.has_value()) {
            s.guardDeltaCcrCpis++;
            s.guardDeltaCcrSumDb += *fr.atscRemodClutterDeltaCcrDb;
          }
          uint32_t frameDets = 0;
          uint32_t frameFresh = 0;
          uint32_t frameCoast = 0;
          uint32_t frameCohResets = 0;
          uint32_t frameCohCancels = 0;
          if (fr.residentProducts && fr.residentProducts->fixedPublication) {
            if (!fr.residentProducts->detections.empty()) {
              rapidjson::Document ddoc;
              ddoc.Parse(fr.residentProducts->detections.c_str());
              if (!ddoc.HasParseError() && ddoc.IsObject() && ddoc.HasMember("delay") && ddoc["delay"].IsArray()) {
                frameDets = uint32_t(ddoc["delay"].Size());
                s.totalDets += frameDets;
              }
            }
            if (!fr.residentProducts->tracks.empty()) {
              rapidjson::Document tdoc;
              tdoc.Parse(fr.residentProducts->tracks.c_str());
              if (!tdoc.HasParseError() && tdoc.IsObject() && tdoc.HasMember("data") && tdoc["data"].IsArray()) {
                for (const auto& tr : tdoc["data"].GetArray()) {
                  if (!tr.IsObject() || !tr.HasMember("state") || !tr["state"].IsString()) continue;
                  const std::string st = tr["state"].GetString();
                  if (st == "ACTIVE") {
                    s.activeTrackCpis++;
                    if (tr.HasMember("measured") && tr["measured"].IsBool() && tr["measured"].GetBool()) {
                      s.freshTrackCpis++;
                      frameFresh++;
                    }
                  } else if (st == "COASTING") {
                    s.coastTrackCpis++;
                    frameCoast++;
                  }
                }
              }
            }
          } else {
            if (fr.detections) {
              frameDets = uint32_t(fr.detections->get_delay().size());
              s.totalDets += frameDets;
            }
            if (fr.tracks) {
              for (uint64_t ti = 0; ti < fr.tracks->get_n(); ++ti) {
                const auto st = fr.tracks->get_state(ti);
                if (st == "ACTIVE") {
                  s.activeTrackCpis++;
                  if (fr.tracks->get_current_source(ti) == Track::Source::detector) {
                    s.freshTrackCpis++;
                    frameFresh++;
                  }
                } else if (st == "COASTING") {
                  s.coastTrackCpis++;
                  frameCoast++;
                }
              }
            }
          }
          if (fr.detectorIntegration) {
            if (fr.detectorIntegration->historyReset) s.historyResets++;
            if (fr.detectorIntegration->coherent) {
              const auto& cm = *fr.detectorIntegration->coherent;
              if (cm.coherentHistoryReset) {
                s.cohResets++;
                frameCohResets++;
                s.cohResetReasons[cm.coherentResetReason ? cm.coherentResetReason : "unknown"]++;
              }
              s.cohCancels += uint32_t(cm.causalCancelled);
              frameCohCancels += uint32_t(cm.causalCancelled);
            }
          }
          // Track actual per-CPI multi-lane output completion cadence & e2e latency
          if (fr.publicationSequence > 0) {
            const uint32_t doneLanes = ++completedLanesByPub[fr.publicationSequence];
            if (doneLanes == defs.size()) {
              auto it = submitTimes.find(fr.publicationSequence);
              if (it != submitTimes.end()) {
                e2eLatencyMs.push_back(std::chrono::duration<double, std::milli>(emitNow - it->second).count());
                submitTimes.erase(it);
              }
              double intervalMs = -1.0;
              if (haveLastCompletion && lastCompletionEpoch == epochTag) {
                const double cad = std::chrono::duration<double, std::milli>(emitNow - lastCompletionTime).count();
                intervalMs = cad;
                cadenceMs.push_back(cad);
                if (cad > deadlineMs) ++cadenceMisses;
              }
              if (timingOut.is_open()) completed.emplace_back(fr.publicationSequence, intervalMs);
              haveLastCompletion = true;
              lastCompletionTime = emitNow;
              lastCompletionEpoch = epochTag;
              completedLanesByPub.erase(fr.publicationSequence);
            }
          }
          if (jsonlOut.is_open()) {
            jsonlOut << std::fixed << std::setprecision(6)
                     << "{\"lane\":\"" << fr.illuminatorId << "\""
                     << ",\"epoch\":" << epochTag
                     << ",\"pub\":" << fr.publicationSequence
                     << ",\"first\":" << fr.firstInputSample
                     << ",\"dets_count\":" << frameDets
                     << ",\"fresh\":" << frameFresh
                     << ",\"coast\":" << frameCoast
                     << ",\"ccr_db\":" << (fr.clutterMetrics.available ? fr.clutterMetrics.ccrDb : 0.0)
                     << ",\"seca_db\":" << ((fr.slidingEcaMetrics && fr.slidingEcaMetrics->applied) ? fr.slidingEcaMetrics->reductionDb : 0.0)
                     << ",\"atsc\":\"" << fr.atscReferenceEffective << "\""
                     << ",\"coh_resets\":" << frameCohResets
                     << ",\"coh_cancels\":" << frameCohCancels
                     << ",\"dets\":[";
            const auto writeEvidence = [&](const Detection::Evidence& ev) {
              jsonlOut << ",\"ev\":{\"e\":" << ev.epoch << ",\"n\":" << ev.newestSequence
                       << ",\"dp\":" << unsigned(ev.depth) << ",\"b\":" << unsigned(ev.bank) << ",\"sq\":[";
              for (uint32_t si = 0; si < ev.depth && si < ev.sequences.size(); ++si) {
                if (si) jsonlOut << ",";
                jsonlOut << ev.sequences[si];
              }
              jsonlOut << "]}";
            };
            if (fr.detections && !(fr.residentProducts && fr.residentProducts->fixedPublication)) {
              const auto& dly = fr.detections->get_delay();
              const auto& dop = fr.detections->get_doppler();
              const auto& snr = fr.detections->get_snr();
              const auto& evs = fr.detections->get_evidence();
              for (size_t di = 0; di < dly.size(); ++di) {
                if (di) jsonlOut << ",";
                jsonlOut << "{\"d\":" << dly[di] << ",\"f\":" << dop[di] << ",\"s\":" << snr[di];
                if (di < evs.size()) {
                  writeEvidence(evs[di]);
                }
                jsonlOut << "}";
              }
            }
            jsonlOut << "],\"tracks\":[";
            if (fr.tracks && !(fr.residentProducts && fr.residentProducts->fixedPublication)) {
              for (uint64_t ti = 0; ti < fr.tracks->get_n(); ++ti) {
                if (ti) jsonlOut << ",";
                auto cur = fr.tracks->get_current(ti);
                const double td = cur.get_nDetections() ? cur.get_delay().front() : 0.0;
                const double tf = cur.get_nDetections() ? cur.get_doppler().front() : 0.0;
                const char* src = (fr.tracks->get_current_source(ti) == Track::Source::detector)
                  ? "detector" : "coast";
                jsonlOut << "{\"id\":\"" << fr.tracks->get_id(ti) << "\""
                         << ",\"st\":\"" << fr.tracks->get_state(ti) << "\""
                         << ",\"src\":\"" << src << "\""
                         << ",\"d\":" << td
                         << ",\"f\":" << tf
                         << ",\"acc\":" << fr.tracks->get_acceleration(ti)
                         << ",\"acc_est\":" << (fr.tracks->get_acceleration_estimated(ti) ? 1 : 0)
                         << ",\"n_assoc\":" << fr.tracks->get_nAssociated(ti);
                // A coherent continuation may have no ordinary detector row.
                // Preserve its actual source support in the same publication.
                if (fr.tracks->get_current_source(ti) == Track::Source::detector &&
                    cur.get_evidence().size() == 1)
                  writeEvidence(cur.get_evidence().front());
                jsonlOut << "}";
              }
            }
            jsonlOut << "]}\n";
          }
        }
      };

      const bool useSharedLease = shSource && resident::sharedInputLeaseEnabled();
      StreamingIqSource iqSource(iqPath, ropts, chCount, startCpi, cpiSamples,
                                 !useSharedLease, useSharedLease, std::move(verifiedProbe));
      IqBlock curBlock;
      resident::SharedSource::RawSlotLease curLease;
      bool leasePrefillInFlight = false;
      if (useSharedLease && targetCpis > 0) {
        iqSource.startLeasePrefill(shSource->acquireRawSlot(uint32_t(cpiSamples), chCount));
        leasePrefillInFlight = true;
      }
      double totalDrainMs = 0.0;
      auto drainAndReport = [&](const char* event) {
        const auto begin = std::chrono::steady_clock::now();
        const auto frames = bank->drain();
        const auto returned = std::chrono::steady_clock::now();
        totalMccMs += bank->lastMccMs();
        ingestFrames(frames, currentEpoch);
        const double elapsed = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - begin).count();
        totalDrainMs += elapsed;
        writeTiming(event, 0, 0, 0.0,
          std::chrono::duration<double, std::milli>(returned - begin).count(), elapsed, frames);
      };
      const auto tSteady0 = std::chrono::steady_clock::now();
      while (submittedCount < targetCpis) {
        bool gotCpi = false;
        if (useSharedLease) {
          if (leasePrefillInFlight) {
            gotCpi = iqSource.finishLeasePrefill(curLease);
            leasePrefillInFlight = false;
          } else {
            curLease = shSource->acquireRawSlot(uint32_t(cpiSamples), chCount);
            gotCpi = iqSource.readOneIntoLease(curLease);
          }
        } else {
          gotCpi = iqSource.nextCpi(curBlock);
        }
        if (!gotCpi) {
          if (useSharedLease) curLease.release();
          if (soakCpis == 0) break; // finite single-pass mode ended at EOF
          if (submittedCount == 0) throw std::runtime_error("Recording has zero complete CPIs");
          // Explicit recording boundary handling for persistent-process soak:
          // drain all in-flight CPIs, reset temporal/ECA/MCC/ingress state, and
          // advance captureEpoch so zero false temporal continuity crosses wrap.
          drainAndReport("wrap_drain");
          bank->reset();
          if (shSource) shSource->reset();
          if (gpuChBank) gpuChBank->reset();
          if (chBank) chBank->reset();
          ++currentEpoch;
          ++epochWraps;
          epochLocalIdx = 0;
          haveLastCompletion = false;
          iqSource.reopen();
          if (useSharedLease) {
            curLease = shSource->acquireRawSlot(uint32_t(cpiSamples), chCount);
            if (!iqSource.readOneIntoLease(curLease)) {
              curLease.release();
              throw std::runtime_error("Failed to reopen recording for next soak epoch");
            }
          } else {
            if (!iqSource.nextCpi(curBlock))
              throw std::runtime_error("Failed to reopen recording for next soak epoch");
          }
        }
        const auto tIter0 = std::chrono::steady_clock::now();
        const uint64_t firstSample = (uint64_t(startCpi) + epochLocalIdx) * cpiSamples;
        const uint64_t pubSeq = ++globalPubSeq;
        submitTimes[pubSeq] = tIter0;
        const auto tCh0 = std::chrono::steady_clock::now();
        std::vector<iq::SignalBlock> sigBlocks;
        if (shSource) {
          totalRawUploadBytes += uint64_t(cpiSamples) * chCount * 8u;
          wideband_gpu::Dispatch dispatch;
          if (useSharedLease) {
            dispatch = shSource->commitRawSlot(std::move(curLease), firstSample, currentEpoch);
          } else {
            wideband_gpu::Backend::InputView raw;
            raw.samples = uint32_t(cpiSamples);
            for (uint32_t c = 0; c < chCount; ++c) raw.channels.push_back(curBlock[c].data());
            dispatch = shSource->pushRaw(raw, firstSample, currentEpoch);
          }
          for (size_t li = 0; li < dispatch.lanes.size(); ++li) {
            const auto& lane = dispatch.lanes[li];
            iq::CoherentSamples cs;
            cs.firstInputSample = firstSample + lane.firstRemainder;
            cs.hasFirstInputSample = lane.outputSamples > 0;
            cs.inputSamplesPerOutput = lane.decimation;
            cs.groupDelayInputSamples = shGroupDelays[li];
            cs.deviceRange = iq::CoherentSamples::DeviceRange{
              shSource, currentEpoch, firstSample, uint32_t(li), chCount, lane.outputSamples};
            sigBlocks.push_back({defs[li].id, defs[li].frequencyHz, std::move(cs), defs[li].frontendPlan});
          }
        } else if (gpuChBank) {
          totalRawUploadBytes += uint64_t(cpiSamples) * chCount * 8u;
          auto* leased = dynamic_cast<wideband_gpu::LeasedOutputBackend*>(gpuChBank.get());
          if (gpuChBank->supportsSplitFrame() && leased && leased->supportsLeasedOutput()) {
            gpuChBank->begin(curBlock, firstSample);
            auto gpuLanes = leased->finishLeasedFrame();
            sigBlocks.reserve(gpuLanes.size());
            for (size_t li = 0; li < gpuLanes.size(); ++li) {
              iq::CoherentSamples cs;
              cs.borrowed = std::move(gpuLanes[li].samples);
              cs.firstInputSample = gpuLanes[li].firstInputSample;
              cs.hasFirstInputSample = gpuLanes[li].hasFirstInputSample;
              cs.inputSamplesPerOutput = gpuLanes[li].inputSamplesPerOutput;
              cs.groupDelayInputSamples = shGroupDelays[li];
              sigBlocks.push_back({defs[li].id, gpuLanes[li].frequencyHz, std::move(cs), defs[li].frontendPlan});
            }
          } else {
            auto gpuLanes = gpuChBank->process(curBlock, firstSample);
            sigBlocks.reserve(gpuLanes.size());
            for (size_t li = 0; li < gpuLanes.size(); ++li) {
              iq::CoherentSamples cs;
              cs.channels = std::move(gpuLanes[li].channels);
              cs.firstInputSample = gpuLanes[li].firstInputSample;
              cs.hasFirstInputSample = gpuLanes[li].hasFirstInputSample;
              cs.inputSamplesPerOutput = gpuLanes[li].inputSamplesPerOutput;
              cs.groupDelayInputSamples = shGroupDelays[li];
              sigBlocks.push_back({defs[li].id, gpuLanes[li].frequencyHz, std::move(cs), defs[li].frontendPlan});
            }
          }
        } else {
          sigBlocks = chBank->process(curBlock, firstSample);
        }
        const auto tCh1 = std::chrono::steady_clock::now();
        totalChanMs += std::chrono::duration<double, std::milli>(tCh1 - tCh0).count();
        // Post-ACK prefill overlap: commitRawSlot has already received the worker
        // ACK for this CPI, so start decoding the next CPI straight into the mapped
        // IPC planes in parallel with bank->processPipelined().
        if (useSharedLease && (submittedCount + 1u) < targetCpis) {
          iqSource.startLeasePrefill(shSource->acquireRawSlot(uint32_t(cpiSamples), chCount));
          leasePrefillInFlight = true;
        }
        pipeline::LiveTemporalIdentity live;
        live.captureEpoch = currentEpoch;
        live.timestampMs = 1000000ULL + (uint64_t(startCpi) + uint64_t(submittedCount)) * uint64_t(std::llround(cpiSeconds * 1000.0));
        live.samplePositionAvailable = true;
        live.publicationSequence = pubSeq;
        live.captureSamples = std::array<uint64_t, 2>{firstSample, firstSample + cpiSamples};
        const auto tBk0 = std::chrono::steady_clock::now();
        const auto frames = pipelined
          ? bank->processPipelined(std::move(sigBlocks), live)
          : bank->process(std::move(sigBlocks), live);
        const auto tBk1 = std::chrono::steady_clock::now();
        totalBankMs += std::chrono::duration<double, std::milli>(tBk1 - tBk0).count();
        totalMccMs += bank->lastMccMs();
        ingestFrames(frames, currentEpoch);
        const double iterMs = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - tIter0).count();
        writeTiming("submit", pubSeq, firstSample,
          std::chrono::duration<double, std::milli>(tCh1 - tCh0).count(),
          std::chrono::duration<double, std::milli>(tBk1 - tBk0).count(), iterMs, frames);
        perCpiMs.push_back(iterMs);
        if (iterMs > deadlineMs) ++deadlineMisses;
        backlogMs = std::max(0.0, backlogMs + (iterMs - deadlineMs));
        maxBacklogMs = std::max(maxBacklogMs, backlogMs);
        maxInFlight = std::max<uint32_t>(maxInFlight, uint32_t(submitTimes.size()));
        ++submittedCount;
        ++epochLocalIdx;
      }
      const double steadyTotalMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tSteady0).count();
      drainAndReport("final_drain");
      if (timingOut.is_open() && (!timingOut.flush() || !jsonlOut.flush()))
        throw std::runtime_error("Incomplete replay output");
      const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

      auto pct = [](std::vector<double> v, double q) -> double {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        const double pos = std::clamp(q, 0.0, 1.0) * double(v.size() - 1u);
        const size_t lo = size_t(std::floor(pos)), hi = size_t(std::ceil(pos));
        return v[lo] + (v[hi] - v[lo]) * (pos - double(lo));
      };
      const double cpiMed = pct(perCpiMs, 0.50);
      const double cpiP95 = pct(perCpiMs, 0.95);
      const double cpiP99 = pct(perCpiMs, 0.99);
      const double cpiMax = perCpiMs.empty() ? 0.0 : *std::max_element(perCpiMs.begin(), perCpiMs.end());
      const double cpiMean = perCpiMs.empty() ? 0.0 : (steadyTotalMs / double(perCpiMs.size()));
      const double cadMed = pct(cadenceMs, 0.50);
      const double cadP95 = pct(cadenceMs, 0.95);
      const double cadP99 = pct(cadenceMs, 0.99);
      const double cadMax = cadenceMs.empty() ? 0.0 : *std::max_element(cadenceMs.begin(), cadenceMs.end());
      const double e2eMed = pct(e2eLatencyMs, 0.50);
      const double e2eP95 = pct(e2eLatencyMs, 0.95);
      const double e2eP99 = pct(e2eLatencyMs, 0.99);
      const double e2eMax = e2eLatencyMs.empty() ? 0.0 : *std::max_element(e2eLatencyMs.begin(), e2eLatencyMs.end());

      for (auto& [k, s] : summaries) {
        s.elapsedSec = sec;
        s.inputCpis = submittedCount;
        s.epochWraps = epochWraps;
        s.initMs = initMs;
        s.steadyTotalMs = steadyTotalMs;
        s.drainMs = totalDrainMs;
        s.cpiMedianMs = cpiMed;
        s.cpiP95Ms = cpiP95;
        s.cpiP99Ms = cpiP99;
        s.cpiMaxMs = cpiMax;
        s.cpiMeanMs = cpiMean;
        s.cadenceMedianMs = cadMed;
        s.cadenceP95Ms = cadP95;
        s.cadenceP99Ms = cadP99;
        s.cadenceMaxMs = cadMax;
        s.cadenceMisses = cadenceMisses;
        s.e2eMedianMs = e2eMed;
        s.e2eP95Ms = e2eP95;
        s.e2eP99Ms = e2eP99;
        s.e2eMaxMs = e2eMax;
        s.maxInFlightCpis = maxInFlight;
        s.endInFlightCpis = uint32_t(submitTimes.size());
        s.deadlineMs = deadlineMs;
        s.deadlineMisses = deadlineMisses;
        s.maxBacklogMs = maxBacklogMs;
        s.endBacklogMs = backlogMs;
        s.rawUploadBytes = totalRawUploadBytes;
        s.pipelinedMode = pipelined;
        s.channelizerMs = totalChanMs / std::max<uint32_t>(1u, submittedCount);
        s.bankProcessMs = totalBankMs / std::max<uint32_t>(1u, submittedCount);
        s.mccMs = totalMccMs / std::max<uint32_t>(1u, submittedCount);
      }
      const auto healthSnap = bank->laneHealth();
      bank.reset();
      gpuChBank.reset();
      if (shSource) { shSource->shutdown(); shSource.reset(); }
      if (summaries.size() != defs.size() || !submitTimes.empty()) {
        for (const auto& h : healthSnap) {
          std::cerr << "[Health] lane=" << h.illuminatorId
                    << " accepted=" << h.acceptedCpis
                    << " rejected=" << h.rejectedCpis
                    << " state=" << h.healthState
                    << " reason=" << h.lastReason << "\n";
        }
      }
      if (summaries.size() != defs.size()) {
        throw std::runtime_error("Missing lane summaries: got=" + std::to_string(summaries.size()) +
          " expected=" + std::to_string(defs.size()));
      }
      for (const auto& [lid, s] : summaries) {
        if (s.cpis != submittedCount) {
          throw std::runtime_error("Output accounting mismatch on lane " + lid +
            ": outputs=" + std::to_string(s.cpis) + " inputs=" + std::to_string(submittedCount));
        }
      }
      if (!submitTimes.empty()) {
        throw std::runtime_error("Uncompleted in-flight CPIs after drain: " + std::to_string(submitTimes.size()));
      }
      return summaries;
    };

    auto printSummary = [](const std::string& label, const std::map<std::string, BackendSummary>& sums) {
      std::cout << "\n=== Backend: " << label << " ===\n";
      if (!sums.empty()) {
        const auto& s0 = sums.begin()->second;
        std::cout << std::fixed << std::setprecision(2)
                  << "  [Timing] mode=" << (s0.pipelinedMode ? "processPipelined+drain" : "process+drain")
                  << " inputs=" << s0.inputCpis
                  << " epoch_wraps=" << s0.epochWraps
                  << " continuous=" << (s0.epochWraps == 0 ? 1 : 0)
                  << " init=" << s0.initMs << "ms"
                  << " steady=" << s0.steadyTotalMs << "ms"
                  << " drain=" << s0.drainMs << "ms\n"
                  << "  [Submit] per-CPI(ms): mean=" << s0.cpiMeanMs
                  << " median=" << s0.cpiMedianMs
                  << " p95=" << s0.cpiP95Ms
                  << " p99=" << s0.cpiP99Ms
                  << " max=" << s0.cpiMaxMs
                  << " | deadline(>" << s0.deadlineMs << "ms)=" << s0.deadlineMisses << "/" << s0.inputCpis
                  << " backlog(max/end)=" << s0.maxBacklogMs << "/" << s0.endBacklogMs << "ms\n"
                  << "  [Output] cadence(ms): median=" << s0.cadenceMedianMs
                  << " p95=" << s0.cadenceP95Ms
                  << " p99=" << s0.cadenceP99Ms
                  << " max=" << s0.cadenceMaxMs
                  << " misses=" << s0.cadenceMisses
                  << " | e2e_latency(ms): median=" << s0.e2eMedianMs
                  << " p95=" << s0.e2eP95Ms
                  << " p99=" << s0.e2eP99Ms
                  << " max=" << s0.e2eMaxMs
                  << " | inFlight(max/end)=" << s0.maxInFlightCpis << "/" << s0.endInFlightCpis
                  << " rawUp=" << (double(s0.rawUploadBytes) / (1024.0 * 1024.0 * std::max<uint32_t>(1u, s0.inputCpis))) << "MB/CPI\n";
      }
      for (const auto& [lid, s] : sums) {
        const double invCpi = s.cpis ? (1.0 / double(s.cpis)) : 0.0;
        const double wallMsPerCpi = s.cpis ? (1000.0 * s.elapsedSec / double(s.cpis)) : 0.0;
        std::cout << std::fixed << std::setprecision(2)
                  << "  " << lid << " (ref=" << s.refChannel << ",surv=" << s.survChannel << ")"
                  << " out=" << s.cpis << "/" << s.inputCpis
                  << " | exec=" << s.executedFrontend
                  << " gpu(clut/amb/temp)=" << s.clutterGpuCpis << "/" << s.ambiguityGpuCpis << "/" << s.residentTemporalCpis
                  << " | atsc_req=" << s.atscRequested << " eff={";
        bool first = true;
        for (const auto& [k, v] : s.atscEffective) { if (!first) std::cout << ","; first = false; std::cout << k << ":" << v; }
        std::cout << "} | sECA=" << (s.slidingEcaCpis ? s.slidingEcaSumDb / s.slidingEcaCpis : 0.0) << "dB"
                  << " whCCR=" << (s.clutterCpis ? s.clutterCcrSumDb / s.clutterCpis : 0.0) << "dB";
        if (s.guardRawCpis > 0 || s.guardDeltaCcrCpis > 0) {
          std::cout << " guardRaw=" << s.guardRawCpis;
          if (s.guardDeltaCcrCpis > 0) {
            std::cout << " deltaCCR=" << (s.guardDeltaCcrSumDb / s.guardDeltaCcrCpis) << "dB";
          }
        }
        std::cout << " | dets/cpi=" << (s.cpis ? double(s.totalDets) / s.cpis : 0.0)
                  << " trk(fresh/coast)=" << s.freshTrackCpis << "/" << s.coastTrackCpis
                  << " | hRst=" << s.historyResets << " cohRst=" << s.cohResets << " cohCan=" << s.cohCancels
                  << " | wall=" << s.elapsedSec << "s (" << wallMsPerCpi << " ms/CPI"
                  << " [ch=" << s.channelizerMs << " bank=" << s.bankProcessMs
                  << " mcc=" << s.mccMs << "])\n";
        std::cout << "    stages(ms/CPI): sECA=" << (s.slidingEcaMsSum * invCpi)
                  << " remod/ofdm=" << (s.pilotProjMsSum * invCpi)
                  << " whClut=" << (s.clutterCpuMsSum * invCpi)
                  << " amb=" << (s.ambiguityCpuMsSum * invCpi)
                  << " prod=" << (s.productMsSum * invCpi);
        if (s.resTimingCpis > 0) {
          const double invR = 1.0 / double(s.resTimingCpis);
          std::cout << " | res(refRdy=" << (s.resRefReadyMsSum * invR)
                    << " pilot=" << (s.resPilotMsSum * invR)
                    << " prepWait=" << (s.resPreparedWaitMsSum * invR)
                    << " mapImp=" << (s.resMapImportMsSum * invR)
                    << " commit=" << (s.resCommitMsSum * invR)
                    << " env=" << (s.resEnvelopeMsSum * invR)
                    << " worker_unaccounted_ms=" << (s.resUnaccountedMsSum * invR)
                    << " gpuRef=" << (s.resGpuRefMsSum * invR)
                    << " gpuClut=" << (s.resGpuClutMsSum * invR)
                    << " gpuProd=" << (s.resGpuProdMsSum * invR)
                    << " pack_gpu_ms=" << (s.resPackGpuMsSum * invR)
                    << " subtract_pack_gpu_ms=" << (s.resSubtractPackGpuMsSum * invR)
                    << " impKB=" << (double(s.mapImportBytesSum) * invR / 1024.0) << ")\n";
          std::cout << "    res_detail(ms/CPI): reference_gpu_ms=" << (s.resGpuRefMsSum * invR)
                    << "[an=" << (s.resReferenceGpuSum[0] * invR)
                    << ",cs=" << (s.resReferenceGpuSum[1] * invR)
                    << ",sp=" << (s.resReferenceGpuSum[2] * invR)
                    << ",pk=" << (s.resReferenceGpuSum[3] * invR) << "]"
                    << " clutter_reference_gpu_ms=" << (s.resGpuClutRefMsSum * invR)
                    << "[ref=" << (s.resClutterRefGpuSum[0] * invR)
                    << ",corr=" << (s.resClutterRefGpuSum[1] * invR)
                    << ",fac=" << (s.resClutterRefGpuSum[2] * invR) << "]"
                    << " clutter_batch_gpu_ms=" << (s.resGpuClutBatchMsSum * invR)
                    << "[ic=" << (s.resClutterBatchGpuSum[0] * invR)
                    << ",is=" << (s.resClutterBatchGpuSum[1] * invR)
                    << ",bl=" << (s.resClutterBatchGpuSum[2] * invR)
                    << ",rs=" << (s.resClutterBatchGpuSum[3] * invR)
                    << ",rc=" << (s.resClutterBatchGpuSum[4] * invR)
                    << ",cs=" << (s.resClutterBatchGpuSum[5] * invR)
                    << ",cf=" << (s.resClutterBatchGpuSum[6] * invR)
                    << ",mg=" << (s.resClutterBatchGpuSum[7] * invR)
                    << ",rb=" << (s.resClutterBatchGpuSum[8] * invR) << "]"
                    << " product_gpu_ms=" << (s.resGpuProdMsSum * invR)
                    << "[amb=" << (s.resProductGpuSum[0] * invR)
                    << ",fus=" << (s.resProductGpuSum[1] * invR)
                    << ",map=" << (s.resProductGpuSum[2] * invR)
                    << ",cfar=" << (s.resProductGpuSum[3] * invR)
                    << ",cen=" << (s.resProductGpuSum[4] * invR)
                    << ",intp=" << (s.resProductGpuSum[5] * invR)
                    << ",cmp=" << (s.resProductGpuSum[6] * invR)
                    << ",dsp=" << (s.resProductGpuSum[7] * invR)
                    << ",trk=" << ((s.resProductGpuSum[8] + s.resProductGpuSum[9] + s.resProductGpuSum[10] +
                                    s.resProductGpuSum[11] + s.resProductGpuSum[12] + s.resProductGpuSum[13]) * invR) << "]"
                    << " vkQueueSubmit=" << (s.resWorkerHostSum[22] * invR)
                    << " vkWaitForFences=" << (s.resWorkerHostSum[23] * invR)
                    << " vkResetFences=" << (s.resWorkerHostSum[24] * invR)
                    << " query_read=" << (s.resWorkerHostSum[25] * invR);
        }
        std::cout << "\n";
      }
    };

    int exitCode = 0;
    if (runGpu) {
      try {
        printSummary("gpu-resident", runBackend("gpu-resident"));
      } catch (const std::exception& e) {
        std::cerr << "[gpu-resident] ERROR: " << e.what() << "\n";
        exitCode = 1;
      }
    }
    if (runCpu) {
      try {
        printSummary("cpu", runBackend("cpu"));
      } catch (const std::exception& e) {
        std::cerr << "[cpu] ERROR: " << e.what() << "\n";
        exitCode = 1;
      }
    }
    return exitCode;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
