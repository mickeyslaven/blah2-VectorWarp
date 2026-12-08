#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <stdexcept>

namespace blah2::integration::caf_ring_trial::wide_history {
enum class Layout { native, transposed32, planar64 };
inline Layout requestedLayout() {
  const char* s=std::getenv("VECTORWARP_CAF_RING_HISTORY_LAYOUT");
  if(s && !std::strcmp(s,"transposed32"))return Layout::transposed32;
  if(s && !std::strcmp(s,"planar64"))return Layout::planar64;
  return Layout::native;
}
inline const char* name(Layout mode) {
  if(mode==Layout::transposed32)return "transposed32";
  if(mode==Layout::planar64)return "planar64";
  return "native";
}
inline bool validRetainedBytes(uint64_t actual,uint64_t nativeBytes) {
  return actual==nativeBytes || (requestedLayout()==Layout::planar64 && actual==2*nativeBytes);
}
struct Push {uint32_t rows,columns,channels,slot;};
static_assert(sizeof(Push)==16);
inline uint64_t planeIndex(uint32_t slot,uint32_t row,uint32_t channel,uint32_t col,
                           uint32_t rows,uint32_t channels,uint32_t columns) {
  return ((uint64_t(slot)*rows+row)*channels+channel)*columns+col;
}
// This CPU witness operates on the original IEEE words. A signaling NaN's
// payload and sign are preserved without making a host floating operation.
inline uint64_t extended(uint32_t word) {
  const uint32_t power=(word>>23)&255u, mantissa=word&0x7fffffu;
  const uint64_t sign=uint64_t(word>>31)<<63;
  if(power==255)return sign|(UINT64_C(2047)<<52)|(uint64_t(mantissa)<<29);
  if(power)return sign|(uint64_t(power+896)<<52)|(uint64_t(mantissa)<<29);
  if(!mantissa)return sign;
  unsigned leading=0;
  for(uint32_t m=mantissa;m>1;m>>=1)++leading;
  return sign|(uint64_t(leading+874)<<52)|
         (uint64_t(mantissa-(1u<<leading))<<(52-leading));
}
inline constexpr char shaderText[]=R"glsl(
#version 450
layout(local_size_x=128) in;
layout(std430,binding=0) readonly buffer Input {uvec2 nativePair[];};
layout(std430,binding=1) writeonly buffer Real {uvec2 realBits[];};
#ifdef EXPAND_WORDS
layout(std430,binding=2) writeonly buffer Imaginary {uvec2 imaginaryBits[];};
#endif
layout(push_constant) uniform Parameters {uint rows;uint columns;uint channels;uint slot;} p;
shared uvec2 transposed[16][17];
uvec2 extendWord(uint word) {
  uint sn=word&0x80000000u, e=(word>>23u)&255u, m=word&0x7fffffu;
  if(e==0u && m==0u)return uvec2(0u,sn);
  uint low=0u, high=0u, power=0u;
  if(e==0u){
    uint top=uint(findMSB(m)), bits=52u-top;
    uint rest=m-(1u<<top);
    if(bits>=32u)high=rest<<(bits-32u);
    else {low=rest<<bits;high=rest>>(32u-bits);}
    power=top+874u;
  }else{power=e==255u?2047u:e+896u;low=m<<29u;high=m>>3u;}
  return uvec2(low,sn|(power<<20u)|high);
}
void main() {
  uint colBlocks=(p.columns+15u)>>4u,rowBlocks=(p.rows+15u)>>4u;
  uint group=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x,lane=gl_LocalInvocationID.x;
  uint blockCol=(group%colBlocks)<<4u;
  uint rem=group/colBlocks;
  uint blockRow=(rem%rowBlocks)<<4u;
  uint channel=rem/rowBlocks;
  uint x=lane&15u,y=lane>>4u;
  for(uint dy=0u;dy<16u;dy+=8u){
    uint nativeRow=blockRow+x,col=blockCol+y+dy;
    if(nativeRow<p.rows && col<p.columns)
      transposed[y+dy][x]=nativePair[(channel*p.columns+col)*p.rows+nativeRow];
  }
  memoryBarrierShared();
  barrier();
  uint rowShift=p.rows-(p.rows/2u+1u);
  for(uint dy=0u;dy<16u;dy+=8u){
    uint nativeRow=blockRow+y+dy,col=blockCol+x;
    if(nativeRow<p.rows && col<p.columns){
      // Invert the centered FFT row mapping used by original nativeIndex.
      uint rSum=nativeRow+rowShift;
      uint row=rSum>=p.rows?rSum-p.rows:rSum;
      uint dst=((p.slot*p.rows+row)*p.channels+channel)*p.columns+col;
      uvec2 raw=transposed[x][y+dy];
      #ifdef EXPAND_WORDS
      realBits[dst]=extendWord(raw.x); imaginaryBits[dst]=extendWord(raw.y);
#else
      realBits[dst]=raw;
#endif
    }
  }
}
)glsl";
inline std::string shader(Layout mode) {
  std::string text(shaderText);
  if(mode==Layout::planar64)text.insert(text.find("#version 450")+12,"\n#define EXPAND_WORDS");
  return text;
}
}
