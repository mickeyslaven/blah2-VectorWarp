#include <catch2/catch_test_macros.hpp>

#include "capture/Recording.h"
#include "process/conditioning/Atsc8VsbCodec.h"
#include "process/pipeline/CanonicalRadar.h"

#include <cmath>
#include <complex>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <random>
#include <unistd.h>
#include <vector>

using namespace blah2;
using namespace blah2::conditioning;
using namespace blah2::pipeline;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct EchoTap {
  double delaySamples;
  std::complex<double> gain;
};

void radix2Fft(std::vector<std::complex<double>>& x, bool inv) {
  const std::size_t n = x.size();
  for (std::size_t i = 1, j = 0; i < n; ++i) {
    std::size_t bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(x[i], x[j]);
  }
  const double dir = inv ? 1.0 : -1.0;
  for (std::size_t len = 2; len <= n; len <<= 1) {
    const double ang = dir * 2.0 * kPi / static_cast<double>(len);
    const std::complex<double> wlen(std::cos(ang), std::sin(ang));
    for (std::size_t i = 0; i < n; i += len) {
      std::complex<double> w(1.0, 0.0);
      for (std::size_t j = 0; j < len / 2; ++j) {
        const auto u = x[i + j];
        const auto v = x[i + j + len / 2] * w;
        x[i + j] = u + v;
        x[i + j + len / 2] = u - v;
        w *= wlen;
      }
    }
  }
  if (inv) {
    const double invN = 1.0 / static_cast<double>(n);
    for (auto& v : x) v *= invN;
  }
}

std::vector<std::complex<double>> applyExactChannel(
    const std::vector<std::complex<double>>& in,
    const std::vector<EchoTap>& taps) {
  const std::size_t n = in.size();
  std::size_t nfft = 1;
  while (nfft < n + 4096u) nfft <<= 1;
  std::vector<std::complex<double>> buf(nfft, {0.0, 0.0});
  for (std::size_t i = 0; i < n; ++i) buf[i] = in[i];
  radix2Fft(buf, false);
  for (std::size_t k = 0; k < nfft; ++k) {
    const double normFreq = (k <= nfft / 2)
        ? (static_cast<double>(k) / static_cast<double>(nfft))
        : ((static_cast<double>(k) - static_cast<double>(nfft)) / static_cast<double>(nfft));
    std::complex<double> H{0.0, 0.0};
    for (const auto& t : taps) {
      H += t.gain * std::polar(1.0, -2.0 * kPi * normFreq * t.delaySamples);
    }
    buf[k] *= H;
  }
  radix2Fft(buf, true);
  return std::vector<std::complex<double>>(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
}

} // namespace

TEST_CASE("End-to-end offline .blah2iq replay compares pilot_aided vs atsc_remodulation through CanonicalRadar",
          "[atsc][remod][replay][e2e]") {
  // Synthesize a 2-channel (ref + surv) 6.144 MS/s ATSC 1.0 recording (2 consecutive 80 ms CPIs)
  // with severe reference multipath ghosts + weak moving aircraft target on surveillance,
  // persist via RecordingWriter (.blah2iq), read back via RecordingReader, and replay through
  // RadarBank (WienerHopf -> Ambiguity -> Detection -> Tracker -> telemetry)!
  constexpr uint32_t kFs = 6144000u;
  constexpr double kCpiSeconds = 0.08;
  constexpr std::size_t kCpiSamples = static_cast<std::size_t>(kCpiSeconds * kFs); // 491,520
  constexpr std::size_t kNumCpis = 2u;
  constexpr std::size_t kTotalSamples = kCpiSamples * kNumCpis;

  const auto txSymbols = generateAtsc8VsbFields(10, 0xCAFE2026ull, false);
  AtscModulationParams txParams{};
  txParams.sampleRateHz = static_cast<double>(kFs);
  txParams.symbolRateHz = kAtscSymbolRateHz * (1.0 + 4.5e-6);
  txParams.startSymbolOffset = 8192.3;
  txParams.cfoHz = 95.0;
  txParams.complexGain = std::polar(1.0, 0.42);
  txParams.includePilot = true;

  std::vector<std::complex<double>> cleanWithPilot;
  modulateAtscSymbolsToBaseband(txSymbols, kTotalSamples, txParams, cleanWithPilot);

  // Reference channel: severe pre-echo + two strong post-echoes + low-RMS B200 scale + LO chirp
  const std::vector<EchoTap> refTaps = {
      {-16.0, std::polar(0.35, 1.1)},
      {  0.0, std::polar(1.00, 0.0)},
      {+24.0, std::polar(0.55, -1.9)},
      {+58.0, std::polar(0.38, 0.7)},
  };
  auto refRx = applyExactChannel(cleanWithPilot, refTaps);

  // Surveillance channel: strong direct-path + static clutter + weak moving target (delay=40, Doppler=+75 Hz)
  const std::vector<EchoTap> survClutterTaps = {
      { 0.0, std::polar(0.90, -0.5)},
      {+7.0, std::polar(0.35, 1.4)},
      {+19.0, std::polar(0.22, -0.8)},
  };
  auto survRx = applyExactChannel(cleanWithPilot, survClutterTaps);

  // Inject weak moving target at delay = +40 samples, Doppler = +75 Hz (-28 dB relative to direct path)
  constexpr std::size_t kTargetDelay = 40u;
  constexpr double kTargetDopplerHz = 75.0;
  const double targetGain = std::pow(10.0, -28.0 / 20.0);
  for (std::size_t k = kTargetDelay; k < kTotalSamples; ++k) {
    const double t = static_cast<double>(k) / static_cast<double>(kFs);
    survRx[k] += cleanWithPilot[k - kTargetDelay] *
                 std::polar(targetGain, 2.0 * kPi * kTargetDopplerHz * t + 0.3);
  }

  // Normalize to realistic USRP B200 RMS ~0.08 + common-mode -0.5 Hz/s LO chirp + thermal noise
  double refPow = 0.0;
  for (const auto& v : refRx) refPow += std::norm(v);
  const double rmsScale = 0.08 / std::sqrt(refPow / static_cast<double>(kTotalSamples));
  std::mt19937_64 rng(0x77889900ull);
  std::normal_distribution<double> nd(0.0, 1.0);
  const double refNoise = 0.08 * std::pow(10.0, -26.0 / 20.0) / std::sqrt(2.0);
  const double survNoise = 0.08 * std::pow(10.0, -34.0 / 20.0) / std::sqrt(2.0);

  IqBlock iqToWrite(2);
  iqToWrite[0].resize(kTotalSamples);
  iqToWrite[1].resize(kTotalSamples);
  for (std::size_t k = 0; k < kTotalSamples; ++k) {
    const double t = static_cast<double>(k) / static_cast<double>(kFs);
    const auto chirp = std::polar(1.0, kPi * (-0.50) * t * t);
    const auto r = refRx[k] * rmsScale * chirp + std::complex<double>(nd(rng) * refNoise, nd(rng) * refNoise);
    const auto s = survRx[k] * rmsScale * chirp + std::complex<double>(nd(rng) * survNoise, nd(rng) * survNoise);
    iqToWrite[0][k] = std::complex<float>(static_cast<float>(r.real()), static_cast<float>(r.imag()));
    iqToWrite[1][k] = std::complex<float>(static_cast<float>(s.real()), static_cast<float>(s.imag()));
  }

  // Write temporary .blah2iq file in a unique per-run temp directory & clean up on scope exit
  std::string tempPattern = (std::filesystem::temp_directory_path() / "vectorwarp-atsc-remod-replay-test-XXXXXX").string();
  char* createdDir = ::mkdtemp(tempPattern.data());
  REQUIRE(createdDir != nullptr);
  const std::filesystem::path tempDir(createdDir);
  const auto iqPath = tempDir / "synthetic_multipath_atsc.blah2iq";
  struct TempCleaner {
    std::filesystem::path dir;
    ~TempCleaner() {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    }
  } cleaner{tempDir};

  {
    RecordingMetadata meta{};
    meta.channels = 2u;
    meta.sampleRate = kFs;
    meta.frequency = 551000000u;
    meta.format = "blah2iq";
    RecordingWriter writer(iqPath.string(), meta);
    constexpr std::size_t kChunk = 65536u;
    for (std::size_t off = 0; off < kTotalSamples; off += kChunk) {
      writer.append_slice(iqToWrite, off, std::min(kChunk, kTotalSamples - off));
    }
    writer.close();
  }

  auto runReplay = [&](const std::string& atscMode) {
    ReplayOptions ropt{};
    ropt.format = "auto";
    ropt.channels = 2u;
    ropt.sampleRate = kFs;
    ropt.frequency = 551000000u;
    RecordingReader reader(iqPath.string(), ropt);
    REQUIRE(reader.metadata().channels == 2u);
    REQUIRE(reader.metadata().sampleRate == kFs);

    iq::SignalDefinition def{};
    def.id = "TEST-ATSC-RF27";
    def.frequencyHz = 551000000ull;
    def.occupiedBandwidthHz = 6000000u;
    def.outputRateHz = kFs;
    def.standard = "ATSC-1.0";
    def.atscReferenceMode = atscMode;
    def.hasInputRoles = true;
    def.referenceChannel = 0u;
    def.surveillanceChannels = {1u};

    RadarConfig rcfg{};
    rcfg.cpiSeconds = kCpiSeconds;
    rcfg.delayMin = -20;
    rcfg.delayMax = 90;
    rcfg.dopplerMin = -150;
    rcfg.dopplerMax = 150;
    rcfg.clutterDelayMin = -10;
    rcfg.clutterDelayMax = 80;
    rcfg.pfa = 1e-5;
    rcfg.guardCells = 2;
    rcfg.trainingCells = 6;
    rcfg.minimumDelay = 3;
    rcfg.minimumDopplerHz = 20.0;
    rcfg.accelerationMode = "cpu";
    rcfg.offlineReplay = true;
    rcfg.referenceChannel = 0u;
    rcfg.surveillanceChannels = {1u};
    rcfg.stages.clutter = true;
    rcfg.stages.detection = true;
    rcfg.stages.tracking = true;

    RadarBank bank(kFs, 2u, {def}, rcfg);
    bank.prepareStartup();

    std::vector<RadarFrame> frames;
    IqBlock chunk;
    uint64_t sampleCursor = 0;
    while (reader.read(chunk)) {
      if (chunk.size() < 2u || chunk[0].empty()) continue;
      const std::size_t n = chunk[0].size();
      iq::SignalBlock blk{};
      blk.id = def.id;
      blk.frequencyHz = def.frequencyHz;
      blk.samples.channels = std::move(chunk);
      blk.samples.firstInputSample = sampleCursor;
      blk.samples.hasFirstInputSample = true;
      blk.samples.inputSamplesPerOutput = 1u;
      sampleCursor += n;
      auto out = bank.process({std::move(blk)});
      for (auto& f : out) frames.push_back(std::move(f));
    }
    return frames;
  };

  const auto pilotFrames = runReplay("pilot_aided");
  const auto remodFrames = runReplay("atsc_remodulation");

  REQUIRE(pilotFrames.size() == kNumCpis);
  REQUIRE(remodFrames.size() == kNumCpis);

  // Measure target peak SNR & ghost-region peak in the fused CAF of CPI 1 (after warm-up)
  auto evalCaf = [&](const RadarFrame& f) {
    REQUIRE(f.map != nullptr);
    const auto& map = *f.map;
    const auto& delays = map.delay;
    const auto& dopplers = map.doppler;
    double targetPeak = 0.0;
    double ghostPeak = 0.0;
    double noiseSum = 0.0;
    std::size_t noiseCnt = 0;
    for (std::size_t r = 0; r < dopplers.size(); ++r) {
      for (std::size_t c = 0; c < delays.size(); ++c) {
        const double p = std::norm(map.data[r][c]);
        const double d = delays[c];
        const double fd = dopplers[r];
        if (std::abs(d - double(kTargetDelay)) <= 1.5 && std::abs(fd - kTargetDopplerHz) <= 15.0) {
          targetPeak = std::max(targetPeak, p);
        } else if (std::abs(d - double(kTargetDelay - 24)) <= 1.5 && std::abs(fd - kTargetDopplerHz) <= 15.0) {
          // Multipath mirror ghost of the target caused by the +24-sample reference echo!
          ghostPeak = std::max(ghostPeak, p);
        } else if (std::abs(fd) > 25.0 && d > 5.0 && std::abs(d - double(kTargetDelay)) > 5.0) {
          noiseSum += p;
          ++noiseCnt;
        }
      }
    }
    const double noiseMean = noiseSum / double(std::max<std::size_t>(1, noiseCnt));
    return std::tuple<double, double, double>{
        10.0 * std::log10(std::max(targetPeak, 1e-30) / std::max(noiseMean, 1e-30)),
        10.0 * std::log10(std::max(targetPeak, 1e-30) / std::max(ghostPeak, 1e-30)),
        10.0 * std::log10(std::max(noiseMean, 1e-30))};
  };

  for (std::size_t i = 0; i < kNumCpis; ++i) {
    REQUIRE(remodFrames[i].atscReferenceEffective == "atsc_remodulation");
    REQUIRE(remodFrames[i].atscRemodulation.has_value());
    REQUIRE(remodFrames[i].atscRemodulation->applied);
    REQUIRE(remodFrames[i].atscRemodulation->postEqualizerMerDb > 21.0);
    REQUIRE(remodFrames[i].atscRemodulation->rsUncorrectedSegments == 0u);
    REQUIRE(remodFrames[i].tracks != nullptr);
  }

  const auto [pilotSnrDb, pilotTargetToGhostDb, pilotNoiseDb] = evalCaf(pilotFrames.back());
  const auto [remodSnrDb, remodTargetToGhostDb, remodNoiseDb] = evalCaf(remodFrames.back());

  std::cout << std::fixed << std::setprecision(2)
            << "\n=== End-to-End Offline .blah2iq Replay (CanonicalRadar: pilot_aided vs atsc_remodulation) ===\n"
            << "  pilot_aided:       targetSNR=" << pilotSnrDb << " dB, target/ghost=" << pilotTargetToGhostDb
            << " dB, noiseFloor=" << pilotNoiseDb << " dB, dets="
            << (pilotFrames.back().detections ? pilotFrames.back().detections->get_delay().size() : 0) << "\n"
            << "  atsc_remodulation: targetSNR=" << remodSnrDb << " dB, target/ghost=" << remodTargetToGhostDb
            << " dB, noiseFloor=" << remodNoiseDb << " dB, MER=" << remodFrames.back().atscRemodulation->postEqualizerMerDb
            << " dB, RS_uncorr=" << remodFrames.back().atscRemodulation->rsUncorrectedSegments
            << ", dets=" << (remodFrames.back().detections ? remodFrames.back().detections->get_delay().size() : 0) << "\n";

  // True full ATSC remodulation must cleanly outperform pilot-only on BOTH weak-target SNR and multipath ghost suppression!
  REQUIRE(remodSnrDb > pilotSnrDb + 2.0);
  REQUIRE(remodTargetToGhostDb > pilotTargetToGhostDb + 6.0);
}
