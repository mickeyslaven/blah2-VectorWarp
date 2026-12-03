#include "process/integration/DirectPathCoherentReplay.h"
#include "ResidentReplayFixture.h"
#include "process/ambiguity/Ambiguity.h"

#include <cmath>
#include <complex>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace cr = blah2::integration::coherent_replay;
namespace rr = blah2::resident_replay;
using Complex = std::complex<double>;

namespace {
constexpr double tau = 6.283185307179586476925286766559;
constexpr uint32_t samples = 1088, rateHz = 1088, rows = 17, columns = 49, correlation = 64, hop = 512;
constexpr uint64_t startSample = 9007199254741001ULL;
constexpr double carrier = 4352000.;

void check(bool condition, const char* why) {
  if (!condition) throw std::runtime_error(why);
}

Complex waveform(double sample) {
  Complex value{};
  for (int k = 1; k <= 19; ++k)
    value += std::polar(1., tau * (.013 * k - .132) * sample + .173 * k * k);
  return value / std::sqrt(19.);
}

Complex target(double sample) {
  const double doppler = 2.;
  const double delay = -doppler * sample / carrier;
  return waveform(sample - delay) * std::polar(1., -tau * carrier * delay / rateHz);
}

blah2::resident::Config configuration() {
  blah2::resident::Config c;
  auto& g = c.geometry;
  const std::vector<uint32_t> ids = {0, 1};
  g.range = 90; g.doppler = rows; g.delays = columns; g.channels = uint32_t(ids.size());
  g.delayMin = -24; g.clutterSamples = samples; g.clutterBins = 4;
  c.inputChannels = uint32_t(ids.size()); c.correlation = correlation; c.sampleRate = rateHz; c.epoch = 9;
  c.surveillanceChannels = ids; c.reference.channels = ids; c.reference.analysisSamples = samples;
  c.reference.bandwidthHz = 64; c.reference.centreHz = carrier; c.spectrumBins = 17;
  for (int d = -24; d <= 24; ++d) c.delayAxis.push_back(d);
  for (int f = -8; f <= 8; ++f) c.dopplerAxis.push_back(f);
  c.detector.enabled = true; c.detector.train = 2; c.detector.pfa = .001;
  c.detector.centroidDopplerResolution = 2; c.device = "synthetic-coherent-snapshot-fixture";
  rr::test::enable(c);
  c.replay.frequencyHz = carrier;
  return c;
}

void writeFixture(const std::filesystem::path& path, uint64_t sequence) {
  auto c = configuration();
  auto s = rr::test::fixture(c, 1, {sequence, sequence, sequence + 1000});
  std::deque<Complex> reference;
  std::deque<IqData> surveillance;
  for (size_t ch = 0; ch < 2; ++ch) surveillance.emplace_back(samples);
  auto writer = [&](rr::BlockKind kind) {
    auto& b = s.blocks.at(uint32_t(kind) - 1).bytes;
    return blah2::resident::wire::Writer{{b.data(), b.size()}};
  };
  auto raw = writer(rr::BlockKind::rawIq);
  auto ref = writer(rr::BlockKind::referenceIq);
  const double gauge = .29 * double(sequence);
  for (uint32_t n = 0; n < samples; ++n) {
    const double global = double((sequence - 1) * hop + n);
    const auto x = waveform(global);
    const auto y = target(global);
    const auto r = x * std::polar(1., gauge);
    reference.push_back(r);
    for (size_t ch = 0; ch < 2; ++ch) {
      const auto value = ch == 0 ? x : y;
      surveillance[ch].push_back(value);
      const size_t at = (ch * samples + n) * 16;
      raw.f64(at, value.real());
      raw.f64(at + 8, value.imag());
    }
    ref.f64(n * 16, r.real());
    ref.f64(n * 16 + 8, r.imag());
  }
  Ambiguity ambiguity(-24, 24, -8, 8, rateHz, samples, true);
  check(ambiguity.get_n_corr() == correlation, "Fixture correlation geometry");
  auto maps = writer(rr::BlockKind::channelMaps);
  for (size_t ch = 0; ch < 2; ++ch) {
    const auto caf = ambiguity.process(reference, &surveillance[ch]);
    for (uint32_t row = 0; row < rows; ++row) {
      for (uint32_t col = 0; col < columns; ++col) {
        const auto at = ((uint64_t(ch) * columns + col) * rows + (row + rows / 2 + 1) % rows) * 8;
        maps.f32(at, float(caf->data[row][col].real()));
        maps.f32(at + 4, float(caf->data[row][col].imag()));
      }
    }
  }
  const auto& rawBytes = s.blocks[uint32_t(rr::BlockKind::rawIq) - 1].bytes;
  blah2::Sha256 hash;
  hash.update(rawBytes.data(), rawBytes.size());
  s.identity.rawIqHash = hash.finishBytes();
  const auto bytes = rr::encode(s, c);
  {
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    check(bool(file), "Fixture write");
  }
  cr::Sidecar side;
  side.identity = s.identity;
  side.sourceHash = c.replay.sourceHash;
  side.rfHash = c.replay.rfHash;
  side.captureEpoch = 3;
  side.firstSample = startSample + (sequence - 1) * hop;
  side.endSample = side.firstSample + samples;
  side.tuningHz = uint64_t(carrier);
  side.sampleRateHz = rateHz;
  side.gainCalibrationEpoch = 2;
  side.actualGainDb = c.replay.actualGainDb;
  rr::test::retainLineage(side, c);
  side.retainedLineage->phaseCalibrated = true;
  cr::writeSidecarExclusive(path, side);
  (void)cr::loadValidatedSnapshot(path);
}
} // namespace

int main(int argc, char** argv) try {
  check(argc == 3 && std::string(argv[1]) == "--evidence-dir",
    "Usage: generateCoherentSnapshotFixture --evidence-dir NEW_DIRECTORY");
  const std::filesystem::path directory = argv[2];
  check(std::filesystem::create_directory(directory), "Evidence directory must be new");
  for (uint64_t seq = 1; seq <= 9; ++seq) {
    writeFixture(directory / ("producer-0-" + std::to_string(seq) + ".vwrps"), seq);
  }
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << "\n";
  return 1;
}
