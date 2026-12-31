#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <cmath>
#include <complex>
#include <limits>
#include <random>
#include <vector>

#include "process/conditioning/FmHdReferenceConditioner.h"

namespace
{

using Complex = std::complex<double>;
constexpr double kPi = 3.14159265358979323846;

// Synthetic WBFM waveform with stereo 19 kHz pilot + audio modulation + optional 5 Hz AM/AGC ripple.
std::vector<Complex> makeSyntheticWbfm(std::size_t n,
                                       double fs,
                                       double peakDevHz,
                                       double amDepth,
                                       double amFreqHz,
                                       double cfoHz,
                                       double scale = 1.0,
                                       bool talkPause = false)
{
  std::vector<Complex> out(n);
  double phase = 0.37;
  for (std::size_t i = 0; i < n; ++i)
  {
    const double t = static_cast<double>(i) / fs;
    double msg = 0.0;
    if (talkPause)
    {
      // Quiet talk pause: only 19 kHz stereo pilot (~9% deviation) + faint low-level speech.
      msg = 0.09 * std::sin(2.0 * kPi * 19000.0 * t) + 0.02 * std::sin(2.0 * kPi * 440.0 * t);
    }
    else
    {
      msg = 0.55 * std::sin(2.0 * kPi * 1100.0 * t) +
            0.30 * std::sin(2.0 * kPi * 3700.0 * t) +
            0.09 * std::sin(2.0 * kPi * 19000.0 * t) +
            0.06 * std::sin(2.0 * kPi * 38000.0 * t);
    }
    const double fInst = cfoHz + peakDevHz * msg;
    phase += 2.0 * kPi * fInst / fs;
    const double env = scale * (1.0 + amDepth * std::sin(2.0 * kPi * amFreqHz * t));
    out[i] = std::polar(env, phase);
  }
  return out;
}

// Add synthetic NRSC-5 OFDM sideband partitions (363.3728 Hz subcarrier grid, QPSK data + BPSK ref every 19th).
void addSyntheticNrsc5Sideband(std::vector<Complex>& sig,
                               double fs,
                               int kStart,
                               int kEnd,
                               double cfoHz,
                               double rmsAmplitude,
                               double refBoostLinear,
                               uint32_t seed)
{
  constexpr double kDf = 1488375.0 / 4096.0; // 363.372802734375 Hz
  constexpr double kTsym = 4320.0 / 1488375.0; // 2.9024943 ms
  const std::size_t n = sig.size();
  const int numSc = kEnd - kStart + 1;
  if (numSc <= 0 || !(rmsAmplitude > 0.0)) return;

  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> bitDist(0, 1);

  std::vector<Complex> hd(n, Complex{0.0, 0.0});
  const std::size_t symSamples = std::max<std::size_t>(1u, static_cast<std::size_t>(std::llround(kTsym * fs)));
  const double invSqrt2 = 1.0 / std::sqrt(2.0);

  for (std::size_t symStart = 0; symStart < n; symStart += symSamples)
  {
    const std::size_t symEnd = std::min(n, symStart + symSamples);
    std::vector<Complex> syms(static_cast<std::size_t>(numSc));
    for (int idx = 0; idx < numSc; ++idx)
    {
      const int kAbs = std::abs(kStart + idx);
      const bool isRef = ((kAbs - 280) % 19 == 0);
      if (isRef)
        syms[static_cast<std::size_t>(idx)] = Complex{(bitDist(rng) ? 1.0 : -1.0) * refBoostLinear, 0.0};
      else
        syms[static_cast<std::size_t>(idx)] = Complex{(bitDist(rng) ? 1.0 : -1.0) * invSqrt2,
                                                      (bitDist(rng) ? 1.0 : -1.0) * invSqrt2};
    }

    // Synthesize OFDM block directly on exact NRSC-5 frequencies (+cfoHz)
    for (int idx = 0; idx < numSc; ++idx)
    {
      const double fHz = static_cast<double>(kStart + idx) * kDf + cfoHz;
      if (std::abs(fHz) >= 0.49 * fs) continue;
      const double dPhi = 2.0 * kPi * fHz / fs;
      const Complex step = std::polar(1.0, dPhi);
      Complex osc = std::polar(1.0, dPhi * static_cast<double>(symStart));
      const Complex s = syms[static_cast<std::size_t>(idx)];
      for (std::size_t i = symStart; i < symEnd; ++i)
      {
        hd[i] += s * osc;
        osc *= step;
      }
    }
  }

  double p = 0.0;
  for (const auto& v : hd) p += std::norm(v);
  const double curRms = std::sqrt(p / static_cast<double>(n));
  if (curRms > 0.0)
  {
    const double g = rmsAmplitude / curRms;
    for (std::size_t i = 0; i < n; ++i)
      sig[i] += hd[i] * g;
  }
}

void addAwgn(std::vector<Complex>& sig, double noiseRms, uint32_t seed)
{
  std::mt19937_64 rng(seed);
  std::normal_distribution<double> nd(0.0, noiseRms / std::sqrt(2.0));
  for (auto& v : sig)
    v += Complex{nd(rng), nd(rng)};
}

double signalRms(const std::vector<Complex>& x)
{
  double s = 0.0;
  for (const auto& v : x) s += std::norm(v);
  return std::sqrt(s / static_cast<double>(x.size()));
}

double normalizedCorrelation(const std::vector<Complex>& a, const std::vector<Complex>& b, std::size_t margin = 0u)
{
  const std::size_t n = std::min(a.size(), b.size());
  if (n <= 2u * margin) return 0.0;
  Complex dot{0.0, 0.0};
  double pa = 0.0, pb = 0.0;
  for (std::size_t i = margin; i < n - margin; ++i)
  {
    dot += a[i] * std::conj(b[i]);
    pa += std::norm(a[i]);
    pb += std::norm(b[i]);
  }
  return (pa > 0.0 && pb > 0.0) ? (std::abs(dot) / std::sqrt(pa * pb)) : 0.0;
}

// Compute zero-Doppler normalized range ACF magnitude |R(tau)| / |R(0)|.
double zeroDopplerAcfMag(const std::vector<Complex>& x, const std::vector<Complex>& y, int lag, std::size_t margin)
{
  const int n = static_cast<int>(std::min(x.size(), y.size()));
  Complex num{0.0, 0.0};
  double px = 0.0, py = 0.0;
  const int i0 = std::max<int>(static_cast<int>(margin), -lag);
  const int i1 = std::min<int>(n - static_cast<int>(margin), n - lag);
  for (int i = i0; i < i1; ++i)
  {
    num += x[static_cast<std::size_t>(i + lag)] * std::conj(y[static_cast<std::size_t>(i)]);
    px += std::norm(x[static_cast<std::size_t>(i + lag)]);
    py += std::norm(y[static_cast<std::size_t>(i)]);
  }
  return (px > 0.0 && py > 0.0) ? (std::abs(num) / std::sqrt(px * py)) : 0.0;
}

} // namespace

TEST_CASE("FmHdReferenceConditioner strips 5 Hz AM/AGC envelope ripple on analog WBFM while preserving phase and ECA passthrough",
          "[conditioning][fmhd]")
{
  using blah2::conditioning::FmHdReferenceConditioner;

  // Test both 250 kHz (crossover path) and 200 kHz (direct bypass path).
  for (const uint32_t fs : {200000u, 250000u})
  {
    const std::size_t n = fs / 5u; // 0.2 s CPI
    const auto clean = makeSyntheticWbfm(n, double(fs), 65000.0, 0.0, 5.0, 350.0, 1.0);
    auto noisy = makeSyntheticWbfm(n, double(fs), 65000.0, 0.35, 5.0, 350.0, 1.0);
    addAwgn(noisy, 0.05, 101u + fs);

    FmHdReferenceConditioner::Config cfg;
    cfg.sampleRateHz = fs;
    cfg.blockFftSize = 2048u;
    cfg.hdEnabled = (fs >= 250000u);
    FmHdReferenceConditioner cond(cfg);

    std::vector<Complex> ecaOut, cafOut;
    const auto metrics = cond.process(noisy, ecaOut, cafOut);

    REQUIRE(metrics.applied);
    REQUIRE(metrics.analogBypassed == (fs <= 220000u && !cfg.hdEnabled));
    REQUIRE(metrics.activeSubbandMask == 0u);
    REQUIRE(metrics.analogEnvelopeVarianceAfter < 0.05 * metrics.analogEnvelopeVarianceBefore);
    REQUIRE(ecaOut == noisy); // Default raw passthrough protects ECA CCR
    REQUIRE_THAT(signalRms(cafOut), Catch::Matchers::WithinRel(signalRms(noisy), 1e-6));
    REQUIRE(normalizedCorrelation(cafOut, clean, 1024u) > 0.99);
  }
}

TEST_CASE("FmHdReferenceConditioner detects asymmetric NRSC-5 MP1/MP3 HD sidebands, sharpens talk-pause range resolution, and avoids 43.4 km ghost synthesis",
          "[conditioning][fmhd]")
{
  using blah2::conditioning::FmHdReferenceConditioner;

  const uint32_t fs = 500000u;
  const std::size_t n = 65536u; // ~131 ms CPI (fast deterministic test)
  const double cfoHz = 187.0;   // ~2 ppm LO offset at 93.7 MHz

  // Talk-pause analog FM (narrowband!) + asymmetric MP1/MP3 HD Radio (-14 dBc U_PM, -17 dBc L_PM, -16 dBc U_PX; L_PX absent).
  auto tx = makeSyntheticWbfm(n, double(fs), 65000.0, 0.15, 5.0, cfoHz, 1.0, /*talkPause=*/true);
  addSyntheticNrsc5Sideband(tx, double(fs), 356, 546, cfoHz, std::pow(10.0, -14.0 / 20.0), 1.0, 201u);  // U_PM (equal-power ref!)
  addSyntheticNrsc5Sideband(tx, double(fs), -546, -356, cfoHz, std::pow(10.0, -17.0 / 20.0), 1.0, 202u); // L_PM
  addSyntheticNrsc5Sideband(tx, double(fs), 280, 355, cfoHz, std::pow(10.0, -16.0 / 20.0), 1.0, 203u);   // U_PX only

  auto rx = tx;
  addAwgn(rx, 0.015, 204u); // ~36 dB total SNR -> ~19-22 dB HD sub-band SNR

  FmHdReferenceConditioner::Config cfg;
  cfg.sampleRateHz = fs;
  cfg.blockFftSize = 4096u;
  cfg.hdEnabled = true;
  cfg.maxHdBoostDb = 6.0;
  cfg.hdMinSnrDb = 6.0;
  cfg.hdFlatnessMin = 0.45;
  FmHdReferenceConditioner cond(cfg);

  std::vector<Complex> ecaOut, cafOut;
  const auto metrics = cond.process(rx, ecaOut, cafOut);

  REQUIRE(metrics.applied);
  // 6 sub-bands: 0=L_PX2, 1=L_PX1, 2=L_PM, 3=U_PX2, 4=U_PX1, 5=U_PM.
  // Expect L_PM (2), U_PX2 (3), U_PX1 (4), U_PM (5) active; absent L_PX2 (0) & L_PX1 (1) inactive!
  REQUIRE((metrics.activeSubbandMask & (1u << 0)) == 0u);
  REQUIRE((metrics.activeSubbandMask & (1u << 1)) == 0u);
  REQUIRE((metrics.activeSubbandMask & (1u << 2)) != 0u);
  REQUIRE((metrics.activeSubbandMask & (1u << 3)) != 0u);
  REQUIRE((metrics.activeSubbandMask & (1u << 4)) != 0u);
  REQUIRE((metrics.activeSubbandMask & (1u << 5)) != 0u);
  for (uint32_t sb = 2u; sb < 6u; ++sb)
  {
    REQUIRE(metrics.subbandGainLinear[sb] >= 1.0);
    REQUIRE(metrics.subbandGainLinear[sb] <= std::pow(10.0, 6.0 / 20.0) + 1e-6);
  }

  // Range ACF at lag = 3 samples (1.8 km) on talk-pause signal:
  // Raw IQ is dominated by narrowband talk-pause FM (ACF ~ 0.9+ at lag 3),
  // whereas conditioned hybrid reference boosts the 400 kHz HD sidebands and drops sidelobe significantly!
  const double rawLag3 = zeroDopplerAcfMag(tx, rx, 3, 2048u);
  const double condLag3 = zeroDopplerAcfMag(tx, cafOut, 3, 2048u);
  REQUIRE(condLag3 < rawLag3);

  // Check 43.422 km lag (tau = 144.842 us -> lag = 72 samples at 500 kHz):
  // Must NOT synthesize a large artificial pilot-comb ghost!
  const double rawPilotLag = zeroDopplerAcfMag(tx, rx, 72, 2048u);
  const double condPilotLag = zeroDopplerAcfMag(tx, cafOut, 72, 2048u);
  REQUIRE(condPilotLag < rawPilotLag + 0.08);
  REQUIRE(ecaOut == rx);
}

TEST_CASE("FmHdReferenceConditioner rejects strong +200 kHz first-adjacent FM interferer without false HD boost",
          "[conditioning][fmhd]")
{
  using blah2::conditioning::FmHdReferenceConditioner;

  const uint32_t fs = 500000u;
  const std::size_t n = 65536u;

  // Analog-only target station at 0 Hz + strong peaky narrowband/FM interferer at +170 kHz (inside U_PM!).
  auto rx = makeSyntheticWbfm(n, double(fs), 60000.0, 0.1, 5.0, 0.0, 1.0);
  // Peaky tone / narrowband adjacent splatter inside [130, 198] kHz has low spectral flatness!
  for (std::size_t i = 0; i < n; ++i)
  {
    const double t = static_cast<double>(i) / double(fs);
    rx[i] += 0.25 * std::polar(1.0, 2.0 * kPi * 165000.0 * t + 3.0 * std::sin(2.0 * kPi * 1200.0 * t));
  }
  addAwgn(rx, 0.01, 303u);

  FmHdReferenceConditioner::Config cfg;
  cfg.sampleRateHz = fs;
  cfg.blockFftSize = 4096u;
  cfg.hdEnabled = true;
  FmHdReferenceConditioner cond(cfg);

  std::vector<Complex> ecaOut, cafOut;
  const auto metrics = cond.process(rx, ecaOut, cafOut);

  REQUIRE(metrics.applied);
  // Spectral flatness gate rejects peaky adjacent splatter -> zero HD sub-bands activated!
  REQUIRE(metrics.activeSubbandMask == 0u);
}

TEST_CASE("FmHdReferenceConditioner fails closed on zero/non-finite inputs and handles tiny SDR IQ scale and ECA remod mode",
          "[conditioning][fmhd]")
{
  using blah2::conditioning::FmHdReferenceConditioner;

  FmHdReferenceConditioner::Config cfg;
  cfg.sampleRateHz = 500000u;
  cfg.blockFftSize = 2048u;
  FmHdReferenceConditioner cond(cfg);

  // All-zero input -> fail closed.
  std::vector<Complex> zeros(4096u, Complex{0.0, 0.0}), ecaOut, cafOut;
  auto m = cond.process(zeros, ecaOut, cafOut);
  REQUIRE_FALSE(m.applied);
  REQUIRE(ecaOut == zeros);
  REQUIRE(cafOut == zeros);

  // NaN and Inf inputs -> fail closed.
  auto withNan = makeSyntheticWbfm(4096u, 500000.0, 50000.0, 0.1, 5.0, 0.0, 1.0);
  withNan[1234] = Complex{std::numeric_limits<double>::quiet_NaN(), 0.0};
  m = cond.process(withNan, ecaOut, cafOut);
  REQUIRE_FALSE(m.applied);
  REQUIRE(std::isnan(cafOut[1234].real()));

  auto withInf = makeSyntheticWbfm(4096u, 500000.0, 50000.0, 0.1, 5.0, 0.0, 1.0);
  withInf[555] = Complex{0.0, std::numeric_limits<double>::infinity()};
  m = cond.process(withInf, ecaOut, cafOut);
  REQUIRE_FALSE(m.applied);
  REQUIRE(std::isinf(cafOut[555].imag()));

  // Short buffer (N < L) and non-multiple-of-hop length -> valid conditioning with RMS preservation.
  auto shortSig = makeSyntheticWbfm(1500u, 500000.0, 55000.0, 0.25, 5.0, 100.0, 1.0);
  m = cond.process(shortSig, ecaOut, cafOut);
  REQUIRE(m.applied);
  REQUIRE_THAT(signalRms(cafOut), Catch::Matchers::WithinRel(signalRms(shortSig), 1e-6));

  // Regression guard: fs = 250 kHz with hdEnabled = true AND energy near 115..124 kHz must NOT wrap fftshift!
  {
    auto sig250 = makeSyntheticWbfm(32768u, 250000.0, 60000.0, 0.25, 5.0, 100.0, 1.0);
    addSyntheticNrsc5Sideband(sig250, 250000.0, 280, 340, 100.0, std::pow(10.0, -14.0 / 20.0), 1.0, 411u);
    addAwgn(sig250, 0.015, 412u);
    FmHdReferenceConditioner::Config cfg250;
    cfg250.sampleRateHz = 250000u;
    cfg250.blockFftSize = 4096u;
    cfg250.hdEnabled = true;
    FmHdReferenceConditioner cond250(cfg250);
    const auto m250 = cond250.process(sig250, ecaOut, cafOut);
    REQUIRE(m250.applied);
    REQUIRE(m250.activeSubbandMask == 0u);
    REQUIRE_THAT(signalRms(cafOut), Catch::Matchers::WithinRel(signalRms(sig250), 1e-6));
  }

  // Tiny SDR IQ scale (1e-5 RMS) -> exact scale-normalized conditioning with zero underflow!
  auto tiny = makeSyntheticWbfm(16384u, 500000.0, 55000.0, 0.30, 5.0, 120.0, 1e-5);
  m = cond.process(tiny, ecaOut, cafOut);
  REQUIRE(m.applied);
  REQUIRE_THAT(signalRms(cafOut), Catch::Matchers::WithinRel(signalRms(tiny), 1e-6));
  REQUIRE(m.analogEnvelopeVarianceAfter < 0.05 * m.analogEnvelopeVarianceBefore);

  // Optional remodulateReferenceForEca = true keeps linear HD passband intact while limiting analog core.
  cfg.remodulateReferenceForEca = true;
  FmHdReferenceConditioner ecaCond(cfg);
  auto hybrid = makeSyntheticWbfm(32768u, 500000.0, 60000.0, 0.25, 5.0, 0.0, 1.0);
  addSyntheticNrsc5Sideband(hybrid, 500000.0, 356, 546, 0.0, std::pow(10.0, -14.0 / 20.0), 1.0, 404u);
  addAwgn(hybrid, 0.01, 405u);
  m = ecaCond.process(hybrid, ecaOut, cafOut);
  REQUIRE(m.applied);
  REQUIRE(ecaOut != hybrid);
  REQUIRE(ecaOut != cafOut);
  REQUIRE_THAT(signalRms(ecaOut), Catch::Matchers::WithinRel(signalRms(hybrid), 1e-6));
  REQUIRE(normalizedCorrelation(ecaOut, hybrid, 1024u) > 0.96);

  // Invalid config throws.
  auto bad = cfg;
  bad.maxHdBoostDb = 15.0;
  REQUIRE_THROWS_AS(FmHdReferenceConditioner(bad), std::invalid_argument);
  bad = cfg;
  bad.analogStopbandHz = bad.analogPassbandHz;
  REQUIRE_THROWS_AS(FmHdReferenceConditioner(bad), std::invalid_argument);
}
