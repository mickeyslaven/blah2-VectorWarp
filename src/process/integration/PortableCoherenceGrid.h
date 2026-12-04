#pragma once
#include <algorithm>
#include <array>
#include <cfenv>
#include <limits>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace radar_reduction_numeric {
inline constexpr uint32_t pastFinite=0x7f800000u;
inline float nativeFloat(uint32_t word) {
  float x;std::memcpy(&x,&word,sizeof(x));return x;
}
template<class P>uint32_t firstAdmitted(P predicate) {
  uint32_t low=0, high=pastFinite;
  while(low<high) {
    const uint32_t mid=low+(high-low)/2;
    if(predicate(double(nativeFloat(mid))))high=mid;else low=mid+1;
  }
  return low;
}
// Every finite nonnegative binary32 operand has an exact binary64 image.
// Encode the original fp64 predicates on that discrete ordered domain. Equal
// bounds explicitly encode empty ranges (e.g. the +1e-9 guard above unity).
struct GuardGrid {uint32_t minLo,minPast,upperLo,upperPast,firstValid,pastValid;};
inline GuardGrid guardGrid(double minimum,uint32_t depth) {
  static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559);
  if(std::fegetround()!=FE_TONEAREST)throw std::invalid_argument("coherence grid requires round to nearest");
#if defined(__FAST_MATH__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__)
  throw std::invalid_argument("coherence grid requires IEEE comparisons");
#endif
#if defined(__SSE__)
  if(_mm_getcsr()&0xe040u)throw std::invalid_argument("coherence grid requires nearest and gradual underflow");
#endif
  if(!std::isfinite(minimum)||minimum<0||minimum>1||!(depth==2||depth==4||depth==8))
    throw std::invalid_argument("invalid physical coherence policy");
  constexpr double upper=1.0+1e-9;
  const auto envelope=[&](double t) {
    const auto close=[&](double x){return std::abs(x-t)<=1.1368683772161603e-13*double(depth)*std::max(1.0,std::max(x,t));};
    return std::array<uint32_t,2>{firstAdmitted([&](double x){return x>=t||close(x);}),
                                  firstAdmitted([&](double x){return x>t&&!close(x);})};
  };
  const auto low=envelope(minimum),high=envelope(upper);
  return {low[0],low[1],high[0],high[1],firstAdmitted([&](double x){return x>=minimum;}),
          firstAdmitted([&](double x){return x>upper;})};
}
}
