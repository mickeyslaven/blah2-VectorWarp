#pragma once
#include "process/integration/CafRealFir.h"
#include "process/integration/CoherentReductionShader.h"
#include "process/integration/CafWideHistory.h"
#include "process/integration/CafProjectionPrecision.h"
#include "process/integration/CafPrecisionShader.h"
#include "process/integration/PrecisionWitness.h"
#include <stdexcept>
#include <string>

namespace blah2::integration::caf_ring_trial {
// Keep the validated arithmetic and six-word output exactly as the dense shader.
// Only storage fetch and the per-column native stride differ in this qualification.
inline std::string shader(bool packedMetadata=false,bool planar64=false) {
  auto src=coherent_gpu::projectionKernelSource(true,packedMetadata);
  auto replace=[&](const std::string& from,const std::string& to){
    const auto at=src.find(from);
    if(at==std::string::npos || src.find(from,at+from.size())!=std::string::npos)
      throw std::logic_error("Canonical projection shader changed");
    src.replace(at,from.size(),to);
  };
  if(planar64)
    replace("layout(binding=2) writeonly",
      "layout(binding=3) readonly buffer RealHistory {uvec2 realWords[];};\n"
      "layout(binding=4) readonly buffer ImagHistory {uvec2 imagWords[];};\nlayout(binding=2) writeonly");
  else replace("layout(binding=2) writeonly", "layout(binding=3) readonly buffer NativeHistory { uvec2 nativeSamples[]; };\nlayout(binding=2) writeonly");
  replace("uint pointBase; uint weightBase;", "uint pointBase; uint weightBase; uint nativeRows;");
  if(planar64)replace("void main() {",R"glsl(
dvec2 nativeSample(uint address) {
  return dvec2(packDouble2x32(realWords[address]),packDouble2x32(imagWords[address]));
}
void main() {)glsl");
  else replace("void main() {",R"glsl(
// Construct binary64 exactly from the stored IEEE binary32 word with integer
// operations. No float32 subnormal arithmetic or float64 shader integer type.
double widenNative(uint x) {
  uint sn=x&0x80000000u, e=(x>>23u)&255u, m=x&0x7fffffu;
  if (e==0u && m==0u) return packDouble2x32(uvec2(0u,sn));
  uint lo=0u, hi=0u, exponent=0u;
  if(e==0u) {
    uint k=uint(findMSB(m)), shift=52u-k;
    uint rem=m-(1u<<k);
    if(shift>=32u) hi=rem<<(shift-32u);
    else {lo=rem<<shift;hi=rem>>(32u-shift);}
    exponent=k+874u;
  } else { exponent=e==255u?2047u:e+896u; lo=m<<29u;hi=m>>3u;}
  return packDouble2x32(uvec2(lo,sn|(exponent<<20u)|hi));
}
dvec2 nativeSample(uint address) {
  uvec2 raw=nativeSamples[address];return dvec2(widenNative(raw.x),widenNative(raw.y));
}
void main() {)glsl");
  replace("samples[base+channel*stride+uint(column)]", "nativeSample(base+channel*stride+uint(column)*p.nativeRows)");
  replace("samples[base+channel*stride+uint(column+first+int(tap))]", "nativeSample(base+channel*stride+uint(column+first+int(tap))*p.nativeRows)");
  return src;
}
}
