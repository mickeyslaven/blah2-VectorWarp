#include <catch2/catch_test_macros.hpp>
#include "process/ambiguity/GpuResidentBackend.h"
#include "process/ambiguity/GpuResidentInput.h"
#include "process/ambiguity/GpuResidentWire.h"
#include "process/ambiguity/GpuResidentProof.h"
#include "process/ambiguity/GpuResidentEvidenceLayout.h"
#include "process/ambiguity/GpuResidentSharedSource.h"
#include "process/ambiguity/GpuDeviceSelection.h"
#include "process/ambiguity/GpuWidebandProcess.h"
#include "process/ambiguity/GpuProcess.h"
#include "process/ambiguity/GpuArtifactBinding.h"
#include "process/ambiguity/ReplayGpuQualification.h"
#include "process/ambiguity/GpuWorkerLifetime.h"
#include "process/pipeline/CanonicalRadar.h"
#include "process/conditioning/Atsc8VsbCodec.h"
#include "data/CaptureChunkQueue.h"
#include "data/FloatCaptureBlocks.h"
#include "data/IqData.h"
#include "data/Map.h"

#include <cerrno>
#include <chrono>
#include <cmath>
#include <complex>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <memory>
#include <new>
#include <random>
#include <spawn.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;
#include "process/ambiguity/GpuWorkerTransport.private.h"

namespace {

using namespace blah2;
using namespace blah2::resident;

struct ScopedEnv {
  std::string name;
  bool hadOld = false;
  std::string oldVal;
  ScopedEnv(const char* n, const char* v) : name(n) {
    if (const char* cur = std::getenv(n)) {
      hadOld = true;
      oldVal = cur;
    }
    if (v) setenv(n, v, 1);
    else unsetenv(n);
  }
  ~ScopedEnv() {
    if (hadOld) setenv(name.c_str(), oldVal.c_str(), 1);
    else unsetenv(name.c_str());
  }
};

Config makeEligibleSharedNonCanonicalConfig() {
  Config c{};
  c.sampleRate = 1024000.0;
  c.middle = 0.0;
  c.inputChannels = 2;
  c.geometry.kind = GpuWorkKind::radar;
  c.geometry.clutterSamples = 256000;
  c.geometry.channels = 1;
  c.geometry.doppler = 125;
  c.correlation = c.geometry.clutterSamples / c.geometry.doppler;
  c.geometry.delayMin = -4;
  c.geometry.delays = 65;
  c.geometry.clutterDelayMin = -4;
  c.geometry.clutterBins = 66;
  const uint64_t maxLag = 60;
  c.geometry.range = gpu_memory::nextSmooth(c.correlation + maxLag + 1);
  c.surveillanceChannels = {1};
  c.delayAxis.resize(c.geometry.delays);
  for (uint32_t i = 0; i < c.geometry.delays; ++i)
    c.delayAxis[i] = c.geometry.delayMin + int32_t(i);
  const double trueCpi = double(c.correlation) * c.geometry.doppler / c.sampleRate;
  const double res = 1.0 / trueCpi;
  c.dopplerAxis.resize(c.geometry.doppler);
  for (uint32_t i = 0; i < c.geometry.doppler; ++i) {
    const int64_t rel = int64_t(i) - c.geometry.doppler / 2;
    c.dopplerAxis[i] = rel < 0 ? -double(-rel) * res : double(rel) * res;
  }
  c.reference.mode = ReferenceMode::capturedDedicated;
  c.reference.channels = {0};
  c.reference.bandwidthHz = 2000.0;
  c.reference.centreHz = 500e6;
  const double specRes = c.sampleRate / c.geometry.clutterSamples;
  const uint32_t dec = uint32_t(std::min<double>(
    c.geometry.clutterSamples, std::max(1.0, std::ceil(c.reference.bandwidthHz / specRes))));
  c.spectrumBins = 1u + (c.geometry.clutterSamples - 1u) / dec;
  c.epoch = 1;
  c.device = "0:0:0";
  c.detector.enabled = true;
  c.detector.pfa = 1e-5;
  c.detector.guard = 2;
  c.detector.train = 8;
  c.detector.minDelay = 2;
  c.detector.minDoppler = 10.0;
  c.detector.centroidDelay = 3;
  c.detector.centroidDoppler = 3;
  c.detector.centroidDopplerResolution = res;
  c.detector.integrationCpis = 8;
  c.detector.integrationMotionBins = track_before_detect::encodeMotionBins(1u, 1u, true);
  c.coherent.enabled = false;
  c.coherent.deviceSource = true;
  c.coherent.sourceEpoch = 1;
  c.coherent.sourcePlan = 0x123456789abcdef0ULL;
  c.coherent.sourceSamplesPerCpi = 512000;
  c.coherent.captureSampleRateHz = 2048000;
  c.coherent.delaySampleRateHz = 1024000;
  c.coherent.sourceLane = 0;
  c.coherent.cpiHopSeconds = 0.0;
  c.presence = wire::mandatoryPresence(c);
  return c;
}

struct RunDigest {
  std::vector<bool> accepted;
  std::vector<uint64_t> mapImportBytes;
  std::vector<std::string> detLines;
  std::vector<std::string> trackLines;
  std::vector<double> ccrDb;
};

RunDigest runSharedSourceBank(const std::string& gpuDev, bool optQueue, bool optOutput,
                              int inlineDetCapOverride, bool optLease = false) {
  ScopedEnv eQueue("VW_OPT_QUEUE", optQueue ? "1" : "0");
  ScopedEnv eOut("VW_OPT_OUTPUT", optOutput ? "1" : "0");
  ScopedEnv eLease("VW_OPT_SHARED_LEASE", optLease ? "1" : "0");
  std::string capStr = inlineDetCapOverride >= 0 ? std::to_string(inlineDetCapOverride) : "";
  ScopedEnv eCap("VW_OPT_QUEUE_INLINE_DET_CAP", inlineDetCapOverride >= 0 ? capStr.c_str() : nullptr);

  constexpr uint32_t fs = 2048000;
  constexpr uint32_t laneRate = 1024000;
  constexpr double cpiSeconds = 0.25;
  constexpr uint32_t cpiSamples = 512000;
  constexpr uint32_t chCount = 2;

  iq::SignalDefinition def{};
  def.id = "TEST-RF26";
  def.frequencyHz = 545000000;
  def.outputRateHz = laneRate;
  def.occupiedBandwidthHz = 400000;
  def.tapsPerPhase = 8;
  def.hasInputRoles = true;
  def.referenceChannel = 0;
  def.surveillanceChannels = {1};

  wideband_gpu::Config gcfg{};
  gcfg.inputRateHz = fs;
  gcfg.channels = chCount;
  gcfg.maxInputSamples = cpiSamples;
  auto taps = wideband_gpu::designFilter(fs, def.outputRateHz, def.occupiedBandwidthHz, def.tapsPerPhase);
  const double groupDelay = double(taps.size() - 1) / 2.0;
  gcfg.lanes.push_back({def.frequencyHz, fs / def.outputRateHz, 0.0, std::move(taps)});

  GpuProcessOptions opts{};
  opts.offlineTransportTrace = true;
  opts.startupMs = 60000u;
  opts.frameMs = 30000u;
  opts.allocationLimitBytes = 2ULL << 30;
  auto shSource = resident::createSharedSource(gcfg, gpuDev, opts);

  pipeline::RadarConfig cfg{};
  cfg.cpiSeconds = cpiSeconds;
  cfg.delayMin = -4;
  cfg.delayMax = 60;
  cfg.dopplerMin = -120;
  cfg.dopplerMax = 120;
  cfg.clutterFollowsAmbiguity = true;
  cfg.clutterDelayMin = -4;
  cfg.clutterDelayMax = 61;
  cfg.delayReferenceRateHz = laneRate;
  cfg.pfa = 1e-5;
  cfg.guardCells = 2;
  cfg.trainingCells = 8;
  cfg.minimumDelay = 3;
  cfg.minimumDopplerHz = 12.0;
  cfg.centroidRadius = 3;
  cfg.trackerM = 3;
  cfg.trackerN = 25;
  cfg.trackerDelete = 10;
  cfg.trackerMaximumAcceleration = 20.0;
  cfg.trackerMinimumSnrDb = 5.0;
  cfg.trackerNormalizedInnovationGate = true;
  cfg.referenceChannel = 0;
  cfg.surveillanceChannels = {1};
  cfg.accelerationMode = "gpu-resident";
  cfg.accelerationDevice = gpuDev;
  cfg.workers = 1;
  cfg.laneWorkers = 1;
  cfg.offlineReplay = true;
  cfg.liveCanonicalResidentEligible = false;
  cfg.sharedCaptureSource = shSource;
  cfg.stages.clutter = true;
  cfg.stages.detection = true;
  cfg.stages.tracking = true;
  cfg.advanced.trackBeforeDetect = true;
  cfg.advanced.detectorIntegrationCpis = 8u;
  cfg.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(1u, 1u, true);
  cfg.advanced.coherentIntegration.enabled = true;
  cfg.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::causalContinuationV2;
  cfg.multiChannelCoherent.enabled = true;
  cfg.multiChannelCoherent.feedTracker = true;
  cfg.multiChannelCoherent.causalContinuationHybrid = true;
  cfg.multiChannelCoherent.hybridSegmentMode = "mi_xcoh_4x2_chirp";
  cfg.multiChannelCoherent.priorDepth = 8;

  pipeline::RadarBank bank(fs, chCount, {def}, cfg);
  bank.prepareStartup();

  std::mt19937 rng(20261213u);
  std::normal_distribution<float> norm(0.0f, 1.0f);
  std::vector<std::complex<float>> refBuf(cpiSamples), survBuf(cpiSamples);

  RunDigest digest;
  constexpr uint32_t totalCpis = 10;
  const double twoPi = 2.0 * std::acos(-1.0);

  for (uint32_t cpi = 0; cpi < totalCpis; ++cpi) {
    for (uint32_t i = 0; i < cpiSamples; ++i) {
      refBuf[i] = {norm(rng), norm(rng)};
      survBuf[i] = 0.05f * std::complex<float>(norm(rng), norm(rng));
    }
    for (uint32_t i = 2; i < cpiSamples; ++i) {
      survBuf[i] += 2.0f * refBuf[i] + 0.5f * refBuf[i - 2];
    }
    const uint64_t baseSample = uint64_t(cpi) * cpiSamples;
    for (uint32_t i = 24; i < cpiSamples; ++i) {
      const double t = double(baseSample + i) / double(fs);
      const double phase = twoPi * 44.0 * t;
      survBuf[i] += 0.35f * refBuf[i - 24] *
        std::complex<float>(float(std::cos(phase)), float(std::sin(phase)));
    }

    wideband_gpu::Dispatch dispatch;
    if (optLease) {
      auto lease = shSource->acquireRawSlot(cpiSamples, chCount);
      std::copy_n(refBuf.data(), cpiSamples, lease.channel(0));
      std::copy_n(survBuf.data(), cpiSamples, lease.channel(1));
      dispatch = shSource->commitRawSlot(std::move(lease), baseSample, 1u);
    } else {
      wideband_gpu::Backend::InputView raw{};
      raw.samples = cpiSamples;
      raw.channels.clear();raw.channels.push_back(refBuf.data());raw.channels.push_back(survBuf.data());
      dispatch = shSource->pushRaw(raw, baseSample, 1u);
    }
    std::vector<iq::SignalBlock> sigBlocks;
    {
      const auto& lane = dispatch.lanes.at(0);
      iq::CoherentSamples cs;
      cs.firstInputSample = baseSample + lane.firstRemainder;
      cs.hasFirstInputSample = lane.outputSamples > 0;
      cs.inputSamplesPerOutput = lane.decimation;
      cs.groupDelayInputSamples = groupDelay;
      cs.deviceRange = iq::CoherentSamples::DeviceRange{
        shSource, 1u, baseSample, 0u, chCount, lane.outputSamples};
      sigBlocks.push_back({def.id, def.frequencyHz, std::move(cs), def.frontendPlan});
    }
    pipeline::LiveTemporalIdentity live{};
    live.captureEpoch = 1u;
    live.timestampMs = 1700000000000ULL + uint64_t(cpi) * 250ULL;
    live.samplePositionAvailable = true;
    live.publicationSequence = cpi + 1u;
    live.captureSamples = std::array<uint64_t, 2>{baseSample, baseSample + cpiSamples};
    auto frames = bank.process(std::move(sigBlocks), live);
    REQUIRE(frames.size() == 1);
    const auto& fr = frames[0];
    digest.accepted.push_back(true);
    digest.mapImportBytes.push_back(fr.inputProcessing.resident.mapImportBytes);
    digest.ccrDb.push_back(fr.clutterMetrics.available ? fr.clutterMetrics.ccrDb : 0.0);

    std::string dline;
    if (fr.detections) {
      const auto& ds = fr.detections->get_delay();
      const auto& fsDop = fr.detections->get_doppler();
      const auto& snrs = fr.detections->get_snr();
      const auto& evs = fr.detections->get_evidence();
      for (size_t k = 0; k < ds.size(); ++k) {
        char buf[160];
        const auto dp = k < evs.size() ? evs[k].depth : 0u;
        const auto bk = k < evs.size() ? evs[k].bank : 0u;
        const auto sq = k < evs.size() ? evs[k].newestSequence : 0ULL;
        std::snprintf(buf, sizeof(buf), "%.6f:%.6f:%.6f:%u:%u:%llu;",
                      ds[k], fsDop[k], snrs[k], dp, bk, (unsigned long long)sq);
        dline += buf;
      }
    }
    digest.detLines.push_back(std::move(dline));

    std::string tline;
    if (fr.tracks) {
      for (uint64_t k = 0; k < fr.tracks->get_n(); ++k) {
        char buf[160];
        auto cur = fr.tracks->get_current(k);
        std::snprintf(buf, sizeof(buf), "%s:%s:%.6f:%.6f:%.6f:%llu;",
                      fr.tracks->get_id(k).c_str(), fr.tracks->get_state(k).c_str(),
                      cur.get_delay().front(), cur.get_doppler().front(),
                      fr.tracks->get_acceleration(k),
                      static_cast<unsigned long long>(fr.tracks->get_nUpdates(k)));
        tline += buf;
      }
    }
    digest.trackLines.push_back(std::move(tline));
  }
  return digest;
}

struct SessionRejectDigest {
  std::vector<bool> accepted;
  std::vector<uint32_t> availableCpis;
  std::vector<uint64_t> detCounts;
  std::vector<uint32_t> fenceWaits;
  std::vector<std::string> detSummaries;
};

SessionRejectDigest runDirectSessionWithRejection(const std::string& gpuDev,
                                                  bool optQueue, bool optOutput) {
  ScopedEnv eQueue("VW_OPT_QUEUE", optQueue ? "1" : "0");
  ScopedEnv eOut("VW_OPT_OUTPUT", optOutput ? "1" : "0");

  constexpr uint32_t fs = 2048000;
  constexpr uint32_t laneRate = 1024000;
  constexpr uint32_t cpiSamples = 512000;
  constexpr uint32_t chCount = 2;

  wideband_gpu::Config gcfg{};
  gcfg.inputRateHz = fs;
  gcfg.channels = chCount;
  gcfg.maxInputSamples = cpiSamples;
  auto taps = wideband_gpu::designFilter(fs, laneRate, 400000.0, 8u);
  gcfg.lanes.push_back({545000000ULL, fs / laneRate, 0.0, std::move(taps)});

  GpuProcessOptions opts{};
  opts.offlineTransportTrace = true;
  opts.startupMs = 60000u;
  opts.frameMs = 30000u;
  opts.allocationLimitBytes = 2ULL << 30;
  auto shSource = resident::createSharedSource(gcfg, gpuDev, opts);

  Config c = makeEligibleSharedNonCanonicalConfig();
  c.reference.centreHz = 545000000ULL;
  c.device = gpuDev;
  c.omitDisplay = optOutput;
  c.realOnlyFused = optOutput;
  c.presence = wire::mandatoryPresence(c);
  auto session = shSource->createLane(c, opts);

  std::mt19937 rng(20261214u);
  std::normal_distribution<float> norm(0.0f, 1.0f);
  std::vector<std::complex<float>> refBuf(cpiSamples), survBuf(cpiSamples);
  const double twoPi = 2.0 * std::acos(-1.0);

  SessionRejectDigest out;
  constexpr uint32_t totalCpis = 9;
  constexpr uint32_t badCpi = 3; // 4th CPI rejected due to non-finite surveillance sample!
  uint64_t seq = 0;

  for (uint32_t cpi = 0; cpi < totalCpis; ++cpi) {
    for (uint32_t i = 0; i < cpiSamples; ++i) {
      refBuf[i] = {norm(rng), norm(rng)};
      survBuf[i] = 0.05f * std::complex<float>(norm(rng), norm(rng));
    }
    for (uint32_t i = 2; i < cpiSamples; ++i) {
      survBuf[i] += 2.0f * refBuf[i] + 0.5f * refBuf[i - 2];
    }
    const uint64_t baseSample = uint64_t(cpi) * cpiSamples;
    for (uint32_t i = 24; i < cpiSamples; ++i) {
      const double t = double(baseSample + i) / double(fs);
      const double phase = twoPi * 44.0 * t;
      survBuf[i] += 0.35f * refBuf[i - 24] *
        std::complex<float>(float(std::cos(phase)), float(std::sin(phase)));
    }
    if (cpi == badCpi) {
      survBuf[1024] = {std::numeric_limits<float>::quiet_NaN(), 0.0f};
    }

    wideband_gpu::Backend::InputView raw{};
    raw.samples = cpiSamples;
    raw.channels.clear();raw.channels.push_back(refBuf.data());raw.channels.push_back(survBuf.data());
    shSource->pushRaw(raw, baseSample, 1u);

    Frame frame{};
    frame.logicalId = cpi + 1u;
    frame.consumedSequence = ++seq;
    frame.signalTimestampMs = 1700000000000ULL + uint64_t(cpi) * 250ULL;
    frame.source = {1u, c.coherent.sourcePlan, baseSample, baseSample + cpiSamples, 0u};

    session->begin(frame, 0);
    session->receiveReferenceReady();
    bool ok = false;
    try {
      const auto views = session->receivePrepared();
      ok = true;
      out.accepted.push_back(true);
      out.availableCpis.push_back(views.availableCpis);
      out.detCounts.push_back(views.detectionCount);
      uint32_t waits = 0;
      {
        const wire::Reader ledger{views.preparedEvidence};
        const uint32_t intervals = ledger.u32(evidence::prepared::hostSummary + 48);
        for (uint32_t ii = 0; ii < intervals; ++ii) {
          const uint32_t at = evidence::prepared::hostIntervals + 24 * ii;
          const uint32_t label = ledger.u32(at) & 65535u;
          if (label < std::size(evidence::labels) && evidence::labels[label] &&
              std::strcmp(evidence::labels[label], "vkWaitForFences") == 0) {
            ++waits;
          }
        }
      }
      out.fenceWaits.push_back(waits);
      std::string s;
      for (size_t k = 0; k < views.detections.size; ++k) {
        const auto& d = views.detections.data[k];
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%.6f:%.6f:%.6f;", d.delay, d.doppler, d.snr);
        s += buf;
      }
      out.detSummaries.push_back(std::move(s));
      session->commit(views.trackerToken);
      session->published();
    } catch (const std::exception&) {
      REQUIRE_FALSE(ok);
      out.accepted.push_back(false);
      // Session is fail-stop on Op::rejected; break cleanly after confirming rejection.
      break;
    }
  }
  return out;
}

} // namespace

TEST_CASE("Resident compact output wire contract and eligibility", "[transport-wire]") {
  const Config legacy = makeEligibleSharedNonCanonicalConfig();
  REQUIRE_FALSE(legacy.omitDisplay);
  REQUIRE_FALSE(legacy.realOnlyFused);
  REQUIRE((legacy.presence & bit(Section::display)) != 0);
  const auto legacyLayout = makeLayout(legacy, 4096);
  const auto legacyHash = wire::configHash(legacy);
  const uint64_t cells = uint64_t(legacy.geometry.doppler) * legacy.geometry.delays;
  REQUIRE(legacyLayout.at(Section::fused).elementBytes == 16);
  REQUIRE(legacyLayout.at(Section::fused).capacityBytes == cells * 16);
  REQUIRE(legacyLayout.at(Section::display).capacityBytes == cells * 8);

  Config compact = legacy;
  compact.omitDisplay = true;
  compact.realOnlyFused = true;
  compact.presence = wire::mandatoryPresence(compact);
  REQUIRE((compact.presence & bit(Section::display)) == 0);
  const auto compactLayout = makeLayout(compact, 4096);
  const auto compactHash = wire::configHash(compact);
  REQUIRE(compactHash != legacyHash);
  REQUIRE(compactLayout.at(Section::fused).elementBytes == 8);
  REQUIRE(compactLayout.at(Section::fused).type == 5);
  REQUIRE(compactLayout.at(Section::fused).capacityBytes == cells * 8);
  REQUIRE_THROWS(compactLayout.at(Section::display));

  // Round-trip encode/decode via shared mapping
  std::vector<uint8_t> backing(compactLayout.bytes, 0);
  Mapping m{backing.data(), backing.size(), compactLayout};
  const Nonce nonce{0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
  initializeMapping(m, compact, nonce);
  const Config decoded = decodeConfig(m.read(Section::config), m.read(Section::delayAxis), m.read(Section::dopplerAxis));
  REQUIRE(decoded.omitDisplay);
  REQUIRE(decoded.realOnlyFused);
  REQUIRE(wire::configHash(decoded) == compactHash);

  // importFusedRealMap vs importFusedMap bit-exact parity (with & without fused metrics)
  Map<std::complex<double>> model(legacy.geometry.doppler, legacy.geometry.delays);
  model.noisePower = -11.25;
  model.maxPower = 4.75;
  std::vector<std::complex<double>> cdata(cells);
  std::vector<double> rdata(cells);
  for (uint64_t i = 0; i < cells; ++i) {
    // Include zeros, sub-floor values, negative reals, and nonzero beam IDs in imag.
    double v = double(i) * 0.125 + 1.0;
    if ((i % 29u) == 0u) v = 0.0;
    else if ((i % 31u) == 0u) v = -1e-35;
    else if ((i % 7u) == 0u) v = -v;
    cdata[i] = {v, double(i % 13u)};
    rdata[i] = v;
  }
  auto fromComplex = importFusedMap(model, {cdata.data(), cdata.size()});
  auto fromReal = importFusedRealMap(model, {rdata.data(), rdata.size()});
  for (uint32_t r = 0; r < model.rows(); ++r) {
    for (uint32_t col = 0; col < model.cols(); ++col) {
      REQUIRE(fromComplex->data[r][col] == fromReal->data[r][col]);
      REQUIRE(fromComplex->data[r][col].imag() == 0.0);
    }
  }
  REQUIRE(fromComplex->noisePower == model.noisePower);
  REQUIRE(fromComplex->maxPower == model.maxPower);
  REQUIRE(fromReal->noisePower == model.noisePower);
  REQUIRE(fromReal->maxPower == model.maxPower);

  // Explicit fused-metric fast path parity against separate set_metrics()
  fromComplex->set_metrics();
  fromReal->set_metrics();
  bool fusedComplexReady = false;
  bool fusedRealReady = false;
  auto fusedComplex = importFusedMap(model, {cdata.data(), cdata.size()}, &fusedComplexReady);
  auto fusedReal = importFusedRealMap(model, {rdata.data(), rdata.size()}, &fusedRealReady);
  REQUIRE(fusedComplexReady);
  REQUIRE(fusedRealReady);
  REQUIRE(std::memcmp(&fromComplex->noisePower, &fusedComplex->noisePower, sizeof(double)) == 0);
  REQUIRE(std::memcmp(&fromComplex->maxPower, &fusedComplex->maxPower, sizeof(double)) == 0);
  REQUIRE(std::memcmp(&fromReal->noisePower, &fusedReal->noisePower, sizeof(double)) == 0);
  REQUIRE(std::memcmp(&fromReal->maxPower, &fusedReal->maxPower, sizeof(double)) == 0);
  for (uint32_t r = 0; r < model.rows(); ++r) {
    REQUIRE(std::memcmp(fromComplex->data[r].data(), fusedComplex->data[r].data(),
      model.cols() * sizeof(std::complex<double>)) == 0);
    REQUIRE(std::memcmp(fromReal->data[r].data(), fusedReal->data[r].data(),
      model.cols() * sizeof(std::complex<double>)) == 0);
  }

  // Non-finite real samples must defer exception to set_metrics() without
  // leaving rows partially initialized or corrupting model metrics.
  for (const double badVal : {
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity()}) {
    auto badC = cdata;
    auto badR = rdata;
    const uint64_t badIdx = cells / 2u;
    badC[badIdx] = {badVal, 3.0};
    badR[badIdx] = badVal;
    bool cReady = true, rReady = true;
    auto badComplexMap = importFusedMap(model, {badC.data(), badC.size()}, &cReady);
    auto badRealMap = importFusedRealMap(model, {badR.data(), badR.size()}, &rReady);
    REQUIRE_FALSE(cReady);
    REQUIRE_FALSE(rReady);
    REQUIRE(badComplexMap->noisePower == model.noisePower);
    REQUIRE(badComplexMap->maxPower == model.maxPower);
    REQUIRE(badRealMap->noisePower == model.noisePower);
    REQUIRE(badRealMap->maxPower == model.maxPower);
    // Trailing cells after the non-finite entry are still completely populated.
    REQUIRE(badComplexMap->data[model.rows() - 1u][model.cols() - 1u] ==
      std::complex<double>{cdata.back().real(), 0.0});
    REQUIRE(badRealMap->data[model.rows() - 1u][model.cols() - 1u] ==
      std::complex<double>{rdata.back(), 0.0});
    REQUIRE_THROWS_AS(badComplexMap->set_metrics(), std::runtime_error);
    REQUIRE_THROWS_AS(badRealMap->set_metrics(), std::runtime_error);
    // Masked set_metrics excluding the non-finite cell succeeds cleanly.
    std::vector<uint8_t> mask(cells, 1u);
    mask[badIdx] = 0u;
    badComplexMap->set_metrics(mask);
    badRealMap->set_metrics(mask);
    REQUIRE(std::memcmp(&badComplexMap->noisePower, &badRealMap->noisePower, sizeof(double)) == 0);
    REQUIRE(std::memcmp(&badComplexMap->maxPower, &badRealMap->maxPower, sizeof(double)) == 0);
    REQUIRE(std::isfinite(badRealMap->noisePower));
    REQUIRE(std::isfinite(badRealMap->maxPower));
  }
  // Empty-valid mask & mismatched validity mask contract on Map::set_metrics
  {
    std::vector<uint8_t> allValid(cells, 1u);
    auto masked = *fromReal;
    masked.set_metrics(allValid);
    REQUIRE(std::memcmp(&masked.noisePower, &fromReal->noisePower, sizeof(double)) == 0);
    REQUIRE(std::memcmp(&masked.maxPower, &fromReal->maxPower, sizeof(double)) == 0);
    std::vector<uint8_t> noneValid(cells, 0u);
    masked.set_metrics(noneValid);
    REQUIRE(masked.noisePower == 0.0);
    REQUIRE(masked.maxPower == 0.0);
    REQUIRE_THROWS_AS(masked.set_metrics(std::vector<uint8_t>(cells - 1u, 1u)), std::invalid_argument);
  }

  // Strict refusal on every ineligible configuration
  {
    Config bad = compact;
    bad.coherent.deviceSource = false;
    bad.coherent.sourcePlan = 0;
    bad.coherent.sourceSamplesPerCpi = 0;
    bad.coherent.captureSampleRateHz = 0;
    bad.coherent.delaySampleRateHz = 0;
    bad.coherent.sourceLane = 0;
    bad.presence = wire::mandatoryPresence(bad);
    REQUIRE_THROWS(validateConfig(bad));
  }
  {
    Config bad = compact;
    bad.detector.enabled = false;
    bad.detector.integrationCpis = 1;
    bad.detector.integrationMotionBins = 0;
    bad.presence = wire::mandatoryPresence(bad);
    REQUIRE_THROWS(validateConfig(bad));
  }
  {
    Config bad = compact;
    bad.presence |= bit(Section::display);
    REQUIRE_THROWS(validateConfig(bad));
  }
}

TEST_CASE("SharedSource raw-input lease toggle and fragmented capture assembly contract", "[transport-wire]") {
  // VW_OPT_SHARED_LEASE defaults to enabled (shipping default ON); explicit "0" disables, "1" enables.
  {
    ScopedEnv unsetLease("VW_OPT_SHARED_LEASE", nullptr);
    REQUIRE(sharedInputLeaseEnabled());
  }
  {
    ScopedEnv zeroLease("VW_OPT_SHARED_LEASE", "0");
    REQUIRE_FALSE(sharedInputLeaseEnabled());
  }
  {
    ScopedEnv otherLease("VW_OPT_SHARED_LEASE", "true");
    REQUIRE(sharedInputLeaseEnabled());
  }
  {
    ScopedEnv onLease("VW_OPT_SHARED_LEASE", "1");
    REQUIRE(sharedInputLeaseEnabled());
  }

  {
    ScopedEnv unsetTiled("VW_OPT_HOST_IMPORT_TILED", nullptr);
    REQUIRE_FALSE(hostImportTiledEnabled());
    ScopedEnv onTiled("VW_OPT_HOST_IMPORT_TILED", "1");
    REQUIRE(hostImportTiledEnabled());
  }

  // Central shippingOptEnabled and shippingViterbiCertMode contract.
  {
    ScopedEnv unsetFlag("VW_OPT_TEST_FLAG", nullptr);
    REQUIRE(blah2::shippingOptEnabled("VW_OPT_TEST_FLAG", true));
    REQUIRE_FALSE(blah2::shippingOptEnabled("VW_OPT_TEST_FLAG", false));
  }
  {
    ScopedEnv zeroFlag("VW_OPT_TEST_FLAG", "0");
    REQUIRE_FALSE(blah2::shippingOptEnabled("VW_OPT_TEST_FLAG", true));
    REQUIRE_FALSE(blah2::shippingOptEnabled("VW_OPT_TEST_FLAG", false));
  }
  {
    ScopedEnv oneFlag("VW_OPT_TEST_FLAG", "1");
    REQUIRE(blah2::shippingOptEnabled("VW_OPT_TEST_FLAG", true));
    REQUIRE(blah2::shippingOptEnabled("VW_OPT_TEST_FLAG", false));
  }
  {
    ScopedEnv unsetCert("VW_OPT_VITERBI_CERT", nullptr);
    REQUIRE(blah2::shippingViterbiCertMode() == blah2::ViterbiCertMode::Adaptive);
  }
  {
    ScopedEnv offCert("VW_OPT_VITERBI_CERT", "0");
    REQUIRE(blah2::shippingViterbiCertMode() == blah2::ViterbiCertMode::Disabled);
  }
  {
    ScopedEnv adaptiveCert("VW_OPT_VITERBI_CERT", "1");
    REQUIRE(blah2::shippingViterbiCertMode() == blah2::ViterbiCertMode::Adaptive);
  }
  {
    ScopedEnv forceCert("VW_OPT_VITERBI_CERT", "force");
    REQUIRE(blah2::shippingViterbiCertMode() == blah2::ViterbiCertMode::Force);
  }

  // Causal adaptive certified Viterbi selector: prior-CPI fallback fraction with hysteresis (no MER threshold).
  {
    // Strong lane (3% fallback): stays certified every CPI.
    blah2::ViterbiAdaptiveGate strong;
    for (int i = 0; i < 12; ++i) {
      REQUIRE(strong.shouldUseCert());
      strong.recordCertifiedCpi(30u, 1000u);
      REQUIRE_FALSE(strong.bypassed);
    }
    REQUIRE(strong.certifiedCpis == 12u);
    REQUIRE(strong.bypassedCpis == 0u);

    // Weak lane (WWAT-RF29 ~62.16% fallback): probe CPI 0 -> bypass 8 locked CPIs -> re-probe -> stay bypassed (>5%) -> recover (<=5%).
    blah2::ViterbiAdaptiveGate weak;
    REQUIRE(weak.shouldUseCert());
    weak.recordCertifiedCpi(6216u, 10000u);
    REQUIRE(weak.bypassed);
    for (uint32_t i = 0; i < blah2::ViterbiAdaptiveGate::kReprobeInterval; ++i) {
      REQUIRE_FALSE(weak.shouldUseCert());
      weak.recordBypassedCpi();
    }
    // Re-probe on 9th CPI: borderline 7% (>5%) stays bypassed for another 8 CPIs (hysteresis prevents thrashing).
    REQUIRE(weak.shouldUseCert());
    weak.recordCertifiedCpi(700u, 10000u);
    REQUIRE(weak.bypassed);
    for (uint32_t i = 0; i < blah2::ViterbiAdaptiveGate::kReprobeInterval; ++i) {
      REQUIRE_FALSE(weak.shouldUseCert());
      weak.recordBypassedCpi();
    }
    // Re-probe recovers cleanly when fallback <= 5%.
    REQUIRE(weak.shouldUseCert());
    weak.recordCertifiedCpi(500u, 10000u);
    REQUIRE_FALSE(weak.bypassed);
    REQUIRE(weak.shouldUseCert());
    REQUIRE(weak.certifiedCpis == 3u);
    REQUIRE(weak.bypassedCpis == 16u);

    // Unlock / reset clears bypass state immediately.
    weak.recordCertifiedCpi(2000u, 10000u);
    REQUIRE(weak.bypassed);
    weak.resetSelector();
    REQUIRE_FALSE(weak.bypassed);
    REQUIRE(weak.shouldUseCert());

    // Force mode always runs certified regardless of fallback rate; Disabled never runs certified.
    blah2::ViterbiAdaptiveGate forced;
    forced.mode = blah2::ViterbiCertMode::Force;
    REQUIRE(forced.shouldUseCert());
    forced.recordCertifiedCpi(9000u, 10000u);
    REQUIRE_FALSE(forced.bypassed);
    REQUIRE(forced.shouldUseCert());

    blah2::ViterbiAdaptiveGate disabled;
    disabled.mode = blah2::ViterbiCertMode::Disabled;
    REQUIRE_FALSE(disabled.shouldUseCert());
  }

  using Sample = std::complex<float>;
  constexpr std::size_t cpiSamples = 256;
  constexpr std::size_t budget = cpiSamples * 4;

  // 1. Intact full-block fast path detection and O(1) vector-swap preservation.
  {
    IqData intactSrc(budget);
    intactSrc.enable_float_capture(cpiSamples, 2);
    std::vector<Sample> frame(cpiSamples);
    for (std::size_t i = 0; i < cpiSamples; ++i)
      frame[i] = {float(i) * 0.5f, -float(i) * 0.25f};
    intactSrc.push_back_batch(frame.data(), frame.size());
    REQUIRE(intactSrc.front_float_is_intact(cpiSamples));

    FloatCaptureChunkQueue q;
    q.push(intactSrc.take_float_blocks(cpiSamples));
    REQUIRE(q.front_is_intact_block(cpiSamples));

    std::vector<Sample> staging(cpiSamples);
    const Sample* beforePtr = staging.data();
    q.take(cpiSamples, staging);
    REQUIRE(q.last_transfer().swapped == cpiSamples);
    REQUIRE(q.last_transfer().copied == 0);
    REQUIRE(staging.data() != beforePtr);
    REQUIRE(std::memcmp(staging.data(), frame.data(), cpiSamples * sizeof(Sample)) == 0);
  }

  // 2. Fragmented live capture assembly bit-exactness vs vector take() + pool recycling.
  {
    IqData srcTake(budget);
    IqData srcSpan(budget);
    srcTake.enable_float_capture(cpiSamples, 2);
    srcSpan.enable_float_capture(cpiSamples, 2);
    FloatCaptureChunkQueue qTake;
    FloatCaptureChunkQueue qSpan;

    // Push heterogeneous sub-CPI chunks that straddle CPI boundaries across 6 CPIs.
    const std::vector<std::size_t> chunkSizes = {37, 91, 128, 19, 173, 64, 211, 45, 83, 150, 29, 250, 120, 136};
    std::size_t totalPushed = 0;
    std::mt19937 rng(20261214u);
    std::uniform_real_distribution<float> dist(-10.0f, 10.0f);

    std::vector<Sample> vecOut(cpiSamples);
    std::vector<Sample> spanOut(cpiSamples);
    std::size_t assembledCpis = 0;
    for (std::size_t sz : chunkSizes) {
      std::vector<Sample> pkt(sz);
      for (std::size_t i = 0; i < sz; ++i) pkt[i] = {dist(rng), dist(rng)};
      srcTake.push_back_batch(pkt.data(), pkt.size());
      srcSpan.push_back_batch(pkt.data(), pkt.size());
      totalPushed += sz;

      // Force partial transfers to create genuine fragmented blocks in the pending queues.
      const std::size_t needTake = qTake.size() < cpiSamples ? cpiSamples - qTake.size() : 0;
      const std::size_t needSpan = qSpan.size() < cpiSamples ? cpiSamples - qSpan.size() : 0;
      if (srcTake.get_length() >= needTake && needTake > 0)
        qTake.push(srcTake.take_float_blocks(needTake));
      if (srcSpan.get_length() >= needSpan && needSpan > 0)
        qSpan.push(srcSpan.take_float_blocks(needSpan));

      while (qTake.size() >= cpiSamples && qSpan.size() >= cpiSamples) {
        REQUIRE(qTake.front_is_intact_block(cpiSamples) == qSpan.front_is_intact_block(cpiSamples));
        qTake.take(cpiSamples, vecOut);
        std::fill(spanOut.begin(), spanOut.end(), Sample{999.f, -999.f});
        qSpan.take_into(cpiSamples, spanOut.data());
        REQUIRE(qSpan.last_transfer().swapped == 0);
        REQUIRE(qSpan.last_transfer().copied == cpiSamples);
        REQUIRE(std::memcmp(vecOut.data(), spanOut.data(), cpiSamples * sizeof(Sample)) == 0);
        ++assembledCpis;
      }
    }
    REQUIRE(assembledCpis >= 5);
    REQUIRE(totalPushed >= assembledCpis * cpiSamples);
    const auto spanStats = srcSpan.float_capture_pool_stats();
    REQUIRE(spanStats.allocated <= spanStats.limit);
    REQUIRE(spanStats.reuses > 0);
  }

  // 3. Direct IqData::drain_front_float_into(count, ptr) parity on fragmented producer FIFO
  //    plus null/underflow rejection safety.
  {
    IqData fifoVec(budget);
    IqData fifoPtr(budget);
    fifoVec.enable_float_capture(cpiSamples, 2);
    fifoPtr.enable_float_capture(cpiSamples, 2);
    std::vector<Sample> prefix(53), rest(cpiSamples + 47);
    for (std::size_t i = 0; i < prefix.size(); ++i) prefix[i] = {float(i), -1.0f};
    for (std::size_t i = 0; i < rest.size(); ++i) rest[i] = {float(i) * 0.125f, float(i) * -0.25f};
    fifoVec.push_back_batch(prefix.data(), prefix.size());
    fifoPtr.push_back_batch(prefix.data(), prefix.size());
    fifoVec.discard_front(19);
    fifoPtr.discard_front(19);
    fifoVec.push_back_batch(rest.data(), rest.size());
    fifoPtr.push_back_batch(rest.data(), rest.size());

    // Non-zero front offset makes the block fragmented (not intact).
    REQUIRE_FALSE(fifoPtr.front_float_is_intact(cpiSamples));
    REQUIRE_THROWS_AS(fifoPtr.drain_front_float_into(cpiSamples, static_cast<Sample*>(nullptr)), std::invalid_argument);
    REQUIRE_THROWS_AS(fifoPtr.drain_front_float_into(uint32_t(fifoPtr.get_length() + 1u), prefix.data()), std::runtime_error);

    std::vector<Sample> outVec(cpiSamples), outPtr(cpiSamples);
    fifoVec.drain_front_float_into(cpiSamples, outVec);
    const auto xfer = fifoPtr.drain_front_float_into(cpiSamples, outPtr.data());
    REQUIRE(xfer.swapped == 0);
    REQUIRE(xfer.copied == cpiSamples);
    REQUIRE(fifoVec.get_length() == fifoPtr.get_length());
    REQUIRE(std::memcmp(outVec.data(), outPtr.data(), cpiSamples * sizeof(Sample)) == 0);
  }
}

namespace {
template <class T>
struct ThrowingControlBlockAlloc {
  using value_type = T;
  ThrowingControlBlockAlloc() noexcept = default;
  template <class U>
  ThrowingControlBlockAlloc(const ThrowingControlBlockAlloc<U>&) noexcept {}
  T* allocate(std::size_t) { throw std::bad_alloc(); }
  void deallocate(T*, std::size_t) noexcept {}
  template <class U>
  bool operator==(const ThrowingControlBlockAlloc<U>&) const noexcept { return true; }
  template <class U>
  bool operator!=(const ThrowingControlBlockAlloc<U>&) const noexcept { return false; }
};
} // namespace

TEST_CASE("GpuWorkerTransport shared_ptr control-block bad_alloc releases mapping exactly once", "[transport-wire]") {
  // 1. Injected control-block allocation failure via the exact production helper:
  //    std::bad_alloc must propagate and release callback must fire EXACTLY ONCE (never twice).
  {
    int releaseCount = 0;
    void* releasedPtr = nullptr;
    size_t releasedSize = 0;
    alignas(16) uint8_t sentinel[64]{};
    void* const fakeMapping = sentinel;
    constexpr size_t fakeSize = 4096u;

    REQUIRE_THROWS_AS(
      blah2::gpu_worker_transport::adoptMappedSharedOwner(
        fakeMapping, fakeSize,
        [&](void* p, size_t len) noexcept {
          ++releaseCount;
          releasedPtr = p;
          releasedSize = len;
        },
        ThrowingControlBlockAlloc<uint8_t>{}),
      std::bad_alloc);
    REQUIRE(releaseCount == 1);
    REQUIRE(releasedPtr == fakeMapping);
    REQUIRE(releasedSize == fakeSize);
  }

  // 2. Real anonymous mmap adopted with injected control-block bad_alloc unmaps cleanly once.
  {
    const long page = sysconf(_SC_PAGESIZE);
    REQUIRE(page > 0);
    const size_t mappedSize = size_t(page);
    void* const mapping = mmap(nullptr, mappedSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    REQUIRE(mapping != MAP_FAILED);
    int unmapCount = 0;
    int unmapRc = -1;
    REQUIRE_THROWS_AS(
      blah2::gpu_worker_transport::adoptMappedSharedOwner(
        mapping, mappedSize,
        [&](void* p, size_t len) noexcept {
          ++unmapCount;
          unmapRc = munmap(p, len);
        },
        ThrowingControlBlockAlloc<uint8_t>{}),
      std::bad_alloc);
    REQUIRE(unmapCount == 1);
    REQUIRE(unmapRc == 0);
  }

  // 3. Normal success path: release fires zero times while copies exist, then exactly once on last drop.
  {
    int releaseCount = 0;
    void* releasedPtr = nullptr;
    size_t releasedSize = 0;
    alignas(16) uint8_t sentinel[64]{};
    void* const fakeMapping = sentinel;
    constexpr size_t fakeSize = 8192u;
    {
      auto owner = blah2::gpu_worker_transport::adoptMappedSharedOwner(
        fakeMapping, fakeSize,
        [&](void* p, size_t len) noexcept {
          ++releaseCount;
          releasedPtr = p;
          releasedSize = len;
        });
      REQUIRE(owner.get() == fakeMapping);
      REQUIRE(releaseCount == 0);
      auto copy = owner;
      owner.reset();
      REQUIRE(releaseCount == 0);
      REQUIRE(copy.get() == fakeMapping);
    }
    REQUIRE(releaseCount == 1);
    REQUIRE(releasedPtr == fakeMapping);
    REQUIRE(releasedSize == fakeSize);
  }
}

TEST_CASE("SharedSource noncanonical VW_OPT_QUEUE and VW_OPT_OUTPUT bit-exact GPU parity", "[transport-gpu]") {
  const std::string gpuDev = selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
  if (gpuDev.empty()) {
    SKIP("No selectable resident GPU device available on this host");
  }

  const auto base = runSharedSourceBank(gpuDev, false, false, -1, false);
  const auto leaseOnly = runSharedSourceBank(gpuDev, false, false, -1, true);
  const auto queueOnly = runSharedSourceBank(gpuDev, true, false, -1, false);
  const auto outOnly = runSharedSourceBank(gpuDev, false, true, -1, false);
  const auto both = runSharedSourceBank(gpuDev, true, true, -1, true);
  const auto overflowFallback = runSharedSourceBank(gpuDev, true, true, 0, false);

  // Confirm all 10 valid CPIs accepted and produced non-trivial detections
  REQUIRE(base.accepted.size() == 10);
  for (bool ok : base.accepted) REQUIRE(ok);

  // Verify non-trivial detections exist so staging & overflow fallback are genuinely exercised
  bool anyDet = false;
  for (const auto& line : base.detLines) if (!line.empty()) anyDet = true;
  REQUIRE(anyDet);

  const auto checkEqual = [&](const RunDigest& cand) {
    REQUIRE(cand.accepted == base.accepted);
    REQUIRE(cand.detLines == base.detLines);
    REQUIRE(cand.trackLines == base.trackLines);
    REQUIRE(cand.ccrDb.size() == base.ccrDb.size());
    for (size_t i = 0; i < base.ccrDb.size(); ++i) {
      REQUIRE(cand.ccrDb[i] == base.ccrDb[i]);
    }
  };

  checkEqual(leaseOnly);
  checkEqual(queueOnly);
  checkEqual(outOnly);
  checkEqual(both);
  checkEqual(overflowFallback);

  // Confirm VW_OPT_OUTPUT=1 genuinely reduced fused import payload by cells * 8 bytes
  REQUIRE(outOnly.mapImportBytes.size() == base.mapImportBytes.size());
  REQUIRE(outOnly.mapImportBytes.front() < base.mapImportBytes.front());
  REQUIRE(both.mapImportBytes == outOnly.mapImportBytes);
  REQUIRE(leaseOnly.mapImportBytes == base.mapImportBytes);
  REQUIRE(queueOnly.mapImportBytes == base.mapImportBytes);
}

TEST_CASE("SharedSource VW_OPT_QUEUE rejection-safe history non-advancement", "[transport-gpu-reject]") {
  const std::string gpuDev = selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
  if (gpuDev.empty()) {
    SKIP("No selectable resident GPU device available on this host");
  }
  const auto base = runDirectSessionWithRejection(gpuDev, false, false);
  const auto optQ = runDirectSessionWithRejection(gpuDev, true, false);
  const auto optBoth = runDirectSessionWithRejection(gpuDev, true, true);

  REQUIRE(base.accepted.size() == 4);
  REQUIRE(base.accepted[0]);
  REQUIRE(base.accepted[1]);
  REQUIRE(base.accepted[2]);
  REQUIRE_FALSE(base.accepted[3]); // CPI 3 rejected!
  REQUIRE(optQ.accepted == base.accepted);
  REQUIRE(optBoth.accepted == base.accepted);
  REQUIRE(optQ.availableCpis == base.availableCpis);
  REQUIRE(optBoth.availableCpis == base.availableCpis);
  REQUIRE(optQ.detCounts == base.detCounts);
  REQUIRE(optBoth.detCounts == base.detCounts);
  REQUIRE(optQ.detSummaries == base.detSummaries);
  REQUIRE(optBoth.detSummaries == base.detSummaries);
  REQUIRE(base.fenceWaits.size() == 3);
  REQUIRE(optQ.fenceWaits.size() == 3);
  REQUIRE(optBoth.fenceWaits.size() == 3);
  for (size_t i = 0; i < base.fenceWaits.size(); ++i) {
    // Baseline: 2 reference waits (captured reference + commitDevice) + 5 radar waits + postprocess readback waits (>=8, typically 11);
    // VW_OPT_QUEUE=1 collapses all post-reference radar + postprocess readback waits into 1 combined submit (total 3).
    REQUIRE(base.fenceWaits[i] >= 8u);
    REQUIRE(optQ.fenceWaits[i] == 3u);
    REQUIRE(optBoth.fenceWaits[i] == 3u);
    REQUIRE(base.fenceWaits[i] - optQ.fenceWaits[i] >= 5u);
  }
}

TEST_CASE("GPU-resident ATSC auto clutter reference guard causal flip and stay-remod", "[atsc-auto-clutter-gpu]") {
  const std::string gpuDev = selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
  if (gpuDev.empty()) {
    SKIP("No selectable resident GPU device available on this host");
  }

  constexpr uint32_t fs = 6144000u;
  constexpr uint32_t cpiSamples = 491520u; // 80 ms @ 6.144 MS/s (>= 3 ATSC field syncs)
  constexpr double cpiSeconds = double(cpiSamples) / double(fs);
  constexpr uint32_t chCount = 2u;

  const auto syms = conditioning::generateAtsc8VsbFields(5u, 0xA75C2026ULL);
  conditioning::AtscModulationParams txParams{};
  txParams.sampleRateHz = double(fs);
  txParams.symbolRateHz = conditioning::kAtscSymbolRateHz;
  txParams.startSymbolOffset = 12345.25;
  txParams.cfoHz = 45.0;
  txParams.complexGain = std::polar(1.0, 0.3);
  txParams.includePilot = true;
  std::vector<std::complex<double>> cleanAtsc;
  conditioning::modulateAtscSymbolsToBaseband(syms, cpiSamples, txParams, cleanAtsc);

  auto runScenario = [&](bool rawBeatsRemod, bool optQueue, uint32_t totalCpis,
                         uint32_t switchToCleanAtCpi = 999u) {
    ScopedEnv eQueue("VW_OPT_QUEUE", optQueue ? "1" : "0");
    ScopedEnv eOut("VW_OPT_OUTPUT", optQueue ? "1" : "0");
    wideband_gpu::Config gcfg{};
    gcfg.inputRateHz = fs;
    gcfg.channels = chCount;
    gcfg.maxInputSamples = cpiSamples;
    wideband_gpu::LaneConfig lcfg{};
    lcfg.frequencyHz = 539000000ULL;
    lcfg.decimation = 1u;
    lcfg.centerOffsetHz = 0.0;
    lcfg.taps = {1.0};
    gcfg.lanes = {lcfg};

    iq::SignalDefinition def{};
    def.id = rawBeatsRemod ? "ATSC-AUTO-RAW" : "ATSC-AUTO-REMOD";
    def.standard = "ATSC";
    def.atscReferenceMode = "atsc_remodulation";
    def.frequencyHz = lcfg.frequencyHz;
    def.outputRateHz = fs;
    def.occupiedBandwidthHz = 5500000;
    def.tapsPerPhase = 1;
    def.hasInputRoles = true;
    def.referenceChannel = 0;
    def.surveillanceChannels = {1};

    GpuProcessOptions opts{};
    opts.startupMs = 60000u;
    opts.frameMs = 30000u;
    opts.allocationLimitBytes = 2ULL << 30;
    auto shSource = resident::createSharedSource(gcfg, gpuDev, opts);

    pipeline::RadarConfig cfg{};
    cfg.cpiSeconds = cpiSeconds;
    cfg.delayMin = -4;
    cfg.delayMax = 60;
    cfg.dopplerMin = -120;
    cfg.dopplerMax = 120;
    cfg.clutterFollowsAmbiguity = true;
    cfg.clutterDelayMin = -4;
    cfg.clutterDelayMax = 61;
    cfg.delayReferenceRateHz = fs;
    cfg.pfa = 1e-5;
    cfg.guardCells = 2;
    cfg.trainingCells = 8;
    cfg.minimumDelay = 3;
    cfg.minimumDopplerHz = 12.0;
    cfg.centroidRadius = 3;
    cfg.referenceChannel = 0;
    cfg.surveillanceChannels = {1};
    cfg.accelerationMode = "gpu-resident";
    cfg.accelerationDevice = gpuDev;
    cfg.workers = 1;
    cfg.laneWorkers = 1;
    cfg.offlineReplay = true;
    cfg.liveCanonicalResidentEligible = false;
    cfg.sharedCaptureSource = shSource;
    cfg.stages.clutter = true;
    cfg.stages.detection = true;
    cfg.stages.tracking = false;
    cfg.atscRemodClutterReference = "auto";
    cfg.atscRemodBlankSyncs = true;
    cfg.atscRemodWhiten = true;
    cfg.atscRemodWhiteningReg = 0.05;
    cfg.sparseEcaCd.enabled = true;
    cfg.sparseEcaCd.minLag = 8;
    cfg.sparseEcaCd.maxLag = 48;
    cfg.sparseEcaCd.maxLags = 4;

    pipeline::RadarBank bank(fs, chCount, {def}, cfg);
    bank.prepareStartup();

    std::mt19937 rng(rawBeatsRemod ? 1111u : 2222u);
    std::normal_distribution<float> norm(0.0f, 1.0f);
    std::vector<std::complex<float>> refBuf(cpiSamples), survBuf(cpiSamples);
    std::vector<pipeline::RadarFrame> outFrames;
    const double twoPi = 2.0 * std::acos(-1.0);

    for (uint32_t cpi = 0; cpi < totalCpis; ++cpi) {
      const bool rawCase = rawBeatsRemod && (cpi < switchToCleanAtCpi);
      for (uint32_t i = 0; i < cpiSamples; ++i) {
        const auto tx = std::complex<float>(float(cleanAtsc[i].real()), float(cleanAtsc[i].imag()));
        if (rawCase) {
          // Strong out-of-band / non-ATSC CW+noise component present in BOTH ref and surv:
          // ATSC remod locks cleanly (>15 dB MER) but strips the interferer, so raw WH beats remod WH.
          const double ph = twoPi * 2900000.0 * double(i) / double(fs);
          const std::complex<float> oob = 0.30f * std::complex<float>(float(std::cos(ph)), float(std::sin(ph)));
          refBuf[i] = tx + oob + 0.01f * std::complex<float>(norm(rng), norm(rng));
          survBuf[i] = 0.8f * (tx + oob) + 0.005f * std::complex<float>(norm(rng), norm(rng));
        } else {
          // Noisy ref channel vs clean direct-path ATSC clutter in surv:
          // Clean remodulated reference cancels direct-path clutter much better than noisy raw ref.
          refBuf[i] = tx + 0.14f * std::complex<float>(norm(rng), norm(rng));
          survBuf[i] = 0.8f * tx + 0.005f * std::complex<float>(norm(rng), norm(rng));
        }
      }
      const uint64_t baseSample = uint64_t(cpi) * cpiSamples;
      wideband_gpu::Backend::InputView raw{};
      raw.samples = cpiSamples;
      raw.channels = {refBuf.data(), survBuf.data()};
      auto dispatch = shSource->pushRaw(raw, baseSample, 1u);
      const auto& lane = dispatch.lanes.at(0);
      iq::CoherentSamples cs;
      cs.firstInputSample = baseSample + lane.firstRemainder;
      cs.hasFirstInputSample = lane.outputSamples > 0;
      cs.inputSamplesPerOutput = lane.decimation;
      cs.groupDelayInputSamples = 0.0;
      cs.deviceRange = iq::CoherentSamples::DeviceRange{
        shSource, 1u, baseSample, 0u, chCount, lane.outputSamples};
      std::vector<iq::SignalBlock> sigBlocks;
      sigBlocks.push_back({def.id, def.frequencyHz, std::move(cs), def.frontendPlan});
      pipeline::LiveTemporalIdentity live{};
      live.captureEpoch = 1u;
      live.timestampMs = 1700000000000ULL + uint64_t(cpi) * 80ULL;
      live.samplePositionAvailable = true;
      live.publicationSequence = cpi + 1u;
      live.captureSamples = std::array<uint64_t, 2>{baseSample, baseSample + cpiSamples};
      auto frames = bank.process(std::move(sigBlocks), live);
      REQUIRE(frames.size() == 1u);
      outFrames.push_back(std::move(frames[0]));
    }
    return outFrames;
  };

  // Scenario A (VW_OPT_QUEUE=1): Raw beats remod -> CPI 0 & 1 stay causal (remod), CPI 2 flips to raw,
  // and CPI 18 periodic probe with primaryUsedRaw=1 exercises saveAltRemod + probeCastRemod on clean signal!
  {
    const auto frames = runScenario(true, true, 19u, 18u);
    REQUIRE(frames.size() == 19u);
    for (size_t i = 0; i < 3u; ++i) {
      REQUIRE(frames[i].acceleration.gpuExecutionBackend == "vulkan-resident");
      REQUIRE(frames[i].clutterGpuExecuted);
      REQUIRE_FALSE(frames[i].clutterCpuExecuted);
      REQUIRE(frames[i].atscReferenceEffective == "atsc_remodulation");
      REQUIRE(frames[i].atscRemodClutterDeltaCcrDb.has_value());
      REQUIRE(*frames[i].atscRemodClutterDeltaCcrDb < -1.0);
    }
    REQUIRE_FALSE(frames[0].atscRemodClutterGuardUsedRaw);
    REQUIRE_FALSE(frames[1].atscRemodClutterGuardUsedRaw);
    REQUIRE(frames[2].atscRemodClutterGuardUsedRaw);
    REQUIRE(frames[2].clutterMetrics.available);
    REQUIRE(frames[0].clutterMetrics.available);
    REQUIRE(frames[2].clutterMetrics.ccrDb > frames[0].clutterMetrics.ccrDb + 5.0);
    // CPI 18 executes with primaryUsedRaw=1 and probes alternate clean remod -> positive deltaCcrDb!
    REQUIRE(frames[18].atscRemodClutterGuardUsedRaw);
    REQUIRE(frames[18].atscRemodClutterDeltaCcrDb.has_value());
    REQUIRE(*frames[18].atscRemodClutterDeltaCcrDb > 0.5);
  }

  // Scenario B (legacy VW_OPT_QUEUE=0): Remod beats raw -> stays remod across all 3 CPIs with positive deltaCcrDb!
  {
    const auto frames = runScenario(false, false, 3u);
    REQUIRE(frames.size() == 3u);
    for (size_t i = 0; i < 3u; ++i) {
      REQUIRE(frames[i].acceleration.gpuExecutionBackend == "vulkan-resident");
      REQUIRE(frames[i].clutterGpuExecuted);
      REQUIRE_FALSE(frames[i].clutterCpuExecuted);
      REQUIRE(frames[i].atscReferenceEffective == "atsc_remodulation");
      REQUIRE_FALSE(frames[i].atscRemodClutterGuardUsedRaw);
      REQUIRE(frames[i].atscRemodClutterDeltaCcrDb.has_value());
      REQUIRE(*frames[i].atscRemodClutterDeltaCcrDb > 0.5);
    }
  }
}

TEST_CASE("Canonical 8-CPI GPU-resident ATSC auto clutter guard triggers conditioningReset on clutRaw flip",
          "[atsc-auto-clutter-canonical-gpu]") {
  const std::string gpuDev = selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
  if (gpuDev.empty()) {
    SKIP("No selectable resident GPU device available on this host");
  }

  constexpr uint32_t fs = 6144000u;
  constexpr uint32_t cpiSamples = 491520u; // 80 ms @ 6.144 MS/s
  constexpr double cpiSeconds = double(cpiSamples) / double(fs);
  constexpr uint32_t chCount = 2u;

  const auto syms = conditioning::generateAtsc8VsbFields(5u, 0xC0A15001ULL);
  conditioning::AtscModulationParams txParams{};
  txParams.sampleRateHz = double(fs);
  txParams.symbolRateHz = conditioning::kAtscSymbolRateHz;
  txParams.startSymbolOffset = 12345.25;
  txParams.cfoHz = 45.0;
  txParams.complexGain = std::polar(1.0, 0.3);
  txParams.includePilot = true;
  std::vector<std::complex<double>> cleanAtsc;
  conditioning::modulateAtscSymbolsToBaseband(syms, cpiSamples, txParams, cleanAtsc);

  wideband_gpu::Config gcfg{};
  gcfg.inputRateHz = fs;
  gcfg.channels = chCount;
  gcfg.maxInputSamples = cpiSamples;
  wideband_gpu::LaneConfig lcfg{};
  lcfg.frequencyHz = 539000000ULL;
  lcfg.decimation = 1u;
  lcfg.centerOffsetHz = 0.0;
  lcfg.taps = {1.0};
  gcfg.lanes = {lcfg};

  iq::SignalDefinition def{};
  def.id = "ATSC-CANONICAL-AUTO";
  def.standard = "ATSC";
  def.atscReferenceMode = "atsc_remodulation";
  def.frequencyHz = lcfg.frequencyHz;
  def.outputRateHz = fs;
  def.occupiedBandwidthHz = 5500000;
  def.tapsPerPhase = 1;
  def.hasInputRoles = true;
  def.referenceChannel = 0;
  def.surveillanceChannels = {1};

  GpuProcessOptions opts{};
  opts.startupMs = 60000u;
  opts.frameMs = 30000u;
  opts.allocationLimitBytes = 2ULL << 30;
  auto shSource = resident::createSharedSource(gcfg, gpuDev, opts);

  pipeline::RadarConfig cfg{};
  cfg.cpiSeconds = cpiSeconds;
  cfg.delayMin = -4;
  cfg.delayMax = 1020;
  cfg.dopplerMin = -400;
  cfg.dopplerMax = 400;
  cfg.clutterFollowsAmbiguity = false;
  cfg.clutterDelayMin = -4;
  cfg.clutterDelayMax = 61;
  cfg.delayReferenceRateHz = fs;
  cfg.pfa = 1e-5;
  cfg.guardCells = 2;
  cfg.trainingCells = 8;
  cfg.minimumDelay = 3;
  cfg.minimumDopplerHz = 12.0;
  cfg.centroidRadius = 3;
  cfg.trackerM = 3;
  cfg.trackerN = 25;
  cfg.trackerDelete = 10;
  cfg.trackerMaximumAcceleration = 20.0;
  cfg.trackerMinimumSnrDb = 5.0;
  cfg.trackerNormalizedInnovationGate = true;
  cfg.trackerRecovery.stationaryClutter = false;
  cfg.trackerRecovery.persistenceCpis = 0u;
  cfg.trackerRecovery.maximumDopplerHz = 0.0;
  cfg.referenceChannel = 0;
  cfg.surveillanceChannels = {1};
  cfg.accelerationMode = "gpu-resident";
  cfg.accelerationDevice = gpuDev;
  cfg.workers = 1;
  cfg.laneWorkers = 1;
  cfg.offlineReplay = true;
  cfg.fixedPublicationSourceEpoch = 1u;
  cfg.liveCanonicalResidentEligible = true;
  cfg.sharedCaptureSource = shSource;
  cfg.stages.clutter = true;
  cfg.stages.detection = true;
  cfg.stages.tracking = true;
  cfg.advanced.trackBeforeDetect = true;
  cfg.advanced.detectorIntegrationCpis = 8u;
  cfg.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(1u, 1u, true);
  cfg.advanced.trackerGpuCapacityConfigured = true;
  cfg.residentProductTemplate.emplace();
  cfg.residentProductTemplate->tracker.capacity = 64u;
  cfg.advanced.coherentIntegration.enabled = true;
  cfg.advanced.coherentIntegration.policy = detection::CoherentResearchPolicy::fixedHypothesisPublicationV1;
  cfg.multiChannelCoherent.enabled = false;
  cfg.atscRemodClutterReference = "auto";
  cfg.atscRemodBlankSyncs = true;
  cfg.atscRemodWhiten = true;
  cfg.atscRemodWhiteningReg = 0.05;

  pipeline::RadarBank bank(fs, chCount, {def}, cfg);
  bank.prepareStartup();

  std::mt19937 rng(3333u);
  std::normal_distribution<float> norm(0.0f, 1.0f);
  std::vector<std::complex<float>> refBuf(cpiSamples), survBuf(cpiSamples);
  std::vector<pipeline::RadarFrame> frames;
  const double twoPi = 2.0 * std::acos(-1.0);

  for (uint32_t cpi = 0; cpi < 4u; ++cpi) {
    for (uint32_t i = 0; i < cpiSamples; ++i) {
      const auto tx = std::complex<float>(float(cleanAtsc[i].real()), float(cleanAtsc[i].imag()));
      const double ph = twoPi * 2900000.0 * double(i) / double(fs);
      const std::complex<float> oob = 0.30f * std::complex<float>(float(std::cos(ph)), float(std::sin(ph)));
      refBuf[i] = tx + oob + 0.01f * std::complex<float>(norm(rng), norm(rng));
      survBuf[i] = 0.8f * (tx + oob) + 0.005f * std::complex<float>(norm(rng), norm(rng));
    }
    const uint64_t baseSample = uint64_t(cpi) * cpiSamples;
    wideband_gpu::Backend::InputView raw{};
    raw.samples = cpiSamples;
    raw.channels = {refBuf.data(), survBuf.data()};
    auto dispatch = shSource->pushRaw(raw, baseSample, 1u);
    const auto& lane = dispatch.lanes.at(0);
    iq::CoherentSamples cs;
    cs.firstInputSample = baseSample + lane.firstRemainder;
    cs.hasFirstInputSample = lane.outputSamples > 0;
    cs.inputSamplesPerOutput = lane.decimation;
    cs.groupDelayInputSamples = 0.0;
    cs.deviceRange = iq::CoherentSamples::DeviceRange{
      shSource, 1u, baseSample, 0u, chCount, lane.outputSamples};
    std::vector<iq::SignalBlock> sigBlocks;
    sigBlocks.push_back({def.id, def.frequencyHz, std::move(cs), def.frontendPlan});
    pipeline::LiveTemporalIdentity live{};
    live.captureEpoch = 1u;
    live.timestampMs = 1700000000000ULL + uint64_t(cpi) * 80ULL;
    live.samplePositionAvailable = true;
    live.publicationSequence = cpi + 1u;
    live.captureSamples = std::array<uint64_t, 2>{baseSample, baseSample + cpiSamples};
    auto out = bank.process(std::move(sigBlocks), live);
    REQUIRE(out.size() == 1u);
    frames.push_back(std::move(out[0]));
  }

  REQUIRE(frames.size() == 4u);
  for (size_t i = 0; i < 4u; ++i) {
    REQUIRE(frames[i].acceleration.gpuExecutionBackend == "vulkan-resident");
    REQUIRE(frames[i].atscReferenceEffective == "atsc_remodulation");
    REQUIRE(frames[i].residentProducts.has_value());
    REQUIRE(frames[i].residentProducts->fixedPublication);
    REQUIRE(frames[i].atscRemodClutterDeltaCcrDb.has_value());
    REQUIRE(*frames[i].atscRemodClutterDeltaCcrDb < -1.0);
  }
  // CPI 0 & 1 execute with remod (clutRaw=0): streak builds 1 -> 2 (2-CPI bank eligible on CPI 1)
  REQUIRE_FALSE(frames[0].atscRemodClutterGuardUsedRaw);
  REQUIRE(frames[0].residentProducts->fixedCoverage.eligibleMask == 0u);
  REQUIRE_FALSE(frames[1].atscRemodClutterGuardUsedRaw);
  REQUIRE(frames[1].residentProducts->fixedCoverage.eligibleMask == 1u);
  // CPI 2 flips causally to raw (clutRaw=1): canonical metadata_[30] changes 2 -> 3,
  // resetting coherent streak back to 1 (eligibleMask=0) with ExclusionReason::conditioningReset!
  REQUIRE(frames[2].atscRemodClutterGuardUsedRaw);
  REQUIRE(frames[2].residentProducts->fixedCoverage.eligibleMask == 0u);
  REQUIRE(frames[2].residentProducts->fixedCoverage.exclusionReason ==
          canonical_gpu_detections::ExclusionReason::conditioningReset);
  // CPI 3 stays raw (metadata_[30]=3 unchanged): coherent streak rebuilds to 2 (eligibleMask=1)!
  REQUIRE(frames[3].atscRemodClutterGuardUsedRaw);
  REQUIRE(frames[3].residentProducts->fixedCoverage.eligibleMask == 1u);
}

TEST_CASE("Resident ATSC auto clutter guard commit idempotency, checkpoint restore reset, and Op::abort",
          "[atsc-auto-clutter-abort-gpu]") {
  const std::string gpuDev = selectResidentGpuDevice(queryGpuDriverStatus(), "auto");
  if (gpuDev.empty()) {
    SKIP("No selectable resident GPU device available on this host");
  }
  constexpr uint32_t fs = 6144000u;
  constexpr uint32_t cpiSamples = 491520u;
  constexpr uint32_t chCount = 2u;

  const auto syms = conditioning::generateAtsc8VsbFields(5u, 0xAB047001ULL);
  conditioning::AtscModulationParams txParams{};
  txParams.sampleRateHz = double(fs);
  txParams.symbolRateHz = conditioning::kAtscSymbolRateHz;
  txParams.startSymbolOffset = 12345.25;
  txParams.cfoHz = 45.0;
  txParams.complexGain = std::polar(1.0, 0.3);
  txParams.includePilot = true;
  std::vector<std::complex<double>> cleanAtsc;
  conditioning::modulateAtscSymbolsToBaseband(syms, cpiSamples, txParams, cleanAtsc);

  wideband_gpu::Config gcfg{};
  gcfg.inputRateHz = fs;
  gcfg.channels = chCount;
  gcfg.maxInputSamples = cpiSamples;
  gcfg.lanes.push_back({539000000ULL, 1u, 0.0, {1.0}});

  GpuProcessOptions opts{};
  opts.startupMs = 60000u;
  opts.frameMs = 30000u;
  opts.allocationLimitBytes = 2ULL << 30;
  auto shSource = resident::createSharedSource(gcfg, gpuDev, opts);

  Config c{};
  c.sampleRate = double(fs);
  c.inputChannels = chCount;
  c.geometry.kind = GpuWorkKind::radar;
  c.geometry.clutterSamples = cpiSamples;
  c.geometry.channels = 1u;
  c.geometry.doppler = 19u;
  c.correlation = cpiSamples / c.geometry.doppler;
  c.geometry.delayMin = -4;
  c.geometry.delays = 65u;
  c.geometry.clutterDelayMin = -4;
  c.geometry.clutterBins = 65u;
  c.geometry.range = gpu_memory::nextSmooth(c.correlation + 60u + 1u);
  c.surveillanceChannels = {1u};
  c.delayAxis.resize(c.geometry.delays);
  for (uint32_t i = 0; i < c.geometry.delays; ++i) c.delayAxis[i] = c.geometry.delayMin + int32_t(i);
  const double trueCpi = double(c.correlation) * c.geometry.doppler / c.sampleRate;
  const double res = 1.0 / trueCpi;
  c.dopplerAxis.resize(c.geometry.doppler);
  for (uint32_t i = 0; i < c.geometry.doppler; ++i) {
    const int64_t rel = int64_t(i) - c.geometry.doppler / 2;
    c.dopplerAxis[i] = rel < 0 ? -double(-rel) * res : double(rel) * res;
  }
  c.reference.mode = ReferenceMode::capturedDedicated;
  c.reference.channels = {0u};
  c.reference.bandwidthHz = 2000.0;
  c.reference.centreHz = 539000000.0;
  c.reference.atscRemodulation = true;
  c.reference.atscRemodClutterAuto = true;
  const double specRes = c.sampleRate / c.geometry.clutterSamples;
  const uint32_t dec = uint32_t(std::min<double>(
    c.geometry.clutterSamples, std::max(1.0, std::ceil(c.reference.bandwidthHz / specRes))));
  c.spectrumBins = 1u + (c.geometry.clutterSamples - 1u) / dec;
  c.epoch = 1u;
  c.device = gpuDev;
  c.coherent.enabled = false;
  c.coherent.deviceSource = true;
  c.coherent.sourceEpoch = 1u;
  c.coherent.sourcePlan = 0x11223344ULL;
  c.coherent.sourceLane = 0u;
  c.coherent.sourceSamplesPerCpi = cpiSamples;
  c.coherent.captureSampleRateHz = fs;
  c.coherent.delaySampleRateHz = fs;
  c.coherent.cpiHopSeconds = double(cpiSamples) / double(fs);
  c.presence = wire::mandatoryPresence(c);

  auto session = shSource->createLane(c, opts);
  std::mt19937 rng(4444u);
  std::normal_distribution<float> norm(0.0f, 1.0f);
  std::vector<std::complex<float>> refBuf(cpiSamples), survBuf(cpiSamples);
  const double twoPi = 2.0 * std::acos(-1.0);
  uint64_t logicalId = 0u, seq = 0u;

  std::array<uint8_t, 256> savedRefCp{};
  bool haveSavedRefCp = false;

  auto runFrame = [&](uint32_t cpiIdx, bool doCommit, bool duplicateCommit = false, bool captureCp = false) {
    for (uint32_t i = 0; i < cpiSamples; ++i) {
      const auto tx = std::complex<float>(float(cleanAtsc[i].real()), float(cleanAtsc[i].imag()));
      const double ph = twoPi * 2900000.0 * double(i) / double(fs);
      const std::complex<float> oob = 0.30f * std::complex<float>(float(std::cos(ph)), float(std::sin(ph)));
      refBuf[i] = tx + oob + 0.01f * std::complex<float>(norm(rng), norm(rng));
      survBuf[i] = 0.8f * (tx + oob) + 0.005f * std::complex<float>(norm(rng), norm(rng));
    }
    const uint64_t baseSample = uint64_t(cpiIdx) * cpiSamples;
    wideband_gpu::Backend::InputView raw{};
    raw.samples = cpiSamples;
    raw.channels = {refBuf.data(), survBuf.data()};
    (void)shSource->pushRaw(raw, baseSample, 1u);
    Frame f{++logicalId, ++seq, 1700000000000ULL + uint64_t(cpiIdx) * 80ULL,
            {1u, c.coherent.sourcePlan, baseSample, baseSample + cpiSamples, 0u}};
    session->begin(f);
    const auto refOut = session->receiveReferenceReady();
    if (captureCp && refOut.referenceCheckpoint.data && refOut.referenceCheckpoint.size == 256u) {
      std::memcpy(savedRefCp.data(), refOut.referenceCheckpoint.data, 256u);
      haveSavedRefCp = true;
    }
    const auto out = session->receivePrepared();
    const bool usedRaw = out.clutterGuardUsedRaw;
    const bool hasDelta = out.clutterGuardDeltaValid;
    const double delta = out.clutterGuardDeltaCcrDb;
    if (doCommit) {
      session->commit(out.trackerToken);
      if (duplicateCommit) {
        session->commit(out.trackerToken);
      }
      session->published();
    } else {
      session->abort(out.trackerToken);
    }
    return std::tuple<bool, bool, double>{usedRaw, hasDelta, delta};
  };

  // CPI 0: commit 1st degraded probe twice (duplicate Op::commit MUST be idempotent and NOT double-count!)
  const auto [u0, d0v, d0] = runFrame(0u, true, true, true);
  REQUIRE_FALSE(u0); REQUIRE(d0v); REQUIRE(d0 < -1.0);
  REQUIRE(haveSavedRefCp);
  // CPI 1: MUST still use remod (only 1 committed probe despite duplicate commit), then commit 2nd probe
  const auto [u1, d1v, d1] = runFrame(1u, true);
  REQUIRE_FALSE(u1); REQUIRE(d1v); REQUIRE(d1 < -1.0);
  // CPI 2: flips causally to raw after 2 committed probes
  const auto [u2, d2v, d2] = runFrame(2u, true);
  REQUIRE(u2); REQUIRE(d2v); REQUIRE(d2 < -1.0);

  // Restore reference checkpoint: MUST reset clutterRefGuard_ alongside atscRemod_!
  session->restore({savedRefCp.data(), savedRefCp.size()}, {});
  // CPI 3 (1st frame after restore): back on remod!
  const auto [u3, d3v, d3] = runFrame(3u, true);
  REQUIRE_FALSE(u3); REQUIRE(d3v); REQUIRE(d3 < -1.0);
  // CPI 4 (2nd frame after restore): still remod (needs 2 fresh consecutive degraded probes)
  const auto [u4, d4v, d4] = runFrame(4u, true);
  REQUIRE_FALSE(u4); REQUIRE(d4v); REQUIRE(d4 < -1.0);
  // CPI 5 (3rd frame after restore): flips to raw again!
  const auto [u5, d5v, d5] = runFrame(5u, true);
  REQUIRE(u5); REQUIRE(d5v); REQUIRE(d5 < -1.0);
  // CPI 6: Op::abort on prepared frame cleanly discards staged guard state and transitions to Phase::rejected
  const auto [u6, d6v, d6] = runFrame(6u, false);
  REQUIRE(u6); REQUIRE(d6v); REQUIRE(d6 < -1.0);
  REQUIRE(session->phase() == Phase::rejected);
  session->stop();
  session.reset();
  shSource.reset();
}
