#pragma once
#include "MatchedProfileShader.h"
#include <string>
namespace blah2::integration::matched_cfar {
inline constexpr char canonicalTransform32Glsl[] = R"glsl(
void butterflyF(vec2 even,vec2 odd,out vec2 lower,out vec2 upper) { lower=even+odd; upper=even-odd; }
vec2 quarterTurnF(vec2 value,float direction) { return vec2(-direction*value.y,direction*value.x); }
void padded4F(vec2 a,vec2 b,float direction,out vec2 bins[4]) {
  butterflyF(a,b,bins[0],bins[2]); butterflyF(a,quarterTurnF(b,direction),bins[1],bins[3]);
}
void padded8F(vec2 a,vec2 b,vec2 c,vec2 d,float direction,out vec2 bins[8]) {
  vec2 even[4],odd[4]; padded4F(a,c,direction,even); padded4F(b,d,direction,odd);
  const float h=0.7071067811865475;
  butterflyF(even[0],odd[0],bins[0],bins[4]);
  butterflyF(even[1],prod32(odd[1],vec2(h,direction*h)),bins[1],bins[5]);
  butterflyF(even[2],quarterTurnF(odd[2],direction),bins[2],bins[6]);
  butterflyF(even[3],prod32(odd[3],vec2(-h,direction*h)),bins[3],bins[7]);
}
void canonicalTransformF(vec2 values[8],uint depth,float direction,out vec2 bins[16]) {
  if(depth==2u) {
    vec2 small[4]; padded4F(values[0],values[1],direction,small);
    bins[0]=small[0]; bins[1]=small[1]; bins[2]=small[2]; bins[3]=small[3];
  } else if(depth==4u) {
    vec2 small[8]; padded8F(values[0],values[1],values[2],values[3],direction,small);
    for(uint k=0u;k<8u;++k) bins[k]=small[k];
  } else {
    vec2 even[8],odd[8];
    padded8F(values[0],values[2],values[4],values[6],direction,even);
    padded8F(values[1],values[3],values[5],values[7],direction,odd);
    const float h=0.7071067811865475, c=0.9238795325112868, s=0.3826834323650898;
    butterflyF(even[0],odd[0],bins[0],bins[8]);
    butterflyF(even[1],prod32(odd[1],vec2(c,direction*s)),bins[1],bins[9]);
    butterflyF(even[2],prod32(odd[2],vec2(h,direction*h)),bins[2],bins[10]);
    butterflyF(even[3],prod32(odd[3],vec2(s,direction*c)),bins[3],bins[11]);
    butterflyF(even[4],quarterTurnF(odd[4],direction),bins[4],bins[12]);
    butterflyF(even[5],prod32(odd[5],vec2(-s,direction*c)),bins[5],bins[13]);
    butterflyF(even[6],prod32(odd[6],vec2(-h,direction*h)),bins[6],bins[14]);
    butterflyF(even[7],prod32(odd[7],vec2(-c,direction*s)),bins[7],bins[15]);
  }
}
)glsl";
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
)glsl") + float_float::glsl + float_float::logGlsl + profileShader + canonicalTransform32Glsl + R"glsl(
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
    if(bad) {
      vec2 nanV=vec2(uintBitsToFloat(0x7fc00000u));
      for(uint phase=0u;phase<f.shape.y;++phase) writePoint32(f.address.x+phase*(width+2u)+point,nanV);
    } else if(scale32>0.0) {
      if(f.shape.y==2u*depth) {
        vec2 bins[16];
        float dir=pool32[f.coeff.y+(depth+1u)*depth+1u].y>=0.0?1.0:-1.0;
        canonicalTransformF(values32,depth,dir,bins);
        for(uint phase=0u;phase<f.shape.y;++phase) {
          uint bin=phase==0u?0u:(phase<=depth?phase+depth-1u:phase-depth);
          writePoint32(f.address.x+phase*(width+2u)+point,bins[bin]*outScale);
        }
      } else {
        vec2 sum32=vec2(0.0);
        for(uint age=0u;age<depth;++age) sum32+=prod32(values32[age],pool32[f.coeff.y+age]);
        writePoint32(f.address.x+point,sum32*outScale);
      }
    } else {
      for(uint phase=0u;phase<f.shape.y;++phase) writePoint32(f.address.x+phase*(width+2u)+point,vec2(0.0));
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

// Fused single-dispatch fast-FP32 matched CFAR + winning-phase family reduction.
// Eliminates pointWords and 160-byte Phase global DRAM round-trips; runs all
// 64 threads in parallel across projection, radix-2 FFT, and training sum
// reduction (< 6 KB shared memory, Vulkan 1.0/1.1 compatible).
inline const std::string fusedCompactShader = std::string(R"glsl(#version 450
layout(local_size_x=64) in;
struct Family { uvec4 shape; uvec4 coeff; uvec4 address; uvec4 bands[3]; uvec4 identity; uvec4 lineage; };
struct Profile { uvec4 span; uvec4 spatial; };
struct CompactFamily {
  uint evaluated,accepted,retained,bestPhase;
  uint error,reserved;
  uvec2 ratio,delay,doppler,snr;
  uint pad0,pad1;
};
layout(std430,binding=0) readonly buffer Families { Family families[]; };
layout(std430,binding=1) readonly buffer Profiles { Profile profiles[]; };
layout(std430,binding=2) readonly buffer Pool { uvec4 pool[]; };
layout(std430,binding=3) buffer Projected { uint pointWords[]; };
layout(std430,binding=4) writeonly buffer CompactResults { CompactFamily compactRecords[]; };
layout(std430,binding=5) readonly buffer NativeSources { uint rawWords[]; };
layout(std430,binding=6) readonly buffer ProducerStamp { uint produced[]; };
layout(std430,binding=7) readonly buffer FrameStamp { uint expected[]; };
layout(std430,binding=8) readonly buffer Chunk { uint familyCount,chunkError,phaseCount,reserved; };
layout(std430,binding=9) readonly buffer Pool32 { vec2 pool32[]; };
layout(push_constant) uniform Dispatch { uint stage,fp32; } op;
)glsl") + float_float::glsl + profileShader + canonicalTransform32Glsl + R"glsl(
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
shared float shTrainPow[16][64];
shared vec2 shCross[16][5];
shared uint shCount[64];
shared uint shPhEv[16],shPhAcc[16],shPhRet[16],shPhErr[16];
shared uvec2 shPhRatio[16],shPhDelay[16],shPhDoppler[16],shPhSnr[16];
shared uint shErr;
void main() {
  uint fam=gl_WorkGroupID.y;
  if(fam>=familyCount || chunkError!=0u) return;
  uint lane=gl_LocalInvocationIndex;
  Family f=families[fam];
  uint depth=f.shape.x, phases=f.shape.y, width=f.shape.z, center=f.shape.w;
  uvec4 band0=f.bands[0];
  bool supported=center>=band0.x && center<band0.y;
  if(lane==0u) {
    uint e=0u;
    for(uint w=0u;w<14u;++w) if(produced[w]!=expected[w]) e=1u;
    if((produced[14]|produced[15])!=0u && any(notEqual(uvec2(produced[14],produced[15]),uvec2(expected[14],expected[15])))) e=1u;
    shErr=e;
  }
  for(uint k=lane;k<80u;k+=64u) shCross[k/5u][k%5u]=vec2(0.0);
  for(uint ph=0u;ph<phases;++ph) shTrainPow[ph][lane]=0.0;
  barrier();
  // Closed-form O(1) training-cell count (eliminates 64-lane reduction + 6 barriers per family!).
  uint loEnd=(center>f.coeff.x)?min(band0.y,center-f.coeff.x):0u;
  uint leftCnt=(loEnd>band0.x)?(loEnd-band0.x):0u;
  uint hiStart=max(band0.x,center+f.coeff.x+1u);
  uint rightCnt=(band0.y>hiStart)?(band0.y-hiStart):0u;
  uint trainCount=supported?(leftCnt+rightCnt):0u;
  float invRootF=1.0/pool32[f.coeff.z].x;
  bool useFft=(phases==2u*depth);
  float dir=useFft?(pool32[f.coeff.y+(depth+1u)*depth+1u].y>=0.0?1.0:-1.0):1.0;
  for(uint pt=lane;pt<width+2u;pt+=64u) {
    uint band=pt<width?0u:pt-width+1u, local=pt<width?pt:0u;
    uvec4 b=f.bands[band]; bool valid=local>=b.x && local<b.y;
    vec2 bins[16];
    float scale32=0.0, outScale=0.0;
    bool bad=false;
    {
      vec2 values32[8];
      if(valid) for(uint age=0u;age<depth;++age) {
        Profile pr=profiles[b.z+age]; vec2 spatial32=matchedRangeSpatial32(pr,local-b.x);
        values32[age]=prod32(spatial32,pool32[pr.spatial.y]);
        if(any(isnan(values32[age])) || any(isinf(values32[age]))) bad=true;
        else scale32=max(scale32,max(abs(values32[age].x),abs(values32[age].y)));
      }
      if(bad) atomicOr(shErr,1u);
      if(!bad && scale32>0.0) {
        float invScale=1.0/scale32;
        for(uint age=0u;age<depth;++age) values32[age]*=invScale;
        outScale=scale32*invRootF;
        if(useFft) {
          canonicalTransformF(values32,depth,dir,bins);
        } else {
          vec2 sum32=vec2(0.0);
          for(uint age=0u;age<depth;++age) sum32+=prod32(values32[age],pool32[f.coeff.y+age]);
          bins[0]=sum32;
        }
      }
    }
    bool isTrain=supported && pt>=band0.x && pt<band0.y && abs(int(pt)-int(center))>int(f.coeff.x);
    bool isC0=(pt==center);
    bool isC1=(center>0u && pt==center-1u);
    bool isC2=(center+1u<width && pt==center+1u);
    bool isC3=(pt==width);
    bool isC4=(pt==width+1u);
    if(isTrain && !isC0 && !isC1 && !isC2 && !isC3 && !isC4) {
      if(!bad && scale32>0.0) {
        float outScale2=outScale*outScale;
        for(uint ph=0u;ph<phases;++ph) {
          uint bin=useFft?(ph==0u?0u:(ph<=depth?ph+depth-1u:ph-depth)):0u;
          float pw=dot(bins[bin],bins[bin])*outScale2;
          if(isnan(pw)||isinf(pw)) atomicOr(shErr,1u);
          shTrainPow[ph][lane]+=pw;
        }
      }
    } else {
      for(uint ph=0u;ph<phases;++ph) {
        vec2 z;
        if(bad) {
          z=vec2(uintBitsToFloat(0x7fc00000u));
        } else if(scale32>0.0) {
          uint bin=useFft?(ph==0u?0u:(ph<=depth?ph+depth-1u:ph-depth)):0u;
          z=bins[bin]*outScale;
        } else {
          z=vec2(0.0);
        }
        float pw=dot(z,z);
        if(isnan(pw)||isinf(pw)) atomicOr(shErr,1u);
        if(isTrain) shTrainPow[ph][lane]+=pw;
        if(isC0) shCross[ph][0]=z;
        if(isC1) shCross[ph][1]=z;
        if(isC2) shCross[ph][2]=z;
        if(isC3) shCross[ph][3]=z;
        if(isC4) shCross[ph][4]=z;
      }
    }
  }
  barrier();
  uint groupSize=64u/phases;
  uint myPh=lane/groupSize, sub=lane%groupSize;
  float acc=0.0;
  for(uint k=sub;k<64u;k+=groupSize) acc+=shTrainPow[myPh][k];
  barrier();
  shTrainPow[myPh][sub]=acc;
  barrier();
  for(uint s=groupSize>>1u;s>0u;s>>=1u) {
    if(sub<s) shTrainPow[myPh][sub]+=shTrainPow[myPh][sub+s];
    barrier();
  }
  if(lane<phases) {
    uint ph=lane;
    vec2 cv0=shCross[ph][0], cv1=shCross[ph][1], cv2=shCross[ph][2], cv3=shCross[ph][3], cv4=shCross[ph][4];
    float cutPower=dot(cv0,cv0), sumF=shTrainPow[ph][0];
    uint evaluated=trainCount>0u?1u:0u;
    float alphaF=trainCount>0u?pool32[f.coeff.w+trainCount].x:0.0;
    float threshF=trainCount>0u?alphaF*(sumF/float(trainCount)):0.0;
    uint pErr=shErr;
    if(isnan(threshF)||isinf(threshF)||isnan(sumF)||isinf(sumF)) pErr=1u;
    uvec2 maximum=uvec2(0xffffffffu,0x7fefffffu);
    uvec2 rBits=trainCount==0u?uvec2(0u):threshF>0.0?f64_bits_from_f32(cutPower/threshF):cutPower>0.0?maximum:uvec2(0u);
    if(!f64_bits_finite(rBits)) rBits=maximum;
    uint accepted=(evaluated!=0u && cutPower>threshF)?1u:0u;
    uint retained=0u;
    uvec2 dBits=uvec2(0u), fBits=uvec2(0u), sBits=uvec2(0u);
    if(accepted!=0u) {
      uvec4 axisBits=pool[f.address.w], infoBits=pool[f.address.w+1u];
      vec2 delayFF=ff_from_f64_bits(axisBits.xy), dopplerFF=ff_from_f64_bits(axisBits.zw);
      float noiseF=f32_from_f64_bits(infoBits.zw), stepF=f32_from_f64_bits(infoBits.xy);
      float mid=snrAt32(cv0,noiseF); vec2 snrFF=vec2(mid,0.0);
      if(!isnan(mid)&&!isinf(mid)&&refine32(cv1,cv0,cv2,mid,noiseF,1.0,delayFF,snrFF)&&
         refine32(cv3,cv0,cv4,mid,noiseF,stepF,dopplerFF,snrFF)) {
        retained=1u;
        dBits=f64_bits_from_ff(delayFF); fBits=f64_bits_from_ff(dopplerFF); sBits=f64_bits_from_ff(snrFF);
        if(!f64_bits_finite(rBits)||f64_bits_lt(rBits,uvec2(0u,0x3ff00000u))||
           !f64_bits_finite(dBits)||!f64_bits_finite(fBits)||!f64_bits_finite(sBits)) pErr=1u;
      }
    }
    shPhEv[ph]=evaluated; shPhAcc[ph]=accepted; shPhRet[ph]=retained; shPhErr[ph]=pErr;
    shPhRatio[ph]=rBits; shPhDelay[ph]=dBits; shPhDoppler[ph]=fBits; shPhSnr[ph]=sBits;
  }
  barrier();
  if(lane==0u) {
    uint evSum=0u, accSum=0u, retSum=0u, errAny=0u, best=0xffffffffu;
    uvec2 bestRatio=uvec2(0u);
    for(uint j=0u;j<phases;++j) {
      evSum+=shPhEv[j]; accSum+=shPhAcc[j]; retSum+=shPhRet[j]; errAny|=shPhErr[j];
      if(shPhRet[j]!=0u) {
        uvec2 v=shPhRatio[j];
        if(best==0xffffffffu || f64_bits_gt(v,bestRatio)) { best=j; bestRatio=v; }
      }
    }
    CompactFamily outF;
    outF.evaluated=evSum; outF.accepted=accSum; outF.retained=retSum; outF.bestPhase=best;
    outF.error=errAny; outF.reserved=0u;
    outF.ratio=best!=0xffffffffu?shPhRatio[best]:uvec2(0u);
    outF.delay=best!=0xffffffffu?shPhDelay[best]:uvec2(0u);
    outF.doppler=best!=0xffffffffu?shPhDoppler[best]:uvec2(0u);
    outF.snr=best!=0xffffffffu?shPhSnr[best]:uvec2(0u);
    outF.pad0=0u; outF.pad1=0u;
    compactRecords[fam]=outF;
  }
}
)glsl";
} // namespace blah2::integration::matched_cfar
