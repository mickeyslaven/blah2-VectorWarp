#pragma once
// Private GPU-only captured reference/spectrum stage; no public/wire ABI.
enum class ReferenceMode : uint32_t { capturedArray=1, capturedDedicated=2 };
struct OfdmReferenceConfig {
 bool enabled=false;
 double occupiedBandwidthHz=5500000.0;
 uint32_t blockFftSize=8192u;
 double reciprocalRegularization=0.05;
 bool equalizeReferenceForEca=false;
 double ecaDeconvRegularization=0.10;
 uint32_t minMultipathDelayBins=6u;
 uint32_t maxMultipathDelayBins=64u;
 double maxSpectralBoostDb=1.0;
 double localMedianBandwidthHz=25000.0;
 bool operator==(const OfdmReferenceConfig& o)const{
  return enabled==o.enabled&&occupiedBandwidthHz==o.occupiedBandwidthHz&&
   blockFftSize==o.blockFftSize&&reciprocalRegularization==o.reciprocalRegularization&&
   equalizeReferenceForEca==o.equalizeReferenceForEca&&
   ecaDeconvRegularization==o.ecaDeconvRegularization&&
   minMultipathDelayBins==o.minMultipathDelayBins&&
   maxMultipathDelayBins==o.maxMultipathDelayBins&&
   maxSpectralBoostDb==o.maxSpectralBoostDb&&
   localMedianBandwidthHz==o.localMedianBandwidthHz;
 }
 bool operator!=(const OfdmReferenceConfig& o)const{return !(*this==o);}
};
struct FmHdReferenceConfig {
 bool enabled=false;
 uint32_t blockFftSize=4096u;
 double analogPassbandHz=95000.0;
 double analogStopbandHz=102000.0;
 double softFloorRatio=0.05;
 bool hdEnabled=true;
 double maxHdBoostDb=6.0;
 double hdMinSnrDb=6.0;
 double hdFlatnessMin=0.45;
 double hdLocalMedianBandwidthHz=10000.0;
 double hdPeakRegularization=0.05;
 bool remodulateReferenceForEca=false;
 bool operator==(const FmHdReferenceConfig& o)const{
  return enabled==o.enabled&&blockFftSize==o.blockFftSize&&
   analogPassbandHz==o.analogPassbandHz&&analogStopbandHz==o.analogStopbandHz&&
   softFloorRatio==o.softFloorRatio&&hdEnabled==o.hdEnabled&&
   maxHdBoostDb==o.maxHdBoostDb&&hdMinSnrDb==o.hdMinSnrDb&&
   hdFlatnessMin==o.hdFlatnessMin&&hdLocalMedianBandwidthHz==o.hdLocalMedianBandwidthHz&&
   hdPeakRegularization==o.hdPeakRegularization&&
   remodulateReferenceForEca==o.remodulateReferenceForEca;
 }
 bool operator!=(const FmHdReferenceConfig& o)const{return !(*this==o);}
};
struct ReferenceSpectrumConfig {
 ReferenceMode mode=ReferenceMode::capturedArray;
 std::vector<uint32_t> referenceChannels;
 uint32_t analysisSamples=32768,analysisInterval=10,powerIterations=12;
 double covarianceSmoothing=.8,diagonalLoading=.001;
 double bandwidthHz=2000,centreHz=0;
 uint64_t epoch=0;
 uint32_t pilotAnchor=UINT32_MAX;
 bool atscPilotAided=false;
 bool atscRemodulation=false;
 bool atscRemodClutterUseRaw=false;
 bool atscRemodClutterAuto=false;
 uint32_t atscRemodClutterProbePhaseOffset=0;
 bool atscRemodBlankSyncs=false;
 bool atscRemodWhiten=false;
 double atscRemodWhiteningReg=0.05;
 OfdmReferenceConfig ofdmConditioning{};
 FmHdReferenceConfig fmHdConditioning{};
};
struct ReferenceCheckpoint {
 ReferenceSpectrumConfig config;
 uint32_t samples=0,channels=0;
 double sampleRate=0;
 uint64_t frames=0,updates=0;
 uint32_t weightCount=0;
 std::array<std::complex<double>,8> weights{};
 double coherentFraction=0,coherentGainDb=0,scale=0;
 // Internal live-state evidence only. It is deliberately not part of the
 // durable 256-byte checkpoint; restored workers use matched weights until
 // the next scheduled covariance analysis.
 bool covarianceValid=false;
 std::array<std::complex<double>,64> covariance{};
};
struct ReferenceOutputs {
 ReferenceCheckpoint* checkpoint=nullptr;
 std::complex<double>* spectrum=nullptr;
 size_t spectrumCount=0;
 double* spectrumDb=nullptr;
 size_t spectrumDbCount=0;
 // Optional full FP64 diagnostic reference, copied in fenced chunks.
 std::complex<double>* reference=nullptr;
 size_t referenceCount=0;
};
namespace gpu_reference {
struct AnchorEvidence {
 bool computed=false; uint32_t anchorChannel=UINT32_MAX;
 std::optional<std::complex<double>> pilot,gauge;
};
constexpr uint32_t metaWords=465,pending=64,committed=128,stateWords=52,covariance=192;
constexpr uint32_t error=0,analyzed=1,observations=2,pairs=3,iterations=4,
 referenceSamples=5,scaledSamples=6,chunks=7,foldTerms=8,bins=9,commits=10;
constexpr uint32_t cfgN=16,cfgChannels=17,cfgRefs=18,cfgMode=19,cfgAnalysis=20,
 cfgInterval=21,cfgIterations=22,cfgSpectrum=23,cfgDecimation=24,cfgFolded=25,
 cfgTransform=26,cfgStride=27,cfgObservations=28,cfgChunks=29,cfgSelection=32,
 cfgSmoothing=448,cfgLoading=450;
// Exact same strings are exposed for the existing CPU-only compiler preflight.
#include "GpuPositiveLogShader.h"
const std::string common=std::string("#version 450\n")+float_float::glsl+float_float::logGlsl+R"glsl(
layout(local_size_x=128) in;
layout(binding=0) buffer Metadata { uint m[]; };
layout(binding=1) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=2) buffer Reference { uvec4 ref[]; };
layout(binding=3) buffer Scratch { uvec2 scratch[]; };
layout(binding=4) readonly buffer Phases { uvec4 phases[]; };
layout(binding=5) buffer OutputValues { uvec2 result[]; };
layout(push_constant) uniform P { uint count; uint a; uint b; uint c; int d; } p;
uint indexOf(){return gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;}
vec2 readD(uint at){return ff_from_f64_bits(uvec2(m[at],m[at+1u]));}
void writeD(uint at,vec2 v){uvec2 bits=f64_bits_from_ff(v);m[at]=bits.x;m[at+1u]=bits.y;}
vec4 readZ(uint at){return vec4(readD(at),readD(at+2u));}
void writeZ(uint at,vec4 v){writeD(at,v.xy);writeD(at+2u,v.zw);}
vec4 readRaw(uint idx){uvec4 b=raw[idx];return vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));}
vec4 readRef(uint idx){uvec4 b=ref[idx];return vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));}
void writeRef(uint idx,vec4 v){ref[idx]=uvec4(f64_bits_from_ff(v.xy),f64_bits_from_ff(v.zw));}
vec4 readScratch(uint idx){return vec4(ff_from_f64_bits(scratch[2u*idx]),ff_from_f64_bits(scratch[2u*idx+1u]));}
void writeScratch(uint idx,vec4 v){scratch[2u*idx]=f64_bits_from_ff(v.xy);scratch[2u*idx+1u]=f64_bits_from_ff(v.zw);}
vec4 readPhase(uint idx){uvec4 b=phases[idx];return vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));}
bool finiteD(vec2 x){return ff_finite(x);}
bool finiteZ(vec4 x){return cff_finite(x);}
void reject(uint code){atomicCompSwap(m[0],0u,code);}
vec4 conjZ(vec4 x){return cff_conj(x);}
vec4 multiplyZ(vec4 a,vec4 b){return cff_mul(a,b);}
vec2 normZ(vec4 x){return cff_norm2(x);}
vec2 magnitudeZ(vec4 x){return cff_mag(x);}
)glsl"+finitePositiveLogShader+R"glsl(
vec2 positiveLog10(vec2 x){
 if(!finiteD(x)||!(x.x>0.0)){reject(101u);return vec2(0.0);}
 return finitePositiveLog10(x);
}
void increment64(uint at){uint lo=m[at]+1u;m[at]=lo;if(lo==0u)m[at+1u]=m[at+1u]+1u;}
uint modulo64(uint at,uint divisor){
 uint remainder=0u;
 for(int bit=63;bit>=0;--bit){
  uint nextBit=bit>=32?((m[at+1u]>>uint(bit-32))&1u):((m[at]>>uint(bit))&1u);
  uint gap=divisor-remainder;
  remainder=remainder>=gap?remainder-gap:remainder+remainder;
  if(nextBit!=0u)remainder=remainder==divisor-1u?0u:remainder+1u;
 }
 return remainder;
}
)glsl";
const char* schedule=R"glsl(
void main(){
 if(indexOf()!=0u)return;
 if(m[19]!=1u)return;
 bool run=m[68]!=m[18];
 if(!run){run=modulo64(64u,m[21])==0u;increment64(64u);}
 m[1]=run?1u:0u;
}
)glsl";
const char* covarianceBody=R"glsl(
void main(){
 uint i=indexOf(),count=m[18];if(m[1]==0u||i>=p.count)return;
 if(p.a==0u){
  uint pair=i/p.c,tile=i-pair*p.c,left=pair/count,right=pair-left*count;
  uint first=tile*p.b,limit=first+min(p.b,m[28]-first),observed=limit-first;
  uint samples=m[16],stride=m[27],leftBase=m[32u+left]*samples,rightBase=m[32u+right]*samples;
  vec4 value=cff_zero();
  for(uint k=first;k<limit;++k){uint n=k*stride;
   vec4 a=readRaw(leftBase+n),b=readRaw(rightBase+n);
   if(!finiteZ(a)||!finiteZ(b))reject(102u);
   value=cff_madd(value,a,conjZ(b));
  }
  if(!finiteZ(value))reject(103u);writeScratch(i,value);
  atomicAdd(m[11],1u);if(pair==0u)atomicAdd(m[2],observed);return;
 }
 vec4 value=cff_zero();
 for(uint tile=0u;tile<p.c;++tile)value=cff_add(value,readScratch(i*p.c+tile));
 value=cff_div_real(value,ff_from_u32(m[28]));if(!finiteZ(value))reject(103u);
 if(i==0u)m[464]=1u;writeZ(192u+4u*i,value);atomicAdd(m[3],1u);atomicAdd(m[12],1u);
}
)glsl";
const char* weightsBody=R"glsl(
shared vec4 sw[8],sold[8],snext[8],scand[8];
void normalizeBuf(uint which,uint count){
 vec2 scale=vec2(0.0);for(uint c=0u;c<count;++c){
  vec4 v=which==0u?sw[c]:(which==1u?snext[c]:scand[c]);
  if(!finiteZ(v)){reject(112u);return;}scale=ff_max(scale,ff_max(ff_abs(v.xy),ff_abs(v.zw)));}
 if(scale.x==0.0)return;
 vec2 power=vec2(0.0);for(uint c=0u;c<count;++c){
  vec4 v=cff_div_real(which==0u?sw[c]:(which==1u?snext[c]:scand[c]),scale);
  if(which==0u)sw[c]=v;else if(which==1u)snext[c]=v;else scand[c]=v;
  power=ff_add(power,normZ(v));}
 vec2 lengthValue=ff_sqrt(power);
 if(!finiteD(lengthValue)||!(lengthValue.x>0.0)){reject(112u);return;}
 for(uint c=0u;c<count;++c){
  vec4 v=cff_div_real(which==0u?sw[c]:(which==1u?snext[c]:scand[c]),lengthValue);
  if(which==0u)sw[c]=v;else if(which==1u)snext[c]=v;else scand[c]=v;}
}
vec2 beamPowerBuf(uint which,uint count,vec2 loading){
 vec4 value=cff_zero();
 for(uint left=0u;left<count;++left){vec4 projected=cff_zero();
  for(uint right=0u;right<count;++right){
   vec4 vr=which==0u?sw[right]:(which==1u?snext[right]:scand[right]);
   projected=cff_add(projected,multiplyZ(readZ(192u+4u*(left*count+right)),vr));}
  vec4 vl=which==0u?sw[left]:(which==1u?snext[left]:scand[left]);
  value=cff_add(value,multiplyZ(conjZ(vl),projected));
 }
 return ff_max(vec2(0.0),ff_sub(value.xy,loading));
}
void main(){
 if(indexOf()!=0u||m[1]==0u)return;uint count=m[18];bool retained=m[68]==count;
 vec2 trace=vec2(0.0);for(uint c=0u;c<count;++c)trace=ff_add(trace,readZ(192u+4u*(c*count+c)).xy);
 vec2 loading=ff_div(ff_mul(readD(450u),trace),ff_from_u32(count));
 if(!finiteD(trace)||trace.x<0.0||!finiteD(loading)||loading.x<0.0){reject(113u);return;}
 for(uint c=0u;c<count;++c){uint at=192u+4u*(c*count+c);vec4 value=readZ(at);value.xy=ff_add(value.xy,loading);writeZ(at,value);}
 for(uint c=0u;c<count;++c)sold[c]=readZ(72u+4u*c);
 uint completed=0u;vec2 bestPower=vec2(-1.0,0.0);
 vec2 epsScale=ff_add_f32(vec2(1.0,0.0),1e-12);
 for(uint seed=0u;seed<count;++seed){
  for(uint c=0u;c<count;++c)scand[c]=vec4(c==seed?1.0:0.0,0.0,0.0,0.0);
  for(uint iteration=0u;iteration<m[22];++iteration){
   for(uint left=0u;left<count;++left){vec4 value=cff_zero();
    for(uint right=0u;right<count;++right)value=cff_add(value,multiplyZ(readZ(192u+4u*(left*count+right)),scand[right]));snext[left]=value;}
   normalizeBuf(1u,count);for(uint c=0u;c<count;++c)scand[c]=snext[c];++completed;
  }
  vec2 power=beamPowerBuf(2u,count,loading);
  if(bestPower.x<0.0||ff_gt(power,ff_mul(bestPower,epsScale))){
   bestPower=power;for(uint c=0u;c<count;++c)sw[c]=scand[c];
  }
 }
 vec4 alignment=cff_zero();
 if(retained)for(uint c=0u;c<count;++c)alignment=cff_add(alignment,multiplyZ(conjZ(sold[c]),sw[c]));
 if(ff_le(magnitudeZ(alignment),vec2(1e-12,0.0)))
  for(uint c=0u;c<count;++c)if(ff_gt(magnitudeZ(sw[c]),vec2(1e-12,0.0))){alignment=sw[c];break;}
 vec2 amplitude=magnitudeZ(alignment);
 if(!finiteZ(alignment)||!finiteD(amplitude)){reject(114u);return;}
 if(amplitude.x>0.0){vec4 phase=cff_div_real(conjZ(alignment),amplitude);for(uint c=0u;c<count;++c)sw[c]=multiplyZ(sw[c],phase);}
 if(retained){
  vec2 smoothing=readD(448u),oneMinus=ff_sub(vec2(1.0,0.0),smoothing);
  for(uint c=0u;c<count;++c)snext[c]=cff_add(cff_mul_real(sold[c],smoothing),cff_mul_real(sw[c],oneMinus));normalizeBuf(1u,count);
  if(ff_ge(beamPowerBuf(1u,count,loading),ff_mul_f32(beamPowerBuf(0u,count,loading),0.5)))
   for(uint c=0u;c<count;++c)sw[c]=snext[c];
 }
 vec4 eigenvalue=cff_zero();
 for(uint left=0u;left<count;++left){vec4 projected=cff_zero();for(uint right=0u;right<count;++right)projected=cff_add(projected,multiplyZ(readZ(192u+4u*(left*count+right)),sw[right]));eigenvalue=cff_add(eigenvalue,multiplyZ(conjZ(sw[left]),projected));}
 if(!finiteZ(eigenvalue)){reject(114u);return;}
 vec2 principal=ff_max(vec2(0.0),ff_sub(eigenvalue.xy,loading));
 vec2 fraction=ff_div(principal,ff_max(trace,vec2(1e-30,0.0)));
 vec2 ratio=ff_div(principal,ff_max(ff_div(trace,ff_from_u32(count)),vec2(1e-30,0.0)));
 vec2 gain=ff_le(ratio,vec2(1e-12,0.0))?vec2(-120.0,0.0):ff_mul_f32(positiveLog10(ratio),10.0);
 if(!finiteD(fraction)||!finiteD(gain))reject(104u);
 for(uint c=0u;c<count;++c){if(!finiteZ(sw[c]))reject(105u);writeZ(72u+4u*c,sw[c]);}
 writeD(104u,fraction);writeD(106u,gain);m[68]=count;increment64(66u);m[4]=completed;
}
)glsl";
const char* combineBody=R"glsl(
shared vec2 sampleInputPower[128*8];
shared vec2 sampleOutputPower[128];
shared vec4 shWeightConj[8];
shared uint shChannelBase[8];
void main(){
 uint n=indexOf(),lane=gl_LocalInvocationID.x,count=m[18],samples=m[16];
 if(m[19]==2u){
  if(n>=samples)return;
  uvec4 b=raw[m[32]*samples+n];
  if(!f64_bits_finite(b.xy)||!f64_bits_finite(b.zw))reject(107u);
  ref[n]=b;
  if((lane&127u)==0u)atomicAdd(m[5],min(128u,samples-n));
  return;
 }
 if(lane<count){
  shWeightConj[lane]=conjZ(readZ(72u+4u*lane));
  shChannelBase[lane]=m[32u+lane]*samples;
 }
 barrier();
 if(n<samples){
  vec4 value=cff_zero();
  vec2 invCount=ff_rcp(ff_from_u32(count));
  for(uint c=0u;c<count;++c){
   vec4 x=readRaw(shChannelBase[c]+n);if(!finiteZ(x))reject(106u);
   value=cff_madd(value,shWeightConj[c],x);
   sampleInputPower[c*128u+lane]=ff_mul(normZ(x),invCount);
  }
  if(!finiteZ(value))reject(107u);writeRef(n,value);sampleOutputPower[lane]=normZ(value);
 }
 barrier();
 if((lane&31u)!=0u||n>=samples)return;
 uint amount=min(32u,samples-n),chunk=n/32u;
 vec2 inputPower=vec2(0.0),outputPower=vec2(0.0);
 for(uint j=0u;j<amount;++j){
  for(uint c=0u;c<count;++c)inputPower=ff_add_sloppy(inputPower,sampleInputPower[c*128u+lane+j]);
  outputPower=ff_add_sloppy(outputPower,sampleOutputPower[lane+j]);
 }
 writeScratch(chunk,vec4(inputPower,outputPower));
 if(lane==0u){uint wgSamples=min(128u,samples-n);atomicAdd(m[7],(wgSamples+31u)/32u);atomicAdd(m[5],wgSamples);}
}
)glsl";
const char* scaleBody=R"glsl(
shared vec2 scaleIn[128];
shared vec2 scaleOut[128];
void main(){
 if(gl_WorkGroupID.x!=0u||gl_WorkGroupID.y!=0u||gl_WorkGroupID.z!=0u||m[19]!=1u)return;
 uint lane=gl_LocalInvocationID.x;
 vec2 localIn=vec2(0.0),localOut=vec2(0.0);
 for(uint idx=lane;idx<m[29];idx+=128u){
  vec4 v=readScratch(idx);
  localIn=ff_add(localIn,v.xy);
  localOut=ff_add(localOut,v.zw);
 }
 scaleIn[lane]=localIn;scaleOut[lane]=localOut;barrier();
 for(uint w=64u;w>0u;w>>=1u){
  if(lane<w){scaleIn[lane]=ff_add(scaleIn[lane],scaleIn[lane+w]);scaleOut[lane]=ff_add(scaleOut[lane],scaleOut[lane+w]);}
  barrier();
 }
 vec2 inputPower=scaleIn[0],outputPower=scaleOut[0];
 if(!finiteD(inputPower)||inputPower.x<0.0||!finiteD(outputPower)||outputPower.x<0.0){if(lane==0u)reject(108u);return;}
 if(lane==0u)m[114]=0u;
 if(inputPower.x>0.0&&ff_lt(outputPower,ff_mul_f32(inputPower,0.25))){
  uint strongest=0u;vec2 strongestPower=vec2(-1.0,0.0);
  uint samples=m[16],refs=m[18];
  for(uint c=0u;c<refs;++c){
   uint base=m[32u+c]*samples;vec2 lp=vec2(0.0);
   for(uint n=lane;n<samples;n+=128u)lp=ff_add(lp,normZ(readRaw(base+n)));
   barrier();scaleIn[lane]=lp;memoryBarrierShared();barrier();
   for(uint w=64u;w>0u;w>>=1u){if(lane<w)scaleIn[lane]=ff_add(scaleIn[lane],scaleIn[lane+w]);memoryBarrierShared();barrier();}
   vec2 power=scaleIn[0];
   if(!finiteD(power)){if(lane==0u)reject(108u);return;}
   if(ff_gt(power,strongestPower)){strongest=c;strongestPower=power;}
  }
  if(lane==0u){
   for(uint c=0u;c<refs;++c)writeZ(72u+4u*c,vec4(c==strongest?1.0:0.0,0.0,0.0,0.0));
   m[114]=strongest+1u;writeD(104u,vec2(0.0));writeD(106u,vec2(0.0));m[64]=0u;m[65]=0u;
  }
 }else if(lane==0u&&inputPower.x==0.0){writeD(104u,vec2(0.0));writeD(106u,vec2(0.0));m[64]=0u;m[65]=0u;}
 if(lane==0u){writeD(108u,vec2(1.0,0.0));writeD(110u,inputPower);writeD(112u,outputPower);}
}
)glsl";
const char* normalizeBody=R"glsl(
void main(){uint i=indexOf(),samples=m[16];if(i>=samples||m[19]!=1u)return;
 if(m[114]!=0u){
  uvec4 b=raw[m[32u+m[114]-1u]*samples+i];
  if(!f64_bits_finite(b.xy)||!f64_bits_finite(b.zw))reject(109u);
  ref[i]=b;
 }
 if((i&127u)==0u)atomicAdd(m[6],min(128u,samples-i));}
)glsl";
const char* spectrumBody=R"glsl(
shared vec4 spectrumTile[128];
void main(){
 if(m[25]!=0u&&m[23]==1u){
  uint lane=gl_LocalInvocationID.x,group=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
  uint groups=1u+(p.count-1u)/128u;if(group>=groups)return;
  uint at=group*128u+lane;vec4 value=cff_zero();
  if(at<p.count)value=p.a==0u?multiplyZ(readRef(at),readPhase(at)):readScratch(p.b+at);
  spectrumTile[lane]=value;barrier();
  for(uint width=64u;width!=0u;width/=2u){
   if(lane<width){spectrumTile[lane]=cff_add(spectrumTile[lane],spectrumTile[lane+width]);}
   barrier();
  }
  if(lane==0u){
   value=spectrumTile[0];if(groups==1u)value=multiplyZ(value,readPhase(m[24]));
   if(!finiteZ(value))reject(110u);writeScratch(p.c+group,value);
   if(p.a==0u)atomicAdd(m[8],min(128u,p.count-group*128u));
  }
  return;
 }
 uint i=indexOf();if(i>=m[26])return;
 vec4 value=cff_zero();
 if(m[25]!=0u){for(uint block=0u;block<m[24];++block)value=cff_add(value,multiplyZ(readRef(block*m[23]+i),readPhase(block)));value=multiplyZ(value,readPhase(m[24]+i));}
 else value=readRef(i);
 if(!finiteZ(value))reject(110u);
 if(m[26]>1u)scratch[i]=uvec2(floatBitsToUint(value.x),floatBitsToUint(value.z));
 else writeScratch(i,value);
 if((i&127u)==0u)atomicAdd(m[8],min(128u,m[26]-i)*(m[25]!=0u?m[24]:1u));
}
)glsl";
const char* readoutBody=R"glsl(
void main(){uint i=indexOf();if(i>=m[23])return;
 uint shift=(m[16]+1u)/2u;
 uint at=m[25]!=0u?(shift/m[24]+i)%m[23]:(i*m[24]+shift)%m[16];
 vec4 rawVal=m[26]>1u?cff_from_vec2(vec2(uintBitsToFloat(scratch[at].x),uintBitsToFloat(scratch[at].y))):readScratch(at);
 vec4 value=cff_div_real(rawVal,ff_from_u32(m[16]));vec2 amplitude=magnitudeZ(value);
 vec2 level=ff_le(amplitude,vec2(1e-15,0.0))?vec2(-300.0,0.0):ff_mul_f32(positiveLog10(amplitude),20.0);
 if(!finiteZ(value)||!finiteD(amplitude)||!finiteD(level))reject(111u);
 result[2u*i]=f64_bits_from_ff(value.xy);result[2u*i+1u]=f64_bits_from_ff(value.zw);
 result[2u*m[23]+i]=f64_bits_from_ff(level);
 if((i&127u)==0u)atomicAdd(m[9],min(128u,m[23]-i));}
)glsl";
const char* commitBody=R"glsl(
void main(){uint i=indexOf();if(m[0]!=0u)return;if(i<52u)m[128u+i]=m[64u+i];if(i==0u)m[10]=1u;}
)glsl";
// Parallel float-float anchor pilot reduction:
// p.b==0: single-WG parallel tree reduction (direct test compatibility).
// p.b==1: multi-WG pass 0 across p.c workgroups -> partials in scratch[4*wg+0..3].
// p.b==2: single-WG pass 1 reducing p.c partials -> m[452..463].
const char* anchorPilotBody=R"glsl(
shared vec2 ap0[128], ap1[128], ap2[128], ap3[128];
shared uint invalid;
void finalizeAnchorPilot(vec2 a0, vec2 a1, vec2 a2, vec2 a3, uint bad) {
 m[452]=0x504c5431u; m[453]=0u; m[454]=p.a; m[455]=m[16];
 writeZ(456u,cff_zero()); writeZ(460u,cff_zero());
 vec2 n=ff_mul(ff_sqrt(a2),ff_sqrt(a3));
 if(bad==0u && ff_gt(n,vec2(1e-30,0.0)) && finiteD(n)) {
   vec4 pilot=cff_div_real(vec4(a0,a1),n);
   vec2 power=normZ(pilot);
   if(finiteZ(pilot) && power.x>0.0 && ff_le(power,ff_add_f32(vec2(1.0,0.0),1e-9))) {m[453]|=1u;writeZ(456u,pilot);}
 }
 if(m[68]!=0u) {
   vec4 anchor=readZ(72u); vec2 magnitude=magnitudeZ(anchor);
   if(finiteZ(anchor)&&finiteD(magnitude)&&ff_gt(magnitude,vec2(1e-12,0.0))) {
     m[453]|=2u; writeZ(460u,cff_div_real(anchor,magnitude));
   }
 }
}
void main(){
 uint lane=gl_LocalInvocationID.x;
 if(lane==0u) invalid=0u;
 barrier();
 vec2 s0=vec2(0.0),s1=vec2(0.0),s2=vec2(0.0),s3=vec2(0.0);
 if(p.b==2u){
   for(uint g=lane;g<p.c;g+=128u){
     s0=ff_add(s0,ff_from_f64_bits(scratch[4u*g+0u]));
     s1=ff_add(s1,ff_from_f64_bits(scratch[4u*g+1u]));
     s2=ff_add(s2,ff_from_f64_bits(scratch[4u*g+2u]));
     s3=ff_add(s3,ff_from_f64_bits(scratch[4u*g+3u]));
   }
 }else{
   uint wg=p.b==1u?(gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x):0u;
   uint groups=p.b==1u?p.c:1u;
   if(wg>=groups)return;
   uint stride=groups*128u;
   uint limit=m[16], baseA=p.a*limit;
   uint localBad=0u;
   vec4 sc=vec4(0.0);
   for(uint at=wg*128u+lane;at<limit;at+=stride){
     vec4 r=readRef(at), a=readRaw(baseA+at);
     if(!finiteZ(r)||!finiteZ(a)) localBad=1u;
     sc=cff_madd(sc,a,conjZ(r));
     s2=ff_add_sloppy(s2,normZ(r)); s3=ff_add_sloppy(s3,normZ(a));
   }
   s0=sc.xy; s1=sc.zw;
   if(localBad!=0u) atomicOr(invalid,1u);
 }
 ap0[lane]=s0; ap1[lane]=s1; ap2[lane]=s2; ap3[lane]=s3;
 barrier();
 for(uint w=64u;w>0u;w>>=1u){
   if(lane<w){
     ap0[lane]=ff_add_sloppy(ap0[lane],ap0[lane+w]);
     ap1[lane]=ff_add_sloppy(ap1[lane],ap1[lane+w]);
     ap2[lane]=ff_add_sloppy(ap2[lane],ap2[lane+w]);
     ap3[lane]=ff_add_sloppy(ap3[lane],ap3[lane+w]);
   }
   barrier();
 }
 if(lane!=0u)return;
 if(p.b==1u){
   uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
   scratch[4u*wg+0u]=f64_bits_from_ff(ap0[0]);
   scratch[4u*wg+1u]=f64_bits_from_ff(ap1[0]);
   scratch[4u*wg+2u]=f64_bits_from_ff(ap2[0]);
   scratch[4u*wg+3u]=f64_bits_from_ff(ap3[0]);
   if(invalid!=0u) atomicOr(m[453],4u);
   return;
 }
 uint bad=p.b==2u?((m[453]&4u)!=0u?1u:0u):invalid;
 finalizeAnchorPilot(ap0[0],ap1[0],ap2[0],ap3[0],bad);
}
)glsl";
inline std::vector<std::pair<std::string,std::string>> shaderSources(){
 const std::pair<const char*,const char*> bodies[]={{"schedule",schedule},{"covariance",covarianceBody},{"weights",weightsBody},{"combine",combineBody},{"scale",scaleBody},{"normalize",normalizeBody},{"spectrum",spectrumBody},{"readout",readoutBody},{"commit",commitBody}};
 std::vector<std::pair<std::string,std::string>> result;
 for(const auto& b:bodies)result.emplace_back(b.first,std::string(common)+b.second);
 return result;
}
inline bool sameConfig(const ReferenceSpectrumConfig& a,const ReferenceSpectrumConfig& b){
 return a.mode==b.mode&&a.atscPilotAided==b.atscPilotAided&&a.atscRemodulation==b.atscRemodulation&&a.atscRemodClutterUseRaw==b.atscRemodClutterUseRaw&&a.atscRemodClutterAuto==b.atscRemodClutterAuto&&a.atscRemodClutterProbePhaseOffset==b.atscRemodClutterProbePhaseOffset&&a.atscRemodBlankSyncs==b.atscRemodBlankSyncs&&a.atscRemodWhiten==b.atscRemodWhiten&&a.atscRemodWhiteningReg==b.atscRemodWhiteningReg&&a.ofdmConditioning==b.ofdmConditioning&&a.fmHdConditioning==b.fmHdConditioning&&a.referenceChannels==b.referenceChannels&&a.analysisSamples==b.analysisSamples&&
 a.analysisInterval==b.analysisInterval&&a.powerIterations==b.powerIterations&&a.covarianceSmoothing==b.covarianceSmoothing&&
 a.diagonalLoading==b.diagonalLoading&&a.bandwidthHz==b.bandwidthHz&&a.centreHz==b.centreHz&&a.epoch==b.epoch;
}
struct Shape {uint32_t decimation,bins,transform,stride,observations,chunks;
bool folded;};
struct SpectrumReductionLayout {uint32_t partials,passes,split,firstOffset,values;};
inline SpectrumReductionLayout spectrumReductionLayout(uint32_t samples,uint64_t workspaceBytes){
 if(!samples||samples>UINT32_MAX-127u)throw std::invalid_argument("Invalid spectrum reduction geometry");
 const uint32_t partials=1+(samples-1)/128,second=partials>1?1+(partials-1)/128:0;
 uint32_t passes=1;for(uint32_t n=partials;n>1;n=1+(n-1)/128)++passes;
 const uint32_t split=passes%2?partials:second,values=partials+second;
 if(uint64_t(values)*16>workspaceBytes)throw std::invalid_argument("Spectrum reduction borrowed workspace unavailable");
 return {partials,passes,split,passes%2?0u:split,values};
}
// Shared by production and physical qualification: the final pass always
// lands at scratch[0], the unchanged FFT/readout contract. Allocation-free.
inline void appendSpectrum(VkCommandBuffer command,Kernel& kernel,const Shape& shape,uint64_t workspaceBytes){
 if(!shape.folded||shape.bins!=1){kernel.append(command,{shape.transform,0,0,0,0});barrier(command);return;}
 const auto layout=spectrumReductionLayout(shape.decimation,workspaceBytes);
 uint32_t count=shape.decimation,source=0,destination=layout.firstOffset;
 for(uint32_t pass=0;pass<layout.passes;++pass){
  kernel.append(command,{count,pass==0?0u:1u,source,destination,0});barrier(command);
  count=1+(count-1)/128;source=destination;destination=destination==0?layout.split:0;
 }
}
// Counts only: no host covariance arithmetic. No buffer allocation grows.
struct CovarianceLayout {uint32_t tileObservations,tiles,partials;
uint64_t bytes;};
inline CovarianceLayout covarianceLayout(uint32_t observations,uint32_t refs,uint64_t workspaceBytes){
 if(!observations||!refs||refs>8)throw std::invalid_argument("Invalid covariance partial geometry");
 const uint64_t pairs=uint64_t(refs)*refs,availableTiles=workspaceBytes/16/pairs;
 if(!availableTiles)throw std::invalid_argument("Covariance borrowed workspace unavailable");
 const uint64_t tileObservations=std::max<uint64_t>(128,1+(uint64_t(observations)-1)/availableTiles);
 const uint64_t tiles=1+(uint64_t(observations)-1)/tileObservations,partials=tiles*pairs;
 if(tileObservations>UINT32_MAX||tiles>UINT32_MAX||partials>UINT32_MAX||partials>workspaceBytes/16)
  throw std::invalid_argument("Covariance partial geometry overflow");
 return {uint32_t(tileObservations),uint32_t(tiles),uint32_t(partials),partials*16};
}

inline Shape validate(const ReferenceSpectrumConfig& c,uint32_t n,uint32_t channels,double sampleRate,uint64_t workBytes=uint64_t(gpu_native::tileBlocks)*gpu_native::fft*16){
 if(c.mode!=ReferenceMode::capturedArray&&c.mode!=ReferenceMode::capturedDedicated)throw std::invalid_argument("Unsupported captured reference mode");
 const size_t count=c.referenceChannels.size();
 if((c.mode==ReferenceMode::capturedArray&&(count<2||count>8))||(c.mode==ReferenceMode::capturedDedicated&&count!=1)||
 c.analysisSamples<64||!c.analysisInterval||!c.powerIterations||!std::isfinite(c.covarianceSmoothing)||
 c.covarianceSmoothing<0||c.covarianceSmoothing>=1||!std::isfinite(c.diagonalLoading)||c.diagonalLoading<0||
 !std::isfinite(c.bandwidthHz)||!(c.bandwidthHz>0)||!std::isfinite(c.centreHz)||!n||!(sampleRate>0)||!std::isfinite(sampleRate))
  throw std::invalid_argument("Invalid GPU reference/spectrum configuration");
 for(size_t i=0;i<count;++i){if(c.referenceChannels[i]>=channels)throw std::invalid_argument("Reference channel absent from canonical frame");
  for(size_t j=0;j<i;++j)if(c.referenceChannels[i]==c.referenceChannels[j])throw std::invalid_argument("Duplicate reference channel");}
 const double resolution=sampleRate/n;
 if(!std::isfinite(resolution)||!(resolution>0))throw std::invalid_argument("Invalid spectrum resolution");
 Shape s{};
 s.decimation=uint32_t(std::min<double>(n,std::max(1.0,std::ceil(c.bandwidthHz/resolution))));
 s.bins=1+(n-1)/s.decimation;
 s.folded=s.decimation>=8&&n%s.decimation==0;
 s.transform=s.folded?s.bins:n;
 s.stride=std::max(1u,n/c.analysisSamples);
 s.observations=1+(n-1)/s.stride;
 s.chunks=1+(n-1)/32;
 if(uint64_t(s.chunks)*16>workBytes||uint64_t(s.transform)*16>workBytes)
  throw std::invalid_argument("GPU reference/spectrum borrowed workspace capacity unsupported");
 return s;
}
struct SubmitTiming {
 uint64_t submitNs = 0u;
 uint64_t waitNs = 0u;
 uint64_t completeResetNs = 0u;
};
template<class Completed> inline void submitAndWait(Context& context,const VkCommandBuffer* commands,uint32_t count,const char* phase,Completed&& completed,SubmitTiming* timing=nullptr){
 ensureContextNotTimedOut(context,phase);
 VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
 submit.commandBufferCount=count;submit.pCommandBuffers=commands;
 const uint64_t tSub0=timing?::blah2::vw_trace::nowNs():0u;
 check(gpu_host::call(context.hostTiming,"vkQueueSubmit",0,[&]{return vkQueueSubmit(context.queue,1,&submit,context.fence);}),phase);
 const uint64_t tWait0=timing?::blah2::vw_trace::nowNs():0u;
 checkFenceWait(context, context.fence, gpu_host::call(context.hostTiming,"vkWaitForFences",0,[&]{return waitFenceBounded(context, context.fence, phase);}),phase);
 const uint64_t tComp0=timing?::blah2::vw_trace::nowNs():0u;
 // Stage leases retire only while this completed submission fence is signaled.
 // Always return the fence to the ordinary reusable state, including when a
 // completion invariant rejects the transaction.
 std::exception_ptr completionError;
 try{completed();}catch(...){completionError=std::current_exception();}
 check(gpu_host::call(context.hostTiming,"vkResetFences",0,[&]{return vkResetFences(context.device,1,&context.fence);}),phase);
 if(timing){
  const uint64_t tEnd=::blah2::vw_trace::nowNs();
  timing->submitNs=(tWait0>=tSub0)?(tWait0-tSub0):0u;
  timing->waitNs=(tComp0>=tWait0)?(tComp0-tWait0):0u;
  timing->completeResetNs=(tEnd>=tComp0)?(tEnd-tComp0):0u;
 }
 if(completionError)std::rethrow_exception(completionError);
}
template<class Completed> inline void submitAndWait(Context& context,VkCommandBuffer command,const char* phase,Completed&& completed){
 submitAndWait(context,&command,1u,phase,std::forward<Completed>(completed));
}
inline void submitAndWait(Context& context,VkCommandBuffer command,const char* phase){
 submitAndWait(context,&command,1u,phase,[]{});
}
struct CommandOwner {
 Context& context;
 VkCommandBuffer command=VK_NULL_HANDLE;
 explicit CommandOwner(Context& c):context(c){}
 ~CommandOwner(){context.quarantine.retireCommandBuffer(context.device,context.pool,command);}
 void allocate(){VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
 a.commandPool=context.pool;
 a.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;
 a.commandBufferCount=1;
 check(vkAllocateCommandBuffers(context.device,&a,&command),"reference auxiliary command");}
};
#include "GpuAtscPilot.private.h"
#include "GpuAtscRemod.private.h"
#include "GpuOfdmReference.private.h"
#include "GpuFmHdReference.private.h"
class Stage {
 std::array<uint32_t,16> evidenceStatus_{};
 Context& context_;
 const ReferenceSpectrumConfig config_;
 const uint32_t samples_,channels_;
 const double sampleRate_;
 const Shape shape_;
 const bool productsOnly_;
 Buffer& reference_;
 Buffer& work_;
 Buffer* canonical_=nullptr;
 bool dedicatedZeroCopy_=false;
 const CovarianceLayout covariance_;
 std::unique_ptr<Buffer> metadata_,metadataHost_,phases_,output_,outputHost_;
 std::unique_ptr<NativePlan> spectrumPlan_;
 std::vector<std::unique_ptr<Kernel>> kernels_;
 std::unique_ptr<AtscPilotStage> atsc_;
 std::unique_ptr<AtscRemodStage> atscRemod_;
 std::unique_ptr<OfdmReferenceStage> ofdm_;
 std::unique_ptr<FmHdReferenceStage> fmHd_;
 std::unique_ptr<Kernel> anchorPilot_;
 std::unique_ptr<gpu_native::Timestamps> timestamps_;
 CommandOwner commitCommand_; // Freed before kernels/borrowed storage.
 std::vector<double> frequencies_;
 bool covarianceValid_=false;
 std::array<std::complex<double>,64> covarianceCache_{};
 static void putD(uint32_t* words,uint32_t at,double value){std::memcpy(words+at,&value,8);}
 static double getD(const uint32_t* words,uint32_t at){double value;
 std::memcpy(&value,words+at,8);
 return value;}
 static uint64_t get64(const uint32_t* words,uint32_t at){return uint64_t(words[at])|(uint64_t(words[at+1])<<32);}
 ReferenceCheckpoint decode(uint32_t at){
  metadataHost_->invalidate(0,metadataHost_->bytes);
  const auto* m=static_cast<const uint32_t*>(metadataHost_->mapped);
  ReferenceCheckpoint cp;
  cp.config=config_;
  cp.samples=samples_;
  cp.channels=channels_;
  cp.sampleRate=sampleRate_;
  cp.frames=get64(m,at);
  cp.updates=get64(m,at+2);
  cp.weightCount=m[at+4];
  for(uint32_t c=0;c<8;++c)std::memcpy(static_cast<void*>(&cp.weights[c]),m+at+8+4*c,16);
  cp.coherentFraction=getD(m,at+40);
  cp.coherentGainDb=getD(m,at+42);
  cp.scale=getD(m,at+44);
  cp.covarianceValid=covarianceValid_;
  cp.covariance=covarianceCache_;
  return cp;
 }
 public:
  static std::vector<PrecompileSpec> precompileSpecs(const ReferenceSpectrumConfig& c,bool dedicatedZeroCopy,bool productsOnly){
   std::vector<PrecompileSpec> out;
   const bool arrayMode=c.mode==ReferenceMode::capturedArray;
   const auto sources=shaderSources();
   for(size_t idx=0;idx<sources.size();++idx){
    const bool need=((idx==3u&&!dedicatedZeroCopy)||idx==8u)||(arrayMode&&(idx<=2u||idx==4u||idx==5u))||(!productsOnly&&(idx==6u||idx==7u));
    if(need)out.push_back(PrecompileSpec{sources[idx].second,6u,sizeof(Push)});
   }
   if(c.pilotAnchor!=UINT32_MAX)out.push_back(PrecompileSpec{std::string(common)+anchorPilotBody,6u,sizeof(Push)});
   return out;
  }
  const auto& evidenceStatus()const{return evidenceStatus_;}
 const gpu_native::Timestamps& evidenceTimes()const{return *timestamps_;}
 Stage(Context& context,const ReferenceSpectrumConfig& c,uint32_t n,uint32_t channels,double sampleRate,Buffer& reference,Buffer& work,bool productsOnly=false)
  :context_(context),config_(c),samples_(n),channels_(channels),sampleRate_(sampleRate),shape_(validate(c,n,channels,sampleRate,work.bytes)),productsOnly_(productsOnly),reference_(reference),work_(work),covariance_(covarianceLayout(shape_.observations,uint32_t(c.referenceChannels.size()),work.bytes)),commitCommand_(context){
  if(reference.bytes<uint64_t(n)*16||work.bytes<std::max(uint64_t(shape_.chunks)*16,uint64_t(shape_.transform)*16)||
   context.candidate.properties.limits.maxPerStageDescriptorStorageBuffers<6||context.candidate.properties.limits.maxDescriptorSetStorageBuffers<6)
   throw std::runtime_error("Reference/spectrum storage unsupported");
  if(!productsOnly&&shape_.folded&&shape_.bins==1)spectrumReductionLayout(shape_.decimation,work.bytes);
  constexpr auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto preferred=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  metadata_=std::make_unique<Buffer>(context,metaWords*4,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  metadataHost_=std::make_unique<Buffer>(context,metaWords*4,host,preferred);
  std::unique_ptr<Buffer> phasesStage;
  if(!productsOnly){
   const uint64_t phaseCount=shape_.folded?uint64_t(shape_.decimation)+shape_.bins:1;
   if(phaseCount*16>context.candidate.properties.limits.maxStorageBufferRange)throw std::runtime_error("Spectrum phase storage unsupported");
   phases_=std::make_unique<Buffer>(context,phaseCount*16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   phasesStage=std::make_unique<Buffer>(context,phaseCount*16,host,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   const uint64_t outBytes=std::max(uint64_t(shape_.bins)*24,uint64_t(512));
   output_=std::make_unique<Buffer>(context,outBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   outputHost_=std::make_unique<Buffer>(context,outBytes,host,preferred);
   if(shape_.transform>1)spectrumPlan_=std::make_unique<NativePlan>(context,work_,shape_.transform,1,false,false);
  }
  std::array<uint32_t,metaWords> words{};
  words[cfgN]=n;
  words[cfgChannels]=channels;
  words[cfgRefs]=uint32_t(c.referenceChannels.size());
  words[cfgMode]=uint32_t(c.mode);
  words[cfgAnalysis]=c.analysisSamples;
  words[cfgInterval]=c.analysisInterval;
  words[cfgIterations]=c.powerIterations;
  words[cfgSpectrum]=shape_.bins;
  words[cfgDecimation]=shape_.decimation;
  words[cfgFolded]=shape_.folded?1:0;
  words[cfgTransform]=shape_.transform;
  words[cfgStride]=shape_.stride;
  words[cfgObservations]=shape_.observations;
  words[cfgChunks]=shape_.chunks;
  std::copy(c.referenceChannels.begin(),c.referenceChannels.end(),words.begin()+cfgSelection);
  putD(words.data(),cfgSmoothing,c.covarianceSmoothing);
  putD(words.data(),cfgLoading,c.diagonalLoading);
  std::memcpy(metadataHost_->mapped,words.data(),sizeof(words));
  metadataHost_->flush(0,metadataHost_->bytes);
  if(!productsOnly){
   auto* phases=static_cast<std::complex<double>*>(phasesStage->mapped);
   if(shape_.folded){const uint32_t remainder=((n+1)/2)%shape_.decimation;
   const double phase=-2.0*std::acos(-1.0)*remainder;
    for(uint32_t block=0;block<shape_.decimation;++block)phases[block]=std::polar(1.0,phase*block/shape_.decimation);
    for(uint32_t bin=0;bin<shape_.bins;++bin)phases[shape_.decimation+bin]=std::polar(1.0,phase*bin/n);
   }else phases[0]={1,0};
   phasesStage->flush(0,phasesStage->bytes);
   frequencies_.reserve(shape_.bins);
   for(uint32_t i=0;i<n;i+=shape_.decimation)frequencies_.push_back(((double(i)-n/2)*(sampleRate/n)+c.centreHz)/1000);
  }
  {
   CommandOwner init(context);init.allocate();
   VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(init.command,&begin),"reference initialization");
   vkCmdUpdateBuffer(init.command,metadata_->handle,0,sizeof(words),words.data());
   if(phasesStage){
    VkBufferCopy cp{0,0,phases_->bytes};
    vkCmdCopyBuffer(init.command,phasesStage->handle,phases_->handle,1,&cp);
   }
   barrier(init.command);
   check(vkEndCommandBuffer(init.command),"reference initialization");
   submitAndWait(context,init.command,"reference initialization");
  }
  timestamps_=std::make_unique<gpu_native::Timestamps>(context);
 }
 void bind(Buffer& canonical,std::shared_ptr<Buffer> sharedAtscResult={},
           std::shared_ptr<AtscRemodStage::SharedScratch> sharedRemodScratch={}){
  if(!kernels_.empty())throw std::logic_error("Reference stage already bound");
  canonical_=&canonical;
  dedicatedZeroCopy_=productsOnly_&&config_.mode==ReferenceMode::capturedDedicated&&
    config_.referenceChannels.front()==0u;
  // The common six-binding shader declaration is also used for the ordinary
  // spectrum kernels. The final-product route never dispatches those kernels.
  std::vector<Buffer*> bindings{metadata_.get(),&canonical,&reference_,&work_,
    phases_?phases_.get():metadata_.get(),output_?output_.get():metadata_.get()};
  if(productsOnly_)for(const auto* binding:{metadata_.get(),&canonical,&reference_,&work_})binding->requireDeviceLocal("canonical source reference");
  const bool arrayMode=config_.mode==ReferenceMode::capturedArray;
  const auto sources=shaderSources();
  std::vector<KernelSpec> specs;
  specs.reserve(sources.size());
  for(size_t idx=0;idx<sources.size();++idx){
   const bool need=((idx==3u&&!dedicatedZeroCopy_)||idx==8u)||(arrayMode&&(idx<=2u||idx==4u||idx==5u))||(!productsOnly_&&(idx==6u||idx==7u));
   specs.push_back(KernelSpec{need?sources[idx].second.c_str():nullptr,need?bindings:std::vector<Buffer*>{}});
  }
  kernels_=createKernelsParallel(context_,specs);
  if(config_.atscRemodulation){
   if(config_.mode!=ReferenceMode::capturedDedicated||
      (config_.pilotAnchor!=UINT32_MAX&&config_.pilotAnchor!=config_.referenceChannels.front())||
      sampleRate_!=std::floor(sampleRate_)||
      sampleRate_<6000000.0||sampleRate_>UINT32_MAX)
    throw std::invalid_argument("ATSC full remodulation requires a bound dedicated source at >= 6.0 MHz");
   ::blah2::conditioning::AtscFullRemodulator::Config remodCfg{};
   remodCfg.sampleRateHz=uint32_t(sampleRate_);
   remodCfg.blankSyncsInAmbiguityOutput=config_.atscRemodBlankSyncs;
   remodCfg.whitenAmbiguityOutput=config_.atscRemodWhiten;
   remodCfg.ambiguityWhiteningReg=config_.atscRemodWhiteningReg;
   const uint32_t refChanOff=config_.referenceChannels.front()*samples_;
   if(dedicatedZeroCopy_){
    // Read raw channel 0 straight from canonical; write pilot-free ambiguity output into borrowed reference_,
    // and clean pilot-bearing clutter output into atscRemod_'s shared/owned device-local buffer!
    atscRemod_=std::make_unique<AtscRemodStage>(context_,*canonical_,samples_,remodCfg,0u,std::shared_ptr<Buffer>{},nullptr,&reference_,std::move(sharedRemodScratch));
   }else{
    atscRemod_=std::make_unique<AtscRemodStage>(context_,*canonical_,samples_,remodCfg,refChanOff,std::move(sharedAtscResult),&reference_,nullptr,std::move(sharedRemodScratch));
   }
  }else if(config_.atscPilotAided){
   if(config_.mode!=ReferenceMode::capturedDedicated||
      (config_.pilotAnchor!=UINT32_MAX&&config_.pilotAnchor!=config_.referenceChannels.front())||
      sampleRate_!=std::floor(sampleRate_)||
      sampleRate_>UINT32_MAX)throw std::invalid_argument("ATSC pilot projection requires a bound dedicated source");
   if(dedicatedZeroCopy_){
    // Read unprojected channel 0 straight from canonical and emit directly into
    // borrowed reference_ (avoiding both combineBody copy and separate 49 MB atscResult_).
    atsc_=std::make_unique<AtscPilotStage>(context_,*canonical_,*metadata_,samples_,uint32_t(sampleRate_),std::shared_ptr<Buffer>{},&reference_);
   }else{
    atsc_=std::make_unique<AtscPilotStage>(context_,reference_,*metadata_,samples_,uint32_t(sampleRate_),std::move(sharedAtscResult));
   }
  }else if(config_.ofdmConditioning.enabled){
   if(config_.mode!=ReferenceMode::capturedDedicated||
      sampleRate_!=std::floor(sampleRate_)||
      sampleRate_<=0.0||sampleRate_>UINT32_MAX)
    throw std::invalid_argument("OFDM reference conditioning requires a bound dedicated source");
   if(dedicatedZeroCopy_){
    ofdm_=std::make_unique<OfdmReferenceStage>(
     context_,*canonical_,samples_,uint32_t(sampleRate_),
     config_.ofdmConditioning,0u,std::shared_ptr<Buffer>{},&reference_);
   }else{
    ofdm_=std::make_unique<OfdmReferenceStage>(
     context_,reference_,samples_,uint32_t(sampleRate_),
     config_.ofdmConditioning,0u,std::move(sharedAtscResult),nullptr);
   }
  }else if(config_.fmHdConditioning.enabled){
   if(config_.mode!=ReferenceMode::capturedDedicated||
      sampleRate_!=std::floor(sampleRate_)||
      sampleRate_<=0.0||sampleRate_>UINT32_MAX)
    throw std::invalid_argument("FM/HD reference conditioning requires a bound dedicated source");
   if(dedicatedZeroCopy_){
    fmHd_=std::make_unique<FmHdReferenceStage>(
     context_,*canonical_,samples_,uint32_t(sampleRate_),
     config_.fmHdConditioning,0u,std::shared_ptr<Buffer>{},&reference_);
   }else{
    fmHd_=std::make_unique<FmHdReferenceStage>(
     context_,reference_,samples_,uint32_t(sampleRate_),
     config_.fmHdConditioning,0u,std::move(sharedAtscResult),nullptr);
   }
  }
  if(config_.pilotAnchor!=UINT32_MAX) {
   if(config_.pilotAnchor>=channels_)throw std::invalid_argument("GPU source pilot physical anchor unavailable");
   const auto shader=std::string(common)+anchorPilotBody;
   bindings[2]=&ambiguityReferenceBuffer();
   anchorPilot_=std::make_unique<Kernel>(context_,shader.c_str(),bindings);
  }
  commitCommand_.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(commitCommand_.command,&begin),"reference commit recording");
  barrier(commitCommand_.command);
  kernels_[8]->append(commitCommand_.command,{stateWords,0,0,0,0});
  barrier(commitCommand_.command);
  if(!productsOnly_){
   VkBufferCopy metaCopy{0,0,metadata_->bytes};
   vkCmdCopyBuffer(commitCommand_.command,metadata_->handle,metadataHost_->handle,1,&metaCopy);
   barrier(commitCommand_.command);
   VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
   read.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;
   read.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
   vkCmdPipelineBarrier(commitCommand_.command,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&read,0,nullptr,0,nullptr);
  }
  check(vkEndCommandBuffer(commitCommand_.command),"reference commit recording");
 }
 void append(VkCommandBuffer command){
  vkCmdFillBuffer(command,metadata_->handle,0,16*4,0);
  if(anchorPilot_)vkCmdFillBuffer(command,metadata_->handle,452*4,12*4,0);
  barrier(command);
  VkBufferCopy copy{committed*4,pending*4,stateWords*4};
  vkCmdCopyBuffer(command,metadata_->handle,metadata_->handle,1,&copy);
  barrier(command);
  timestamps_->begin(command,0);
  if(config_.mode==ReferenceMode::capturedArray){
   kernels_[0]->append(command,{1,0,0,0,0});
   computeBarrier(command);
   const uint32_t count=uint32_t(config_.referenceChannels.size());
   kernels_[1]->append(command,{covariance_.partials,0,covariance_.tileObservations,covariance_.tiles,0});
   computeBarrier(command);
   kernels_[1]->append(command,{count*count,1,covariance_.tileObservations,covariance_.tiles,0});
   computeBarrier(command);
   kernels_[2]->append(command,{1,0,0,0,0});
   computeBarrier(command);
  }
  timestamps_->end(command,0);
  timestamps_->begin(command,1);
  if(dedicatedZeroCopy_||atscRemod_){
   vkCmdUpdateBuffer(command,metadata_->handle,referenceSamples*4,4,&samples_);
   barrier(command);
  }else{
   kernels_[3]->append(command,{samples_,0,0,0,0});
   computeBarrier(command);
  }
  if(config_.mode==ReferenceMode::capturedArray){
   kernels_[4]->append(command,{1,0,0,0,0});
   computeBarrier(command);
   kernels_[5]->append(command,{samples_,0,0,0,0});
   computeBarrier(command);
  }
  if(atsc_)atsc_->append(command);
  if(ofdm_)ofdm_->append(command);
  if(fmHd_)fmHd_->append(command);
  if(anchorPilot_) {
   const uint32_t groups=samples_<=4096?1u:std::min<uint32_t>(1024u,
     std::min<uint32_t>((samples_+2047u)/2048u,std::max<uint32_t>(1u,uint32_t(work_.bytes/32u))));
   if(groups==1u){anchorPilot_->append(command,{128,config_.pilotAnchor,0,0,0});computeBarrier(command);}
   else{anchorPilot_->append(command,{groups*128u,config_.pilotAnchor,1,groups,0});computeBarrier(command);
        anchorPilot_->append(command,{128,config_.pilotAnchor,2,groups,0});computeBarrier(command);}
  }
  timestamps_->end(command,1);
  if(productsOnly_)return;
  timestamps_->begin(command,2);
  appendSpectrum(command,*kernels_[6],shape_,work_.bytes);
  if(spectrumPlan_){spectrumPlan_->append(command,-1);barrier(command);}
  kernels_[7]->append(command,{shape_.bins,0,0,0,0});
  barrier(command);
  timestamps_->end(command,2);
  VkBufferCopy metaRead{0,0,metadata_->bytes};
  vkCmdCopyBuffer(command,metadata_->handle,metadataHost_->handle,1,&metaRead);
  VkBufferCopy outRead{0,0,output_->bytes};
  vkCmdCopyBuffer(command,output_->handle,outputHost_->handle,1,&outRead);
  barrier(command);
  VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  read.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
  read.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&read,0,nullptr,0,nullptr);
 }
 std::array<uint32_t,16> checkStatus(bool committedState=false){
  metadataHost_->invalidate(0,metadataHost_->bytes);
  std::array<uint32_t,16> s{};
  std::memcpy(s.data(),metadataHost_->mapped,sizeof(s));
  evidenceStatus_=s;
  if(s[error])throw ClutterRejected("GPU reference/spectrum numeric rejection code="+std::to_string(s[error]));
  const bool array=config_.mode==ReferenceMode::capturedArray;
  const uint32_t refs=uint32_t(config_.referenceChannels.size());
  if(s[analyzed]>1||(!array&&s[analyzed])||s[observations]!=(s[analyzed]?shape_.observations:0)||s[pairs]!=(s[analyzed]?refs*refs:0)||
   s[11]!=(s[analyzed]?covariance_.partials:0)||s[12]!=(s[analyzed]?refs*refs:0)||
   s[iterations]!=(s[analyzed]?uint64_t(config_.powerIterations)*refs:0)||s[referenceSamples]!=samples_||s[scaledSamples]!=(array?samples_:0)||
   s[chunks]!=(array?shape_.chunks:0)||s[foldTerms]!=samples_||s[bins]!=shape_.bins||s[commits]!=(committedState?1u:0u))
   throw std::runtime_error("GPU reference/spectrum coverage mismatch");
  return s;
 }
 uint32_t covariancePartials() const{return covariance_.partials;}
 VkCommandBuffer commitCommandBuffer() const{return commitCommand_.command;}
 void commitDevice(){submitAndWait(context_,commitCommand_.command,"reference device commit");}
 ReferenceCheckpoint commit(){const auto status=checkStatus();
  if(status[analyzed]){
   metadataHost_->invalidate(0,metadataHost_->bytes);
   const auto* m=static_cast<const uint32_t*>(metadataHost_->mapped);
   const uint32_t count=uint32_t(config_.referenceChannels.size());
   for(uint32_t i=0;i<count*count;++i)
    std::memcpy(static_cast<void*>(&covarianceCache_[i]),m+covariance+4*i,16);
   covarianceValid_=true;
  }
 submitAndWait(context_,commitCommand_.command,"reference auxiliary execution");
 checkStatus(true);
 return decode(committed);}
 ReferenceCheckpoint exportCheckpoint(){return decode(committed);}
 void restore(const ReferenceCheckpoint& cp){
  if(!sameConfig(cp.config,config_)||cp.samples!=samples_||cp.channels!=channels_||cp.sampleRate!=sampleRate_||(cp.weightCount!=0&&cp.weightCount!=config_.referenceChannels.size())||
   (config_.mode==ReferenceMode::capturedDedicated&&(cp.weightCount||cp.frames||cp.updates||cp.coherentFraction!=0||cp.coherentGainDb!=0||cp.scale!=0))||
   !std::isfinite(cp.coherentFraction)||!std::isfinite(cp.coherentGainDb)||!std::isfinite(cp.scale)||cp.scale<0)
   throw std::invalid_argument("Reference checkpoint identity/state mismatch");
  std::array<uint32_t,stateWords> words{};
  words[0]=uint32_t(cp.frames);
  words[1]=uint32_t(cp.frames>>32);
  words[2]=uint32_t(cp.updates);
  words[3]=uint32_t(cp.updates>>32);
  words[4]=cp.weightCount;
  for(uint32_t c=0;c<8;++c){if(!std::isfinite(cp.weights[c].real())||!std::isfinite(cp.weights[c].imag()))throw std::invalid_argument("Nonfinite reference checkpoint weight");
   if(config_.mode==ReferenceMode::capturedDedicated&&cp.weights[c]!=std::complex<double>{})throw std::invalid_argument("Dedicated reference checkpoint is not inert");
   std::memcpy(words.data()+8+4*c,&cp.weights[c],16);}
  putD(words.data(),40,cp.coherentFraction);
  putD(words.data(),42,cp.coherentGainDb);
  putD(words.data(),44,cp.scale);
  std::memcpy(static_cast<uint32_t*>(metadataHost_->mapped)+committed,words.data(),sizeof(words));
  metadataHost_->flush(committed*4,sizeof(words));
  if(anchorPilot_) {
   std::memset(static_cast<uint32_t*>(metadataHost_->mapped)+452,0,12*4);
   metadataHost_->flush(452*4,12*4);
  }
  static_cast<uint32_t*>(metadataHost_->mapped)[464]=0;metadataHost_->flush(464*4,4);
  covarianceValid_=false;
  if(atsc_){atsc_->reset();static_cast<uint32_t*>(metadataHost_->mapped)[30]=0;metadataHost_->flush(30*4,4);}
  if(atscRemod_){atscRemod_->reset();static_cast<uint32_t*>(metadataHost_->mapped)[30]=0;metadataHost_->flush(30*4,4);}
  {
   CommandOwner upload(context_);upload.allocate();
   VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(upload.command,&begin),"reference restore upload");
   vkCmdUpdateBuffer(upload.command,metadata_->handle,committed*4,sizeof(words),words.data());
   if(anchorPilot_)vkCmdFillBuffer(upload.command,metadata_->handle,452*4,12*4,0);
   vkCmdFillBuffer(upload.command,metadata_->handle,464*4,4,0);
   if(atsc_||atscRemod_)vkCmdFillBuffer(upload.command,metadata_->handle,30*4,4,0);
   barrier(upload.command);
   check(vkEndCommandBuffer(upload.command),"reference restore upload");
   submitAndWait(context_,upload.command,"reference restore upload");
  }
 }
 void reset(){ReferenceCheckpoint cp;
 cp.config=config_;
 cp.samples=samples_;
 cp.channels=channels_;
 cp.sampleRate=sampleRate_;
 restore(cp);}
 const std::vector<double>& frequencies()const{return frequencies_;}
 uint32_t spectrumCount()const{return shape_.bins;}
 AnchorEvidence anchorEvidence() const {
  AnchorEvidence result; if(!anchorPilot_)return result;
  metadataHost_->invalidate(452*4,12*4);
  const auto* w=static_cast<const uint32_t*>(metadataHost_->mapped);
  if(w[455]!=samples_ || w[452]!=UINT32_C(0x504c5431) || w[453]>3 || w[454]!=config_.pilotAnchor)
    throw std::runtime_error("Resident source pilot receipt invalid");
  result.computed=true; result.anchorChannel=w[454];
  const auto value=[&](uint32_t index){std::array<double,2> z;std::memcpy(z.data(),w+index,sizeof(z));
    return std::complex<double>{z[0],z[1]};};
  if(w[453]&1u)result.pilot=value(456);
  if(w[453]&2u)result.gauge=value(460);
  return result;
 }
 Buffer& metadataBuffer(){return *metadata_;}
 bool hasAtscRemod()const{return bool(atscRemod_);}
 bool lastAtscRemodApplied()const{return atscRemod_&&atscRemod_->lastApplied();}
 VkCommandBuffer executeAtscRemod(bool allowDeferFinal=false,std::optional<bool> clutterUseRawOverride=std::nullopt,bool saveAltRemod=false){
  VkCommandBuffer deferred=VK_NULL_HANDLE;
  const bool useRaw=clutterUseRawOverride.value_or(config_.atscRemodClutterUseRaw);
  if(atscRemod_)atscRemod_->execute(true,useRaw,allowDeferFinal?&deferred:nullptr,saveAltRemod);
  return deferred;
 }
 void completeDeferredAtscRemod(){if(atscRemod_)atscRemod_->completeDeferredSubmit();}
 void cancelDeferredAtscRemod()noexcept{if(atscRemod_)atscRemod_->cancelDeferredSubmit();}
 AtscRemodStage::Stage7GpuTimings lastAtscStage7GpuTimings()const{
  return atscRemod_?atscRemod_->lastStage7GpuTimings():AtscRemodStage::Stage7GpuTimings{};
 }
 bool hasConditionedAmbiguityReference()const{return bool(atscRemod_)||bool(atsc_)||bool(ofdm_)||bool(fmHd_);}
 Buffer& referenceBuffer(){if(atscRemod_)return atscRemod_->clutterOutputBuffer();if(ofdm_)return ofdm_->clutterOutputBuffer();if(fmHd_)return fmHd_->clutterOutputBuffer();return (dedicatedZeroCopy_&&canonical_)?*canonical_:reference_;}
 Buffer& altClutterBuffer(){return atscRemod_->altClutterBuffer();}
 Buffer& atscRawF32Buffer(){return atscRemod_->rawF32Buffer();}
 Buffer* atscState(){if(atscRemod_)return &atscRemod_->stateBuffer();return atsc_?&atsc_->stateBuffer():nullptr;}
 Buffer* fmHdScalars(){return fmHd_?&fmHd_->scalarsBuffer():nullptr;}
 Buffer& ambiguityReferenceBuffer(){if(atscRemod_)return atscRemod_->ambiguityOutputBuffer();if(ofdm_)return ofdm_->ambiguityOutputBuffer();if(fmHd_)return fmHd_->ambiguityOutputBuffer();return atsc_?atsc_->resultBuffer():referenceBuffer();}
 void copySpectrum(ReferenceOutputs out){
  if(productsOnly_)throw std::logic_error("Spectrum output requires the diagnostic reference route");
  outputHost_->invalidate(0,outputHost_->bytes);
 const auto* data=static_cast<const double*>(outputHost_->mapped);
  std::memcpy(static_cast<void*>(out.spectrum),data,size_t(shape_.bins)*16);
  std::memcpy(out.spectrumDb,data+2*shape_.bins,size_t(shape_.bins)*8);}
 void log(uint64_t frame){const auto s=checkStatus(true);
 const auto cp=exportCheckpoint();
  context_.diagnostics.stream()<<std::setprecision(12)<<"GPU_REFERENCE_READY frame="<<frame<<" mode="<<uint32_t(config_.mode)<<" epoch="<<config_.epoch
   <<" analyzed="<<s[1]<<" device_observations="<<s[2]<<" device_pairs="<<s[3]<<" device_iterations="<<s[4]
   <<" device_reference_samples="<<s[5]<<" device_scaled_samples="<<s[6]<<" device_chunks="<<s[7]<<" device_spectrum_terms="<<s[8]<<" device_spectrum_bins="<<s[9]<<" device_commits="<<s[10]
   <<" device_covariance_partials="<<s[11]<<" device_covariance_reductions="<<s[12]<<" covariance_tile_observations="<<covariance_.tileObservations<<" covariance_tiles="<<covariance_.tiles<<" covariance_scratch_bytes="<<covariance_.bytes
   <<" frames="<<cp.frames<<" updates="<<cp.updates<<" gpu_analysis_ms="<<timestamps_->milliseconds(0)<<" gpu_combine_scale_ms="<<timestamps_->milliseconds(1)<<" gpu_spectrum_ms="<<timestamps_->milliseconds(2)
   <<" cpu_synthesis_calls=0 cpu_spectrum_calls=0 cpu_normalization_calls=0 cpu_log_calls=0\n";
 }
};
inline const std::string probeCastSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Src { uvec4 src[]; };
layout(binding=1) writeonly buffer Dst { vec2 dst[]; };
layout(push_constant) uniform P { uint count; uint samples; uint srcOffset; uint rotation; int unused; } p;
)glsl")+float_float::bitsGlsl+R"glsl(
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uint at=(p.rotation==0u)?i:(i>=p.rotation?i-p.rotation:i+(p.samples-p.rotation));
 uvec4 b=src[p.srcOffset+at];
 dst[i]=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));
})glsl";
inline const char* probeCastSource=probeCastSourceStr.c_str();
inline const std::string probeResidualSourceStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Canonical { uvec4 raw[]; };
layout(binding=1) readonly buffer SurvF32 { vec2 surv[]; };
layout(binding=2) readonly buffer Baseline { vec2 baseline[]; };
layout(binding=3) readonly buffer Estimate { vec2 estimate[]; };
layout(binding=4) writeonly buffer EnergyPartials { float partial[]; };
layout(push_constant) uniform P { uint count; uint samples; uint survOffset; uint flags; int unused; } p;
)glsl")+float_float::glsl+R"glsl(
shared float wgE[128];
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 float e=0.0;
 if(i<p.count){
  bool useF32=(p.flags&1u)!=0u;
  bool preOnly=(p.flags&2u)!=0u;
  if(useF32){
   vec2 y=surv[i];
   vec2 v=preOnly?y:(y-baseline[i]-estimate[i]);
   if(!any(isnan(v))&&!any(isinf(v)))e=dot(v,v);
  }else{
   uvec4 b=raw[p.survOffset+i];
   if(preOnly){
    vec2 y=vec2(f32_from_f64_bits(b.xy),f32_from_f64_bits(b.zw));
    if(f64_bits_finite(b.xy)&&f64_bits_finite(b.zw)&&!any(isnan(y))&&!any(isinf(y)))e=dot(y,y);
   }else{
    vec2 base=baseline[i], est=estimate[i];
    vec2 rx=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.xy),-base.x),-est.x);
    vec2 ry=ff_add_f32(ff_add_f32(ff_from_f64_bits(b.zw),-base.y),-est.y);
    if(ff_finite(rx)&&ff_finite(ry))e=rx.x*rx.x+ry.x*ry.x;
   }
  }
 }
 uint lane=gl_LocalInvocationID.x;
 wgE[lane]=e;
 memoryBarrierShared();barrier();
 for(uint s=64u;s>0u;s>>=1u){if(lane<s)wgE[lane]+=wgE[lane+s];memoryBarrierShared();barrier();}
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint groups=(p.count+127u)/128u;
 if(lane==0u&&wg<groups){float t=wgE[0];partial[wg]=(t>0.0&&!isnan(t)&&!isinf(t))?t:0.0;}
})glsl";
inline const char* probeResidualSource=probeResidualSourceStr.c_str();
} // namespace gpu_reference
