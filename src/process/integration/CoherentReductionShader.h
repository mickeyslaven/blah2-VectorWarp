#pragma once
#include "MatchedFamilyCfar.h"
#include "MatchedFamilyCfarShader.h"
#include "MatchedPeakRank.h"
#include "MatchedPeakRankShader.h"
#include "MatchedDescriptorPlan.h"
#include "MatchedDescriptorShader.h"
#include <cstdint>
#include <string>

namespace blah2::integration::coherent_gpu {
// Same ordered interpolation/channel/phase arithmetic as the canonical CPU
// owner. One invocation owns one prepared complex sample; no reductions cross
// invocations. These explicit execution modes require qualified float controls.
inline constexpr uint32_t projectionProfileWords = 72, projectionPointWords = 8;
struct ProjectionPush { uint32_t count, channels, pointBase, weightBase; };
inline const std::string projectionShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer ProjectionMetadata { uint m[]; };
layout(binding=1) readonly buffer ProjectionInput { uvec4 samples[]; };
layout(binding=2) writeonly buffer ProjectionOutput { uint result[]; };
layout(push_constant) uniform ProjectionParameters {
  uint count; uint channels; uint pointBase; uint weightBase;
} p;
)glsl") + float_float::glsl + R"glsl(
vec2 numberFF(uint at) { return ff_from_f64_bits(uvec2(m[at],m[at+1u])); }
vec4 complexFF(uint at) { return vec4(numberFF(at),numberFF(at+2u)); }
vec4 sampleFF(uint at) { uvec4 b=samples[at]; return vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw)); }
void main() {
  uint at=(gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x)*128u+gl_LocalInvocationID.x;
  if(at>=p.count) return;
  uint point=p.pointBase+at*8u;
  uint outputAt=m[point];
  uint profile=m[point+1u];
  uint base=m[point+2u];
  uint stride=m[point+3u];
  int column=int(m[point+4u]);
  uint weightRow=m[point+5u];
  uint phaseAt=m[point+6u];
#ifdef PROJECTION_COMPACT_METADATA
  uint taps=m[profile+1u];
  int first=int(m[profile+2u]);
  uint tapBase=profile+4u;
#else
  uint taps=m[profile+2u];
  int first=int(m[profile+3u]);
  uint tapBase=profile+8u;
#endif
  uint weights=p.weightBase+weightRow*p.channels;
  uint repair=0u;
  vec4 value=vec4(0.0);
  for(uint channel=0u;channel<p.channels;++channel) {
    vec4 sampled=vec4(0.0);
    if(taps==0u) sampled=sampleFF(base+channel*stride+uint(column));
    else for(uint tap=0u;tap<16u;++tap) {
      vec4 z=sampleFF(base+channel*stride+uint(column+first+int(tap)));
      if(!cff_finite(z)) repair=1u;
      sampled=cff_add(sampled,cff_mul(z,complexFF(tapBase+tap*4u)));
    }
    if(!cff_finite(sampled)) repair=1u;
    vec4 weighted=cff_mul(sampleFF(weights+channel),sampled);
    value=cff_add(value,weighted);
    if(!cff_finite(value)) repair=1u;
  }
  vec4 projected=cff_mul(value,complexFF(phaseAt));
  if(!cff_finite(projected)) repair=1u;
  uvec2 re=f64_bits_from_ff(projected.xy), im=f64_bits_from_ff(projected.zw);
  result[outputAt*5u]=re.x; result[outputAt*5u+1u]=re.y;
  result[outputAt*5u+2u]=im.x; result[outputAt*5u+3u]=im.y;
  result[outputAt*5u+4u]=repair;
})glsl";
inline const char* const projectionShader = projectionShaderStr.c_str();
inline std::string projectionKernelSource(bool denormalsPreserved, bool packedMetadata = false) {
  std::string source = projectionShader;
  if (packedMetadata) source.insert(source.find('\n') + 1, "#define PROJECTION_COMPACT_METADATA 1\n");
  if (!denormalsPreserved) source.insert(source.find('\n') + 1, "#define PROJECTION_CERTIFIED_NORMAL 1\n");
  return source;
}
inline const std::string directFirShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=64) in;
layout(std430,binding=0) readonly buffer Descriptors { uvec4 spans[]; };
layout(std430,binding=1) readonly buffer Sources { uvec4 source[]; };
layout(std430,binding=2) readonly buffer Coefficients { uvec4 weights[]; };
layout(std430,binding=3) writeonly buffer Prepared { uvec4 outputSamples[]; };
layout(push_constant) uniform Shape { uint maxWidth; uint count; } work;
)glsl") + float_float::glsl + R"glsl(
void main() {
  uint i = gl_GlobalInvocationID.x, row = gl_GlobalInvocationID.y;
  if (row >= work.count || i >= work.maxWidth) return;
  uvec4 span = spans[row];
  if (i >= span.z) return;
  if (span.w == 0xffffffffu) {
    outputSamples[span.y + i] = source[span.x + i];
    return;
  }
  vec4 acc = vec4(0.0);
  for (uint tap = 0u; tap < 16u; ++tap) {
    uvec4 sa = source[span.x + i + tap], sb = weights[span.w + tap];
    vec4 a = vec4(ff_from_f64_bits(sa.xy), ff_from_f64_bits(sa.zw));
    vec4 b = vec4(ff_from_f64_bits(sb.xy), ff_from_f64_bits(sb.zw));
    acc = cff_add(acc, cff_mul(a, b));
  }
  outputSamples[span.y + i] = uvec4(f64_bits_from_ff(acc.xy), f64_bits_from_ff(acc.zw));
})glsl";
inline const char* const directFirShader = directFirShaderStr.c_str();

inline constexpr uint32_t shaderHeaderWords = 556, shaderPathWords = 54, shaderCellWords = 8;
inline constexpr uint32_t parallelPathLanes = 2, parallelPathSharedBytes = 128 * 64 + 128 * 4;
struct ReductionPush {
  uint32_t count, columns, depth, trials, pathBase, metadataBase, sampleBase, outputBase;
  uint32_t maximumPaths;
};
inline const std::string reductionShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint bankDepth=2u;
layout(constant_id=1) const uint bankTrials=1u;
layout(constant_id=2) const uint allowScreening=0u;
layout(constant_id=3) const uint pruneCoherence=1u;
layout(constant_id=4) const uint pathLanes=1u;
layout(constant_id=5) const uint fastFp32=0u;
layout(constant_id=6) const uint phaseHoisted=0u;
layout(binding=0) readonly buffer Metadata { uint m[]; };
layout(binding=1) readonly buffer Samples { uint sampleWords[]; };
layout(binding=2) writeonly buffer Results { uint outWords[]; };
layout(push_constant) uniform Parameters {
  uint count; uint columns; uint depth; uint trials; uint pathBase;
  uint metadataBase; uint sampleBase; uint outputBase; uint maximumPaths;
} p;
)glsl") + float_float::glsl + R"glsl(
struct CellResult { vec4 amplitude; vec2 coherence; uint path; uint trialAndRepair; int expShift; };
struct PathResult {
  vec4 sum; vec2 coherence; vec2 scale; vec2 amplitude; vec2 uncertainty;
  uint trial; uint state; int expShift;
};
shared PathResult pathResults[128];
shared uint stoppedCells[128];
uint readU(uint at) { return m[p.metadataBase+at]; }
uvec2 readBits(uint at) { return uvec2(m[p.metadataBase+at],m[p.metadataBase+at+1u]); }
vec2 readFF(uint at) { return ff_from_f64_bits(readBits(at)); }
float readF32(uint at) { return f32_from_f64_bits(readBits(at)); }
vec4 readSampleFF(uint i) {
  return vec4(ff_from_f64_bits(uvec2(sampleWords[4u*i],sampleWords[4u*i+1u])),
              ff_from_f64_bits(uvec2(sampleWords[4u*i+2u],sampleWords[4u*i+3u])));
}
vec2 readSample32(uint i) {
  return vec2(uintBitsToFloat(sampleWords[2u*i]),uintBitsToFloat(sampleWords[2u*i+1u]));
}
void writeFF(uint at, vec2 value) { uvec2 w=f64_bits_from_ff(value); outWords[at]=w.x; outWords[at+1u]=w.y; }
bool ordinaryBits64(uvec2 b, out int exp64, out bool nonZero) {
  uint e=(b.y>>20u)&0x7ffu;
  uint frac=(b.y&0xfffffu)|b.x;
  if(e==0x7ffu) { exp64=0; nonZero=false; return false; }
  if(e==0u) { exp64=0; nonZero=false; return frac==0u; }
  exp64=int(e); nonZero=true; return true;
}
uvec2 shiftBits64(uvec2 b, int delta) {
  uint e=(b.y>>20u)&0x7ffu;
  if(e==0u) return uvec2(0u,0u);
  int ne=int(e)+delta;
  if(ne<=0) return uvec2(0u,0u);
  if(ne>=2047) return uvec2(0u,(b.y&0x80000000u)|0x7ff00000u);
  return uvec2(b.x,(b.y&0x800fffffu)|(uint(ne)<<20u));
}
bool shiftedFFOrdinary(vec2 v, int delta, out uvec2 bits) {
  if(!ff_finite(v)) { bits=uvec2(0u,0x7ff80000u); return false; }
  if(v.x==0.0&&v.y==0.0) { bits=uvec2(0u,0u); return true; }
  uvec2 raw=f64_bits_from_ff(v);
  uint e=(raw.y>>20u)&0x7ffu;
  if(e==0x7ffu||e==0u) { bits=raw; return false; }
  int ne=int(e)+delta;
  if(ne<=0||ne>=2047) { bits=uvec2(0u,0x7ff80000u); return false; }
  bits=uvec2(raw.x,(raw.y&0x800fffffu)|(uint(ne)<<20u));
  return true;
}
void writeFFShifted(uint at, vec2 value, int delta) {
  uvec2 w;
  if(!shiftedFFOrdinary(value, delta, w)) w=f64_bits_from_ff(value);
  outWords[at]=w.x; outWords[at+1u]=w.y;
}
bool ordinaryFF(vec2 x) { return ff_finite(x) && (x.x==0.0 || abs(x.x)>=1.1754944e-38); }
bool closeCoherenceFF(vec2 a, vec2 b) {
  vec2 m1=ff_max(vec2(1.0,0.0),ff_max(ff_abs(a),ff_abs(b)));
  return ff_le(ff_abs(ff_sub(a,b)),ff_mul_f32(m1,1.1368684e-13*float(bankDepth)));
}
bool closePowerFF(vec2 a, vec2 b) {
  vec2 m1=ff_max(vec2(float(bankDepth*bankDepth),0.0),ff_max(ff_abs(a),ff_abs(b)));
  return ff_le(ff_abs(ff_sub(a,b)),ff_mul_f32(m1,1.1368684e-13));
}
void butterflyFF(vec4 even,vec4 odd,out vec4 lower,out vec4 upper) {
  lower=cff_add(even,odd); upper=cff_sub(even,odd);
}
vec4 quarterTurnFF(vec4 v,float dir) {
  return dir>0.0 ? vec4(-v.z,-v.w,v.x,v.y) : vec4(v.z,v.w,-v.x,-v.y);
}
void padded4FF(vec4 a,vec4 b,float dir,out vec4 bins[4]) {
  butterflyFF(a,b,bins[0],bins[2]);
  butterflyFF(a,quarterTurnFF(b,dir),bins[1],bins[3]);
}
void padded8FF(vec4 a,vec4 b,vec4 c,vec4 d,float dir,out vec4 bins[8]) {
  vec4 even[4],odd[4];
  padded4FF(a,c,dir,even); padded4FF(b,d,dir,odd);
  const vec2 h=vec2(0.7071067690849304,1.2101617492184998e-08);
  vec2 dh=dir>0.0?h:ff_neg(h);
  butterflyFF(even[0],odd[0],bins[0],bins[4]);
  butterflyFF(even[1],cff_mul(odd[1],vec4(h,dh)),bins[1],bins[5]);
  butterflyFF(even[2],quarterTurnFF(odd[2],dir),bins[2],bins[6]);
  butterflyFF(even[3],cff_mul(odd[3],vec4(ff_neg(h),dh)),bins[3],bins[7]);
}
void canonicalTransformFF(vec4 values[8],float dir,out vec4 bins[16]) {
  if(bankDepth==2u) {
    vec4 small[4]; padded4FF(values[0],values[1],dir,small);
    bins[0]=small[0]; bins[1]=small[1]; bins[2]=small[2]; bins[3]=small[3];
  } else if(bankDepth==4u) {
    vec4 small[8]; padded8FF(values[0],values[1],values[2],values[3],dir,small);
    for(uint k=0u;k<8u;++k) bins[k]=small[k];
  } else {
    vec4 even[8],odd[8];
    padded8FF(values[0],values[2],values[4],values[6],dir,even);
    padded8FF(values[1],values[3],values[5],values[7],dir,odd);
    const vec2 h=vec2(0.7071067690849304,1.2101617492184998e-08);
    const vec2 c=vec2(0.9238795042037964,2.830749033941122e-08);
    const vec2 s=vec2(0.3826834261417389,6.223350876450502e-09);
    vec2 dh=dir>0.0?h:ff_neg(h), dc=dir>0.0?c:ff_neg(c), ds=dir>0.0?s:ff_neg(s);
    butterflyFF(even[0],odd[0],bins[0],bins[8]);
    butterflyFF(even[1],cff_mul(odd[1],vec4(c,ds)),bins[1],bins[9]);
    butterflyFF(even[2],cff_mul(odd[2],vec4(h,dh)),bins[2],bins[10]);
    butterflyFF(even[3],cff_mul(odd[3],vec4(s,dc)),bins[3],bins[11]);
    butterflyFF(even[4],quarterTurnFF(odd[4],dir),bins[4],bins[12]);
    butterflyFF(even[5],cff_mul(odd[5],vec4(ff_neg(s),dc)),bins[5],bins[13]);
    butterflyFF(even[6],cff_mul(odd[6],vec4(ff_neg(h),dh)),bins[6],bins[14]);
    butterflyFF(even[7],cff_mul(odd[7],vec4(ff_neg(c),ds)),bins[7],bins[15]);
  }
}
vec2 multiplyF(vec2 a,vec2 b) { return vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x); }
void butterflyF(vec2 even,vec2 odd,out vec2 lower,out vec2 upper) { lower=even+odd; upper=even-odd; }
vec2 quarterTurnF(vec2 value,float direction) { return vec2(-direction*value.y,direction*value.x); }
void padded4F(vec2 a,vec2 b,float direction,out vec2 bins[4]) {
  butterflyF(a,b,bins[0],bins[2]); butterflyF(a,quarterTurnF(b,direction),bins[1],bins[3]);
}
void padded8F(vec2 a,vec2 b,vec2 c,vec2 d,float direction,out vec2 bins[8]) {
  vec2 even[4],odd[4]; padded4F(a,c,direction,even); padded4F(b,d,direction,odd);
  const float h=0.7071067811865475;
  butterflyF(even[0],odd[0],bins[0],bins[4]);
  butterflyF(even[1],multiplyF(odd[1],vec2(h,direction*h)),bins[1],bins[5]);
  butterflyF(even[2],quarterTurnF(odd[2],direction),bins[2],bins[6]);
  butterflyF(even[3],multiplyF(odd[3],vec2(-h,direction*h)),bins[3],bins[7]);
}
void canonicalTransformF(vec2 values[8],float direction,out vec2 bins[16]) {
  if(bankDepth==2u) {
    vec2 small[4]; padded4F(values[0],values[1],direction,small);
    bins[0]=small[0]; bins[1]=small[1]; bins[2]=small[2]; bins[3]=small[3];
  } else if(bankDepth==4u) {
    vec2 small[8]; padded8F(values[0],values[1],values[2],values[3],direction,small);
    for(uint k=0u;k<8u;++k) bins[k]=small[k];
  } else {
    vec2 even[8],odd[8];
    padded8F(values[0],values[2],values[4],values[6],direction,even);
    padded8F(values[1],values[3],values[5],values[7],direction,odd);
    const float h=0.7071067811865475, c=0.9238795325112868, s=0.3826834323650898;
    butterflyF(even[0],odd[0],bins[0],bins[8]);
    butterflyF(even[1],multiplyF(odd[1],vec2(c,direction*s)),bins[1],bins[9]);
    butterflyF(even[2],multiplyF(odd[2],vec2(h,direction*h)),bins[2],bins[10]);
    butterflyF(even[3],multiplyF(odd[3],vec2(s,direction*c)),bins[3],bins[11]);
    butterflyF(even[4],quarterTurnF(odd[4],direction),bins[4],bins[12]);
    butterflyF(even[5],multiplyF(odd[5],vec2(-s,direction*c)),bins[5],bins[13]);
    butterflyF(even[6],multiplyF(odd[6],vec2(-h,direction*h)),bins[6],bins[14]);
    butterflyF(even[7],multiplyF(odd[7],vec2(-c,direction*s)),bins[7],bins[15]);
  }
}
bool screenableBits(uvec2 bits) {
  uint exponent=(bits.y>>20u)&2047u;
  return (bits.x|(bits.y&0x7fffffffu))==0u||(exponent>=963u&&exponent<1083u);
}
bool selectWinner(uint cell,uint guide,out uint winner,out uint winnerTrial) {
  uint row=cell/p.columns,column=cell%p.columns;
  winner=0xffffffffu; winnerTrial=0u;
  precise float bestAmplitude=0.0,bestUncertainty=0.0;
  float minimum=readF32(0u);
  const float error=0.0000152587890625;
  float coherenceError=error*float(bankDepth);
  for(uint path=readU(556u+row);path<readU(557u+row);++path) {
    uint b=p.pathBase+path*54u;
    if(column<readU(b)||column>=readU(b+1u)) continue;
    if(readU(553u)!=0u&&((readU(b+2u)&255u)!=(guide&255u)||
       (readU(b+3u)&255u)!=((guide>>8u)&255u))) continue;
    uint sourceIndex[8]; bool compatible=true; uint newestBeam=0u;
    for(uint age=0u;age<bankDepth;++age) {
      sourceIndex[age]=readU(b+14u+age)+uint(int(column)+int(readU(b+6u+age)));
      if(readU(548u)!=0u) {
        uint beam=readU(readU(549u)+sourceIndex[age]);
        if(age==0u) newestBeam=beam;
        if(beam==0u||beam!=newestBeam) { compatible=false; break; }
      }
    }
    if(!compatible) continue;
    vec2 values[8]; precise float scale=0.0,power=0.0;
    for(uint age=0u;age<bankDepth;++age) {
      uint idx=p.sampleBase+sourceIndex[age];
      uvec2 bx=uvec2(sampleWords[4u*idx],sampleWords[4u*idx+1u]);
      uvec2 by=uvec2(sampleWords[4u*idx+2u],sampleWords[4u*idx+3u]);
      if(!screenableBits(bx)||!screenableBits(by)) return false;
      values[age]=vec2(f32_from_f64_bits(bx),f32_from_f64_bits(by));
      scale=max(scale,max(abs(values[age].x),abs(values[age].y)));
    }
    if(scale==0.0) continue;
    for(uint age=0u;age<bankDepth;++age) {
      values[age]/=scale;
      power+=values[age].x*values[age].x+values[age].y*values[age].y;
      uint phaseAt=b+22u+4u*age;
      values[age]=multiplyF(values[age],vec2(readF32(phaseAt),readF32(phaseAt+2u)));
    }
    precise float pathBest=-1.0; uint bestTrial=0u;
    for(uint trial=0u;trial<bankTrials;++trial) {
      precise vec2 sum=vec2(0.0);
      for(uint age=0u;age<bankDepth;++age) {
        uint residualAt=36u+4u*(trial*8u+age);
        vec2 rotated=values[age];
        if(bankTrials>1u) rotated=multiplyF(rotated,vec2(readF32(residualAt),readF32(residualAt+2u)));
        sum+=rotated;
      }
      precise float sumPower=sum.x*sum.x+sum.y*sum.y;
      precise float coherence=sumPower/(float(bankDepth)*power);
      if(abs(coherence-minimum)<=coherenceError||abs(coherence-1.0)<=coherenceError) return false;
      if(coherence<minimum||coherence>1.0) continue;
      if(pathBest>=0.0&&abs(sumPower-pathBest)<=error*max(float(bankDepth*bankDepth),max(sumPower,pathBest))) return false;
      if(sumPower<=pathBest) continue;
      pathBest=sumPower; bestTrial=trial;
    }
    if(pathBest<0.0) continue;
    if(pathBest<=error*float(bankDepth*bankDepth)) return false;
    precise float amplitude=sqrt(pathBest/float(bankDepth))*scale;
    precise float uncertainty=error*(1.0+float(bankDepth)/sqrt(pathBest));
    if(bestAmplitude>0.0) {
      float divisor=max(amplitude,bestAmplitude),a=amplitude/divisor,best=bestAmplitude/divisor;
      if(abs(a-best)<=a*uncertainty+best*bestUncertainty) return false;
    }
    if(amplitude<=bestAmplitude) continue;
    bestAmplitude=amplitude; bestUncertainty=uncertainty; winner=path; winnerTrial=bestTrial;
  }
  return true;
}
PathResult exactPath(uint cell,uint guide,uint path,uint firstTrial,uint endTrial) {
  PathResult peak=PathResult(vec4(0.0),vec2(0.0),vec2(0.0),vec2(0.0),vec2(0.0),0u,0u,0);
  uint column=cell%p.columns;
  uint b=p.pathBase+path*54u;
  if(column<readU(b)||column>=readU(b+1u)) return peak;
  if(readU(553u)!=0u&&((readU(b+2u)&255u)!=(guide&255u)||
     (readU(b+3u)&255u)!=((guide>>8u)&255u))) return peak;
  uint sourceIndex[8]; bool compatible=true; uint newestBeam=0u;
  for(uint age=0u;age<bankDepth;++age) {
    sourceIndex[age]=readU(b+14u+age)+uint(int(column)+int(readU(b+6u+age)));
    if(readU(548u)!=0u) {
      uint beam=readU(readU(549u)+sourceIndex[age]);
      if(age==0u) newestBeam=beam;
      if(beam==0u||beam!=newestBeam) { compatible=false; break; }
    }
  }
  if(!compatible) return peak;
  if(fastFp32!=0u) {
    vec2 vf[8]; float scaleF=0.0, powerF=0.0;
    for(uint age=0u;age<bankDepth;++age) {
      vf[age]=readSample32(p.sampleBase+sourceIndex[age]);
      if(any(isnan(vf[age]))||any(isinf(vf[age]))) { peak.state=2u; return peak; }
      scaleF=max(scaleF,max(abs(vf[age].x),abs(vf[age].y)));
    }
    if(scaleF==0.0) return peak;
    float invScaleF=1.0/scaleF;
    for(uint age=0u;age<bankDepth;++age) {
      vf[age]*=invScaleF;
      powerF+=dot(vf[age],vf[age]);
    }
    if(readU(553u)==0u) for(uint age=0u;age<bankDepth;++age) {
      uint phaseAt=b+22u+4u*age;
      vf[age]=multiplyF(vf[age],vec2(uintBitsToFloat(readU(phaseAt)),uintBitsToFloat(readU(phaseAt+1u))));
    }
    uint transformDirection=readU(555u);
    vec2 transformedF[16];
    if(transformDirection!=0u)
      canonicalTransformF(vf,transformDirection==1u?1.0:-1.0,transformedF);
    float pathBestF=-1.0, pathCoherenceF=0.0;
    float minF=readF32(0u), denomF=float(bankDepth)*powerF;
    float rejectedF=minF*denomF;
    vec2 pathSumF=vec2(0.0); uint bestTrialF=0u;
    for(uint trial=firstTrial;trial<endTrial;++trial) {
      vec2 sumF=vec2(0.0);
      if(transformDirection!=0u) {
        uint bin=trial==0u?0u:trial<=bankDepth?trial+bankDepth-1u:trial-bankDepth;
        sumF=transformedF[bin];
      } else for(uint age=0u;age<bankDepth;++age) {
        uint residualAt=36u+4u*(trial*8u+age);
        vec2 rotated=vf[age];
        if(bankTrials>1u) rotated=multiplyF(rotated,vec2(readF32(residualAt),readF32(residualAt+2u)));
        sumF+=rotated;
      }
      float sumPowerF=dot(sumF,sumF);
      if(pruneCoherence!=0u&&sumPowerF<rejectedF) continue;
      float coherenceF=sumPowerF/denomF;
      if(isnan(sumPowerF)||isinf(sumPowerF)||isnan(coherenceF)||isinf(coherenceF)) { peak.state=2u; return peak; }
      if(coherenceF<minF||coherenceF>1.0+1e-4) continue;
      if(sumPowerF<=0.0||sumPowerF<=pathBestF) continue;
      pathBestF=sumPowerF; pathSumF=sumF; pathCoherenceF=coherenceF; bestTrialF=trial;
    }
    if(pathBestF<0.0) return peak;
    float ampF=sqrt(pathBestF/float(bankDepth))*scaleF;
    if(isnan(ampF)||isinf(ampF)) { peak.state=2u; return peak; }
    peak.sum=cff_from_vec2(pathSumF); peak.coherence=vec2(min(1.0,pathCoherenceF),0.0);
    peak.scale=vec2(scaleF,0.0); peak.amplitude=vec2(ampF,0.0); peak.uncertainty=vec2(0.0);
    peak.trial=bestTrialF; peak.state=1u;
    return peak;
  }
  vec2 minimum=readFF(0u);
  uvec2 rawRe[8], rawIm[8];
  int maxExp=0;
  for(uint age=0u;age<bankDepth;++age) {
    uint idx=p.sampleBase+sourceIndex[age];
    rawRe[age]=uvec2(sampleWords[4u*idx],sampleWords[4u*idx+1u]);
    rawIm[age]=uvec2(sampleWords[4u*idx+2u],sampleWords[4u*idx+3u]);
    int er=0, ei=0; bool nr=false, ni=false;
    if(!ordinaryBits64(rawRe[age],er,nr)||!ordinaryBits64(rawIm[age],ei,ni)) { peak.state=2u; return peak; }
    if(nr&&er>maxExp) maxExp=er;
    if(ni&&ei>maxExp) maxExp=ei;
  }
  if(maxExp==0) return peak;
  int expShift=maxExp-1023;
  vec4 values[8]; vec2 scale=vec2(0.0), power=vec2(0.0);
  bool underflowed=false;
  for(uint age=0u;age<bankDepth;++age) {
    int er=int((rawRe[age].y>>20u)&0x7ffu), ei=int((rawIm[age].y>>20u)&0x7ffu);
    if((er!=0&&er-expShift<1023-96)||(ei!=0&&ei-expShift<1023-96)) underflowed=true;
    vec2 reVal=(er!=0&&er-expShift>=1023-96)?ff_from_f64_bits(shiftBits64(rawRe[age],-expShift)):vec2(0.0);
    vec2 imVal=(ei!=0&&ei-expShift>=1023-96)?ff_from_f64_bits(shiftBits64(rawIm[age],-expShift)):vec2(0.0);
    values[age]=vec4(reVal,imVal);
    if(!ordinaryFF(values[age].xy)||!ordinaryFF(values[age].zw)) { peak.state=2u; return peak; }
    scale=ff_max(scale,ff_max(ff_abs(values[age].xy),ff_abs(values[age].zw)));
  }
  if(scale.x==0.0) return peak;
  for(uint age=0u;age<bankDepth;++age) {
    values[age]=cff_div_real(values[age],scale);
    if(!ordinaryFF(values[age].xy)||!ordinaryFF(values[age].zw)) { peak.state=2u; return peak; }
    power=ff_add(power,cff_norm2(values[age]));
  }
  for(uint age=0u;age<bankDepth;++age) {
    uint phaseAt=b+22u+4u*age;
    values[age]=cff_mul(values[age],vec4(readFF(phaseAt),readFF(phaseAt+2u)));
  }
  uint transformDirection=readU(555u);
  vec4 transformed[16];
  if(transformDirection!=0u)
    canonicalTransformFF(values,transformDirection==1u?1.0:-1.0,transformed);
  vec2 pathBest=vec2(-1.0,0.0), pathCoherence=vec2(0.0);
  vec2 denominator=ff_mul_f32(power,float(bankDepth));
  vec2 rejectedPower=ff_mul(ff_sub(minimum,vec2(2.2737368e-13*float(bankDepth),0.0)),denominator);
  vec4 pathSum=vec4(0.0); uint bestTrial=0u;
  vec2 onePlusEps=ff_add(vec2(1.0,0.0),vec2(1e-9,0.0));
  for(uint trial=firstTrial;trial<endTrial;++trial) {
    vec4 sum=vec4(0.0);
    if(transformDirection!=0u) {
      uint bin=trial==0u?0u:trial<=bankDepth?trial+bankDepth-1u:trial-bankDepth;
      sum=transformed[bin];
    } else for(uint age=0u;age<bankDepth;++age) {
      uint residualAt=36u+4u*(trial*8u+age);
      vec4 rotated=values[age];
      if(bankTrials>1u) rotated=cff_mul(rotated,vec4(readFF(residualAt),readFF(residualAt+2u)));
      sum=cff_add(sum,rotated);
    }
    vec2 sumPower=cff_norm2(sum);
    if(underflowed&&sumPower.x<=1e-12) { peak.state=2u; return peak; }
    if(pruneCoherence!=0u&&ff_lt(sumPower,rejectedPower)) continue;
    vec2 coherence=ff_div(sumPower,denominator);
    if(!ff_finite(sumPower)||!ff_finite(coherence)) { peak.state=2u; return peak; }
    if(closeCoherenceFF(coherence,minimum)||closeCoherenceFF(coherence,onePlusEps)) {
      peak.state=2u; return peak;
    }
    if(ff_lt(coherence,minimum)||ff_gt(coherence,onePlusEps)) continue;
    if(sumPower.x==0.0) continue;
    if(pathBest.x>=0.0&&closePowerFF(sumPower,pathBest)) { peak.state=2u; return peak; }
    if(ff_le(sumPower,pathBest)) continue;
    pathBest=sumPower; pathSum=sum; pathCoherence=coherence; bestTrial=trial;
  }
  if(pathBest.x<0.0) return peak;
  vec2 amplitude=ff_mul(ff_sqrt(ff_div_f32(pathBest,float(bankDepth))),scale);
  if(!ordinaryFF(amplitude)) { peak.state=2u; return peak; }
  vec2 uncertainty=ff_mul_f32(ff_add(vec2(1.0,0.0),ff_div(vec2(float(bankDepth),0.0),ff_sqrt(pathBest))),1.1368684e-13);
  peak.sum=pathSum; peak.coherence=pathCoherence; peak.scale=scale;
  peak.amplitude=amplitude; peak.uncertainty=uncertainty;
  peak.trial=bestTrial; peak.state=1u; peak.expShift=expShift;
  return peak;
}
bool acceptPath(PathResult peak,uint path,inout vec2 bestAmplitude,inout vec2 bestUncertainty,
    inout int bestExp,inout CellResult cellResult) {
  if(peak.state==2u) { cellResult.trialAndRepair|=0x80000000u; return false; }
  if(peak.state==0u) return true;
  vec2 amplitude=peak.amplitude, uncertainty=peak.uncertainty;
  if(bestAmplitude.x>0.0) {
    int dExp=peak.expShift-bestExp;
    if(dExp<-60) return true;
    if(dExp<=60) {
      vec2 cmpA=dExp<0?ff_mul_f32(amplitude,ldexp(1.0,dExp)):amplitude;
      vec2 cmpB=dExp>0?ff_mul_f32(bestAmplitude,ldexp(1.0,-dExp)):bestAmplitude;
      if(fastFp32==0u) {
        vec2 divisor=ff_max(cmpA,cmpB);
        vec2 a=ff_div(cmpA,divisor), best=ff_div(cmpB,divisor);
        vec2 bound=ff_add(ff_mul(a,uncertainty),ff_mul(best,bestUncertainty));
        if(ff_le(ff_abs(ff_sub(a,best)),bound)) { cellResult.trialAndRepair|=0x80000000u; return false; }
      }
      if(ff_le(cmpA,cmpB)) return true;
    }
  }
  vec4 result=cff_mul_real(cff_div_real(peak.sum,readFF(2u)),peak.scale);
  uvec2 ampBits, reBits, imBits;
  if(!shiftedFFOrdinary(amplitude,peak.expShift,ampBits)||
     !shiftedFFOrdinary(result.xy,peak.expShift,reBits)||
     !shiftedFFOrdinary(result.zw,peak.expShift,imBits)) {
    cellResult.trialAndRepair|=0x80000000u; return false;
  }
  bestAmplitude=amplitude; bestUncertainty=uncertainty; bestExp=peak.expShift;
  cellResult.amplitude=result; cellResult.coherence=ff_min(vec2(1.0,0.0),peak.coherence);
  cellResult.path=path; cellResult.trialAndRepair=peak.trial; cellResult.expShift=peak.expShift;
  return true;
}
void exactCell(uint cell,uint guide,uint selectedPath,uint selectedTrial,inout CellResult cellResult) {
  uint row=cell/p.columns;
  vec2 bestAmplitude=vec2(0.0), bestUncertainty=vec2(0.0);
  int bestExp=0;
  uint firstPath=selectedPath==0xffffffffu?readU(556u+row):selectedPath;
  uint endPath=selectedPath==0xffffffffu?readU(557u+row):selectedPath+1u;
  uint firstTrial=selectedPath==0xffffffffu?0u:selectedTrial;
  uint endTrial=selectedPath==0xffffffffu?bankTrials:selectedTrial+1u;
  if(selectedPath==0xffffffffu&&readU(553u)==2u) {
    int delay=int(guide<<24u)>>24,doppler=int(guide<<16u)>>24;
    uint column=cell%p.columns,limit=endPath;
    while(firstPath<limit) {
      uint middle=firstPath+(limit-firstPath)/2u,b=p.pathBase+middle*54u;
      int pathDoppler=int(readU(b+3u)),pathDelay=int(readU(b+2u));
      bool before=pathDoppler<doppler||(pathDoppler==doppler&&
        (pathDelay<delay||(pathDelay==delay&&readU(b+1u)<=column)));
      if(before) firstPath=middle+1u; else limit=middle;
    }
    if(firstPath==endPath) return;
    uint b=p.pathBase+firstPath*54u;
    if(int(readU(b+3u))!=doppler||int(readU(b+2u))!=delay||
        column<readU(b)||column>=readU(b+1u)) return;
    endPath=firstPath+1u;
  }
  for(uint path=firstPath;path<endPath;++path) {
    PathResult peak=exactPath(cell,guide,path,firstTrial,endTrial);
    if(!acceptPath(peak,path,bestAmplitude,bestUncertainty,bestExp,cellResult)) return;
  }
}
void parallelCell(uint cell,uint guide,bool valid,inout CellResult cellResult) {
  uint cellsPerGroup=128u/pathLanes;
  uint lane=gl_LocalInvocationIndex/cellsPerGroup,localCell=gl_LocalInvocationIndex%cellsPerGroup;
  uint firstPath=0u,endPath=0u;
  if(valid) { firstPath=readU(556u+cell/p.columns); endPath=readU(557u+cell/p.columns); }
  vec2 bestAmplitude=vec2(0.0), bestUncertainty=vec2(0.0);
  int bestExp=0;
  if(lane==0u) stoppedCells[localCell]=0u;
  barrier();
  for(uint offset=0u;offset<p.maximumPaths;offset+=pathLanes) {
    uint path=firstPath+offset+lane;
    PathResult peak=PathResult(vec4(0.0),vec2(0.0),vec2(0.0),vec2(0.0),vec2(0.0),0u,0u,0);
    if(valid&&stoppedCells[localCell]==0u&&path<endPath)
      peak=exactPath(cell,guide,path,0u,bankTrials);
    pathResults[gl_LocalInvocationIndex]=peak;
    barrier();
    if(lane==0u&&valid&&stoppedCells[localCell]==0u) {
      for(uint next=0u;next<pathLanes&&firstPath+offset+next<endPath;++next) {
        if(!acceptPath(pathResults[gl_LocalInvocationIndex+next*cellsPerGroup],firstPath+offset+next,
            bestAmplitude,bestUncertainty,bestExp,cellResult)) { stoppedCells[localCell]=1u; break; }
      }
    }
    barrier();
  }
}
void fastFp32Cell(uint cell,uint guide,uint outputAt) {
  uint row=cell/p.columns, column=cell%p.columns;
  uint firstPath=readU(556u+row), endPath=readU(557u+row);
  if(readU(553u)==2u) {
    int delay=int(guide<<24u)>>24, doppler=int(guide<<16u)>>24;
    uint limit=endPath;
    while(firstPath<limit) {
      uint middle=firstPath+(limit-firstPath)/2u, b=p.pathBase+middle*54u;
      int pathDoppler=int(readU(b+3u)), pathDelay=int(readU(b+2u));
      bool before=pathDoppler<doppler||(pathDoppler==doppler&&
        (pathDelay<delay||(pathDelay==delay&&readU(b+1u)<=column)));
      if(before) firstPath=middle+1u; else limit=middle;
    }
    if(firstPath==endPath) {
      outWords[outputAt]=0u; outWords[outputAt+1u]=0u; outWords[outputAt+2u]=0u; outWords[outputAt+3u]=0u;
      outWords[outputAt+4u]=0u; outWords[outputAt+5u]=0u; outWords[outputAt+6u]=0xffffffffu; outWords[outputAt+7u]=0u;
      return;
    }
    uint b=p.pathBase+firstPath*54u;
    if(int(readU(b+3u))!=doppler||int(readU(b+2u))!=delay||column<readU(b)||column>=readU(b+1u)) {
      outWords[outputAt]=0u; outWords[outputAt+1u]=0u; outWords[outputAt+2u]=0u; outWords[outputAt+3u]=0u;
      outWords[outputAt+4u]=0u; outWords[outputAt+5u]=0u; outWords[outputAt+6u]=0xffffffffu; outWords[outputAt+7u]=0u;
      return;
    }
    endPath=firstPath+1u;
  }
  float minF=readF32(0u);
  uint transformDirection=readU(555u);
  uint hasGuide=readU(553u);
  uint hasBeams=readU(548u);
  uint beamBase=hasBeams!=0u?readU(549u):0u;
  float bestPowF=0.0, bestMag2F=0.0, bestScaleF=1.0, bestDenomF=1.0;
  vec2 bestSumF=vec2(0.0);
  uint bestPath=0xffffffffu, bestTrial=0u;
  bool repair=false;
  for(uint path=firstPath;path<endPath;++path) {
    uint b=p.pathBase+path*54u;
    if(column<readU(b)||column>=readU(b+1u)) continue;
    if(hasGuide!=0u&&((readU(b+2u)&255u)!=(guide&255u)||
       (readU(b+3u)&255u)!=((guide>>8u)&255u))) continue;
    vec2 vf[8]; float scaleF=0.0, powerF=0.0;
    bool compatible=true; uint newestBeam=0u;
    for(uint age=0u;age<bankDepth;++age) {
      uint sIdx=readU(b+14u+age)+uint(int(column)+int(readU(b+6u+age)));
      if(hasBeams!=0u) {
        uint beam=readU(beamBase+sIdx);
        if(age==0u) newestBeam=beam;
        if(beam==0u||beam!=newestBeam) { compatible=false; break; }
      }
      vec2 v=readSample32(p.sampleBase+sIdx);
      if(any(isnan(v))||any(isinf(v))) { repair=true; break; }
      vf[age]=v;
      scaleF=max(scaleF,max(abs(v.x),abs(v.y)));
    }
    if(repair) break;
    if(!compatible||scaleF==0.0) continue;
    float useScaleF=1.0;
    if(scaleF>=1e-15&&scaleF<=1e15) {
      for(uint age=0u;age<bankDepth;++age) powerF+=dot(vf[age],vf[age]);
    } else {
      useScaleF=scaleF;
      float invScaleF=1.0/scaleF;
      for(uint age=0u;age<bankDepth;++age) {
        vf[age]*=invScaleF;
        powerF+=dot(vf[age],vf[age]);
      }
    }
    if(hasGuide==0u&&phaseHoisted==0u) for(uint age=0u;age<bankDepth;++age) {
      uint phaseAt=b+22u+4u*age;
      vf[age]=multiplyF(vf[age],vec2(uintBitsToFloat(readU(phaseAt)),uintBitsToFloat(readU(phaseAt+1u))));
    }
    vec2 transformedF[16];
    if(transformDirection!=0u)
      canonicalTransformF(vf,transformDirection==1u?1.0:-1.0,transformedF);
    float pathBestF=-1.0;
    float denomF=float(bankDepth)*powerF, minPowF=minF*denomF, maxPowF=(1.0+1e-4)*denomF;
    if(isnan(denomF)||isinf(denomF)) { repair=true; break; }
    vec2 pathSumF=vec2(0.0); uint bestTrialF=0u;
    for(uint trial=0u;trial<bankTrials;++trial) {
      vec2 sumF=vec2(0.0);
      if(transformDirection!=0u) {
        uint bin=trial==0u?0u:trial<=bankDepth?trial+bankDepth-1u:trial-bankDepth;
        sumF=transformedF[bin];
      } else for(uint age=0u;age<bankDepth;++age) {
        uint residualAt=36u+4u*(trial*8u+age);
        vec2 rotated=vf[age];
        if(bankTrials>1u) rotated=multiplyF(rotated,vec2(readF32(residualAt),readF32(residualAt+2u)));
        sumF+=rotated;
      }
      float sumPowerF=dot(sumF,sumF);
      if(isnan(sumPowerF)||isinf(sumPowerF)) { repair=true; break; }
      if(sumPowerF<=0.0||sumPowerF<minPowF||sumPowerF>maxPowF||sumPowerF<=pathBestF) continue;
      pathBestF=sumPowerF; pathSumF=sumF; bestTrialF=trial;
    }
    if(repair) break;
    if(pathBestF<0.0) continue;
    if(minF>0.0) {
      float pathCoherenceF=pathBestF/denomF;
      if(isnan(pathCoherenceF)||isinf(pathCoherenceF)) { repair=true; break; }
      if(pathCoherenceF<minF||pathCoherenceF>1.0+1e-4) continue;
    }
    float candMag2=useScaleF==1.0?pathBestF:pathBestF*(useScaleF*useScaleF);
    bool isBetter;
    if(bestPath==0xffffffffu) {
      isBetter=true;
    } else if(useScaleF==1.0&&bestScaleF==1.0) {
      isBetter=pathBestF>bestPowF;
    } else if(candMag2>0.0&&!isinf(candMag2)&&bestMag2F>0.0&&!isinf(bestMag2F)) {
      isBetter=candMag2>bestMag2F;
    } else if(useScaleF>=bestScaleF) {
      float ir=bestScaleF/useScaleF;
      isBetter=pathBestF>bestPowF*(ir*ir);
    } else {
      float r=useScaleF/bestScaleF;
      isBetter=pathBestF*(r*r)>bestPowF;
    }
    if(isBetter) {
      bestPowF=pathBestF; bestMag2F=candMag2; bestSumF=pathSumF;
      bestScaleF=useScaleF; bestDenomF=denomF; bestPath=path; bestTrial=bestTrialF;
    }
  }
  if(repair) {
    outWords[outputAt]=0u; outWords[outputAt+1u]=0u; outWords[outputAt+2u]=0u; outWords[outputAt+3u]=0u;
    outWords[outputAt+4u]=0u; outWords[outputAt+5u]=0u; outWords[outputAt+6u]=bestPath; outWords[outputAt+7u]=bestTrial|0x80000000u;
    return;
  }
  if(bestPath==0xffffffffu) {
    outWords[outputAt]=0u; outWords[outputAt+1u]=0u; outWords[outputAt+2u]=0u; outWords[outputAt+3u]=0u;
    outWords[outputAt+4u]=0u; outWords[outputAt+5u]=0u; outWords[outputAt+6u]=0xffffffffu; outWords[outputAt+7u]=0u;
    return;
  }
  float bestCohF=min(1.0,bestPowF/bestDenomF);
  float winAmpF=sqrt(bestPowF)*bestScaleF;
  vec2 res=bestSumF*(bestScaleF/readF32(2u));
  if(isnan(bestCohF)||isinf(bestCohF)||isnan(winAmpF)||isinf(winAmpF)||any(isnan(res))||any(isinf(res))) {
    outWords[outputAt]=0u; outWords[outputAt+1u]=0u; outWords[outputAt+2u]=0u; outWords[outputAt+3u]=0u;
    outWords[outputAt+4u]=0u; outWords[outputAt+5u]=0u; outWords[outputAt+6u]=bestPath; outWords[outputAt+7u]=bestTrial|0x80000000u;
    return;
  }
  uvec2 rx=f64_bits_from_f32(res.x), ry=f64_bits_from_f32(res.y), rc=f64_bits_from_f32(bestCohF);
  outWords[outputAt]=rx.x; outWords[outputAt+1u]=rx.y;
  outWords[outputAt+2u]=ry.x; outWords[outputAt+3u]=ry.y;
  outWords[outputAt+4u]=rc.x; outWords[outputAt+5u]=rc.y;
  outWords[outputAt+6u]=bestPath; outWords[outputAt+7u]=bestTrial;
}
void main() {
  uint invocation=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
  uint outputCell=(invocation/128u)*(128u/pathLanes)+gl_LocalInvocationIndex%(128u/pathLanes);
  bool valid=outputCell<p.count;
  if(pathLanes==1u&&!valid) return;
  uint cell=valid?(readU(551u)!=0u?readU(readU(550u)+outputCell):outputCell):0u;
  uint outputAt=p.outputBase+outputCell*8u;
  uint guide=valid&&readU(553u)!=0u?readU(readU(552u)+cell):0u;
  if(fastFp32!=0u&&pathLanes==1u) {
    if((guide&0x10000u)==0u) fastFp32Cell(cell,guide,outputAt);
    else {
      outWords[outputAt]=0u; outWords[outputAt+1u]=0u; outWords[outputAt+2u]=0u; outWords[outputAt+3u]=0u;
      outWords[outputAt+4u]=0u; outWords[outputAt+5u]=0u; outWords[outputAt+6u]=0xffffffffu; outWords[outputAt+7u]=0u;
    }
    return;
  }
  CellResult cellResult=CellResult(vec4(0.0),vec2(0.0),0xffffffffu,0u,0);
  if(pathLanes>1u) {
    parallelCell(cell,guide,valid&&(guide&0x10000u)==0u,cellResult);
    if(!valid||gl_LocalInvocationIndex>=128u/pathLanes) return;
  } else if((guide&0x10000u)==0u) {
    uint winner,winnerTrial;
    if(allowScreening!=0u&&readU(554u)!=0u&&selectWinner(cell,guide,winner,winnerTrial)) {
      if(winner!=0xffffffffu) exactCell(cell,guide,winner,winnerTrial,cellResult);
    } else exactCell(cell,guide,0xffffffffu,0u,cellResult);
  }
  writeFFShifted(outputAt,cellResult.amplitude.xy,cellResult.expShift);
  writeFFShifted(outputAt+2u,cellResult.amplitude.zw,cellResult.expShift);
  writeFF(outputAt+4u,cellResult.coherence);
  outWords[outputAt+6u]=cellResult.path; outWords[outputAt+7u]=cellResult.trialAndRepair;
})glsl";
inline const char* const reductionShader = reductionShaderStr.c_str();

inline constexpr uint32_t fusedHeaderWords = 128, fusedPathWords = 36;
struct FusedReductionPush {
  uint32_t count, firstCell, cols, nDx, nDf, slotsPerRow, bankMask, partialBase, maxTilesPerBank;
  int32_t dx, df;
  uint32_t checkStamp;
};
static_assert(sizeof(FusedReductionPush) == 48);

inline const std::string fusedReductionShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint refinePhase=0u;
layout(constant_id=1) const uint phaseHoisted=0u;
layout(constant_id=2) const uint compactOut=0u;
layout(binding=0) readonly buffer FusedMeta { uint meta[]; };
layout(binding=1) readonly buffer Samples { uint sampleWords[]; };
layout(binding=2) writeonly buffer Out0 { uint out0[]; };
layout(binding=3) writeonly buffer Out1 { uint out1[]; };
layout(binding=4) writeonly buffer Out2 { uint out2[]; };
layout(binding=5) writeonly buffer Partials { vec4 partials[]; };
layout(binding=6) readonly buffer ActualStamp { uint sourceStamp[]; };
layout(binding=7) readonly buffer ExpectedStamp { uint expectedStamp[]; };
layout(binding=8) buffer Status { uint error; uint eligibility[]; };
layout(push_constant) uniform FusedParams {
  uint count, firstCell, cols, nDx, nDf, slotsPerRow, bankMask, partialBase, maxTilesPerBank;
  int dx, df;
  uint checkStamp;
} p;
)glsl") + float_float::glsl + R"glsl(
shared vec2 shM0[128], shM1[128], shM2[128];
vec2 readSample32(uint i) {
  return vec2(uintBitsToFloat(sampleWords[2u*i]), uintBitsToFloat(sampleWords[2u*i+1u]));
}
vec2 mulC(vec2 a, vec2 b) { return vec2(a.x*b.x - a.y*b.y, a.x*b.y + a.y*b.x); }
vec2 qTurn(vec2 v, float dir) { return vec2(-dir*v.y, dir*v.x); }
void padded4C(vec2 a, vec2 b, float dir, out vec2 bins[4]) {
  vec2 qb = qTurn(b, dir);
  bins[0] = a + b; bins[2] = a - b;
  bins[1] = a + qb; bins[3] = a - qb;
}
void padded8C(vec2 a, vec2 b, vec2 c, vec2 d, float dir, out vec2 bins[8]) {
  vec2 ev[4], od[4];
  padded4C(a, c, dir, ev); padded4C(b, d, dir, od);
  const float h = 0.7071067811865475;
  vec2 t1 = mulC(od[1], vec2(h, dir*h));
  vec2 t2 = qTurn(od[2], dir);
  vec2 t3 = mulC(od[3], vec2(-h, dir*h));
  bins[0] = ev[0] + od[0]; bins[4] = ev[0] - od[0];
  bins[1] = ev[1] + t1;    bins[5] = ev[1] - t1;
  bins[2] = ev[2] + t2;    bins[6] = ev[2] - t2;
  bins[3] = ev[3] + t3;    bins[7] = ev[3] - t3;
}
void checkTrial(vec2 sm, uint tr, float minP, float maxP,
                inout float pathBest, inout vec2 pathSum, inout uint bestTr, inout bool rep) {
  float sp = dot(sm, sm);
  if (isnan(sp) || isinf(sp)) { rep = true; return; }
  if (sp > 0.0 && sp >= minP && sp <= maxP &&
      (sp > pathBest || (sp == pathBest && tr < bestTr))) {
    pathBest = sp; pathSum = sm; bestTr = tr;
  }
}
bool betterCand(float pathBest, float sc, float candMag2,
                float bestPow, float bestSc, float bestMag2, uint bestPath) {
  if (bestPath == 0xffffffffu) return true;
  if (sc == 1.0 && bestSc == 1.0) return pathBest > bestPow;
  if (candMag2 > 0.0 && !isinf(candMag2) && bestMag2 > 0.0 && !isinf(bestMag2))
    return candMag2 > bestMag2;
  if (sc >= bestSc) {
    float ir = bestSc / sc;
    return pathBest > bestPow * (ir * ir);
  }
  float r = sc / bestSc;
  return pathBest * (r * r) > bestPow;
}
void writeZero0(uint cell) {
  if (compactOut != 0u) {
    uint at = 4u * cell;
    out0[at] = 0u; out0[at+1u] = 0u; out0[at+2u] = 0u; out0[at+3u] = 0u;
  } else {
    uint at = 14u * cell;
    for (uint k = 0u; k < 14u; ++k) out0[at+k] = 0u;
  }
}
void writeZero1(uint cell) {
  if (compactOut != 0u) {
    uint at = 4u * cell;
    out1[at] = 0u; out1[at+1u] = 0u; out1[at+2u] = 0u; out1[at+3u] = 0u;
  } else {
    uint at = 14u * cell;
    for (uint k = 0u; k < 14u; ++k) out1[at+k] = 0u;
  }
}
void writeZero2(uint cell) {
  if (compactOut != 0u) {
    uint at = 4u * cell;
    out2[at] = 0u; out2[at+1u] = 0u; out2[at+2u] = 0u; out2[at+3u] = 0u;
  } else {
    uint at = 14u * cell;
    for (uint k = 0u; k < 14u; ++k) out2[at+k] = 0u;
  }
}
bool finalizeMeta(uint bank, uint bestPath, uint bestTrial, float bestPow, float bestScale,
                  float bestDenom, vec2 bestSum, uint rowPathBase,
                  out vec2 res, out float coh, out uvec2 gainB, out float level) {
  res = vec2(0.0); coh = 0.0; gainB = uvec2(0u); level = 0.0;
  float invRoot = uintBitsToFloat(meta[3u + bank]);
  coh = min(1.0, bestPow / bestDenom);
  float winAmp = sqrt(bestPow) * bestScale;
  res = bestSum * (bestScale * invRoot);
  uint gb = rowPathBase + bestPath * 36u + 14u + 2u * bank;
  gainB = uvec2(meta[gb], meta[gb + 1u]);
  float gainF = f32_from_f64_bits(gainB);
  if (isnan(coh) || isinf(coh) || isnan(winAmp) || isinf(winAmp) ||
      any(isnan(res)) || any(isinf(res)) || !f64_bits_finite(gainB) || !(gainF > 0.0)) {
    atomicOr(error, 1u);
    return false;
  }
  float mag = winAmp * invRoot;
  if (isnan(mag) || isinf(mag)) {
    atomicOr(error, 1u);
    return false;
  }
  level = mag <= 0.0 ? -300.0 : max(-300.0, 10.0 * 0.3010299956639812 * log2(mag));
  return true;
}
void main() {
  uint lane = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  if (wg * 128u >= p.count) return;
  uint i = wg * 128u + lane;
  if (p.checkStamp != 0u && i == 0u) {
    for (uint k = 0u; k < 16u; ++k)
      if (sourceStamp[k] != expectedStamp[k]) atomicOr(error, 1u);
  }
  bool inRange = i < p.count;
  uint activeMask = p.bankMask & eligibility[0];
  bool do0 = (activeMask & 1u) != 0u;
  bool do1 = (activeMask & 2u) != 0u;
  bool do2 = (activeMask & 4u) != 0u;
  float level0 = 0.0, level1 = 0.0, level2 = 0.0;
  float valid0 = 0.0, valid1 = 0.0, valid2 = 0.0;

  if (inRange) {
    uint localRow = i / p.cols;
    uint col = i - localRow * p.cols;
    uint globalCell = p.firstCell + i;

    if (activeMask == 0u) {
      if ((p.bankMask & 1u) != 0u) writeZero0(globalCell);
      if ((p.bankMask & 2u) != 0u) writeZero1(globalCell);
      if ((p.bankMask & 4u) != 0u) writeZero2(globalCell);
    } else {
      uint rowSampleBase = localRow * p.slotsPerRow * p.cols;
      vec2 v0raw = readSample32(rowSampleBase + col);
      bool bad0 = any(isnan(v0raw)) || any(isinf(v0raw));
      float min0 = uintBitsToFloat(meta[0]), min1 = uintBitsToFloat(meta[1]), min2 = uintBitsToFloat(meta[2]);
      float dir0 = meta[6] == 1u ? 1.0 : -1.0;
      float dir1 = meta[7] == 1u ? 1.0 : -1.0;
      float dir2 = meta[8] == 1u ? 1.0 : -1.0;

      vec2 bestSum0 = vec2(0.0), bestSum1 = vec2(0.0), bestSum2 = vec2(0.0);
      float bestPow0 = 0.0, bestPow1 = 0.0, bestPow2 = 0.0;
      float bestMag20 = 0.0, bestMag21 = 0.0, bestMag22 = 0.0;
      float bestSc0 = 1.0, bestSc1 = 1.0, bestSc2 = 1.0;
      float bestDen0 = 1.0, bestDen1 = 1.0, bestDen2 = 1.0;
      uint bestPath0 = 0xffffffffu, bestPath1 = 0xffffffffu, bestPath2 = 0xffffffffu;
      uint bestTr0 = 0u, bestTr1 = 0u, bestTr2 = 0u;
      bool rep0 = false, rep1 = false, rep2 = false;

      uint motions = p.nDx * p.nDf;
      uint rowPathBase = 128u + localRow * motions * 36u;

      for (uint dfIdx = 0u; dfIdx < p.nDf; ++dfIdx) {
        for (uint dxIdx = 0u; dxIdx < p.nDx; ++dxIdx) {
          uint path = dfIdx * p.nDx + dxIdx;
          uint pb = rowPathBase + path * 36u;
          bool ok0 = do0 && !rep0 && col >= meta[pb]      && col < meta[pb+1u];
          bool ok1 = do1 && !rep1 && col >= meta[pb+2u]   && col < meta[pb+3u];
          bool ok2 = do2 && !rep2 && col >= meta[pb+4u]   && col < meta[pb+5u];
          if (!(ok0 || ok1 || ok2)) continue;
          if (bad0) {
            if (ok0) rep0 = true;
            if (ok1) rep1 = true;
            if (ok2) rep2 = true;
            continue;
          }
          vec2 v0 = v0raw;
          if (phaseHoisted == 0u)
            v0 = mulC(v0, vec2(uintBitsToFloat(meta[pb+20u]), uintBitsToFloat(meta[pb+21u])));
          vec2 v1 = readSample32(rowSampleBase + (1u + dfIdx) * p.cols + uint(int(col) + int(meta[pb+7u])));
          if (any(isnan(v1)) || any(isinf(v1))) {
            if (ok0) rep0 = true;
            if (ok1) rep1 = true;
            if (ok2) rep2 = true;
            continue;
          }
          if (phaseHoisted == 0u)
            v1 = mulC(v1, vec2(uintBitsToFloat(meta[pb+22u]), uintBitsToFloat(meta[pb+23u])));
          float s2 = max(max(abs(v0.x), abs(v0.y)), max(abs(v1.x), abs(v1.y)));
          vec2 sum2u = v0 + v1;
          float p2u = s2 <= 1e15 ? (dot(v0, v0) + dot(v1, v1)) : 0.0;

          if (ok0 && s2 > 0.0) {
            bool un0 = (s2 >= 1e-15 && s2 <= 1e15);
            float sc0 = un0 ? 1.0 : s2;
            vec2 a0 = un0 ? v0 : v0 * (1.0 / s2);
            vec2 a1 = un0 ? v1 : v1 * (1.0 / s2);
            float pow0 = un0 ? p2u : (dot(a0, a0) + dot(a1, a1));
            float denom0 = 2.0 * pow0;
            if (isnan(denom0) || isinf(denom0)) { rep0 = true; }
            else {
              float pathBest = -1.0; vec2 pathSum = vec2(0.0); uint bestTr = 0u;
              float minP = min0 * denom0, maxP = (1.0 + 1e-4) * denom0;
              if (refinePhase == 0u) {
                vec2 sm = un0 ? sum2u : (a0 + a1);
                checkTrial(sm, 0u, minP, maxP, pathBest, pathSum, bestTr, rep0);
              } else {
                vec2 q1 = qTurn(a1, dir0);
                checkTrial(a0 + a1, 0u, minP, maxP, pathBest, pathSum, bestTr, rep0);
                checkTrial(a0 - a1, 1u, minP, maxP, pathBest, pathSum, bestTr, rep0);
                checkTrial(a0 - q1, 2u, minP, maxP, pathBest, pathSum, bestTr, rep0);
                checkTrial(a0 + q1, 3u, minP, maxP, pathBest, pathSum, bestTr, rep0);
              }
              if (!rep0 && pathBest > 0.0) {
                bool pass0 = true;
                if (min0 > 0.0) {
                  float c0 = pathBest / denom0;
                  if (isnan(c0) || isinf(c0)) { rep0 = true; pass0 = false; }
                  else if (c0 < min0 || c0 > 1.0 + 1e-4) pass0 = false;
                }
                if (pass0) {
                  float cm2 = un0 ? pathBest : pathBest * (sc0 * sc0);
                  if (betterCand(pathBest, sc0, cm2, bestPow0, bestSc0, bestMag20, bestPath0)) {
                    bestPow0 = pathBest; bestMag20 = cm2; bestSum0 = pathSum;
                    bestSc0 = sc0; bestDen0 = denom0; bestPath0 = path; bestTr0 = bestTr;
                  }
                }
              }
            }
          }

          if (!(ok1 || ok2)) continue;
          vec2 v2 = readSample32(rowSampleBase + (1u + p.nDf + dfIdx) * p.cols + uint(int(col) + int(meta[pb+8u])));
          vec2 v3 = readSample32(rowSampleBase + (1u + 2u * p.nDf + dfIdx) * p.cols + uint(int(col) + int(meta[pb+9u])));
          if (any(isnan(v2)) || any(isinf(v2)) || any(isnan(v3)) || any(isinf(v3))) {
            if (ok1) rep1 = true;
            if (ok2) rep2 = true;
            continue;
          }
          if (phaseHoisted == 0u) {
            v2 = mulC(v2, vec2(uintBitsToFloat(meta[pb+24u]), uintBitsToFloat(meta[pb+25u])));
            v3 = mulC(v3, vec2(uintBitsToFloat(meta[pb+26u]), uintBitsToFloat(meta[pb+27u])));
          }
          float s4 = max(s2, max(max(abs(v2.x), abs(v2.y)), max(abs(v3.x), abs(v3.y))));
          vec2 sum4u = sum2u + v2 + v3;
          float p4u = s4 <= 1e15 ? (p2u + dot(v2, v2) + dot(v3, v3)) : 0.0;

          if (ok1 && s4 > 0.0) {
            bool un1 = (s4 >= 1e-15 && s4 <= 1e15);
            float sc1 = un1 ? 1.0 : s4;
            float inv1 = un1 ? 1.0 : (1.0 / s4);
            vec2 a0 = un1 ? v0 : v0 * inv1;
            vec2 a1 = un1 ? v1 : v1 * inv1;
            vec2 a2 = un1 ? v2 : v2 * inv1;
            vec2 a3 = un1 ? v3 : v3 * inv1;
            float pow1 = un1 ? p4u : (dot(a0, a0) + dot(a1, a1) + dot(a2, a2) + dot(a3, a3));
            float denom1 = 4.0 * pow1;
            if (isnan(denom1) || isinf(denom1)) { rep1 = true; }
            else {
              float pathBest = -1.0; vec2 pathSum = vec2(0.0); uint bestTr = 0u;
              float minP = min1 * denom1, maxP = (1.0 + 1e-4) * denom1;
              if (refinePhase == 0u) {
                vec2 sm = un1 ? sum4u : (a0 + a1 + a2 + a3);
                checkTrial(sm, 0u, minP, maxP, pathBest, pathSum, bestTr, rep1);
              } else {
                vec2 ev[4], od[4];
                padded4C(a0, a2, dir1, ev); padded4C(a1, a3, dir1, od);
                const float h = 0.7071067811865475;
                vec2 t1 = mulC(od[1], vec2(h, dir1*h));
                vec2 t2 = qTurn(od[2], dir1);
                vec2 t3 = mulC(od[3], vec2(-h, dir1*h));
                checkTrial(ev[0] + od[0], 0u, minP, maxP, pathBest, pathSum, bestTr, rep1);
                checkTrial(ev[0] - od[0], 1u, minP, maxP, pathBest, pathSum, bestTr, rep1);
                checkTrial(ev[1] + t1,    5u, minP, maxP, pathBest, pathSum, bestTr, rep1);
                checkTrial(ev[1] - t1,    2u, minP, maxP, pathBest, pathSum, bestTr, rep1);
                checkTrial(ev[2] + t2,    6u, minP, maxP, pathBest, pathSum, bestTr, rep1);
                checkTrial(ev[2] - t2,    3u, minP, maxP, pathBest, pathSum, bestTr, rep1);
                checkTrial(ev[3] + t3,    7u, minP, maxP, pathBest, pathSum, bestTr, rep1);
                checkTrial(ev[3] - t3,    4u, minP, maxP, pathBest, pathSum, bestTr, rep1);
              }
              if (!rep1 && pathBest > 0.0) {
                bool pass1 = true;
                if (min1 > 0.0) {
                  float c1 = pathBest / denom1;
                  if (isnan(c1) || isinf(c1)) { rep1 = true; pass1 = false; }
                  else if (c1 < min1 || c1 > 1.0 + 1e-4) pass1 = false;
                }
                if (pass1) {
                  float cm2 = un1 ? pathBest : pathBest * (sc1 * sc1);
                  if (betterCand(pathBest, sc1, cm2, bestPow1, bestSc1, bestMag21, bestPath1)) {
                    bestPow1 = pathBest; bestMag21 = cm2; bestSum1 = pathSum;
                    bestSc1 = sc1; bestDen1 = denom1; bestPath1 = path; bestTr1 = bestTr;
                  }
                }
              }
            }
          }

          if (!ok2) continue;
          vec2 v4 = readSample32(rowSampleBase + (1u + 3u * p.nDf + dfIdx) * p.cols + uint(int(col) + int(meta[pb+10u])));
          vec2 v5 = readSample32(rowSampleBase + (1u + 4u * p.nDf + dfIdx) * p.cols + uint(int(col) + int(meta[pb+11u])));
          vec2 v6 = readSample32(rowSampleBase + (1u + 5u * p.nDf + dfIdx) * p.cols + uint(int(col) + int(meta[pb+12u])));
          vec2 v7 = readSample32(rowSampleBase + (1u + 6u * p.nDf + dfIdx) * p.cols + uint(int(col) + int(meta[pb+13u])));
          if (any(isnan(v4)) || any(isinf(v4)) || any(isnan(v5)) || any(isinf(v5)) ||
              any(isnan(v6)) || any(isinf(v6)) || any(isnan(v7)) || any(isinf(v7))) {
            rep2 = true; continue;
          }
          if (phaseHoisted == 0u) {
            v4 = mulC(v4, vec2(uintBitsToFloat(meta[pb+28u]), uintBitsToFloat(meta[pb+29u])));
            v5 = mulC(v5, vec2(uintBitsToFloat(meta[pb+30u]), uintBitsToFloat(meta[pb+31u])));
            v6 = mulC(v6, vec2(uintBitsToFloat(meta[pb+32u]), uintBitsToFloat(meta[pb+33u])));
            v7 = mulC(v7, vec2(uintBitsToFloat(meta[pb+34u]), uintBitsToFloat(meta[pb+35u])));
          }
          float s8 = max(s4, max(max(max(abs(v4.x), abs(v4.y)), max(abs(v5.x), abs(v5.y))),
                                 max(max(abs(v6.x), abs(v6.y)), max(abs(v7.x), abs(v7.y)))));
          if (s8 > 0.0) {
            bool un2 = (s8 >= 1e-15 && s8 <= 1e15);
            float sc2 = un2 ? 1.0 : s8;
            float inv2 = un2 ? 1.0 : (1.0 / s8);
            vec2 a0 = un2 ? v0 : v0 * inv2;
            vec2 a1 = un2 ? v1 : v1 * inv2;
            vec2 a2 = un2 ? v2 : v2 * inv2;
            vec2 a3 = un2 ? v3 : v3 * inv2;
            vec2 a4 = un2 ? v4 : v4 * inv2;
            vec2 a5 = un2 ? v5 : v5 * inv2;
            vec2 a6 = un2 ? v6 : v6 * inv2;
            vec2 a7 = un2 ? v7 : v7 * inv2;
            float pow2 = un2 ? (p4u + dot(v4, v4) + dot(v5, v5) + dot(v6, v6) + dot(v7, v7))
                             : (dot(a0, a0) + dot(a1, a1) + dot(a2, a2) + dot(a3, a3) +
                                dot(a4, a4) + dot(a5, a5) + dot(a6, a6) + dot(a7, a7));
            float denom2 = 8.0 * pow2;
            if (isnan(denom2) || isinf(denom2)) { rep2 = true; }
            else {
              float pathBest = -1.0; vec2 pathSum = vec2(0.0); uint bestTr = 0u;
              float minP = min2 * denom2, maxP = (1.0 + 1e-4) * denom2;
              if (refinePhase == 0u) {
                vec2 sm = un2 ? (sum4u + v4 + v5 + v6 + v7) : (a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7);
                checkTrial(sm, 0u, minP, maxP, pathBest, pathSum, bestTr, rep2);
              } else {
                vec2 ev[8], od[8];
                padded8C(a0, a2, a4, a6, dir2, ev); padded8C(a1, a3, a5, a7, dir2, od);
                const float h = 0.7071067811865475, c = 0.9238795325112868, s = 0.3826834323650898;
                vec2 t;
                t = od[0];                            checkTrial(ev[0]+t,  0u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[0]-t, 1u, minP, maxP, pathBest, pathSum, bestTr, rep2);
                t = mulC(od[1], vec2( c, dir2*s));    checkTrial(ev[1]+t,  9u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[1]-t, 2u, minP, maxP, pathBest, pathSum, bestTr, rep2);
                t = mulC(od[2], vec2( h, dir2*h));    checkTrial(ev[2]+t, 10u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[2]-t, 3u, minP, maxP, pathBest, pathSum, bestTr, rep2);
                t = mulC(od[3], vec2( s, dir2*c));    checkTrial(ev[3]+t, 11u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[3]-t, 4u, minP, maxP, pathBest, pathSum, bestTr, rep2);
                t = qTurn(od[4], dir2);               checkTrial(ev[4]+t, 12u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[4]-t, 5u, minP, maxP, pathBest, pathSum, bestTr, rep2);
                t = mulC(od[5], vec2(-s, dir2*c));    checkTrial(ev[5]+t, 13u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[5]-t, 6u, minP, maxP, pathBest, pathSum, bestTr, rep2);
                t = mulC(od[6], vec2(-h, dir2*h));    checkTrial(ev[6]+t, 14u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[6]-t, 7u, minP, maxP, pathBest, pathSum, bestTr, rep2);
                t = mulC(od[7], vec2(-c, dir2*s));    checkTrial(ev[7]+t, 15u, minP, maxP, pathBest, pathSum, bestTr, rep2); checkTrial(ev[7]-t, 8u, minP, maxP, pathBest, pathSum, bestTr, rep2);
              }
              if (!rep2 && pathBest > 0.0) {
                bool pass2 = true;
                if (min2 > 0.0) {
                  float c2 = pathBest / denom2;
                  if (isnan(c2) || isinf(c2)) { rep2 = true; pass2 = false; }
                  else if (c2 < min2 || c2 > 1.0 + 1e-4) pass2 = false;
                }
                if (pass2) {
                  float cm2 = un2 ? pathBest : pathBest * (sc2 * sc2);
                  if (betterCand(pathBest, sc2, cm2, bestPow2, bestSc2, bestMag22, bestPath2)) {
                    bestPow2 = pathBest; bestMag22 = cm2; bestSum2 = pathSum;
                    bestSc2 = sc2; bestDen2 = denom2; bestPath2 = path; bestTr2 = bestTr;
                  }
                }
              }
            }
          }
        }
      }

      // Emit Bank 0
      if ((p.bankMask & 1u) != 0u) {
        if (!do0 || rep0 || bestPath0 == 0xffffffffu) {
          if (rep0) atomicOr(error, 1u);
          writeZero0(globalCell);
        } else {
          vec2 res; float coh, lv; uvec2 gainB;
          if (!finalizeMeta(0u, bestPath0, bestTr0, bestPow0, bestSc0, bestDen0, bestSum0, rowPathBase, res, coh, gainB, lv)) {
            writeZero0(globalCell);
          } else {
            level0 = lv; valid0 = 1.0;
            int dxv = int(bestPath0 % p.nDx) - p.dx, dfv = int(bestPath0 / p.nDx) - p.df;
            if (compactOut != 0u) {
              uint at = 4u * globalCell;
              out0[at] = floatBitsToUint(res.x); out0[at+1u] = floatBitsToUint(res.y);
              out0[at+2u] = (uint(dxv)&0xffu) | ((uint(dfv)&0xffu)<<8u) | (bestTr0<<16u);
              out0[at+3u] = 1u;
            } else {
              uint at = 14u * globalCell, hzOff = 12u + 2u * bestTr0;
              uvec2 rx = f64_bits_from_f32(res.x), ry = f64_bits_from_f32(res.y), rc = f64_bits_from_f32(coh);
              out0[at]=rx.x; out0[at+1u]=rx.y; out0[at+2u]=ry.x; out0[at+3u]=ry.y;
              out0[at+4u]=rc.x; out0[at+5u]=rc.y; out0[at+6u]=meta[hzOff]; out0[at+7u]=meta[hzOff+1u];
              out0[at+8u]=gainB.x; out0[at+9u]=gainB.y; out0[at+10u]=uint(dxv); out0[at+11u]=uint(dfv);
              out0[at+12u]=1u; out0[at+13u]=0u;
            }
          }
        }
      }
      // Emit Bank 1
      if ((p.bankMask & 2u) != 0u) {
        if (!do1 || rep1 || bestPath1 == 0xffffffffu) {
          if (rep1) atomicOr(error, 1u);
          writeZero1(globalCell);
        } else {
          vec2 res; float coh, lv; uvec2 gainB;
          if (!finalizeMeta(1u, bestPath1, bestTr1, bestPow1, bestSc1, bestDen1, bestSum1, rowPathBase, res, coh, gainB, lv)) {
            writeZero1(globalCell);
          } else {
            level1 = lv; valid1 = 1.0;
            int dxv = int(bestPath1 % p.nDx) - p.dx, dfv = int(bestPath1 / p.nDx) - p.df;
            if (compactOut != 0u) {
              uint at = 4u * globalCell;
              out1[at] = floatBitsToUint(res.x); out1[at+1u] = floatBitsToUint(res.y);
              out1[at+2u] = (uint(dxv)&0xffu) | ((uint(dfv)&0xffu)<<8u) | (bestTr1<<16u);
              out1[at+3u] = 1u;
            } else {
              uint at = 14u * globalCell, hzOff = 12u + 32u + 2u * bestTr1;
              uvec2 rx = f64_bits_from_f32(res.x), ry = f64_bits_from_f32(res.y), rc = f64_bits_from_f32(coh);
              out1[at]=rx.x; out1[at+1u]=rx.y; out1[at+2u]=ry.x; out1[at+3u]=ry.y;
              out1[at+4u]=rc.x; out1[at+5u]=rc.y; out1[at+6u]=meta[hzOff]; out1[at+7u]=meta[hzOff+1u];
              out1[at+8u]=gainB.x; out1[at+9u]=gainB.y; out1[at+10u]=uint(dxv); out1[at+11u]=uint(dfv);
              out1[at+12u]=1u; out1[at+13u]=0u;
            }
          }
        }
      }
      // Emit Bank 2
      if ((p.bankMask & 4u) != 0u) {
        if (!do2 || rep2 || bestPath2 == 0xffffffffu) {
          if (rep2) atomicOr(error, 1u);
          writeZero2(globalCell);
        } else {
          vec2 res; float coh, lv; uvec2 gainB;
          if (!finalizeMeta(2u, bestPath2, bestTr2, bestPow2, bestSc2, bestDen2, bestSum2, rowPathBase, res, coh, gainB, lv)) {
            writeZero2(globalCell);
          } else {
            level2 = lv; valid2 = 1.0;
            int dxv = int(bestPath2 % p.nDx) - p.dx, dfv = int(bestPath2 / p.nDx) - p.df;
            if (compactOut != 0u) {
              uint at = 4u * globalCell;
              out2[at] = floatBitsToUint(res.x); out2[at+1u] = floatBitsToUint(res.y);
              out2[at+2u] = (uint(dxv)&0xffu) | ((uint(dfv)&0xffu)<<8u) | (bestTr2<<16u);
              out2[at+3u] = 1u;
            } else {
              uint at = 14u * globalCell, hzOff = 12u + 64u + 2u * bestTr2;
              uvec2 rx = f64_bits_from_f32(res.x), ry = f64_bits_from_f32(res.y), rc = f64_bits_from_f32(coh);
              out2[at]=rx.x; out2[at+1u]=rx.y; out2[at+2u]=ry.x; out2[at+3u]=ry.y;
              out2[at+4u]=rc.x; out2[at+5u]=rc.y; out2[at+6u]=meta[hzOff]; out2[at+7u]=meta[hzOff+1u];
              out2[at+8u]=gainB.x; out2[at+9u]=gainB.y; out2[at+10u]=uint(dxv); out2[at+11u]=uint(dfv);
              out2[at+12u]=1u; out2[at+13u]=0u;
            }
          }
        }
      }
    }
  }

  if ((p.bankMask & 1u) != 0u) shM0[lane] = vec2(level0, valid0);
  if ((p.bankMask & 2u) != 0u) shM1[lane] = vec2(level1, valid1);
  if ((p.bankMask & 4u) != 0u) shM2[lane] = vec2(level2, valid2);
  barrier();
  for (uint s = 64u; s > 0u; s >>= 1u) {
    if (lane < s) {
      if ((p.bankMask & 1u) != 0u) shM0[lane] += shM0[lane + s];
      if ((p.bankMask & 2u) != 0u) shM1[lane] += shM1[lane + s];
      if ((p.bankMask & 4u) != 0u) shM2[lane] += shM2[lane + s];
    }
    barrier();
  }
  if (lane == 0u) {
    uint dst = p.partialBase + wg;
    if ((p.bankMask & 1u) != 0u) partials[dst] = vec4(ff_from_f32(shM0[0].x), ff_from_f32(shM0[0].y));
    if ((p.bankMask & 2u) != 0u) partials[p.maxTilesPerBank + dst] = vec4(ff_from_f32(shM1[0].x), ff_from_f32(shM1[0].y));
    if ((p.bankMask & 4u) != 0u) partials[2u * p.maxTilesPerBank + dst] = vec4(ff_from_f32(shM2[0].x), ff_from_f32(shM2[0].y));
  }
})glsl";
inline const char* const fusedReductionShader = fusedReductionShaderStr.c_str();
} // namespace blah2::integration::coherent_gpu
