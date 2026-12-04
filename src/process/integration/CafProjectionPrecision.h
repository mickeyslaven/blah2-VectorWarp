#pragma once
#include "process/integration/CoherentReduction.h"
#include <array>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>
#if defined(__SSE2__) && (defined(__i386__) || defined(__x86_64__))
#include <xmmintrin.h>
#endif
namespace blah2::integration::caf_ring_trial::precision {
enum class Mode : unsigned { native64, native32, pair32 };
inline Mode requested(){
    const char* v=std::getenv("VECTORWARP_CAF_RING_PRECISION");
    if(!v || !*v || !std::strcmp(v,"native64"))return Mode::native64;
    if(!std::strcmp(v,"native32"))return Mode::native32;
    if(!std::strcmp(v,"pair32"))return Mode::pair32;
    throw std::invalid_argument("Unrecognized projection precision policy");
}
inline const char* name(Mode m){return m==Mode::native32?"native32":(m==Mode::pair32?"pair32":"native64");}
inline bool hostNearest() {
#if defined(__FAST_MATH__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__)
    return false;
#else
    if(std::fegetround()!=FE_TONEAREST)return false;
#if defined(__SSE2__) && (defined(__i386__) || defined(__x86_64__))
    const unsigned control=_mm_getcsr();
    if((control & 0xe040u)!=0u || (control & 0x1f80u)!=0x1f80u)return false;
#endif
    return true;
#endif
}
inline void scalar(uint32_t* words,Mode mode){
    static_assert(sizeof(float)==4 && sizeof(double)==8 && std::numeric_limits<float>::is_iec559 &&
                  std::numeric_limits<double>::is_iec559);
    double x;std::memcpy(&x,words,8);
    if(!std::isfinite(x) || std::abs(x)>std::numeric_limits<float>::max() ||
       (x!=0 && std::abs(x)<std::numeric_limits<float>::min()))
        throw std::domain_error("Projection value outside finite normal FP32 metadata range");
    const float high=static_cast<float>(x);
    const float low=mode==Mode::pair32?static_cast<float>(x-static_cast<double>(high)):0.0f;
    if(mode==Mode::pair32 && low!=0 && !std::isnormal(low))
        throw std::domain_error("Projection coefficient low word would be subnormal");
    std::memcpy(words,&high,4);std::memcpy(words+1,&low,4);
}
inline void encode(uint32_t* meta,const std::vector<CoherentReduction::ProjectionProfile>& profiles,
                   void* weights,size_t weightCount,Mode mode) {
    if(mode==Mode::native64)return;
    if(!hostNearest())throw std::domain_error("FP32 metadata requires supported nearest-rounding host environment");
    for(size_t i=0;i<profiles.size();++i){
        auto* profile=meta+i*72;
        scalar(profile+4,mode);scalar(profile+6,mode);
        if(profiles[i].taps)for(unsigned tap=0;tap<16;++tap){
            scalar(profile+8+tap*4,mode);scalar(profile+10+tap*4,mode);
        }
    }
    auto* bytes=static_cast<unsigned char*>(weights);
    for(size_t i=0;i<weightCount*2;++i){
        uint32_t words[2];std::memcpy(words,bytes+i*8,8);scalar(words,mode);std::memcpy(bytes+i*8,words,8);
    }
}
}
