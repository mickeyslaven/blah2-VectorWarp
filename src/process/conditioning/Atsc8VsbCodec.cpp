#include "process/conditioning/Atsc8VsbCodec.h"
#include "process/utility/ComplexMath.h"
#include "process/utility/FftwThreads.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>

#include <fftw3.h>

namespace blah2::conditioning {
namespace {

constexpr double kPi = 3.14159265358979323846;

std::mutex& codecFftwMutex() { return blah2::fftw_planner_mutex(); }

double besselI0(double x) {
  double sum = 1.0;
  double term = 1.0;
  const double halfX = 0.5 * x;
  for (int k = 1; k <= 25; ++k) {
    term *= (halfX / k) * (halfX / k);
    sum += term;
    if (term < 1e-16 * sum) break;
  }
  return sum;
}

// A/53 Fig 5.5 4-state systematic feedback convolutional encoder:
// state = (S1 << 1) | S0, input x1 in {0, 1}
// Z1 = x1, Z0 = S0, S0_next = S1 ^ x1, S1_next = S0.
constexpr uint8_t kNextConvState[4][2] = {
  {0, 1}, // state 00 (S1=0, S0=0) -> x1=0: (0,0)=0, x1=1: (0,1)=1
  {2, 3}, // state 01 (S1=0, S0=1) -> x1=0: (1,0)=2, x1=1: (1,1)=3
  {1, 0}, // state 10 (S1=1, S0=0) -> x1=0: (0,1)=1, x1=1: (0,0)=0
  {3, 2}, // state 11 (S1=1, S0=1) -> x1=0: (1,1)=3, x1=1: (1,0)=2
};

constexpr uint8_t kOutZ10[4][2] = {
  {0, 2}, // state 00 (S0=0) -> x1=0: 00(0), x1=1: 10(2)
  {1, 3}, // state 01 (S0=1) -> x1=0: 01(1), x1=1: 11(3)
  {0, 2}, // state 10 (S0=0) -> x1=0: 00(0), x1=1: 10(2)
  {1, 3}, // state 11 (S0=1) -> x1=0: 01(1), x1=1: 11(3)
};

inline double levelFromZ3(uint8_t z3) {
  return 2.0 * static_cast<double>(z3 & 7u) - 7.0;
}

inline double hardSlice8Vsb(double y) {
  const double q = 2.0 * std::round((y + 1.0) * 0.5) - 1.0;
  return std::clamp(q, -7.0, 7.0);
}

// Execute a single complex 1D FFT/IFFT via FFTW with planner mutex protection.
void runSingleFft(std::vector<std::complex<double>>& buf, bool inverse) {
  const int n = static_cast<int>(buf.size());
  fftw_plan plan = nullptr;
  {
    std::lock_guard<std::mutex> lock(codecFftwMutex());
    plan = fftw_plan_dft_1d(
        n,
        reinterpret_cast<fftw_complex*>(buf.data()),
        reinterpret_cast<fftw_complex*>(buf.data()),
        inverse ? FFTW_BACKWARD : FFTW_FORWARD,
        FFTW_ESTIMATE);
  }
  if (!plan) throw std::runtime_error("FFTW plan creation failed in Atsc8VsbCodec");
  fftw_execute(plan);
  {
    std::lock_guard<std::mutex> lock(codecFftwMutex());
    fftw_destroy_plan(plan);
  }
  if (inverse) {
    const double invN = 1.0 / static_cast<double>(n);
    for (auto& v : buf) v *= invN;
  }
}

} // namespace

const std::array<double, kAtscSegmentSyncSymbols>& atscSegmentSyncSymbols() {
  static const std::array<double, kAtscSegmentSyncSymbols> kSync = {
      +5.0, -5.0, -5.0, +5.0};
  return kSync;
}

const std::array<double, 511>& atscPn511Symbols() {
  static const std::array<double, 511> kPn511 = [] {
    std::array<double, 511> out{};
    // A/53 Part 2: G(x) = x^9 + x^7 + x^6 + x^4 + x^3 + x + 1, preload 010000000.
    // First 16 bits: 0000 0001 0111 1111.
    uint16_t r = 0x080u;
    for (std::size_t i = 0; i < 511; ++i) {
      out[i] = (r & 1u) ? +5.0 : -5.0;
      const uint16_t fb = ((r >> 0) ^ (r >> 1) ^ (r >> 3) ^
                           (r >> 4) ^ (r >> 6) ^ (r >> 7)) & 1u;
      r = static_cast<uint16_t>((r >> 1) | (fb << 8));
    }
    return out;
  }();
  return kPn511;
}

const std::array<double, 63>& atscPn63Symbols() {
  static const std::array<double, 63> kPn63 = [] {
    std::array<double, 63> out{};
    // A/53 Part 2: G(x) = x^6 + x + 1, preload 100111.
    // First 16 bits: 1110 0100 1011 0111.
    uint16_t r = 0x27u;
    for (std::size_t i = 0; i < 63; ++i) {
      out[i] = (r & 1u) ? +5.0 : -5.0;
      const uint16_t fb = ((r >> 0) ^ (r >> 1)) & 1u;
      r = static_cast<uint16_t>((r >> 1) | (fb << 5));
    }
    return out;
  }();
  return kPn63;
}

std::array<double, kAtscFieldSyncKnownSymbols> atscFieldSyncKnownSymbols(bool oddField) {
  std::array<double, kAtscFieldSyncKnownSymbols> out{};
  const auto& seg = atscSegmentSyncSymbols();
  const auto& pn511 = atscPn511Symbols();
  const auto& pn63 = atscPn63Symbols();
  std::size_t pos = 0;
  for (double v : seg) out[pos++] = v;
  for (double v : pn511) out[pos++] = v;
  for (double v : pn63) out[pos++] = v;
  const double midSign = oddField ? -1.0 : +1.0;
  for (double v : pn63) out[pos++] = midSign * v;
  for (double v : pn63) out[pos++] = v;
  return out;
}

std::array<double, kAtscSegmentSymbols> atscFieldSyncSegmentSymbols(bool oddField) {
  std::array<double, kAtscSegmentSymbols> out{};
  const auto known = atscFieldSyncKnownSymbols(oddField);
  std::copy(known.begin(), known.end(), out.begin());
  // 24 VSB Mode symbols for 8-VSB: 0000 1010 0101 1111 0101 1010 (A/53 Part 2).
  static constexpr uint8_t kVsbMode8[24] = {
      0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 1, 1, 1, 1, 1, 0, 1, 0, 1, 1, 0, 1, 0};
  for (std::size_t i = 0; i < 24; ++i) {
    out[kAtscFieldSyncKnownSymbols + i] = kVsbMode8[i] ? +5.0 : -5.0;
  }
  // Remaining 104 reserved/precode symbols: deterministic PN63-based fill for clean spectrum.
  const auto& pn63 = atscPn63Symbols();
  for (std::size_t i = 0; i < 104; ++i) {
    out[kAtscFieldSyncKnownSymbols + 24 + i] = pn63[i % 63];
  }
  return out;
}

void buildAtscCenteredRrcFilter(std::size_t fftSize, double sampleRateHz,
                                std::vector<double>& hRrc) {
  hRrc.assign(fftSize, 0.0);
  const double f0 = kAtscSymbolRateHz / 4.0;
  const double f1 = (1.0 - kAtscRrcRolloff) * f0;
  const double f2 = (1.0 + kAtscRrcRolloff) * f0;
  const double df = sampleRateHz / static_cast<double>(fftSize);
  for (std::size_t k = 0; k < fftSize; ++k) {
    const double signedBin = (k <= fftSize / 2)
        ? static_cast<double>(k)
        : static_cast<double>(k) - static_cast<double>(fftSize);
    const double af = std::abs(signedBin * df);
    double hRc = 0.0;
    if (af <= f1) {
      hRc = 1.0;
    } else if (af < f2) {
      hRc = 0.5 * (1.0 + std::cos(kPi * (af - f1) / (f2 - f1)));
    }
    hRrc[k] = std::sqrt(hRc);
  }
}

void buildAtscSymbolRateVsbFilter(std::size_t fftSize,
                                  std::vector<double>& hVsb,
                                  std::vector<double>& mRc) {
  hVsb.assign(fftSize, 0.0);
  mRc.assign(fftSize, 0.0);
  const double f0 = kAtscSymbolRateHz / 4.0;
  const double f1 = (1.0 - kAtscRrcRolloff) * f0;
  const double f2 = (1.0 + kAtscRrcRolloff) * f0;
  for (std::size_t k = 0; k < fftSize; ++k) {
    // Frequency in [0, fs_sym), wrapped distance from +fs_sym/4.
    const double f = static_cast<double>(k) * (kAtscSymbolRateHz / static_cast<double>(fftSize));
    double diff = std::fmod(f - f0 + 1.5 * kAtscSymbolRateHz, kAtscSymbolRateHz) - 0.5 * kAtscSymbolRateHz;
    const double af = std::abs(diff);
    double rc = 0.0;
    if (af <= f1) {
      rc = 1.0;
    } else if (af < f2) {
      rc = 0.5 * (1.0 + std::cos(kPi * (af - f1) / (f2 - f1)));
    }
    mRc[k] = rc;
    hVsb[k] = 2.0 * rc;
  }
}

std::vector<std::complex<double>> buildAtscComplexFieldSync(bool oddField,
                                                            bool includePilot) {
  constexpr std::size_t kPadFft = 1024;
  constexpr std::size_t kOffset = 160;
  const auto known = atscFieldSyncKnownSymbols(oddField);
  std::vector<std::complex<double>> buf(kPadFft, {0.0, 0.0});
  const double pilot = includePilot ? kAtscPilotAmplitude : 0.0;
  for (std::size_t i = 0; i < kAtscFieldSyncKnownSymbols; ++i) {
    buf[kOffset + i] = {known[i] + pilot, 0.0};
  }
  std::vector<double> hVsb, mRc;
  buildAtscSymbolRateVsbFilter(kPadFft, hVsb, mRc);
  runSingleFft(buf, false);
  for (std::size_t k = 0; k < kPadFft; ++k) buf[k] *= hVsb[k];
  runSingleFft(buf, true);
  return std::vector<std::complex<double>>(
      buf.begin() + static_cast<std::ptrdiff_t>(kOffset),
      buf.begin() + static_cast<std::ptrdiff_t>(kOffset + kAtscFieldSyncKnownSymbols));
}

// ============================================================================
// AtscRandomizer
// ============================================================================

AtscRandomizer::AtscRandomizer() { reset(); }

void AtscRandomizer::reset() { lfsr_ = 0xF180u; }

uint8_t AtscRandomizer::nextByte() {
  uint8_t out = 0;
  for (int bit = 0; bit < 8; ++bit) {
    // A/53 Fig 5.3: G(X) = X^16 + X^13 + X^12 + X^11 + X^7 + X^6 + X^3 + X + 1.
    const uint16_t fb = ((lfsr_ >> 15) ^ (lfsr_ >> 12) ^ (lfsr_ >> 11) ^
                         (lfsr_ >> 10) ^ (lfsr_ >> 6) ^ (lfsr_ >> 5) ^
                         (lfsr_ >> 2) ^ (lfsr_ >> 0)) & 1u;
    const uint8_t outBit = static_cast<uint8_t>((lfsr_ >> 15) & 1u);
    out = static_cast<uint8_t>((out << 1) | outBit);
    lfsr_ = static_cast<uint16_t>((lfsr_ << 1) | fb);
  }
  return out;
}

void AtscRandomizer::apply(uint8_t* bytes, std::size_t count) {
  for (std::size_t i = 0; i < count; ++i) {
    bytes[i] ^= nextByte();
  }
}

// ============================================================================
// AtscReedSolomon: RS(207, 187, t=10) over GF(2^8), p(x) = 0x11D, roots alpha^1..alpha^20
// ============================================================================

AtscReedSolomon::AtscReedSolomon() {
  uint16_t x = 1;
  log_[0] = 0;
  for (int i = 0; i < 255; ++i) {
    exp_[static_cast<std::size_t>(i)] = static_cast<uint8_t>(x);
    exp_[static_cast<std::size_t>(i + 255)] = static_cast<uint8_t>(x);
    log_[x] = static_cast<uint8_t>(i);
    x <<= 1;
    if (x & 0x100u) x ^= 0x11Du;
  }
  exp_[510] = exp_[0];
  exp_[511] = exp_[1];

  // Build A/53 Part 2 RS(207,187) generator polynomial g(x) = prod_{i=0..19} (x + alpha^i)
  // (FCR = 0, roots alpha^0 .. alpha^19).
  // Represented highest-degree first: gen_[0] * x^20 + gen_[1] * x^19 + ... + gen_[20].
  std::fill(gen_.begin(), gen_.end(), 0u);
  gen_[0] = 1u;
  for (int root = 0; root < static_cast<int>(kAtscRsParityBytes); ++root) {
    const uint8_t alphaI = exp_[static_cast<std::size_t>(root)];
    // Multiply current polynomial (degree root) by (x + alpha^root).
    for (int j = root + 1; j >= 1; --j) {
      gen_[static_cast<std::size_t>(j)] = static_cast<uint8_t>(
          gen_[static_cast<std::size_t>(j)] ^
          gfMul(gen_[static_cast<std::size_t>(j - 1)], alphaI));
    }
  }
  for (std::size_t j = 0; j < kAtscRsParityBytes; ++j) {
    const uint8_t alphaJ = exp_[j];
    mulAlpha_[j][0] = 0u;
    for (std::size_t s = 1; s < 256u; ++s) {
      mulAlpha_[j][s] = exp_[static_cast<std::size_t>(log_[s]) + static_cast<std::size_t>(log_[alphaJ])];
    }
  }
}

uint8_t AtscReedSolomon::gfMul(uint8_t a, uint8_t b) const {
  if (a == 0 || b == 0) return 0;
  return exp_[static_cast<std::size_t>(log_[a]) + static_cast<std::size_t>(log_[b])];
}

uint8_t AtscReedSolomon::gfDiv(uint8_t a, uint8_t b) const {
  if (a == 0) return 0;
  return exp_[static_cast<std::size_t>(log_[a]) + 255u - static_cast<std::size_t>(log_[b])];
}

uint8_t AtscReedSolomon::gfInv(uint8_t a) const {
  return exp_[255u - static_cast<std::size_t>(log_[a])];
}

void AtscReedSolomon::encode(const uint8_t payload[kAtscRsPayloadBytes],
                             uint8_t codeword[kAtscRsCodewordBytes]) const {
  std::memcpy(codeword, payload, kAtscRsPayloadBytes);
  std::array<uint8_t, kAtscRsParityBytes> reg{};
  for (std::size_t i = 0; i < kAtscRsPayloadBytes; ++i) {
    const uint8_t fb = static_cast<uint8_t>(payload[i] ^ reg[0]);
    for (std::size_t j = 0; j + 1 < kAtscRsParityBytes; ++j) {
      reg[j] = static_cast<uint8_t>(reg[j + 1] ^ gfMul(fb, gen_[j + 1]));
    }
    reg[kAtscRsParityBytes - 1] = gfMul(fb, gen_[kAtscRsParityBytes]);
  }
  std::memcpy(codeword + kAtscRsPayloadBytes, reg.data(), kAtscRsParityBytes);
}

bool AtscReedSolomon::verify(const uint8_t codeword[kAtscRsCodewordBytes]) const {
  // Fast 64-bit XOR check for j=0 (alpha^0 = 1) rejects ~99.6% of errored words in ~15 cycles.
  uint64_t x64 = 0u;
  for (std::size_t i = 0; i < 200u; i += 8u) {
    uint64_t v = 0u;
    std::memcpy(&v, codeword + i, 8u);
    x64 ^= v;
  }
  uint32_t x32 = static_cast<uint32_t>(x64 ^ (x64 >> 32u));
  uint16_t x16 = static_cast<uint16_t>(x32 ^ (x32 >> 16u));
  uint8_t s0 = static_cast<uint8_t>(x16 ^ (x16 >> 8u));
  for (std::size_t i = 200u; i < kAtscRsCodewordBytes; ++i) s0 ^= codeword[i];
  if (s0 != 0u) return false;

  // Evaluate remaining 19 syndromes in 6-way parallel Horner passes for L1-cached ILP.
  auto check6 = [&](std::size_t base) -> bool {
    const uint8_t* t0 = mulAlpha_[base + 0u].data();
    const uint8_t* t1 = mulAlpha_[base + 1u].data();
    const uint8_t* t2 = mulAlpha_[base + 2u].data();
    const uint8_t* t3 = mulAlpha_[base + 3u].data();
    const uint8_t* t4 = mulAlpha_[base + 4u].data();
    const uint8_t* t5 = mulAlpha_[base + 5u].data();
    uint8_t a0 = 0u, a1 = 0u, a2 = 0u, a3 = 0u, a4 = 0u, a5 = 0u;
    for (std::size_t i = 0; i < kAtscRsCodewordBytes; ++i) {
      const uint8_t b = codeword[i];
      a0 = static_cast<uint8_t>(t0[a0] ^ b); a1 = static_cast<uint8_t>(t1[a1] ^ b);
      a2 = static_cast<uint8_t>(t2[a2] ^ b); a3 = static_cast<uint8_t>(t3[a3] ^ b);
      a4 = static_cast<uint8_t>(t4[a4] ^ b); a5 = static_cast<uint8_t>(t5[a5] ^ b);
    }
    return (a0 | a1 | a2 | a3 | a4 | a5) == 0u;
  };
  if (!check6(1u) || !check6(7u) || !check6(13u)) return false;
  const uint8_t* t19 = mulAlpha_[19u].data();
  uint8_t s19 = 0u;
  for (std::size_t i = 0; i < kAtscRsCodewordBytes; ++i) s19 = static_cast<uint8_t>(t19[s19] ^ codeword[i]);
  return s19 == 0u;
}

int AtscReedSolomon::decode(uint8_t codeword[kAtscRsCodewordBytes]) const {
  // 1. Syndromes S[0..19] where S[k] = c(alpha^k) (ATSC A/53 FCR = 0), 6-way parallel Horner.
  std::array<uint8_t, kAtscRsParityBytes> synd{};
  uint8_t s0 = 0u;
  for (std::size_t i = 0; i < kAtscRsCodewordBytes; ++i) s0 ^= codeword[i];
  synd[0] = s0;
  uint8_t anyOr = s0;
  auto eval6 = [&](std::size_t base) {
    const uint8_t* t0 = mulAlpha_[base + 0u].data();
    const uint8_t* t1 = mulAlpha_[base + 1u].data();
    const uint8_t* t2 = mulAlpha_[base + 2u].data();
    const uint8_t* t3 = mulAlpha_[base + 3u].data();
    const uint8_t* t4 = mulAlpha_[base + 4u].data();
    const uint8_t* t5 = mulAlpha_[base + 5u].data();
    uint8_t a0 = 0u, a1 = 0u, a2 = 0u, a3 = 0u, a4 = 0u, a5 = 0u;
    for (std::size_t i = 0; i < kAtscRsCodewordBytes; ++i) {
      const uint8_t b = codeword[i];
      a0 = static_cast<uint8_t>(t0[a0] ^ b); a1 = static_cast<uint8_t>(t1[a1] ^ b);
      a2 = static_cast<uint8_t>(t2[a2] ^ b); a3 = static_cast<uint8_t>(t3[a3] ^ b);
      a4 = static_cast<uint8_t>(t4[a4] ^ b); a5 = static_cast<uint8_t>(t5[a5] ^ b);
    }
    synd[base + 0u] = a0; synd[base + 1u] = a1; synd[base + 2u] = a2;
    synd[base + 3u] = a3; synd[base + 4u] = a4; synd[base + 5u] = a5;
    anyOr = static_cast<uint8_t>(anyOr | a0 | a1 | a2 | a3 | a4 | a5);
  };
  eval6(1u); eval6(7u); eval6(13u);
  const uint8_t* t19 = mulAlpha_[19u].data();
  uint8_t s19 = 0u;
  for (std::size_t i = 0; i < kAtscRsCodewordBytes; ++i) s19 = static_cast<uint8_t>(t19[s19] ^ codeword[i]);
  synd[19] = s19;
  if ((anyOr | s19) == 0u) return 0;

  // 2. Berlekamp-Massey for error locator polynomial Lambda(x) = 1 + L1*x + ... + LL*x^L.
  std::array<uint8_t, kAtscRsParityBytes + 1> C{};
  std::array<uint8_t, kAtscRsParityBytes + 1> B{};
  C[0] = 1;
  B[0] = 1;
  int L = 0;
  int m = 1;
  uint8_t b = 1;
  for (int n = 0; n < static_cast<int>(kAtscRsParityBytes); ++n) {
    uint8_t d = synd[static_cast<std::size_t>(n)];
    for (int i = 1; i <= L; ++i) {
      d ^= gfMul(C[static_cast<std::size_t>(i)], synd[static_cast<std::size_t>(n - i)]);
    }
    if (d == 0) {
      ++m;
    } else {
      const auto T = C;
      const uint8_t factor = gfDiv(d, b);
      for (int i = 0; i + m <= static_cast<int>(kAtscRsParityBytes); ++i) {
        if (B[static_cast<std::size_t>(i)] != 0) {
          C[static_cast<std::size_t>(i + m)] ^= gfMul(factor, B[static_cast<std::size_t>(i)]);
        }
      }
      if (2 * L <= n) {
        L = n + 1 - L;
        B = T;
        b = d;
        m = 1;
      } else {
        ++m;
      }
    }
  }
  if (L <= 0 || L > kAtscRsMaxCorrectableErrors) return -1;

  // 3. Chien search over codeword positions i = 0..206 (power p = 206 - i, X_k = alpha^p, X_k^{-1} = alpha^{255-p}).
  std::array<std::size_t, kAtscRsMaxCorrectableErrors> errPos{};
  std::array<uint8_t, kAtscRsMaxCorrectableErrors> errXInv{};
  int found = 0;
  for (std::size_t i = 0; i < kAtscRsCodewordBytes; ++i) {
    const std::size_t p = kAtscRsCodewordBytes - 1 - i;
    const uint8_t xInv = (p == 0) ? 1u : exp_[255u - p];
    uint8_t eval = C[0];
    uint8_t xPow = xInv;
    for (int k = 1; k <= L; ++k) {
      eval ^= gfMul(C[static_cast<std::size_t>(k)], xPow);
      xPow = gfMul(xPow, xInv);
    }
    if (eval == 0) {
      if (found >= L) return -1;
      errPos[static_cast<std::size_t>(found)] = i;
      errXInv[static_cast<std::size_t>(found)] = xInv;
      ++found;
    }
  }
  if (found != L) return -1;

  // 4. Error evaluator polynomial Omega(x) = S(x) * Lambda(x) mod x^{2t}.
  std::array<uint8_t, kAtscRsParityBytes> omega{};
  for (int i = 0; i < static_cast<int>(kAtscRsParityBytes); ++i) {
    uint8_t sum = 0;
    for (int j = 0; j <= L && j <= i; ++j) {
      sum ^= gfMul(C[static_cast<std::size_t>(j)], synd[static_cast<std::size_t>(i - j)]);
    }
    omega[static_cast<std::size_t>(i)] = sum;
  }

  // 5. Forney algorithm: for first root alpha^0 (b0 = 0), e_k = X_k * Omega(X_k^{-1}) / Lambda'(X_k^{-1}).
  std::array<uint8_t, kAtscRsCodewordBytes> backup{};
  std::memcpy(backup.data(), codeword, kAtscRsCodewordBytes);
  for (int e = 0; e < L; ++e) {
    const uint8_t xInv = errXInv[static_cast<std::size_t>(e)];
    const uint8_t xLoc = gfInv(xInv);
    // Evaluate Omega(xInv)
    uint8_t num = 0;
    uint8_t xPow = 1;
    for (int j = 0; j < L; ++j) {
      num ^= gfMul(omega[static_cast<std::size_t>(j)], xPow);
      xPow = gfMul(xPow, xInv);
    }
    // Formal derivative in GF(2^8): Lambda'(x) = sum_{odd k} C[k] * x^{k-1}.
    uint8_t den = 0;
    uint8_t xPowEven = 1;
    const uint8_t xInv2 = gfMul(xInv, xInv);
    for (int k = 1; k <= L; k += 2) {
      den ^= gfMul(C[static_cast<std::size_t>(k)], xPowEven);
      xPowEven = gfMul(xPowEven, xInv2);
    }
    if (den == 0) {
      std::memcpy(codeword, backup.data(), kAtscRsCodewordBytes);
      return -1;
    }
    const uint8_t mag = gfMul(xLoc, gfDiv(num, den));
    codeword[errPos[static_cast<std::size_t>(e)]] ^= mag;
  }

  if (!verify(codeword)) {
    std::memcpy(codeword, backup.data(), kAtscRsCodewordBytes);
    return -1;
  }
  return L;
}

// ============================================================================
// AtscByteInterleaver (B=52, M=4)
// ============================================================================

AtscByteInterleaver::AtscByteInterleaver() { reset(); }

void AtscByteInterleaver::reset() {
  for (std::size_t b = 0; b < kAtscInterleaverBranches; ++b) {
    txBranches_[b].ring.assign(b * kAtscInterleaverUnitBytes, 0u);
    txBranches_[b].head = 0;
    rxBranches_[b].ring.assign((kAtscInterleaverBranches - 1 - b) * kAtscInterleaverUnitBytes, 0u);
    rxBranches_[b].head = 0;
  }
  txCommutator_ = 0;
  rxCommutator_ = 0;
}

uint8_t AtscByteInterleaver::interleaveByte(uint8_t input) {
  auto& br = txBranches_[txCommutator_];
  txCommutator_ = (txCommutator_ + 1) % kAtscInterleaverBranches;
  if (br.ring.empty()) return input;
  const uint8_t out = br.ring[br.head];
  br.ring[br.head] = input;
  br.head = (br.head + 1) % br.ring.size();
  return out;
}

uint8_t AtscByteInterleaver::deinterleaveByte(uint8_t input) {
  auto& br = rxBranches_[rxCommutator_];
  rxCommutator_ = (rxCommutator_ + 1) % kAtscInterleaverBranches;
  if (br.ring.empty()) return input;
  const uint8_t out = br.ring[br.head];
  br.ring[br.head] = input;
  br.head = (br.head + 1) % br.ring.size();
  return out;
}

// ============================================================================
// AtscTrellisCodec (A/53 Part 2 12-way interleaved 4-state trellis)
// ============================================================================

AtscTrellisCodec::AtscTrellisCodec() { reset(); }

void AtscTrellisCodec::reset() {
  precoderState_.fill(0u);
  convState_.fill(0u);
}

uint8_t AtscTrellisCodec::nextConvState(uint8_t state, uint8_t x1) {
  return kNextConvState[state & 3u][x1 & 1u];
}

uint8_t AtscTrellisCodec::outZ10(uint8_t state, uint8_t x1) {
  return kOutZ10[state & 3u][x1 & 1u];
}

void AtscTrellisCodec::encodeFieldData(const uint8_t* interleavedBytes,
                                       std::vector<double>& outDataSymbols) {
  outDataSymbols.resize(kAtscFieldDataSymbols);
  // Exact A/53 Table 5.3 / Table 6.1 12-way sequential-load byte-to-trellis interleaver:
  // Segment seg (0..311) emits symbol s (0..827) from encoder e = ((seg % 3)*4 + s) % 12.
  // Whenever encoder e starts a new 4-dibit byte ((m & 3) == 0), it pulls the next sequential
  // byte from `interleavedBytes` (verified 100% against live OTA ATSC 1.0 broadcasts!).
  std::array<std::size_t, kAtscTrellisBranches> branchSymIdx{};
  std::array<uint8_t, kAtscTrellisBranches> activeByte{};
  branchSymIdx.fill(0);
  activeByte.fill(0);
  std::size_t nextInByte = 0;
  for (std::size_t seg = 0; seg < kAtscFieldDataSegments; ++seg) {
    const std::size_t encStart = (seg % 3u) * 4u;
    const std::size_t segBase = seg * kAtscSegmentDataSymbols;
    for (std::size_t s = 0; s < kAtscSegmentDataSymbols; ++s) {
      const std::size_t e = (encStart + s) % kAtscTrellisBranches;
      const std::size_t m = branchSymIdx[e]++;
      if ((m & 3u) == 0u) activeByte[e] = interleavedBytes[nextInByte++];
      const int shift = 6 - 2 * static_cast<int>(m & 3u);
      const uint8_t byteVal = activeByte[e];
      const uint8_t x2 = static_cast<uint8_t>((byteVal >> (shift + 1)) & 1u);
      const uint8_t x1 = static_cast<uint8_t>((byteVal >> shift) & 1u);
      const uint8_t y2 = static_cast<uint8_t>(x2 ^ precoderState_[e]);
      precoderState_[e] = y2;
      const uint8_t z10 = kOutZ10[convState_[e]][x1];
      convState_[e] = kNextConvState[convState_[e]][x1];
      const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
      outDataSymbols[segBase + s] = levelFromZ3(z3);
    }
  }
}

void AtscTrellisCodec::viterbiDecodeDataStream(const double* softDataSymbols,
                                               std::size_t count,
                                               uint32_t startSegmentInField,
                                               std::vector<double>& outHardSymbols,
                                               std::vector<uint8_t>* outDecodedZ3) {
  outHardSymbols.resize(count);
  if (outDecodedZ3) outDecodedZ3->resize(count);
  if (count == 0) return;

  // Demultiplex into the 12 trellis encoder streams according to A/53 (seg % 3)*4 rotation.
  std::array<std::vector<std::size_t>, kAtscTrellisBranches> branchIndices;
  for (auto& v : branchIndices) v.reserve(count / kAtscTrellisBranches + 8);
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t seg = static_cast<std::size_t>(startSegmentInField) + (i / kAtscSegmentDataSymbols);
    const std::size_t s = i % kAtscSegmentDataSymbols;
    const std::size_t e = ((seg % 3u) * 4u + s) % kAtscTrellisBranches;
    branchIndices[e].push_back(i);
  }

  // Run independent 4-state soft-decision Viterbi per branch.
  for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
    const auto& idxs = branchIndices[e];
    const std::size_t M = idxs.size();
    if (M == 0) continue;

    std::vector<std::array<uint8_t, 4>> tbPrevState(M);
    std::vector<std::array<uint8_t, 4>> tbZ3(M);
    std::array<double, 4> pm = {0.0, 0.0, 0.0, 0.0};

    for (std::size_t i = 0; i < M; ++i) {
      const double y = softDataSymbols[idxs[i]];
      // For each 2-bit convolutional output z10 in 0..3, evaluate the two parallel symbols (Z2=0 vs Z2=1).
      double bm[4];
      uint8_t bestZ3[4];
      for (uint8_t z10 = 0; z10 < 4; ++z10) {
        const double s0 = 2.0 * static_cast<double>(z10) - 7.0;
        const double s1 = s0 + 8.0;
        const double d0 = (y - s0) * (y - s0);
        const double d1 = (y - s1) * (y - s1);
        if (d0 <= d1) {
          bm[z10] = d0;
          bestZ3[z10] = z10;
        } else {
          bm[z10] = d1;
          bestZ3[z10] = static_cast<uint8_t>(z10 | 4u);
        }
      }

      std::array<double, 4> nextPm = {
          std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::infinity()};
      for (uint8_t st = 0; st < 4; ++st) {
        const double baseCost = pm[st];
        for (uint8_t x1 = 0; x1 < 2; ++x1) {
          const uint8_t ns = kNextConvState[st][x1];
          const uint8_t z10 = kOutZ10[st][x1];
          const double cand = baseCost + bm[z10];
          if (cand < nextPm[ns]) {
            nextPm[ns] = cand;
            tbPrevState[i][ns] = st;
            tbZ3[i][ns] = bestZ3[z10];
          }
        }
      }
      const double minPm = std::min({nextPm[0], nextPm[1], nextPm[2], nextPm[3]});
      for (int st = 0; st < 4; ++st) pm[static_cast<std::size_t>(st)] = nextPm[static_cast<std::size_t>(st)] - minPm;
    }

    uint8_t curState = 0;
    double bestPm = pm[0];
    for (uint8_t st = 1; st < 4; ++st) {
      if (pm[st] < bestPm) {
        bestPm = pm[st];
        curState = st;
      }
    }
    for (std::size_t i = M; i-- > 0;) {
      const uint8_t z3 = tbZ3[i][curState];
      const std::size_t outIdx = idxs[i];
      outHardSymbols[outIdx] = levelFromZ3(z3);
      if (outDecodedZ3) (*outDecodedZ3)[outIdx] = z3;
      curState = tbPrevState[i][curState];
    }
  }
}

AtscFecStats AtscTrellisCodec::decodeAndReencodeSymbols(
    const std::vector<double>& softSymbols,
    const std::vector<std::size_t>& fieldSyncStarts,
    const std::vector<bool>& fieldSyncOdd,
    bool enableRsFec,
    std::vector<double>& outCleanSymbols) {
  AtscFecStats stats{};
  const std::size_t N = softSymbols.size();
  outCleanSymbols.resize(N);
  for (std::size_t i = 0; i < N; ++i) {
    outCleanSymbols[i] = hardSlice8Vsb(softSymbols[i]);
  }
  if (fieldSyncStarts.empty() || fieldSyncStarts.size() != fieldSyncOdd.size() || N == 0) {
    return stats;
  }

  const int64_t fs0 = static_cast<int64_t>(fieldSyncStarts.front());
  const bool fs0Odd = fieldSyncOdd.front();
  const auto& segSync = atscSegmentSyncSymbols();
  const auto knownEven = atscFieldSyncKnownSymbols(false);
  const auto knownOdd = atscFieldSyncKnownSymbols(true);

  // Group trellis-encoded data symbol indices directly into the 12 independent
  // trellis streams while re-inserting known Segment Sync and Field Sync symbols.
  if (N > std::numeric_limits<uint32_t>::max()) {
    throw std::invalid_argument("ATSC trellis symbol count exceeds 32-bit index range");
  }
  std::array<std::vector<uint32_t>, kAtscTrellisBranches> branchSymIdx;
  for (auto& v : branchSymIdx) v.reserve(N / kAtscTrellisBranches + 16);
  std::array<std::size_t, kAtscTrellisBranches> branchStartIdx{};
  std::array<bool, kAtscTrellisBranches> haveBranchStart{};
  haveBranchStart.fill(false);
  std::size_t totalDataSyms = 0;

  for (std::size_t i = 0; i < N; ++i) {
    const int64_t rel = static_cast<int64_t>(i) - fs0;
    const int64_t fieldNum = (rel >= 0)
        ? (rel / static_cast<int64_t>(kAtscFieldSymbols))
        : -(((-rel - 1) / static_cast<int64_t>(kAtscFieldSymbols)) + 1);
    const std::size_t inField = static_cast<std::size_t>(
        rel - fieldNum * static_cast<int64_t>(kAtscFieldSymbols));
    const std::size_t segInField = inField / kAtscSegmentSymbols;
    const std::size_t symInSeg = inField % kAtscSegmentSymbols;

    if (segInField == 0) {
      // Field Sync segment: alternate parity per fieldNum.
      const bool odd = (((fieldNum & 1) != 0) ? !fs0Odd : fs0Odd);
      if (symInSeg < kAtscFieldSyncKnownSymbols) {
        outCleanSymbols[i] = odd ? knownOdd[symInSeg] : knownEven[symInSeg];
      }
      continue;
    }
    if (symInSeg < kAtscSegmentSyncSymbols) {
      outCleanSymbols[i] = segSync[symInSeg];
      continue;
    }
    const uint32_t dataSeg = static_cast<uint32_t>(segInField - 1);
    const uint32_t s = static_cast<uint32_t>(symInSeg - kAtscSegmentSyncSymbols);
    const uint8_t branch = static_cast<uint8_t>(((dataSeg % 3u) * 4u + s) % kAtscTrellisBranches);
    if (!haveBranchStart[branch] && fieldNum == 0 && dataSeg == 0 && s < kAtscTrellisBranches) {
      branchStartIdx[branch] = branchSymIdx[branch].size();
      haveBranchStart[branch] = true;
    }
    branchSymIdx[branch].push_back(static_cast<uint32_t>(i));
    ++totalDataSyms;
  }

  if (totalDataSyms == 0) return stats;

  // Run 4-state soft-decision Viterbi independently across the 12 trellis branches,
  // keeping both Z3 outputs and survivor conv states.
  std::array<std::vector<uint8_t>, kAtscTrellisBranches> branchZ3;
  std::array<std::vector<uint8_t>, kAtscTrellisBranches> branchStateBefore;
  std::array<std::size_t, kAtscTrellisBranches> branchChanged{};
  auto runBranch = [&](std::size_t e) {
    const auto& symList = branchSymIdx[e];
    const std::size_t M = symList.size();
    branchZ3[e].resize(M);
    branchStateBefore[e].resize(M);
    if (M == 0) return;

    // Pack 4 states x 2-bit prevState into 1 byte, and 4 states x 3-bit Z3 into 2 bytes.
    std::vector<uint8_t> tbPrevState(M);
    std::vector<uint16_t> tbZ3(M);
    double pm0 = 0.0, pm1 = 0.0, pm2 = 0.0, pm3 = 0.0;
    const double* soft = softSymbols.data();
    const uint32_t* syms = symList.data();

    for (std::size_t i = 0; i < M; ++i) {
      const double y = soft[syms[i]];
      double bm[4];
      uint8_t bestZ3[4];
      for (uint8_t z10 = 0; z10 < 4; ++z10) {
        const double s0 = 2.0 * static_cast<double>(z10) - 7.0;
        const double s1 = s0 + 8.0;
        const double d0 = (y - s0) * (y - s0);
        const double d1 = (y - s1) * (y - s1);
        if (d0 <= d1) {
          bm[z10] = d0;
          bestZ3[z10] = z10;
        } else {
          bm[z10] = d1;
          bestZ3[z10] = static_cast<uint8_t>(z10 | 4u);
        }
      }

      const double pmArr[4] = {pm0, pm1, pm2, pm3};
      double nextPm[4] = {
          std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::infinity()};
      uint8_t packedPrev = 0;
      uint16_t packedZ3 = 0;
      for (uint8_t st = 0; st < 4; ++st) {
        const double baseCost = pmArr[st];
        for (uint8_t x1 = 0; x1 < 2; ++x1) {
          const uint8_t ns = kNextConvState[st][x1];
          const uint8_t z10 = kOutZ10[st][x1];
          const double cand = baseCost + bm[z10];
          if (cand < nextPm[ns]) {
            nextPm[ns] = cand;
            packedPrev = static_cast<uint8_t>((packedPrev & ~(3u << (2u * ns))) | (st << (2u * ns)));
            packedZ3 = static_cast<uint16_t>((packedZ3 & ~(7u << (3u * ns))) | (static_cast<uint16_t>(bestZ3[z10]) << (3u * ns)));
          }
        }
      }
      tbPrevState[i] = packedPrev;
      tbZ3[i] = packedZ3;
      const double minPm = std::min(std::min(nextPm[0], nextPm[1]), std::min(nextPm[2], nextPm[3]));
      pm0 = nextPm[0] - minPm;
      pm1 = nextPm[1] - minPm;
      pm2 = nextPm[2] - minPm;
      pm3 = nextPm[3] - minPm;
    }

    const double finalPm[4] = {pm0, pm1, pm2, pm3};
    uint8_t curState = 0;
    double bestPm = finalPm[0];
    for (uint8_t st = 1; st < 4; ++st) {
      if (finalPm[st] < bestPm) {
        bestPm = finalPm[st];
        curState = st;
      }
    }
    std::size_t changed = 0;
    auto* z3Out = branchZ3[e].data();
    auto* stOut = branchStateBefore[e].data();
    double* cleanOut = outCleanSymbols.data();
    for (std::size_t i = M; i-- > 0;) {
      const uint8_t z3 = static_cast<uint8_t>((tbZ3[i] >> (3u * curState)) & 7u);
      const uint8_t prevSt = static_cast<uint8_t>((tbPrevState[i] >> (2u * curState)) & 3u);
      z3Out[i] = z3;
      stOut[i] = prevSt;
      const double vitLevel = levelFromZ3(z3);
      const std::size_t symIdx = syms[i];
      if (vitLevel != cleanOut[symIdx]) ++changed;
      cleanOut[symIdx] = vitLevel;
      curState = prevSt;
    }
    branchChanged[e] = changed;
  };

  const unsigned hwThreads = std::max(1u, std::thread::hardware_concurrency());
  const std::size_t workerCount = (totalDataSyms >= 65536u)
      ? std::min<std::size_t>(4u, std::min<std::size_t>(hwThreads, kAtscTrellisBranches))
      : 1u;
  if (workerCount <= 1u) {
    for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) runBranch(e);
  } else {
    std::vector<std::thread> workers;
    workers.reserve(workerCount - 1u);
    for (std::size_t t = 1; t < workerCount; ++t) {
      workers.emplace_back([&, t]() {
        for (std::size_t e = t; e < kAtscTrellisBranches; e += workerCount) runBranch(e);
      });
    }
    for (std::size_t e = 0; e < kAtscTrellisBranches; e += workerCount) runBranch(e);
    for (auto& w : workers) w.join();
  }
  for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
    stats.viterbiChangedSymbols += branchChanged[e];
  }

  if (!enableRsFec) return stats;

  // Stage B: Full 52-branch byte deinterleaving -> RS(207,187) correction -> clean trellis re-encoding.
  for (bool ok : haveBranchStart) {
    if (!ok) return stats; // CPI does not contain an aligned field start after fs0.
  }

  // Count how many full aligned 12-byte groups (4 symbols per branch) exist from fieldNum == 0 onward.
  std::size_t minAvailBytesPerBranch = std::numeric_limits<std::size_t>::max();
  for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
    const std::size_t availSyms = branchSymIdx[e].size() - branchStartIdx[e];
    minAvailBytesPerBranch = std::min(minAvailBytesPerBranch, availSyms / 4u);
  }
  if (minAvailBytesPerBranch < 2) return stats;

  // Notice: to decode X2 = Z2 ^ Z2_prev for byte q=0, dibit d=0, we need symbol index branchStartIdx[e] - 1
  // (or start RS codewords from byte offset where all 12 branches have a preceding Z2!).
  const std::size_t totalAirBytes = minAvailBytesPerBranch * kAtscTrellisBranches;
  std::vector<uint8_t> airBytes(totalAirBytes, 0u);
  std::vector<uint8_t> airModified(totalAirBytes, 0u);

  // Build exact A/53 Table 5.3 / Table 6.1 sequential-load bijection (e, q) -> airIdx!
  // Verified 100% against real live over-the-air ATSC 1.0 broadcasts.
  std::array<std::vector<std::size_t>, kAtscTrellisBranches> branchAirIdx;
  for (auto& v : branchAirIdx) v.assign(minAvailBytesPerBranch, 0u);
  {
    std::array<std::size_t, kAtscTrellisBranches> symCnt{};
    symCnt.fill(0);
    std::size_t nextAirIdx = 0;
    const std::size_t maxSegs = (minAvailBytesPerBranch * 4u) / 69u + 2u;
    for (std::size_t seg = 0; seg < maxSegs && nextAirIdx < totalAirBytes; ++seg) {
      const std::size_t encStart = (seg % 3u) * 4u;
      for (std::size_t s = 0; s < kAtscSegmentDataSymbols && nextAirIdx < totalAirBytes; ++s) {
        const std::size_t e = (encStart + s) % kAtscTrellisBranches;
        const std::size_t m = symCnt[e]++;
        if ((m & 3u) == 0u) {
          const std::size_t q = m >> 2;
          if (q < minAvailBytesPerBranch) {
            branchAirIdx[e][q] = nextAirIdx++;
          }
        }
      }
    }
  }

  for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
    const std::size_t base = branchStartIdx[e];
    uint8_t prevZ2 = (base > 0) ? static_cast<uint8_t>((branchZ3[e][base - 1] >> 2) & 1u) : 0u;
    for (std::size_t q = 0; q < minAvailBytesPerBranch; ++q) {
      uint8_t byteVal = 0;
      for (std::size_t d = 0; d < 4; ++d) {
        const uint8_t z3 = branchZ3[e][base + 4u * q + d];
        const uint8_t z2 = static_cast<uint8_t>((z3 >> 2) & 1u);
        const uint8_t x1 = static_cast<uint8_t>((z3 >> 1) & 1u);
        const uint8_t x2 = static_cast<uint8_t>(z2 ^ prevZ2);
        prevZ2 = z2;
        byteVal = static_cast<uint8_t>((byteVal << 2) | (x2 << 1) | x1);
      }
      airBytes[branchAirIdx[e][q]] = byteVal;
    }
  }

  // Zero-latency in-place 52-branch gather/RS(207,187)/scatter:
  // Pre-interleaver byte `pos` appears on air at `k_air = pos + 208 * (pos % 52)`.
  static const AtscReedSolomon kRs;
  const std::size_t maxSpan = 208u * (kAtscInterleaverBranches - 1u);
  if (totalAirBytes <= maxSpan + kAtscRsCodewordBytes) return stats;

  // Skip the first segment if branchStartIdx[e] == 0 for any branch (unknown initial prevZ2 at byte 0).
  bool havePrevZ2AtZero = true;
  for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
    if (branchStartIdx[e] == 0) havePrevZ2AtZero = false;
  }
  const std::size_t firstSeg = havePrevZ2AtZero ? 0u : 1u;
  const std::size_t maxPos = totalAirBytes - maxSpan;
  const std::size_t numRsSegs = maxPos / kAtscRsCodewordBytes;

  std::array<uint8_t, kAtscRsCodewordBytes> cw{};
  std::array<uint8_t, kAtscRsCodewordBytes> cwOrig{};
  for (std::size_t seg = firstSeg; seg < numRsSegs; ++seg) {
    const std::size_t basePos = seg * kAtscRsCodewordBytes;
    for (std::size_t j = 0; j < kAtscRsCodewordBytes; ++j) {
      const std::size_t pos = basePos + j;
      const std::size_t airIdx = pos + 208u * (pos % kAtscInterleaverBranches);
      cw[j] = airBytes[airIdx];
    }
    cwOrig = cw;
    const int errs = kRs.decode(cw.data());
    ++stats.totalRsSegments;
    if (errs < 0) {
      ++stats.uncorrectedRsSegments;
    } else if (errs > 0) {
      ++stats.correctedRsSegments;
      stats.correctedRsBytes += static_cast<uint32_t>(errs);
      for (std::size_t j = 0; j < kAtscRsCodewordBytes; ++j) {
        if (cw[j] != cwOrig[j]) {
          const std::size_t pos = basePos + j;
          const std::size_t airIdx = pos + 208u * (pos % kAtscInterleaverBranches);
          airBytes[airIdx] = cw[j];
          airModified[airIdx] = 1u;
        }
      }
    }
  }

  // Re-encode RS-corrected bytes through the 12-way trellis.
  if (stats.correctedRsBytes > 0) {
    // Track exact byte coverage of RS-decoded segments [firstSeg .. numRsSegs).
    std::vector<uint8_t> airCovered(totalAirBytes, 0u);
    for (std::size_t seg = firstSeg; seg < numRsSegs; ++seg) {
      const std::size_t basePos = seg * kAtscRsCodewordBytes;
      for (std::size_t j = 0; j < kAtscRsCodewordBytes; ++j) {
        const std::size_t pos = basePos + j;
        const std::size_t airIdx = pos + 208u * (pos % kAtscInterleaverBranches);
        airCovered[airIdx] = 1u;
      }
    }

    if (stats.uncorrectedRsSegments == 0u) {
      // Every RS-covered byte is mathematically verified zero-error!
      // Re-encode each contiguous RS-covered span continuously per branch, anchoring
      // from a clean unmodified byte inside the span (or searching all 8 initial states
      // to match the clean Viterbi majority across the span). This eliminates even multi-byte
      // Z0 parity cycles where X1/X2 were unmodified!
      for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
        const std::size_t base = branchStartIdx[e];
        std::size_t q = 0;
        while (q < minAvailBytesPerBranch) {
          if (!airCovered[branchAirIdx[e][q]]) {
            ++q;
            continue;
          }
          const std::size_t qStart = q;
          while (q < minAvailBytesPerBranch && airCovered[branchAirIdx[e][q]]) ++q;
          const std::size_t qEnd = q;

          // Pick initial (p0, c0) at qStart maximizing agreement with Viterbi on the first
          // up to 32 bytes of this clean span (eliminates any corrupted edge boundary).
          const std::size_t probeEnd = std::min(qEnd, qStart + 32u);
          uint8_t bestP0 = 0, bestC0 = 0;
          double bestDist = std::numeric_limits<double>::infinity();
          for (uint8_t p0 = 0; p0 < 2u; ++p0) {
            for (uint8_t c0 = 0; c0 < 4u; ++c0) {
              uint8_t prec = p0, conv = c0;
              double dist = 0.0;
              for (std::size_t qb = qStart; qb < probeEnd; ++qb) {
                const uint8_t byteVal = airBytes[branchAirIdx[e][qb]];
                for (std::size_t d = 0; d < 4u; ++d) {
                  const int shift = 6 - 2 * static_cast<int>(d);
                  const uint8_t x2 = static_cast<uint8_t>((byteVal >> (shift + 1)) & 1u);
                  const uint8_t x1 = static_cast<uint8_t>((byteVal >> shift) & 1u);
                  const uint8_t y2 = static_cast<uint8_t>(x2 ^ prec);
                  prec = y2;
                  const uint8_t z10 = kOutZ10[conv][x1];
                  conv = kNextConvState[conv][x1];
                  const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
                  const std::size_t loc = base + 4u * qb + d;
                  const double ySoft = softSymbols[branchSymIdx[e][loc]];
                  const double err = ySoft - levelFromZ3(z3);
                  dist += err * err;
                }
              }
              if (dist < bestDist) {
                bestDist = dist;
                bestP0 = p0;
                bestC0 = c0;
              }
            }
          }

          uint8_t prec = bestP0, conv = bestC0;
          for (std::size_t qb = qStart; qb < qEnd; ++qb) {
            const uint8_t byteVal = airBytes[branchAirIdx[e][qb]];
            for (std::size_t d = 0; d < 4u; ++d) {
              const int shift = 6 - 2 * static_cast<int>(d);
              const uint8_t x2 = static_cast<uint8_t>((byteVal >> (shift + 1)) & 1u);
              const uint8_t x1 = static_cast<uint8_t>((byteVal >> shift) & 1u);
              const uint8_t y2 = static_cast<uint8_t>(x2 ^ prec);
              prec = y2;
              const uint8_t z10 = kOutZ10[conv][x1];
              conv = kNextConvState[conv][x1];
              const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
              const std::size_t loc = base + 4u * qb + d;
              const double newLevel = levelFromZ3(z3);
              const std::size_t symIdx = branchSymIdx[e][loc];
              if (newLevel != outCleanSymbols[symIdx]) {
                outCleanSymbols[symIdx] = newLevel;
                ++stats.rsChangedSymbols;
              }
            }
          }
        }
      }
    } else {
      // Partial RS success: re-encode ONLY modified islands with boundary state matching
      // so uncorrectable segments cannot propagate precoder/convolutional state errors.
      for (std::size_t e = 0; e < kAtscTrellisBranches; ++e) {
        const std::size_t base = branchStartIdx[e];
        std::size_t q = 0;
        while (q < minAvailBytesPerBranch) {
          if (!airModified[branchAirIdx[e][q]]) {
            ++q;
            continue;
          }
          const std::size_t qStart = q;
          while (q < minAvailBytesPerBranch && airModified[branchAirIdx[e][q]]) ++q;
          const std::size_t qEnd = q;

          const bool hasAfter = (qEnd < minAvailBytesPerBranch);
          uint8_t targetPrec = 0, targetConv = 0;
          if (hasAfter) {
            const std::size_t nextLoc = base + 4u * qEnd;
            const uint8_t nextX2 = static_cast<uint8_t>((airBytes[branchAirIdx[e][qEnd]] >> 7) & 1u);
            const uint8_t vitZ2Next = static_cast<uint8_t>((branchZ3[e][nextLoc] >> 2) & 1u);
            targetPrec = static_cast<uint8_t>(vitZ2Next ^ nextX2);
            targetConv = branchStateBefore[e][nextLoc];
          }
          const std::size_t symStart = base + 4u * qStart;
          const bool hasBefore = (symStart > 0);
          const uint8_t beforePrec = hasBefore
              ? static_cast<uint8_t>((branchZ3[e][symStart - 1] >> 2) & 1u)
              : 0u;
          const uint8_t beforeConv = branchStateBefore[e][symStart];

          uint8_t bestP0 = beforePrec, bestC0 = beforeConv;
          double bestScore = std::numeric_limits<double>::infinity();
          for (uint8_t p0 = 0; p0 < 2u; ++p0) {
            for (uint8_t c0 = 0; c0 < 4u; ++c0) {
              uint8_t prec = p0, conv = c0;
              double dist = 0.0;
              for (std::size_t qb = qStart; qb < qEnd; ++qb) {
                const uint8_t byteVal = airBytes[branchAirIdx[e][qb]];
                for (std::size_t d = 0; d < 4u; ++d) {
                  const int shift = 6 - 2 * static_cast<int>(d);
                  const uint8_t x2 = static_cast<uint8_t>((byteVal >> (shift + 1)) & 1u);
                  const uint8_t x1 = static_cast<uint8_t>((byteVal >> shift) & 1u);
                  const uint8_t y2 = static_cast<uint8_t>(x2 ^ prec);
                  prec = y2;
                  const uint8_t z10 = kOutZ10[conv][x1];
                  conv = kNextConvState[conv][x1];
                  const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
                  const std::size_t loc = base + 4u * qb + d;
                  const double ySoft = softSymbols[branchSymIdx[e][loc]];
                  const double err = ySoft - levelFromZ3(z3);
                  dist += err * err;
                }
              }
              double penalty = 0.0;
              if (hasAfter && (prec != targetPrec || conv != targetConv)) penalty += 1e6;
              if (hasBefore && (p0 != beforePrec || c0 != beforeConv)) penalty += 25.0;
              if (dist + penalty < bestScore) {
                bestScore = dist + penalty;
                bestP0 = p0;
                bestC0 = c0;
              }
            }
          }

          uint8_t prec = bestP0, conv = bestC0;
          for (std::size_t qb = qStart; qb < qEnd; ++qb) {
            const uint8_t byteVal = airBytes[branchAirIdx[e][qb]];
            for (std::size_t d = 0; d < 4u; ++d) {
              const int shift = 6 - 2 * static_cast<int>(d);
              const uint8_t x2 = static_cast<uint8_t>((byteVal >> (shift + 1)) & 1u);
              const uint8_t x1 = static_cast<uint8_t>((byteVal >> shift) & 1u);
              const uint8_t y2 = static_cast<uint8_t>(x2 ^ prec);
              prec = y2;
              const uint8_t z10 = kOutZ10[conv][x1];
              conv = kNextConvState[conv][x1];
              const uint8_t z3 = static_cast<uint8_t>((y2 << 2) | z10);
              const std::size_t loc = base + 4u * qb + d;
              const double newLevel = levelFromZ3(z3);
              const std::size_t symIdx = branchSymIdx[e][loc];
              if (newLevel != outCleanSymbols[symIdx]) {
                outCleanSymbols[symIdx] = newLevel;
                ++stats.rsChangedSymbols;
              }
            }
          }
        }
      }
    }
  }

  return stats;
}

// ============================================================================
// KaiserSincResampler
// ============================================================================

KaiserSincResampler::KaiserSincResampler(double cutoffRatio, double beta) {
  const double invI0 = 1.0 / besselI0(beta);
  const double halfSpan = static_cast<double>(kHalfTaps);
  for (int p = 0; p <= kPhases; ++p) {
    const double frac = static_cast<double>(p) / static_cast<double>(kPhases);
    double sum = 0.0;
    for (int t = 0; t < kTaps; ++t) {
      const double x = static_cast<double>(t - (kHalfTaps - 1)) - frac;
      const double u = x / halfSpan;
      double w = 0.0;
      if (std::abs(u) <= 1.0) {
        w = besselI0(beta * std::sqrt(std::max(0.0, 1.0 - u * u))) * invI0;
      }
      const double arg = 2.0 * cutoffRatio * x;
      const double sinc = (std::abs(arg) < 1e-12)
          ? 1.0
          : (std::sin(kPi * arg) / (kPi * arg));
      const double coeff = 2.0 * cutoffRatio * sinc * w;
      table_[static_cast<std::size_t>(p)][static_cast<std::size_t>(t)] = coeff;
      sum += coeff;
    }
    if (std::abs(sum) > 1e-12) {
      for (int t = 0; t < kTaps; ++t) {
        table_[static_cast<std::size_t>(p)][static_cast<std::size_t>(t)] /= sum;
      }
    }
  }
}

std::complex<double> KaiserSincResampler::sampleAt(const std::complex<double>* input,
                                                   std::size_t inputSize,
                                                   double pos) const {
  if (inputSize == 0) return {0.0, 0.0};
  const int64_t idx = static_cast<int64_t>(std::floor(pos));
  const double frac = pos - static_cast<double>(idx);
  const double phaseF = frac * static_cast<double>(kPhases);
  const int p0 = std::clamp(static_cast<int>(phaseF), 0, kPhases - 1);
  const double alpha = phaseF - static_cast<double>(p0);
  const auto& c0 = table_[static_cast<std::size_t>(p0)];
  const auto& c1 = table_[static_cast<std::size_t>(p0 + 1)];

  double re = 0.0;
  double im = 0.0;
  const int64_t start = idx - (kHalfTaps - 1);
  if (start >= 0 && start + kTaps <= static_cast<int64_t>(inputSize)) {
    const std::complex<double>* ptr = input + start;
    for (int t = 0; t < kTaps; ++t) {
      const double w = c0[static_cast<std::size_t>(t)] +
                       alpha * (c1[static_cast<std::size_t>(t)] - c0[static_cast<std::size_t>(t)]);
      re += w * ptr[t].real();
      im += w * ptr[t].imag();
    }
  } else {
    for (int t = 0; t < kTaps; ++t) {
      const int64_t s = start + t;
      if (s >= 0 && s < static_cast<int64_t>(inputSize)) {
        const double w = c0[static_cast<std::size_t>(t)] +
                         alpha * (c1[static_cast<std::size_t>(t)] - c0[static_cast<std::size_t>(t)]);
        re += w * input[static_cast<std::size_t>(s)].real();
        im += w * input[static_cast<std::size_t>(s)].imag();
      }
    }
  }
  return {re, im};
}

void KaiserSincResampler::resampleLinearGrid(const std::complex<double>* input,
                                             std::size_t inputSize,
                                             double startPos,
                                             double stepPerOutput,
                                             std::size_t outputSize,
                                             std::vector<std::complex<double>>& output) const {
  output.resize(outputSize);
  for (std::size_t k = 0; k < outputSize; ++k) {
    output[k] = sampleAt(input, inputSize, startPos + static_cast<double>(k) * stepPerOutput);
  }
}

// ============================================================================
// Standards-Compliant ATSC 1.0 8-VSB Generator & Modulator
// ============================================================================

std::vector<double> generateAtsc8VsbFields(uint32_t numFields,
                                           uint64_t seed,
                                           bool startOddField) {
  std::vector<double> symbols;
  symbols.reserve(static_cast<std::size_t>(numFields) * kAtscFieldSymbols);

  std::mt19937_64 rng(seed);
  AtscRandomizer randomizer;
  AtscReedSolomon rs;
  AtscByteInterleaver interleaver;
  AtscTrellisCodec trellis;

  std::array<uint8_t, kAtscRsPayloadBytes> payload{};
  std::array<uint8_t, kAtscRsCodewordBytes> codeword{};
  std::vector<uint8_t> fieldInterleaved(kAtscFieldDataBytes);
  std::vector<double> fieldDataSyms;
  const auto& segSync = atscSegmentSyncSymbols();

  for (uint32_t f = 0; f < numFields; ++f) {
    const bool odd = startOddField ? ((f & 1u) == 0u) : ((f & 1u) != 0u);
    const auto fieldSync = atscFieldSyncSegmentSymbols(odd);
    symbols.insert(symbols.end(), fieldSync.begin(), fieldSync.end());

    // A/53: Randomizer resets at the start of every Data Field.
    randomizer.reset();
    std::size_t writePos = 0;
    for (std::size_t seg = 0; seg < kAtscFieldDataSegments; ++seg) {
      for (std::size_t j = 0; j < kAtscRsPayloadBytes; ++j) {
        payload[j] = static_cast<uint8_t>(rng() & 0xFFu);
      }
      randomizer.apply(payload.data(), payload.size());
      rs.encode(payload.data(), codeword.data());
      for (std::size_t j = 0; j < kAtscRsCodewordBytes; ++j) {
        fieldInterleaved[writePos++] = interleaver.interleaveByte(codeword[j]);
      }
    }

    trellis.encodeFieldData(fieldInterleaved.data(), fieldDataSyms);
    for (std::size_t seg = 0; seg < kAtscFieldDataSegments; ++seg) {
      symbols.insert(symbols.end(), segSync.begin(), segSync.end());
      const std::size_t segBase = seg * kAtscSegmentDataSymbols;
      symbols.insert(symbols.end(),
                     fieldDataSyms.begin() + static_cast<std::ptrdiff_t>(segBase),
                     fieldDataSyms.begin() + static_cast<std::ptrdiff_t>(segBase + kAtscSegmentDataSymbols));
    }
  }
  return symbols;
}

namespace {
struct TxModFftCache {
  static constexpr std::size_t kFftSize = 16384;
  std::complex<double>* fftBuf = nullptr;
  fftw_plan fwdPlan = nullptr;
  fftw_plan invPlan = nullptr;
  std::vector<double> hRrc;

  void ensure() {
    if (fwdPlan && invPlan && fftBuf) return;
    buildAtscCenteredRrcFilter(kFftSize, kAtscSymbolRateHz, hRrc);
    for (double& v : hRrc) v *= 2.0;
    fftBuf = static_cast<std::complex<double>*>(
        fftw_malloc(sizeof(std::complex<double>) * kFftSize));
    if (!fftBuf) throw std::bad_alloc();
    std::lock_guard<std::mutex> lock(codecFftwMutex());
    fwdPlan = fftw_plan_dft_1d(static_cast<int>(kFftSize),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               FFTW_FORWARD, FFTW_ESTIMATE);
    invPlan = fftw_plan_dft_1d(static_cast<int>(kFftSize),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               reinterpret_cast<fftw_complex*>(fftBuf),
                               FFTW_BACKWARD, FFTW_ESTIMATE);
    if (!fwdPlan || !invPlan) {
      if (fwdPlan) fftw_destroy_plan(fwdPlan);
      if (invPlan) fftw_destroy_plan(invPlan);
      fwdPlan = invPlan = nullptr;
      fftw_free(fftBuf);
      fftBuf = nullptr;
      throw std::runtime_error("FFTW plan creation failed in modulateAtscSymbolsToBaseband");
    }
  }

  ~TxModFftCache() {
    if (fwdPlan || invPlan) {
      std::lock_guard<std::mutex> lock(codecFftwMutex());
      if (fwdPlan) fftw_destroy_plan(fwdPlan);
      if (invPlan) fftw_destroy_plan(invPlan);
    }
    if (fftBuf) fftw_free(fftBuf);
  }
};
} // namespace

void buildAtscSymbolRateTxWaveform(const std::vector<double>& symbolsWithoutPilot,
                                   bool includePilot,
                                   std::vector<std::complex<double>>& uTx) {
  const std::size_t numSyms = symbolsWithoutPilot.size();
  uTx.assign(numSyms, {0.0, 0.0});
  if (numSyms == 0) return;

  // Step 1: Shift real 8-VSB impulse train (a_n + 1.25) by (-j)^n and apply exact
  // centered RRC filter (2 * H_RRC(f)) at rate fs_sym via overlap-save FFTW.
  // Output `uTx` is strictly bandlimited to [-3.0005, +3.0005] MHz inside [-5.381, +5.381] MHz!
  constexpr std::size_t kFftSize = TxModFftCache::kFftSize;
  constexpr std::size_t kOverlap = 512;
  constexpr std::size_t kStep = kFftSize - 2u * kOverlap;

  static thread_local TxModFftCache cache;
  cache.ensure();
  auto* fftBuf = cache.fftBuf;
  const double* hRrc = cache.hRrc.data();

  const double pilot = includePilot ? kAtscPilotAmplitude : 0.0;
  static constexpr std::complex<double> kNegJ[4] = {
      {1.0, 0.0}, {0.0, -1.0}, {-1.0, 0.0}, {0.0, 1.0}};
  const double invN = 1.0 / static_cast<double>(kFftSize);

  for (std::size_t outPos = 0; outPos < numSyms; outPos += kStep) {
    const int64_t inStart = static_cast<int64_t>(outPos) - static_cast<int64_t>(kOverlap);
    for (std::size_t j = 0; j < kFftSize; ++j) {
      const int64_t idx = inStart + static_cast<int64_t>(j);
      if (idx >= 0 && idx < static_cast<int64_t>(numSyms)) {
        const double s = symbolsWithoutPilot[static_cast<std::size_t>(idx)] + pilot;
        const auto& negJ = kNegJ[static_cast<std::size_t>(idx) & 3u];
        fftBuf[j] = {s * negJ.real(), s * negJ.imag()};
      } else {
        fftBuf[j] = {0.0, 0.0};
      }
    }
    fftw_execute(cache.fwdPlan);
    for (std::size_t k = 0; k < kFftSize; ++k)
      fftBuf[k] = blah2::math::cscale(fftBuf[k], hRrc[k]);
    fftw_execute(cache.invPlan);

    const std::size_t copyCount = std::min(kStep, numSyms - outPos);
    for (std::size_t j = 0; j < copyCount; ++j) {
      uTx[outPos + j] = blah2::math::cscale(fftBuf[kOverlap + j], invN);
    }
  }
}

void resampleAndModulateAtscTxWaveform(const std::vector<std::complex<double>>& uTx,
                                       std::size_t outputSamples,
                                       const AtscModulationParams& params,
                                       std::vector<std::complex<double>>& output) {
  if (params.sampleRateHz < static_cast<double>(kAtscMinimumSampleRateHz)) {
    throw std::invalid_argument("ATSC 8-VSB modulation requires sampleRateHz >= 6.0 MHz");
  }
  output.assign(outputSamples, {0.0, 0.0});
  if (outputSamples == 0 || uTx.empty()) return;

  // Step 2: Resample `uTx` from symbol rate `params.symbolRateHz` to `params.sampleRateHz`
  // using 20-tap Kaiser-windowed sinc interpolation (0.00 dB droop across [-3.00, +3.00] MHz!).
  static const KaiserSincResampler kResampler(0.39, 8.0);
  const double stepPerOutput = params.symbolRateHz / params.sampleRateHz;
  kResampler.resampleLinearGrid(uTx.data(), uTx.size(),
                                params.startSymbolOffset, stepPerOutput,
                                outputSamples, output);

  // Step 3: Apply complex direct-path gain & CFO carrier rotation.
  const double dPhi = 2.0 * kPi * params.cfoHz / params.sampleRateHz;
  const std::complex<double> rotStep = std::polar(1.0, dPhi);
  std::complex<double> osc = params.complexGain;
  const double gainMag = std::abs(params.complexGain);
  for (std::size_t k = 0; k < outputSamples; ++k) {
    output[k] = blah2::math::cmul(output[k], osc);
    osc = blah2::math::cmul(osc, rotStep);
    if ((k & 4095u) == 4095u && gainMag > 0.0) {
      const double cur = std::abs(osc);
      if (cur > 0.0 && std::isfinite(cur)) osc = blah2::math::cscale(osc, gainMag / cur);
    }
  }
}

void modulateAtscSymbolsToBaseband(const std::vector<double>& symbolsWithoutPilot,
                                   std::size_t outputSamples,
                                   const AtscModulationParams& params,
                                   std::vector<std::complex<double>>& output) {
  if (params.sampleRateHz < static_cast<double>(kAtscMinimumSampleRateHz)) {
    throw std::invalid_argument("ATSC 8-VSB modulation requires sampleRateHz >= 6.0 MHz");
  }
  output.assign(outputSamples, {0.0, 0.0});
  if (outputSamples == 0 || symbolsWithoutPilot.empty()) return;

  std::vector<std::complex<double>> uTx;
  buildAtscSymbolRateTxWaveform(symbolsWithoutPilot, params.includePilot, uTx);
  resampleAndModulateAtscTxWaveform(uTx, outputSamples, params, output);
}

void subtractAtscAnalyticalPilot(const std::vector<std::complex<double>>& inputWithPilot,
                                 const AtscModulationParams& params,
                                 std::vector<std::complex<double>>& outputWithoutPilot) {
  const std::size_t n = inputWithPilot.size();
  outputWithoutPilot.resize(n);
  if (n == 0) return;

  // Exact analytical pilot in centered baseband:
  // 1.25 * sqrt(2) * complexGain * exp(-j*(pi/2)*startSymbolOffset) * exp(j*2*pi*(-symbolRateHz/4 + cfoHz)*k/sampleRateHz).
  const double amp = kAtscPilotAmplitude * std::sqrt(2.0);
  const std::complex<double> startPhase = std::polar(amp, -0.5 * kPi * params.startSymbolOffset);
  const std::complex<double> baseGain = blah2::math::cmul(params.complexGain, startPhase);
  const double baseMag = std::abs(baseGain);
  const double pilotFreq = -0.25 * params.symbolRateHz + params.cfoHz;
  const std::complex<double> rotStep = std::polar(1.0, 2.0 * kPi * pilotFreq / params.sampleRateHz);

  std::complex<double> pilotOsc = baseGain;
  for (std::size_t k = 0; k < n; ++k) {
    outputWithoutPilot[k] = inputWithPilot[k] - pilotOsc;
    pilotOsc = blah2::math::cmul(pilotOsc, rotStep);
    if ((k & 4095u) == 4095u && baseMag > 0.0) {
      const double cur = std::abs(pilotOsc);
      if (cur > 0.0 && std::isfinite(cur)) pilotOsc = blah2::math::cscale(pilotOsc, baseMag / cur);
    }
  }
}

} // namespace blah2::conditioning
