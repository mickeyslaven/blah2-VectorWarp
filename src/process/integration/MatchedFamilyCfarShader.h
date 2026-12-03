#pragma once
#include "MatchedProfileShader.h"
#include <string>
namespace blah2::integration::matched_cfar {
inline const std::string shader = std::string(R"glsl(#version 450
layout(local_size_x=64) in;
struct Family { uvec4 shape; uvec4 coeff; uvec4 address; uvec4 bands[3]; uvec4 identity; uvec4 lineage; };
struct Profile { uvec4 span; uvec4 spatial; };
struct Phase { uvec4 crossValue[5]; uvec2 power,sum,threshold,ratio; uint count,evaluated,accepted,error;
  uvec2 delay,doppler,snr; uint retained,padding; };
layout(std430,binding=0) readonly buffer Families { Family families[]; };
layout(std430,binding=1) readonly buffer Profiles { Profile profiles[]; };
layout(std430,binding=2) readonly buffer Pool { uvec4 pool[]; };
layout(std430,binding=3) buffer Projected { uint pointWords[]; };
layout(std430,binding=4) writeonly buffer Results { Phase records[]; };
layout(std430,binding=5) readonly buffer NativeSources { uint rawWords[]; };
layout(std430,binding=6) readonly buffer ProducerStamp { uint produced[]; };
layout(std430,binding=7) readonly buffer FrameStamp { uint expected[]; };
layout(std430,binding=8) readonly buffer Chunk {uint familyCount,chunkError,phaseCount,reserved;};
layout(std430,binding=9) readonly buffer Pool32 { vec2 pool32[]; };
layout(push_constant) uniform Dispatch { uint stage,fp32; } op;
)glsl") + float_float::glsl + profileShader + R"glsl(
vec4 readPointFF(uint i) {
  return vec4(ff_from_f64_bits(uvec2(pointWords[4u*i],pointWords[4u*i+1u])),
              ff_from_f64_bits(uvec2(pointWords[4u*i+2u],pointWords[4u*i+3u])));
}
void writePointFF(uint i,vec4 z) {
  uvec2 x=f64_bits_from_ff(z.xy), y=f64_bits_from_ff(z.zw);
  pointWords[4u*i]=x.x; pointWords[4u*i+1u]=x.y; pointWords[4u*i+2u]=y.x; pointWords[4u*i+3u]=y.y;
}
vec2 readPoint32(uint i) {
  return vec2(uintBitsToFloat(pointWords[2u*i]),uintBitsToFloat(pointWords[2u*i+1u]));
}
void writePoint32(uint i,vec2 z) {
  pointWords[2u*i]=floatBitsToUint(z.x); pointWords[2u*i+1u]=floatBitsToUint(z.y);
}
void project(Family f,uint point) {
  uint width=f.shape.z,depth=f.shape.x;
  if(point>=width+2u) return;
  uint band=point<width?0u:point-width+1u, local=point<width?point:0u;
  uvec4 b=f.bands[band]; bool valid=local>=b.x && local<b.y;
  if(op.fp32==2u) {
    vec2 values32[8]; float scale32=0.0; bool bad=false;
    if(valid) for(uint age=0u;age<depth;++age) {
      Profile p=profiles[b.z+age]; vec2 spatial32=matchedRangeSpatial32(p,local-b.x);
      values32[age]=prod32(spatial32,pool32[p.spatial.y]);
      if(any(isnan(values32[age])) || any(isinf(values32[age]))) bad=true;
      else scale32=max(scale32,max(abs(values32[age].x),abs(values32[age].y)));
    }
    if(!bad && scale32>0.0) {
      float invScale=1.0/scale32;
      for(uint age=0u;age<depth;++age) values32[age]*=invScale;
    }
    float outScale=scale32/pool32[f.coeff.z].x;
    for(uint phase=0u;phase<f.shape.y;++phase) {
      uint dst=f.address.x+phase*(width+2u)+point;
      if(bad) {
        writePoint32(dst,vec2(uintBitsToFloat(0x7fc00000u)));
      } else if(scale32>0.0) {
        vec2 sum32=vec2(0.0);
        for(uint age=0u;age<depth;++age) sum32+=prod32(values32[age],pool32[f.coeff.y+phase*depth+age]);
        writePoint32(dst,sum32*outScale);
      } else {
        writePoint32(dst,vec2(0.0));
      }
    }
    return;
  }
  vec4 values[8]; vec2 scale=vec2(0.0); bool bad=false;
  if(valid) for(uint age=0u;age<depth;++age) {
    Profile p=profiles[b.z+age]; vec4 spatial=matchedRangeSpatialFF(p,local-b.x);
    values[age]=cff_mul(spatial,poolFF(p.spatial.y));
    if(!cff_finite(values[age])) bad=true;
    else scale=ff_max(scale,ff_max(ff_abs(values[age].xy),ff_abs(values[age].zw)));
  }
  if(!bad && scale.x>0.0) for(uint age=0u;age<depth;++age) values[age]=cff_div_real(values[age],scale);
  vec2 rootFF=ff_from_f64_bits(pool[f.coeff.z].xy);
  for(uint phase=0u;phase<f.shape.y;++phase) {
    uint dst=f.address.x+phase*(width+2u)+point;
    if(bad) {
      vec4 nanV=vec4(uintBitsToFloat(0x7fc00000u),0.0,uintBitsToFloat(0x7fc00000u),0.0);
      writePointFF(dst,nanV);
    } else if(scale.x>0.0) {
      vec4 sum=vec4(0.0);
      for(uint age=0u;age<depth;++age) sum=cff_add(sum,cff_mul(values[age],poolFF(f.coeff.y+phase*depth+age)));
      vec4 amp=cff_mul_real(cff_div_real(sum,rootFF),scale);
      writePointFF(dst,amp);
    } else {
      writePointFF(dst,vec4(0.0));
    }
  }
}
)glsl" + logMagnitudeShader + R"glsl(
bool knownEqualMagnitudeFF(vec4 a,vec4 b) {
  vec2 ax=ff_abs(a.xy), ay=ff_abs(a.zw), bx=ff_abs(b.xy), by=ff_abs(b.zw);
  return (ax==bx && ay==by) || (ax==by && ay==bx);
}
bool refineFF(vec4 left,vec4 cut,vec4 right,vec2 mid,vec2 noise,vec2 step,inout vec2 coordinate,
    inout vec2 snr,inout uint repair) {
  vec2 lo=snrAtFF(left,noise), hi=snrAtFF(right,noise);
  if(!ff_finite(lo) || !ff_finite(hi)) return true;
  vec2 maxAbs=ff_max(ff_abs(lo),ff_max(ff_abs(mid),ff_abs(hi)));
  vec2 tolerance=ff_mul_f32(ff_add(vec2(1.0,0.0),ff_add(ff_abs(noise),maxAbs)),128.0*2.220446e-16);
  bool eqLo=knownEqualMagnitudeFF(left,cut), eqHi=knownEqualMagnitudeFF(right,cut);
  if(eqLo && eqHi) return true;
  if((!eqLo && ff_le(ff_abs(ff_sub(mid,lo)),tolerance)) || (!eqHi && ff_le(ff_abs(ff_sub(mid,hi)),tolerance))) repair=1u;
  if(ff_lt(mid,lo) || ff_lt(mid,hi)) return false;
  vec2 denominator=ff_mul_f32(ff_add(ff_sub(lo,ff_mul_f32(mid,2.0)),hi),2.0);
  if(ff_le(ff_abs(ff_sub(ff_abs(denominator),vec2(1e-12,0.0))),ff_mul_f32(tolerance,8.0))) repair=1u;
  if(!ff_finite(denominator) || ff_lt(ff_abs(denominator),vec2(1e-12,0.0))) return true;
  vec2 diffLH=ff_sub(lo,hi);
  vec2 offset=ff_div(diffLH,denominator);
  vec2 peak=ff_sub(mid,ff_mul_f32(ff_mul(diffLH,offset),0.25));
  if(ff_finite(offset) && ff_le(ff_abs(offset),vec2(1.0,0.0)) && ff_finite(peak)) {
    coordinate=ff_add(coordinate,ff_mul(step,offset)); snr=ff_max(snr,peak);
  }
  return true;
}
float snrAt32(vec2 z,float noise) {
  float m=length(z);
  if(m==0.0) return -uintBitsToFloat(0x7f800000u);
  return 10.0*0.3010299956639812*log2(m)-noise;
}
bool refine32(vec2 left,vec2 cut,vec2 right,float mid,float noise,float step,inout vec2 coordinate,inout vec2 snr) {
  float lo=snrAt32(left,noise), hi=snrAt32(right,noise);
  if(isnan(lo)||isinf(lo)||isnan(hi)||isinf(hi)) return true;
  if(mid<lo || mid<hi) return false;
  float denom=2.0*(lo-2.0*mid+hi);
  if(isnan(denom)||isinf(denom)||abs(denom)<1e-6) return true;
  float offset=(lo-hi)/denom, peak=mid-(lo-hi)*offset*0.25;
  if(!isnan(offset)&&!isinf(offset)&&abs(offset)<=1.0&&!isnan(peak)&&!isinf(peak)) {
    coordinate=ff_add_f32(coordinate,step*offset); snr=ff_max(snr,vec2(peak,0.0));
  }
  return true;
}
void decide(Family f,uint phase) {
  if(phase>=f.shape.y) return;
  uint width=f.shape.z, center=f.shape.w, at=f.address.x+phase*(width+2u);
  Phase p;
  p.count=0u; p.error=0u; uvec4 band=f.bands[0];
  for(uint w=0u;w<14u;++w) if(produced[w]!=expected[w]) p.error=1u;
  if((produced[14]|produced[15])!=0u && (any(notEqual(uvec2(produced[14],produced[15]),uvec2(expected[14],expected[15]))))) p.error=1u;
  bool supported=center>=band.x && center<band.y;
  uvec2 maximum=uvec2(0xffffffffu,0x7fefffffu);
  if(op.fp32==2u) {
    vec2 cv0=readPoint32(at+center);
    vec2 cv1=center>0u?readPoint32(at+center-1u):vec2(0.0);
    vec2 cv2=center+1u<width?readPoint32(at+center+1u):vec2(0.0);
    vec2 cv3=readPoint32(at+width), cv4=readPoint32(at+width+1u);
    p.crossValue[0]=uvec4(f64_bits_from_f32(cv0.x),f64_bits_from_f32(cv0.y));
    p.crossValue[1]=uvec4(f64_bits_from_f32(cv1.x),f64_bits_from_f32(cv1.y));
    p.crossValue[2]=uvec4(f64_bits_from_f32(cv2.x),f64_bits_from_f32(cv2.y));
    p.crossValue[3]=uvec4(f64_bits_from_f32(cv3.x),f64_bits_from_f32(cv3.y));
    p.crossValue[4]=uvec4(f64_bits_from_f32(cv4.x),f64_bits_from_f32(cv4.y));
    float cutPower=dot(cv0,cv0), sumF=0.0;
    for(uint i=0u;i<width+2u;++i) {
      vec2 z=readPoint32(at+i); float pw=dot(z,z);
      if(isnan(pw)||isinf(pw)) p.error=1u;
      if(supported && i>=band.x && i<band.y && abs(int(i)-int(center))>int(f.coeff.x)) { sumF+=pw; ++p.count; }
    }
    p.power=f64_bits_from_f32(cutPower); p.sum=f64_bits_from_f32(sumF); p.evaluated=p.count>0u?1u:0u;
    float alphaF=p.count>0u?pool32[f.coeff.w+p.count].x:0.0;
    float threshF=p.count>0u?alphaF*(sumF/float(p.count)):0.0;
    p.threshold=f64_bits_from_f32(threshF); if(isnan(threshF)||isinf(threshF)||isnan(sumF)||isinf(sumF)) p.error=1u;
    uvec2 rBits=p.count==0u?uvec2(0u):threshF>0.0?f64_bits_from_f32(cutPower/threshF):cutPower>0.0?maximum:uvec2(0u);
    if(!f64_bits_finite(rBits)) rBits=maximum;
    p.ratio=rBits;
    p.accepted=p.evaluated!=0u && cutPower>threshF?1u:0u;
    uvec4 axisBits=pool[f.address.w], infoBits=pool[f.address.w+1u];
    vec2 delayFF=ff_from_f64_bits(axisBits.xy), dopplerFF=ff_from_f64_bits(axisBits.zw), snrFF=vec2(0.0);
    p.retained=0u; p.padding=0u;
    if(p.accepted!=0u) {
      float noiseF=f32_from_f64_bits(infoBits.zw), stepF=f32_from_f64_bits(infoBits.xy);
      float mid=snrAt32(cv0,noiseF); snrFF=vec2(mid,0.0);
      if(!isnan(mid)&&!isinf(mid)&&refine32(cv1,cv0,cv2,mid,noiseF,1.0,delayFF,snrFF)&&
         refine32(cv3,cv0,cv4,mid,noiseF,stepF,dopplerFF,snrFF)) p.retained=1u;
    }
    p.delay=f64_bits_from_ff(delayFF); p.doppler=f64_bits_from_ff(dopplerFF); p.snr=f64_bits_from_ff(snrFF);
    records[f.address.y+phase]=p;
    return;
  }
  vec4 cv0=readPointFF(at+center);
  vec4 cv1=center>0u?readPointFF(at+center-1u):vec4(0.0);
  vec4 cv2=center+1u<width?readPointFF(at+center+1u):vec4(0.0);
  vec4 cv3=readPointFF(at+width), cv4=readPointFF(at+width+1u);
  p.crossValue[0]=uvec4(f64_bits_from_ff(cv0.xy),f64_bits_from_ff(cv0.zw));
  p.crossValue[1]=uvec4(f64_bits_from_ff(cv1.xy),f64_bits_from_ff(cv1.zw));
  p.crossValue[2]=uvec4(f64_bits_from_ff(cv2.xy),f64_bits_from_ff(cv2.zw));
  p.crossValue[3]=uvec4(f64_bits_from_ff(cv3.xy),f64_bits_from_ff(cv3.zw));
  p.crossValue[4]=uvec4(f64_bits_from_ff(cv4.xy),f64_bits_from_ff(cv4.zw));
  vec2 cutPower=cff_norm2(cv0), sum=vec2(0.0);
  for(uint i=0u;i<width+2u;++i) {
    vec2 cellPower=cff_norm2(readPointFF(at+i));
    if(!ff_finite(cellPower)) p.error=1u;
    if(supported && i>=band.x && i<band.y && abs(int(i)-int(center))>int(f.coeff.x)) { sum=ff_add(sum,cellPower); ++p.count; }
  }
  p.power=f64_bits_from_ff(cutPower); p.sum=f64_bits_from_ff(sum); p.evaluated=p.count>0u?1u:0u;
  vec2 alpha=p.count>0u?ff_from_f64_bits(pool[f.coeff.w+p.count].xy):vec2(0.0);
  vec2 threshold=p.count>0u?ff_mul(alpha,ff_div(sum,ff_from_u32(p.count))):vec2(0.0);
  p.threshold=f64_bits_from_ff(threshold); if(!ff_finite(threshold) || !ff_finite(sum)) p.error=1u;
  uvec2 rBits=p.count==0u?uvec2(0u):threshold.x>0.0?f64_bits_from_ff(ff_div(cutPower,threshold)):cutPower.x>0.0?maximum:uvec2(0u);
  if(!f64_bits_finite(rBits)) rBits=maximum;
  p.ratio=rBits;
  if(p.evaluated!=0u && cutPower.x>0.0 && threshold.x>0.0 &&
      ff_le(ff_abs(ff_sub(cutPower,threshold)),ff_mul_f32(ff_max(cutPower,threshold),64.0*2.220446e-16))) p.error=1u;
  p.accepted=p.evaluated!=0u && ff_gt(cutPower,threshold)?1u:0u;
  uvec4 axisBits=pool[f.address.w], infoBits=pool[f.address.w+1u];
  vec2 delayFF=ff_from_f64_bits(axisBits.xy), dopplerFF=ff_from_f64_bits(axisBits.zw), snrFF=vec2(0.0);
  vec2 stepFF=ff_from_f64_bits(infoBits.xy), noiseFF=ff_from_f64_bits(infoBits.zw);
  p.retained=0u; p.padding=0u;
  if(p.accepted!=0u) {
    vec2 mid=snrAtFF(cv0,noiseFF); snrFF=mid;
    if(ff_finite(mid) && refineFF(cv1,cv0,cv2,mid,noiseFF,vec2(1.0,0.0),delayFF,snrFF,p.error) &&
       refineFF(cv3,cv0,cv4,mid,noiseFF,stepFF,dopplerFF,snrFF,p.error)) p.retained=1u;
  }
  p.delay=f64_bits_from_ff(delayFF); p.doppler=f64_bits_from_ff(dopplerFF); p.snr=f64_bits_from_ff(snrFF);
  records[f.address.y+phase]=p;
}
void main() {
  if(gl_WorkGroupID.y>=familyCount || chunkError!=0u) return;
  Family f=families[gl_WorkGroupID.y];
  if(op.stage==0u) project(f,gl_GlobalInvocationID.x); else decide(f,gl_LocalInvocationID.x);
}
)glsl";
} // namespace blah2::integration::matched_cfar
