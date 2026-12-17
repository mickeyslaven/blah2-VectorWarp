/// @file TestAmbiguity.cpp
/// @brief Unit test for Ambiguity.cpp
/// @author 30hours
/// @author Dan G
/// @todo Add golden data IqData file for testing.
/// @todo Declaration match to coding style?

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "process/ambiguity/Ambiguity.h"
#include "process/utility/FftwThreads.h"

#include <random>
#include <iostream>
#include <filesystem>
#include <algorithm>
#include <complex>
#include <cstdlib>
#include <deque>
#include <string>

namespace {
class ScopedFftSetting {
  const char* name_;
  const char* previous_;
  std::string saved_;
public:
  explicit ScopedFftSetting(const char* value, const char* name = "VECTORWARP_FFTW_PLAN")
      : name_(name), previous_(std::getenv(name)) {
    if (previous_) saved_ = previous_;
    setenv(name_, value, 1);
  }
  ~ScopedFftSetting() {
    if (previous_) setenv(name_, saved_.c_str(), 1);
    else unsetenv(name_);
  }
};
}

/// @brief Use random_device as RNG.
std::random_device g_rd;

/// @brief Generate random IQ data.
/// @param iqData Address of IqData object.
/// @details Have to use out ref parameter because there's no copy/move ctors.
/// @return Void.
void random_iq(IqData& iq_data) {
    std::mt19937 gen(g_rd());
    std::uniform_real_distribution<> dist(-100.0, 100.0);

    for (uint32_t i = 0; i < iq_data.get_n(); ++i) {
        iq_data.push_back({dist(gen), dist(gen)});
    }
}

/// @brief Read file to IqData buffer.
/// @param buffer1 IqData buffer reference.
/// @param buffer2 IqData buffer surveillance.
/// @param file String of file name.
/// @return Void.
void read_file(IqData& buffer1, IqData& buffer2, const std::string& file)
{
  short i1, q1, i2, q2;
  auto file_replay = fopen(file.c_str(), "rb");
  if (!file_replay) {
    return;
  }

  auto read_short = [](short& v, FILE* fid) {
    auto rv{fread(&v, 1, sizeof(short), fid)};
    return rv == sizeof(short);
  };

  while (!feof(file_replay))
  {
    if (!read_short(i1, file_replay)) break;
    if (!read_short(q1, file_replay)) break;
    if (!read_short(i2, file_replay)) break;
    if (!read_short(q2, file_replay)) break;

    buffer1.push_back({(double)i1, (double)q1});
    buffer2.push_back({(double)i2, (double)q2});

    // only read for the buffer length - this class is very poorly designed
    if (buffer1.get_length() == buffer1.get_n()) {
        break;
    }
  }

  fclose(file_replay);
}

/// @brief Test constructor.
/// @details Check constructor parameters created correctly.
TEST_CASE("Constructor", "[constructor]")
{
    int32_t delayMin{-10};
    int32_t delayMax{300};
    int32_t dopplerMin{-300};
    int32_t dopplerMax{300};

    uint32_t fs{2'000'000};
    float tCpi{0.5};
    uint32_t nSamples = tCpi * fs;    // narrow on purpose

    Ambiguity ambiguity(delayMin, delayMax, dopplerMin, 
      dopplerMax, fs, nSamples);

    CHECK_THAT(ambiguity.get_cpi(), Catch::Matchers::WithinAbs(tCpi, 0.02));
    CHECK(ambiguity.get_doppler_middle() == 0);
    CHECK(ambiguity.get_n_corr() == 3322);
    CHECK(ambiguity.get_n_delay_bins() == delayMax + std::abs(delayMin) + 1);
    CHECK(ambiguity.get_n_doppler_bins() == 301);
    CHECK(ambiguity.get_nfft() == 3622);
}

/// @brief Test constructor with rounded Hamming number FFT length.
TEST_CASE("Constructor_Round", "[constructor]")
{
    int32_t delayMin{-10};
    int32_t delayMax{300};
    int32_t dopplerMin{-300};
    int32_t dopplerMax{300};

    uint32_t fs{2'000'000};
    float tCpi{0.5};
    uint32_t nSamples = tCpi * fs;    // narrow on purpose

    Ambiguity ambiguity(delayMin, delayMax, dopplerMin, 
      dopplerMax, fs, nSamples, true);

    CHECK_THAT(ambiguity.get_cpi(), Catch::Matchers::WithinAbs(tCpi, 0.02));
    CHECK(ambiguity.get_doppler_middle() == 0);
    CHECK(ambiguity.get_n_corr() == 3322);
    CHECK(ambiguity.get_n_delay_bins() == delayMax + std::abs(delayMin) + 1);
    CHECK(ambiguity.get_n_doppler_bins() == 301);
    CHECK(ambiguity.get_nfft() == 3645);
}

TEST_CASE("Ambiguity preserves the caller FFTW planning budget", "[constructor][fftw]")
{
    REQUIRE(fftw_init_threads() != 0);
    const int saved = blah2::fftw_planner_threads();
    blah2::set_fftw_planner_threads(3);
    {
      Ambiguity ambiguity(-7, 7, 0, 0, 1000, 1000);
    }
    CHECK(blah2::fftw_planner_threads() == 3);
    blah2::set_fftw_planner_threads(saved);
}

TEST_CASE("Ambiguity FFTW plan mode validates and preserves results", "[constructor][fftw]")
{
  {
    ScopedFftSetting invalid("invalid");
    REQUIRE_THROWS_AS(Ambiguity(-2, 2, 0, 0, 100, 8), std::invalid_argument);
  }
  std::deque<std::complex<double>> reference;
  for (int i = 0; i < 8; ++i) reference.push_back({double(i + 1), -double(i)});
  auto fill = [](IqData& value) {
    for (int i = 0; i < 8; ++i) value.push_back({double(i - 2), double(i + 3)});
  };
  std::vector<std::vector<std::complex<double>>> expected;
  {
    ScopedFftSetting estimate("estimate");
    Ambiguity ambiguity(-2, 2, 0, 0, 100, 8);
    IqData surveillance(8); fill(surveillance);
    expected = ambiguity.process(reference, &surveillance)->data;
  }
  {
    ScopedFftSetting measure("measure");
    Ambiguity ambiguity(-2, 2, 0, 0, 100, 8);
    IqData surveillance(8); fill(surveillance);
    const auto* reusable = &surveillance.view_data().front();
    const auto& actual = ambiguity.process(reference, &surveillance, true)->data;
    REQUIRE(surveillance.get_length() == 8);
    REQUIRE(&surveillance.view_data().front() == reusable);
    REQUIRE(actual.size() == expected.size());
    for (size_t row = 0; row < expected.size(); ++row)
      for (size_t col = 0; col < expected[row].size(); ++col)
        CHECK_THAT(std::abs(actual[row][col] - expected[row][col]),
          Catch::Matchers::WithinAbs(0, 1e-10));
    ambiguity.process(reference, &surveillance);
    REQUIRE(surveillance.get_length() == 0);
  }
}

TEST_CASE("Power-of-two padding preserves signed delay-Doppler maps", "[process][regression][range-fft]")
{
  constexpr unsigned samples = 160;
  const bool rounded = GENERATE(false, true);
  std::deque<std::complex<double>> reference;
  for (unsigned i = 0; i < samples; ++i)
    reference.push_back({double(int(i % 11) - 5), double(int(i % 7) - 3)});
  auto fill = [](IqData& signal) {
    for (unsigned i = 0; i < samples; ++i)
      signal.push_back({double(int(i % 13) - 6), double(int(i % 5) - 2)});
  };
  std::vector<std::vector<std::complex<double>>> expected;
  {
    ScopedFftSetting setting("default", "VECTORWARP_RANGE_FFT");
    Ambiguity baseline(-7, 7, -40, 40, 1000, samples, rounded);
    CHECK(baseline.get_nfft() == (rounded ? 20 : 19));
    IqData signal(samples); fill(signal);
    expected = baseline.process(reference, &signal)->data;
  }
  {
    ScopedFftSetting setting("power2", "VECTORWARP_RANGE_FFT");
    Ambiguity padded(-7, 7, -40, 40, 1000, samples, rounded);
    REQUIRE(padded.get_nfft() == 32);
    REQUIRE(padded.get_n_corr() == 12);
    REQUIRE(padded.get_n_delay_bins() == 15);
    REQUIRE(padded.get_n_doppler_bins() == 13);
    IqData signal(samples); fill(signal);
    const auto* actual = padded.process(reference, &signal);
    REQUIRE(actual->delay.front() == -7);
    REQUIRE(actual->delay.back() == 7);
    REQUIRE(actual->data.size() == expected.size());
    for (size_t row = 0; row < expected.size(); ++row) {
      REQUIRE(actual->data[row].size() == expected[row].size());
      for (size_t col = 0; col < expected[row].size(); ++col)
        CHECK_THAT(std::abs(actual->data[row][col] - expected[row][col]),
          Catch::Matchers::WithinAbs(0, 1e-10));
    }
    REQUIRE_THROWS_AS(Ambiguity(-1, 1, 0, 0, 65534, 65534), std::invalid_argument);
  }
  {
    ScopedFftSetting setting("invalid", "VECTORWARP_RANGE_FFT");
    REQUIRE_THROWS_AS(Ambiguity(-2, 2, 0, 0, 100, 8), std::invalid_argument);
  }
}

TEST_CASE("Doppler buffer can exceed range FFT", "[process][regression]")
{
    const int high = GENERATE(530, 2600);
    constexpr uint32_t samples = 4800;
    Ambiguity ambiguity(-2, 4, -high, high, 48000, samples, false);
    REQUIRE(ambiguity.get_n_doppler_bins() > ambiguity.get_nfft());
    std::deque<std::complex<double>> reference(samples, {1, 0});
    IqData surveillance(samples);
    for (unsigned i = 0; i < samples; ++i) surveillance.push_back({1, 0});
    const auto* result = ambiguity.process(reference, &surveillance);
    const unsigned bins = ambiguity.get_n_doppler_bins();
    for (unsigned d = 0; d < bins; ++d)
      for (unsigned r = 0; r < result->delay.size(); ++r) {
        const double expected = d == bins / 2 ?
          (ambiguity.get_n_corr() - std::abs(result->delay[r])) * bins : 0;
        CHECK_THAT(std::abs(result->data[d][r] - expected),
          Catch::Matchers::WithinAbs(0, 1e-8));
      }
}

TEST_CASE("Overlapped batch-CAF supports delays exceeding the single-batch hop", "[process][regression]")
{
    const bool rounded = GENERATE(false, true);
    // Overlap-save allows delays beyond the single-batch hop H (199 samples) while
    // keeping circular aliasing impossible (nfft >= H + negLag + posLag).
    const Ambiguity ovPos(-10, 245, -6000, 6000, 2400000, 480000, rounded);
    REQUIRE(ovPos.get_n_corr() == 199);
    REQUIRE(ovPos.get_nfft() >= 199u + 10u + 245u);
    const Ambiguity ovNeg(-199, 10, -6000, 6000, 2400000, 480000, rounded);
    REQUIRE(ovNeg.get_n_corr() == 199);
    REQUIRE(ovNeg.get_nfft() >= 199u + 199u + 10u);
    // 135 km (1080 bins @ 2.4 MHz) at ±2,400 Hz and ±4,000 Hz (beyond ±1,111 Hz non-overlap wall).
    const Ambiguity wide2400(-10, 1080, -2400, 2400, 2400000, 1200000, rounded);
    REQUIRE(wide2400.get_n_corr() == 499);
    REQUIRE(wide2400.get_nfft() >= 499u + 10u + 1080u);
    const Ambiguity wide4000(-10, 1080, -4000, 4000, 2400000, 1200000, rounded);
    REQUIRE(wide4000.get_n_corr() == 299);
    REQUIRE(wide4000.get_nfft() >= 299u + 10u + 1080u);
    REQUIRE_NOTHROW(Ambiguity(-198, 198, -6000, 6000, 2400000, 480000, rounded));
    // Exact integer Doppler step count matches JS/wizard on IEEE-754 boundary CPIs (0.41s and 0.29s).
    const Ambiguity cpi041(-10, 833, -1200, 1200, 2000000, 820000, rounded);
    REQUIRE(cpi041.get_n_doppler_bins() == 985); REQUIRE(cpi041.get_n_corr() == 832);
    REQUIRE(cpi041.get_nfft() >= 832u + 10u + 833u);
    const Ambiguity cpi029(-10, 500, -1000, 1000, 2000000, 580000, rounded);
    REQUIRE(cpi029.get_n_doppler_bins() == 581); REQUIRE(cpi029.get_n_corr() == 998);
    // Delays exceeding the entire CPI length (M * H) must still throw.
    REQUIRE_NOTHROW(Ambiguity(-10, 98, -50, 50, 1000, 100, rounded));
    REQUIRE_THROWS_AS(Ambiguity(-10, 99, -50, 50, 1000, 100, rounded), std::invalid_argument);
}

TEST_CASE("Overlapped batch-CAF matches direct time-domain cross-correlation and DFT oracle", "[process][regression]")
{
    const bool rounded = GENERATE(false, true);
    const int middle = GENERATE(0, 13);
    const int workers = GENERATE(0, 1, 2);
    const std::string workersVal = std::to_string(workers);
    setenv("VECTORWARP_BENCH_RANGE_WORKERS", workersVal.c_str(), 1);
    struct EnvGuard { ~EnvGuard() { unsetenv("VECTORWARP_BENCH_RANGE_WORKERS"); } } envGuard;
    constexpr uint32_t fs = 1000, n = 100; // M = 11 (+/-50 Hz), H = 9, total = 99
    constexpr int32_t delayMin = -12, delayMax = 20; // Both |delayMin| > H and delayMax > H
    Ambiguity ambiguity(delayMin, delayMax, middle - 50, middle + 50, fs, n, rounded);
    const uint32_t M = ambiguity.get_n_doppler_bins(), H = ambiguity.get_n_corr();
    const uint32_t total = M * H;
    REQUIRE(M == 11); REQUIRE(H == 9);
    REQUIRE(ambiguity.get_nfft() >= H + 12u + 20u);
    std::deque<std::complex<double>> ref(n);
    IqData surv(n);
    for (uint32_t i = 0; i < n; ++i) {
      ref[i] = {std::sin(0.17 * i + 0.3), std::cos(0.29 * i - 0.5)};
      surv.push_back({std::cos(0.23 * i + 0.7), std::sin(0.31 * i - 0.2)});
    }
    const auto survVec = surv.view_data();
    const auto* out = ambiguity.process(ref, &surv);
    const uint32_t shift = M / 2 + 1;
    const double twoPi = 2.0 * std::acos(-1.0);
    for (uint32_t d = 0; d < out->delay.size(); ++d) {
      const int32_t lag = out->delay[d];
      std::vector<std::complex<double>> rowCorr(M, {0, 0});
      for (uint32_t b = 0; b < M; ++b) {
        const uint32_t base = b * H;
        for (uint32_t r = 0; r < H; ++r) {
          const int64_t rIdx = int64_t(base + r) - lag;
          if (rIdx >= 0 && rIdx < int64_t(total)) {
            const auto xVal = ref[size_t(rIdx)] *
              std::polar(1.0, twoPi * double(middle) * double(rIdx) / double(fs));
            rowCorr[b] += survVec[base + r] * std::conj(xVal);
          }
        }
      }
      for (uint32_t k = 0; k < M; ++k) {
        std::complex<double> dft{};
        for (uint32_t b = 0; b < M; ++b)
          dft += rowCorr[b] * std::polar(1.0, -twoPi * double((b * k) % M) / double(M));
        const uint32_t outRow = (k + M - shift) % M;
        CHECK_THAT(std::abs(out->data[outRow][d] - dft), Catch::Matchers::WithinAbs(0, 1e-10));
      }
    }
    // Verify borrowed rotated reference + filtered surveillance matches direct path bit-for-bit.
    const int32_t rot = -7;
    std::vector<std::complex<double>> rotRef(n), filtSurv(n);
    for (uint32_t i = 0; i < n; ++i) {
      const int64_t dst = ((int64_t(i) + rot) % int64_t(n) + int64_t(n)) % int64_t(n);
      rotRef[size_t(dst)] = ref[i];
      filtSurv[i] = survVec[i];
    }
    const auto directData = out->data;
    const auto* borrowed = ambiguity.process_borrowed(ref, nullptr, rotRef.data(), filtSurv.data(), n, rot, true);
    for (uint32_t r = 0; r < M; ++r)
      for (uint32_t d = 0; d < directData[r].size(); ++d)
        CHECK_THAT(std::abs(borrowed->data[r][d] - directData[r][d]), Catch::Matchers::WithinAbs(0, 1e-12));
}

TEST_CASE("Impulse correlation preserves signed boundary lags", "[process][regression]")
{
    const bool rounded = GENERATE(false, true);
    const int lag = GENERATE(-7, -3, 0, 3, 7);
    Ambiguity ambiguity(-7, 7, 0, 0, 100, 8, rounded);
    std::deque<std::complex<double>> reference(8, {0, 0});
    reference[lag < 0 ? -lag : 0] = {1, 0};
    IqData surveillance(8);
    for (int i = 0; i < 8; ++i)
      surveillance.push_back({i == (lag > 0 ? lag : 0) ? 1.0 : 0.0, 0});
    const auto* result = ambiguity.process(reference, &surveillance);
    for (unsigned r = 0; r < result->delay.size(); ++r)
      CHECK_THAT(std::abs(result->data[0][r] - (result->delay[r] == lag ? 1.0 : 0.0)),
        Catch::Matchers::WithinAbs(0, 1e-12));
    REQUIRE_THROWS_AS(Ambiguity(-8, 7, 0, 0, 100, 8, rounded), std::invalid_argument);
    REQUIRE_THROWS_AS(Ambiguity(-7, 8, 0, 0, 100, 8, rounded), std::invalid_argument);
}

TEST_CASE("Lag-bounded FFT matches a direct signed-lag correlation oracle", "[process][regression]")
{
  const int middle = GENERATE(-25, 0, 17);
  struct Geometry { int32_t first, last; };
  for (const auto geometry : {Geometry{-7, -2}, Geometry{-3, 4}, Geometry{2, 7}})
  {
    constexpr uint32_t samples = 8;
    Ambiguity ambiguity(geometry.first, geometry.last, middle, middle, 100, samples, false);
    REQUIRE(ambiguity.get_nfft() == samples +
      static_cast<uint32_t>(std::max(std::abs(geometry.first), std::abs(geometry.last))));
    std::deque<std::complex<double>> reference;
    IqData surveillance(samples);
    for (uint32_t i = 0; i < samples; ++i) {
      reference.push_back({double(i + 1), double(int((i * 3) % 5) - 2)});
      surveillance.push_back({double(int((i * 2) % 7) - 3), double(i + 2)});
    }
    const auto signal = surveillance.view_data();
    const auto* result = ambiguity.process(reference, &surveillance);
    for (uint16_t index = 0; index < result->delay.size(); ++index) {
      const int32_t lag = result->delay[index];
      std::complex<double> expected{};
      for (int32_t sample = 0; sample < static_cast<int32_t>(samples); ++sample) {
        const int32_t referenceSample = sample - lag;
        if (referenceSample >= 0 && referenceSample < static_cast<int32_t>(samples))
          expected += signal[sample] * std::conj(reference[referenceSample] *
            std::polar(1.0, 2 * std::acos(-1.0) * middle * referenceSample / 100));
      }
      CHECK_THAT(std::abs(result->data[0][index] - expected),
        Catch::Matchers::WithinAbs(0, 1e-10));
    }
  }
}

/// @brief Test simple ambiguity processing.
TEST_CASE("Process_Simple", "[process]")
{
    auto round_hamming = GENERATE(true, false);

    int32_t delayMin{-10};
    int32_t delayMax{300};
    int32_t dopplerMin{-300};
    int32_t dopplerMax{300};

    uint32_t fs{2'000'000};
    float tCpi{0.5};
    uint32_t nSamples = tCpi * fs;    // narrow on purpose

    Ambiguity ambiguity(delayMin, delayMax, dopplerMin, 
      dopplerMax, fs, nSamples, round_hamming);

    IqData x{nSamples};
    IqData y{nSamples};

    random_iq(x);
    random_iq(y);
    auto map{ambiguity.process(&x, &y)};
    map->set_metrics();
    CHECK(map->maxPower > 0.0);
    CHECK(map->noisePower > 0.0);
}

/// @brief Test processing from a file.
TEST_CASE("Process_File", "[process]")
{
    std::filesystem::path test_input_file("20231214-230611.rspduo");
    // Bail if the test file doesn't exist
    if (!std::filesystem::exists(test_input_file)) {
      SKIP("Input test file does not exist.");
    }
    
    auto round_hamming = GENERATE(true, false);

    int32_t delayMin{-10};
    int32_t delayMax{300};
    int32_t dopplerMin{-300};
    int32_t dopplerMax{300};

    uint32_t fs{2'000'000};
    float tCpi{0.5};
    uint32_t nSamples = tCpi * fs;    // narrow on purpose

    Ambiguity ambiguity(delayMin, delayMax, dopplerMin, 
      dopplerMax, fs, nSamples, round_hamming);
    IqData x{nSamples};
    IqData y{nSamples};

    read_file(x, y, "20231214-230611.rspduo");
    REQUIRE(x.get_length() == x.get_n());

    auto map{ambiguity.process(&x ,&y)};
    map->set_metrics();
    CHECK_THAT(map->maxPower, Catch::Matchers::WithinAbs(30.2816, 0.001));
    CHECK_THAT(map->noisePower, Catch::Matchers::WithinAbs(76.918, 0.001));
}
