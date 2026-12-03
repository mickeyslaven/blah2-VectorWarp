#pragma once
namespace blah2::integration::coherent_gpu {
inline constexpr char portableReductionShader[]=R"glsl(#version 450
#extension GL_EXT_spirv_intrinsics : require
spirv_execution_mode(extensions=["SPV_KHR_float_controls"], capabilities=[4467], 4462, 32);
spirv_execution_mode(extensions=["SPV_KHR_float_controls"], capabilities=[4466], 4461, 32);
layout(local_size_x=128) in;
layout(constant_id=0) const uint bankDepth=2u;
layout(constant_id=1) const uint bankTrials=1u;
layout(constant_id=2) const uint allowScreening=0u;
layout(constant_id=3) const uint pruneCoherence=1u;
layout(constant_id=4) const uint pathLanes=1u;
layout(binding=0) readonly buffer Metadata { uint m[]; };
layout(binding=1) readonly buffer Samples { uvec4 sampleWords[]; };
layout(binding=2) writeonly buffer Results { uint outWords[]; };
layout(push_constant) uniform Parameters {
  uint count; uint columns; uint depth; uint trials; uint pathBase;
  uint metadataBase; uint sampleBase; uint outputBase; uint maximumPaths;
  uint minLo,minPast,upperLo,upperPast,firstValid,pastValid;
} p;
// Path/trial metadata is immutable on the host. Publish only the numerical
// result and its exact identity, once, after all ordered decisions finish.
struct CellResult { vec2 amplitude; float coherence; uint path; uint trialAndRepair; };
// state: 0 skipped, 1 candidate, 2 unconditional numerical repair. The final
// result is deliberately NOT formed here: only an ordered winning path may
// trigger its nonordinary-component check. Shared storage is workgroup-bounded.
struct PathResult {
  vec2 sum; float coherence; float scale; float amplitude; float uncertainty;
  uint trial; uint state;
};
shared PathResult pathResults[128];
shared uint stoppedCells[128];
uint readU(uint at) { return m[p.metadataBase+at]; }
// All admitted source values are finite native single or normal binary64 that
// round to a normal binary32 value. Refuse a narrower range before inference.
float narrowWord(uvec2 w) {
  uint sign=w.y&0x80000000u, e=(w.y>>20u)&2047u, m=w.y&0xfffffu;
  if((w.x|(w.y&0x7fffffffu))==0u)return uintBitsToFloat(sign);
  if(e<897u||e>1150u)return uintBitsToFloat(0x7fc00000u);
  uint mag=((e-896u)<<23u)|(m<<3u)|(w.x>>29u);
  uint remainder=w.x&0x1fffffffu;
  if(remainder>0x10000000u || (remainder==0x10000000u && (mag&1u)!=0u))++mag;
  return uintBitsToFloat(sign|mag);
}
float readD(uint at){return narrowWord(uvec2(readU(at),readU(at+1u)));}
vec2 sampleAt(uint at){uvec4 w=sampleWords[at];return vec2(narrowWord(w.xy),narrowWord(w.zw));}
void writeD(uint at,float x){
  uint bits=floatBitsToUint(x),e=(bits>>23u)&255u,m=bits&0x7fffffu;
  uint sign=bits&0x80000000u;
  if(e==0u && m==0u){outWords[at]=0u;outWords[at+1u]=sign;return;}
  uint low=m<<29u,hi=m>>3u,power=e==255u?2047u:e+896u;
  if(e==0u){
    uint k=uint(findMSB(m)),shift=52u-k,rest=m-(1u<<k);power=k+874u;
    if(shift>=32u){hi=rest<<(shift-32u);low=0u;}else{low=rest<<shift;hi=rest>>(32u-shift);}
  }
  outWords[at]=low;outWords[at+1u]=sign|(power<<20u)|hi;
}
bool finiteD(float x) { return !isnan(x) && !isinf(x); }
bool ordinary(float x) { return finiteD(x) && (x==0.0 || abs(x)>=1.1754943508222875e-38); }
bool closeCoherence(float a, float b) {
  return abs(a-b)<=1.1368683772161603e-13*float(bankDepth)*max(1.0,max(abs(a),abs(b)));
}
bool closePower(float a, float b) {
  return abs(a-b)<=1.1368683772161603e-13*max(float(bankDepth*bankDepth),max(abs(a),abs(b)));
}
vec2 multiply(vec2 a,vec2 b) {
  precise float re=a.x*b.x-a.y*b.y;
  precise float im=a.x*b.y+a.y*b.x;
  return vec2(re,im);
}
void butterfly(vec2 even,vec2 odd,out vec2 lower,out vec2 upper) {
  precise vec2 sum=even+odd,difference=even-odd;
  lower=sum; upper=difference;
}
vec2 quarterTurn(vec2 value,float direction) {
  return vec2(-direction*value.y,direction*value.x);
}
// Radix-2 transforms are explicitly unrolled. Their first butterflies pair
// each input with a known padded zero, so no arithmetic or loads are needed
// for that stage. Direction +1 is FFTW_BACKWARD, -1 is FFTW_FORWARD.
void padded4(vec2 a,vec2 b,float direction,out vec2 bins[4]) {
  butterfly(a,b,bins[0],bins[2]);
  butterfly(a,quarterTurn(b,direction),bins[1],bins[3]);
}
void padded8(vec2 a,vec2 b,vec2 c,vec2 d,float direction,out vec2 bins[8]) {
  precise vec2 even[4],odd[4];
  padded4(a,c,direction,even); padded4(b,d,direction,odd);
  const float h=0.707106781186547524400844362104849039;
  butterfly(even[0],odd[0],bins[0],bins[4]);
  butterfly(even[1],multiply(odd[1],vec2(h,direction*h)),bins[1],bins[5]);
  butterfly(even[2],quarterTurn(odd[2],direction),bins[2],bins[6]);
  butterfly(even[3],multiply(odd[3],vec2(-h,direction*h)),bins[3],bins[7]);
}
void canonicalTransform(vec2 values[8],float direction,out vec2 bins[16]) {
  if(bankDepth==2u) {
    precise vec2 small[4]; padded4(values[0],values[1],direction,small);
    bins[0]=small[0]; bins[1]=small[1]; bins[2]=small[2]; bins[3]=small[3];
  } else if(bankDepth==4u) {
    precise vec2 small[8]; padded8(values[0],values[1],values[2],values[3],direction,small);
    bins[0]=small[0]; bins[1]=small[1]; bins[2]=small[2]; bins[3]=small[3];
    bins[4]=small[4]; bins[5]=small[5]; bins[6]=small[6]; bins[7]=small[7];
  } else {
    precise vec2 even[8],odd[8];
    padded8(values[0],values[2],values[4],values[6],direction,even);
    padded8(values[1],values[3],values[5],values[7],direction,odd);
    const float h=0.707106781186547524400844362104849039;
    const float c=0.923879532511286756128183189396788287;
    const float s=0.382683432365089771728459984030398867;
    butterfly(even[0],odd[0],bins[0],bins[8]);
    butterfly(even[1],multiply(odd[1],vec2(c,direction*s)),bins[1],bins[9]);
    butterfly(even[2],multiply(odd[2],vec2(h,direction*h)),bins[2],bins[10]);
    butterfly(even[3],multiply(odd[3],vec2(s,direction*c)),bins[3],bins[11]);
    butterfly(even[4],quarterTurn(odd[4],direction),bins[4],bins[12]);
    butterfly(even[5],multiply(odd[5],vec2(-s,direction*c)),bins[5],bins[13]);
    butterfly(even[6],multiply(odd[6],vec2(-h,direction*h)),bins[6],bins[14]);
    butterfly(even[7],multiply(odd[7],vec2(-c,direction*s)),bins[7],bins[15]);
  }
}
PathResult exactPath(uint cell,uint guide,uint path,uint firstTrial,uint endTrial) {
    PathResult peak=PathResult(vec2(0.0),0.0,0.0,0.0,0.0,0u,0u);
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
        // No remaining age can repair an incompatible beam history. In the
        // selected-beam bank most long paths fail here; stop issuing source
        // loads immediately, before any phase or power arithmetic is done.
        if(beam==0u||beam!=newestBeam) { compatible=false; break; }
      }
    }
    if(!compatible) return peak;
    vec2 values[8];
    precise float scale=0.0,power=0.0;
    for(uint age=0u;age<bankDepth;++age) {
      values[age]=sampleAt(p.sampleBase+sourceIndex[age]);
      if(!ordinary(values[age].x)||!ordinary(values[age].y)) { peak.state=2u; return peak; }
      scale=max(scale,max(abs(values[age].x),abs(values[age].y)));
    }
    if(scale==0.0) return peak;
    for(uint age=0u;age<bankDepth;++age) {
      values[age]/=scale;
      if(!ordinary(values[age].x)||!ordinary(values[age].y)) { peak.state=2u; return peak; }
      power+=values[age].x*values[age].x+values[age].y*values[age].y;
    }
    // The path rotation is identical for every residual-phase trial. Keep
    // its precise multiply order, but evaluate it only once per source age.
    for(uint age=0u;age<bankDepth;++age) {
      uint phaseAt=b+22u+4u*age;
      values[age]=multiply(values[age],vec2(readD(phaseAt),readD(phaseAt+2u)));
    }
    uint transformDirection=readU(555u);
    precise vec2 transformed[16];
    if(transformDirection!=0u)
      canonicalTransform(values,transformDirection==1u?1.0:-1.0,transformed);
    precise float pathBest=-1.0,pathCoherence=0.0;
    precise float denominator=float(bankDepth)*power;
    // Normalization leaves at least one component exactly +/-1 and all
    // components <=1: depth <= denominator <= 2*depth^2. Below minimum<=1,
    // closeCoherence has the fixed tolerance 512*DBL_EPSILON*depth. Twice
    // that margin dominates rounding of this subtraction/product and of the
    // omitted division. A skipped trial is therefore finite and strictly
    // outside both threshold ambiguity envelopes. Every other trial keeps
    // the same division, trial ordering, tie checks, and published bits.

    vec2 pathSum=vec2(0.0); uint bestTrial=0u;
    for(uint trial=firstTrial;trial<endTrial;++trial) {
      precise vec2 sum=vec2(0.0);
      if(transformDirection!=0u) {
        // Preserve zero, negative endpoint..-1, then positive trial order.
        uint bin=trial==0u?0u:trial<=bankDepth?trial+bankDepth-1u:trial-bankDepth;
        sum=transformed[bin];
      } else for(uint age=0u;age<bankDepth;++age) {
        uint residualAt=36u+4u*(trial*8u+age);
        vec2 rotated=values[age];
        if(bankTrials>1u) rotated=multiply(rotated,vec2(readD(residualAt),readD(residualAt+2u)));
        sum+=rotated;
      }
      precise float sumPower=sum.x*sum.x+sum.y*sum.y;

      precise float coherence=sumPower/denominator;
      if(!finiteD(sumPower)||!finiteD(coherence)) { peak.state=2u; return peak; }
      uint cw=floatBitsToUint(coherence)&0x7fffffffu;
      if((cw>=p.minLo && cw<p.minPast)||(cw>=p.upperLo && cw<p.upperPast)){
        peak.state=2u; return peak;
      }
      if(cw<p.firstValid||cw>=p.pastValid)continue;
      if(sumPower==0.0) continue;
      // Equal/near-equal peaks can change their canonical FFTW winner by an
      // ULP. Return the whole request to the CPU, including exact power ties.
      if(pathBest>=0.0&&closePower(sumPower,pathBest)) { peak.state=2u; return peak; }
      if(sumPower<=pathBest) continue;
      pathBest=sumPower; pathSum=sum; pathCoherence=coherence; bestTrial=trial;
    }
    if(pathBest<0.0) return peak;
    precise float amplitude=sqrt(pathBest/float(bankDepth))*scale;
    if(!ordinary(amplitude)) { peak.state=2u; return peak; }
    precise float uncertainty=1.1368683772161603e-13*(1.0+float(bankDepth)/sqrt(pathBest));
    peak.sum=pathSum; peak.coherence=pathCoherence; peak.scale=scale;
    peak.amplitude=amplitude; peak.uncertainty=uncertainty;
    peak.trial=bestTrial; peak.state=1u;
    return peak;
}
bool acceptPath(PathResult peak,uint path,inout float bestAmplitude,inout float bestUncertainty,
    inout CellResult cellResult) {
    if(peak.state==2u) { cellResult.trialAndRepair|=0x80000000u; return false; }
    if(peak.state==0u) return true;
    precise float amplitude=peak.amplitude,uncertainty=peak.uncertainty;
    if(bestAmplitude>0.0) {
      float divisor=max(amplitude,bestAmplitude),a=amplitude/divisor,best=bestAmplitude/divisor;
      if(abs(a-best)<=a*uncertainty+best*bestUncertainty) { cellResult.trialAndRepair|=0x80000000u; return false; }
    }
    if(amplitude<=bestAmplitude) return true;
    precise vec2 result=(peak.sum/readD(2u))*peak.scale;
    if(!ordinary(result.x)||!ordinary(result.y)) { cellResult.trialAndRepair|=0x80000000u; return false; }
    bestAmplitude=amplitude; bestUncertainty=uncertainty;
    cellResult.amplitude=result; cellResult.coherence=min(1.0,peak.coherence);
    cellResult.path=path; cellResult.trialAndRepair=peak.trial;
    return true;
}
void exactCell(uint cell,uint guide,uint selectedPath,uint selectedTrial,inout CellResult cellResult) {
  uint row=cell/p.columns;
  precise float bestAmplitude=0.0,bestUncertainty=0.0;
  uint firstPath=selectedPath==0xffffffffu?readU(556u+row):selectedPath;
  uint endPath=selectedPath==0xffffffffu?readU(557u+row):selectedPath+1u;
  uint firstTrial=selectedPath==0xffffffffu?0u:selectedTrial;
  uint endTrial=selectedPath==0xffffffffu?bankTrials:selectedTrial+1u;
  if(selectedPath==0xffffffffu&&readU(553u)==2u) {
    // The validated canonical order is Doppler motion, delay motion, then
    // nonoverlapping column spans. A guide admits at most one such span;
    // locating it does not reorder floating-point work or omit a repair.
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
    if(!acceptPath(peak,path,bestAmplitude,bestUncertainty,cellResult)) return;
  }
}
void parallelCell(uint cell,uint guide,bool valid,inout CellResult cellResult) {
  // Neighboring lanes evaluate neighboring cells of the SAME path, retaining
  // coalesced immutable-history loads. Path lanes are strided by 16 cells.
  uint cellsPerGroup=128u/pathLanes;
  uint lane=gl_LocalInvocationIndex/cellsPerGroup,localCell=gl_LocalInvocationIndex%cellsPerGroup;
  uint firstPath=0u,endPath=0u;
  if(valid) { firstPath=readU(556u+cell/p.columns); endPath=readU(557u+cell/p.columns); }
  precise float bestAmplitude=0.0,bestUncertainty=0.0;
  if(lane==0u) stoppedCells[localCell]=0u;
  barrier();
  // Uniform rounds and barriers include padded, unsupported, and repaired
  // cells. Later speculative path records have no side effects and are never
  // folded after the first canonical repair. No tree max or OR is equivalent.
  for(uint offset=0u;offset<p.maximumPaths;offset+=pathLanes) {
    uint path=firstPath+offset+lane;
    PathResult peak=PathResult(vec2(0.0),0.0,0.0,0.0,0.0,0u,0u);
    if(valid&&stoppedCells[localCell]==0u&&path<endPath)
      peak=exactPath(cell,guide,path,0u,bankTrials);
    pathResults[gl_LocalInvocationIndex]=peak;
    barrier();
    if(lane==0u&&valid&&stoppedCells[localCell]==0u) {
      for(uint next=0u;next<pathLanes&&firstPath+offset+next<endPath;++next) {
        if(!acceptPath(pathResults[gl_LocalInvocationIndex+next*cellsPerGroup],firstPath+offset+next,
            bestAmplitude,bestUncertainty,cellResult)) { stoppedCells[localCell]=1u; break; }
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
  CellResult cellResult=CellResult(vec2(0.0),0.0,0xffffffffu,0u);
  uint guide=valid&&readU(553u)!=0u?readU(readU(552u)+cell):0u;
  if(pathLanes>1u) {
    parallelCell(cell,guide,valid&&(guide&0x10000u)==0u,cellResult);
    if(!valid||gl_LocalInvocationIndex>=128u/pathLanes) return;
  } else if((guide&0x10000u)==0u) {
    exactCell(cell,guide,0xffffffffu,0u,cellResult);
  }
  writeD(outputAt,cellResult.amplitude.x); writeD(outputAt+2u,cellResult.amplitude.y);
  writeD(outputAt+4u,cellResult.coherence);
  outWords[outputAt+6u]=cellResult.path; outWords[outputAt+7u]=cellResult.trialAndRepair;
})glsl";
}
