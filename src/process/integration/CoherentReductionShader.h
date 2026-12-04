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
void main() {
  uint invocation=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
  uint outputCell=(invocation/128u)*(128u/pathLanes)+gl_LocalInvocationIndex%(128u/pathLanes);
  bool valid=outputCell<p.count;
  if(pathLanes==1u&&!valid) return;
  uint cell=valid?(readU(551u)!=0u?readU(readU(550u)+outputCell):outputCell):0u;
  uint outputAt=p.outputBase+outputCell*8u;
  CellResult cellResult=CellResult(vec4(0.0),vec2(0.0),0xffffffffu,0u,0);
  uint guide=valid&&readU(553u)!=0u?readU(readU(552u)+cell):0u;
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
} // namespace blah2::integration::coherent_gpu
