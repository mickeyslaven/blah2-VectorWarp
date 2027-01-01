#pragma once
#include "GpuReferenceSpectrum.private.h"
#include "GpuSparseEcaCd.private.h"
#include "GpuPostprocess.private.h"
#include "GpuTracker.private.h"
#include "GpuCandidateMerge.private.h"
#include "process/ambiguity/BearingSteering.h"
#include "process/ambiguity/ResidentFusionWeights.h"
// Private captured-input arithmetic for the resident module, included after
// ClutterPipeline inside blah2's private namespace. Host work is immutable
// input/output byte copies, status checks and submission.
enum ResidentFrameStage : uint32_t {
  residentClutter = 2u,
  residentAmbiguity = 4u,
  residentFusion = 8u,
  residentCapturedReference = 16u,
  residentSpectrum = 32u,
  residentCapturedSupportedStages = 62u,
  residentMapDisplay = 64u,
  residentDetection = 128u,
  residentTracker = 256u
};
struct ResidentFrameConfig {
  GpuGeometry geometry{};
  uint32_t inputChannels=0;
  std::vector<uint32_t> surveillanceChannels;
  uint32_t correlation = 0;
  double sampleRate = 0;
  double middle = 0;
  struct Fusion {
    uint32_t mode = 0, beams = 0;
    double frequencyHz = 0, radiusM = 0, element0Rad = 0, elementStepRad = 0,
      directPathAzimuthRad = 0, directPathNullDb = 0;
    std::vector<std::complex<float>> manifoldResponses;
    std::vector<std::complex<float>> directResponse;
  } fusion;
  // Captured synthesis/dedicated selection, spectrum, clutter and ambiguity.
  // Display/detection/tracker are explicit additional stages.
  uint32_t stages = residentCapturedSupportedStages;
  // Private boundary tests may lower the batch ceiling; zero keeps automatic.
  // This never removes channels or changes any allocator limit.
  uint32_t clutterBatchLimit = 0;
  ReferenceSpectrumConfig reference;
  gpu_sparse_eca_cd::Config sparseEcaCd{};
  PostprocessConfig postprocess;
  TrackerConfig tracker;
  uint64_t replayMaxBytes=0;
  bool selectedComplex=false;
  bool realOnlyFused=false;
  bool publishPresentationMap=false;
};
struct ResidentFrameOutputs {
  // Original unshifted layout: channel, delay, Doppler (FP32 diagnostic maps).
  std::complex<float>* maps = nullptr;
  size_t mapCount = 0;
  // Published row-major shifted Doppler, delay; FP64 configured fusion.
  std::complex<double>* fused = nullptr;
  size_t fusedCount = 0;
  // Opt-in real-only fused output (VW_OPT_OUTPUT=1 on eligible 1-ch noncoherent route).
  double* fusedReal = nullptr;
  size_t fusedRealCount = 0;
  std::complex<double>* selectedComplex = nullptr;
  size_t selectedComplexCount = 0;
  // Optional diagnostics; candidates are invalid whenever finishResidentRadar is false.
  std::complex<double>* filtered = nullptr;
  size_t filteredCount = 0;
  std::complex<double>* tail = nullptr;
  size_t tailCount = 0;
  PostprocessOutputs postprocess;
  TrackerOutputs tracker;
  uint64_t trackerTimestamp=0,consumedInputSequence=0;
  uint64_t traceSequence=0,traceFirst=0,traceEpoch=0;
  uint32_t traceLane=0;
  struct ClutterEnergy { bool available=false; double refMean=0,preMean=0,postMean=0; };
  ClutterEnergy* clutterEnergy=nullptr;
  struct ClutterGuard { bool usedRaw=false; bool deltaValid=false; double deltaCcrDb=0; };
  ClutterGuard* clutterGuard=nullptr;
  struct FmHdMetrics {
    bool available=false, applied=false, detailed=false, hdPeakSnrValid=false;
    uint8_t activeSubbandMask=0;
    double analogAmVarBefore=0, analogAmVarAfter=0, hdPeakSnrDb=0;
  };
  FmHdMetrics* fmHdMetrics=nullptr;
  conditioning::AtscPilotReceipt::Words* atscPilot=nullptr;
};
namespace gpu_resident {
enum Status : uint32_t {
  error=0, referenceSamples=1, referenceLive=2, surveillanceSamples=3,
  subtractedSamples=4, surveillanceLive=5, shiftedCells=6, fusedCells=7,
  referenceEnergy=8, preClutterEnergy=9, postClutterEnergy=10,
  words=16
};
inline ResidentFrameOutputs::ClutterEnergy decodeClutterEnergy(const std::array<uint32_t,words>& s){
  ResidentFrameOutputs::ClutterEnergy out{};
  if(!s[surveillanceSamples]||!s[subtractedSamples])return out;
  float refE=0,preE=0,postE=0;
  std::memcpy(&refE,&s[referenceEnergy],sizeof(float));
  std::memcpy(&preE,&s[preClutterEnergy],sizeof(float));
  std::memcpy(&postE,&s[postClutterEnergy],sizeof(float));
  if(!std::isfinite(preE)||!std::isfinite(postE)||!(preE>0.0f)||postE<0.0f)return out;
  out.preMean=double(preE)/double(s[surveillanceSamples]);
  out.postMean=double(postE)/double(s[subtractedSamples]);
  if(s[referenceSamples]&&std::isfinite(refE)&&refE>0.0f)
    out.refMean=double(refE)/double(s[referenceSamples]);
  out.available=std::isfinite(out.preMean)&&std::isfinite(out.postMean)&&out.preMean>0.0;
  return out;
}
inline const char* energyReduceGlsl=R"glsl(
shared float wgEnergy[128];
void writeEnergyPartial(uint base,uint groups,float value){
 uint lane=gl_LocalInvocationID.x;
 wgEnergy[lane]=value;
 memoryBarrierShared();barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){if(lane<stride)wgEnergy[lane]+=wgEnergy[lane+stride];memoryBarrierShared();barrier();}
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 if(lane==0u&&wg<groups){float total=wgEnergy[0];partial[base+wg]=(total>0.0&&!isnan(total)&&!isinf(total))?total:0.0;}
}
)glsl";
inline constexpr char energyReduceSource[]=R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer EnergyPartials { float partial[]; };
layout(binding=1) buffer Status { uint s[]; };
layout(push_constant) uniform P { uint ignoredCount; uint partialCount; uint slot; uint unused; int ignored; } p;
shared float wgEnergy[128];
void main(){
 uint lane=gl_LocalInvocationID.x;
 float sum=0.0;
 for(uint i=lane;i<p.partialCount;i+=128u){
  float v=partial[i];
  if(v>0.0&&!isnan(v)&&!isinf(v))sum+=v;
 }
 wgEnergy[lane]=sum;
 memoryBarrierShared();barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){if(lane<stride)wgEnergy[lane]+=wgEnergy[lane+stride];memoryBarrierShared();barrier();}
 if(lane==0u){
  float total=wgEnergy[0];
  if(total>0.0&&!isnan(total)&&!isinf(total)){
   float prev=uintBitsToFloat(s[p.slot]);
   float next=(!isnan(prev)&&!isinf(prev)&&prev>=0.0)?(prev+total):total;
   if(!isnan(next)&&!isinf(next))s[p.slot]=floatBitsToUint(next);
  }
 }
})glsl";
// Status is GPU-written coverage, not a count inferred from host submissions.
// Each workgroup's lane 0 counts its exact covered interval. This also handles
// dispatch rows, padding, inactive short-batch slots and nonmultiple tails.
inline const std::string referenceSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) writeonly buffer Clutter { vec2 ref[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(binding=3) writeonly buffer EnergyPartials { float partial[]; };
layout(push_constant) uniform P { uint count; uint samples; uint unused; uint rotation; int ignored; } p;
)glsl")+float_float::bitsGlsl+energyReduceGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
 float e=0.0;
 if(i<p.count){
  uint at=i>=p.rotation?i-p.rotation:i+(p.samples-p.rotation);
  uvec4 rawBits=raw[at];
  vec2 y=vec2(f32_from_f64_bits(rawBits.xy),f32_from_f64_bits(rawBits.zw));
  if(!f64_bits_finite(rawBits.xy)||!f64_bits_finite(rawBits.zw)||any(isnan(y))||any(isinf(y)))atomicCompSwap(s[0],0u,1u);
  else e=dot(y,y);
  ref[i]=y;
  if((i&127u)==0u)atomicAdd(s[1],min(128u,p.count-i));
 }
 writeEnergyPartial(0u,(p.count+127u)/128u,e);
})glsl";
const char* referenceSource=referenceSourceStr.c_str();
inline const std::string referencePackSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) writeonly buffer Reference { vec2 ref[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(push_constant) uniform P { uint count; uint range; uint correlation; uint samples; int lags; } p;
)glsl")+float_float::bitsGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 if(p.samples==0u){
  uint row=i/p.correlation, r=i-row*p.correlation;
  uvec4 b=raw[i];
  ref[row*p.range+r]=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));
  if((i&127u)==0u)atomicAdd(s[2],min(128u,p.count-i));
  return;
 }
 uint row=i/p.range, u=i-row*p.range, neg=uint(p.lags)&65535u, pos=uint(p.lags)>>16u, base=row*p.correlation;
 vec2 v=vec2(0.0);
 if(u<p.correlation+neg){
  uint idx=base+u;
  if(idx<p.samples){uvec4 b=raw[idx];v=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));}
 }else if(u>=p.range-pos){
  uint d=p.range-u;
  if(base>=d){uvec4 b=raw[base-d];v=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));}
 }
 ref[i]=v;
 if(u==0u)atomicAdd(s[2],p.correlation);
})glsl";
const char* referencePackSource=referencePackSourceStr.c_str();
inline const std::string surveillanceSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) writeonly buffer Surveillance { vec2 surv[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(binding=3) writeonly buffer EnergyPartials { float partial[]; };
layout(push_constant) uniform P { uint count; uint samples; uint first; uint activeCount; uint mapping; } p;
)glsl")+float_float::bitsGlsl+energyReduceGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
 float e=0.0;
 if(i<p.count){
  if(i>=p.samples*p.activeCount){surv[i]=vec2(0);}
  else{
   uint source=(p.mapping>>(4u*(p.first+i/p.samples)))&15u;
   uvec4 rawBits=raw[source*p.samples+i%p.samples];
   vec2 y=vec2(f32_from_f64_bits(rawBits.xy),f32_from_f64_bits(rawBits.zw));
   if(!f64_bits_finite(rawBits.xy)||!f64_bits_finite(rawBits.zw)||any(isnan(y))||any(isinf(y)))atomicCompSwap(s[0],0u,2u);
   else e=dot(y,y);
   surv[i]=y;
   if((i&127u)==0u)atomicAdd(s[3],min(128u,p.samples*p.activeCount-i));
  }
 }
 writeEnergyPartial(0u,(p.count+127u)/128u,e);
})glsl";
const char* surveillanceSource=surveillanceSourceStr.c_str();
inline const std::string subtractSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) buffer Canonical { uvec4 raw[]; };
layout(binding=1) readonly buffer Estimate { vec2 estimate[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(binding=3) readonly buffer Baseline { vec2 baseline[]; };
layout(binding=4) writeonly buffer EnergyPartials { float partial[]; };
layout(push_constant) uniform P { uint count; uint samples; uint first; uint mapping; int ignored; } p;
)glsl")+float_float::glsl+energyReduceGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
 float e=0.0;
 if(i<p.count){
  uint source=(p.mapping>>(4u*(p.first+i/p.samples)))&15u;
  uint at=source*p.samples+i%p.samples;
  uvec4 b=raw[at]; vec2 base=baseline[i], est=estimate[i];
  vec2 rx=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.xy),-base.x),-est.x);
  vec2 ry=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.zw),-base.y),-est.y);
  if(!ff_finite(rx)||!ff_finite(ry))atomicCompSwap(s[0],0u,3u);
  else e=rx.x*rx.x+ry.x*ry.x;
  raw[at]=uvec4(f64_bits_from_ff(rx),f64_bits_from_ff(ry));
  if((i&127u)==0u)atomicAdd(s[4],min(128u,p.count-i));
 }
 writeEnergyPartial(0u,(p.count+127u)/128u,e);
})glsl";
const char* subtractSource=subtractSourceStr.c_str();
inline const std::string surveillancePackSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) writeonly buffer Surveillance { vec2 surv[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(push_constant) uniform P { uint count; uint range; uint correlation; uint samples; int first; } p;
)glsl")+float_float::bitsGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uint row=i/p.correlation, r=i-row*p.correlation;
 uint channel=uint(p.first)&255u, source=uint(p.first)>>8;
 uvec4 b=raw[source*p.samples+i];
 vec2 value=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));
 if(any(isnan(value))||any(isinf(value)))atomicCompSwap(s[0],0u,4u);
 uint doppler=channel!=0u?(p.count/p.correlation):0u;
 surv[(channel*doppler+row)*p.range+r]=value;
 if((i&127u)==0u)atomicAdd(s[5],min(128u,p.count-i));
})glsl";
const char* surveillancePackSource=surveillancePackSourceStr.c_str();
inline const std::string subtractPackSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) readonly buffer Estimate { vec2 estimate[]; };
layout(binding=2) writeonly buffer Surveillance { vec2 surv[]; };
layout(binding=3) buffer Status { uint s[]; };
layout(binding=4) readonly buffer Baseline { vec2 baseline[]; };
layout(binding=5) writeonly buffer EnergyPartials { float partial[]; };
layout(push_constant) uniform P { uint count; uint range; uint correlation; uint samples; int first; } p;
)glsl")+float_float::glsl+energyReduceGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 float e=0.0;
 uint encoded=uint(p.first),slot=encoded>>16,groups=(p.count+127u)/128u;
 if(i<p.count){
  uint channel=encoded&255u,source=(encoded>>8)&255u;
  uint row=i/p.correlation, r=i-row*p.correlation;
  uvec4 b=raw[source*p.samples+i];
  vec2 base=baseline[slot*p.samples+i], est=estimate[slot*p.samples+i];
  vec2 rx=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.xy),-base.x),-est.x);
  vec2 ry=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.zw),-base.y),-est.y);
  vec2 packed=vec2(0.0);
  if(!ff_finite(rx)||!ff_finite(ry))atomicCompSwap(s[0],0u,3u);
  else{packed=vec2(rx.x,ry.x);e=dot(packed,packed);}
  uint doppler=channel!=0u?(p.count/p.correlation):0u;
  surv[(channel*doppler+row)*p.range+r]=packed;
  if((i&127u)==0u){uint covered=min(128u,p.count-i);
   atomicAdd(s[4],covered);atomicAdd(s[5],covered);}
 }
 writeEnergyPartial(slot*groups,groups,e);
})glsl";
const char* subtractPackSource=subtractPackSourceStr.c_str();
inline const std::string subtractToScratchSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) readonly buffer Estimate { vec2 estimate[]; };
layout(binding=2) writeonly buffer Scratch { vec2 scratch[]; };
layout(binding=3) buffer Status { uint s[]; };
layout(binding=4) readonly buffer Baseline { vec2 baseline[]; };
layout(push_constant) uniform P { uint count; uint samples; uint slot; uint source; int ignored; } p;
)glsl")+float_float::glsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uvec4 b=raw[p.source*p.samples+i];
 vec2 base=baseline[p.slot*p.samples+i], est=estimate[p.slot*p.samples+i];
 vec2 rx=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.xy),-base.x),-est.x);
 vec2 ry=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.zw),-base.y),-est.y);
 vec2 outVal=vec2(0.0);
 if(!ff_finite(rx)||!ff_finite(ry))atomicCompSwap(s[0],0u,3u);
 else outVal=vec2(rx.x,ry.x);
 scratch[i]=outVal;
})glsl";
const char* subtractToScratchSource=subtractToScratchSourceStr.c_str();
inline const std::string packScratchToSurvSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Scratch { vec2 scratch[]; };
layout(binding=1) writeonly buffer Surveillance { vec2 surv[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(binding=3) writeonly buffer EnergyPartials { float partial[]; };
layout(binding=4) readonly buffer Residual { vec2 residual[]; };
layout(binding=5) readonly buffer SparseState { uint st[]; };
layout(push_constant) uniform P { uint count; uint range; uint correlation; uint unused; int channel; } p;
)glsl")+energyReduceGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 float e=0.0;
 uint groups=(p.count+127u)/128u;
 if(i<p.count){
  uint ch=uint(p.channel);
  uint row=i/p.correlation, r=i-row*p.correlation;
  bool applied=(st[0]!=0u)&&(st[2]!=0u)&&(st[3]==0u);
  vec2 val=applied?residual[i]:scratch[i];
  if(any(isnan(val))||any(isinf(val))){atomicCompSwap(s[0],0u,4u);val=vec2(0.0);}
  else e=dot(val,val);
  uint doppler=ch!=0u?(p.count/p.correlation):0u;
  surv[(ch*doppler+row)*p.range+r]=val;
  if((i&127u)==0u){uint covered=min(128u,p.count-i);
   atomicAdd(s[4],covered);atomicAdd(s[5],covered);}
 }
 writeEnergyPartial(0u,groups,e);
})glsl";
const char* packScratchToSurvSource=packScratchToSurvSourceStr.c_str();
inline const std::string f64ToScratchSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) writeonly buffer Scratch { vec2 scratch[]; };
layout(push_constant) uniform P { uint count; uint samples; uint source; uint unused; int ignored; } p;
)glsl")+float_float::bitsGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uvec4 b=raw[p.source*p.samples+i];
 scratch[i]=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));
})glsl";
const char* f64ToScratchSource=f64ToScratchSourceStr.c_str();
inline const std::string scratchToF64EnergySourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) buffer Canonical { uvec4 raw[]; };
layout(binding=1) readonly buffer Residual { vec2 residual[]; };
layout(binding=2) readonly buffer SparseState { uint st[]; };
layout(binding=3) writeonly buffer EnergyPartials { float partial[]; };
layout(push_constant) uniform P { uint count; uint samples; uint source; uint unused; int ignored; } p;
)glsl")+float_float::glsl+energyReduceGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 float e=0.0;
 uint groups=(p.count+127u)/128u;
 if(i<p.count){
  uint at=p.source*p.samples+i;
  bool applied=(st[0]!=0u)&&(st[2]!=0u)&&(st[3]==0u);
  if(applied){
   vec2 v=residual[i];
   if(!any(isnan(v))&&!any(isinf(v))){
    raw[at]=uvec4(f64_bits_from_f32(v.x),f64_bits_from_f32(v.y));
    e=dot(v,v);
   }
  }else{
   uvec4 b=raw[at];
   vec2 v=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));
   if(!any(isnan(v))&&!any(isinf(v)))e=dot(v,v);
  }
 }
 writeEnergyPartial(0u,groups,e);
})glsl";
const char* scratchToF64EnergySource=scratchToF64EnergySourceStr.c_str();
inline const std::string fusionSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Doppler { vec2 maps[]; };
layout(binding=1) writeonly buffer Fused { uvec4 fused[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(push_constant) uniform P { uint count; uint doppler; uint delays; uint channels; int ignored; } p;
)glsl")+float_float::glsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
 if(i>=p.count)return;
 uint row=i/p.delays, col=i%p.delays;
 uint unwrapped=row+p.doppler/2u+1u;
 uint shifted=unwrapped>=p.doppler?unwrapped-p.doppler:unwrapped;
 vec2 power=vec2(0.0);
 for(uint c=0u;c<p.channels;++c){
  vec2 value=maps[c*p.count+col*p.doppler+shifted];
  if(any(isnan(value))||any(isinf(value)))atomicCompSwap(s[0],0u,5u);
  power=ff_add_sloppy(power,ff_norm2_f32(value));
 }
 vec2 meanPower=ff_div_f32(power,float(p.channels));
 vec2 result=ff_sqrt(meanPower);
 if(!ff_finite(result))atomicCompSwap(s[0],0u,6u);
 fused[i]=uvec4(f64_bits_from_ff(result),uvec2(0u));
 if((i&127u)==0u){uint covered=min(128u,p.count-i);atomicAdd(s[6],covered*p.channels);atomicAdd(s[7],covered);}
})glsl";
inline const std::string coherentFusionSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Doppler { vec2 maps[]; };
layout(binding=1) writeonly buffer Fused { uvec4 fused[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(binding=3) readonly buffer Weights { vec2 weights[]; };
layout(push_constant) uniform P { uint count; uint doppler; uint delays; uint channels; int beams; } p;
)glsl")+float_float::glsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128;
 if(i>=p.count)return;
 uint row=i/p.delays, col=i%p.delays;
 uint unwrapped=row+p.doppler/2u+1u;
 uint shifted=unwrapped>=p.doppler?unwrapped-p.doppler:unwrapped;
 vec2 values[8];
 for(uint c=0u;c<p.channels;++c){
  values[c]=maps[c*p.count+col*p.doppler+shifted];
  if(any(isnan(values[c]))||any(isinf(values[c])))atomicCompSwap(s[0],0u,5u);
 }
 vec2 best=vec2(-1.0,0.0);
 uint bestBeam=0u;
 for(uint b=0u;b<uint(p.beams);++b){
  vec4 sum=vec4(0.0);
  for(uint c=0u;c<p.channels;++c){
   vec2 value=values[c],weight=weights[b*p.channels+c];
   sum=cff_madd_f32_f32_def(sum,weight,value);
  }
  sum=cff_renorm(sum);
  vec2 sumRe=sum.xy,sumIm=sum.zw;
  vec2 power=cff_norm2(sum);
  if(ff_gt(power,best)){best=power;bestBeam=b;}
 }
 vec2 result=ff_sqrt(ff_max(best,vec2(0.0)));
 if(!ff_finite(result))atomicCompSwap(s[0],0u,6u);
 fused[i]=uvec4(f64_bits_from_ff(result),f64_bits_from_f32(float(bestBeam)));
 if((i&127u)==0u){uint covered=min(128u,p.count-i);atomicAdd(s[6],covered*p.channels);atomicAdd(s[7],covered);}
})glsl";
inline std::string fusionShader(bool coherent,bool replay,bool selectedComplex=false,bool realOnlyFused=false){
 if(selectedComplex&&!coherent)
  throw std::invalid_argument("Resident selected complex output requires coherent fusion");
 if(realOnlyFused&&(coherent||replay||selectedComplex))
  throw std::invalid_argument("Resident real-only fused output requires noncoherent non-replay fusion");
 std::string source=coherent?coherentFusionSourceStr:fusionSourceStr;
 const auto replace=[&](const std::string& before,const std::string& after){const auto at=source.find(before);
  if(at==std::string::npos)throw std::logic_error("Replay fusion observer seam changed");
  source.replace(at,before.size(),after);};
 if(realOnlyFused){
  replace("void main(){","layout(binding=3) writeonly buffer FusedReal { uvec2 fusedReal[]; };\nvoid main(){");
  replace("fused[i]=uvec4(f64_bits_from_ff(result),uvec2(0u));",
   "uvec2 resultBits=f64_bits_from_ff(result);fused[i]=uvec4(resultBits,uvec2(0u));fusedReal[i]=resultBits;");
 }
 if(selectedComplex){
  replace("void main(){",std::string("layout(binding=")+(replay?"5":"4")+
   ") writeonly buffer SelectedComplex { uvec4 selectedComplex[]; };\nvoid main(){");
  replace("uint bestBeam=0u;","uint bestBeam=0u;vec2 bestRe=vec2(0.0),bestIm=vec2(0.0);");
  replace("bestBeam=b;","bestBeam=b;bestRe=sumRe;bestIm=sumIm;");
  replace("fused[i]=uvec4(f64_bits_from_ff(result),f64_bits_from_f32(float(bestBeam)));",
   "fused[i]=uvec4(f64_bits_from_ff(result),f64_bits_from_f32(float(bestBeam)));selectedComplex[i]=uvec4(f64_bits_from_ff(bestRe),f64_bits_from_ff(bestIm));");
 }
 if(!replay)return source;
 replace("void main(){",std::string("layout(binding=")+(coherent?"4":"3")+
  ") buffer ReplayBank { uvec2 replayBank[]; };\nvoid main(){");
 if(coherent)replace("if(ff_gt(power,best))","replayBank[b*p.count+i]=f64_bits_from_ff(power);if(ff_gt(power,best))");
 else replace("vec2 result=ff_sqrt(meanPower);",
  "replayBank[i]=f64_bits_from_ff(meanPower);vec2 result=ff_sqrt(meanPower);");
 return source;
}
inline const std::string fusionTiledSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=16,local_size_y=16) in;
layout(binding=0) readonly buffer Doppler { vec2 maps[]; };
layout(binding=1) writeonly buffer Fused { uvec4 fused[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(push_constant) uniform P { uint count; uint doppler; uint delays; uint channels; int ignored; } p;
)glsl")+float_float::glsl+R"glsl(
shared vec2 tile[16][17];
void main(){
 uint lx=gl_LocalInvocationID.x,ly=gl_LocalInvocationID.y;
 uint colBase=gl_WorkGroupID.x*16u,rowBase=gl_WorkGroupID.y*16u;
 uint outCol=colBase+lx,outRow=rowBase+ly;
 bool inOut=outRow<p.doppler&&outCol<p.delays;
 uint i=outRow*p.delays+outCol;
 vec2 power=vec2(0.0);
 for(uint c=0u;c<p.channels;++c){
  uint inCol=colBase+ly,inRow=rowBase+lx;
  if(inRow<p.doppler&&inCol<p.delays){
   uint unwrapped=inRow+p.doppler/2u+1u;
   uint shifted=unwrapped>=p.doppler?unwrapped-p.doppler:unwrapped;
   tile[lx][ly]=maps[c*p.count+inCol*p.doppler+shifted];
  }else tile[lx][ly]=vec2(0.0);
  memoryBarrierShared();barrier();
  if(inOut){
   vec2 value=tile[ly][lx];
   if(any(isnan(value))||any(isinf(value)))atomicCompSwap(s[0],0u,5u);
   power=ff_add_sloppy(power,ff_norm2_f32(value));
  }
  if(c+1u<p.channels){memoryBarrierShared();barrier();}
 }
 if(inOut){
  vec2 meanPower=ff_div_f32(power,float(p.channels));
  vec2 result=ff_sqrt(meanPower);
  if(!ff_finite(result))atomicCompSwap(s[0],0u,6u);
  fused[i]=uvec4(f64_bits_from_ff(result),uvec2(0u));
 }
 if(lx==0u&&ly==0u){
  uint vr=rowBase<p.doppler?min(16u,p.doppler-rowBase):0u;
  uint vc=colBase<p.delays?min(16u,p.delays-colBase):0u;
  uint covered=vr*vc;
  if(covered!=0u){atomicAdd(s[6],covered*p.channels);atomicAdd(s[7],covered);}
 }
})glsl";
inline const std::string coherentFusionTiledSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=16,local_size_y=16) in;
layout(binding=0) readonly buffer Doppler { vec2 maps[]; };
layout(binding=1) writeonly buffer Fused { uvec4 fused[]; };
layout(binding=2) buffer Status { uint s[]; };
layout(binding=3) readonly buffer Weights { vec2 weights[]; };
layout(push_constant) uniform P { uint count; uint doppler; uint delays; uint channels; int beams; } p;
)glsl")+float_float::glsl+R"glsl(
shared vec2 tile[16][17];
void main(){
 uint lx=gl_LocalInvocationID.x,ly=gl_LocalInvocationID.y;
 uint colBase=gl_WorkGroupID.x*16u,rowBase=gl_WorkGroupID.y*16u;
 uint outCol=colBase+lx,outRow=rowBase+ly;
 bool inOut=outRow<p.doppler&&outCol<p.delays;
 uint i=outRow*p.delays+outCol;
 vec2 values[8];
 for(uint c=0u;c<p.channels;++c){
  uint inCol=colBase+ly,inRow=rowBase+lx;
  if(inRow<p.doppler&&inCol<p.delays){
   uint unwrapped=inRow+p.doppler/2u+1u;
   uint shifted=unwrapped>=p.doppler?unwrapped-p.doppler:unwrapped;
   tile[lx][ly]=maps[c*p.count+inCol*p.doppler+shifted];
  }else tile[lx][ly]=vec2(0.0);
  memoryBarrierShared();barrier();
  if(inOut){
   vec2 value=tile[ly][lx];
   if(any(isnan(value))||any(isinf(value)))atomicCompSwap(s[0],0u,5u);
   values[c]=value;
  }
  if(c+1u<p.channels){memoryBarrierShared();barrier();}
 }
 if(inOut){
  vec2 best=vec2(-1.0,0.0);
  uint bestBeam=0u;
  for(uint b=0u;b<uint(p.beams);++b){
   vec4 sum=vec4(0.0);
   for(uint c=0u;c<p.channels;++c){
    vec2 value=values[c],weight=weights[b*p.channels+c];
    sum=cff_madd_f32_f32_def(sum,weight,value);
   }
   sum=cff_renorm(sum);
   vec2 sumRe=sum.xy,sumIm=sum.zw;
   vec2 power=cff_norm2(sum);
   if(ff_gt(power,best)){best=power;bestBeam=b;}
  }
  vec2 result=ff_sqrt(ff_max(best,vec2(0.0)));
  if(!ff_finite(result))atomicCompSwap(s[0],0u,6u);
  fused[i]=uvec4(f64_bits_from_ff(result),f64_bits_from_f32(float(bestBeam)));
 }
 if(lx==0u&&ly==0u){
  uint vr=rowBase<p.doppler?min(16u,p.doppler-rowBase):0u;
  uint vc=colBase<p.delays?min(16u,p.delays-colBase):0u;
  uint covered=vr*vc;
  if(covered!=0u){atomicAdd(s[6],covered*p.channels);atomicAdd(s[7],covered);}
 }
})glsl";
inline std::string fusionTiledShader(bool coherent,bool replay,bool selectedComplex=false,bool realOnlyFused=false){
 if(selectedComplex&&!coherent)
  throw std::invalid_argument("Resident selected complex output requires coherent fusion");
 if(realOnlyFused&&(coherent||replay||selectedComplex))
  throw std::invalid_argument("Resident real-only fused output requires noncoherent non-replay fusion");
 std::string source=coherent?coherentFusionTiledSourceStr:fusionTiledSourceStr;
 const auto replace=[&](const std::string& before,const std::string& after){const auto at=source.find(before);
  if(at==std::string::npos)throw std::logic_error("Tiled fusion observer seam changed");
  source.replace(at,before.size(),after);};
 if(realOnlyFused){
  replace("shared vec2 tile[16][17];","layout(binding=3) writeonly buffer FusedReal { uvec2 fusedReal[]; };\nshared vec2 tile[16][17];");
  replace("fused[i]=uvec4(f64_bits_from_ff(result),uvec2(0u));",
   "uvec2 resultBits=f64_bits_from_ff(result);fused[i]=uvec4(resultBits,uvec2(0u));fusedReal[i]=resultBits;");
 }
 if(selectedComplex){
  replace("shared vec2 tile[16][17];",std::string("layout(binding=")+(replay?"5":"4")+
   ") writeonly buffer SelectedComplex { uvec4 selectedComplex[]; };\nshared vec2 tile[16][17];");
  replace("uint bestBeam=0u;","uint bestBeam=0u;vec2 bestRe=vec2(0.0),bestIm=vec2(0.0);");
  replace("bestBeam=b;","bestBeam=b;bestRe=sumRe;bestIm=sumIm;");
  replace("fused[i]=uvec4(f64_bits_from_ff(result),f64_bits_from_f32(float(bestBeam)));",
   "fused[i]=uvec4(f64_bits_from_ff(result),f64_bits_from_f32(float(bestBeam)));selectedComplex[i]=uvec4(f64_bits_from_ff(bestRe),f64_bits_from_ff(bestIm));");
 }
 if(!replay)return source;
 replace("shared vec2 tile[16][17];",std::string("layout(binding=")+(coherent?"4":"3")+
  ") buffer ReplayBank { uvec2 replayBank[]; };\nshared vec2 tile[16][17];");
 if(coherent)replace("if(ff_gt(power,best))","replayBank[b*p.count+i]=f64_bits_from_ff(power);if(ff_gt(power,best))");
 else replace("vec2 result=ff_sqrt(meanPower);",
  "replayBank[i]=f64_bits_from_ff(meanPower);vec2 result=ff_sqrt(meanPower);");
 return source;
}
inline const char* guardedAdvanceSource=R"glsl(#version 450
layout(local_size_x=1) in;
layout(binding=0) buffer PostMetadata { uint m[]; };
layout(binding=1) readonly buffer ClutterDeferred { uint cs[]; };
layout(binding=2) readonly buffer ResidentStatus { uint rs[]; };
layout(push_constant) uniform P { uint count; uint blocks; uint samples; uint live; int cells; } p;
void main(){
 if(gl_GlobalInvocationID.x!=0u)return;
 if(m[78]==0u||m[0]!=0u)return;
 if(cs[0]!=0u||cs[4]!=p.blocks||cs[12]!=1u)return;
 if(cs[16]!=0u||cs[21]!=p.blocks||cs[22]!=p.samples||cs[23]!=p.samples||
    cs[24]!=2u||cs[25]!=2u||cs[26]!=p.samples||cs[27]!=1u)return;
 if(rs[0]!=0u||rs[3]!=p.samples||(rs[4]!=p.live&&rs[4]!=p.samples)||rs[5]!=p.live||
    rs[6]!=uint(p.cells)||rs[7]!=uint(p.cells))return;
 m[79]=min(m[79]+1u,0xfffffffeu);
})glsl";
inline std::string fusionLevelsTiledShader(bool coherent){
 std::string header=std::string(R"glsl(#version 450
layout(local_size_x=16,local_size_y=16) in;
layout(binding=0) readonly buffer Doppler { vec2 maps[]; };
layout(binding=1) writeonly buffer Fused { uvec4 fused[]; };
layout(binding=2) buffer Status { uint resStatus[]; };
layout(binding=3) buffer PostMetadata { uint m[]; };
layout(binding=4) buffer PostScratch { uint ps[]; };
layout(binding=5) writeonly buffer Integration32 { float history32[]; };
layout(binding=6) writeonly buffer AngleHistory { uint angleHistory[]; };
)glsl");
 if(coherent)header+="layout(binding=7) readonly buffer Weights { vec2 weights[]; };\n";
 header+="layout(push_constant) uniform P { uint count; uint doppler; uint delays; uint channels; int beams; } p;\n";
 header+=float_float::glsl;
 if(!coherent){
  return header+R"glsl(
shared vec2 tile[16][17];
shared uint tileBad;
void main(){
 uint lx=gl_LocalInvocationID.x,ly=gl_LocalInvocationID.y;
 uint colBase=gl_WorkGroupID.x*16u,rowBase=gl_WorkGroupID.y*16u;
 uint outCol=colBase+lx,outRow=rowBase+ly;
 bool inOut=outRow<p.doppler&&outCol<p.delays;
 uint outIdx=outRow*p.delays+outCol;
 if(lx==0u&&ly==0u)tileBad=0u;
 float power=0.0;
 bool finiteIn=true;
 for(uint c=0u;c<p.channels;++c){
  uint inCol=colBase+ly,inRow=rowBase+lx;
  if(inRow<p.doppler&&inCol<p.delays){
   uint unwrapped=inRow+p.doppler/2u+1u;
   uint shifted=unwrapped>=p.doppler?unwrapped-p.doppler:unwrapped;
   tile[lx][ly]=maps[c*p.count+inCol*p.doppler+shifted];
  }else tile[lx][ly]=vec2(0.0);
  memoryBarrierShared();barrier();
  if(inOut){
   vec2 v=tile[ly][lx];
   if(any(isnan(v))||any(isinf(v))){atomicCompSwap(resStatus[0],0u,5u);finiteIn=false;}
   power+=v.x*v.x+v.y*v.y;
  }
  if(c+1u<p.channels){memoryBarrierShared();barrier();}
 }
 if(inOut){
  if(outIdx==0u){
   m[18]=m[72];m[19]=m[73];m[20]=m[49];m[21]=m[32];m[22]=m[33];
   m[27]=m[74];m[28]=m[79]+1u>=m[74]?1u:0u;
   m[29]=m[76]|(m[93]<<16u)|(!f64_bits_is_zero(uvec2(m[94],m[95]))?0x40000000u:0u);
   m[30]=m[77];m[31]=m[75];
  }
  power/=float(p.channels);
  bool ok=finiteIn&&!isnan(power)&&!isinf(power)&&power>=0.0;
  if(!ok){
   if(finiteIn)atomicCompSwap(resStatus[0],0u,6u);
   atomicCompSwap(m[0],0u,202u);
   atomicAdd(tileBad,1u);
  }else{
   uint cells=m[34];
   ps[4u*cells+outIdx]=floatBitsToUint(power);
   uint historyAt=(m[79]%m[74])*cells+outIdx;
   history32[historyAt]=power;
   if(m[77]!=0xffffffffu)angleHistory[historyAt]=0u;
   if(m[86]!=0u)ps[m[86]+outIdx]=0u;
  }
 }
 barrier();
 if(lx==0u&&ly==0u){
  uint vr=rowBase<p.doppler?min(16u,p.doppler-rowBase):0u;
  uint vc=colBase<p.delays?min(16u,p.delays-colBase):0u;
  uint covered=vr*vc;
  if(covered!=0u){
   atomicAdd(resStatus[6],covered*p.channels);
   atomicAdd(resStatus[7],covered);
   uint okCount=covered>tileBad?covered-tileBad:0u;
   if(okCount!=0u){atomicAdd(m[1],okCount);atomicAdd(m[3],okCount);}
  }
 }
})glsl";
 }
 return header+R"glsl(
shared vec2 tile[16][17];
shared uint tileBad;
void main(){
 uint lx=gl_LocalInvocationID.x,ly=gl_LocalInvocationID.y;
 uint colBase=gl_WorkGroupID.x*16u,rowBase=gl_WorkGroupID.y*16u;
 uint outCol=colBase+lx,outRow=rowBase+ly;
 bool inOut=outRow<p.doppler&&outCol<p.delays;
 uint outIdx=outRow*p.delays+outCol;
 if(lx==0u&&ly==0u)tileBad=0u;
 vec2 values[8];
 bool finiteIn=true;
 for(uint c=0u;c<p.channels;++c){
  uint inCol=colBase+ly,inRow=rowBase+lx;
  if(inRow<p.doppler&&inCol<p.delays){
   uint unwrapped=inRow+p.doppler/2u+1u;
   uint shifted=unwrapped>=p.doppler?unwrapped-p.doppler:unwrapped;
   tile[lx][ly]=maps[c*p.count+inCol*p.doppler+shifted];
  }else tile[lx][ly]=vec2(0.0);
  memoryBarrierShared();barrier();
  if(inOut){
   vec2 v=tile[ly][lx];
   if(any(isnan(v))||any(isinf(v))){atomicCompSwap(resStatus[0],0u,5u);finiteIn=false;}
   values[c]=v;
  }
  if(c+1u<p.channels){memoryBarrierShared();barrier();}
 }
 if(inOut){
  if(outIdx==0u){
   m[18]=m[72];m[19]=m[73];m[20]=m[49];m[21]=m[32];m[22]=m[33];
   m[27]=m[74];m[28]=m[79]+1u>=m[74]?1u:0u;
   m[29]=m[76]|(m[93]<<16u)|(!f64_bits_is_zero(uvec2(m[94],m[95]))?0x40000000u:0u);
   m[30]=m[77];m[31]=m[75];
  }
  float best=-1.0;
  uint bestBeam=0u;
  for(uint b=0u;b<uint(p.beams);++b){
   vec2 acc=vec2(0.0);
   for(uint c=0u;c<p.channels;++c){
    vec2 v=values[c],w=weights[b*p.channels+c];
    acc.x+=w.x*v.x-w.y*v.y;
    acc.y+=w.x*v.y+w.y*v.x;
   }
   float pwr=acc.x*acc.x+acc.y*acc.y;
   if(pwr>best){best=pwr;bestBeam=b;}
  }
  float power=max(best,0.0);
  bool ok=finiteIn&&!isnan(power)&&!isinf(power)&&power>=0.0;
  if(!ok){
   if(finiteIn)atomicCompSwap(resStatus[0],0u,6u);
   atomicCompSwap(m[0],0u,202u);
   atomicAdd(tileBad,1u);
  }else{
   uint cells=m[34];
   ps[4u*cells+outIdx]=floatBitsToUint(power);
   uint historyAt=(m[79]%m[74])*cells+outIdx;
   history32[historyAt]=power;
   if(m[77]!=0xffffffffu)angleHistory[historyAt]=m[75]==0u?0u:bestBeam+1u;
   if(m[75]!=0u)fused[outIdx]=uvec4(0u,0u,f64_bits_from_f32(float(bestBeam)));
   if(m[86]!=0u)ps[m[86]+outIdx]=0u;
  }
 }
 barrier();
 if(lx==0u&&ly==0u){
  uint vr=rowBase<p.doppler?min(16u,p.doppler-rowBase):0u;
  uint vc=colBase<p.delays?min(16u,p.delays-colBase):0u;
  uint covered=vr*vc;
  if(covered!=0u){
   atomicAdd(resStatus[6],covered*p.channels);
   atomicAdd(resStatus[7],covered);
   uint okCount=covered>tileBad?covered-tileBad:0u;
   if(okCount!=0u){atomicAdd(m[1],okCount);atomicAdd(m[3],okCount);}
  }
 }
})glsl";
}
inline void appendTiled16(VkCommandBuffer command,Kernel& kernel,Push push,uint32_t delays,uint32_t doppler){
 vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_COMPUTE,kernel.pipeline);
 vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_COMPUTE,kernel.layout,0,1,&kernel.set,0,nullptr);
 vkCmdPushConstants(command,kernel.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
 vkCmdDispatch(command,(delays+15u)/16u,(doppler+15u)/16u,1u);
}
constexpr uint32_t presentationMagic=0x504d4150u,presentationHeader=8u,presentationMaxCells=100000u;
struct PresentationGeometry { uint32_t stride=1,outRows=0,outCols=0,totalWords=0; };
inline PresentationGeometry presentationGeometry(uint32_t rows,uint32_t cols){
 const auto extent=[](uint32_t n,uint32_t step){return 1u+(n-1u)/step;};
 uint32_t stride=1;
 while(uint64_t(extent(rows,stride))*extent(cols,stride)>presentationMaxCells)++stride;
 const uint32_t outRows=extent(rows,stride),outCols=extent(cols,stride);
 return {stride,outRows,outCols,presentationHeader+outRows*outCols};
}
inline constexpr char presentationDownsampleSource[]=R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer History32 { float history32[]; };
layout(binding=1) readonly buffer PostMetadata { uint m[]; };
layout(binding=2) buffer Presentation { uint outWords[]; };
layout(push_constant) uniform P { uint outCells; uint rows; uint cols; uint stride; int outCols; } p;
shared float wgMax[128];
void main(){
 uint idx=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 uint lane=gl_LocalInvocationID.x;
 float localMax=0.0;
 if(m[0]==0u&&idx<p.outCells){
  uint oc=uint(p.outCols);
  uint outRow=idx/oc,outCol=idx%oc;
  uint r0=outRow*p.stride,r1=min(r0+p.stride,p.rows);
  uint c0=outCol*p.stride,c1=min(c0+p.stride,p.cols);
  uint ring=max(m[74],1u);
  uint slot=((m[79]>0u?m[79]-1u:0u)%ring)*(p.rows*p.cols);
  uint count=0u;
  for(uint sr=r0;sr<r1;++sr){
   uint rowOff=slot+sr*p.cols;
   for(uint sc=c0;sc<c1;++sc){
    float v=history32[rowOff+sc];
    if(!isnan(v)&&!isinf(v)&&v>localMax)localMax=v;
    ++count;
   }
  }
  float rawDb=-300.0;
  if(localMax>0.0&&count>0u){
   float sum=0.0;
   for(uint sr=r0;sr<r1;++sr){
    uint rowOff=slot+sr*p.cols;
    for(uint sc=c0;sc<c1;++sc){
     float v=history32[rowOff+sc];
     if(!isnan(v)&&!isinf(v)&&v>0.0)sum+=v/localMax;
    }
   }
   float meanAmp=sqrt(localMax)*sqrt(sum/float(count));
   if(meanAmp>1e-30)rawDb=10.0*0.3010299956639812*log2(meanAmp);
  }
  outWords[8u+idx]=floatBitsToUint(rawDb);
  if(idx==0u){
   uint noiseAt=m[56]+2u*(m[80]+1u);
   outWords[0u]=0x504d4150u;
   outWords[1u]=1u+(p.rows-1u)/p.stride;
   outWords[2u]=oc;
   outWords[3u]=p.stride;
   outWords[4u]=m[noiseAt];
   outWords[5u]=m[noiseAt+1u];
  }
 }
 wgMax[lane]=localMax;
 memoryBarrierShared();barrier();
 for(uint s=64u;s>0u;s>>=1u){
  if(lane<s)wgMax[lane]=max(wgMax[lane],wgMax[lane+s]);
  memoryBarrierShared();barrier();
 }
 if(lane==0u&&m[0]==0u&&wgMax[0]>0.0)atomicMax(outWords[6u],floatBitsToUint(wgMax[0]));
})glsl";
struct Commands {
 Context& context;
 std::vector<VkCommandBuffer> handles;
 explicit Commands(Context& value):context(value){}
 Commands(const Commands&)=delete;
 Commands& operator=(const Commands&)=delete;
 ~Commands(){context.quarantine.retireCommandBuffers(context.device,context.pool,handles.data(),uint32_t(handles.size()));handles.clear();}
 void allocate(uint32_t count){
  handles.assign(count,VK_NULL_HANDLE);
  VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  info.commandPool=context.pool;
  info.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  info.commandBufferCount=count;
  check(vkAllocateCommandBuffers(context.device,&info,handles.data()),"resident commands");
 }
};
inline void hostWrite(VkCommandBuffer command){
 VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
 b.srcAccessMask=VK_ACCESS_HOST_WRITE_BIT;
 b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
 vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,1,&b,0,nullptr,0,nullptr);
}
inline void hostRead(VkCommandBuffer command){
 VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
 b.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;
 b.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
 vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&b,0,nullptr,0,nullptr);
}
inline ResidentFrameConfig validate(ResidentFrameConfig config){
 const auto& g=config.geometry;
 if(config.reference.mode!=ReferenceMode::capturedArray&&config.reference.mode!=ReferenceMode::capturedDedicated)
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED reference mode");
 if(!config.inputChannels||config.inputChannels>8||g.channels>config.inputChannels||
    config.surveillanceChannels.size()!=g.channels)
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED input/surveillance dimensions");
 std::array<bool,8> used{};
 for(auto channel:config.surveillanceChannels){
  if(channel>=config.inputChannels||used[channel])
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED surveillance channel mapping");
  used[channel]=true;
 }
 if(config.reference.mode==ReferenceMode::capturedArray){
  if(config.inputChannels!=g.channels)
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED array input dimensions");
  for(uint32_t i=0;i<g.channels;++i)if(config.surveillanceChannels[i]!=i)
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED array surveillance identity");
 }else if(config.reference.mode==ReferenceMode::capturedDedicated&&
          config.reference.referenceChannels.size()==1&&
          config.reference.referenceChannels[0]<config.inputChannels&&
          used[config.reference.referenceChannels[0]])
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED dedicated reference overlaps surveillance");
 if(bool(config.replayMaxBytes)!=config.postprocess.replaySnapshot||
    config.replayMaxBytes>resident_replay::byteLimit||
    (config.replayMaxBytes&&(config.reference.mode!=ReferenceMode::capturedArray||!config.postprocess.detection)))
  throw std::invalid_argument("Resident replay export configuration invalid");
 const uint32_t expectedStages=residentCapturedSupportedStages|
  (config.postprocess.enabled?residentMapDisplay:0u)|(config.postprocess.detection?residentDetection:0u)|(config.tracker.enabled?residentTracker:0u);
 if(config.postprocess.tracker||(!config.postprocess.enabled&&config.postprocess.detection)||(config.tracker.enabled&&(!config.postprocess.enabled||!config.postprocess.detection))||
    config.clutterBatchLimit>g.channels || config.stages!=expectedStages || config.middle!=0 || !std::isfinite(config.sampleRate) || !(config.sampleRate>0))
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED stage mask or nonzero middle");
 if(config.fusion.mode>2 || (config.fusion.mode!=0 &&
    (config.fusion.beams<4||config.fusion.beams>360||!std::isfinite(config.fusion.frequencyHz)||
     config.fusion.frequencyHz<=0||!std::isfinite(config.fusion.radiusM)||config.fusion.radiusM<=0||
     !std::isfinite(config.fusion.element0Rad)||!std::isfinite(config.fusion.elementStepRad)||
     config.fusion.elementStepRad==0||!std::isfinite(config.fusion.directPathAzimuthRad)||
     !std::isfinite(config.fusion.directPathNullDb)||config.fusion.directPathNullDb<0||
     config.fusion.directPathNullDb>40)) ||
    (!config.fusion.manifoldResponses.empty()&&
     config.fusion.manifoldResponses.size()!=uint64_t(config.fusion.beams)*g.channels) ||
    (!config.fusion.manifoldResponses.empty()&&
     config.fusion.directResponse.size()!=g.channels) ||
    (config.fusion.manifoldResponses.empty()&&!config.fusion.directResponse.empty()) ||
    (config.fusion.mode==0&&(config.fusion.beams||config.fusion.frequencyHz||config.fusion.radiusM||
     config.fusion.element0Rad||config.fusion.elementStepRad||
     config.fusion.directPathAzimuthRad||config.fusion.directPathNullDb||
     !config.fusion.manifoldResponses.empty()||!config.fusion.directResponse.empty())))
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED surveillance fusion");
 if(config.fusion.mode!=0&&
    (config.reference.mode!=ReferenceMode::capturedArray||
     config.reference.referenceChannels!=config.surveillanceChannels))
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED coherent reference topology");
 if(config.selectedComplex&&config.fusion.mode==0)
  throw std::invalid_argument("Resident selected complex output requires coherent fusion");
 for(const auto& value:config.fusion.manifoldResponses)
  if(!std::isfinite(value.real())||!std::isfinite(value.imag())||
     !(std::norm(value)>1e-12f))
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED measured surveillance manifold");
 for(const auto& value:config.fusion.directResponse)
  if(!std::isfinite(value.real())||!std::isfinite(value.imag())||
     !(std::norm(value)>1e-12f))
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED measured surveillance direct anchor");
 if(g.kind!=GpuWorkKind::radar || g.firSamples || g.firTaps || g.firFft || g.firPercent ||
    !g.range || g.range>65535 || !g.doppler || g.doppler>65535 || !g.delays || g.delays>65535 ||
    !g.channels || g.channels>8 || !g.clutterSamples || g.clutterSamples>INT32_MAX ||
    !g.clutterBins || g.clutterBins>gpu_native::maxBins || g.clutterBins>g.clutterSamples ||
    !config.correlation || config.correlation>g.range ||
    uint64_t(config.correlation)*g.doppler>g.clutterSamples)
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED geometry");
 const int64_t delayMax=int64_t(g.delayMin)+g.delays-1;
 const uint64_t negLag=g.delayMin<0?uint64_t(-int64_t(g.delayMin)):0, posLag=delayMax>0?uint64_t(delayMax):0;
 const uint64_t liveSamples=uint64_t(config.correlation)*g.doppler;
 const bool ov=g.delayMin<=-int64_t(config.correlation)||delayMax>=int64_t(config.correlation);
 if(negLag>=liveSamples || posLag>=liveSamples ||
    uint64_t(config.correlation)+(ov?negLag+posLag:std::max(negLag,posLag))>g.range)
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED geometry");
 const uint64_t nc=uint64_t(g.clutterSamples)*config.inputChannels;
 const uint64_t rc=uint64_t(g.range)*g.doppler*g.channels;
 const uint64_t mc=uint64_t(g.delays)*g.doppler*g.channels;
 if(nc>UINT32_MAX/2 || rc>UINT32_MAX/2 || mc>UINT32_MAX/2 || nc>SIZE_MAX/16)
  throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED index capacity");
 gpu_reference::validate(config.reference,g.clutterSamples,config.inputChannels,config.sampleRate,gpu_native::workBytes(g.clutterBins));
 if(config.sparseEcaCd.enabled){
  config.sparseEcaCd.validate();
  if(config.reference.mode!=ReferenceMode::capturedDedicated)
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED sparse ECA-CD requires dedicated reference");
 }
 if(config.postprocess.bearingReferenceAnchor==2){
  if(config.reference.mode!=ReferenceMode::capturedArray||
     config.reference.referenceChannels.size()!=g.channels||g.channels<2||
     config.fusion.mode!=1||config.fusion.directPathNullDb!=0||
     config.postprocess.bearingMethod!=1||!config.postprocess.bearingScanBeams||
     !config.postprocess.bearingManifoldResponses.empty())
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED projected ideal bearing experiment");
  for(uint32_t channel=0;channel<g.channels;++channel)
   if(config.reference.referenceChannels[channel]!=channel)
    throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED projected bearing requires every channel in order");
 }
 if(config.postprocess.enabled)gpu_postprocess::validate(config.postprocess,g.doppler,g.delays,config.sampleRate);
 if(config.tracker.enabled){gpu_tracker::validate(config.tracker,g.doppler*g.delays,config.postprocess.integrationCpis);
  const double actualCpi=(double(config.correlation)*g.doppler)/config.sampleRate;
  if(!gpu_tracker::sameDouble(config.tracker.cpi,actualCpi))throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED tracker actual CPI mismatch");}
 return config;
}
struct HostRange { uintptr_t first=0,last=0; };
inline HostRange hostRange(const void* p,size_t count,size_t element){
 if(!p || !count || count>SIZE_MAX/element)throw std::invalid_argument("Resident output dimensions changed");
 const uintptr_t begin=reinterpret_cast<uintptr_t>(p);
 const size_t bytes=count*element;
 if(bytes>UINTPTR_MAX-begin)throw std::invalid_argument("Resident host address overflow");
 return {begin,begin+bytes};
}
inline bool overlaps(HostRange a,HostRange b){return a.first<b.last && b.first<a.last;}
} // namespace gpu_resident

#include "GpuFinalFrameStatus.private.h"

struct SharedLanePool {
 struct AmbiguityKey {
  uint32_t range=0,doppler=0,delays=0,channels=0,correlation=0; int32_t delayMin=0; bool canonical=false;
  bool operator==(const AmbiguityKey& o)const{
   return range==o.range&&doppler==o.doppler&&delays==o.delays&&channels==o.channels&&
    correlation==o.correlation&&delayMin==o.delayMin&&canonical==o.canonical;
  }
 };
 static std::pair<uint32_t,uint32_t> inverseRangeZeroPad(uint32_t range,int32_t delayMin,uint32_t delays){
  if(!delays||delays>=range)return {0u,0u};
  const int64_t delayMax=int64_t(delayMin)+int64_t(delays)-1;
  if(delayMin<0&&delayMax>=0){
   const uint32_t left=uint32_t(delayMax+1),right=uint32_t(int64_t(range)+delayMin);
   return right>left?std::pair<uint32_t,uint32_t>{left,right}:std::pair<uint32_t,uint32_t>{0u,0u};
  }
  if(delayMin>=0){
   const uint32_t rightTail=uint32_t(delayMax+1),tailLen=range>rightTail?range-rightTail:0u,headLen=uint32_t(delayMin);
   if(tailLen>=headLen&&tailLen>0u)return {rightTail,range};
   if(headLen>0u)return {0u,headLen};
   return {0u,0u};
  }
  const uint32_t leftLen=uint32_t(int64_t(range)+delayMin);
  return leftLen>0u?std::pair<uint32_t,uint32_t>{0u,leftLen}:std::pair<uint32_t,uint32_t>{0u,0u};
 }
 struct SharedAmbiguity {
  AmbiguityKey key{};
  std::shared_ptr<Buffer> reference,surveillance,doppler,output;
  std::shared_ptr<Plan> referencePlan,rangePlan,rangeInversePlan,dopplerPlan;
  std::shared_ptr<Kernel> multiply,gather;
  bool gatherTiled=false;
 };
 struct ClutterKey {
  uint32_t samples=0,bins=0,channels=0; bool canonical=false;
  bool operator==(const ClutterKey& o)const{
   return samples==o.samples&&bins==o.bins&&channels==o.channels&&canonical==o.canonical;
  }
 };
 struct SharedClutter {
  ClutterKey key{};
  std::shared_ptr<ClutterPipeline> clutter;
 };
 std::vector<SharedAmbiguity> ambiguities;
 std::vector<SharedClutter> clutters;
 std::vector<std::shared_ptr<Buffer>> canonicals;
 std::vector<std::shared_ptr<Buffer>> postprocessScratches;
 std::vector<std::shared_ptr<Buffer>> atscResults;
 std::vector<std::shared_ptr<Buffer>> fuseds;
 std::vector<std::shared_ptr<Buffer>> fusedReals;
 std::vector<std::shared_ptr<Buffer>> currentPowers;
 std::vector<std::shared_ptr<Buffer>> tbdBanks;
 std::vector<std::shared_ptr<Buffer>> mergeWorks;
 std::vector<std::shared_ptr<Buffer>> mergeOutputs;
 std::vector<std::shared_ptr<Buffer>> detectionReadbacks;
 std::vector<std::shared_ptr<Buffer>> presentationMaps;
 std::shared_ptr<gpu_reference::AtscRemodStage::SharedScratch> atscRemodScratch;
 uint64_t minTransientScratchBytes=0;
 std::shared_ptr<Buffer> transientScratch;
 // Run the selected compiler path (including FMA decoration) on runtime data.
 // These are bit-interchange cases, not a requirement for denormal arithmetic.
 // 0..8 binary64 -> float/FF, 9..14 FF -> binary64, 15..16 real/imag cancellation in a MAC,
 // 17 ff_trunc across integer boundaries (+/- (1 - 2^-25)).
 static void qualifyFloatFloat(Context& ctx){
  static constexpr uint32_t kCases=18u;
  static constexpr uint32_t input[kCases][4]={
   {0x00000000u, 0x36900000u, 0x00000000u, 0x00000000u},
   {0x00000000u, 0x36980000u, 0x00000000u, 0x00000000u},
   {0x00000000u, 0xb6980000u, 0x00000000u, 0x00000000u},
   {0x00000000u, 0x36b40000u, 0x00000000u, 0x00000000u},
   {0x01000000u, 0x36b40000u, 0x00000000u, 0x00000000u},
   {0x01000000u, 0xb6b40000u, 0x00000000u, 0x00000000u},
   {0xe0000000u, 0x380fffffu, 0x00000000u, 0x00000000u},
   {0x10000000u, 0x3ff00000u, 0x00000000u, 0x00000000u},
   {0x10000001u, 0x3ff00000u, 0x00000000u, 0x00000000u},
   {0x3f800000u, 0xa5000000u, 0x00000000u, 0x00000000u},
   {0xbf800000u, 0x25000000u, 0x00000000u, 0x00000000u},
   {0x3f800000u, 0xa4800000u, 0x00000000u, 0x00000000u},
   {0x3f800000u, 0xa5400000u, 0x00000000u, 0x00000000u},
   {0x3f800001u, 0xa5000000u, 0x00000000u, 0x00000000u},
   {0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u},
   {0xa7000000u, 0x33800000u, 0x3f800000u, 0x00000000u},
   {0xa7000000u, 0x33800000u, 0x3f800000u, 0x00000001u},
   {0x3f800000u, 0xb3000000u, 0xbf800000u, 0x33000000u}
  };
  static constexpr uint32_t expected[kCases][4]={
   {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
   {0x00000001u, 0x00000001u, 0x00000000u, 0x00000000u},
   {0x80000001u, 0x80000001u, 0x00000000u, 0x00000000u},
   {0x00000002u, 0x00000002u, 0x00000000u, 0x00000000u},
   {0x00000003u, 0x00000003u, 0x00000000u, 0x00000000u},
   {0x80000003u, 0x80000003u, 0x00000000u, 0x00000000u},
   {0x00800000u, 0x00800000u, 0x00000000u, 0x00000000u},
   {0x3f800000u, 0x3f800000u, 0x33800000u, 0x00000000u},
   {0x3f800001u, 0x3f800000u, 0x33800000u, 0x00000000u},
   {0xffffffffu, 0x3fefffffu, 0x00000000u, 0x00000000u},
   {0xffffffffu, 0xbfefffffu, 0x00000000u, 0x00000000u},
   {0x00000000u, 0x3ff00000u, 0x00000000u, 0x00000000u},
   {0xfffffffeu, 0x3fefffffu, 0x00000000u, 0x00000000u},
   {0x20000000u, 0x3ff00000u, 0x00000000u, 0x00000000u},
   {0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u},
   {0x33800000u, 0xa7000000u, 0x33800000u, 0xa7000000u},
   {0x33800000u, 0xa7000000u, 0x33800000u, 0xa7000000u},
   {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}
  };
  const std::string source=std::string("#version 450\n")+float_float::glsl+R"glsl(
layout(local_size_x=32) in;
layout(binding=0, std430) readonly buffer Input { uvec4 v[]; } args;
layout(binding=1, std430) writeonly buffer Output { uvec4 v[]; } outp;

void main(){
  uint i=gl_GlobalInvocationID.x;
  if(i>=18u)return;
  uvec4 u=args.v[i];
  if(i<9u){
    vec2 f=ff_from_f64_bits(u.xy);
    outp.v[i]=uvec4(floatBitsToUint(f32_from_f64_bits(u.xy)),floatBitsToUint(f),0u);
  }else if(i<15u){
    outp.v[i]=uvec4(f64_bits_from_ff(uintBitsToFloat(u.xy)),0u,0u);
  }else if(i<17u){
    vec3 v=uintBitsToFloat(u.xyz);
    if(u.w==0u){
      vec2 n=cff_renorm(vec4(v.x,v.y,0,0)).xy;
      vec2 m=cff_madd(vec4(v.x,0,0,0),vec4(v.z,v.y,v.z,0),vec4(v.z,0,v.z,0)).xy;
      outp.v[i]=floatBitsToUint(vec4(n,m));
    }else{
      vec2 n=cff_renorm(vec4(0,0,v.x,v.y)).zw;
      vec2 m=cff_madd(vec4(0,0,v.x,0),vec4(v.z,0,v.z,v.y),vec4(v.z,0,-v.z,0)).zw;
      outp.v[i]=floatBitsToUint(vec4(n,m));
    }
  }else{
    vec2 tp=ff_trunc(uintBitsToFloat(u.xy));
    vec2 tn=ff_trunc(uintBitsToFloat(u.zw));
    outp.v[i]=floatBitsToUint(vec4(tp,tn));
  }
}
)glsl";
  constexpr auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto preferred=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  Buffer src(ctx,sizeof(input),host,preferred),dst(ctx,sizeof(expected),host,preferred);
  std::memcpy(src.mapped,input,sizeof(input));src.flush(0,sizeof(input));
  std::memset(dst.mapped,0xa5,sizeof(expected));dst.flush(0,sizeof(expected));
  Kernel probe(ctx,source.c_str(),{&src,&dst});
  gpu_reference::CommandOwner cmd(ctx);cmd.allocate();const auto cb=cmd.command;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(cb,&bi),"float-float parity begin");
  gpu_resident::hostWrite(cb);probe.append(cb,{kCases,0,0,0,0},32);
  gpu_resident::hostRead(cb);check(vkEndCommandBuffer(cb),"float-float parity end");
  gpu_reference::submitAndWait(ctx,cb,"float-float parity");dst.invalidate(0,sizeof(expected));
  const auto* out=static_cast<const uint32_t*>(dst.mapped);
  for(unsigned i=0;i<kCases;++i)for(unsigned j=0;j<4;++j){
   if(out[4*i+j]!=expected[i][j]){
    std::fprintf(stderr,"VW_CPU_FF case=%u word=%u device=%08x expected=%08x\n",i,j,out[4*i+j],expected[i][j]);
    throw std::runtime_error("CPU parity: float-float bit interchange or cancellation mismatch");
   }
  }
  std::fprintf(stderr,"VW_CPU_FF cases=%u verified_fma=%d exact_ops=%d\n",kCases,int(ctx.verifiedFma),int(ctx.verifiedFmaExactOps));
 }
 // Run once per shared plan, before it enters the pool. No IQ, ring or tracker state.
 // A sparse, complex time-domain oracle avoids sharing an FFT implementation.
 static void qualifyAmbiguity(Context& ctx,SharedAmbiguity& item,const GpuGeometry& g,uint32_t correlation){
  using C=std::complex<double>;
  const auto started=std::chrono::steady_clock::now();
  const int64_t dmax=int64_t(g.delayMin)+g.delays-1;
  const bool ov=g.delayMin<=-int64_t(correlation)||dmax>=int64_t(correlation);
  const int64_t lo=ov?int64_t(g.delayMin):std::max<int64_t>(g.delayMin,1-int64_t(correlation));
  const int64_t hi=ov?dmax:std::min<int64_t>(dmax,int64_t(correlation)-1);
  if(item.output->bytes<item.doppler->bytes)throw std::logic_error("CPU parity: short CAF readback");
  if(lo>hi||!g.doppler||!g.channels)throw std::runtime_error("CPU parity: no observable ambiguity cell");
  gpu_reference::CommandOwner cmd(ctx);cmd.allocate();const auto cb=cmd.command;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(cb,&bi),"CPU parity begin");
  vkCmdFillBuffer(cb,item.reference->handle,0,item.reference->bytes,0);
  vkCmdFillBuffer(cb,item.surveillance->handle,0,item.surveillance->bytes,0);
  barrier(cb);
  struct Tap{uint32_t b;int64_t lag;C ref;};
  std::array<Tap,3> tapsArr{};
  size_t tapCount=0;
  tapsArr[tapCount++]={0,lo,{.75,-.5}};
  if(g.doppler>1)tapsArr[tapCount++]={g.doppler-1,hi,{-.25,.625}};
  if(g.doppler>2)tapsArr[tapCount++]={std::max(1u,g.doppler/3),(lo+hi)/2,{.5,.25}};
  const auto pulse=[](uint32_t ch,uint32_t b){return C(.25+double(ch%13)/32.,-.625+double(b%7)/16.);};
  const auto put=[&](Buffer& dst,uint64_t at,C v){
   const float z[]={float(v.real()),float(v.imag())};
   vkCmdUpdateBuffer(cb,dst.handle,8*at,8,z);
  };
  for(size_t ti=0;ti<tapCount;++ti){
   const auto& t=tapsArr[ti];
   const uint64_t refIdx=ov?(t.lag>0?uint64_t(g.range)-uint64_t(t.lag):uint64_t(-t.lag)):uint64_t(std::max<int64_t>(0,-t.lag));
   const uint64_t survIdx=ov?0ull:uint64_t(int64_t(refIdx)+t.lag);
   put(*item.reference,uint64_t(t.b)*g.range+refIdx,t.ref);
   for(uint32_t ch=0;ch<g.channels;++ch)
    put(*item.surveillance,(uint64_t(ch)*g.doppler+t.b)*g.range+survIdx,pulse(ch,t.b));
  }
  barrier(cb);
  item.referencePlan->append(cb,-1);item.rangePlan->append(cb,-1);computeBarrier(cb);
  appendMultiply(cb,*item.multiply,g.channels,g.range,g.doppler);computeBarrier(cb);
  item.rangeInversePlan->append(cb,1);computeBarrier(cb);
  if(item.gatherTiled)appendGatherTiled(cb,*item.gather,g.channels,g.range,g.doppler,g.delays,g.delayMin);
  else item.gather->append(cb,{g.doppler*g.delays*g.channels,g.range,g.doppler,g.delays,g.delayMin});
  computeBarrier(cb);item.dopplerPlan->append(cb,-1);barrier(cb);
  VkBufferCopy copy{0,0,item.doppler->bytes};
  vkCmdCopyBuffer(cb,item.doppler->handle,item.output->handle,1,&copy);
  gpu_resident::hostRead(cb);
  check(vkEndCommandBuffer(cb),"CPU parity end");gpu_reference::submitAndWait(ctx,cb,"CPU parity ambiguity");
  item.output->invalidate(0,item.doppler->bytes);
  const auto* raw=static_cast<const float*>(item.output->mapped);
  double worst=0,peak=0;
  std::vector<C> expected(g.doppler);
  for(uint32_t ch=0;ch<g.channels;++ch)for(uint32_t d=0;d<g.delays;++d){
   std::fill(expected.begin(),expected.end(),C{});
   const int64_t lag=int64_t(g.delayMin)+d;
   for(size_t ti=0;ti<tapCount;++ti){
    const auto& t=tapsArr[ti];
    if((lag-t.lag)%g.range==0){
     const C factor=pulse(ch,t.b)*std::conj(t.ref);
     for(uint32_t k=0;k<g.doppler;++k)
      expected[k]+=factor*std::polar(1.,-6.2831853071795864769*double((uint64_t(t.b)*k)%g.doppler)/g.doppler);
    }
   }
   for(uint32_t k=0;k<g.doppler;++k){
    const auto ix=((uint64_t(ch)*g.delays+d)*g.doppler+k)*2;
    const auto delta=C(raw[ix],raw[ix+1])-expected[k];
    const double err=std::norm(delta);
    if(!std::isfinite(err))throw std::runtime_error("CPU parity: nonfinite CAF");
    worst=std::max(worst,err);peak=std::max(peak,std::norm(expected[k]));
   }
  }
  const double rel=std::sqrt(worst/peak);
  std::fprintf(stderr,"VW_CPU_CAF range=%u bins=%u delays=%u channels=%u max_error_over_peak=%.9g ms=%.3f\n",
   g.range,g.doppler,g.delays,g.channels,rel,
   std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count());
  if(!std::isfinite(rel)||rel>5e-5)throw std::runtime_error("CPU parity: shared complex CAF mismatch");
 }
 SharedAmbiguity& getAmbiguity(Context& ctx,const GpuGeometry& g,uint32_t correlation,bool canonical){
  const AmbiguityKey key{g.range,g.doppler,g.delays,g.channels,correlation,g.delayMin,canonical};
  for(auto& item:ambiguities)if(item.key==key)return item;
  if(ambiguities.empty())qualifyFloatFloat(ctx);
  const uint64_t r=uint64_t(g.range)*g.doppler,m=uint64_t(g.doppler)*g.delays;
  constexpr auto device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  SharedAmbiguity item;item.key=key;
  item.reference=std::make_shared<Buffer>(ctx,r*8,device);
  item.surveillance=std::make_shared<Buffer>(ctx,r*g.channels*8,device);
  item.doppler=std::make_shared<Buffer>(ctx,m*g.channels*8,device);
  item.output=std::make_shared<Buffer>(ctx,canonical?64ull:(m*g.channels*8),host,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  const bool ambLut=ClutterPipeline::twiddleLut(ctx.candidate.properties.vendorID);
  const bool ov=g.delayMin<=-int64_t(correlation)||int64_t(g.delayMin)+g.delays-1>=int64_t(correlation);
  const uint32_t fwdPadL=correlation<g.range?correlation:0u, fwdPadR=correlation<g.range?g.range:0u;
  const auto [invPadL,invPadR]=inverseRangeZeroPad(g.range,g.delayMin,g.delays);
  item.referencePlan=std::make_shared<Plan>(ctx,*item.reference,g.range,g.doppler,ambLut,ov?0u:fwdPadL,ov?0u:fwdPadR);
  item.rangePlan=std::make_shared<Plan>(ctx,*item.surveillance,g.range,g.doppler*g.channels,ambLut,fwdPadL,fwdPadR);
  item.rangeInversePlan=std::make_shared<Plan>(ctx,*item.surveillance,g.range,g.doppler*g.channels,ambLut,invPadL,invPadR);
  item.dopplerPlan=std::make_shared<Plan>(ctx,*item.doppler,g.doppler,g.delays*g.channels,ambLut);
  const auto& lim=ctx.candidate.properties.limits;
  item.gatherTiled=lim.maxComputeWorkGroupInvocations>=256u&&lim.maxComputeWorkGroupSize[0]>=16u&&lim.maxComputeWorkGroupSize[1]>=16u&&lim.maxComputeSharedMemorySize>=4096u;
  item.multiply=std::make_shared<Kernel>(ctx,multiplySource,std::vector<Buffer*>{item.reference.get(),item.surveillance.get()});
  item.gather=std::make_shared<Kernel>(ctx,item.gatherTiled?gatherTiledSource:gatherSource,std::vector<Buffer*>{item.surveillance.get(),item.doppler.get()});
  if(!canonical)qualifyAmbiguity(ctx,item,g,correlation);
  ambiguities.push_back(std::move(item));
  return ambiguities.back();
 }
 std::shared_ptr<ClutterPipeline> getClutter(Context& ctx,const GpuGeometry& g,bool canonical){
  const ClutterKey key{g.clutterSamples,g.clutterBins,g.channels,canonical};
  for(auto& item:clutters)if(item.key==key)return item.clutter;
  auto c=std::make_shared<ClutterPipeline>(ctx,g,false,false,true,canonical,true);
  clutters.push_back({key,c});
  return c;
 }
 std::shared_ptr<Buffer> getBuffer(std::vector<std::shared_ptr<Buffer>>& list,Context& ctx,uint64_t bytes,VkMemoryPropertyFlags req,VkMemoryPropertyFlags pref=0){
  for(auto& b:list)if(b->bytes==bytes&&(b->properties&req)==req)return b;
  auto b=std::make_shared<Buffer>(ctx,bytes,req,pref);
  list.push_back(b);
  return b;
 }
 std::shared_ptr<Buffer> getTransientScratch(Context& ctx,uint64_t required){
  const uint64_t target=std::max(required,minTransientScratchBytes);
  constexpr auto device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  if(!transientScratch||transientScratch->bytes<target)
   transientScratch=std::make_shared<Buffer>(ctx,target,device);
  return transientScratch;
 }
};
class ResidentFramePipeline {
public:
 using ProducerReceipt=canonical_gpu_detections::ProducerReceipt;
 using ExclusionReason=canonical_gpu_detections::ExclusionReason;
 struct CanonicalEndpoint {
  integration::matched_cfar::FrameStamp stamp{};
  std::array<uint64_t,8> newestFirst{};
  uint32_t available=0;
  uint64_t trackerTimestamp=0, consumedSequence=0;
 };
 struct CanonicalProducts {
  // Only valid on successful finish. Detector records and current track
  // measurements include exact lineage; kinematics use checkpoint schema 5.
  std::vector<uint32_t> detections,measurements,checkpoint,presentationMap;
  TrackerResult tracker{};
  canonical_gpu_detections::Accounting accounting{};
  ProducerReceipt coverage{};
  conditioning::AtscPilotReceipt::Words atscPilot{};
  ResidentFrameOutputs::ClutterEnergy clutterEnergy{};
  ResidentFrameOutputs::ClutterGuard clutterGuard{};
  ResidentFrameOutputs::FmHdMetrics fmHdMetrics{};
 };
 struct CanonicalInput {
  Context& context;
  const ResidentFrameConfig& config;
  const CanonicalEndpoint& endpoint;
  Buffer& nativeCaf;
  Buffer& fused;
  Buffer* selectedComplex;
  Buffer* fusionWeights;
  gpu_postprocess::Stage& postprocess;
 };
 using ConsumeBatch=std::function<void(VkCommandBuffer,Buffer& descriptors,Buffer& phases,
     Buffer& stamp,Buffer& status,uint32_t families,uint32_t phaseCount)>;
 class CanonicalProducer {
 public:
  virtual ~CanonicalProducer()=default;
  using Stamp=integration::matched_cfar::FrameStamp;
  virtual void warmup(Context&){}
  virtual bool supportsBatchedPrepare() const { return false; }
  virtual void recordPrepareSource(VkCommandBuffer,Context&,const ResidentFrameConfig&,gpu_reference::Stage&,
      Buffer*,Buffer*,uint32_t,const Stamp&){ throw std::logic_error("Batched prepareSource unsupported"); }
  virtual void prepareSource(Context&,const ResidentFrameConfig&,gpu_reference::Stage&,
      Buffer*,Buffer*,uint32_t,const Stamp&)=0;
  virtual Buffer* eligibilityBuffer() const=0;
  // Record consume after scoring in the same command. Producer must fence
  // before retiring or rebinding any leased buffer/descriptor. All ready banks
  // must be ranked, including those that yield zero testable nominations.
  virtual bool tryRecordProduce(VkCommandBuffer,const CanonicalInput&,const ConsumeBatch&,
      ProducerReceipt&,std::function<void()>&){ return false; }
  virtual ProducerReceipt produce(const CanonicalInput&,const ConsumeBatch& consume)=0;
  virtual void abort() noexcept=0;
  virtual void reset()=0;
 };
 struct CanonicalRoute {
  std::unique_ptr<CanonicalProducer> producer;
  gpu_tracker::CanonicalPolicy trackerPolicy{};
  uint32_t detectionCapacity=0,familyCapacity=0;
  double nominalPfa=0,ordinaryPfaFraction=0,upstreamSpatialTrials=1;
  bool refineDopplerPhase=false;
  // Source acquisition identity is independent of the resident cohort epoch
  // (the latter may be a lane ordinal). Raw sample widths are pre-decimation.
  uint64_t sourceEpoch=0,sourcePlan=0,sourceSamplesPerCpi=0;
  uint32_t sourceLane=0;
  bool accepts(const integration::matched_cfar::FrameStamp& stamp,uint64_t nextGeneration)const{
   return nextGeneration&&stamp.valid()&&!stamp.batch&&stamp.sequence&&
    stamp.epoch!=UINT64_MAX&&(sourceEpoch==UINT64_MAX||stamp.epoch==sourceEpoch)&&
    stamp.plan==sourcePlan&&stamp.lane==sourceLane&&
    stamp.sourceGeneration==nextGeneration&&stamp.endSample-stamp.firstSample==sourceSamplesPerCpi;
  }
 };
private:
 friend class ResidentModule;
 friend struct SharedInputSession;
 friend class ResidentWidebandIngress;
 using F=std::complex<float>;
 using D=std::complex<double>;
 const ResidentFrameConfig config_; // Validate unsupported modes before device allocation.
 std::shared_ptr<Context> contextOwner_;
 Context& context_;
 const bool deviceIngress_;
 std::unique_ptr<CanonicalRoute> canonical_;
 const bool optQueueEligible_;
 static bool optQueueEnabled(){
  return ::blah2::shippingOptEnabled("VW_OPT_QUEUE", false);
 }
 static uint32_t optQueueInlineDetCap(uint32_t cells){
  uint32_t cap=4096u;
  if(const char* v=std::getenv("VW_OPT_QUEUE_INLINE_DET_CAP"); v&&*v){
   char* end=nullptr;
   const unsigned long parsed=std::strtoul(v,&end,10);
   if(end&&*end=='\0')cap=parsed>UINT32_MAX?UINT32_MAX:uint32_t(parsed);
  }
  return std::min(cells,cap);
 }
 static bool computeOptQueueEligible(const ResidentFrameConfig& c,bool deviceIngress,bool canonical){
  return optQueueEnabled()&&!canonical&&deviceIngress&&c.geometry.channels==1&&
   !c.replayMaxBytes&&!c.tracker.enabled&&
   (!c.postprocess.enabled||c.postprocess.integrationCpis==1||c.postprocess.integrationCpis>2);
 }
 static ResidentFrameConfig plan(ResidentFrameConfig config,const CanonicalRoute* route){
  if(config.realOnlyFused&&(route||config.fusion.mode!=0||config.geometry.channels!=1||config.replayMaxBytes||config.selectedComplex))
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED realOnlyFused configuration");
  if(config.postprocess.omitFinalDisplay&&(route||config.fusion.mode!=0||config.geometry.channels!=1||config.replayMaxBytes||!config.postprocess.detection))
   throw std::invalid_argument("GPU_RESIDENT_UNSUPPORTED omitFinalDisplay configuration");
  if(route){
   if(!route->producer||!route->detectionCapacity||route->familyCapacity>3u*4096u||
      !route->sourcePlan||!route->sourceSamplesPerCpi||
      !config.postprocess.enabled||!config.postprocess.detection||!config.tracker.enabled||
      config.postprocess.integrationCpis!=8||config.replayMaxBytes||
      !std::isfinite(route->nominalPfa)||route->nominalPfa<=0||route->nominalPfa>=1||
      !std::isfinite(route->ordinaryPfaFraction)||route->ordinaryPfaFraction<=0||
      route->ordinaryPfaFraction>1||!(route->upstreamSpatialTrials>=1&&route->upstreamSpatialTrials<=360)||
      !gpu_tracker::sameDouble(config.postprocess.pfa*route->upstreamSpatialTrials,route->nominalPfa))
    throw std::invalid_argument("Resident canonical fixed-publication route or PFA binding invalid");
   // The plan supplies the existing ordinary fraction. When phase-coherent
   // family search is enabled, it reserves half the PFA budget; power-only
   // canonical mode retains the full ordinary budget.
   config.postprocess.pfa*=route->ordinaryPfaFraction*(route->familyCapacity?0.5:1.0);
  }else if(config.publishPresentationMap)
   throw std::invalid_argument("Resident presentation map requires canonical fixed-publication route");
  return gpu_resident::validate(config);
 }
 std::shared_ptr<SharedLanePool> sharedPool_;
 bool deferredReferencePrepare_=false;
 std::function<void(VkCommandBuffer)> deferredPromote_;
 std::shared_ptr<Buffer> reference_,surveillance_,doppler_,output_;
 std::shared_ptr<Plan> referencePlan_,rangePlan_,rangeInversePlan_,dopplerPlan_;
 std::shared_ptr<Kernel> multiply_,gather_;
 bool gatherTiled_=false;
 struct Workspace {
  const ResidentFrameConfig& config;
  std::shared_ptr<ClutterPipeline> clutter;
  std::shared_ptr<Buffer> canonical,fused,fusedReal,presentationBuffer;
  std::unique_ptr<Buffer> deviceCanonical,selectedComplex,selectedComplexReadback,fusedReadback,status,statusReadback,atscStateReadback,fmHdScalarsReadback,energyPartials,fusionWeights,fusionWeightsUpload,refinementWeights,refinementWeightsUpload,postprocessInlineStaging,probeStatus,probeReadback;
  gpu_postprocess::Stage::InlineStagingLayout inlineStagingLayout{};
  std::unique_ptr<Buffer> replayRaw,replayReference,replayBank;
  // Stage descriptors/plans die before the canonical and borrowed native storage.
  std::unique_ptr<gpu_reference::Stage> referenceStage;
  std::unique_ptr<gpu_postprocess::Stage> postprocessStage;
  // Usually the native refinement reference buffer is large enough to double
  // as postprocess scratch.  That is an optimization, not a geometry contract:
  // larger clutter filters can legitimately leave a smaller borrowed buffer.
  // Keep the zero-allocation fast path and allocate dedicated device storage
  // only when the actual postprocess layout requires it.
  std::shared_ptr<Buffer> dedicatedPostprocessScratch;
  std::shared_ptr<Buffer> postWhScratch;
  std::unique_ptr<gpu_sparse_eca_cd::Stage> sparseEcaCd;
  std::unique_ptr<Kernel> referenceCast,referencePack,surveillanceCast,subtract,surveillancePack,subtractPack,energyReduce,fusion,presentationDownsample,guardedAdvance;
  std::unique_ptr<Kernel> subtractToScratch,packScratchToSurv,f64ToScratch,scratchToF64Energy;
  std::unique_ptr<Kernel> probeCastRaw,probeCastRemod,probeCastSurv0,probeResidual,probeEnergyReduce;
  bool fusionTiled=false,fusionLevelsFused=false;
  std::unique_ptr<gpu_native::Timestamps> timestamps;
  gpu_resident::Commands commands; // Destroy commands before anything they reference.
  const uint32_t capacity;
  // One count owns allocation, initial angles, checkpoint recalibration and
  // postprocess validation. A non-4x scan must never be relabelled as 4x.
  const uint32_t refinementBeamCount;
  Buffer& radarInput(){return deviceCanonical?*deviceCanonical:*canonical;}
  Workspace(ResidentFramePipeline& owner,uint32_t channels,bool cacheInput):config(owner.config_),commands(owner.context_),capacity(channels),
   refinementBeamCount(config.postprocess.bearingScanBeams?config.postprocess.bearingScanBeams:config.fusion.beams*4u){
   auto& context=owner.context_;
   const auto& config=owner.config_;
   auto g=config.geometry;
   g.channels=channels;
   const bool optQueue=owner.optQueueEligible_;
   const bool deferredClutter=bool(owner.canonical_)||optQueue;
   clutter=owner.sharedPool_?owner.sharedPool_->getClutter(context,g,deferredClutter):std::make_shared<ClutterPipeline>(context,g,false,false,true,deferredClutter,true);
   referenceStage=std::make_unique<gpu_reference::Stage>(context,config.reference,g.clutterSamples,config.inputChannels,config.sampleRate,clutter->borrowedReference(),clutter->borrowedWork(),bool(owner.canonical_));
   constexpr auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
   constexpr auto preferred=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
   // Late allocations coexist with initialized full ambiguity and clutter plans.
   // Their requirements (not requested bytes) remain charged to the same caps.
   canonical=owner.sharedPool_?owner.sharedPool_->getBuffer(owner.sharedPool_->canonicals,context,uint64_t(g.clutterSamples)*config.inputChannels*16,owner.deviceIngress_?VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT:host,owner.deviceIngress_?0:preferred):std::make_shared<Buffer>(context,uint64_t(g.clutterSamples)*config.inputChannels*16,owner.deviceIngress_?VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT:host,owner.deviceIngress_?0:preferred);
   // Discrete devices read the same FP64 capture in reference synthesis,
   // surveillance casting and subtraction. Upload once; keep every operation
   // and diagnostic value unchanged. Unified memory already needs no copy.
   if((owner.canonical_||cacheInput)&&!(canonical->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
    deviceCanonical=std::make_unique<Buffer>(context,canonical->bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   fused=owner.sharedPool_?owner.sharedPool_->getBuffer(owner.sharedPool_->fuseds,context,uint64_t(g.doppler)*g.delays*16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT):std::make_shared<Buffer>(context,uint64_t(g.doppler)*g.delays*16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if(!owner.canonical_){
    if(config.realOnlyFused){
     const uint64_t realBytes=uint64_t(g.doppler)*g.delays*8;
     fusedReal=owner.sharedPool_?owner.sharedPool_->getBuffer(owner.sharedPool_->fusedReals,context,realBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT):std::make_shared<Buffer>(context,realBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
     fusedReadback=std::make_unique<Buffer>(context,realBytes,host,preferred);
    }else{
     fusedReadback=std::make_unique<Buffer>(context,fused->bytes,host,preferred);
    }
   }
   if(config.selectedComplex){
    selectedComplex=std::make_unique<Buffer>(context,fused->bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if(!owner.canonical_)
     selectedComplexReadback=std::make_unique<Buffer>(context,fused->bytes,host,preferred);
   }
   status=std::make_unique<Buffer>(context,gpu_resident::words*4,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if(!owner.canonical_)
    statusReadback=std::make_unique<Buffer>(context,gpu_resident::words*4*(optQueue?2u:1u),host,preferred);
   const uint64_t refGroups=(uint64_t(g.clutterSamples)+127u)/128u;
   const uint64_t survBatchGroups=(uint64_t(g.clutterSamples)*channels+127u)/128u;
   const uint64_t subtractPackBatchGroups=uint64_t(channels)*((uint64_t(config.correlation)*g.doppler+127u)/128u);
   const uint64_t maxPartials=std::max<uint64_t>({1ull,refGroups,survBatchGroups,subtractPackBatchGroups});
   energyPartials=std::make_unique<Buffer>(context,maxPartials*sizeof(float),VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if(config.replayMaxBytes){
    if(config.replayMaxBytes>resident_replay::byteLimit||!config.postprocess.replaySnapshot||!config.postprocess.detection||!referenceStage)
     throw std::invalid_argument("Resident replay requires bounded captured detector state");
    replayRaw=std::make_unique<Buffer>(context,canonical->bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    replayReference=std::make_unique<Buffer>(context,uint64_t(g.clutterSamples)*16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    replayBank=std::make_unique<Buffer>(context,uint64_t(g.doppler)*g.delays*std::max(1u,config.fusion.beams)*8,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   }
   std::shared_ptr<Buffer> sharedAtsc;
   std::shared_ptr<gpu_reference::AtscRemodStage::SharedScratch> sharedRemodScratch;
   if(owner.sharedPool_&&(config.reference.atscPilotAided||config.reference.atscRemodulation||config.reference.ofdmConditioning.enabled||config.reference.fmHdConditioning.enabled)){
    const bool zeroCopyDed=bool(owner.canonical_)&&config.reference.mode==ReferenceMode::capturedDedicated&&
     !config.reference.referenceChannels.empty()&&config.reference.referenceChannels.front()==0u;
    if(!zeroCopyDed)
     sharedAtsc=owner.sharedPool_->getBuffer(owner.sharedPool_->atscResults,context,uint64_t(g.clutterSamples)*16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if(config.reference.atscRemodulation){
     if(!owner.sharedPool_->atscRemodScratch)
      owner.sharedPool_->atscRemodScratch=std::make_shared<gpu_reference::AtscRemodStage::SharedScratch>();
     sharedRemodScratch=owner.sharedPool_->atscRemodScratch;
    }
   }
   referenceStage->bind(radarInput(),std::move(sharedAtsc),std::move(sharedRemodScratch));
   if(!owner.canonical_&&referenceStage->atscState())
    atscStateReadback=std::make_unique<Buffer>(context,sizeof(conditioning::AtscPilotReceipt::Words),host,preferred);
   if(!owner.canonical_&&referenceStage->fmHdScalars())
    fmHdScalarsReadback=std::make_unique<Buffer>(context,uint64_t(gpu_reference::FmHdReferenceStage::kScalarWords)*4ull,host,preferred);
   Buffer* referenceInput=&referenceStage->referenceBuffer();
   referenceCast=std::make_unique<Kernel>(context,gpu_resident::referenceSource,
     std::vector<Buffer*>{referenceInput,&clutter->residentReference(),status.get(),energyPartials.get()});
   referencePack=std::make_unique<Kernel>(context,gpu_resident::referencePackSource,
     std::vector<Buffer*>{&referenceStage->ambiguityReferenceBuffer(),owner.reference_.get(),status.get()});
   surveillanceCast=std::make_unique<Kernel>(context,gpu_resident::surveillanceSource,
     std::vector<Buffer*>{&radarInput(),&clutter->residentSurveillance(),status.get(),energyPartials.get()});
   subtract=std::make_unique<Kernel>(context,gpu_resident::subtractSource,
     std::vector<Buffer*>{&radarInput(),&clutter->residentEstimate(),status.get(),&clutter->residentBaseline(),energyPartials.get()});
   surveillancePack=std::make_unique<Kernel>(context,gpu_resident::surveillancePackSource,
     std::vector<Buffer*>{&radarInput(),owner.surveillance_.get(),status.get()});
   subtractPack=std::make_unique<Kernel>(context,gpu_resident::subtractPackSource,
     std::vector<Buffer*>{&radarInput(),&clutter->residentEstimate(),owner.surveillance_.get(),status.get(),&clutter->residentBaseline(),energyPartials.get()});
   energyReduce=std::make_unique<Kernel>(context,gpu_resident::energyReduceSource,
     std::vector<Buffer*>{energyPartials.get(),status.get()});
   if(config.reference.atscRemodClutterAuto){
    if(!referenceStage->hasAtscRemod())
     throw std::invalid_argument("Resident auto-clutter guard requires active ATSC remodulation stage");
    probeStatus=std::make_unique<Buffer>(context,32,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    probeReadback=std::make_unique<Buffer>(context,32,host,preferred);
    probeCastRaw=std::make_unique<Kernel>(context,gpu_reference::probeCastSource,
     std::vector<Buffer*>{&radarInput(),&clutter->residentReference()});
    probeCastRemod=std::make_unique<Kernel>(context,gpu_reference::probeCastSource,
     std::vector<Buffer*>{&referenceStage->altClutterBuffer(),&clutter->residentReference()});
    probeCastSurv0=std::make_unique<Kernel>(context,gpu_reference::probeCastSource,
     std::vector<Buffer*>{&radarInput(),&clutter->residentSurveillance()});
    probeResidual=std::make_unique<Kernel>(context,gpu_reference::probeResidualSource,
     std::vector<Buffer*>{&radarInput(),&referenceStage->atscRawF32Buffer(),&clutter->residentBaseline(),
      &clutter->residentEstimate(),energyPartials.get()});
    probeEnergyReduce=std::make_unique<Kernel>(context,gpu_resident::energyReduceSource,
     std::vector<Buffer*>{energyPartials.get(),probeStatus.get()});
   }
   if(config.sparseEcaCd.enabled){
    const uint64_t scratchBytes=uint64_t(g.clutterSamples)*8ull;
    postWhScratch=owner.sharedPool_
     ?owner.sharedPool_->getTransientScratch(context,scratchBytes)
     :std::make_shared<Buffer>(context,scratchBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    // Read the dedicated raw reference channel directly from radarInput() so
    // clutter->beginFrameResident() never clobbers borrowedReference() (native_->cache_)
    // and Sparse ECA-CD matches CPU CanonicalRadar's raw-reference contract.
    const uint32_t sparseRefOff=config.reference.referenceChannels.front()*g.clutterSamples;
    sparseEcaCd=std::make_unique<gpu_sparse_eca_cd::Stage>(
     context,config.sparseEcaCd,g.clutterSamples,radarInput(),*postWhScratch,sparseRefOff,true);
    subtractToScratch=std::make_unique<Kernel>(context,gpu_resident::subtractToScratchSource,
     std::vector<Buffer*>{&radarInput(),&clutter->residentEstimate(),postWhScratch.get(),status.get(),&clutter->residentBaseline()});
    packScratchToSurv=std::make_unique<Kernel>(context,gpu_resident::packScratchToSurvSource,
     std::vector<Buffer*>{postWhScratch.get(),owner.surveillance_.get(),status.get(),energyPartials.get(),
      &sparseEcaCd->residualBuffer(),&sparseEcaCd->stateBuffer()});
    f64ToScratch=std::make_unique<Kernel>(context,gpu_resident::f64ToScratchSource,
     std::vector<Buffer*>{&radarInput(),postWhScratch.get()});
    scratchToF64Energy=std::make_unique<Kernel>(context,gpu_resident::scratchToF64EnergySource,
     std::vector<Buffer*>{&radarInput(),&sparseEcaCd->residualBuffer(),&sparseEcaCd->stateBuffer(),energyPartials.get()});
   }
   if(config.fusion.mode!=0){
    const uint64_t weightCount=uint64_t(config.fusion.beams)*config.geometry.channels;
    fusionWeights=std::make_unique<Buffer>(context,weightCount*sizeof(std::complex<float>),VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if(!owner.canonical_)
     fusionWeightsUpload=std::make_unique<Buffer>(context,fusionWeights->bytes,host,preferred);
    const double waveNumber=6.283185307179586476925286766559*config.fusion.frequencyHz/299792458.0;
    const double normalization=1.0/std::sqrt(double(config.geometry.channels));
    const auto initializeWeights=[&](Buffer& buffer,uint32_t beams){auto* target=static_cast<std::complex<float>*>(buffer.mapped);
    for(uint32_t beam=0;beam<beams;++beam){
     const double beamAngle=6.283185307179586476925286766559*double(beam)/beams;
     for(uint32_t channel=0;channel<config.geometry.channels;++channel){
      const double elementAngle=config.fusion.element0Rad+channel*config.fusion.elementStepRad;
      const double phase=waveNumber*config.fusion.radiusM*std::cos(elementAngle-beamAngle);
      target[uint64_t(beam)*config.geometry.channels+channel]=
       std::complex<float>(normalization*std::cos(phase),normalization*std::sin(phase));
     }
    }buffer.flush(0,buffer.bytes);};
    if(fusionWeightsUpload)initializeWeights(*fusionWeightsUpload,config.fusion.beams);
    if(config.postprocess.integrationCpis>2){
     refinementWeights=std::make_unique<Buffer>(context,uint64_t(refinementBeamCount)*config.geometry.channels*sizeof(std::complex<float>),VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
     if(!owner.canonical_){
      refinementWeightsUpload=std::make_unique<Buffer>(context,refinementWeights->bytes,host,preferred);
      auto* target=static_cast<std::complex<float>*>(refinementWeightsUpload->mapped);
     for(uint32_t beam=0;beam<refinementBeamCount;++beam){const double beamAngle=6.283185307179586476925286766559*double(beam)/refinementBeamCount;
      for(uint32_t channel=0;channel<config.geometry.channels;++channel){const uint32_t physical=config.postprocess.bearingChannelMapping.empty()?channel:config.postprocess.bearingChannelMapping[channel];
       const double elementAngle=config.fusion.element0Rad+physical*config.fusion.elementStepRad;
       const double phase=waveNumber*config.fusion.radiusM*std::cos(elementAngle-beamAngle);
       target[uint64_t(beam)*config.geometry.channels+channel]=std::complex<float>(normalization*std::cos(phase),normalization*std::sin(phase));}}
     refinementWeightsUpload->flush(0,refinementWeightsUpload->bytes);}
    }
   }
   if(config.postprocess.enabled){
    Buffer* scratch=&clutter->borrowedReference();
    const auto required=gpu_postprocess::layout(config.geometry.doppler,config.geometry.delays,config.postprocess.integrationCpis).bytes;
    if(scratch->bytes<required||(config.replayMaxBytes&&config.reference.atscRemodClutterAuto)){
     constexpr auto device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
     dedicatedPostprocessScratch=owner.sharedPool_?owner.sharedPool_->getTransientScratch(context,required):std::make_shared<Buffer>(context,required,device);
     scratch=dedicatedPostprocessScratch.get();
    }
    std::shared_ptr<Buffer> sharedCp,sharedTb;
    if(owner.sharedPool_){
     const uint64_t cells=uint64_t(config.geometry.doppler)*config.geometry.delays;
     sharedCp=owner.sharedPool_->getBuffer(owner.sharedPool_->currentPowers,context,cells*8,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
     if(config.postprocess.integrationCpis>2){
      const uint32_t banks=track_before_detect::bankCount(config.postprocess.integrationCpis);
      sharedTb=owner.sharedPool_->getBuffer(owner.sharedPool_->tbdBanks,context,cells*(banks+1u)*8,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
     }
    }
    postprocessStage=std::make_unique<gpu_postprocess::Stage>(context,config.postprocess,
     config.geometry.doppler,config.geometry.delays,uint32_t(config.sampleRate),*fused,*scratch,*owner.output_,
     refinementWeights?owner.doppler_.get():nullptr,
     refinementWeights.get(),config.geometry.channels,refinementWeights?refinementBeamCount:0u,bool(owner.canonical_),
     std::move(sharedCp),std::move(sharedTb));
    if(owner.canonical_&&config.publishPresentationMap){
     const auto geom=gpu_resident::presentationGeometry(config.geometry.doppler,config.geometry.delays);
     const uint64_t presBytes=uint64_t(geom.totalWords)*4;
     presentationBuffer=owner.sharedPool_
      ?owner.sharedPool_->getBuffer(owner.sharedPool_->presentationMaps,context,presBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
      :std::make_shared<Buffer>(context,presBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
     presentationDownsample=std::make_unique<Kernel>(context,gpu_resident::presentationDownsampleSource,
      std::vector<Buffer*>{&postprocessStage->integration32Buffer(),&postprocessStage->metadataBuffer(),presentationBuffer.get()});
    }
   }
   {
    const auto& lim=context.candidate.properties.limits;
    const bool canTile16=lim.maxComputeWorkGroupInvocations>=256u&&
     lim.maxComputeWorkGroupSize[0]>=16u&&lim.maxComputeWorkGroupSize[1]>=16u;
    const bool coherent=config.fusion.mode!=0;
    if(canTile16&&owner.canonical_&&postprocessStage&&postprocessStage->fastProductsOnly()&&!replayBank&&!selectedComplex){
     fusionTiled=true;fusionLevelsFused=true;
     std::vector<Buffer*> bindings{owner.doppler_.get(),fused.get(),status.get(),
      &postprocessStage->metadataBuffer(),&postprocessScratch(),
      &postprocessStage->integration32Buffer(),&postprocessStage->angleHistoryBuffer()};
     if(coherent)bindings.push_back(fusionWeights.get());
     fusion=std::make_unique<Kernel>(context,gpu_resident::fusionLevelsTiledShader(coherent).c_str(),bindings);
    }else if(canTile16){
     fusionTiled=true;fusionLevelsFused=false;
     std::vector<Buffer*> bindings{owner.doppler_.get(),fused.get(),status.get()};
     if(coherent)bindings.push_back(fusionWeights.get());
     if(replayBank)bindings.push_back(replayBank.get());
     if(selectedComplex)bindings.push_back(selectedComplex.get());
     if(fusedReal)bindings.push_back(fusedReal.get());
     fusion=std::make_unique<Kernel>(context,gpu_resident::fusionTiledShader(coherent,bool(replayBank),bool(selectedComplex),bool(fusedReal)).c_str(),bindings);
    }else{
     fusionTiled=false;fusionLevelsFused=false;
     std::vector<Buffer*> bindings{owner.doppler_.get(),fused.get(),status.get()};
     if(coherent)bindings.push_back(fusionWeights.get());
     if(replayBank)bindings.push_back(replayBank.get());
     if(selectedComplex)bindings.push_back(selectedComplex.get());
     if(fusedReal)bindings.push_back(fusedReal.get());
     fusion=std::make_unique<Kernel>(context,gpu_resident::fusionShader(coherent,bool(replayBank),bool(selectedComplex),bool(fusedReal)).c_str(),bindings);
    }
   }
   if(optQueue&&postprocessStage){
    inlineStagingLayout=postprocessStage->inlineStagingLayout(optQueueInlineDetCap(config.geometry.doppler*config.geometry.delays));
    if(inlineStagingLayout.totalBytes)
     postprocessInlineStaging=std::make_unique<Buffer>(context,inlineStagingLayout.totalBytes,host,preferred);
    if(config.postprocess.integrationCpis>2){
     guardedAdvance=std::make_unique<Kernel>(context,gpu_resident::guardedAdvanceSource,
      std::vector<Buffer*>{&postprocessStage->metadataBuffer(),&clutter->residentStatusReceipt(),status.get()});
    }
   }
   timestamps=std::make_unique<gpu_native::Timestamps>(context);
   const uint32_t batches=(config.geometry.channels+channels-1)/channels;
   commands.allocate(2+3*batches);
   const auto copyStatusReadback=[&](VkCommandBuffer cb,uint64_t dstOffset=0){
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
     VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&mb,0,nullptr,0,nullptr);
    VkBufferCopy statusCopy{0,dstOffset,status->bytes};
    vkCmdCopyBuffer(cb,status->handle,statusReadback->handle,1,&statusCopy);
   };
   VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   auto command=commands.handles[0];
   const bool traceRefCmdTs=::blah2::vw_trace::enabled();
   check(vkBeginCommandBuffer(command,&begin),"resident reference recording");
   if(traceRefCmdTs)timestamps->begin(command,9);
   gpu_resident::hostWrite(command);
   vkCmdFillBuffer(command,status->handle,0,status->bytes,0);
   barrier(command);
   if(deviceCanonical&&!referenceStage->hasAtscRemod()){VkBufferCopy upload{0,0,canonical->bytes};
    vkCmdCopyBuffer(command,canonical->handle,deviceCanonical->handle,1,&upload);barrier(command);}
   referenceStage->append(command);
   timestamps->begin(command,0);
   const uint32_t n=g.clutterSamples;
   int64_t rotation=int64_t(g.clutterDelayMin)%n;
   if(rotation<0)rotation+=n;
   timestamps->begin(command,5);
   referenceCast->append(command,{n,n,0,uint32_t(rotation),0});
   computeBarrier(command);
   energyReduce->append(command,{128u,(n+127u)/128u,gpu_resident::referenceEnergy,0u,0});
   computeBarrier(command);
   timestamps->end(command,5);
   timestamps->begin(command,6);
   const int64_t dmax=int64_t(g.delayMin)+g.delays-1;
   const bool ov=g.delayMin<=-int64_t(config.correlation)||dmax>=int64_t(config.correlation);
   if(ov){
    const uint32_t neg=g.delayMin<0?uint32_t(-int64_t(g.delayMin)):0u, pos=dmax>0?uint32_t(dmax):0u;
    referencePack->append(command,{g.range*g.doppler,g.range,config.correlation,config.correlation*g.doppler,int32_t(neg|(pos<<16))});
   }else referencePack->append(command,{config.correlation*g.doppler,g.range,config.correlation,0,0});
   barrier(command);
   timestamps->end(command,6);
   if(replayRaw){VkBufferCopy rawCopy{0,0,replayRaw->bytes},referenceCopy{0,0,replayReference->bytes};
    vkCmdCopyBuffer(command,radarInput().handle,replayRaw->handle,1,&rawCopy);
    vkCmdCopyBuffer(command,referenceInput->handle,replayReference->handle,1,&referenceCopy);barrier(command);}
   timestamps->end(command,0);
   if(!owner.canonical_){
    copyStatusReadback(command);
    if(atscStateReadback){
     VkBufferCopy atscCopy{0,0,atscStateReadback->bytes};
     vkCmdCopyBuffer(command,referenceStage->atscState()->handle,atscStateReadback->handle,1,&atscCopy);
    }
    if(fmHdScalarsReadback){
     VkBufferCopy fmCopy{0,0,fmHdScalarsReadback->bytes};
     vkCmdCopyBuffer(command,referenceStage->fmHdScalars()->handle,fmHdScalarsReadback->handle,1,&fmCopy);
    }
    gpu_resident::hostRead(command);
   }
   if(traceRefCmdTs)timestamps->end(command,9);
   check(vkEndCommandBuffer(command),"resident reference recording");
   uint32_t mapping=0;
   for(uint32_t i=0;i<config.geometry.channels;++i)mapping|=config.surveillanceChannels[i]<<(4*i);
   for(uint32_t batch=0,first=0;first<config.geometry.channels;++batch,first+=channels){
    const uint32_t active=std::min(channels,config.geometry.channels-first);
    command=commands.handles[2+3*batch];
    check(vkBeginCommandBuffer(command,&begin),"resident input recording");
    gpu_resident::hostWrite(command);
    barrier(command);
    timestamps->begin(command,1);
    surveillanceCast->append(command,{n*channels,n,first,active,int32_t(mapping)});
    computeBarrier(command);
    energyReduce->append(command,{128u,(n*channels+127u)/128u,gpu_resident::preClutterEnergy,0u,0});
    barrier(command);
    timestamps->end(command,1);
    if(!owner.canonical_&&!optQueue){copyStatusReadback(command);gpu_resident::hostRead(command);}
    check(vkEndCommandBuffer(command),"resident input recording");
    command=commands.handles[3+3*batch];
    check(vkBeginCommandBuffer(command,&begin),"resident subtraction recording");
    barrier(command);
    timestamps->begin(command,2);
    subtract->append(command,{n*active,n,first,mapping,0});
    computeBarrier(command);
    const bool traceTimestamps=::blah2::vw_trace::enabled();
    if(sparseEcaCd){
     if(traceTimestamps)timestamps->begin(command,7);
     for(uint32_t c=first;c<first+active;++c){
      const uint32_t srcCh=config.surveillanceChannels[c];
      f64ToScratch->append(command,{n,n,srcCh,0u,0});
      computeBarrier(command);
      sparseEcaCd->append(command,false);
      computeBarrier(command);
      scratchToF64Energy->append(command,{n,n,srcCh,0u,0});
      computeBarrier(command);
      energyReduce->append(command,{128u,(n+127u)/128u,gpu_resident::postClutterEnergy,0u,0});
      computeBarrier(command);
     }
     if(traceTimestamps)timestamps->end(command,7);
    }else{
     energyReduce->append(command,{128u,(n*active+127u)/128u,gpu_resident::postClutterEnergy,0u,0});
     computeBarrier(command);
    }
    // Separate dispatch after a full memory barrier: no in-place read/write race.
    for(uint32_t c=first;c<first+active;++c)
     surveillancePack->append(command,{config.correlation*g.doppler,g.range,config.correlation,n,int32_t(c|(config.surveillanceChannels[c]<<8))});
    barrier(command);
    // Only the diagnostic residual route writes raw input. Copy its exact
    // completed channel intervals back before the existing host observation.
    if(deviceCanonical){for(uint32_t c=first;c<first+active;++c){
     const uint64_t offset=uint64_t(config.surveillanceChannels[c])*n*16;
     VkBufferCopy residual{offset,offset,uint64_t(n)*16};
     vkCmdCopyBuffer(command,deviceCanonical->handle,canonical->handle,1,&residual);}
     barrier(command);}
    timestamps->end(command,2);
    if(!owner.canonical_){copyStatusReadback(command);gpu_resident::hostRead(command);}
    check(vkEndCommandBuffer(command),"resident subtraction recording");
    command=commands.handles[4+3*batch];
    check(vkBeginCommandBuffer(command,&begin),"resident fused subtraction recording");
    barrier(command);
    timestamps->begin(command,2);
    const uint32_t live=config.correlation*g.doppler;
    if(sparseEcaCd){
     for(uint32_t c=first;c<first+active;++c){
      const uint32_t srcCh=config.surveillanceChannels[c],slot=c-first;
      subtractToScratch->append(command,{n,n,slot,srcCh,0});
      computeBarrier(command);
      if(traceTimestamps&&c==first)timestamps->begin(command,7);
      sparseEcaCd->append(command,false);
      if(traceTimestamps&&c+1u==first+active)timestamps->end(command,7);
      computeBarrier(command);
      packScratchToSurv->append(command,{live,g.range,config.correlation,0u,int32_t(c)});
      computeBarrier(command);
      energyReduce->append(command,{128u,(live+127u)/128u,gpu_resident::postClutterEnergy,0u,0});
      computeBarrier(command);
     }
     if(!owner.canonical_)barrier(command);
    }else{
     for(uint32_t c=first;c<first+active;++c)
      subtractPack->append(command,{live,g.range,config.correlation,n,
       int32_t(c|(config.surveillanceChannels[c]<<8)|((c-first)<<16))});
     computeBarrier(command);
     energyReduce->append(command,{128u,active*((live+127u)/128u),gpu_resident::postClutterEnergy,0u,0});
     if(owner.canonical_)computeBarrier(command);
     else barrier(command);
    }
    timestamps->end(command,2);
    if(!owner.canonical_){
     if(optQueue)copyStatusReadback(command,gpu_resident::words*4);
     else{copyStatusReadback(command);gpu_resident::hostRead(command);}
    }
    check(vkEndCommandBuffer(command),"resident fused subtraction recording");
   }
   command=commands.handles[1];
   check(vkBeginCommandBuffer(command,&begin),"resident ambiguity recording");
   if(owner.canonical_)computeBarrier(command);
   else barrier(command);
   if(!owner.canonical_&&(fusionWeightsUpload||refinementWeightsUpload)){
    gpu_resident::hostWrite(command);
    if(fusionWeightsUpload){
     VkBufferCopy wCopy{0,0,fusionWeights->bytes};
     vkCmdCopyBuffer(command,fusionWeightsUpload->handle,fusionWeights->handle,1,&wCopy);
    }
    if(refinementWeightsUpload){
     VkBufferCopy rCopy{0,0,refinementWeights->bytes};
     vkCmdCopyBuffer(command,refinementWeightsUpload->handle,refinementWeights->handle,1,&rCopy);
    }
    barrier(command);
   }
   timestamps->begin(command,3);
   // No legacy host-input copy here. Consume precisely the GPU-packed buffers.
   owner.referencePlan_->append(command,-1);
   owner.rangePlan_->append(command,-1);
   computeBarrier(command);
   const auto& full=config.geometry;
   appendMultiply(command,*owner.multiply_,full.channels,full.range,full.doppler);
   computeBarrier(command);
   owner.rangeInversePlan_->append(command,1);
   computeBarrier(command);
   if(owner.gatherTiled_)appendGatherTiled(command,*owner.gather_,full.channels,full.range,full.doppler,full.delays,full.delayMin);
   else{Push push{full.doppler*full.delays*full.channels,full.range,full.doppler,full.delays,full.delayMin};owner.gather_->append(command,push);}
   computeBarrier(command);
   if(fusionLevelsFused)postprocessStage->appendPrepare(command);
   owner.dopplerPlan_->append(command,-1);
   computeBarrier(command);
   timestamps->end(command,3);
   timestamps->begin(command,4);
   const Push fusionPush{full.doppler*full.delays,full.doppler,full.delays,full.channels,
    int32_t(config.fusion.mode!=0?config.fusion.beams:0)};
   if(fusionTiled)gpu_resident::appendTiled16(command,*fusion,fusionPush,full.delays,full.doppler);
   else fusion->append(command,fusionPush);
   if(owner.canonical_)computeBarrier(command);
   else barrier(command);
   if(!owner.canonical_){
    const bool traceCopyTs=::blah2::vw_trace::enabled();
    if(traceCopyTs)timestamps->begin(command,8);
    VkBufferCopy mapCopy{0,0,owner.doppler_->bytes};
    vkCmdCopyBuffer(command,owner.doppler_->handle,owner.output_->handle,1,&mapCopy);
    if(fusedReal){
     VkBufferCopy fusedCopy{0,0,fusedReadback->bytes};
     vkCmdCopyBuffer(command,fusedReal->handle,fusedReadback->handle,1,&fusedCopy);
    }else{
     VkBufferCopy fusedCopy{0,0,fused->bytes};
     vkCmdCopyBuffer(command,fused->handle,fusedReadback->handle,1,&fusedCopy);
    }
    if(selectedComplex){
     VkBufferCopy scCopy{0,0,selectedComplex->bytes};
     vkCmdCopyBuffer(command,selectedComplex->handle,selectedComplexReadback->handle,1,&scCopy);
    }
    barrier(command);
    if(traceCopyTs)timestamps->end(command,8);
   }
   timestamps->end(command,4);
   // All native baseline/reference consumers are finished. The postprocess
   // scratch borrows that storage; existing map staging stays intact until copy.
   if(postprocessStage)postprocessStage->append(command,fusionLevelsFused,optQueue);
   if(presentationDownsample){
    const auto geom=gpu_resident::presentationGeometry(full.doppler,full.delays);
    vkCmdFillBuffer(command,presentationBuffer->handle,0,gpu_resident::presentationHeader*4,0);
    barrier(command);
    presentationDownsample->append(command,{geom.outRows*geom.outCols,full.doppler,full.delays,geom.stride,int32_t(geom.outCols)});
    computeBarrier(command);
   }
   if(!owner.canonical_){
    if(optQueue){
     if(guardedAdvance){
      barrier(command);
      guardedAdvance->append(command,{1u,clutter->residentBlockCount(),n,config.correlation*full.doppler,int32_t(full.doppler*full.delays)});
     }
     barrier(command);
     if(postprocessStage){
      postprocessStage->appendMetadataDownload(command);
      if(postprocessInlineStaging)
       postprocessStage->appendInlineStaging(command,*postprocessInlineStaging,inlineStagingLayout);
     }
     copyStatusReadback(command,0);
     clutter->appendDeferredStatusReadback(command);
     gpu_resident::hostRead(command);
    }else{
     copyStatusReadback(command);gpu_resident::hostRead(command);
    }
   }
   check(vkEndCommandBuffer(command),"resident ambiguity recording");
  }
  Buffer& postprocessScratch(){return dedicatedPostprocessScratch?*dedicatedPostprocessScratch:clutter->borrowedReference();}
  void calibrateFusion(const ReferenceCheckpoint& checkpoint){
   if(config.fusion.mode==0)return;
   if(checkpoint.weightCount!=config.geometry.channels)
    throw std::runtime_error("Coherent fusion reference weight count changed");
   double norm=0;
   for(uint32_t channel=0;channel<config.geometry.channels;++channel){
    const auto weight=checkpoint.weights[channel];
    if(!std::isfinite(weight.real())||!std::isfinite(weight.imag()))
     throw std::runtime_error("Coherent fusion received nonfinite reference weights");
    norm+=std::norm(weight);
   }
   if(!(norm>0)||!std::isfinite(norm))
    throw std::runtime_error("Coherent fusion received zero-norm reference weights");
   const double waveNumber=6.283185307179586476925286766559*config.fusion.frequencyHz/299792458.0;
   const uint32_t channels=config.geometry.channels;
   const bool whiten=config.fusion.mode==2&&checkpoint.covarianceValid;
   const auto channelScale=blah2::resident_fusion::whiteningScales(
    checkpoint.covariance.data(),checkpoint.weights.data(),channels,
    checkpoint.config.diagonalLoading,whiten);
   const double nullFraction=1.0-std::pow(10.0,-config.fusion.directPathNullDb/20.0);
   const auto calibrate=[&](Buffer& buffer,uint32_t beams,bool bearingRefinement){auto* target=static_cast<std::complex<float>*>(buffer.mapped);
   const bool measuredFusion=!bearingRefinement&&!config.fusion.manifoldResponses.empty();
   const bool measuredBearing=bearingRefinement&&!config.postprocess.bearingManifoldResponses.empty();
   const bool measured=measuredBearing;
   const bool projected=bearingRefinement&&config.postprocess.bearingReferenceAnchor==2;
   const bool fixedSite=bearingRefinement&&
    (config.postprocess.bearingReferenceAnchor==1||projected);
   const double directAngle=std::fmod(std::fmod(config.fusion.directPathAzimuthRad,
    6.283185307179586476925286766559)+6.283185307179586476925286766559,
    6.283185307179586476925286766559);
   const uint32_t directBeam=uint32_t(std::llround(directAngle*beams/6.283185307179586476925286766559))%beams;
   const bool multipathGuard=!fixedSite&&!measuredFusion&&!measuredBearing&&
    blah2::resident_fusion::directPathMultipathCorrupted(checkpoint.weights.data(),channels);
   const auto globalPhase=multipathGuard?
    blah2::resident_fusion::dominantReferencePhase(checkpoint.weights.data(),channels):
    std::complex<double>(1.0,0.0);
   std::array<std::complex<double>,8> referenceAnchor{};double referenceAnchorNorm=0;
   for(uint32_t channel=0;channel<channels;++channel){
    if(!fixedSite&&!multipathGuard)referenceAnchor[channel]=checkpoint.weights[channel];
    else if(measuredBearing)referenceAnchor[channel]=
     config.postprocess.bearingManifoldResponses[uint64_t(directBeam)*channels+channel];
    else{const uint32_t physical=bearingRefinement?blah2::bearing_steering::physicalElement(
      channel,config.postprocess.bearingChannelMapping):channel;
     const double elementAngle=config.fusion.element0Rad+physical*config.fusion.elementStepRad;
     referenceAnchor[channel]=globalPhase*std::polar(1.0,-waveNumber*config.fusion.radiusM*
      std::cos(elementAngle-config.fusion.directPathAzimuthRad));}
    referenceAnchorNorm+=std::norm(referenceAnchor[channel]);
   }
   if(!(referenceAnchorNorm>0)||!std::isfinite(referenceAnchorNorm))
    throw std::runtime_error("Bearing reference anchor has zero norm");
   for(uint32_t beam=0;beam<beams;++beam){
    if(measuredFusion){
     const auto combined=blah2::resident_fusion::measuredWeights(
      config.fusion.manifoldResponses,config.fusion.directResponse,beams,channels,beam,
      checkpoint.weights.data(),channelScale.data(),nullFraction,whiten);
     for(uint32_t channel=0;channel<channels;++channel)
      target[uint64_t(beam)*channels+channel]=std::complex<float>(std::conj(combined[channel]));
     continue;
    }
    const double beamAngle=6.283185307179586476925286766559*double(beam)/beams;
    std::array<std::complex<double>,8> steering{},combined{};
    for(uint32_t channel=0;channel<channels;++channel){
     if(measured){const auto numerator=config.postprocess.bearingManifoldResponses[uint64_t(beam)*channels+channel];
      const auto denominator=config.postprocess.bearingManifoldResponses[uint64_t(directBeam)*channels+channel];
      steering[channel]=fixedSite?std::complex<double>(numerator):
       checkpoint.weights[channel]*std::complex<double>(numerator/denominator);
     }else{const uint32_t physical=bearingRefinement?
       blah2::bearing_steering::physicalElement(channel,config.postprocess.bearingChannelMapping):channel;
      const double elementAngle=config.fusion.element0Rad+physical*config.fusion.elementStepRad;
      const double relativePhase=waveNumber*config.fusion.radiusM*
       (std::cos(elementAngle-beamAngle)-
        std::cos(elementAngle-config.fusion.directPathAzimuthRad));
      steering[channel]=bearingRefinement?
       std::conj(blah2::bearing_steering::mapCoefficient(referenceAnchor[channel],relativePhase)):
       referenceAnchor[channel]*std::polar(1.0,-relativePhase);}
    }
    if(projected&&!blah2::bearing_steering::normalizeModel(steering.data(),channels,
      checkpoint.weights.data(),true)){
     for(uint32_t channel=0;channel<channels;++channel)
      target[uint64_t(beam)*channels+channel]={};
     continue;
    }
    combined=blah2::resident_fusion::calibratedWeights(steering,channels,
     referenceAnchor.data(),channelScale.data(),nullFraction,whiten);
    for(uint32_t channel=0;channel<channels;++channel){
     target[uint64_t(beam)*config.geometry.channels+channel]=
      std::complex<float>(std::conj(combined[channel]));
    }
   }
   buffer.flush(0,buffer.bytes);};
   calibrate(*fusionWeightsUpload,config.fusion.beams,false);
   if(refinementWeightsUpload)calibrate(*refinementWeightsUpload,refinementBeamCount,true);
  }
 };
 std::unique_ptr<Workspace> work_; // Released before full ambiguity/context.
 std::unique_ptr<gpu_candidate_merge::Stage> candidateMerge_;
 std::shared_ptr<Buffer> detectionReadback_;
 std::unique_ptr<Buffer> finalControls_;
 std::unique_ptr<Kernel> finalGuard_;
 VkBuffer guardedEligibility_=VK_NULL_HANDLE;
 CanonicalEndpoint canonicalEndpoint_{};

 bool retryCanonical_=false,canonicalResetRequired_=false;
 std::unique_ptr<gpu_tracker::Stage> tracker_; // Dies before borrowed postprocess/native storage.
 bool prepared_=false,poisoned_=false;
 uint64_t generation_=0;
 std::array<uint32_t,16> readyEvidence_{},finalEvidence_{};
 struct BatchSnapshot {std::array<uint32_t,16> status{};
 double packMs=0,subtractMs=0;};
 std::array<BatchSnapshot,8> batchEvidence_{};
 double evidenceHostResultMs_=0;
 gpu_resident::HostRange referenceHostRange_{};
 const D* capturedInput_=nullptr; // Address only: no host re-read after upload.
 size_t capturedCount_=0;
 std::chrono::steady_clock::time_point frameStart_{};
 gpu_host::Frame hostTiming_;
 conditioning::AtscClutterReferenceGuard clutterRefGuard_{};
 std::optional<conditioning::AtscClutterReferenceGuard> stagedClutterGuard_;
 bool pendingGuardUsedRaw_=false,pendingGuardWantProbe_=false;
 std::optional<double> runClutterGuardProbe(bool primaryUsedRaw,bool diagnosticResidual){
  if(!work_->probeStatus||!work_->probeReadback)return std::nullopt;
  const auto& g=config_.geometry;const uint32_t n=g.clutterSamples;
  const uint32_t probeN=work_->clutter->shadowProbeSamples(),groups=(probeN+127u)/128u;
  const uint32_t survCh0=config_.surveillanceChannels.front(),refCh=config_.reference.referenceChannels.front();
  const uint32_t f32Flag=diagnosticResidual?1u:0u;
  int64_t rotation=int64_t(g.clutterDelayMin)%n;if(rotation<0)rotation+=n;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  // Always solve primary on the exact same 1-tile single-pass probe slice as alt
  // so priCcr and altCcr are strictly symmetric and unbiased under channel drift.
  {
   gpu_reference::CommandOwner pre(context_),post(context_);pre.allocate();post.allocate();
   check(vkBeginCommandBuffer(pre.command,&bi),"probe pri pre");
   vkCmdFillBuffer(pre.command,work_->probeStatus->handle,0,work_->probeStatus->bytes,0);barrier(pre.command);
   if(diagnosticResidual){const VkBufferCopy cp{0,0,uint64_t(probeN)*8u};
    vkCmdCopyBuffer(pre.command,work_->referenceStage->atscRawF32Buffer().handle,work_->clutter->residentSurveillance().handle,1,&cp);}
   else work_->probeCastSurv0->append(pre.command,{probeN,n,survCh0*n,0u,0});
   barrier(pre.command);check(vkEndCommandBuffer(pre.command),"probe pri pre");
   check(vkBeginCommandBuffer(post.command,&bi),"probe pri post");barrier(post.command);check(vkEndCommandBuffer(post.command),"probe pri post");
   work_->clutter->runResidentShadowProbe(pre.command,post.command,*work_->probeStatus,24u,12u,true);
  }
  gpu_reference::CommandOwner beforeRef(context_),afterBatch(context_);beforeRef.allocate();afterBatch.allocate();
  check(vkBeginCommandBuffer(beforeRef.command,&bi),"probe alt before");
  barrier(beforeRef.command);
  work_->probeResidual->append(beforeRef.command,{probeN,n,survCh0*n,f32Flag|2u,0});computeBarrier(beforeRef.command);
  work_->probeEnergyReduce->append(beforeRef.command,{128u,groups,0u,0u,0});computeBarrier(beforeRef.command);
  work_->probeResidual->append(beforeRef.command,{probeN,n,survCh0*n,f32Flag,0});computeBarrier(beforeRef.command);
  work_->probeEnergyReduce->append(beforeRef.command,{128u,groups,1u,0u,0});computeBarrier(beforeRef.command);
  if(primaryUsedRaw)work_->probeCastRemod->append(beforeRef.command,{probeN,n,0u,uint32_t(rotation),0});
  else work_->probeCastRaw->append(beforeRef.command,{probeN,n,refCh*n,uint32_t(rotation),0});
  if(diagnosticResidual){const VkBufferCopy cp{0,0,uint64_t(probeN)*8u};
   vkCmdCopyBuffer(beforeRef.command,work_->referenceStage->atscRawF32Buffer().handle,work_->clutter->residentSurveillance().handle,1,&cp);}
  else work_->probeCastSurv0->append(beforeRef.command,{probeN,n,survCh0*n,0u,0});
  barrier(beforeRef.command);check(vkEndCommandBuffer(beforeRef.command),"probe alt before");
  check(vkBeginCommandBuffer(afterBatch.command,&bi),"probe alt after");barrier(afterBatch.command);
  work_->probeResidual->append(afterBatch.command,{probeN,n,survCh0*n,f32Flag,0});computeBarrier(afterBatch.command);
  work_->probeEnergyReduce->append(afterBatch.command,{128u,groups,2u,0u,0});barrier(afterBatch.command);
  const VkBufferCopy rb{0,0,work_->probeStatus->bytes};
  vkCmdCopyBuffer(afterBatch.command,work_->probeStatus->handle,work_->probeReadback->handle,1,&rb);
  barrier(afterBatch.command);gpu_resident::hostRead(afterBatch.command);check(vkEndCommandBuffer(afterBatch.command),"probe alt after");
  work_->clutter->runResidentShadowProbe(beforeRef.command,afterBatch.command,*work_->probeStatus,16u,20u,true);
  work_->probeReadback->invalidate(0,work_->probeReadback->bytes);
  std::array<uint32_t,8> w{};std::memcpy(w.data(),work_->probeReadback->mapped,sizeof(w));
  if(w[3]||w[4]||w[5]||w[6])return std::nullopt;
  float preF=0,priF=0,altF=0;std::memcpy(&preF,&w[0],4);std::memcpy(&priF,&w[1],4);std::memcpy(&altF,&w[2],4);
  if(!std::isfinite(preF)||!(preF>1e-30f)||!std::isfinite(priF)||priF<0.0f||!std::isfinite(altF)||altF<0.0f)return std::nullopt;
  const double preE=double(preF),priE=double(priF),altE=double(altF);
  const double priCcr=std::min(120.0,10.0*std::log10(preE/std::max(priE,preE*1e-12)));
  const double altCcr=std::min(120.0,10.0*std::log10(preE/std::max(altE,preE*1e-12)));
  const double delta=primaryUsedRaw?(altCcr-priCcr):(priCcr-altCcr);
  return std::isfinite(delta)?std::optional<double>(delta):std::nullopt;
 }
 void finishClutterGuard(bool diagnosticResidual,ResidentFrameOutputs::ClutterGuard& outGuard){
  outGuard={};stagedClutterGuard_.reset();
  if(!config_.reference.atscRemodClutterAuto)return;
  auto nextGuard=clutterRefGuard_;
  outGuard.usedRaw=pendingGuardUsedRaw_;
  const auto delta=pendingGuardWantProbe_
    ?runClutterGuardProbe(pendingGuardUsedRaw_,diagnosticResidual):std::nullopt;
  if(delta)nextGuard.observeProbe(*delta);
  else nextGuard.advanceWithoutProbe();
  if(const auto d=nextGuard.lastDeltaCcrDb()){outGuard.deltaValid=true;outGuard.deltaCcrDb=*d;}
  stagedClutterGuard_=nextGuard;
 }
 void submit(VkCommandBuffer command,const char* phase){gpu_reference::submitAndWait(context_,command,phase);}
 std::array<uint32_t,gpu_resident::words> status(uint32_t slot=0){
  std::array<uint32_t,gpu_resident::words> value{};
  const uint64_t off=uint64_t(slot)*gpu_resident::words*4;
  work_->statusReadback->invalidate(off,gpu_resident::words*4);
  std::memcpy(value.data(),static_cast<const uint8_t*>(work_->statusReadback->mapped)+off,gpu_resident::words*4);
  if(value[gpu_resident::error])throw ClutterRejected("GPU resident nonfinite stage="+std::to_string(value[0]));
  return value;
 }
 bool reject(const std::exception& error,const char* phase){
  if(canonical_){canonical_->producer->abort();canonicalResetRequired_=true;retryCanonical_=false;}
  if(tracker_&&tracker_->pending())tracker_->abort(tracker_->preparedToken());
  stagedClutterGuard_.reset();pendingGuardUsedRaw_=pendingGuardWantProbe_=false;
  context_.hostTiming=nullptr;
  hostTiming_.abandon();
  prepared_=false;
  work_->clutter->invalidateResidentFrame();
  std::cerr<<"GPU_RESIDENT_REJECT frame="<<generation_<<" phase="<<phase<<" reason="<<error.what()<<'\n';std::cerr.flush();
  context_.diagnostics.stream()<<"GPU_RESIDENT_END frame="<<generation_<<" valid=0 phase="<<phase<<" reason="<<error.what()<<'\n';
  context_.diagnostics.flush();
  return false;
 }
 void fail(){
  if(canonical_)canonical_->producer->abort();
  context_.hostTiming=nullptr;
  hostTiming_.abandon();
  deferredReferencePrepare_=false;deferredPromote_={};poisoned_=true;
  prepared_=false;
  work_->clutter->invalidateResidentFrame();
  context_.diagnostics.stream()<<"GPU_RESIDENT_END frame="<<generation_<<" valid=0 phase=exception poisoned=1\n";
  context_.diagnostics.flush();
 }
 void validateOutputs(const D* input,size_t count,const ResidentFrameOutputs& out){
  const auto& g=config_.geometry;
  const size_t maps=size_t(g.doppler)*g.delays;
  const size_t tail=size_t(g.clutterSamples-uint64_t(config_.correlation)*g.doppler)*g.channels;
  if(count!=size_t(g.clutterSamples)*config_.inputChannels || out.mapCount!=maps*g.channels ||
    (config_.realOnlyFused?(out.fused!=nullptr||out.fusedCount!=0||!out.fusedReal||out.fusedRealCount!=maps):
      (out.fusedReal!=nullptr||out.fusedRealCount!=0||!out.fused||out.fusedCount!=maps)) ||
    (config_.selectedComplex?(!out.selectedComplex||out.selectedComplexCount!=maps):
      (out.selectedComplex||out.selectedComplexCount)) ||
    ((out.filtered!=nullptr || out.filteredCount!=0) && (!out.filtered || out.filteredCount!=size_t(g.clutterSamples)*g.channels)) ||
    ((out.tail!=nullptr || out.tailCount!=0) && (!out.tail || out.tailCount!=tail || !tail)))
   throw std::invalid_argument("Resident output dimensions changed");
  if((out.filtered || out.tail) && (deviceIngress_ || !work_->canonical || !work_->canonical->mapped))
   throw std::invalid_argument("Resident filtered/tail diagnostics require host-mapped canonical input");
  std::vector<gpu_resident::HostRange> ranges;
  if(!deviceIngress_)ranges.push_back(gpu_resident::hostRange(input,count,16));
  ranges.push_back(gpu_resident::hostRange(out.maps,out.mapCount,8));
  if(config_.realOnlyFused)ranges.push_back(gpu_resident::hostRange(out.fusedReal,out.fusedRealCount,8));
  else ranges.push_back(gpu_resident::hostRange(out.fused,out.fusedCount,16));
  if(out.filtered)ranges.push_back(gpu_resident::hostRange(out.filtered,out.filteredCount,16));
  if(out.selectedComplex)ranges.push_back(gpu_resident::hostRange(out.selectedComplex,out.selectedComplexCount,16));
  if(out.tail)ranges.push_back(gpu_resident::hostRange(out.tail,out.tailCount,16));
  const auto& post=out.postprocess;
  if(work_->postprocessStage){
   work_->postprocessStage->validateOutputs(post);
   ranges.push_back(gpu_resident::hostRange(post.metrics,1,sizeof(PostprocessMetrics)));
   if(post.display)ranges.push_back(gpu_resident::hostRange(post.display,post.displayCount,8));
   if(post.detections)ranges.push_back(gpu_resident::hostRange(post.detections,post.detectionCapacity,32));
   if(post.levels)ranges.push_back(gpu_resident::hostRange(post.levels,post.levelCount,8));
   if(post.unflooredSnr)ranges.push_back(gpu_resident::hostRange(post.unflooredSnr,post.unflooredSnrCount,8));
   if(post.cfar)ranges.push_back(gpu_resident::hostRange(post.cfar,post.cfarCapacity,32));
   if(post.centroid)ranges.push_back(gpu_resident::hostRange(post.centroid,post.centroidCapacity,32));
   if(post.decisionFlags)ranges.push_back(gpu_resident::hostRange(post.decisionFlags,post.decisionFlagCount,4));
   if(post.detectionCells)ranges.push_back(gpu_resident::hostRange(post.detectionCells,post.detectionCellCapacity,4));
  }else if(post.metrics||post.display||post.displayCount||post.detections||post.detectionCapacity||post.levels||post.levelCount||
           post.unflooredSnr||post.unflooredSnrCount||post.cfar||post.cfarCapacity||post.centroid||post.centroidCapacity||
           post.decisionFlags||post.decisionFlagCount||post.detectionCells||post.detectionCellCapacity)
   throw std::invalid_argument("Disabled postprocess output supplied");
  if(tracker_){tracker_->checkOutputs(out.tracker);
   ranges.push_back(gpu_resident::hostRange(out.tracker.checkpoint,out.tracker.wordCapacity,4));
   ranges.push_back(gpu_resident::hostRange(out.tracker.result,1,sizeof(TrackerResult)));
  }else if(out.tracker.checkpoint||out.tracker.wordCapacity||out.tracker.result||out.trackerTimestamp||out.consumedInputSequence)
   throw std::invalid_argument("Disabled tracker output supplied");
  for(size_t i=0;i<ranges.size();++i)for(size_t j=0;j<i;++j)
   if(gpu_resident::overlaps(ranges[i],ranges[j]))throw std::invalid_argument("Resident host buffers overlap");
  if(!deviceIngress_){
   for(size_t i=1;i<ranges.size();++i)
    if(gpu_resident::overlaps(ranges[i],referenceHostRange_))throw std::invalid_argument("Resident output aliases canonical reference");
  }
 }
 void requireCaptured(bool idle)const{
  if(!work_->referenceStage || poisoned_ || (idle&&(prepared_||(tracker_&&tracker_->pending()))))
   throw std::logic_error("Resident captured-reference phase invalid");
 }
 void validateReferenceOutputs(const D* input,size_t count,const ReferenceOutputs& out){
  const auto& g=config_.geometry;
  const size_t bins=work_->referenceStage->spectrumCount();
  if(count!=size_t(g.clutterSamples)*config_.inputChannels || !out.checkpoint || out.spectrumCount!=bins || out.spectrumDbCount!=bins ||
   ((out.reference || out.referenceCount) && (!out.reference || out.referenceCount!=g.clutterSamples)))
   throw std::invalid_argument("Captured reference output dimensions changed");
  std::vector<gpu_resident::HostRange> ranges;
  if(!deviceIngress_)ranges.push_back(gpu_resident::hostRange(input,count,16));
  ranges.push_back(gpu_resident::hostRange(out.checkpoint,1,sizeof(ReferenceCheckpoint)));
  ranges.push_back(gpu_resident::hostRange(out.spectrum,bins,16));
  ranges.push_back(gpu_resident::hostRange(out.spectrumDb,bins,8));
  if(out.reference)ranges.push_back(gpu_resident::hostRange(out.reference,out.referenceCount,16));
  for(size_t i=0;i<ranges.size();++i)for(size_t j=0;j<i;++j)
   if(gpu_resident::overlaps(ranges[i],ranges[j]))throw std::invalid_argument("Captured reference host buffers overlap");
  // The diagnostic uses existing map staging. Reject pathological transfer counts
  // before dispatch; do not allocate another N-double reference readback.
  const uint64_t bytes=uint64_t(g.clutterSamples)*16;
  if(out.reference && (bytes+output_->bytes-1)/output_->bytes>4096)
   throw std::invalid_argument("Captured reference diagnostic transfer count unsupported");
 }
 void copyReferenceDiagnostic(D* target){
  auto& source=(work_->referenceStage->hasAtscRemod()||config_.reference.atscPilotAided)
   ?work_->referenceStage->ambiguityReferenceBuffer()
   :work_->referenceStage->referenceBuffer();
  const uint64_t bytes=uint64_t(config_.geometry.clutterSamples)*16;
  for(uint64_t offset=0;offset<bytes;){
   const uint64_t chunk=std::min(output_->bytes,bytes-offset);
   gpu_reference::CommandOwner copy(context_);
   copy.allocate();
   VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(copy.command,&begin),"reference diagnostic recording");
   barrier(copy.command);
   VkBufferCopy region{offset,0,chunk};
   vkCmdCopyBuffer(copy.command,source.handle,output_->handle,1,&region);
   barrier(copy.command);
   gpu_resident::hostRead(copy.command);
   check(vkEndCommandBuffer(copy.command),"reference diagnostic recording");
   submit(copy.command,"reference diagnostic readback");
   output_->invalidate(0,chunk);
   std::memcpy(reinterpret_cast<unsigned char*>(target)+offset,output_->mapped,size_t(chunk));
   offset+=chunk;
  }
 }
public:
 ResidentFramePipeline(std::shared_ptr<Instance> instance,Candidate candidate,ResidentFrameConfig config,
      std::unique_ptr<CanonicalRoute> canonical={},std::shared_ptr<Context> sourceContext={},
      std::shared_ptr<SharedLanePool> sharedPool={})
  :config_(plan(std::move(config),canonical.get())),
   contextOwner_(sourceContext?sourceContext:std::make_shared<Context>(std::move(instance),std::move(candidate),Context::Arithmetic::fp32,
      (bool(canonical)||std::getenv("VECTORWARP_CAF_RING_REQUEST")!=nullptr))),
   context_(*contextOwner_),deviceIngress_(bool(sourceContext)),canonical_(std::move(canonical)),
   optQueueEligible_(computeOptQueueEligible(config_,deviceIngress_,bool(canonical_))),
   sharedPool_(std::move(sharedPool)){
  {conditioning::AtscClutterReferenceGuard::Config guardCfg;
   guardCfg.probePhaseOffsetCpis=config_.reference.atscRemodClutterProbePhaseOffset;
   clutterRefGuard_=conditioning::AtscClutterReferenceGuard(guardCfg);}
  const auto& g=config_.geometry;
  const uint64_t r=uint64_t(g.range)*g.doppler,m=uint64_t(g.doppler)*g.delays;
  const uint64_t ambiguityBytes=(r*(1+g.channels)+2*m*g.channels)*8;
  const uint64_t maxPartials=std::max<uint64_t>({1ull,(uint64_t(g.clutterSamples)*g.channels+127u)/128u,
   uint64_t(g.channels)*((uint64_t(config_.correlation)*g.doppler+127u)/128u)});
  const uint64_t mapMulti=canonical_?1u:2u;
  const uint64_t lateBytes=uint64_t(g.clutterSamples)*config_.inputChannels*16+m*16*mapMulti*(config_.selectedComplex?2u:1u)+gpu_resident::words*4*mapMulti+maxPartials*sizeof(float);
  uint64_t budget=0;
  {std::lock_guard<std::mutex> lock(allocationsMutex);
   budget=deviceAllocations.at(context_.device).budget.deviceLimit();}
  const auto& limit=context_.candidate.properties.limits;
  uint64_t postMaxBuffer=0;
  if(config_.stages&(residentMapDisplay|residentDetection)){
   const auto pl=gpu_postprocess::layout(g.doppler,g.delays,config_.postprocess.integrationCpis);
   const uint64_t depth=config_.postprocess.integrationCpis>2?config_.postprocess.integrationCpis:1u;
   postMaxBuffer=std::max({pl.bytes,m*depth*8});
  }
  if(config_.replayMaxBytes){
   const uint64_t passes=config_.postprocess.integrationCpis>2?
    track_before_detect::detectorPassCount(config_.postprocess.integrationCpis):1;
   const uint64_t bank=m*std::max(1u,config_.fusion.beams)*8,statistics=m*passes*40;
   if(bank>limit.maxStorageBufferRange||statistics>limit.maxStorageBufferRange||
      limit.maxPerStageDescriptorStorageBuffers<11||limit.maxDescriptorSetStorageBuffers<11||
      bank>config_.replayMaxBytes||statistics>config_.replayMaxBytes-bank)
    throw std::runtime_error("GPU_RESIDENT_UNAVAILABLE replay observer capacity");
  }
  if(ambiguityBytes>budget || lateBytes>budget-ambiguityBytes ||
    std::max({r*g.channels*8,m*g.channels*8,uint64_t(g.clutterSamples)*config_.inputChannels*16,m*16,postMaxBuffer})>limit.maxStorageBufferRange ||
    limit.maxComputeWorkGroupInvocations<128 || limit.maxComputeWorkGroupSize[0]<128 || limit.maxComputeWorkGroupCount[0]<65535)
   throw std::runtime_error("GPU_RESIDENT_UNAVAILABLE capacity");
  constexpr auto device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  constexpr auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  if(sharedPool_){
   auto& amb=sharedPool_->getAmbiguity(context_,g,config_.correlation,bool(canonical_));
   if(optQueueEligible_||config_.realOnlyFused||config_.postprocess.omitFinalDisplay)
    std::fprintf(stderr,"VW_TRANSPORT queue=%d real_only=%d omit=%d\n",int(optQueueEligible_),int(config_.realOnlyFused),int(config_.postprocess.omitFinalDisplay));
   reference_=amb.reference;surveillance_=amb.surveillance;doppler_=amb.doppler;output_=amb.output;
   referencePlan_=amb.referencePlan;rangePlan_=amb.rangePlan;rangeInversePlan_=amb.rangeInversePlan;dopplerPlan_=amb.dopplerPlan;
   multiply_=amb.multiply;gather_=amb.gather;gatherTiled_=amb.gatherTiled;
  }else{
   reference_=std::make_shared<Buffer>(context_,r*8,device);
   surveillance_=std::make_shared<Buffer>(context_,r*g.channels*8,device);
   doppler_=std::make_shared<Buffer>(context_,m*g.channels*8,device);
   output_=std::make_shared<Buffer>(context_,canonical_?64ull:(m*g.channels*8),host,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
   const bool ambLut=ClutterPipeline::twiddleLut(context_.candidate.properties.vendorID);
   const bool ov=g.delayMin<=-int64_t(config_.correlation)||int64_t(g.delayMin)+g.delays-1>=int64_t(config_.correlation);
   const uint32_t fwdPadL=config_.correlation<g.range?config_.correlation:0u, fwdPadR=config_.correlation<g.range?g.range:0u;
   const auto [invPadL,invPadR]=SharedLanePool::inverseRangeZeroPad(g.range,g.delayMin,g.delays);
   referencePlan_=std::make_shared<Plan>(context_,*reference_,g.range,g.doppler,ambLut,ov?0u:fwdPadL,ov?0u:fwdPadR);
   rangePlan_=std::make_shared<Plan>(context_,*surveillance_,g.range,g.doppler*g.channels,ambLut,fwdPadL,fwdPadR);
   rangeInversePlan_=std::make_shared<Plan>(context_,*surveillance_,g.range,g.doppler*g.channels,ambLut,invPadL,invPadR);
   dopplerPlan_=std::make_shared<Plan>(context_,*doppler_,g.doppler,g.delays*g.channels,ambLut);
   gatherTiled_=limit.maxComputeWorkGroupInvocations>=256u&&limit.maxComputeWorkGroupSize[0]>=16u&&limit.maxComputeWorkGroupSize[1]>=16u&&limit.maxComputeSharedMemorySize>=4096u;
   multiply_=std::make_shared<Kernel>(context_,multiplySource,std::vector<Buffer*>{reference_.get(),surveillance_.get()});
   gather_=std::make_shared<Kernel>(context_,gatherTiled_?gatherTiledSource:gatherSource,std::vector<Buffer*>{surveillance_.get(),doppler_.get()});
  }
  std::string reason="preflight";
  const uint32_t ceiling=config_.clutterBatchLimit?config_.clutterBatchLimit:g.channels;
  ensureVerifiedFma(context_);
  PrecompiledKernelScope precompileScope(context_);
  {
   std::vector<PrecompileSpec> precompileBatch;
   const auto appendSpecs=[&](std::vector<PrecompileSpec>&& items){
    for(auto& item:items)precompileBatch.push_back(std::move(item));
   };
   if(config_.tracker.enabled)
    appendSpecs(gpu_tracker::Stage::precompileSpecs(bool(canonical_),canonical_&&canonical_->trackerPolicy.ridge.enabled));
   if(canonical_)
    appendSpecs(gpu_candidate_merge::Stage::precompileSpecs());
   if(config_.postprocess.enabled)
    appendSpecs(gpu_postprocess::Stage::precompileSpecs(config_.postprocess,g.doppler,g.delays,bool(canonical_)));
   const bool zeroCopyRef=bool(canonical_)&&config_.reference.mode==ReferenceMode::capturedDedicated&&
    !config_.reference.referenceChannels.empty()&&config_.reference.referenceChannels.front()==0u;
   appendSpecs(gpu_reference::Stage::precompileSpecs(config_.reference,zeroCopyRef,bool(canonical_)));
   for(const auto& wSpec:std::initializer_list<PrecompileSpec>{
    {gpu_resident::referenceSource,4u,sizeof(Push)},{gpu_resident::referencePackSource,3u,sizeof(Push)},
    {gpu_resident::surveillanceSource,4u,sizeof(Push)},{gpu_resident::subtractSource,5u,sizeof(Push)},
    {gpu_resident::surveillancePackSource,3u,sizeof(Push)},{gpu_resident::subtractPackSource,6u,sizeof(Push)},
    {gpu_resident::energyReduceSource,2u,sizeof(Push)}})precompileBatch.push_back(wSpec);
   if(config_.reference.atscRemodClutterAuto){
    precompileBatch.push_back({gpu_reference::probeCastSource,2u,sizeof(Push)});
    precompileBatch.push_back({gpu_reference::probeResidualSource,5u,sizeof(Push)});
   }
   precompileScope.precompile(precompileBatch);
  }
  // Cache admission is optional: retry the unchanged mapped-input route when
  // no complete cached workspace fits, without disabling any radar stage.
  for(bool cacheInput:{true,false}){for(uint32_t c=ceiling;c>0;--c){
   auto batch=g;
   batch.channels=c;
   const uint64_t required=ClutterPipeline::requiredBytes(batch,true);
   // The estimate mixes requested device/host bytes and conservative FFT LUT
   // allowances. Do not reject a larger batch on that approximation: actual
   // aligned allocations (including VkFFT transients) enforce every heap cap.
   if(required==UINT64_MAX){reason="invalid clutter geometry";continue;}
   {std::lock_guard<std::mutex> lock(allocationsMutex);
    deviceAllocations.at(context_.device).budget.clearRejection();}
   try {work_=std::make_unique<Workspace>(*this,c,cacheInput);
   // Admit the entire workload before accepting this batch, including fixed
   // tracker capacity. Only clutter batching changes on a retry, never tracks.
   if(canonical_){
    std::shared_ptr<Buffer> sharedMw,sharedMo;
    if(sharedPool_){
     const uint32_t cells=work_->postprocessStage->scratchLayout().cells;
     const uint32_t tiles=(cells+127u)/128u;
     const uint64_t words=5ull*cells+tiles+uint64_t(gpu_candidate_merge::familyWords)*canonical_->familyCapacity;
     sharedMw=sharedPool_->getBuffer(sharedPool_->mergeWorks,context_,words*4,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
     sharedMo=sharedPool_->getBuffer(sharedPool_->mergeOutputs,context_,canonical_gpu_detections::bytes(canonical_->detectionCapacity),VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    candidateMerge_=std::make_unique<gpu_candidate_merge::Stage>(context_,*work_->postprocessStage,
     canonical_->detectionCapacity,canonical_->familyCapacity,std::move(sharedMw),std::move(sharedMo));
    const uint64_t fmHdReadbackBytes=config_.reference.fmHdConditioning.enabled?uint64_t(gpu_reference::FmHdReferenceStage::kScalarWords)*4ull:0;
    const uint64_t presReadbackBytes=config_.publishPresentationMap?uint64_t(gpu_resident::presentationGeometry(g.doppler,g.delays).totalWords)*4:0;
    const uint64_t readbackBytes=canonical_gpu_detections::bytes(canonical_->detectionCapacity)+gpu_candidate_merge::Stage::accountingBytes+21*4+((config_.reference.atscPilotAided||config_.reference.atscRemodulation)?sizeof(conditioning::AtscPilotReceipt::Words):0)+gpu_resident::words*4+fmHdReadbackBytes+presReadbackBytes;
    detectionReadback_=sharedPool_?sharedPool_->getBuffer(sharedPool_->detectionReadbacks,context_,readbackBytes,
     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT):
     std::make_shared<Buffer>(context_,readbackBytes,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
   }
   if(config_.tracker.enabled)tracker_=std::make_unique<gpu_tracker::Stage>(context_,config_.tracker,uint32_t(m),
    work_->postprocessStage->metadataBuffer(),work_->postprocessScratch(),work_->postprocessStage->scratchLayout(),
    config_.postprocess.integrationCpis,candidateMerge_?&candidateMerge_->outputBuffer():nullptr,
    canonical_?canonical_->trackerPolicy:gpu_tracker::CanonicalPolicy{});
   break;}
   catch(const blah2_vk_quarantine::GpuFenceTimeoutError&){
    tracker_.reset();candidateMerge_.reset();detectionReadback_.reset();work_.reset();
    throw;}
   catch(const std::exception& error){reason=error.what();
    tracker_.reset();candidateMerge_.reset();detectionReadback_.reset();work_.reset();
    std::lock_guard<std::mutex> lock(allocationsMutex);
    const auto& b=deviceAllocations.at(context_.device).budget;const auto& rejected=b.lastRejection();
    std::cerr<<"GPU_RESIDENT_BATCH_REJECTED batch="<<c<<" estimated_clutter_bytes="<<required
     <<" cached_input="<<cacheInput<<" allocation_reason="<<rejected.reason<<" allocation_requested_bytes="<<rejected.requested
     <<" used_at_rejection="<<rejected.used<<" required_total_at_least_bytes="<<rejected.requiredAtLeast
     <<" heap="<<rejected.heap<<" heap_used_at_rejection="<<rejected.heapUsed<<" heap_limit="<<rejected.heapLimit
     <<" device_used_at_rejection="<<rejected.deviceUsed<<" device_limit="<<b.deviceLimit()
     <<" used_after_cleanup="<<b.used()<<" limit="<<b.limit()<<" reason="<<reason<<'\n';}
  }if(work_)break;}
  if(!work_)throw std::runtime_error("GPU_RESIDENT_UNAVAILABLE "+reason);
  // The per-lane descriptor and threshold table are independent. Never retry a
  // numerical qualification failure as an allocator rejection.
  if(sharedPool_&&!canonical_&&work_->postprocessStage)work_->postprocessStage->qualifyCurrentCfar();
  if(canonical_)canonical_->producer->warmup(context_);
  {std::lock_guard<std::mutex> lock(allocationsMutex);
  const auto& b=deviceAllocations.at(context_.device).budget;
   std::cerr<<"GPU_RESIDENT_READY channels="<<g.channels<<" samples="<<g.clutterSamples<<" capacity="<<work_->capacity
    <<" canonical_bytes="<<work_->canonical->bytes
    <<" canonical_device_bytes="<<(work_->deviceCanonical?work_->deviceCanonical->bytes:0)
    <<" used="<<b.used()<<" peak="<<b.peak()<<" limit="<<b.limit()
    <<" clutter_scratch_reused_bytes="<<work_->clutter->residentScratchReusedBytes()
    <<" device_used="<<b.deviceUsed()<<" device_peak="<<b.devicePeak()
    <<" device_limit="<<b.deviceLimit()
    <<" supplied_reference=0 stages="<<config_.stages<<" cpu_bulk_calls=0 cpu_solve_calls=0"
    <<" diagnostic_capacity_bytes="<<gpu_diagnostics::FrameLog::capacity<<" diagnostic_host_bytes="<<sizeof(gpu_diagnostics::FrameLog)
    <<" status_mem_type="<<work_->status->memoryType
    <<" status_mem_flags=0x"<<std::hex<<work_->status->properties<<std::dec
    <<" status_heap="<<work_->status->heap
    <<" status_device_local="<<((work_->status->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)?1:0);
   if(work_->statusReadback)
    std::cerr<<" status_readback_mem_type="<<work_->statusReadback->memoryType
     <<" status_readback_mem_flags=0x"<<std::hex<<work_->statusReadback->properties<<std::dec
     <<" status_readback_heap="<<work_->statusReadback->heap;
   std::cerr<<'\n';}
 }
 GpuDevice device()const{return context_.candidate.info;}
 uint32_t batchCapacity()const{return work_->capacity;}
 // All calls are synchronous. Reset cannot free storage under an active command.
 void reset(){if(poisoned_||(tracker_&&tracker_->pending()))throw std::logic_error("Resident reset while poisoned or tracker pending");
 context_.hostTiming=nullptr;
 hostTiming_.abandon();
 prepared_=false;
 deferredReferencePrepare_=false;deferredPromote_={};work_->clutter->endFrame();
 context_.diagnostics.flush();}
 const gpu_host::Frame& hostTiming()const{return hostTiming_;}
 void configureSubmitContextProbe(const char* path){
  if(prepared_||poisoned_||(tracker_&&tracker_->pending()))throw std::logic_error("Resident submit probe configuration requires healthy idle state");
  hostTiming_.configureSubmitContextProbe(path);
 }
 void commitClutterGuard()noexcept{
  if(stagedClutterGuard_){clutterRefGuard_=*stagedClutterGuard_;stagedClutterGuard_.reset();}
  pendingGuardUsedRaw_=pendingGuardWantProbe_=false;
 }
 void abortClutterGuard()noexcept{
  stagedClutterGuard_.reset();
  pendingGuardUsedRaw_=pendingGuardWantProbe_=false;
 }
 void commitTracker(TrackerToken token){
  if(!tracker_||prepared_||poisoned_)throw std::logic_error("Resident tracker commit phase invalid");
  try{tracker_->commit(token);}catch(const std::logic_error&){throw;}catch(...){fail();
  throw;}
 }
 void abortTracker(TrackerToken token){
  if(!tracker_||prepared_||poisoned_){throw std::logic_error("Resident tracker abort phase invalid");}
   tracker_->abort(token);
   if(canonical_)retryCanonical_=true;
 }
 void copyTrackerCommitted(TrackerOutputs out){
  if(!tracker_||prepared_||poisoned_||tracker_->pending())throw std::logic_error("Resident tracker checkpoint phase invalid");
  tracker_->checkOutputs(out);
  try{tracker_->copyCommitted(out);}catch(...){fail();
  throw;}
 }
 void restoreTracker(const TrackerConfig& envelope,const uint32_t* checkpoint,size_t words){
  if(!tracker_||prepared_||poisoned_||tracker_->pending())throw std::logic_error("Resident tracker restore phase invalid");
  try{tracker_->restore(envelope,checkpoint,words);}catch(const std::invalid_argument&){throw;}catch(const std::logic_error&){throw;}catch(...){fail();
  throw;}
 }
 uint32_t spectrumCount()const{requireCaptured(false);
 return work_->referenceStage->spectrumCount();}
 const std::vector<double>& spectrumFrequencies()const{requireCaptured(false);
 return work_->referenceStage->frequencies();}
 ReferenceCheckpoint exportReferenceCheckpoint(){
  requireCaptured(false);
  try{return work_->referenceStage->exportCheckpoint();}catch(...){fail();
  throw;}
 }
 // Explicit settled/idle diagnostic: all resident state is gathered in one
 // command and one fence. No normal-frame output pointer enables this path.
 std::vector<resident_replay::Block> exportReplayBlocks(){
  requireCaptured(true);
  if(!config_.replayMaxBytes||!work_->replayRaw||!work_->postprocessStage||
     !finalEvidence_[gpu_resident::fusedCells])
   throw std::logic_error("Resident replay snapshot needs an enabled completed frame");
  using K=resident_replay::BlockKind;
  struct Copy {K kind;Buffer* source;uint64_t offset,bytes;};
  auto& p=*work_->postprocessStage;const auto cells=uint64_t(config_.geometry.doppler)*config_.geometry.delays;
  std::vector<Copy> copies;
  const auto add=[&](K kind,Buffer* source,uint64_t offset=0,uint64_t bytes=0){if(source){
   const auto count=bytes?bytes:source->bytes;
   if(offset>source->bytes||count>source->bytes-offset)throw std::logic_error("Resident replay buffer range invalid");
   copies.push_back({kind,source,offset,count});}else copies.push_back({kind,nullptr,0,0});};
  add(K::fusionWeights,work_->fusionWeights.get());add(K::refinementWeights,work_->refinementWeights.get());
  add(K::postprocessMetadata,&p.metadataBuffer());add(K::powerHistory,&p.integrationBuffer());
  add(K::angleHistory,config_.postprocess.integrationCpis<=2||config_.postprocess.integrationBeamTolerance==UINT32_MAX?nullptr:&p.angleHistoryBuffer());
  add(K::currentPower,&p.currentPowerBuffer());add(K::temporalBanks,p.temporalBanksBuffer());
  add(K::beamPower,work_->replayBank.get());add(K::cfarStatistics,p.replayStatisticsBuffer());
  add(K::fused,work_->fused.get());add(K::channelMaps,doppler_.get());
  add(K::rawIq,work_->replayRaw.get());add(K::referenceIq,work_->replayReference.get());
  add(K::filteredIq,work_->canonical.get());
  add(K::decisionFlags,&work_->postprocessScratch(),uint64_t(p.scratchLayout().flags)*4,cells*4);
  uint64_t total=0;for(const auto& c:copies){if(c.bytes>config_.replayMaxBytes-total)
    throw std::invalid_argument("Resident replay transfer exceeds explicit bound");
   total+=c.bytes;}
  Buffer staging(context_,total,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  gpu_reference::CommandOwner command(context_);command.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command.command,&begin),"replay snapshot recording");
  gpu_resident::hostWrite(command.command);barrier(command.command);
  uint64_t offset=0;for(const auto& c:copies){if(c.bytes){VkBufferCopy region{c.offset,offset,c.bytes};
   vkCmdCopyBuffer(command.command,c.source->handle,staging.handle,1,&region);}offset+=c.bytes;}
  barrier(command.command);gpu_resident::hostRead(command.command);
  check(vkEndCommandBuffer(command.command),"replay snapshot recording");
  try{submit(command.command,"replay snapshot batched readback");staging.invalidate(0,total);}
  catch(...){fail();throw;}
  std::vector<resident_replay::Block> result;offset=0;
  for(const auto& c:copies){resident_replay::Block b{c.kind,{}};b.bytes.resize(size_t(c.bytes));
   if(c.bytes)std::memcpy(b.bytes.data(),static_cast<uint8_t*>(staging.mapped)+offset,size_t(c.bytes));
   result.push_back(std::move(b));offset+=c.bytes;}
  // Unused angle slots are never initialized/read by the detector. Canonicalize
  // only those undefined bytes; active history remains an exact device copy.
  if(config_.postprocess.integrationCpis>2&&config_.postprocess.integrationBeamTolerance!=UINT32_MAX){
   const auto& metadata=result[2].bytes;uint32_t available=0;std::memcpy(&available,metadata.data()+79*4,4);
   const auto depth=config_.postprocess.integrationCpis;
   if(available<depth){auto& angles=result[4].bytes;const size_t first=size_t(available*cells*4);
    std::fill(angles.begin()+first,angles.end(),0);}}
  return result;
 }
 // Restore is an explicit idle checkpoint operation. It never alters an already
 // prepared frame, nor attempts to revive a route with an unknown device failure.
 void restoreReferenceCheckpoint(const ReferenceCheckpoint& cp){
  requireCaptured(true);
  if(canonical_)throw std::logic_error("Canonical source history requires a new capture");
  try{work_->referenceStage->restore(cp);
   clutterRefGuard_.reset();stagedClutterGuard_.reset();pendingGuardUsedRaw_=pendingGuardWantProbe_=false;
   work_->calibrateFusion(cp);}
  catch(const std::invalid_argument&){throw;}catch(...){fail();
  throw;}
 }
 void resetInput(){requireCaptured(true);
  try{reset();work_->referenceStage->reset();
   if(work_->postprocessStage){gpu_reference::CommandOwner command(context_);command.allocate();
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(command.command,&begin),"resident input reset recording");
    barrier(command.command);work_->postprocessStage->appendInputReset(command.command);
    check(vkEndCommandBuffer(command.command),"resident input reset recording");
    submit(command.command,"resident input reset");if(!canonical_)work_->postprocessStage->completeInputReset();}
   if(tracker_)tracker_->resetInput();
   if(canonical_){finalGuard_.reset();guardedEligibility_=VK_NULL_HANDLE;canonical_->producer->reset();retryCanonical_=canonicalResetRequired_=false;canonicalEndpoint_={};}
   clutterRefGuard_.reset();stagedClutterGuard_.reset();pendingGuardUsedRaw_=pendingGuardWantProbe_=false;
   capturedInput_=nullptr;capturedCount_=0;referenceHostRange_={};
   readyEvidence_={};finalEvidence_={};batchEvidence_={};
   // Fusion calibration has no accumulated state: the next freshly learned
   // checkpoint rewrites every beam weight before its first radar dispatch.
  }catch(...){fail();throw;}
 }
 bool prepareCaptured(const D* canonical,size_t count,ReferenceOutputs out){
  if(canonical_)throw std::logic_error("Canonical capture requires acquisition stamp");
  return prepareCapturedBound(canonical,count,out);
 }
 bool prepareCanonicalCaptured(const D* samples,size_t count,
      const integration::matched_cfar::FrameStamp& stamp){
  if(deviceIngress_||!canonical_||!canonical_->accepts(stamp,generation_+1))
   throw std::invalid_argument("Resident canonical acquisition stamp invalid");
  requireCaptured(true);
  if(retryCanonical_||canonicalResetRequired_)throw std::logic_error("Resolve canonical endpoint before acquisition");
  if(!prepareCapturedBound(samples,count,{},&stamp)){canonicalResetRequired_=true;return false;}
  canonicalEndpoint_.stamp=stamp;return true;
 }
private:
 bool prepareCapturedBound(const D* canonical,size_t count,ReferenceOutputs out,
   const integration::matched_cfar::FrameStamp* stamp=nullptr){
  requireCaptured(true);
  if(retryCanonical_||canonicalResetRequired_)
   throw std::logic_error("Resolve the aborted canonical endpoint or reset input before acquisition");
  if(stamp){if((deviceIngress_?canonical!=nullptr:canonical==nullptr)||count!=uint64_t(config_.geometry.clutterSamples)*config_.inputChannels)
    throw std::invalid_argument("Canonical IQ source dimensions differ");}
  else validateReferenceOutputs(canonical,count,out);
  referenceHostRange_=deviceIngress_?gpu_resident::HostRange{}:gpu_resident::hostRange(canonical,count,16);
  capturedInput_=canonical;
  capturedCount_=count;
  readyEvidence_={};
  finalEvidence_={};
  batchEvidence_={};
  frameStart_=std::chrono::steady_clock::now();
  ++generation_;
  hostTiming_.begin(generation_);
  context_.hostTiming=&hostTiming_;
  context_.diagnostics.begin();
  context_.strictSignalInterval=stamp!=nullptr;
  bool committing=false;
  try{
   {gpu_host::Scope timer(context_.hostTiming,"captured.upload");
    // The only captured input upload. finishResidentRadar uses this allocation.
    if(!deviceIngress_){
     const size_t totalBytes=count*16;
     if(totalBytes>=16777216){
      const size_t chunks=4, stride=(totalBytes/chunks)&~size_t(63);
      auto* dst=static_cast<uint8_t*>(work_->canonical->mapped);
      const auto* src=reinterpret_cast<const uint8_t*>(canonical);
      std::vector<std::thread> workers;
      workers.reserve(chunks-1);
      for(size_t k=1;k<chunks;++k){
       const size_t off=k*stride, len=(k+1==chunks)?(totalBytes-off):stride;
       workers.emplace_back([dst,src,off,len]{std::memcpy(dst+off,src+off,len);});
      }
      std::memcpy(dst,src,stride);
      for(auto& w:workers)w.join();
     }else{
      std::memcpy(work_->canonical->mapped,canonical,totalBytes);
     }
     work_->canonical->flush(0,totalBytes);}}
   if(stamp){
    deferredReferencePrepare_=true;
    prepared_=true;return true;
   }
   VkCommandBuffer deferredAtscCmd=VK_NULL_HANDLE;
   const bool autoGuard=config_.reference.atscRemodClutterAuto;
   const bool guardUseRaw=autoGuard&&clutterRefGuard_.useRawForCurrentCpi();
   const bool guardWantProbe=autoGuard&&clutterRefGuard_.shouldProbeAfterCurrentCpi();
   pendingGuardUsedRaw_=pendingGuardWantProbe_=false;
   if(work_->referenceStage->hasAtscRemod()){
    if(work_->deviceCanonical){
     canonicalCommands("atsc remod canonical upload",[&](VkCommandBuffer cb){
      VkBufferCopy up{0,0,work_->canonical->bytes};
      vkCmdCopyBuffer(cb,work_->canonical->handle,work_->deviceCanonical->handle,1,&up);
     });
    }
    deferredAtscCmd=work_->referenceStage->executeAtscRemod(
     true,autoGuard?std::optional<bool>(guardUseRaw):std::nullopt,guardWantProbe&&guardUseRaw);
   }
   const bool traceCaptured=::blah2::vw_trace::enabled();
   const uint64_t tPrep0=traceCaptured?::blah2::vw_trace::nowNs():0u;
   gpu_reference::SubmitTiming subTiming{};
   {gpu_host::Scope timer(context_.hostTiming,"captured.submit");
   if(deferredAtscCmd!=VK_NULL_HANDLE){
    const std::array<VkCommandBuffer,2> cmds{deferredAtscCmd,work_->commands.handles[0]};
    try{
     gpu_reference::submitAndWait(context_,cmds.data(),uint32_t(cmds.size()),"captured reference",
      [&]{work_->referenceStage->completeDeferredAtscRemod();},traceCaptured?&subTiming:nullptr);
    }catch(...){
     work_->referenceStage->cancelDeferredAtscRemod();
     throw;
    }
   }else{
    gpu_reference::submitAndWait(context_,&work_->commands.handles[0],1u,"captured reference",
     []{},traceCaptured?&subTiming:nullptr);
   }}
   if(autoGuard){
    const bool applied=work_->referenceStage->lastAtscRemodApplied();
    pendingGuardUsedRaw_=applied&&guardUseRaw;
    pendingGuardWantProbe_=applied&&guardWantProbe;
   }
   const uint64_t tStatus0=traceCaptured?::blah2::vw_trace::nowNs():0u;
   std::array<uint32_t,gpu_resident::words> s{};
   {gpu_host::Scope timer(context_.hostTiming,"captured.status_outputs");
   work_->referenceStage->checkStatus();
   s=status();
   if(s[gpu_resident::referenceSamples]!=config_.geometry.clutterSamples ||
      s[gpu_resident::referenceLive]!=uint64_t(config_.correlation)*config_.geometry.doppler)
    throw std::runtime_error("Captured reference coverage mismatch");
   if(out.reference)copyReferenceDiagnostic(out.reference);
   work_->referenceStage->copySpectrum(out);}
   // No native cache/baseline writer may run before every reader above finishes.
   // Commit after all numeric checks; later radar failure preserves this state.
   {gpu_host::Scope timer(context_.hostTiming,"captured.commit");
   committing=true;
   *out.checkpoint=work_->referenceStage->commit();
   work_->calibrateFusion(*out.checkpoint);
   prepared_=true;}
   const uint64_t tQuery0=traceCaptured?::blah2::vw_trace::nowNs():0u;
   double refPackMsObserved=0.0;
   {gpu_host::Scope timer(context_.hostTiming,"captured.query_log");
   work_->referenceStage->log(generation_);
   refPackMsObserved=work_->timestamps->milliseconds(0);
   context_.diagnostics.stream()<<std::setprecision(12)<<"GPU_RESIDENT_REFERENCE frame="<<generation_<<" device_cast_samples="<<s[1]
    <<" device_packed_live="<<s[2]<<" gpu_pack_ms="<<refPackMsObserved
    <<" gpu_ref_cast_ms="<<work_->timestamps->milliseconds(5)
    <<" gpu_ref_pack_ms="<<work_->timestamps->milliseconds(6)
    <<" cpu_reference_cast_calls=0 cpu_mix_calls=0\n";}
   if(traceCaptured){
    const uint64_t tPrepEnd=::blah2::vw_trace::nowNs();
    const auto atsc7=work_->referenceStage->lastAtscStage7GpuTimings();
    const double refCmdMs=work_->timestamps->millisecondsNonBlocking(9);
    const bool refTsValid=(refCmdMs>=0.0);
    const uint64_t refCmdNs=refTsValid?uint64_t(refCmdMs*1e6+0.5):0u;
    const uint64_t statusCommitNs=(tQuery0>=tStatus0)?(tQuery0-tStatus0):0u;
    const uint64_t queryLogNs=(tPrepEnd>=tQuery0)?(tPrepEnd-tQuery0):0u;
    ::blah2::vw_trace::recordDeferredAtscRef(
     generation_,config_.geometry.clutterSamples,deferredAtscCmd!=VK_NULL_HANDLE,
     atsc7.valid,refTsValid,tPrep0,tPrepEnd,
     subTiming.submitNs,subTiming.waitNs,subTiming.completeResetNs,statusCommitNs,queryLogNs,
     atsc7.totalNs,atsc7.blankRrcKaiserNs,atsc7.whitenFftNs,refCmdNs,refPackMsObserved);
   }
   readyEvidence_=s;
   return true;
  }catch(const ClutterRejected& e){if(committing){fail();
  throw;}return reject(e,"captured_reference");}
   catch(const std::domain_error& e){if(committing){fail();
   throw;}return reject(e,"captured_reference");}
   catch(...){fail();
   throw;}
 }
public:
 bool finishResidentRadar(ResidentFrameOutputs out){
  requireCaptured(false);
  if(!prepared_||canonical_)throw std::logic_error("Resident captured-radar phase or output contract invalid");
  validateOutputs(capturedInput_,capturedCount_,out);
  return executeRadar(out);
 }
 bool finishCanonicalRadar(const CanonicalEndpoint& endpoint,CanonicalProducts& out){
  requireCaptured(false);
  if(!prepared_||!canonical_||tracker_->pending()||retryCanonical_||canonicalResetRequired_)
   throw std::logic_error("Resident canonical finish phase invalid");
  if(!endpoint.consumedSequence||!endpoint.available||endpoint.available>8||
     std::memcmp(&canonicalEndpoint_.stamp,&endpoint.stamp,sizeof(endpoint.stamp))!=0)
   throw std::invalid_argument("Resident canonical endpoint binding invalid");
  canonicalEndpoint_=endpoint;out={};
  try{
    bool runStandalonePrepare=false;
    std::function<void(VkCommandBuffer)> promoteFn;
    bool recordDeferredRef=false;
    uint32_t atscCondWord=0u;
    if(deferredReferencePrepare_){
     deferredReferencePrepare_=false;
     if(work_->referenceStage->hasAtscRemod()){
      if(deferredPromote_){auto fn=std::move(deferredPromote_);fn(VK_NULL_HANDLE);}
      if(work_->deviceCanonical){
       canonicalCommands("atsc remod canonical upload",[&](VkCommandBuffer cb){
        VkBufferCopy up{0,0,work_->canonical->bytes};
        vkCmdCopyBuffer(cb,work_->canonical->handle,work_->deviceCanonical->handle,1,&up);
       });
      }
      const bool autoGuard=config_.reference.atscRemodClutterAuto;
      const bool guardUseRaw=autoGuard&&clutterRefGuard_.useRawForCurrentCpi();
      const bool guardWantProbe=autoGuard&&clutterRefGuard_.shouldProbeAfterCurrentCpi();
      pendingGuardUsedRaw_=pendingGuardWantProbe_=false;
      work_->referenceStage->executeAtscRemod(
       false,autoGuard?std::optional<bool>(guardUseRaw):std::nullopt,guardWantProbe&&guardUseRaw);
      const bool applied=work_->referenceStage->lastAtscRemodApplied();
      const bool effectiveUseRaw=applied&&(autoGuard?guardUseRaw:config_.reference.atscRemodClutterUseRaw);
      atscCondWord=!applied?1u:(effectiveUseRaw?3u:2u);
      if(autoGuard){
       pendingGuardUsedRaw_=applied&&guardUseRaw;
       pendingGuardWantProbe_=applied&&guardWantProbe;
      }
     }else{
      promoteFn=std::move(deferredPromote_);
     }
     recordDeferredRef=true;
     runStandalonePrepare=!canonical_->producer->supportsBatchedPrepare();
    }
    work_->clutter->setGeneration(generation_-1);
    const uint32_t channels=config_.geometry.channels;
    bool producedInline=false;
    std::function<void()> postFence;
    {gpu_host::Scope timer(context_.hostTiming,"radar.ambiguity_postprocess_submit");
     std::vector<VkCommandBuffer> radarQueue;
     std::vector<VkCommandBuffer> radarOwned;
     radarQueue.reserve(20);radarOwned.reserve(10);
     auto freeOwned=[&]{if(!radarOwned.empty()){context_.quarantine.retireCommandBuffers(context_.device,context_.pool,radarOwned.data(),uint32_t(radarOwned.size()));radarOwned.clear();}};
     auto allocCb=[&](const char* phase)->VkCommandBuffer{
      VkCommandBuffer cb=VK_NULL_HANDLE;
      VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      ai.commandPool=context_.pool;ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=1;
      check(vkAllocateCommandBuffers(context_.device,&ai,&cb),phase);
      radarOwned.push_back(cb);
      return cb;
     };
     try{
      if(recordDeferredRef){
       if(promoteFn){
        VkCommandBuffer cb=allocCb("deferred promote");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cb,&bi),"deferred promote");
        promoteFn(cb);
        barrier(cb);
        check(vkEndCommandBuffer(cb),"deferred promote");
        radarQueue.push_back(cb);
       }
       if(atscCondWord){
        VkCommandBuffer cb=allocCb("atsc remod conditioning mode");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cb,&bi),"atsc remod conditioning mode");
        vkCmdUpdateBuffer(cb,work_->referenceStage->metadataBuffer().handle,30u*4u,4u,&atscCondWord);
        barrier(cb);
        check(vkEndCommandBuffer(cb),"atsc remod conditioning mode");
        radarQueue.push_back(cb);
       }
       radarQueue.push_back(work_->commands.handles[0]);
       radarQueue.push_back(work_->referenceStage->commitCommandBuffer());
       if(runStandalonePrepare){
        ensureContextNotTimedOut(context_,"captured reference and commit");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount=uint32_t(radarQueue.size());si.pCommandBuffers=radarQueue.data();
        check(gpu_host::call(context_.hostTiming,"vkQueueSubmit",0,[&]{return vkQueueSubmit(context_.queue,1,&si,context_.fence);}),"captured reference and commit");
        checkFenceWait(context_, context_.fence, gpu_host::call(context_.hostTiming,"vkWaitForFences",0,[&]{return waitFenceBounded(context_, context_.fence, "captured reference and commit");}),"captured reference and commit");
        check(gpu_host::call(context_.hostTiming,"vkResetFences",0,[&]{return vkResetFences(context_.device,1,&context_.fence);}),"captured reference fence reset");
        radarQueue.clear();
        gpu_host::Scope commitTimer(context_.hostTiming,"captured.commit");
        canonical_->producer->prepareSource(context_,config_,*work_->referenceStage,work_->fusionWeights.get(),
          work_->refinementWeights.get(),work_->refinementBeamCount,canonicalEndpoint_.stamp);
       }else{
        VkCommandBuffer cb=allocCb("resident batched prepareSource");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cb,&bi),"resident batched prepareSource");
        canonical_->producer->recordPrepareSource(cb,context_,config_,*work_->referenceStage,work_->fusionWeights.get(),
          work_->refinementWeights.get(),work_->refinementBeamCount,canonicalEndpoint_.stamp);
        barrier(cb);
        check(vkEndCommandBuffer(cb),"resident batched prepareSource");
        radarQueue.push_back(cb);
       }
      }
      work_->clutter->enqueueResidentDeferredReference(radarQueue,radarOwned);
      for(uint32_t first=0,batch=0;first<channels;first+=work_->capacity,++batch){
       const uint32_t active=std::min(work_->capacity,channels-first);
       radarQueue.push_back(work_->commands.handles[2+3*batch]);
       work_->clutter->enqueueResidentDeferredBatch(radarQueue,radarOwned,first,active);
       radarQueue.push_back(work_->commands.handles[4+3*batch]);
      }
      radarQueue.push_back(work_->commands.handles[1]);
      {
       const auto& e=canonicalEndpoint_;
       const bool powerOnly=canonical_->familyCapacity==0;
       VkCommandBuffer cb=allocCb("resident batched produce and merge");
       VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
       bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
       check(vkBeginCommandBuffer(cb,&bi),"resident batched produce and merge");
       barrier(cb);
       if(!powerOnly) candidateMerge_->begin(cb,e.stamp,generation_,e.consumedSequence,e.newestFirst,e.available);
       const CanonicalInput input{context_,config_,e,*doppler_,*work_->fused,work_->selectedComplex.get(),
         work_->fusionWeights.get(),*work_->postprocessStage};
       ProducerReceipt coverage{};
       if(canonical_->producer->tryRecordProduce(cb,input,
           [&](VkCommandBuffer c2,Buffer& families,Buffer& phases,Buffer& stamp,Buffer& status,uint32_t count,uint32_t phaseCount){
            if(powerOnly)throw std::logic_error("Power-only canonical producer emitted family batch");
            candidateMerge_->appendBatch(c2,families,phases,stamp,status,count,phaseCount);
           },coverage,postFence)){
        appendFinalValidation(cb,coverage,powerOnly);
        check(vkEndCommandBuffer(cb),"resident batched produce and merge");
        radarQueue.push_back(cb);
        producedInline=true;
       }else{
        vkEndCommandBuffer(cb);
       }
      }
      ensureContextNotTimedOut(context_,"resident fused radar pipeline");
      VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.commandBufferCount=uint32_t(radarQueue.size());
      si.pCommandBuffers=radarQueue.data();
      check(gpu_host::call(context_.hostTiming,"vkQueueSubmit",0,[&]{return vkQueueSubmit(context_.queue,1,&si,context_.fence);}),"resident fused radar pipeline");
      checkFenceWait(context_, context_.fence, gpu_host::call(context_.hostTiming,"vkWaitForFences",0,[&]{return waitFenceBounded(context_, context_.fence, "resident fused radar pipeline");}),"resident fused radar pipeline");
      if(producedInline&&postFence){postFence();postFence=nullptr;}
      check(gpu_host::call(context_.hostTiming,"vkResetFences",0,[&]{return vkResetFences(context_.device,1,&context_.fence);}),"resident fused radar fence reset");
     }catch(...){freeOwned();throw;}
     freeOwned();
    }
    if(!producedInline){
     produceCanonical();
    }
    auto products=prepareCanonicalTracker();
    prepared_=false;work_->clutter->endFrame();
    evidenceHostResultMs_=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-frameStart_).count();
    hostTiming_.finish();context_.hostTiming=nullptr;
    finishClutterGuard(false,products.clutterGuard);
    out=std::move(products);return true;
  }catch(const ClutterRejected& ex){canonicalResetRequired_=true;return reject(ex,"canonical radar");}
   catch(...){fail();throw;}
 }
 bool retryCanonicalTracker(CanonicalProducts& out){
  if(!canonical_||!retryCanonical_||prepared_||poisoned_||canonicalResetRequired_||tracker_->pending())
   throw std::logic_error("Resident canonical retry phase invalid");
  out={};
  try{auto next=prepareCanonicalTracker();out=std::move(next);retryCanonical_=false;return true;}
  catch(const ClutterRejected& e){return reject(e,"canonical_tracker_retry");}
  catch(...){fail();throw;}
 }
private:
 template<class F>void canonicalCommands(const char* phase,F&& record,bool publication=false){
  gpu_reference::CommandOwner command(context_);command.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command.command,&begin),phase);barrier(command.command);
  record(command.command);barrier(command.command);if(publication)gpu_resident::hostRead(command.command);
  check(vkEndCommandBuffer(command.command),phase);submit(command.command,phase);
 }
 void appendFinalValidation(VkCommandBuffer cb,const ProducerReceipt& coverage,bool powerOnly){
  const auto& e=canonicalEndpoint_;
  // The producer reports only the statically scheduled banks. Eligibility
  // and K are measured inside the calibrated source, on this same device.
  const uint32_t raw=(e.available>=2?1u:0u)|(e.available>=4?2u:0u)|(e.available>=8?4u:0u);
  Buffer* eligibility=canonical_->producer->eligibilityBuffer();
  if(coverage.rankedMask!=raw||!eligibility||eligibility->bytes<21*4||
     &eligibility->context!=&context_||!(eligibility->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
   throw ClutterRejected("Canonical source scheduling or device eligibility binding differs");
  if(!finalControls_)finalControls_=std::make_unique<Buffer>(context_,35*4,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  std::array<uint32_t,35> control{};static_assert(sizeof(e.stamp)==16*4);
  std::memcpy(control.data(),&e.stamp,sizeof(e.stamp));
  const auto& g=config_.geometry;const auto& p=config_.postprocess;
  const uint32_t dimensions[]={e.available,raw,g.clutterSamples,g.channels,config_.correlation*g.doppler,
   g.doppler*g.delays,work_->capacity,work_->clutter->residentBlockCount(),
   uint32_t(config_.reference.mode==ReferenceMode::capturedArray),work_->referenceStage->covariancePartials(),
   track_before_detect::detectorPassCount(p.integrationCpis),p.beamCount,work_->postprocessStage->expectedTrainingAdds(),
   uint32_t(p.epoch),uint32_t(p.epoch>>32),g.doppler,g.delays,track_before_detect::motionEcho(
   {p.integrationDelayMotionBins,p.integrationDopplerMotionBins,p.integrationDelayDriftPerHz!=0}),p.integrationBeamTolerance};
  static_assert(sizeof(dimensions)==19*4);std::copy_n(dimensions,19,control.data()+16);
  if(!finalGuard_||guardedEligibility_!=eligibility->handle){
   finalGuard_=std::make_unique<Kernel>(context_,gpu_final_frame::shader,std::vector<Buffer*>{&work_->referenceStage->metadataBuffer(),
   work_->status.get(),&work_->clutter->residentStatusReceipt(),&work_->postprocessStage->metadataBuffer(),
   eligibility,&candidateMerge_->outputBuffer(),finalControls_.get()});
   guardedEligibility_=eligibility->handle;
  }
  if(powerOnly)candidateMerge_->begin(cb,e.stamp,generation_,e.consumedSequence,e.newestFirst,e.available);
  candidateMerge_->finish(cb);vkCmdUpdateBuffer(cb,finalControls_->handle,0,sizeof(control),control.data());
  barrier(cb);finalGuard_->append(cb,{1,0,0,0,0});
 }
 void produceCanonical(){
  const auto& e=canonicalEndpoint_;
  const bool powerOnly=canonical_->familyCapacity==0;
  if(!powerOnly){
   canonicalCommands("canonical merge begin",[&](VkCommandBuffer cb){
    candidateMerge_->begin(cb,e.stamp,generation_,e.consumedSequence,e.newestFirst,e.available);
   });
  }
  const CanonicalInput input{context_,config_,e,*doppler_,*work_->fused,work_->selectedComplex.get(),
    work_->fusionWeights.get(),*work_->postprocessStage};
  const auto coverage=canonical_->producer->produce(input,
   [&](VkCommandBuffer cb,Buffer& families,Buffer& phases,Buffer& stamp,Buffer& status,uint32_t count,uint32_t phaseCount){
    if(powerOnly)throw std::logic_error("Power-only canonical producer emitted family batch");
    candidateMerge_->appendBatch(cb,families,phases,stamp,status,count,phaseCount);
   });
  canonicalCommands("canonical merge and frame validation",[&](VkCommandBuffer cb){
   appendFinalValidation(cb,coverage,powerOnly);
  });
 }
 CanonicalProducts prepareCanonicalTracker(){
  const auto& e=canonicalEndpoint_;
  constexpr uint64_t accountingBytes=gpu_candidate_merge::Stage::accountingBytes;
  constexpr uint32_t eligibilityBytes=21*4;
  auto* atsc=work_->referenceStage->atscState();
  const uint64_t atscBytes=atsc?sizeof(CanonicalProducts::atscPilot):0;
  auto* fmHd=work_->referenceStage->fmHdScalars();
  const uint64_t fmHdBytes=fmHd?uint64_t(gpu_reference::FmHdReferenceStage::kScalarWords)*4ull:0;
  constexpr uint64_t statusBytes=gpu_resident::words*4;
  const uint64_t presBytes=work_->presentationBuffer?work_->presentationBuffer->bytes:0;
  const uint64_t offAcc=0;
  const uint64_t offElig=offAcc+accountingBytes;
  const uint64_t offAtsc=offElig+eligibilityBytes;
  const uint64_t offStatus=offAtsc+atscBytes;
  const uint64_t offFmHd=offStatus+statusBytes;
  const uint64_t offPres=offFmHd+fmHdBytes;
  const uint64_t offDet=offPres+presBytes;
  const uint64_t detCapBytes=candidateMerge_->outputBuffer().bytes;
  const uint64_t detPreCopyBytes=std::min<uint64_t>(detCapBytes,65536u);
  auto* eligibilityBuf=canonical_->producer->eligibilityBuffer();
  const bool batchPub=detectionReadback_&&eligibilityBuf&&offDet+detCapBytes<=detectionReadback_->bytes;
  std::function<void(VkCommandBuffer)> afterPrepare;
  if(batchPub){
   afterPrepare=[&](VkCommandBuffer cb){
    const VkBufferCopy receipt{gpu_candidate_merge::Stage::accountingByteOffset,offAcc,accountingBytes};
    vkCmdCopyBuffer(cb,candidateMerge_->accountingBuffer().handle,detectionReadback_->handle,1,&receipt);
    const VkBufferCopy quality{0,offElig,eligibilityBytes};
    vkCmdCopyBuffer(cb,eligibilityBuf->handle,detectionReadback_->handle,1,&quality);
    if(atsc){const VkBufferCopy transfer{0,offAtsc,atscBytes};
     vkCmdCopyBuffer(cb,atsc->handle,detectionReadback_->handle,1,&transfer);}
    const VkBufferCopy statusCopy{0,offStatus,statusBytes};
    vkCmdCopyBuffer(cb,work_->status->handle,detectionReadback_->handle,1,&statusCopy);
    if(fmHd){const VkBufferCopy fmCopy{0,offFmHd,fmHdBytes};
     vkCmdCopyBuffer(cb,fmHd->handle,detectionReadback_->handle,1,&fmCopy);}
    if(work_->presentationBuffer){
     const VkBufferCopy presCopy{0,offPres,presBytes};
     vkCmdCopyBuffer(cb,work_->presentationBuffer->handle,detectionReadback_->handle,1,&presCopy);
    }
    const VkBufferCopy detCopy{0,offDet,detPreCopyBytes};
    vkCmdCopyBuffer(cb,candidateMerge_->outputBuffer().handle,detectionReadback_->handle,1,&detCopy);
   };
  }
  if(!tracker_->prepare({generation_,e.consumedSequence,e.trackerTimestamp},afterPrepare)){
   if(work_&&work_->clutter&&detectionReadback_&&detectionReadback_->bytes>=64&&detectionReadback_->mapped){
    canonicalCommands("reject clutter receipt readback",[&](VkCommandBuffer cb){
     const VkBufferCopy c{0,0,64};vkCmdCopyBuffer(cb,work_->clutter->residentStatusReceipt().handle,detectionReadback_->handle,1,&c);
     VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};m.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;m.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
     vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&m,0,nullptr,0,nullptr);
    });
    detectionReadback_->invalidate(0,64);
    const auto* nw=static_cast<const uint32_t*>(detectionReadback_->mapped);
    std::cerr<<"GPU_CANONICAL_CLUTTER_RECEIPT err="<<nw[0]<<" phase="<<nw[1]<<" row="<<nw[2]<<" ch="<<nw[3]
      <<" refBlocks="<<nw[4]<<" expectBlocks="<<work_->clutter->residentBlockCount()
      <<" activeCh="<<nw[11]<<" fact="<<nw[12]<<" cap="<<work_->capacity<<"\n";std::cerr.flush();
   }
   const uint32_t trackerErr=tracker_->evidencePrepared()[0];
   std::cerr<<"GPU_CANONICAL_TRACKER_REJECT lane="<<e.stamp.lane<<" seq="<<e.stamp.sequence<<" avail="<<e.available<<" gen="<<generation_<<" err="<<trackerErr<<"\n";std::cerr.flush();
   throw ClutterRejected(trackerErr==405u?"Resident canonical detection capacity exceeded":(trackerErr==327u?"Resident canonical tracker capacity exceeded":"Resident canonical tracking rejected final detections"));}
  CanonicalProducts products;
  static_assert(accountingBytes==sizeof(products.accounting));
  tracker_->copyPreparedCompact(products.checkpoint,&products.tracker);
  products.measurements=tracker_->copyPreparedMeasurementRecords();
  const uint32_t count=tracker_->evidencePrepared()[19];
  const uint64_t bytes=canonical_gpu_detections::bytes(count);
  const uint64_t publishedBytes=bytes+accountingBytes+eligibilityBytes+atscBytes+statusBytes+fmHdBytes+presBytes;
  if(publishedBytes>detectionReadback_->bytes)throw ClutterRejected("Canonical detector prefix exceeds publication capacity");
  const uint32_t* words=nullptr;
  const uint32_t* accWords=nullptr;
  const uint32_t* q=nullptr;
  const uint32_t* atscWords=nullptr;
  const uint32_t* statusWordsPtr=nullptr;
  const uint32_t* fmHdWords=nullptr;
  const uint32_t* pw=nullptr;
  if(batchPub){
   if(bytes>detPreCopyBytes){
    canonicalCommands("canonical detector overflow readback",[&](VkCommandBuffer cb){
     const VkBufferCopy detCopy{0,offDet,bytes};
     vkCmdCopyBuffer(cb,candidateMerge_->outputBuffer().handle,detectionReadback_->handle,1,&detCopy);
    },true);
   }
   detectionReadback_->invalidate(0,offDet+bytes);
   const auto* base=static_cast<const uint32_t*>(detectionReadback_->mapped);
   accWords=base+offAcc/4;
   q=base+offElig/4;
   atscWords=base+offAtsc/4;
   statusWordsPtr=base+offStatus/4;
   fmHdWords=fmHd?(base+offFmHd/4):nullptr;
   pw=base+offPres/4;
   words=base+offDet/4;
  }else{
   canonicalCommands("canonical detector publication",[&](VkCommandBuffer cb){
    const VkBufferCopy copy{0,0,bytes};
    vkCmdCopyBuffer(cb,candidateMerge_->outputBuffer().handle,detectionReadback_->handle,1,&copy);
    const VkBufferCopy receipt{gpu_candidate_merge::Stage::accountingByteOffset,bytes,accountingBytes};
    vkCmdCopyBuffer(cb,candidateMerge_->accountingBuffer().handle,detectionReadback_->handle,1,&receipt);
    const VkBufferCopy quality{0,bytes+accountingBytes,eligibilityBytes};
    vkCmdCopyBuffer(cb,canonical_->producer->eligibilityBuffer()->handle,detectionReadback_->handle,1,&quality);
    if(atsc){const VkBufferCopy transfer{0,bytes+accountingBytes+eligibilityBytes,atscBytes};
     vkCmdCopyBuffer(cb,atsc->handle,detectionReadback_->handle,1,&transfer);}
    const VkBufferCopy statusCopy{0,bytes+accountingBytes+eligibilityBytes+atscBytes,statusBytes};
    vkCmdCopyBuffer(cb,work_->status->handle,detectionReadback_->handle,1,&statusCopy);
    if(fmHd){const VkBufferCopy fmCopy{0,bytes+accountingBytes+eligibilityBytes+atscBytes+statusBytes,fmHdBytes};
     vkCmdCopyBuffer(cb,fmHd->handle,detectionReadback_->handle,1,&fmCopy);}
    if(work_->presentationBuffer){
     const VkBufferCopy presCopy{0,bytes+accountingBytes+eligibilityBytes+atscBytes+statusBytes+fmHdBytes,presBytes};
     vkCmdCopyBuffer(cb,work_->presentationBuffer->handle,detectionReadback_->handle,1,&presCopy);
    }
   },true);
   detectionReadback_->invalidate(0,publishedBytes);
   words=static_cast<const uint32_t*>(detectionReadback_->mapped);
   accWords=words+bytes/4;
   q=words+(bytes+accountingBytes)/4;
   atscWords=q+eligibilityBytes/4;
   statusWordsPtr=words+(bytes+accountingBytes+eligibilityBytes+atscBytes)/4;
   fmHdWords=fmHd?(words+(bytes+accountingBytes+eligibilityBytes+atscBytes+statusBytes)/4):nullptr;
   pw=words+(bytes+accountingBytes+eligibilityBytes+atscBytes+statusBytes+fmHdBytes)/4;
  }
  if(words[0]!=canonical_gpu_detections::schema||words[1]||words[2]!=count)
   throw ClutterRejected("Canonical detector and tracker accepted different final products");
  std::memcpy(products.accounting.data(),accWords,accountingBytes);
  if(atsc)std::copy_n(atscWords,products.atscPilot.size(),products.atscPilot.begin());
  if(fmHdWords){
   const auto dm=gpu_reference::FmHdReferenceStage::decodeScalars(fmHdWords,gpu_reference::FmHdReferenceStage::kScalarWords);
   products.fmHdMetrics={true,dm.applied,dm.detailed,dm.hdPeakSnrValid,dm.activeSubbandMask,
    dm.analogAmVarBefore,dm.analogAmVarAfter,dm.hdPeakSnrDb};
  }
  std::array<uint32_t,gpu_resident::words> residentStatus{};
  std::memcpy(residentStatus.data(),statusWordsPtr,statusBytes);
  products.clutterEnergy=gpu_resident::decodeClutterEnergy(residentStatus);
  if(work_->presentationBuffer){
   const auto geom=gpu_resident::presentationGeometry(config_.geometry.doppler,config_.geometry.delays);
   if(pw[0]!=gpu_resident::presentationMagic||pw[1]!=geom.outRows||pw[2]!=geom.outCols||pw[3]!=geom.stride)
    throw ClutterRejected("Canonical presentation map header invalid");
   double noisePower=0;std::memcpy(&noisePower,pw+4,8);
   float peakLinear=0;std::memcpy(&peakLinear,pw+6,4);
   const double peakAmp=std::sqrt(std::max(0.0,double(peakLinear)));
   const double maxPower=10.0*std::log10(std::max(1e-30,peakAmp))-noisePower;
   if(!std::isfinite(noisePower)||!std::isfinite(maxPower))
    throw ClutterRejected("Canonical presentation map metrics nonfinite");
   products.presentationMap.assign(pw,pw+geom.totalWords);
   std::memcpy(products.presentationMap.data()+6,&maxPower,8);
   for(uint32_t i=gpu_resident::presentationHeader;i<geom.totalWords;++i){
    float rawDb=0;std::memcpy(&rawDb,pw+i,4);
    const float cellDb=float(std::round((double(rawDb)-noisePower)*4.0)*0.25);
    if(!std::isfinite(cellDb))throw ClutterRejected("Canonical presentation map cell nonfinite");
    std::memcpy(products.presentationMap.data()+i,&cellDb,4);
   }
  }
  const uint32_t raw=(e.available>=2?1u:0u)|(e.available>=4?2u:0u)|(e.available>=8?4u:0u);
  const auto reason=q[0]==7u?ExclusionReason::none:!q[1]?ExclusionReason::pilotQuality:
    q[0]==raw?ExclusionReason::warmup:ExclusionReason::conditioningReset;
  products.coverage={q[0],q[0],7u^q[0],reason,q[20]};
  if(!canonical_gpu_detections::validAccounting(products.accounting,products.coverage,e.available,count,canonical_->refineDopplerPhase))
   throw ClutterRejected("Fixed publication disposition counts disagree");
  products.detections.assign(words,words+bytes/4);
  return products;
 }
 // Reuse captured input already uploaded by prepareCaptured; no per-frame CPU DSP.
 bool executeRadar(ResidentFrameOutputs out){
  const auto& g=config_.geometry;
  const uint32_t n=g.clutterSamples,live=config_.correlation*g.doppler,tail=n-live;
  try {
   const bool diagnosticResidual=out.filtered||out.tail||config_.replayMaxBytes;
   const bool traceOn=::blah2::vw_trace::enabled();
   const uint64_t tRadarGpu0=traceOn?::blah2::vw_trace::nowNs():0u;
   std::array<uint32_t,gpu_resident::words> s{};
   if(optQueueEligible_){
    const auto batchStart=std::chrono::steady_clock::now();
    std::vector<VkCommandBuffer> radarQueue;
    std::vector<VkCommandBuffer> radarOwned;
    radarQueue.reserve(10);radarOwned.reserve(4);
    auto freeOwned=[&]{
     if(!radarOwned.empty()){
      context_.quarantine.retireCommandBuffers(context_.device,context_.pool,radarOwned.data(),uint32_t(radarOwned.size()));
      radarOwned.clear();
     }
    };
    const auto submitQueue=[&](const char* phase){
     ensureContextNotTimedOut(context_,phase);
     VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
     si.commandBufferCount=uint32_t(radarQueue.size());
     si.pCommandBuffers=radarQueue.data();
     check(gpu_host::call(context_.hostTiming,"vkQueueSubmit",0,[&]{return vkQueueSubmit(context_.queue,1,&si,context_.fence);}),phase);
     checkFenceWait(context_,context_.fence,gpu_host::call(context_.hostTiming,"vkWaitForFences",0,[&]{return waitFenceBounded(context_,context_.fence,phase);}),phase);
     check(gpu_host::call(context_.hostTiming,"vkResetFences",0,[&]{return vkResetFences(context_.device,1,&context_.fence);}),"resident combined fence reset");
    };
    if(diagnosticResidual&&pendingGuardWantProbe_){
     auto* savedTiming=context_.hostTiming;context_.hostTiming=nullptr;
     try{canonicalCommands("probe save ch0 f32 opt",[&](VkCommandBuffer cb){
      work_->probeCastSurv0->append(cb,{n,n,config_.surveillanceChannels.front()*n,0u,0});
      barrier(cb);
      const VkBufferCopy cp{0,0,uint64_t(n)*8u};
      vkCmdCopyBuffer(cb,work_->clutter->residentSurveillance().handle,work_->referenceStage->atscRawF32Buffer().handle,1,&cp);
     });}catch(...){context_.hostTiming=savedTiming;throw;}
     context_.hostTiming=savedTiming;
    }
    try {
     {gpu_host::Scope timer(context_.hostTiming,"radar.ambiguity_postprocess_submit");
     work_->clutter->enqueueResidentDeferredReference(radarQueue,radarOwned);
     radarQueue.push_back(work_->commands.handles[2]);
     work_->clutter->enqueueResidentDeferredBatch(radarQueue,radarOwned,0,1);
     radarQueue.push_back(work_->commands.handles[diagnosticResidual?3:4]);
     if(!diagnosticResidual){
      radarQueue.push_back(work_->commands.handles[1]);
      submitQueue("resident combined noncanonical radar");
     }else{
      submitQueue("resident combined noncanonical clutter");
     }}
    } catch(...) { freeOwned(); throw; }
    freeOwned();
    const double batchWall=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-batchStart).count();
    if(diagnosticResidual){
     const auto diagS=status(0);
     if(diagS[gpu_resident::surveillanceSamples]!=uint64_t(n) ||
        diagS[gpu_resident::subtractedSamples]!=uint64_t(n) ||
        diagS[gpu_resident::surveillanceLive]!=uint64_t(live))
      throw std::runtime_error("Resident filtered coverage mismatch");
     if(out.filtered || out.tail){
      gpu_host::Scope timer(context_.hostTiming,"radar.filtered_tail_copy",0);
      const auto* filtered=static_cast<const D*>(work_->canonical->mapped);
      const size_t source=config_.surveillanceChannels[0];
      work_->canonical->invalidate(uint64_t(source)*n*16,uint64_t(n)*16);
      if(out.filtered)std::memcpy(out.filtered,filtered+source*n,size_t(n)*16);
      if(out.tail)std::memcpy(out.tail,filtered+source*n+live,size_t(tail)*16);
     }
     {gpu_host::Scope timer(context_.hostTiming,"radar.ambiguity_postprocess_submit");
     submit(work_->commands.handles[1],"resident ambiguity and fusion");}
    }
    if(!work_->clutter->completeResidentDeferredReference()){
     prepared_=false;
     context_.hostTiming=nullptr;
     hostTiming_.abandon();
     context_.diagnostics.stream()<<"GPU_RESIDENT_END frame="<<generation_<<" valid=0 phase=native_reference\n";
     context_.diagnostics.flush();
     return false;
    }
    if(!work_->clutter->completeResidentDeferredBatch(0,0,1,batchWall)){
     prepared_=false;
     context_.hostTiming=nullptr;
     hostTiming_.abandon();
     context_.diagnostics.stream()<<"GPU_RESIDENT_END frame="<<generation_<<" valid=0 phase=native_batch first=0\n";
     context_.diagnostics.flush();
     return false;
    }
    const auto batchS=status(diagnosticResidual?0u:1u);
    const uint64_t expectedSubtracted=uint64_t(diagnosticResidual?n:live);
    if(batchS[gpu_resident::surveillanceSamples]!=uint64_t(n))
     throw std::runtime_error("Resident input coverage mismatch");
    if(batchS[gpu_resident::subtractedSamples]!=expectedSubtracted || batchS[gpu_resident::surveillanceLive]!=uint64_t(live))
     throw std::runtime_error("Resident filtered coverage mismatch");
    {gpu_host::Scope timer(context_.hostTiming,"radar.batch_query_log",0);
    const double packMs=work_->timestamps->milliseconds(1);
    const double subtractPackMs=work_->timestamps->milliseconds(2);
    context_.diagnostics.stream()<<std::setprecision(12)<<"GPU_RESIDENT_BATCH frame="<<generation_<<" first=0 active=1"
     <<" device_cast_total="<<batchS[3]<<" device_subtract_total="<<batchS[4]<<" device_packed_live_total="<<batchS[5]
     <<" gpu_pack_ms="<<packMs<<" gpu_subtract_pack_ms="<<subtractPackMs
     <<" fused_subtract_pack="<<(diagnosticResidual?0:1)
     <<" cpu_cast_calls=0 cpu_subtract_calls=0 cpu_ambiguity_pack_calls=0\n";
    batchEvidence_[0]={batchS,packMs,work_->timestamps->observed(2)};}
    const uint64_t tReadback0=traceOn?::blah2::vw_trace::nowNs():0u;
    if(traceOn){
     const double spMs=work_->sparseEcaCd?work_->timestamps->millisecondsNonBlocking(7):0.0;
     const double cpMs=work_->timestamps->millisecondsNonBlocking(8);
     const uint64_t spNs=(spMs>0.0)?uint64_t(spMs*1e6):0u;
     const uint64_t subNs=(batchEvidence_[0].subtractMs>0.0)?uint64_t(batchEvidence_[0].subtractMs*1e6):0u;
     const uint64_t cpNs=(cpMs>0.0)?uint64_t(cpMs*1e6):0u;
     ::blah2::vw_trace::recordRadarSpan("radar_gpu_exec",out.traceLane,generation_,true,false,
      tRadarGpu0,tReadback0,spNs,subNs,cpNs,0u);
     if(work_->sparseEcaCd&&work_->sparseEcaCd->statsEnabled()){
      gpu_sparse_eca_cd::Stage::SubstepTiming spSt{};
      if(work_->sparseEcaCd->readStatsAfterFence(spSt)){
       ::blah2::vw_trace::recordSparseSubsteps(
        out.traceLane,generation_,n,spSt.selectedK,spSt.tsValid,spSt.kValid,spSt.solvedOk,spSt.rollback,
        work_->sparseEcaCd->batchBcActive(),work_->sparseEcaCd->tailPlanActive(),
        false,
        spSt.packRefNs,spSt.packBcNs,spSt.fftFwdNs,spSt.xspecAccNs,spSt.corrIfftNs,
        spSt.rankSelectNs,spSt.gramRhsNs,spSt.solveNs,spSt.subtractNs,spSt.totalNs,
        work_->sparseEcaCd->earlySelectActive(),work_->sparseEcaCd->earlyRetainA());
       if(spSt.kValid){
        ::blah2::vw_trace::recordSparseSelectDiag(
         out.traceLane,generation_,spSt.selectedK,spSt.selectedLags.data(),
         spSt.medianEnergy,spSt.maxLagEnergy,spSt.minPickedEnergy,spSt.thresholdEnergy,
         spSt.deferredPackDispatches,spSt.deferredScatterDispatches);
       }
      }
     }
    }
    uint64_t readbackBytes=0u;
    {gpu_host::Scope timer(context_.hostTiming,"radar.map_status_copy");
    s=status(0);
    const uint64_t cells=uint64_t(g.doppler)*g.delays;
    if(s[gpu_resident::shiftedCells]!=cells*g.channels || s[gpu_resident::fusedCells]!=cells)
     throw std::runtime_error("Resident map coverage mismatch");
    if(work_->postprocessStage)work_->postprocessStage->checkStatus();
    output_->invalidate(0,output_->bytes);
    work_->fusedReadback->invalidate(0,work_->fusedReadback->bytes);
    std::memcpy(out.maps,output_->mapped,output_->bytes);
    readbackBytes+=output_->bytes;
    if(config_.realOnlyFused)std::memcpy(out.fusedReal,work_->fusedReadback->mapped,work_->fusedReadback->bytes);
    else std::memcpy(out.fused,work_->fusedReadback->mapped,work_->fusedReadback->bytes);
    readbackBytes+=work_->fusedReadback->bytes;
    if(work_->selectedComplexReadback){
     work_->selectedComplexReadback->invalidate(0,work_->selectedComplexReadback->bytes);
     std::memcpy(out.selectedComplex,work_->selectedComplexReadback->mapped,work_->selectedComplexReadback->bytes);
     readbackBytes+=work_->selectedComplexReadback->bytes;
    }}
    if(work_->postprocessStage){
     {gpu_host::Scope timer(context_.hostTiming,"radar.postprocess_copy");
     if(!work_->postprocessInlineStaging ||
        !work_->postprocessStage->copyStagedOutputs(out.postprocess,*work_->postprocessInlineStaging,work_->inlineStagingLayout)){
      work_->postprocessStage->copyOutputs(out.postprocess);
     }}
     if(traceOn){
      ::blah2::vw_trace::recordRadarSpan("radar_host_readback",out.traceLane,generation_,true,false,
       tReadback0,::blah2::vw_trace::nowNs(),0u,0u,0u,readbackBytes);
     }
     {gpu_host::Scope timer(context_.hostTiming,"radar.postprocess_query_log");
     work_->postprocessStage->log(generation_);}}
    else if(traceOn){
     ::blah2::vw_trace::recordRadarSpan("radar_host_readback",out.traceLane,generation_,true,false,
      tReadback0,::blah2::vw_trace::nowNs(),0u,0u,0u,readbackBytes);
    }
   }else{
   bool nativeReady=false;
   {gpu_host::Scope timer(context_.hostTiming,"radar.native_reference");
   nativeReady=work_->clutter->beginFrameResident();}
   if(!nativeReady){
    prepared_=false;
    context_.hostTiming=nullptr;
    hostTiming_.abandon();
    context_.diagnostics.stream()<<"GPU_RESIDENT_END frame="<<generation_<<" valid=0 phase=native_reference\n";
    context_.diagnostics.flush();
    return false;
   }
   uint64_t legacySparseGpuNs=0u,legacySubPackGpuNs=0u;
   bool legacySparseValid=bool(work_->sparseEcaCd);
   for(uint32_t first=0,batch=0;first<g.channels;first+=work_->capacity,++batch){
    const uint32_t active=std::min(work_->capacity,g.channels-first);
    std::array<uint32_t,gpu_resident::words> bs{};
    {gpu_host::Scope timer(context_.hostTiming,"radar.pack",first);
    submit(work_->commands.handles[2+3*batch],"resident surveillance packing");
    bs=status();
     if(bs[gpu_resident::surveillanceSamples]!=uint64_t(n)*(first+active))throw std::runtime_error("Resident input coverage mismatch");}
    if(first==0&&diagnosticResidual&&pendingGuardWantProbe_){
     auto* savedTiming=context_.hostTiming;context_.hostTiming=nullptr;
     try{canonicalCommands("probe save ch0 f32",[&](VkCommandBuffer cb){
      const VkBufferCopy cp{0,0,uint64_t(n)*8u};
      vkCmdCopyBuffer(cb,work_->clutter->residentSurveillance().handle,work_->referenceStage->atscRawF32Buffer().handle,1,&cp);
     });}catch(...){context_.hostTiming=savedTiming;throw;}
     context_.hostTiming=savedTiming;
    }
    bool batchReady=false;
    {gpu_host::Scope timer(context_.hostTiming,"radar.native_batch",first);
    batchReady=work_->clutter->processResident(first,active);}
    if(!batchReady){
     prepared_=false;
     context_.hostTiming=nullptr;
     hostTiming_.abandon();
     context_.diagnostics.stream()<<"GPU_RESIDENT_END frame="<<generation_<<" valid=0 phase=native_batch first="<<first<<'\n';
     context_.diagnostics.flush();
     return false;
    }
    {gpu_host::Scope timer(context_.hostTiming,"radar.subtract_pack",first);
    submit(work_->commands.handles[(diagnosticResidual?3:4)+3*batch],diagnosticResidual?
     "resident subtraction and ambiguity packing":"resident fused subtraction and ambiguity packing");
    bs=status();}
    const uint64_t expectedSubtracted=uint64_t(diagnosticResidual?n:live)*(first+active);
    if(bs[gpu_resident::subtractedSamples]!=expectedSubtracted || bs[gpu_resident::surveillanceLive]!=uint64_t(live)*(first+active))
     throw std::runtime_error("Resident filtered coverage mismatch");
    if(out.filtered || out.tail){
     gpu_host::Scope timer(context_.hostTiming,"radar.filtered_tail_copy",first);
     const auto* filtered=static_cast<const D*>(work_->canonical->mapped);
     for(uint32_t c=first;c<first+active;++c){
      const size_t source=config_.surveillanceChannels[c];
      work_->canonical->invalidate(uint64_t(source)*n*16,uint64_t(n)*16);
      if(out.filtered)std::memcpy(out.filtered+size_t(c)*n,filtered+source*n,size_t(n)*16);
      if(out.tail)std::memcpy(out.tail+size_t(c)*tail,filtered+source*n+live,size_t(tail)*16);
     }
    }
    {gpu_host::Scope timer(context_.hostTiming,"radar.batch_query_log",first);
    const double packMs=work_->timestamps->milliseconds(1);
    const double subMs=work_->timestamps->milliseconds(2);
    if(traceOn){
     if(subMs>0.0)legacySubPackGpuNs+=uint64_t(subMs*1e6);
     if(legacySparseValid){
      const double spMs=work_->timestamps->millisecondsNonBlocking(7);
      if(spMs>=0.0)legacySparseGpuNs+=uint64_t(spMs*1e6);
      else{legacySparseValid=false;legacySparseGpuNs=0u;}
     }
     if(work_->sparseEcaCd&&work_->sparseEcaCd->statsEnabled()){
      gpu_sparse_eca_cd::Stage::SubstepTiming spSt{};
      if(work_->sparseEcaCd->readStatsAfterFence(spSt)){
       ::blah2::vw_trace::recordSparseSubsteps(
        out.traceLane,generation_,n,spSt.selectedK,spSt.tsValid,spSt.kValid,spSt.solvedOk,spSt.rollback,
        work_->sparseEcaCd->batchBcActive(),work_->sparseEcaCd->tailPlanActive(),
        false,
        spSt.packRefNs,spSt.packBcNs,spSt.fftFwdNs,spSt.xspecAccNs,spSt.corrIfftNs,
        spSt.rankSelectNs,spSt.gramRhsNs,spSt.solveNs,spSt.subtractNs,spSt.totalNs,
        work_->sparseEcaCd->earlySelectActive(),work_->sparseEcaCd->earlyRetainA());
       if(spSt.kValid){
        ::blah2::vw_trace::recordSparseSelectDiag(
         out.traceLane,generation_,spSt.selectedK,spSt.selectedLags.data(),
         spSt.medianEnergy,spSt.maxLagEnergy,spSt.minPickedEnergy,spSt.thresholdEnergy,
         spSt.deferredPackDispatches,spSt.deferredScatterDispatches);
       }
      }
     }
    }
    context_.diagnostics.stream()<<std::setprecision(12)<<"GPU_RESIDENT_BATCH frame="<<generation_<<" first="<<first<<" active="<<active
     <<" device_cast_total="<<bs[3]<<" device_subtract_total="<<bs[4]<<" device_packed_live_total="<<bs[5]
     <<" gpu_pack_ms="<<packMs<<" gpu_subtract_pack_ms="<<subMs
     <<" fused_subtract_pack="<<(diagnosticResidual?0:1)
     <<" cpu_cast_calls=0 cpu_subtract_calls=0 cpu_ambiguity_pack_calls=0\n";
     if(batch>=batchEvidence_.size()){throw std::runtime_error("Resident batch evidence overflow");}
      batchEvidence_[batch]={bs,packMs,work_->timestamps->observed(2)};}
   }
   {gpu_host::Scope timer(context_.hostTiming,"radar.ambiguity_postprocess_submit");
   submit(work_->commands.handles[1],"resident ambiguity and fusion");}
   const uint64_t tReadback0=traceOn?::blah2::vw_trace::nowNs():0u;
   if(traceOn){
    const double cpMs=work_->timestamps->millisecondsNonBlocking(8);
    const uint64_t cpNs=(cpMs>0.0)?uint64_t(cpMs*1e6):0u;
    ::blah2::vw_trace::recordRadarSpan("radar_gpu_exec",out.traceLane,generation_,false,false,
     tRadarGpu0,tReadback0,legacySparseValid?legacySparseGpuNs:0u,legacySubPackGpuNs,cpNs,0u);
   }
   uint64_t readbackBytes=0u;
   {gpu_host::Scope timer(context_.hostTiming,"radar.map_status_copy");
   s=status();
   const uint64_t cells=uint64_t(g.doppler)*g.delays;
   if(s[gpu_resident::shiftedCells]!=cells*g.channels || s[gpu_resident::fusedCells]!=cells)
    throw std::runtime_error("Resident map coverage mismatch");
   if(work_->postprocessStage)work_->postprocessStage->checkStatus();
   output_->invalidate(0,output_->bytes);
   work_->fusedReadback->invalidate(0,work_->fusedReadback->bytes);
   std::memcpy(out.maps,output_->mapped,output_->bytes);
   readbackBytes+=output_->bytes;
   if(config_.realOnlyFused)std::memcpy(out.fusedReal,work_->fusedReadback->mapped,work_->fusedReadback->bytes);
   else std::memcpy(out.fused,work_->fusedReadback->mapped,work_->fusedReadback->bytes);
   readbackBytes+=work_->fusedReadback->bytes;
   if(work_->selectedComplexReadback){
    work_->selectedComplexReadback->invalidate(0,work_->selectedComplexReadback->bytes);
    std::memcpy(out.selectedComplex,work_->selectedComplexReadback->mapped,work_->selectedComplexReadback->bytes);
    readbackBytes+=work_->selectedComplexReadback->bytes;
   }}
   // Final resident detection records must be consumed before optional stage
   // reconstruction reuses them. A remains committed until explicit caller ack.
   if(tracker_){
    {gpu_host::Scope timer(context_.hostTiming,"radar.tracker_prepare");
     if(!tracker_->prepare({generation_,out.consumedInputSequence,out.trackerTimestamp}))throw ClutterRejected("GPU tracker numeric or capacity rejection");}
    {gpu_host::Scope timer(context_.hostTiming,"radar.tracker_copy");
    tracker_->copyPrepared(out.tracker);}
   }
   // Preserve both diagnostic map outputs before reusing the staging buffer.
   if(work_->postprocessStage){
    {gpu_host::Scope timer(context_.hostTiming,"radar.postprocess_copy");
    work_->postprocessStage->copyOutputs(out.postprocess);}
    if(traceOn){
     ::blah2::vw_trace::recordRadarSpan("radar_host_readback",out.traceLane,generation_,false,false,
      tReadback0,::blah2::vw_trace::nowNs(),0u,0u,0u,readbackBytes);
    }
    {gpu_host::Scope timer(context_.hostTiming,"radar.postprocess_query_log");
    work_->postprocessStage->log(generation_);}}
   else if(traceOn){
    ::blah2::vw_trace::recordRadarSpan("radar_host_readback",out.traceLane,generation_,false,false,
     tReadback0,::blah2::vw_trace::nowNs(),0u,0u,0u,readbackBytes);
   }
   }
   {gpu_host::Scope timer(context_.hostTiming,"radar.end_frame");
   prepared_=false;
   work_->clutter->endFrame();}
   const double wall=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-frameStart_).count();
   {gpu_host::Scope timer(context_.hostTiming,"radar.result_query_log");
   context_.diagnostics.stream()<<std::setprecision(12)<<"GPU_RESIDENT_END frame="<<generation_<<" valid=1 device_shifted_cells="<<s[6]
    <<" device_fused_cells="<<s[7]<<" gpu_ambiguity_ms="<<work_->timestamps->milliseconds(3)
    <<" gpu_fusion_readback_ms="<<work_->timestamps->milliseconds(4)<<" host_reference_to_result_ms="<<wall
    <<" cpu_bulk_calls=0 cpu_solve_calls=0 cpu_subtract_calls=0 cpu_fusion_calls=0 supplied_reference=0 stages="<<config_.stages<<'\n';
    context_.diagnostics.flush();}
   finalEvidence_=s;
   if(out.clutterEnergy)*out.clutterEnergy=gpu_resident::decodeClutterEnergy(s);
   if(work_->postprocessStage && work_->postprocessStage->tracing() && (out.traceSequence==19u || out.traceSequence==1u)){
    const auto ce=gpu_resident::decodeClutterEnergy(s);
    const double ccr=ce.available&&ce.preMean>0&&ce.postMean>0?
     10.*(std::log10(ce.preMean)-std::log10(ce.postMean)):std::numeric_limits<double>::quiet_NaN();
    work_->postprocessStage->logCross(out.traceSequence,out.traceEpoch,out.traceFirst,out.traceLane,ccr,out.fused,out.fusedReal);
   }
   if(out.atscPilot&&work_->atscStateReadback){
    work_->atscStateReadback->invalidate(0,work_->atscStateReadback->bytes);
    std::memcpy(out.atscPilot->data(),work_->atscStateReadback->mapped,sizeof(*out.atscPilot));
   }
   if(out.fmHdMetrics&&work_->fmHdScalarsReadback){
    work_->fmHdScalarsReadback->invalidate(0,work_->fmHdScalarsReadback->bytes);
    const auto* w=static_cast<const uint32_t*>(work_->fmHdScalarsReadback->mapped);
    const auto dm=gpu_reference::FmHdReferenceStage::decodeScalars(w,gpu_reference::FmHdReferenceStage::kScalarWords);
    *out.fmHdMetrics={true,dm.applied,dm.detailed,dm.hdPeakSnrValid,dm.activeSubbandMask,
     dm.analogAmVarBefore,dm.analogAmVarAfter,dm.hdPeakSnrDb};
   }
   evidenceHostResultMs_=wall;
   hostTiming_.finish();
   context_.hostTiming=nullptr;
   if(out.clutterGuard)finishClutterGuard(diagnosticResidual,*out.clutterGuard);
   return true;
  } catch(const ClutterRejected& e){return reject(e,"radar");}
    catch(const std::domain_error& e){return reject(e,"radar");}
    catch(...){fail();
    throw;}
 }
};
