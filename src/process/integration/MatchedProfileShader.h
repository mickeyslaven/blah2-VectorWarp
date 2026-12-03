#pragma once
#include <string>
#include "../../../core/FloatFloatShader.h"
namespace blah2::integration::matched_cfar {
inline constexpr char widenBinary32Shader[] = R"glsl(
uvec2 widenBits(uint bits) { return f64_bits_from_f32_bits(bits); }
)glsl";
inline const std::string profileShader = std::string(widenBinary32Shader) + R"glsl(
vec4 nativeSampleFF(uint i) {
  if(op.fp32!=0u) return vec4(ff_from_f32(uintBitsToFloat(rawWords[2u*i])),ff_from_f32(uintBitsToFloat(rawWords[2u*i+1u])));
  return vec4(ff_from_f64_bits(uvec2(rawWords[4u*i],rawWords[4u*i+1u])),
              ff_from_f64_bits(uvec2(rawWords[4u*i+2u],rawWords[4u*i+3u])));
}
vec4 poolFF(uint i) { return vec4(ff_from_f64_bits(pool[i].xy),ff_from_f64_bits(pool[i].zw)); }
vec4 matchedRangeSpatialFF(Profile p,uint localColumn) {
  vec4 spatial=vec4(0.0);
  for(uint ch=0u;ch<p.spatial.w;++ch) {
    uint source=p.span.x+ch*p.span.y+localColumn;
    vec4 ranged=vec4(0.0);
    for(uint t=0u;t<max(1u,p.span.z);++t) {
      vec4 raw=nativeSampleFF(source+t);
      if(p.spatial.z!=0xffffffffu) raw=cff_mul(raw,poolFF(p.spatial.z));
      if(p.span.z==0u) ranged=raw; else ranged=cff_add(ranged,cff_mul(raw,poolFF(p.span.w+t)));
    }
    if(p.spatial.x==0xffffffffu) spatial=ranged; else spatial=cff_add(spatial,cff_mul(poolFF(p.spatial.x+ch),ranged));
  }
  return spatial;
}
vec2 nativeSample32(uint i) {
  return vec2(uintBitsToFloat(rawWords[2u*i]),uintBitsToFloat(rawWords[2u*i+1u]));
}
vec2 prod32(vec2 a,vec2 b) {
  return vec2(a.x*b.x-a.y*b.y, a.x*b.y+a.y*b.x);
}
vec2 matchedRangeSpatial32(Profile p,uint localColumn) {
  vec2 spatial=vec2(0.0);
  uint tapsN=p.span.z;
  for(uint ch=0u;ch<p.spatial.w;++ch) {
    uint source=p.span.x+ch*p.span.y+localColumn;
    vec2 ranged=vec2(0.0);
    if(tapsN==0u) {
      ranged=nativeSample32(source);
    } else {
      for(uint t=0u;t<tapsN;++t) ranged+=prod32(nativeSample32(source+t),pool32[p.span.w+t]);
    }
    if(p.spatial.x==0xffffffffu) spatial=ranged; else spatial+=prod32(pool32[p.spatial.x+ch],ranged);
  }
  if(p.spatial.z!=0xffffffffu) spatial=prod32(spatial,pool32[p.spatial.z]);
  return spatial;
}
)glsl";
inline constexpr char logMagnitudeShader[] = R"glsl(
vec2 snrAtFF(vec4 z,vec2 noise) {
  vec2 ax=ff_abs(z.xy), ay=ff_abs(z.zw);
  vec2 hi=ff_max(ax,ay), lo=ff_min(ax,ay);
  if(hi.x==0.0) return vec2(-uintBitsToFloat(0x7f800000u),0.0);
  vec2 q=ff_div(lo,hi);
  vec2 mag=ff_mul(hi,ff_sqrt(ff_add(vec2(1.0,0.0),ff_mul(q,q))));
  return ff_sub(ff_mul_f32(ff_log10(mag),10.0),noise);
}
)glsl";
} // namespace blah2::integration::matched_cfar
