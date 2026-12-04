#pragma once
#include <complex>
#include <cstdint>
#include <cstring>
#include <limits>

namespace blah2::integration::projection_normal_domain {
// Ordered IEEE binary64 add/multiply only. Four input factors maximum, with
// at most 16 filter taps and 8 channels. Accept signed zero or normal absolute
// exponent [-192,192]. Every input is an integer multiple of 2^-244, so every
// nonzero ordered intermediate is a multiple of at least 2^-976. Rounding
// preserves that grid. Absolute magnitudes are below 2^784 even after all
// complex additions. No operation can underflow or overflow in this domain.
inline bool component(double x) noexcept {
  static_assert(sizeof(x)==sizeof(uint64_t)&&std::numeric_limits<double>::is_iec559);
  uint64_t bits;
  std::memcpy(&bits,&x,sizeof(bits));
  bits&=UINT64_C(0x7fffffffffffffff);
  const uint64_t exponent=bits>>52;
  return bits==0 || (exponent>=1023-192 && exponent<=1023+192);
}
inline bool value(std::complex<double> z) noexcept {
  return component(z.real()) && component(z.imag());
}
// The caller validates the canonical request first and proves that all
// source bytes are present. A cache acknowledgement alone is insufficient.
template<class Request>
bool certified(const Request& r) {
  if (r.sourceSliceCount > r.sourceSlices.size() || r.sourceSliceCount >= 32 || !r.channels || r.channels > 8)
    return false;
  const uint32_t allSlices = (uint32_t{1} << r.sourceSliceCount) - 1;
  if (r.sourcePayloadMask != allSlices) return false;
  for(const auto& z:r.sourceValues())if(!value(z))return false;
  for(const auto& z:r.weightValues())if(!value(z))return false;
  for(const auto& p:r.profileValues()){
    if(p.taps!=0 && p.taps!=16)return false;
    for(uint32_t i=0;i<p.taps;++i)if(!value(p.coefficients[i]))return false;
  }
  for(const auto& p:r.pointValues())if(!value(p.phase))return false;
  return true;
}
}
