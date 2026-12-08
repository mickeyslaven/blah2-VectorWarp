#pragma once

#include <complex>

namespace blah2::math {

// Inline finite complex arithmetic avoids C99 Annex G runtime library calls
// (___muldc3) emitted by std::complex<double>::operator* under -ffp-contract=off,
// enabling full auto-vectorization while remaining bit-exact for finite inputs.
inline std::complex<double> cmul(const std::complex<double>& a,
                                 const std::complex<double>& b) noexcept {
  return {a.real() * b.real() - a.imag() * b.imag(),
          a.real() * b.imag() + a.imag() * b.real()};
}

// Computes a * conj(b).
inline std::complex<double> cmul_conj(const std::complex<double>& a,
                                      const std::complex<double>& b) noexcept {
  return {a.real() * b.real() + a.imag() * b.imag(),
          a.imag() * b.real() - a.real() * b.imag()};
}

// Computes conj(a) * b.
inline std::complex<double> conj_cmul(const std::complex<double>& a,
                                      const std::complex<double>& b) noexcept {
  return {a.real() * b.real() + a.imag() * b.imag(),
          a.real() * b.imag() - a.imag() * b.real()};
}

inline std::complex<double> cscale(const std::complex<double>& a,
                                   double s) noexcept {
  return {a.real() * s, a.imag() * s};
}

}  // namespace blah2::math
