#pragma once
#include "TrackBeforeDetect.private.h"
// Private stateless real-fused-map seam. Host work is setup/control/byte copies.
struct PostprocessConfig {
 bool enabled=false,detection=false,tracker=false;
 double pfa=0,minDoppler=0,centroidDopplerResolution=0,currentCpiPreferenceSnr=0;
 int32_t guard=0,train=0,minDelay=0;
 uint16_t centroidDelay=0,centroidDoppler=0;
 bool interpolateDelay=true,interpolateDoppler=true;
 uint32_t integrationCpis=1;
 uint32_t integrationDelayMotionBins=0,integrationDopplerMotionBins=0;
 double integrationDelayDriftPerHz=0; // Explicit opt-in; zero is exact legacy.
 uint32_t integrationBeamTolerance=UINT32_MAX,beamCount=0;
 uint32_t bearingExclusionBins=0;
 uint32_t bearingMethod=0,bearingReferenceAnchor=0,bearingScanBeams=0,bearingCandidatePeaks=3;
 uint32_t bearingGuardRadius=1,bearingTrainingRadius=3;
 float bearingDiagonalLoading=.01f;
 std::vector<uint32_t> bearingChannelMapping;
 std::vector<std::complex<float>> bearingManifoldResponses;
 std::vector<int32_t> delayAxis;
 std::vector<double> dopplerAxis;
 uint64_t epoch=0;
 bool replaySnapshot=false;
 bool amplitudeOutput=false; // Map-only adapter returns canonical amplitudes, not display dB.
 bool deviceHistory=false; // Map-only reset initializes the ring on device.
 bool omitFinalDisplay=false; // Opt-in (VW_OPT_OUTPUT=1): skip unused final display pass/copy.
};
struct PostprocessDetection { double delay=0,doppler=0,snr=0,delayKm=0; };
static_assert(sizeof(PostprocessDetection)==32,"Postprocess record layout changed");
struct PostprocessMetrics { double noisePower=0,maxPower=0;
uint32_t cfarCount=0,centroidCount=0,detectionCount=0;
uint32_t cfarDiagnosticCount=0,centroidDiagnosticCount=0,availableCpis=0;
bool detectorObserved=false;uint32_t evaluatedCells=0; };
struct PostprocessOutputs {
 PostprocessMetrics* metrics=nullptr;
 double* display=nullptr;
 size_t displayCount=0;
 PostprocessDetection* detections=nullptr;
 size_t detectionCapacity=0;
 // Optional qualifier outputs. Fixed capacities are M; no truncation.
 double* levels=nullptr;
 size_t levelCount=0;
 double* unflooredSnr=nullptr;
 size_t unflooredSnrCount=0;
 PostprocessDetection* cfar=nullptr;
 size_t cfarCapacity=0;
 PostprocessDetection* centroid=nullptr;
 size_t centroidCapacity=0;
 uint32_t* decisionFlags=nullptr;
 size_t decisionFlagCount=0; // grid bits: CFAR1, centroid2, final4
 uint32_t* detectionCells=nullptr;
 size_t detectionCellCapacity=0; // final stable grid keys (deduplicated for multi-bank evidence)
};
namespace gpu_postprocess {
// Use 64-lane workgroups across all trajectory lattices so AMD GCN4 wave64
// runs at 100% lane occupancy while filling 2 full NVIDIA warps / Apple SIMD32
// and Intel SIMD16/32 cleanly.
inline constexpr uint32_t tbdLocalSize=64u;
inline uint32_t tbdWorkgroupSize(const PostprocessConfig& c){
 (void)c;
 return tbdLocalSize;
}
enum Counter : uint32_t {error=0,levelCells=1,metricCells=2,displayCells=3,cfarCells=4,
 trainingAdds=5,cfarAccepted=6,centroidExamined=7,centroidKept=8,interpolationExamined=9,
 interpolationRejected=10,detectionCount=11,compactCells=12,recordCells=13,diagnosticCount=14,
 refinedCandidates=15,cfarDiagnosticRecords=16,centroidDiagnosticRecords=17,
 compactTileCounts=23,compactPrefixTiles=24,compactScatterCells=25,compactKinds=26,statusWords=32};
struct Layout {
 uint32_t cells=0,levels=0,powers=0,snr=0,flags=0,keep=0,indices=0,candidates=0,direction=0,records=0,
  metricPartials=0,metricPartialCount=0,bankCandidates=0,bankMotion=0;
 uint64_t bytes=0;
};
// The valid training population changes at fractional-path and beam boundaries.
// Precompute the same Gamma-CFAR oracle for every admitted population; never
// replace unavailable observations with measured zero power.
inline void appendTemporalAlphas(std::vector<uint32_t>& words,double pfa,
    uint32_t maximum,uint32_t delayMotion,uint32_t dopplerMotion,uint32_t training){
 if(maximum<=2)return;
 const uint32_t passes=track_before_detect::detectorPassCount(maximum),stride=2*training+1;
 const uint32_t base=uint32_t(words.size());words[54]=base;words[55]=stride;
 words.resize(words.size()+uint64_t(passes)*stride*2,0);
 for(uint32_t pass=0;pass<passes;++pass){const uint32_t depth=track_before_detect::passDepth(maximum,pass);
  const double probability=track_before_detect::passPfa(pfa,maximum,delayMotion,dopplerMotion,pass);
  for(uint32_t count=1;count<stride;++count){const double alpha=detection::integrated_cfar::alpha(probability,count,depth);
   std::memcpy(words.data()+base+2*(pass*stride+count),&alpha,8);}}
 words[56]=uint32_t(words.size());words.resize(words.size()+2*passes,0);
}
inline Layout layout(uint32_t rows,uint32_t columns,uint32_t depth=1){
 const uint64_t count=uint64_t(rows)*columns;
 if(!rows||!columns||rows>65535||columns>65535||count>UINT32_MAX/(depth>2?62u:25u))
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED index capacity");
 Layout l;
 l.cells=uint32_t(count);
 l.powers=uint32_t(2*count);
 l.snr=uint32_t(4*count);
 l.flags=uint32_t(6*count);
 l.keep=uint32_t(7*count);
 l.indices=uint32_t(8*count);
 l.candidates=uint32_t((9*count+1)&~uint64_t(1));
 l.direction=l.candidates+6*l.cells;
 l.records=l.direction+l.cells;
 l.metricPartials=l.records+8*l.cells;
 l.metricPartialCount=(l.cells+127u)/128u;
 const uint32_t end=(l.metricPartials+4*l.metricPartialCount+1u)&~1u;
 l.bankCandidates=depth>2?end:0;
 l.bankMotion=depth>2?end+32*l.cells:0;
 l.bytes=uint64_t(depth>2?end+36*l.cells:end)*4;
 return l;
}
inline Layout validate(const PostprocessConfig& c,uint32_t rows,uint32_t columns,double fs){
 const auto l=layout(rows,columns,c.integrationCpis);
 if(c.tracker||!c.enabled||!std::isfinite(fs)||fs<=0||fs>UINT32_MAX||fs!=std::floor(fs)||
    c.delayAxis.size()!=columns||c.dopplerAxis.size()!=rows)
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED flags, sample rate or axes");
 for(uint32_t j=0;j<columns;++j)if(int64_t(c.delayAxis[j])!=int64_t(c.delayAxis[0])+j)
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED non-unit delay axis");
 for(uint32_t i=0;i<rows;++i)if(!std::isfinite(c.dopplerAxis[i])||(i&&!(c.dopplerAxis[i]>c.dopplerAxis[i-1])))
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED unordered Doppler axis");
 const bool tbd=c.integrationCpis>2;
 track_before_detect::validateCurrentPreference(c.currentCpiPreferenceSnr);
 track_before_detect::validateBeamHistory(c.integrationCpis,c.integrationBeamTolerance);
 if(c.beamCount)track_before_detect::validateRefinementGrid(c.integrationCpis,c.beamCount,c.bearingScanBeams);
 track_before_detect::validateDelayDrift(c.integrationDelayDriftPerHz,c.dopplerAxis);
 if(c.integrationDelayDriftPerHz!=0&&!tbd)
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED fractional delay requires TBD");
 if(tbd&&l.cells>UINT32_MAX/tbdWorkgroupSize(c))
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED TBD workgroup count");
 if((c.integrationCpis!=1&&c.integrationCpis!=2&&c.integrationCpis!=4&&c.integrationCpis!=8)||
    c.integrationDelayMotionBins>(tbd?2u:1u)||c.integrationDopplerMotionBins>(tbd?16u:1u)||
    (!tbd&&c.integrationCpis!=2&&(c.integrationDelayMotionBins||c.integrationDopplerMotionBins))||
    (tbd&&!c.detection)||
    (c.bearingScanBeams&&(!tbd||!c.beamCount||c.bearingCandidatePeaks!=3||c.bearingMethod>1||c.bearingReferenceAnchor>2||
      c.bearingGuardRadius>3||c.bearingTrainingRadius<=c.bearingGuardRadius||
      c.bearingTrainingRadius>6||!std::isfinite(c.bearingDiagonalLoading)||
      c.bearingDiagonalLoading<=0||c.bearingDiagonalLoading>1))||
    (!c.bearingManifoldResponses.empty()&&c.bearingManifoldResponses.size()!=uint64_t(c.bearingScanBeams)*c.bearingChannelMapping.size())||
    (c.integrationBeamTolerance!=UINT32_MAX&&(!c.beamCount||c.integrationBeamTolerance>c.beamCount/2))||
    (c.detection&&(!std::isfinite(c.pfa)||c.pfa<=0||c.pfa>=1||c.guard<0||c.guard>127||
    c.train<=0||c.train>127||c.minDelay<-65535||c.minDelay>65535||
    !std::isfinite(c.minDoppler)||c.minDoppler<0||!std::isfinite(c.centroidDopplerResolution)||c.centroidDopplerResolution<=0||
    !std::isfinite(double(c.centroidDoppler)*c.centroidDopplerResolution))))
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED detector configuration");
 const uint32_t detectorPasses=c.integrationCpis>2?track_before_detect::detectorPassCount(c.integrationCpis):1u;
 if(c.detection&&uint64_t(l.cells)*uint32_t(2*c.train)*detectorPasses>UINT32_MAX)
  throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED counter capacity");
 return l;
}
const std::string common=std::string("#version 450\n")+float_float::glsl+float_float::logGlsl+R"glsl(
layout(local_size_x=128) in;
layout(binding=0) buffer Metadata { uint m[]; };
layout(binding=1) readonly buffer Fused { uvec4 fused[]; };
layout(binding=2) buffer Scratch { uint s[]; };
layout(binding=3) buffer Integration { uvec2 history[]; };
layout(binding=4) buffer CurrentPower { uvec2 currentPower[]; };
layout(binding=5) buffer TbdBanks { uvec2 tbdBanks[]; };
layout(binding=6) readonly buffer ChannelMaps { vec2 channelMaps[]; };
layout(binding=7) readonly buffer RefineWeights { vec2 refineWeights[]; };
layout(binding=8) buffer AngleHistory { uint angleHistory[]; };
layout(binding=9) buffer Integration32 { float history32[]; };
layout(push_constant) uniform P { uint count; uint a; uint b; uint c; int d; } p;
uint indexOf(){return gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;}
bool finiteD(vec2 x){return ff_finite(x);}
void reject(uint code){atomicCompSwap(m[0],0u,code);}
vec2 readD(uint at){return ff_from_f64_bits(uvec2(m[at],m[at+1u]));}
void writeD(uint at,vec2 value){uvec2 bits=f64_bits_from_ff(value);m[at]=bits.x;m[at+1u]=bits.y;}
vec2 readS(uint at){return ff_from_f64_bits(uvec2(s[at],s[at+1u]));}
void writeS(uint at,vec2 value){uvec2 bits=f64_bits_from_ff(value);s[at]=bits.x;s[at+1u]=bits.y;}
void writeSNaN(uint at){s[at]=0u;s[at+1u]=0x7ff80000u;}
vec2 dopplerAt(uint row){return readD(m[44]+2u*row);}
vec2 delayAt(uint column){return ff_from_i32(int(m[m[45]+column]));}
bool currentPass(uint pass){return m[78]!=0u&&pass==m[80]+2u;}
uint bankFlags(uint pass,uint cell){return pass==0u||currentPass(pass)?m[39]+cell:m[57]+8u*(pass-1u)*m[34]+cell;}
uint bankKeep(uint pass,uint cell){return pass==0u||currentPass(pass)?m[40]+cell:m[57]+(8u*(pass-1u)+1u)*m[34]+cell;}
uint bankRecord(uint pass,uint cell){return currentPass(pass)?m[43]+8u*cell:(pass==0u?m[42]+6u*cell:m[57]+(8u*(pass-1u)+2u)*m[34]+6u*cell);}
uvec2 bankPowerBits(uint pass,uint cell){return currentPass(pass)?currentPower[cell]:tbdBanks[(pass-1u)*m[34]+cell];}
vec2 bankPower(uint pass,uint cell){return ff_from_f64_bits(bankPowerBits(pass,cell));}
uint bankPower32Offset(uint pass){return currentPass(pass)?4u*m[34]:(pass-1u)*m[34];}
float bankPower32(uint pass,uint cell){return uintBitsToFloat(s[bankPower32Offset(pass)+cell]);}
uint bankFlag(uint pass){return currentPass(pass)?128u:1u<<(pass+2u);}
vec2 positiveLog10(vec2 x){
 if(!finiteD(x)||!(x.x>0.0)){reject(101u);return vec2(0.0);}
 return ff_log10(x);
}
vec2 bankSnr(uint pass,uint cell){if(pass==0u)return readS(m[38]+2u*cell);
 vec2 power=(m[78]&2u)!=0u?ff_from_f32(bankPower32(pass,cell)):bankPower(pass,cell);
 if(!finiteD(power)||power.x<0.0)return ff_nan();
 vec2 amplitude=ff_sqrt(power),level=ff_le(amplitude,vec2(1e-30,0.0))?vec2(-300.0,0.0):ff_mul_f32(positiveLog10(amplitude),10.0);
 return ff_sub(level,readD(m[56]+2u*(pass-1u)));}
)glsl";
const char* levelsBody=R"glsl(
uint levelsCell(){uint i=indexOf();if(i>=m[34])return 0u;
 uvec4 fb=fused[i];vec2 fx=ff_from_f64_bits(fb.xy),fy=ff_from_f64_bits(fb.zw);
 if(!finiteD(fx)||!finiteD(fy)){reject(201u);return 0u;}
 uint beam=uint(fy.x);bool validBeam=m[75]==0u?(fy.x==0.0&&fy.y==0.0):
  (fy.x>=0.0&&ff_lt(fy,ff_from_u32(m[75]))&&ff_eq(ff_from_u32(beam),fy));
 if(i==0u){m[18]=m[72];m[19]=m[73];m[20]=m[49];m[21]=m[32];m[22]=m[33];m[27]=m[74];m[28]=m[78]!=0u?(m[79]+1u>=m[74]?1u:0u):(m[74]==2u&&f64_bits_finite(history[i])?1u:0u);m[29]=m[76]|(m[93]<<16u)|(!f64_bits_is_zero(uvec2(m[94],m[95]))?0x40000000u:0u);m[30]=m[77];m[31]=m[75];}
 if(fx.x<0.0||!validBeam){reject(201u);return 0u;}
 vec2 current=ff_mul(fx,fx);
 if((m[78]&2u)!=0u)s[4u*m[34]+i]=floatBitsToUint(current.x);
 else currentPower[i]=f64_bits_from_ff(current);
 s[m[39]+i]=(m[75]==0u?0u:(beam+1u)<<8u)|(m[74]==2u?130u<<17u:0u);
 if(m[86]!=0u)s[m[86]+i]=0u;
 if(m[78]!=0u){uint historyAt=(m[79]%m[74])*m[34]+i;if((m[78]&2u)==0u)history[historyAt]=f64_bits_from_ff(current);else history32[historyAt]=current.x;
  if(m[77]!=0xffffffffu)angleHistory[historyAt]=m[75]==0u?0u:beam+1u;}
 vec2 prior=m[74]==2u?ff_from_f64_bits(history[i]):vec2(0.0);
 bool historyReady=m[74]==2u&&f64_bits_finite(history[0]);
 if(historyReady&&(m[76]!=0u||m[93]!=0u)){
  uint row=i/m[33],column=i%m[33];prior=vec2(-1.0,0.0);vec2 bestMean=vec2(-1.0,0.0);
  for(int dr=-int(m[93]);dr<=int(m[93]);++dr)for(int dc=-int(m[76]);dc<=int(m[76]);++dc){
   int rr=int(row)-dr,cc=int(column)-dc;if(rr<0||cc<0||rr>=int(m[32])||cc>=int(m[33]))continue;
   uint at=uint(rr)*m[33]+uint(cc);vec2 candidate=ff_from_f64_bits(history[at]);if(!finiteD(candidate))continue;
   vec2 mean=ff_from_f64_bits(f64_bits_from_ff(ff_mul_f32(ff_add(current,candidate),0.5)));
   if(temporalPathBetter(mean,bestMean,false)){bestMean=mean;prior=candidate;s[m[39]+i]=(s[m[39]+i]&0x1ffffu)|((uint(dc+2)|(uint(dr+16)<<3u))<<17u);}
  }
 }
 if(m[78]!=0u){if(!finiteD(current)){reject(202u);return 0u;}return 1u;}
 vec2 power=historyReady&&finiteD(prior)&&prior.x>=0.0?ff_mul_f32(ff_add(current,prior),0.5):current;
 vec2 amplitude=ff_sqrt(ff_max(power,vec2(0.0)));
 vec2 level=ff_le(amplitude,vec2(1e-30,0.0))?vec2(-300.0,0.0):ff_mul_f32(positiveLog10(amplitude),10.0);
 if(!finiteD(level)||!finiteD(power)){reject(202u);return 0u;}
 writeS(m[36]+2u*i,level);writeS(m[37]+2u*i,power);return 1u;
}
shared uint levelsOk[128];
void main(){uint lane=gl_LocalInvocationID.x;levelsOk[lane]=levelsCell();barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){if(lane<stride)levelsOk[lane]+=levelsOk[lane+stride];barrier();}
 if(lane==0u&&levelsOk[0]!=0u){atomicAdd(m[1],levelsOk[0]);if(p.a!=0u)atomicAdd(m[3],levelsOk[0]);}
}
)glsl";
const char* tbdBody=R"glsl(
int fractionalDelayOffset(vec2 scale,uint row,uint olderRow,uint age){
 if(scale.x==0.0&&scale.y==0.0)return 0;
 vec2 meanHz=ff_add(ff_mul_f32(dopplerAt(row),0.5),ff_mul_f32(dopplerAt(olderRow),0.5));
 vec2 rate=ff_mul(scale,meanHz);
 vec2 displacement=ff_mul(rate,ff_from_u32(age));
 vec2 scaled=ff_add_f32(ff_mul_f32(ff_abs(displacement),65536.0),0.5);
 vec2 floored=ff_floor(scaled);
 int fixedPoint=int(floored.x)+int(floored.y);
 int nearest=(fixedPoint+32768)/65536;
 return displacement.x<0.0?-nearest:nearest;
}
bool angleCompatible(uint left,uint right){if(m[77]==0xffffffffu||m[75]==0u||left==0u||right==0u)return true;
 uint a=left-1u,b=right-1u,delta=a>b?a-b:b-a;return min(delta,m[75]-delta)<=m[77];}
void main(){
 if(p.a==3u){uint at=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*TBD_LOCAL_SIZE;
  if(at>=p.count)return;
  uint width=2u*m[93]+1u,age=at%m[74],path=at/m[74],row=path/width;
  int dr=int(path%width)-int(m[93]),rr=int(row)-dr*int(age);
  int offset=rr<0||rr>=int(m[32])?0:fractionalDelayOffset(readD(94u),row,uint(rr),age);
  m[m[35]+at]=uint(offset);return;
 }
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*TBD_LOCAL_SIZE;
 if(i>=m[34]||m[0]!=0u||m[78]==0u)return;
 uint row=i/m[33],column=i%m[33],available=m[79]+1u,limit=min(available,m[74]),currentBeam=uint(f32_from_f64_bits(fused[i].zw))+1u;
 if(p.a==0u){
  if(m[58]!=0u)for(uint pass=0u;pass<=m[80];++pass)s[m[58]+pass*m[34]+i]=0u;
  if(available>=2u){uint priorSlot=(m[79]+m[74]-1u)%m[74];
   uint priorAt=priorSlot*m[34]+i;vec2 priorVal=(m[78]&2u)!=0u?ff_from_f32(history32[priorAt]):ff_from_f64_bits(history[priorAt]);
   vec2 baseline=(m[77]==0xffffffffu||angleCompatible(currentBeam,angleHistory[priorAt]))?
    ff_mul_f32(ff_add(ff_from_f64_bits(currentPower[i]),priorVal),0.5):vec2(-1.0,0.0);
   if(baseline.x>=0.0&&!finiteD(baseline)){reject(208u);return;}tbdBanks[i]=f64_bits_from_ff(baseline);
  }else tbdBanks[i]=f64_bits_nan();
  for(uint bank=0u;bank<m[80];++bank){uint length=2u<<bank;
   tbdBanks[(bank+1u)*m[34]+i]=available>=length?f64_bits_from_f32(-1.0):f64_bits_nan();}
  return;
 }
 if(p.a==1u){uint delayWidth=2u*m[76]+1u,dopplerWidth=2u*m[93]+1u,total=dopplerWidth*delayWidth;
  uint ring=m[74],newest=m[79],slot0=newest%ring,cells=m[34],cols=m[33],rows=m[32],offTable=m[35];
  if((m[78]&2u)!=0u){
   float best2=-1.0,best4=-1.0,best8=-1.0;
   uint code2=0u,code4=0u,code8=0u;
   for(uint path=0u;path<total;++path){
    uint dpIdx=path/delayWidth;
    int dr=int(dpIdx)-int(m[93]),dc=int(path-dpIdx*delayWidth)-int(m[76]);
    float sum=0.0;bool compatible=true;
    uint offBase=offTable+(row*dopplerWidth+dpIdx)*ring;
    for(uint age=0u;age<limit;++age){int rr=int(row)-dr*int(age);
     if(rr<0||rr>=int(rows))break;
     int offset=offTable==0u?0:int(m[offBase+age]);
     int cc=int(column)-dc*int(age)-offset;
     if(cc<0||cc>=int(cols))break;
     uint slot=slot0>=age?slot0-age:slot0+ring-age,at=slot*cells+uint(rr)*cols+uint(cc);
     float value=history32[at];compatible=compatible&&(m[77]==0xffffffffu||angleCompatible(currentBeam,angleHistory[at]));
     if(!compatible||isnan(value)||isinf(value)||value<0.0)break;sum+=value;uint length=age+1u;
     if(length==2u){float v=sum*0.5;if(v>best2){best2=v;code2=path;}}
     else if(length==4u&&ring>=4u){float v=sum*0.25;if(v>best4){best4=v;code4=path;}}
     else if(length==8u&&ring>=8u){float v=sum*0.125;if(v>best8){best8=v;code8=path;}}
    }
   }
   float bVals[3]=float[3](best2,best4,best8);
   uint bCodes[3]=uint[3](code2,code4,code8);
   for(uint bank=0u;bank<m[80];++bank){float cand=bVals[bank];
    if(cand>=0.0){tbdBanks[(bank+1u)*cells+i]=f64_bits_from_f32(cand);
     if(m[58]!=0u){int dr=int(bCodes[bank]/delayWidth)-int(m[93]),dc=int(bCodes[bank]%delayWidth)-int(m[76]);
      s[m[58]+(bank+1u)*cells+i]=(uint(dc)&255u)|((uint(dr)&255u)<<8u);}}}
  }else{
   vec2 best2=vec2(-1.0,0.0),best4=vec2(-1.0,0.0),best8=vec2(-1.0,0.0);
   uint code2=0u,code4=0u,code8=0u;
   for(uint path=0u;path<total;++path){
    uint dpIdx=path/delayWidth;
    int dr=int(dpIdx)-int(m[93]),dc=int(path-dpIdx*delayWidth)-int(m[76]);
    vec2 sum=vec2(0.0,0.0);bool compatible=true;
    uint offBase=offTable+(row*dopplerWidth+dpIdx)*ring;
    for(uint age=0u;age<limit;++age){int rr=int(row)-dr*int(age);
     if(rr<0||rr>=int(rows))break;
     int offset=offTable==0u?0:int(m[offBase+age]);
     int cc=int(column)-dc*int(age)-offset;
     if(cc<0||cc>=int(cols))break;
     uint slot=slot0>=age?slot0-age:slot0+ring-age,at=slot*cells+uint(rr)*cols+uint(cc);
     vec2 value=ff_from_f64_bits(history[at]);compatible=compatible&&(m[77]==0xffffffffu||angleCompatible(currentBeam,angleHistory[at]));
     if(!compatible||!finiteD(value)||value.x<0.0)break;sum=ff_add(sum,value);uint length=age+1u;
     if(length==2u){vec2 v=ff_mul_f32(sum,0.5);if(temporalPathBetter(v,best2,false)){best2=v;code2=path;}}
     else if(length==4u&&ring>=4u){vec2 v=ff_mul_f32(sum,0.25);if(temporalPathBetter(v,best4,false)){best4=v;code4=path;}}
     else if(length==8u&&ring>=8u){vec2 v=ff_mul_f32(sum,0.125);if(temporalPathBetter(v,best8,false)){best8=v;code8=path;}}
    }
   }
   vec2 bVals[3]=vec2[3](best2,best4,best8);
   uint bCodes[3]=uint[3](code2,code4,code8);
   for(uint bank=0u;bank<m[80];++bank){vec2 cand=bVals[bank];
    if(cand.x>=0.0){tbdBanks[(bank+1u)*cells+i]=f64_bits_from_ff(cand);
     if(m[58]!=0u){int dr=int(bCodes[bank]/delayWidth)-int(m[93]),dc=int(bCodes[bank]%delayWidth)-int(m[76]);
      s[m[58]+(bank+1u)*cells+i]=(uint(dc)&255u)|((uint(dr)&255u)<<8u);}}}
  }
  return;
 }
 vec2 selected=available<2u?ff_from_f64_bits(currentPower[i]):ff_max(vec2(0.0),ff_from_f64_bits(tbdBanks[i]));
 for(uint bank=0u;bank<m[80];++bank){uint length=2u<<bank;if(available>=length){
  vec2 best=ff_from_f64_bits(tbdBanks[(bank+1u)*m[34]+i]);if(!finiteD(best)){reject(208u);return;}selected=ff_max(selected,best);}}
 vec2 amplitude=ff_sqrt(ff_max(selected,vec2(0.0)));vec2 level=ff_le(amplitude,vec2(1e-30,0.0))?vec2(-300.0,0.0):ff_mul_f32(positiveLog10(amplitude),10.0);
 if(!finiteD(level)||!finiteD(selected)){reject(209u);return;}
 writeS(m[36]+2u*i,level);writeS(m[37]+2u*i,selected);
}
)glsl";
const char* advanceBody=R"glsl(
void main(){if(indexOf()==0u&&m[78]!=0u&&m[0]==0u)m[79]=min(m[79]+1u,0xfffffffeu);}
)glsl";
const char* metricsBody=R"glsl(
shared vec2 metricSum[128], metricMax[128];shared uint metricValid[128];
void main(){
 if(m[0]!=0u)return;uint lane=gl_LocalInvocationID.x,first=indexOf()-lane,tile=first/128u;
 uint count=first>=m[34]?0u:min(128u,m[34]-first);
 if((m[78]&2u)!=0u){
  float valF=0.0;
  if(lane<count)valF=p.a==0u?f32_from_f64_bits(uvec2(s[m[36]+2u*(first+lane)],s[m[36]+2u*(first+lane)+1u])):bankPower32(p.a,first+lane);
  bool valid=lane<count&&(p.a==0u||(!isnan(valF)&&!isinf(valF)&&valF>=0.0));
  metricValid[lane]=valid?1u:0u;
  float vf=0.0;
  if(valid){
   if(p.a!=0u){float amp=sqrt(valF);vf=amp<=1e-30?-300.0:10.0*0.3010299956639812*log2(amp);}
   else vf=valF;
  }
  metricSum[lane]=vec2(vf,0.0);metricMax[lane]=vec2(valid?vf:-3.4e38,0.0);barrier();
  for(uint stride=64u;stride>0u;stride>>=1u){
   if(lane<stride){metricSum[lane].x+=metricSum[lane+stride].x;metricMax[lane].x=max(metricMax[lane].x,metricMax[lane+stride].x);metricValid[lane]+=metricValid[lane+stride];}
   barrier();
  }
  if(lane!=0u||count==0u)return;
  uint at=m[91]+4u*tile;writeS(at,ff_from_f32(metricSum[0].x));writeS(at+2u,p.a==0u?ff_from_f32(metricMax[0].x):ff_from_u32(metricValid[0]));
  if(p.a==0u||p.b!=0u)atomicAdd(m[2],count);
  return;
 }
 uvec2 rawBits=lane<count?(p.a==0u?uvec2(s[m[36]+2u*(first+lane)],s[m[36]+2u*(first+lane)+1u]):bankPowerBits(p.a,first+lane)):uvec2(0u);
 vec2 rawVal=lane<count?ff_from_f64_bits(rawBits):vec2(0.0);
 bool valid=lane<count&&(p.a==0u||(finiteD(rawVal)&&rawVal.x>=0.0));
 metricValid[lane]=valid?1u:0u;
 vec2 vf=vec2(0.0);
 if(valid){
  if(p.a!=0u){vec2 amp=ff_sqrt(rawVal);vf=ff_le(amp,vec2(1e-30,0.0))?vec2(-300.0,0.0):ff_mul_f32(positiveLog10(amp),10.0);}
  else vf=rawVal;
 }
 metricSum[lane]=vf;metricMax[lane]=valid?vf:vec2(-3.4e38,0.0);barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){
  if(lane<stride){metricSum[lane]=ff_add(metricSum[lane],metricSum[lane+stride]);metricMax[lane]=ff_max(metricMax[lane],metricMax[lane+stride]);metricValid[lane]+=metricValid[lane+stride];}
  barrier();
 }
 if(lane!=0u||count==0u)return;
 uint at=m[91]+4u*tile;writeS(at,metricSum[0]);writeS(at+2u,p.a==0u?metricMax[0]:ff_from_u32(metricValid[0]));if(p.a==0u||p.b!=0u)atomicAdd(m[2],count);
}
)glsl";
const char* metricsFinishBody=R"glsl(
shared vec2 mfTot[128], mfMax[128], mfVal[128];
shared uint mfHas[128];
void main(){if(m[0]!=0u||m[92]==0u)return;uint lane=gl_LocalInvocationID.x;
 vec2 total=vec2(0.0),maximum=vec2(0.0),validCount=vec2(0.0);uint has=0u;
 for(uint tile=lane;tile<m[92];tile+=128u){uint at=m[91]+4u*tile;vec2 subtotal=readS(at),peak=readS(at+2u);
  total=ff_add(total,subtotal);if(has==0u||ff_lt(maximum,peak)){maximum=peak;has=1u;}validCount=ff_add(validCount,peak);}
 mfTot[lane]=total;mfMax[lane]=maximum;mfVal[lane]=validCount;mfHas[lane]=has;
 memoryBarrierShared();barrier();
 for(uint s=64u;s>0u;s>>=1u){
  if(lane<s){
   mfTot[lane]=ff_add(mfTot[lane],mfTot[lane+s]);
   mfVal[lane]=ff_add(mfVal[lane],mfVal[lane+s]);
   if(mfHas[lane+s]!=0u&&(mfHas[lane]==0u||ff_lt(mfMax[lane],mfMax[lane+s]))){mfMax[lane]=mfMax[lane+s];mfHas[lane]=1u;}
  }
  memoryBarrierShared();barrier();
 }
 if(lane==0u){
  vec2 tot=mfTot[0],mx=mfMax[0],vc=mfVal[0];
  if(p.a!=0u){writeD(m[56]+2u*(p.a-1u),vc.x>0.0?ff_div(tot,vc):vec2(0.0));return;}
  vec2 noise=ff_div(tot,ff_mul(ff_from_u32(m[32]),ff_from_u32(m[33])));vec2 peak=ff_sub(mx,noise);
  if(!finiteD(tot)||!finiteD(noise)||!finiteD(peak)){reject(203u);return;}
  writeD(64u,noise);writeD(66u,peak);
 }
}
)glsl";
const char* displayBody=R"glsl(
uint displayCell(){uint i=indexOf();if(i>=m[34]||m[0]!=0u)return 0u;vec2 noise=readD(64u);
 if(p.a==0u||p.a==2u){
  uvec4 fb=fused[i];vec2 fx=ff_from_f64_bits(fb.xy),fy=ff_from_f64_bits(fb.zw);
  if(p.a==2u&&(!(fx.x>0.0)||!finiteD(fx)||!finiteD(fy)||!finiteD(noise))){writeSNaN(m[38]+2u*i);return 0u;}
  vec2 snr=ff_sub(readS(m[36]+2u*i),noise);
  if(!finiteD(snr)){reject(204u);return 0u;}writeS(m[38]+2u*i,snr);return 0u;}
 else {
  vec2 value=p.a==3u?ff_sqrt(readS(m[37]+2u*i)):ff_sub(readS(m[36]+2u*i),noise);if(!finiteD(value)){reject(204u);return 0u;}writeS(m[37]+2u*i,value);
  return 1u;}
}
shared uint displayOk[128];
void main(){uint lane=gl_LocalInvocationID.x;displayOk[lane]=displayCell();
 if(p.a!=0u&&p.a!=2u){barrier();
  for(uint stride=64u;stride>0u;stride>>=1u){if(lane<stride)displayOk[lane]+=displayOk[lane+stride];barrier();}
  if(lane==0u&&displayOk[0]!=0u)atomicAdd(m[3],displayOk[0]);}
}
)glsl";
const char* cfarBody=R"glsl(
uvec2 detectorPowerBits(uint i){return p.a==0u?uvec2(s[m[37]+2u*i],s[m[37]+2u*i+1u]):bankPowerBits(p.a,i);}
vec2 detectorPower(uint i){return ff_from_f64_bits(detectorPowerBits(i));}
void cfarCell(inout uvec4 counts){uint i=indexOf();if(i>=m[34]||m[0]!=0u)return;uint pass=p.c!=0u?p.a:0u;
 if(p.b!=0u){s[bankFlags(pass,i)]=pass==0u?s[m[39]+i]&0xffffff00u:0u;s[bankKeep(pass,i)]=0u;}
 uint row=i/m[33],column=i%m[33];counts.x=1u;
 if(ff_lt(ff_abs(dopplerAt(row)),readD(52u))||ff_lt(delayAt(column),ff_from_i32(int(m[51]))))return;
 uint at=m[46]+m[84]*column,n=m[at+4u];if(n==0u)return;counts.y=n;uvec2 cutBits=detectorPowerBits(i);vec2 cut=ff_from_f64_bits(cutBits);if(!finiteD(cut)||(p.a!=0u&&cut.x<0.0))return;
 vec2 trainSum=vec2(0.0);
 if((m[78]&2u)!=0u){
  float trainF=0.0;for(uint j=m[at];j<m[at+1u];++j){float value=f32_from_f64_bits(detectorPowerBits(row*m[33]+j));if(p.a!=0u&&(isnan(value)||isinf(value)||value<0.0)){--n;continue;}trainF+=value;}
  for(uint j=m[at+2u];j<m[at+3u];++j){float value=f32_from_f64_bits(detectorPowerBits(row*m[33]+j));if(p.a!=0u&&(isnan(value)||isinf(value)||value<0.0)){--n;continue;}trainF+=value;}
  if(n==0u)return;
  trainSum=ff_from_f32(trainF);
 }else{
  for(uint j=m[at];j<m[at+1u];++j){vec2 value=detectorPower(row*m[33]+j);if(p.a!=0u&&(!finiteD(value)||value.x<0.0)){--n;continue;}trainSum=ff_add(trainSum,value);}
  for(uint j=m[at+2u];j<m[at+3u];++j){vec2 value=detectorPower(row*m[33]+j);if(p.a!=0u&&(!finiteD(value)||value.x<0.0)){--n;continue;}trainSum=ff_add(trainSum,value);}
  if(n==0u)return;
 }
 vec2 train=ff_div(trainSum,ff_from_u32(n));uint alphaIndex=p.a==0u?0u:p.a-1u;
 uint alphaWord=at+6u+2u*alphaIndex;
 if(n!=m[at+4u]){if(m[54]==0u||n>=m[55]){reject(205u);return;}alphaWord=m[54]+2u*(alphaIndex*m[55]+n);}
 uvec2 alphaBits=uvec2(m[alphaWord],m[alphaWord+1u]);vec2 alpha=ff_from_f64_bits(alphaBits);
 vec2 threshold=ff_mul(alpha,train);
 if(!finiteD(train)||!finiteD(threshold)){reject(205u);return;}
 if(p.a==0u&&m[74]==2u&&m[28]==0u)return;
 if(m[59]!=0u)counts.z=1u;
 bool cfarPassed=(train.x==1.0&&train.y==0.0&&(cutBits.y&0x80000000u)==0u&&(alphaBits.y&0x80000000u)==0u)?(cutBits.y>alphaBits.y||(cutBits.y==alphaBits.y&&cutBits.x>alphaBits.x)):ff_gt(cut,threshold);
 if(cfarPassed){uint previous=atomicOr(s[bankFlags(pass,i)],1u|(p.a==0u?(m[74]==2u?(m[76]!=0u||m[93]!=0u?16u:8u):0u):bankFlag(p.a)));if((previous&1u)==0u)counts.w=1u;
  uint record=bankRecord(pass,i);writeS(record,delayAt(column));writeS(record+2u,dopplerAt(row));writeS(record+4u,bankSnr(pass,i));}
}
// Integer-only coverage reduction:
shared uvec4 cfarCounts[128];
void main(){uvec4 counts=uvec4(0u);cfarCell(counts);uint lane=gl_LocalInvocationID.x;
 cfarCounts[lane]=counts;barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){if(lane<stride)cfarCounts[lane]+=cfarCounts[lane+stride];barrier();}
 if(lane==0u){uvec4 ids=uvec4(4u,5u,63u,6u);
  for(uint field=0u;field<4u;++field)if(cfarCounts[0][field]!=0u)atomicAdd(m[ids[field]],cfarCounts[0][field]);}
}
)glsl";
const char* refineBody=R"glsl(
shared uint sh_active[128];
shared uint sh_activeCount;
shared vec4 sh_cov[64];
shared vec4 sh_inv[64];
shared vec4 sh_mult[8];
shared vec2 sh_values[8];
shared vec4 sh_filtered[8];
shared float sh_scores[512];
shared float sh_redVal[128];
shared uint sh_redIdx[128];
shared uint sh_adaptive;
shared uint sh_abort;
shared uint sh_samples;
shared uint sh_choice;
shared uint sh_valuesOk;
shared uint sh_filteredOk;
shared int sh_expT;
shared float sh_invT;
shared vec2 sh_load;
shared vec2 sh_denomS;
shared vec4 sh_divisor;
vec2 cmul(vec2 a,vec2 b){return vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);}
bool finiteF(vec2 value){return !any(isnan(value))&&!any(isinf(value));}
bool finiteZ(vec4 value){return cff_finite(value);}
float beamScoreShared(uint beam,uint channels,bool adaptive){
 float modelPower=0.0;for(uint c=0u;c<channels;++c){vec2 w=refineWeights[beam*channels+c];
  if(!finiteF(w))return -2.0;modelPower+=dot(w,w);}
 if(isnan(modelPower)||isinf(modelPower))return -2.0;if(!(modelPower>1e-20))return -1.0;
 if(sh_valuesOk==0u)return -2.0;
 if(!adaptive){vec2 numerator=vec2(0.0);for(uint c=0u;c<channels;++c)numerator+=cmul(refineWeights[beam*channels+c],sh_values[c]);
  float power=dot(numerator,numerator);return isnan(power)||isinf(power)?-2.0:power;}
 if(sh_filteredOk==0u)return -2.0;
 vec4 numerator=cff_zero(),denominator=cff_zero();
 for(uint c=0u;c<channels;++c)numerator=cff_madd_f32_def(numerator,sh_filtered[c],refineWeights[beam*channels+c]);
 numerator=cff_renorm(numerator);
 for(uint a=0u;a<channels;++a){vec4 z=cff_zero();
  for(uint b=0u;b<channels;++b){vec2 w=refineWeights[beam*channels+b];z=cff_madd_f32_def(z,sh_inv[a*8u+b],vec2(w.x,-w.y));}
  z=cff_renorm(z);
  denominator=cff_madd_f32_def(denominator,z,refineWeights[beam*channels+a]);}
 denominator=cff_renorm(denominator);
 if(!finiteZ(numerator)||!finiteZ(denominator)||!(denominator.x>0.0))return -2.0;
 vec2 square=cff_norm2(numerator);float power=ff_div(square,denominator.xy).x;
 return isnan(power)||isinf(power)?-2.0:power;
}
bool excluded(uint beam,uint selected,uint fine,uint radius){uint d=beam>selected?beam-selected:selected-beam;return min(d,fine-d)<=radius;}
void reduceMaxScore(uint lane,float localVal,uint localIdx){
 barrier();sh_redVal[lane]=localVal;sh_redIdx[lane]=localIdx;barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){
  if(lane<stride){
   float ov=sh_redVal[lane+stride];uint oi=sh_redIdx[lane+stride];
   float cv=sh_redVal[lane];uint ci=sh_redIdx[lane];
   if(ov>cv||(ov>-1.0&&ov==cv&&oi<ci)){sh_redVal[lane]=ov;sh_redIdx[lane]=oi;}
  }
  barrier();
 }
}
void refineCell(uint i,uint lane){
 if(s[m[40]+i]==0u)return;
 if(lane==0u){
  atomicAdd(m[15],1u);
  s[m[86]+i]=0u;
  sh_abort=0u;sh_adaptive=m[87]==1u?1u:0u;sh_invT=1.0;sh_expT=0;sh_samples=0u;
  sh_valuesOk=1u;sh_filteredOk=1u;
 }
 if(lane<64u){sh_cov[lane]=cff_zero();sh_inv[lane]=cff_zero();}
 barrier();
 uint source=(s[m[41]+i]-1u)%m[34];
 uint row=source/m[33],column=source%m[33],channels=m[82],fine=m[83];
 uint shifted=(row+m[32]/2u+1u)%m[32];
 if(m[87]==1u){
  int training=int(m[89]),guard=int(m[88]);
  uint span=uint(2*training+1),totalPts=span*span;
  float localMax=0.0;
  for(uint pt=lane;pt<totalPts;pt+=128u){
   int dr=int(pt/span)-training,dc=int(pt%span)-training;
   if(abs(dr)<=guard&&abs(dc)<=guard)continue;
   int rr=int(row)+dr,cc=int(column)+dc;
   if(rr<0||cc<0||rr>=int(m[32])||cc>=int(m[33]))continue;
   uint sh=(uint(rr)+m[32]/2u+1u)%m[32];
   uint baseIdx=uint(cc)*m[32]+sh;
   for(uint c=0u;c<channels;++c){
    vec2 value=channelMaps[c*m[34]+baseIdx];
    if(!finiteF(value))atomicOr(sh_abort,1u);
    else localMax=max(localMax,max(abs(value.x),abs(value.y)));
   }
  }
  sh_redVal[lane]=localMax;barrier();
  for(uint stride=64u;stride>0u;stride>>=1u){if(lane<stride)sh_redVal[lane]=max(sh_redVal[lane],sh_redVal[lane+stride]);barrier();}
  if(lane==0u){
   int expT=0;float invT=1.0;
   if(sh_redVal[0]>1e6){frexp(sh_redVal[0],expT);invT=ldexp(1.0,-expT);}
   sh_expT=expT;sh_invT=invT;
  }
  barrier();
  if(sh_abort!=0u)return;
  if(lane<64u){
   uint a=lane>>3u,b=lane&7u;
   if(a<channels&&b<channels){
    vec4 acc=cff_zero();uint samp=0u;float invT=sh_invT;
    for(int dr=-training;dr<=training;++dr)for(int dc=-training;dc<=training;++dc){
     if(abs(dr)<=guard&&abs(dc)<=guard)continue;
     int rr=int(row)+dr,cc=int(column)+dc;
     if(rr<0||cc<0||rr>=int(m[32])||cc>=int(m[33]))continue;
     uint sh=(uint(rr)+m[32]/2u+1u)%m[32];
     uint cellIdx=uint(cc)*m[32]+sh;
     vec2 va=channelMaps[a*m[34]+cellIdx]*invT;
     vec2 vb=channelMaps[b*m[34]+cellIdx]*invT;
     acc=cff_madd_conj_f32_f32(acc,va,vb);
     samp++;
    }
    sh_cov[lane]=acc;
    if(lane==0u)sh_samples=samp;
   }
  }
  barrier();
  if(lane==0u){
   vec2 trace=vec2(0.0);for(uint c=0u;c<channels;++c)trace=ff_add(trace,sh_cov[c*8u+c].xy);
   vec2 denomSC=ff_max(ff_from_u32(sh_samples*channels),vec2(1.0,0.0));
   int expT=sh_expT;
   vec2 minLoad=expT>0?vec2(expT>40?0.0:ldexp(1e-12,-2*expT),0.0):vec2(1e-12,0.0);
   vec2 load=ff_max(ff_mul_f32(ff_div(trace,denomSC),uintBitsToFloat(m[90])),minLoad);
   if(!finiteD(trace)||!finiteD(load))sh_abort=1u;
   sh_load=load;sh_denomS=ff_max(ff_from_u32(sh_samples),vec2(1.0,0.0));
  }
  barrier();
  if(sh_abort!=0u)return;
  if(lane<64u){
   uint a=lane>>3u,b=lane&7u;
   if(a<channels&&b<channels){
    vec4 v=cff_div_real(sh_cov[lane],sh_denomS);
    if(a==b){v.xy=ff_add(v.xy,sh_load);sh_inv[lane]=vec4(1.0,0.0,0.0,0.0);}
    sh_cov[lane]=v;
   }
  }
  barrier();
  for(uint pivot=0u;pivot<channels;++pivot){
   if(sh_adaptive==0u)break;
   if(lane==0u){
    uint choice=pivot;vec2 magnitude=cff_norm2(sh_cov[pivot*8u+pivot]);
    if(!finiteD(magnitude)){sh_abort=1u;}
    else{
     for(uint r=pivot+1u;r<channels;++r){
      vec2 candidate=cff_norm2(sh_cov[r*8u+pivot]);
      if(!finiteD(candidate)){sh_abort=1u;break;}
      if(ff_gt(candidate,magnitude)){magnitude=candidate;choice=r;}
     }
     if(sh_abort==0u&&!ff_gt(magnitude,vec2(1e-20,0.0)))sh_adaptive=0u;
    }
    sh_choice=choice;
   }
   barrier();
   if(sh_abort!=0u)return;
   if(sh_adaptive==0u)break;
   if(sh_choice!=pivot){
    if(lane<channels){
     uint pAt=pivot*8u+lane,cAt=sh_choice*8u+lane;
     vec4 q=sh_cov[pAt];sh_cov[pAt]=sh_cov[cAt];sh_cov[cAt]=q;
     q=sh_inv[pAt];sh_inv[pAt]=sh_inv[cAt];sh_inv[cAt]=q;
    }
    barrier();
   }
   if(lane==0u)sh_divisor=sh_cov[pivot*8u+pivot];
   barrier();
   if(lane<channels){
    uint pAt=pivot*8u+lane;
    sh_cov[pAt]=cff_div(sh_cov[pAt],sh_divisor);
    sh_inv[pAt]=cff_div(sh_inv[pAt],sh_divisor);
   }
   barrier();
   if(lane<channels)sh_mult[lane]=sh_cov[lane*8u+pivot];
   barrier();
   if(lane<64u){
    uint r=lane>>3u,c=lane&7u;
    if(r<channels&&c<channels&&r!=pivot){
     vec4 multiplier=sh_mult[r];uint pAt=pivot*8u+c;
     sh_cov[lane]=cff_sub(sh_cov[lane],cff_mul(multiplier,sh_cov[pAt]));
     sh_inv[lane]=cff_sub(sh_inv[lane],cff_mul(multiplier,sh_inv[pAt]));
    }
   }
   barrier();
   if(lane<64u){
    uint r=lane>>3u,c=lane&7u;
    if(r<channels&&c<channels&&(!finiteZ(sh_cov[lane])||!finiteZ(sh_inv[lane])))atomicOr(sh_abort,1u);
   }
   barrier();
   if(sh_abort!=0u)return;
  }
 }
 if(lane<channels){
  vec2 val=channelMaps[lane*m[34]+column*m[32]+shifted];
  sh_values[lane]=val;
  if(!finiteF(val))atomicAnd(sh_valuesOk,0u);
 }
 barrier();
 bool adaptive=sh_adaptive!=0u;
 if(adaptive&&sh_valuesOk!=0u&&lane<channels){
  vec4 f=cff_zero();float invT=sh_invT;
  for(uint b=0u;b<channels;++b)f=cff_add(f,cff_mul(sh_inv[lane*8u+b],cff_from_vec2(sh_values[b]*invT)));
  sh_filtered[lane]=f;
  if(!finiteZ(f))atomicAnd(sh_filteredOk,0u);
 }
 barrier();
 float localBest=-1.0;uint localBestBeam=0xffffffffu;
 for(uint beam=lane;beam<fine;beam+=128u){
  float power=beamScoreShared(beam,channels,adaptive);
  if(power<-1.0)atomicOr(sh_abort,1u);
  if(fine<=512u)sh_scores[beam]=power;
  if(power>localBest||(power>-1.0&&power==localBest&&beam<localBestBeam)){localBest=power;localBestBeam=beam;}
 }
 barrier();
 if(sh_abort!=0u)return;
 reduceMaxScore(lane,localBest,localBestBeam);
 float best=sh_redVal[0];uint bestBeam=sh_redIdx[0]==0xffffffffu?0u:sh_redIdx[0];
 if(!(best>0.0)||isnan(best)||isinf(best))return;
 float localSecond=-1.0;uint localSecondBeam=0xffffffffu;
 if(fine>0u){
  for(uint beam=lane;beam<fine;beam+=128u){
   if(excluded(beam,bestBeam,fine,m[85]))continue;
   float power=fine<=512u?sh_scores[beam]:beamScoreShared(beam,channels,adaptive);
   if(power>localSecond||(power>-1.0&&power==localSecond&&beam<localSecondBeam)){localSecond=power;localSecondBeam=beam;}
  }
 }
 reduceMaxScore(lane,localSecond,localSecondBeam);
 float second=sh_redVal[0];uint secondBeam=sh_redIdx[0]==0xffffffffu?0u:sh_redIdx[0];
 float localThird=-1.0;uint localThirdBeam=0xffffffffu;
 if(fine>0u){
  for(uint beam=lane;beam<fine;beam+=128u){
   if(excluded(beam,bestBeam,fine,m[85])||excluded(beam,secondBeam,fine,m[85]))continue;
   float power=fine<=512u?sh_scores[beam]:beamScoreShared(beam,channels,adaptive);
   if(power>localThird||(power>-1.0&&power==localThird&&beam<localThirdBeam)){localThird=power;localThirdBeam=beam;}
  }
 }
 reduceMaxScore(lane,localThird,localThirdBeam);
 float third=sh_redVal[0];uint thirdBeam=sh_redIdx[0]==0xffffffffu?0u:sh_redIdx[0];
 if(lane==0u){
  float scaleB=best>1e20?1e-20:(best<1e-20?1e20:1.0);float nb=best*scaleB;
  uint ratio2=second>0.0?uint(clamp(floor(31.0*((second*scaleB)/nb)+0.5),0.0,31.0)):0u;
  uint ratio3=third>0.0?uint(clamp(floor(31.0*((third*scaleB)/nb)+0.5),0.0,31.0)):0u;
  uint secondCode=second>0.0?secondBeam+1u:0u,thirdCode=third>0.0?thirdBeam+1u:0u;
  s[m[86]+i]=0x80000000u|(bestBeam+1u)|(secondCode<<7u)|(thirdCode<<14u)|(ratio2<<21u)|(ratio3<<26u);
 }
}
void main(){
 if(m[0]!=0u||m[78]==0u)return;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint totalWgs=(m[34]+127u)/128u;
 if(wg>=totalWgs)return;
 uint lane=gl_LocalInvocationID.x;
 if(p.d!=0){
  uint cap=uint(p.d),survBase=5u*m[34];
  if((s[survBase+9u]&2u)==0u&&s[survBase+8u]<=cap){
   uint mk=s[survBase+8u];
   for(uint idx=wg;idx<mk;idx+=totalWgs){
    uint cell=s[survBase+16u+5u*cap+idx];
    refineCell(cell,lane);
    barrier();
   }
   return;
  }
 }
 uint cell=wg*128u+lane;
 if(lane==0u)sh_activeCount=0u;
 barrier();
 if(cell<m[34]&&s[m[40]+cell]!=0u){
  uint slot=atomicAdd(sh_activeCount,1u);
  sh_active[slot]=cell;
 }
 barrier();
 uint count=sh_activeCount;
 for(uint k=0u;k<count;++k){
  refineCell(sh_active[k],lane);
  barrier();
 }
}
)glsl";
const char* centroidBody=R"glsl(
bool finiteRecord(uint at){return finiteD(readS(at))&&finiteD(readS(at+2u))&&finiteD(readS(at+4u));}
void main(){uint i=indexOf();if(i>=p.count||m[0]!=0u)return;
 if(p.a==0u&&p.d!=0){uint cap=uint(p.d),survBase=5u*m[34],n=s[survBase+(p.b-1u)];
  if(n<=cap){if(i>=n)return;i=s[survBase+16u+(p.b-1u)*cap+i];}}
 if(p.a==0u&&(s[bankFlags(p.b,i)]&1u)==0u)return;s[bankKeep(p.b,i)]=0u;uint record=bankRecord(p.b,i);
 if(!finiteRecord(record))return;atomicAdd(m[7],1u);vec2 centreSnr=readS(record+4u);bool retain=true;
 if(p.a==0u){uint row=i/m[33],column=i%m[33],rb=m[47]+2u*row,cb=m[48]+2u*column;
  for(uint r=m[rb];r<m[rb+1u]&&retain;++r)for(uint c=m[cb];c<m[cb+1u];++c){
   uint other=r*m[33]+c;if(other!=i&&(s[bankFlags(p.b,other)]&1u)!=0u&&ff_lt(centreSnr,readS(bankRecord(p.b,other)+4u))){retain=false;break;}}}
 else {vec2 delay=readS(record),doppler=readS(record+2u);
  vec2 lowDelay=ff_sub(delay,readD(68u)),highDelay=ff_add(delay,readD(68u)),lowDoppler=ff_sub(doppler,readD(70u)),highDoppler=ff_add(doppler,readD(70u));
  for(uint j=0u;j<p.count;++j){uint other=m[42]+6u*j;if(i==j||!finiteRecord(other))continue;
   vec2 d=readS(other),v=readS(other+2u);if(ff_gt(d,lowDelay)&&ff_lt(d,highDelay)&&ff_gt(v,lowDoppler)&&ff_lt(v,highDoppler)&&ff_lt(centreSnr,readS(other+4u))){retain=false;break;}}}
 if(retain){s[bankKeep(p.b,i)]=1u;atomicAdd(m[8],1u);}
}
)glsl";
const char* interpolationBody=R"glsl(
bool cellUsableAndSnr(uint idx,out vec2 snrOut){
 if(p.b==0u){
  uvec4 fb=fused[idx];vec2 fx=ff_from_f64_bits(fb.xy),fy=ff_from_f64_bits(fb.zw);
  if(!((m[74]==2u?readS(m[37]+2u*idx).x>0.0:fx.x>0.0)&&finiteD(fx)&&finiteD(fy)))return false;
  snrOut=readS(m[38]+2u*idx);
  return finiteD(snrOut);
 }
 vec2 power=(m[78]&2u)!=0u?ff_from_f32(bankPower32(p.b,idx)):bankPower(p.b,idx);
 if(!finiteD(power)||!(power.x>0.0))return false;
 vec2 amplitude=ff_sqrt(power);
 vec2 level=ff_le(amplitude,vec2(1e-30,0.0))?vec2(-300.0,0.0):ff_mul_f32(positiveLog10(amplitude),10.0);
 snrOut=ff_sub(level,readD(m[56]+2u*(p.b-1u)));
 return finiteD(snrOut);
}
bool fit(vec2 left,vec2 centre,vec2 right,out vec2 offset,out vec2 peak){
 vec2 denominator=ff_mul_f32(ff_add(ff_sub(left,ff_mul_f32(centre,2.0)),right),2.0);
 if(!finiteD(denominator)||ff_lt(ff_abs(denominator),vec2(1e-12,0.0)))return false;
 vec2 fittedOffset=ff_div(ff_sub(left,right),denominator);offset=fittedOffset;if(!finiteD(offset)||ff_gt(ff_abs(offset),vec2(1.0,0.0)))return false;
 vec2 fittedPeak=ff_sub(centre,ff_mul_f32(ff_mul(ff_sub(left,right),offset),0.25));peak=fittedPeak;return finiteD(peak);
}
void main(){uint i=indexOf();if(i>=p.count||m[0]!=0u)return;
 if(p.a==0u&&p.d!=0){uint cap=uint(p.d),survBase=5u*m[34],n=s[survBase+(p.b-1u)];
  if(n<=cap){if(i>=n)return;i=s[survBase+16u+(p.b-1u)*cap+i];}}
 if(s[bankKeep(p.b,i)]==0u)return;
 uint record=bankRecord(p.b,i);vec2 delay=readS(record),doppler=readS(record+2u),snr=readS(record+4u);
 if(!finiteD(delay)||!finiteD(doppler)||!finiteD(snr)){s[bankKeep(p.b,i)]=0u;return;}
 atomicAdd(m[9],1u);s[bankFlags(p.b,i)]|=2u;
 uint row=i/m[33],column=i%m[33];bool known=true;
 if(p.a!=0u){row=m[32];column=m[33];for(uint r=0u;r<m[32];++r)if(ff_eq(doppler,dopplerAt(r))){row=r;break;}
  for(uint c=0u;c<m[33];++c)if(ff_eq(delay,delayAt(c))){column=c;break;}known=row<m[32]&&column<m[33];}
 uint cell=known?row*m[33]+column:0u;
 vec2 fittedDelay=delay,fittedDoppler=doppler,delayPeak=snr,dopplerPeak=snr;bool nonPeak=false;
 uint axisLimit=min(2u,m[32]+2u);
 for(uint axis=0u;axis<axisLimit;++axis){
  if(nonPeak||!known)break;
  bool doAxis=axis==0u?((m[50]&1u)!=0u&&column>0u&&column+1u<m[33]):((m[50]&2u)!=0u&&row>0u&&row+1u<m[32]);
  if(!doAxis)continue;
  uint stride=axis==0u?1u:m[33];
  uint idxs[3]=uint[3](cell-stride,cell,cell+stride);
  vec2 vals[3];
  bool ok=true;
  uint kLimit=min(3u,m[32]+m[33]+3u);
  for(uint k=0u;k<kLimit;++k){if(!cellUsableAndSnr(idxs[k],vals[k])){ok=false;break;}}
  if(!ok)continue;
  vec2 left=vals[0],centre=vals[1],right=vals[2],offset,peak;
  if(ff_lt(centre,left)||ff_lt(centre,right))nonPeak=true;
  else if(fit(left,centre,right,offset,peak)){
   if(axis==0u){fittedDelay=ff_add(delay,offset);delayPeak=peak;}
   else{fittedDoppler=ff_add(doppler,ff_mul(ff_sub(dopplerAt(row+1u),doppler),offset));dopplerPeak=peak;}
  }
 }
 if(nonPeak){s[bankKeep(p.b,i)]=0u;atomicAdd(m[10],1u);return;}
 vec2 finalSnr=ff_max(ff_max(delayPeak,dopplerPeak),snr);
 if(!finiteD(fittedDelay)||!finiteD(fittedDoppler)||!finiteD(finalSnr)){reject(206u);return;}
 uint at=record;writeS(at,fittedDelay);writeS(at+2u,fittedDoppler);writeS(at+4u,finalSnr);s[bankFlags(p.b,i)]|=4u;
}
)glsl";
const char* gridKeyAndNeighborhood=R"glsl(
uint lowerRow(vec2 value){uint lo=0u,hi=m[32];while(lo<hi){uint mid=lo+(hi-lo)/2u;
 if(ff_lt(dopplerAt(mid),value))lo=mid+1u;else hi=mid;}return lo;}
uint candidateKeyAtBits(uvec2 delayBits,vec2 doppler){
 int roundedDelay;
 if(!f64_bits_llround(delayBits,roundedDelay))return 0xffffffffu;
 int col=roundedDelay-int(m[m[45]]);
 if(col<0||uint(col)>=m[33])return 0xffffffffu;
 uint row=lowerRow(doppler);if(row==m[32])row=m[32]-1u;
 else if(row>0u&&ff_le(ff_abs(ff_sub(doppler,dopplerAt(row-1u))),ff_abs(ff_sub(dopplerAt(row),doppler))))--row;
 return row*m[33]+uint(col);}
uint candidateKeyAt(vec2 delay,vec2 doppler){
 return candidateKeyAtBits(f64_bits_from_ff(delay),doppler);}
uvec4 candidateBounds(vec4 center,vec4 radius){
 uint first=lowerRow(ff_sub(center.zw,radius.zw));if(first>0u)--first;
 uint last=min(m[32],lowerRow(ff_add(center.zw,radius.zw))+1u);
 vec2 origin=delayAt(0u),n=ff_from_u32(m[33]);
 vec2 loCol=ff_sub(ff_floor(ff_sub(ff_sub(center.xy,radius.xy),origin)),vec2(1.0,0.0));
 vec2 hiCol=ff_add(ff_ceil(ff_sub(ff_add(center.xy,radius.xy),origin)),vec2(2.0,0.0));
 uint left=uint(ff_clamp(loCol,vec2(0.0),n).x);
 uint right=uint(ff_clamp(hiCol,vec2(0.0),n).x);
 return uvec4(first,last,left,right);}
bool insideCentroid(vec4 center,vec4 other,vec4 radius){
 return ff_gt(other.xy,ff_sub(center.xy,radius.xy))&&ff_lt(other.xy,ff_add(center.xy,radius.xy))&&
        ff_gt(other.zw,ff_sub(center.zw,radius.zw))&&ff_lt(other.zw,ff_add(center.zw,radius.zw));}
)glsl";
const char* temporalMergeBody=R"glsl(
uint candidateKey(uint record){return candidateKeyAtBits(uvec2(s[record],s[record+1u]),readS(record+2u));}
uint encodedRecord(uint code){uint at=code-1u;return bankRecord(at/m[34]+1u,at%m[34]);}
void main(){uint i=indexOf();if(i>=m[34]||m[0]!=0u)return;
 if(p.a==0u){
  if(p.d!=0){uint cap=uint(p.d),survBase=5u*m[34];
   if((s[survBase+9u]&1u)==0u){
    uint currIdx=m[80]+1u,nCurr=s[survBase+currIdx];
    if(i>=nCurr)return;
    uint cell=s[survBase+16u+currIdx*cap+i];
    uint flags=s[m[39]+cell]&3u;
    s[m[39]+cell]=flags;
    if((flags&1u)!=0u)atomicAdd(m[61],1u);
    if((flags&2u)!=0u)atomicAdd(m[62],1u);
    return;
   }}
  uint flags=0u;for(uint pass=1u;pass<=m[80]+2u;++pass)flags|=s[bankFlags(pass,i)]&3u;
  s[m[39]+i]=(s[m[39]+i]&0xff00u)|flags;s[m[41]+i]=0u;
  if((flags&1u)!=0u)atomicAdd(m[61],1u);if((flags&2u)!=0u)atomicAdd(m[62],1u);return;}
 if(p.a==5u){
  if(p.d==0)return;
  uint cap=uint(p.d),survBase=5u*m[34];
  if((s[survBase+9u]&1u)!=0u)return;
  uint passes=m[80]+1u,offset=0u;
  for(uint pass=1u;pass<=passes;++pass){
   uint n=s[survBase+(pass-1u)];
   if(i<offset+n){
    uint cell=s[survBase+16u+(pass-1u)*cap+(i-offset)];
    uint bits=s[bankFlags(pass,cell)]&3u;
    if(bits!=0u){
     uint old=atomicOr(s[m[39]+cell],bits);
     if((old&1u)==0u&&(bits&1u)!=0u)atomicAdd(m[61],1u);
     if((old&2u)==0u&&(bits&2u)!=0u)atomicAdd(m[62],1u);
    }
    return;
   }
   offset+=n;
  }
  return;}
 if(p.a==1u){
  uint cap=uint(p.d),survBase=5u*m[34];
  if(p.d!=0){uint n=s[survBase+(p.b-1u)];
   if(n<=cap){if(i>=n)return;i=s[survBase+16u+(p.b-1u)*cap+i];}}
  uint keepVal=s[bankKeep(p.b,i)];
  if(p.d!=0&&currentPass(p.b))s[m[40]+i]=0u;
  if(keepVal==0u)return;
  uint record=bankRecord(p.b,i),key=candidateKey(record);
  if(key==0xffffffffu){reject(211u);return;}uint code=(p.b-1u)*m[34]+i+1u,prior=atomicAdd(s[m[41]+key],0u);
  for(uint iter=0u;iter<64u;++iter){if(prior!=0u){vec2 other=readS(encodedRecord(prior)+4u),value=readS(record+4u);
    if(!temporalCandidateBetter(currentPass(p.b),value,currentPass((prior-1u)/m[34]+1u),
      other,readD(96u),code<prior))return;}
   uint observed=atomicCompSwap(s[m[41]+key],prior,code);
   if(observed==prior){
    if(p.d!=0&&prior==0u){
     uint slot=atomicAdd(s[survBase+8u],1u);
     if(slot<cap)s[survBase+16u+5u*cap+slot]=key;
     else atomicOr(s[survBase+9u],2u);
    }
    return;}
   prior=observed;}
  reject(212u);return;}
 if(p.d!=0){uint cap=uint(p.d),survBase=5u*m[34];
  if((s[survBase+9u]&2u)==0u&&s[survBase+8u]<=cap){
   uint mk=s[survBase+8u];if(i>=mk)return;i=s[survBase+16u+5u*cap+i];}}
 if(p.a==2u){s[m[40]+i]=0u;uint code=s[m[41]+i];if(code==0u)return;uint pass=(code-1u)/m[34]+1u,source=(code-1u)%m[34],record=bankRecord(pass,source);
  for(uint k=0u;k<6u;++k)s[m[42]+6u*i+k]=s[record+k];
  uint motion=currentPass(pass)?0u:s[m[58]+(pass-1u)*m[34]+source];int dc=int(motion<<24u)>>24,dr=int(motion<<16u)>>24;
  int sourceDc=int(source%m[33])-int(i%m[33]),sourceDr=int(source/m[33])-int(i/m[33]);
  if(abs(sourceDc)>1||abs(sourceDr)>1){reject(211u);return;}
  uint sourceCode=1u+uint(sourceDc+1)+3u*uint(sourceDr+1);
  s[m[39]+i]=(s[m[39]+i]&3u)|4u|bankFlag(pass)|(m[75]==0u?0u:(uint(f32_from_f64_bits(fused[source].zw))+1u)<<8u)|((uint(dc+2)|(uint(dr+16)<<3u))<<17u)|(sourceCode<<26u);
  s[m[40]+i]=1u;return;}
 if(p.a==4u){if(s[m[40]+i]==0u)s[m[39]+i]&=~4u;return;}
 if((s[m[39]+i]&4u)==0u)return;uint record=m[42]+6u*i;
 vec2 delay=readS(record),doppler=readS(record+2u),snr=readS(record+4u),dd=readD(68u),dv=readD(70u);
 vec4 center=vec4(delay,doppler),radius=vec4(dd,dv);uvec4 bounds=candidateBounds(center,radius);
 for(uint r=bounds.x;r<bounds.y;++r)for(uint c=bounds.z;c<bounds.w;++c){uint j=r*m[33]+c;if(j==i||(s[m[39]+j]&4u)==0u)continue;
  uint other=m[42]+6u*j;
  if(insideCentroid(center,vec4(readS(other),readS(other+2u)),radius)&&
    temporalCandidateBetter((s[m[39]+j]&128u)!=0u,readS(other+4u),
      (s[m[39]+i]&128u)!=0u,snr,readD(96u),false)){s[m[40]+i]=0u;return;}}
}
)glsl";
const char* compactBody=R"glsl(
shared uint retained[128];
void main(){uint i=indexOf(),lane=gl_LocalInvocationID.x,tile=i/128u,tiles=(m[34]+127u)/128u;
 if(tile>=tiles||m[0]!=0u)return;
 bool retain=false;if(i<m[34])retain=p.a==0u?s[m[40]+i]!=0u:(s[m[39]+i]&p.a)!=0u;
 retained[lane]=retain?1u:0u;barrier();
 for(uint width=64u;width>0u;width>>=1u){if(lane<width)retained[lane]+=retained[lane+width];barrier();}
 if(lane==0u){s[m[43]+tile]=retained[0];atomicAdd(m[23],1u);}
}
)glsl";
const char* compactPrefixBody=R"glsl(
shared uint chunkSum[128];
void main(){if(gl_WorkGroupID.x!=0u||m[0]!=0u)return;
 uint lane=gl_LocalInvocationID.x,tiles=(m[34]+127u)/128u,perLane=(tiles+127u)/128u;
 uint start=lane*perLane,end=min(tiles,start+perLane),localSum=0u;
 for(uint t=start;t<end;++t)localSum+=s[m[43]+t];
 chunkSum[lane]=localSum;barrier();
 for(uint d=1u;d<128u;d<<=1u){uint add=lane>=d?chunkSum[lane-d]:0u;barrier();chunkSum[lane]+=add;barrier();}
 uint base=lane>0u?chunkSum[lane-1u]:0u;
 for(uint t=start;t<end;++t){uint amt=s[m[43]+t];s[m[43]+t]=base;base+=amt;}
 if(lane==0u){uint total=chunkSum[127];if(p.a==0u){m[11]=total;m[12]=m[34];}else m[14]=total;
  atomicAdd(m[24],tiles);atomicOr(m[26],1u<<p.a);}
}
)glsl";
const char* compactScatterBody=R"glsl(
shared uint prefix[128];
void main(){uint i=indexOf(),lane=gl_LocalInvocationID.x,tile=i/128u,tiles=(m[34]+127u)/128u;
 if(tile>=tiles||m[0]!=0u)return;
 bool retain=false;if(i<m[34])retain=p.a==0u?s[m[40]+i]!=0u:(s[m[39]+i]&p.a)!=0u;
 prefix[lane]=retain?1u:0u;barrier();
 for(uint distance=1u;distance<128u;distance<<=1u){uint addend=lane>=distance?prefix[lane-distance]:0u;
  barrier();prefix[lane]+=addend;barrier();}
 if(retain)s[m[41]+s[m[43]+tile]+prefix[lane]-1u]=i;
 if(lane==0u)atomicAdd(m[25],min(128u,m[34]-tile*128u));
}
)glsl";
const char* recordsBody=R"glsl(
void main(){uint i=indexOf();if(i>=(p.a==0u?m[11]:m[14])||m[0]!=0u)return;uint cell=s[m[41]+i],source=m[42]+6u*cell,target=m[43]+8u*i;
 vec2 delay=p.a==0u?readS(source):delayAt(cell%m[33]),doppler=p.a==0u?readS(source+2u):dopplerAt(cell/m[33]),snr=p.a==0u?readS(source+4u):readS(m[38]+2u*cell);
 vec2 km=ff_div_f32(ff_mul(delay,ff_div(ff_from_u32(299792458u),ff_from_u32(m[60]))),1000.0);
 if(!finiteD(km)){reject(207u);return;}
 if(p.a==0u){for(uint k=0u;k<6u;++k)s[target+k]=s[source+k];}
 else{writeS(target,delay);writeS(target+2u,doppler);writeS(target+4u,snr);}
 writeS(target+6u,km);
 atomicAdd(m[p.a==0u?13u:(p.a==1u?16u:17u)],1u);
}
)glsl";
const char* cfarTiledBody=R"glsl(
shared float tilePower[640];
shared uvec4 cfarTiledCounts[128];
void main(){
 if(m[0]!=0u)return;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint tilesPerRow=p.b;
 uint row=wg/tilesPerRow,tileCol=wg%tilesPerRow;
 if(row>=m[32])return;
 uint lane=gl_LocalInvocationID.x;
 uint cols=m[33],colBase=tileCol*128u,col=colBase+lane;
 uint pass=p.a,cells=m[34],rowBase=row*cols,i=rowBase+col;
 bool inRow=col<cols;
 uvec4 counts=uvec4(0u);
 if(inRow){
  s[bankFlags(pass,i)]=0u;
  s[bankKeep(pass,i)]=0u;
  counts.x=1u;
 }
 bool rowActive=!ff_lt(ff_abs(dopplerAt(row)),readD(52u));
 uint lastCol=min(colBase+127u,cols-1u);
 bool tileActive=rowActive&&!ff_lt(delayAt(lastCol),ff_from_i32(int(m[51])));
 if(tileActive){
  int radius=int(p.c);
  int tileStart=max(0,int(colBase)-radius);
  int tileEnd=min(int(cols),int(colBase)+128+radius);
  uint tileLen=uint(tileEnd-tileStart);
  uint powerBase=bankPower32Offset(pass)+rowBase+uint(tileStart);
  for(uint k=lane;k<tileLen;k+=128u){
   float v=uintBitsToFloat(s[powerBase+k]);
   tilePower[k]=(!isnan(v)&&!isinf(v)&&v>=0.0)?v:-1.0;
  }
  barrier();
  if(inRow&&!ff_lt(delayAt(col),ff_from_i32(int(m[51])))){
   uint at=m[46]+m[84]*col,n=m[at+4u];
   if(n!=0u){
    counts.y=n;
    float cutF=tilePower[int(col)-tileStart];
    if(cutF>=0.0){
     uint lb=uint(int(m[at])-tileStart),le=uint(int(m[at+1u])-tileStart);
     uint rb=uint(int(m[at+2u])-tileStart),re=uint(int(m[at+3u])-tileStart);
     float trainF=0.0;
     for(uint j=lb;j<le;++j){float v=tilePower[j];if(v<0.0){--n;continue;}trainF+=v;}
     for(uint j=rb;j<re;++j){float v=tilePower[j];if(v<0.0){--n;continue;}trainF+=v;}
     if(n!=0u){
      float train=trainF/float(n);
      uint alphaIndex=pass-1u;
      uint alphaWord=at+6u+2u*alphaIndex;
      bool badAlpha=false;
      if(n!=m[at+4u]){if(m[54]==0u||n>=m[55]){reject(205u);badAlpha=true;}else alphaWord=m[54]+2u*(alphaIndex*m[55]+n);}
      if(!badAlpha){
       uvec2 alphaBits=uvec2(m[alphaWord],m[alphaWord+1u]);
       float alphaF=f32_from_f64_bits(alphaBits);
       float threshold=alphaF*train;
       if(isnan(train)||isinf(train)||isnan(threshold)||isinf(threshold)){reject(205u);}
       else{
        if(m[59]!=0u)counts.z=1u;
        if(cutF>threshold){
         s[bankFlags(pass,i)]=1u|bankFlag(pass);
         counts.w=1u;
         uint record=bankRecord(pass,i);
         writeS(record,delayAt(col));writeS(record+2u,dopplerAt(row));writeS(record+4u,bankSnr(pass,i));
         uint cap=uint(p.d);
         if(cap!=0u){
          uint survBase=5u*cells;
          uint slot=atomicAdd(s[survBase+(pass-1u)],1u);
          if(slot<cap)s[survBase+16u+(pass-1u)*cap+slot]=i;
          else atomicOr(s[survBase+9u],1u);
         }
        }
       }
      }
     }
    }
   }
  }
 }
 cfarTiledCounts[lane]=counts;
 barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){if(lane<stride)cfarTiledCounts[lane]+=cfarTiledCounts[lane+stride];barrier();}
 if(lane==0u){uvec4 ids=uvec4(4u,5u,63u,6u);
  for(uint field=0u;field<4u;++field)if(cfarTiledCounts[0][field]!=0u)atomicAdd(m[ids[field]],cfarTiledCounts[0][field]);}
}
)glsl";
const char* tbdFused32Body=R"glsl(
bool angleCompatible(uint left,uint right){if(m[77]==0xffffffffu||m[75]==0u||left==0u||right==0u)return true;
 uint a=left-1u,b=right-1u,delta=a>b?a-b:b-a;return min(delta,m[75]-delta)<=m[77];}
shared float tbdShPower[160];
shared uint tbdShAngle[160];
void main(){
 if(m[0]!=0u||m[78]==0u)return;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint tilesPerRow=p.b;
 uint row=wg/tilesPerRow,tileCol=wg%tilesPerRow;
 if(row>=m[32])return;
 uint lane=gl_LocalInvocationID.x;
 uint cols=m[33],rows=m[32],cells=m[34];
 uint colBase=tileCol*128u,col=colBase+lane;
 bool inRow=col<cols;
 uint i=row*cols+col;
 uint ring=m[74],newest=m[79],available=newest+1u,limit=min(available,ring);
 uint banks=m[80],maxDc=m[76],maxDr=m[93];
 uint delayWidth=2u*maxDc+1u,dopplerWidth=2u*maxDr+1u,offTable=m[35];
 bool useAngle=m[77]!=0xffffffffu&&m[75]!=0u;
 uint slot0=newest%ring;
 float curVal=0.0;
 uint currentBeam=0u;
 bool curValid=false;
 if(inRow){
  curVal=history32[slot0*cells+i];
  curValid=!isnan(curVal)&&!isinf(curVal)&&curVal>=0.0;
  if(useAngle)currentBeam=angleHistory[slot0*cells+i];
  if(m[58]!=0u)s[m[58]+i]=0u;
  if(available>=2u){
   uint priorSlot=(newest+ring-1u)%ring;
   uint priorAt=priorSlot*cells+i;
   float priorVal=history32[priorAt];
   bool baseOk=!useAngle||angleCompatible(currentBeam,angleHistory[priorAt]);
   float base=baseOk?0.5*(curVal+priorVal):-1.0;
   if(base>=0.0&&isinf(base))reject(208u);
   s[i]=floatBitsToUint(base);
  }else{
   s[i]=0x7fc00000u;
  }
 }
 if(available<2u){
  if(inRow){
   for(uint bank=0u;bank<banks;++bank){
    s[(bank+1u)*cells+i]=0x7fc00000u;
    if(m[75]!=0u)tbdBanks[(bank+1u)*cells+i]=f64_bits_nan();
    if(m[58]!=0u)s[m[58]+(bank+1u)*cells+i]=0u;
   }
  }
  return;
 }
 float best2=-1.0,best4=-1.0,best8=-1.0;
 uint code2=0u,code4=0u,code8=0u;
 for(uint dpIdx=0u;dpIdx<dopplerWidth;++dpIdx){
  int dr=int(dpIdx)-int(maxDr);
  int rr1=int(row)-dr;
  if(rr1<0||rr1>=int(rows))continue;
  float sums[5];
  bool alive[5];
  for(uint k=0u;k<5u;++k){sums[k]=curVal;alive[k]=inRow&&curValid;}
  uint offBase=offTable+(row*dopplerWidth+dpIdx)*ring;
  for(uint age=1u;age<limit;++age){
   int rr=int(row)-dr*int(age);
   if(rr<0||rr>=int(rows))break;
   int offset=offTable==0u?0:int(m[offBase+age]);
   int maxReach=int(maxDc*age);
   int spanStart=max(0,int(colBase)-offset-maxReach);
   int spanEnd=min(int(cols),int(colBase)+128-offset+maxReach);
   uint spanLen=spanEnd>spanStart?uint(spanEnd-spanStart):0u;
   uint slot=slot0>=age?slot0-age:slot0+ring-age;
   uint rowOff=slot*cells+uint(rr)*cols+uint(spanStart);
   for(uint k=lane;k<spanLen;k+=128u){
    tbdShPower[k]=history32[rowOff+k];
    if(useAngle)tbdShAngle[k]=angleHistory[rowOff+k];
   }
   barrier();
   if(inRow){
    for(uint k=0u;k<delayWidth;++k){
     if(!alive[k])continue;
     int dc=int(k)-int(maxDc);
     int cc=int(col)-dc*int(age)-offset;
     if(cc<0||cc>=int(cols)){alive[k]=false;continue;}
     uint idx=uint(cc-spanStart);
     float val=tbdShPower[idx];
     bool ok=!isnan(val)&&!isinf(val)&&val>=0.0;
     if(ok&&useAngle)ok=angleCompatible(currentBeam,tbdShAngle[idx]);
     if(!ok){alive[k]=false;continue;}
     sums[k]+=val;
     uint length=age+1u;
     uint path=dpIdx*delayWidth+k;
     if(length==2u){float v=sums[k]*0.5;if(v>best2){best2=v;code2=path;}}
     else if(length==4u&&ring>=4u){float v=sums[k]*0.25;if(v>best4){best4=v;code4=path;}}
     else if(length==8u&&ring>=8u){float v=sums[k]*0.125;if(v>best8){best8=v;code8=path;}}
    }
   }
   barrier();
  }
 }
 if(inRow){
  float bVals[3]=float[3](best2,best4,best8);
  uint bCodes[3]=uint[3](code2,code4,code8);
  for(uint bank=0u;bank<banks;++bank){
   uint length=2u<<bank;
   if(available>=length){
    float cand=bVals[bank];
    s[(bank+1u)*cells+i]=floatBitsToUint(cand);
    if(m[75]!=0u)tbdBanks[(bank+1u)*cells+i]=f64_bits_from_f32(cand);
    if(m[58]!=0u){
     if(cand>=0.0){
      int dr=int(bCodes[bank]/delayWidth)-int(maxDr),dc=int(bCodes[bank]%delayWidth)-int(maxDc);
      s[m[58]+(bank+1u)*cells+i]=(uint(dc)&255u)|((uint(dr)&255u)<<8u);
     }else s[m[58]+(bank+1u)*cells+i]=0u;
    }
   }else{
    s[(bank+1u)*cells+i]=0x7fc00000u;
    if(m[75]!=0u)tbdBanks[(bank+1u)*cells+i]=f64_bits_nan();
    if(m[58]!=0u)s[m[58]+(bank+1u)*cells+i]=0u;
   }
  }
 }
}
)glsl";
const char* cfarSharedFfBody=R"glsl(
// Positive power-of-two shared training sum tree with two-sided strict
// separation bounds and exact ordered float-float repair (VW_OPT_CFAR_SHARED_SUM).
//
// Conditional roundoff derivation (per CFAR.md):
// 1. Tile safety & operand conversion: every cell in the zero-padded tile
//    [colBase - H, colBase + 128 + H) is converted with the exact original
//    ff_from_f64_bits(rawBits) and tested with the exact original FF validity
//    predicate (finiteD(v) && !(v.x < 0.0)), never relying on f32_from_f64_bits
//    validity equivalence (e.g., 0x1.fffffefffffffp+127 is finite in f32 but
//    (inf, -inf) in ff). Nonzero valid powers must satisfy 2^-48 <= v.x <= 2^48
//    with no negative-zero sign anomaly; invalid/negative cells on p.a == 0u
//    also mark the tile unsafe and force ordered FF repair.
// 2. Positive power-of-two sum tree (spans 1, 2, 4, ..., 64; zero subtractions,
//    hence zero prefix cancellation): sums high words v.x across disjoint
//    power-of-two blocks matching the clipped wings, while accumulating exact
//    valid count nValid in uint32 arithmetic.
// 3. Conditional error bound (under binary32 round-to-nearest, exact TwoSum /
//    QuickTwoSum / TwoProd in FMA or validated Dekker mode, and division error
//    <= 8u where u = 2^-24):
//    For nonzero inputs in [2^-48, 2^48], 1 <= alpha.x <= 1024, 2 <= nValid <= 74,
//    and wingSum > 0, all nonzero partial sums, means, and thresholds stay far
//    from FP32 subnormal/overflow and Dekker 4097*x limits (any residual flush
//    < 2^-126 is < 2^-69 of the smallest positive mean).
//    - Ordered FF sum high word is within (1 +- 12u)^74 of S = sum(v_j.x);
//      ff_div and ff_mul add at most 32u and 16u, putting the ordered FF
//      threshold high word within 0.000057 relative of V = S * alpha.x / n.
//    - The tree estimate P = wingSum * (alpha.x / float(nValid)) adds <= 24u
//      relative error versus V, and exact binary64 comparison in the
//      train == (1.0, 0.0) branch differs from high words by <= 2u.
//    - Strict two-sided tests cut.x < (1 - 2^-10) * P and
//      cut.x > (1 + 2^-10) * P (margin 0.0009765625) strictly dominate all
//      preceding errors.
// 4. Because cfarBody writes only binary pass/fail flags and bankSnr (which
//    depends only on bankPower and bank noise floor, not trainSum/train/threshold),
//    both strict reject and strict accept preserve bit-identical flags, records,
//    SNR, counters, and compaction order. All uncertain cells, exact/near ties,
//    nValid <= 1 or > 74, wingSum == 0, unsafe tiles, alpha outside [1, 1024],
//    and VW_OPT_CFAR_FORCE_REPAIR / VW_OPT_CFAR_SHADOW execute cfarExactRepair.
uvec2 detectorPowerBits(uint i){return p.a==0u?uvec2(s[m[37]+2u*i],s[m[37]+2u*i+1u]):bankPowerBits(p.a,i);}
vec2 detectorPower(uint i){return ff_from_f64_bits(detectorPowerBits(i));}
shared float shValA[640], shValB[640];
shared uint shCntA[640], shCntB[640];
shared uvec4 shCfarCounts[128];
shared uvec3 shCfarStats[128];
shared uint shTileAbort;
shared uint shTileUnsafe;

void cfarExactRepair(uint i,uint row,uint column,uint pass,uint at,inout uvec4 counts,bool shadowCheck,uint certDecision){
 uint n=m[at+4u];
 uvec2 cutBits=detectorPowerBits(i);vec2 cut=ff_from_f64_bits(cutBits);
 if(!finiteD(cut)||(p.a!=0u&&cut.x<0.0)){
  if(shadowCheck&&certDecision!=0u)reject(219u);
  return;
 }
 vec2 trainSum=vec2(0.0);
 for(uint j=m[at];j<m[at+1u];++j){vec2 value=detectorPower(row*m[33]+j);if(p.a!=0u&&(!finiteD(value)||value.x<0.0)){--n;continue;}trainSum=ff_add(trainSum,value);}
 for(uint j=m[at+2u];j<m[at+3u];++j){vec2 value=detectorPower(row*m[33]+j);if(p.a!=0u&&(!finiteD(value)||value.x<0.0)){--n;continue;}trainSum=ff_add(trainSum,value);}
 if(n==0u){
  if(shadowCheck&&(certDecision==1u||certDecision==2u))reject(219u);
  return;
 }
 if(shadowCheck&&certDecision==3u)reject(219u);
 vec2 train=ff_div(trainSum,ff_from_u32(n));uint alphaIndex=p.a==0u?0u:p.a-1u;
 uint alphaWord=at+6u+2u*alphaIndex;
 if(n!=m[at+4u]){if(m[54]==0u||n>=m[55]){if(shadowCheck&&certDecision!=0u)reject(219u);reject(205u);return;}alphaWord=m[54]+2u*(alphaIndex*m[55]+n);}
 uvec2 alphaBits=uvec2(m[alphaWord],m[alphaWord+1u]);vec2 alpha=ff_from_f64_bits(alphaBits);
 vec2 threshold=ff_mul(alpha,train);
 if(!finiteD(train)||!finiteD(threshold)){if(shadowCheck&&certDecision!=0u)reject(219u);reject(205u);return;}
 if(p.a==0u&&m[74]==2u&&m[28]==0u)return;
 if(m[59]!=0u)counts.z=1u;
 bool cfarPassed=(train.x==1.0&&train.y==0.0&&(cutBits.y&0x80000000u)==0u&&(alphaBits.y&0x80000000u)==0u)?(cutBits.y>alphaBits.y||(cutBits.y==alphaBits.y&&cutBits.x>alphaBits.x)):ff_gt(cut,threshold);
 if(shadowCheck){
  if((certDecision==1u&&cfarPassed)||(certDecision==2u&&!cfarPassed))reject(219u);
 }
 if(cfarPassed){uint previous=atomicOr(s[bankFlags(pass,i)],1u|(p.a==0u?(m[74]==2u?(m[76]!=0u||m[93]!=0u?16u:8u):0u):bankFlag(p.a)));if((previous&1u)==0u)counts.w=1u;
  uint record=bankRecord(pass,i);writeS(record,delayAt(column));writeS(record+2u,dopplerAt(row));writeS(record+4u,bankSnr(pass,i));}
}

void main(){
 uint lane=gl_LocalInvocationID.x;
 if(lane==0u){shTileAbort=atomicOr(m[0],0u);shTileUnsafe=0u;}
 barrier();
 if(shTileAbort!=0u)return;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint tilesPerRow=p.b;
 uint row=wg/tilesPerRow,tileCol=wg%tilesPerRow;
 if(row>=m[32])return;
 uint cols=m[33],colBase=tileCol*128u,col=colBase+lane;
 uint guard=p.c&0xffu;
 uint train=(p.c>>8u)&0xffu;
 uint H=guard+train;
 bool resetFlags=(p.c&0x10000u)!=0u;
 uint pass=(p.c&0x20000u)!=0u?p.a:0u;
 bool forceRepair=(p.c&0x40000u)!=0u;
 bool shadowMode=(p.c&0x80000u)!=0u;
 bool recordStats=(p.c&0x100000u)!=0u;
 uint rowBase=row*cols,i=rowBase+col;
 bool inRow=col<cols;
 uvec4 counts=uvec4(0u);
 uvec3 stat=uvec3(0u);
 if(inRow){
  if(resetFlags){s[bankFlags(pass,i)]=pass==0u?s[m[39]+i]&0xffffff00u:0u;s[bankKeep(pass,i)]=0u;}
  counts.x=1u;
 }
 bool rowActive=!ff_lt(ff_abs(dopplerAt(row)),readD(52u));
 uint lastCol=min(colBase+127u,cols-1u);
 bool tileActive=rowActive&&!ff_lt(delayAt(lastCol),ff_from_i32(int(m[51])));
 uint tileUnsafeFlag=0u;
 if(tileActive){
  uint tileN=128u+2u*H;
  int tileStart=int(colBase)-int(H);
  uint localUnsafe=0u;
  for(uint k=lane;k<tileN;k+=128u){
   int cj=tileStart+int(k);
   if(cj<0||cj>=int(cols)){
    shValA[k]=0.0;shCntA[k]=0u;
   }else{
    uvec2 rawBits=detectorPowerBits(rowBase+uint(cj));
    vec2 v=ff_from_f64_bits(rawBits);
    if(finiteD(v)&&!(v.x<0.0)){
     float clean=v.x==0.0?0.0:v.x;
     shValA[k]=clean;shCntA[k]=1u;
     if((rawBits.y&0x80000000u)!=0u){
      localUnsafe=1u;
     }else if(clean!=0.0){
      if(clean<uintBitsToFloat(0x27800000u)||clean>uintBitsToFloat(0x57800000u))localUnsafe=1u;
     }
    }else{
     shValA[k]=0.0;shCntA[k]=0u;
     if(p.a==0u)localUnsafe=1u;
    }
   }
  }
  if(localUnsafe!=0u)atomicOr(shTileUnsafe,localUnsafe);
  barrier();
  bool tileSafe=(shTileUnsafe==0u);
  tileUnsafeFlag=tileSafe?0u:1u;
  float cutHi=inRow?shValA[lane+H]:0.0;
  uint cutValidBit=inRow?shCntA[lane+H]:0u;
  float wingSum=0.0;
  uint nValid=0u;
  if(tileSafe){
   uint curBuf=0u;
   uint lCur=lane;
   uint rCur=lane+H+guard+1u;
   for(uint bit=0u;bit<7u;++bit){
    uint span=1u<<bit;
    if(span>train)break;
    if((train&span)!=0u){
     if(inRow){
      if(curBuf==0u){
       wingSum+=shValA[lCur]+shValA[rCur];
       nValid+=shCntA[lCur]+shCntA[rCur];
      }else{
       wingSum+=shValB[lCur]+shValB[rCur];
       nValid+=shCntB[lCur]+shCntB[rCur];
      }
      lCur+=span;
      rCur+=span;
     }
    }
    uint nextSpan=span<<1u;
    if(nextSpan>train)break;
    uint nextN=tileN-nextSpan+1u;
    if(curBuf==0u){
     for(uint k=lane;k<nextN;k+=128u){
      shValB[k]=shValA[k]+shValA[k+span];
      shCntB[k]=shCntA[k]+shCntA[k+span];
     }
    }else{
     for(uint k=lane;k<nextN;k+=128u){
      shValA[k]=shValB[k]+shValB[k+span];
      shCntA[k]=shCntB[k]+shCntB[k+span];
     }
    }
    barrier();
    curBuf^=1u;
   }
  }
  if(inRow&&!ff_lt(delayAt(col),ff_from_i32(int(m[51])))){
   uint at=m[46]+m[84]*col,nNom=m[at+4u];
   if(nNom!=0u){
    counts.y=nNom;
    if(cutValidBit==0u&&p.a!=0u&&!forceRepair){
     // Invalid or negative CUT under exact original FF predicate on p.a != 0u:
     // returns immediately after counts.y = nNom. Under forceRepair, route through
     // cfarExactRepair so even invalid-CUT paths are exercised end-to-end.
    }else{
     // certDecision: 0 = uncertain (must repair), 1 = certReject, 2 = certAccept, 3 = exactZeroValid
     uint certDecision=0u;
     if(tileSafe&&cutValidBit!=0u){
      if(nValid==0u){
       certDecision=3u;
      }else if(nValid>=2u&&nValid<=74u&&wingSum>0.0&&!isinf(wingSum)&&!isnan(wingSum)){
       uint alphaIndex=p.a==0u?0u:p.a-1u;
       uint alphaWord=at+6u+2u*alphaIndex;
       bool alphaOk=true;
       if(nValid!=nNom){
        if(m[54]==0u||nValid>=m[55])alphaOk=false;
        else alphaWord=m[54]+2u*(alphaIndex*m[55]+nValid);
       }
       if(alphaOk){
        uvec2 alphaBits=uvec2(m[alphaWord],m[alphaWord+1u]);
        vec2 alphaFf=ff_from_f64_bits(alphaBits);
        if(finiteD(alphaFf)&&(alphaBits.y&0x80000000u)==0u&&alphaFf.x>=1.0&&alphaFf.x<=1024.0){
         float threshEst=wingSum*(alphaFf.x/float(nValid));
         float threshLo=threshEst*0.9990234375;
         float threshHi=threshEst*1.0009765625;
         if(!isnan(threshLo)&&!isinf(threshLo)&&!isnan(threshHi)&&!isinf(threshHi)){
          if(cutHi<threshLo)certDecision=1u;
          else if(cutHi>threshHi)certDecision=2u;
         }
        }
       }
      }
     }
     if(certDecision!=0u&&!forceRepair&&!shadowMode){
      if(certDecision==3u){
       stat.x=1u;
      }else if(certDecision==1u){
       stat.x=1u;
       if(!(p.a==0u&&m[74]==2u&&m[28]==0u)){
        if(m[59]!=0u)counts.z=1u;
       }
      }else{
       stat.y=1u;
       if(!(p.a==0u&&m[74]==2u&&m[28]==0u)){
        if(m[59]!=0u)counts.z=1u;
        uint previous=atomicOr(s[bankFlags(pass,i)],1u|(p.a==0u?(m[74]==2u?(m[76]!=0u||m[93]!=0u?16u:8u):0u):bankFlag(p.a)));
        if((previous&1u)==0u)counts.w=1u;
        uint record=bankRecord(pass,i);writeS(record,delayAt(col));writeS(record+2u,dopplerAt(row));writeS(record+4u,bankSnr(pass,i));
       }
      }
     }else{
      stat.z=1u;
      cfarExactRepair(i,row,col,pass,at,counts,shadowMode,certDecision);
     }
    }
   }
  }
 }
 shCfarCounts[lane]=counts;
 shCfarStats[lane]=stat;
 barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){
  if(lane<stride){shCfarCounts[lane]+=shCfarCounts[lane+stride];shCfarStats[lane]+=shCfarStats[lane+stride];}
  barrier();
 }
 if(lane==0u){
  uvec4 ids=uvec4(4u,5u,63u,6u);
  for(uint field=0u;field<4u;++field)if(shCfarCounts[0][field]!=0u)atomicAdd(m[ids[field]],shCfarCounts[0][field]);
  if(recordStats){
   uint sb=uint(p.d);
   if(shCfarStats[0].x!=0u)atomicAdd(m[sb],shCfarStats[0].x);
   if(shCfarStats[0].y!=0u)atomicAdd(m[sb+1u],shCfarStats[0].y);
   if(shCfarStats[0].z!=0u)atomicAdd(m[sb+2u],shCfarStats[0].z);
   if(tileUnsafeFlag!=0u)atomicAdd(m[sb+3u],1u);
  }
 }
}
)glsl";
inline std::vector<std::pair<std::string,std::string>> shaderSources(bool replaySnapshot=false,uint32_t localSize=tbdLocalSize){
 if(localSize!=32u&&localSize!=64u)throw std::invalid_argument("TBD workgroup size unsupported");
 const std::pair<const char*,const char*> bodies[]={{"levels",levelsBody},{"metrics",metricsBody},{"display",displayBody},{"cfar",cfarBody},{"centroid",centroidBody},{"interpolation",interpolationBody},{"compact",compactBody},{"records",recordsBody},{"compact_prefix",compactPrefixBody},{"compact_scatter",compactScatterBody},{"tbd",tbdBody},{"advance",advanceBody},{"refine",refineBody},{"metrics_finish",metricsFinishBody},{"temporal_merge",temporalMergeBody},{"cfar_tiled",cfarTiledBody},{"tbd_fused32",tbdFused32Body},{"cfar_shared_ff",cfarSharedFfBody}};
 std::vector<std::pair<std::string,std::string>> result;
 for(const auto& b:bodies){std::string prefix=common;
  prefix+=track_before_detect::pathRankingShaderSource;
  if(std::string(b.first)=="temporal_merge")prefix+=gridKeyAndNeighborhood;
  if(std::string(b.first)=="tbd"){const auto at=prefix.find("layout(local_size_x=128)");
   if(at==std::string::npos)throw std::logic_error("TBD local size declaration missing");
   prefix.replace(at,std::string("layout(local_size_x=128)").size(),"layout(local_size_x="+std::to_string(localSize)+")");
   prefix+="\n#define TBD_LOCAL_SIZE "+std::to_string(localSize)+"u\n";}
  std::string body=b.second;
  if(replaySnapshot&&std::string(b.first)=="cfar"){
   prefix+="layout(binding=10) buffer ReplayStatistics { uvec2 replayStatistics[]; };\n";
   const auto replace=[&](const std::string& before,const std::string& after){const auto at=body.find(before);
    if(at==std::string::npos)throw std::logic_error("Replay CFAR observer seam changed");
    body.replace(at,before.size(),after);};
   replace("if(p.b!=0u)","uint replayAt=5u*((p.a==0u?0u:p.a-1u)*m[34]+i);uvec2 missing=f64_bits_nan();replayStatistics[replayAt]=missing;replayStatistics[replayAt+1u]=missing;replayStatistics[replayAt+2u]=missing;replayStatistics[replayAt+3u]=missing;replayStatistics[replayAt+4u]=uvec2(0u);if(p.b!=0u)");
   replace("if(p.a==0u&&m[74]==2u&&m[28]==0u)return;",
    "replayStatistics[replayAt]=f64_bits_from_ff(cut);replayStatistics[replayAt+1u]=f64_bits_from_ff(train);replayStatistics[replayAt+2u]=f64_bits_from_ff(trainSum);replayStatistics[replayAt+3u]=f64_bits_from_ff(threshold);replayStatistics[replayAt+4u]=f64_bits_from_f32(1.0);if(p.a==0u&&m[74]==2u&&m[28]==0u){replayStatistics[replayAt+4u]=f64_bits_from_f32(5.0);return;}");
   replace("if(cfarPassed){","if(cfarPassed){replayStatistics[replayAt+4u]=f64_bits_from_f32(3.0);");
  }
  result.emplace_back(b.first,prefix+body);}
 return result;
}
// Shared by the production seam and test-local binding of these same kernels.
inline void appendStableCompaction(VkCommandBuffer command,Kernel& count,Kernel& prefix,Kernel& scatter,uint32_t cells,uint32_t kind){
 count.append(command,{cells,kind,0,0,0});
 computeBarrier(command);
 prefix.append(command,{1,kind,0,0,0});
 computeBarrier(command);
 scatter.append(command,{cells,kind,0,0,0});
 computeBarrier(command);
}
inline void appendStableCompaction(VkCommandBuffer command,const std::vector<std::unique_ptr<Kernel>>& kernels,uint32_t cells,uint32_t kind){
 appendStableCompaction(command,*kernels[6],*kernels[8],*kernels[9],cells,kind);
}
struct CfarSharedStats {
 uint32_t certifiedRejected=0,certifiedAccepted=0,repaired=0,unsafeTiles=0;
};
struct OrdinaryWinners { Buffer& metadata; Buffer& scratch; const Layout& layout; };
class Stage {
 std::array<uint32_t,32> evidenceStatus_{};
 Context& context_;
 const PostprocessConfig config_;
 const uint32_t tbdLocalSize_;
 bool observeDetector_=false;
 const uint32_t rows_,columns_;
 const Layout layout_;
 Buffer& fused_;
 Buffer& scratch_;
 Buffer& staging_;
 static constexpr uint32_t hostMetaWords=80u,hostObserveWord=80u;
 static constexpr uint32_t traceCells=35u, traceWords=7u*traceCells;
 static constexpr uint32_t cfarStatsWords=4u;
 bool trace_=false;
 uint32_t traceColumn_=0,traceRow_=0;
 uint32_t cfarStatsWord_=0;
 bool useSharedSumFf_=false;
 bool cfarForceRepair_=false;
 bool cfarShadow_=false;
 bool cfarLogStats_=false;
 std::unique_ptr<Buffer> metadata_,metadataHost_;
 std::unique_ptr<Buffer> integration_,integration32_;
 std::shared_ptr<Buffer> currentPower_,tbdBanks_;
 std::unique_ptr<Buffer> angleHistory_;
 std::unique_ptr<Buffer> replayStatistics_;
 std::unique_ptr<gpu_native::Timestamps> timestamps_;
 std::vector<std::unique_ptr<Kernel>> kernels_;
 uint32_t expectedTrainingAdds_=0;
 uint32_t survivorCap_=0;
 bool productsOnly_=false;
 bool powerHistory32_=false;
 bool useTiled32_=false;
 static bool optFlag(const char* name,bool defaultOn=false)noexcept{
  return ::blah2::shippingOptEnabled(name,defaultOn);
 }
 void appendCfar(VkCommandBuffer command,uint32_t passArg,uint32_t resetFlags,uint32_t tbdPassMode){
  if(useSharedSumFf_){
   const uint32_t tilesPerRow=(columns_+127u)/128u;
   const uint32_t tiledCells=rows_*tilesPerRow*128u;
   const uint32_t packed=(uint32_t(config_.guard)&0xffu)|
    ((uint32_t(config_.train)&0xffu)<<8u)|
    (resetFlags?0x10000u:0u)|
    (tbdPassMode?0x20000u:0u)|
    (cfarForceRepair_?0x40000u:0u)|
    (cfarShadow_?0x80000u:0u)|
    0x100000u;
   kernels_[17]->append(command,{tiledCells,passArg,tilesPerRow,packed,int32_t(cfarStatsWord_)});
  }else{
   kernels_[3]->append(command,{layout_.cells,passArg,resetFlags,tbdPassMode,0});
  }
 }
 static void putD(uint32_t* words,uint32_t at,double value){std::memcpy(words+at,&value,8);}
 static double getD(const uint32_t* words,uint32_t at){double value;
 std::memcpy(&value,words+at,8);
 return value;}
 static void hostRead(VkCommandBuffer command){VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
 b.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;
 b.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&b,0,nullptr,0,nullptr);}
 void copy(uint64_t offset,void* target,uint64_t bytes){
  for(uint64_t done=0;done<bytes;){const uint64_t chunk=std::min(staging_.bytes,bytes-done);
   gpu_reference::CommandOwner command(context_);
   command.allocate();
   VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(command.command,&begin),"postprocess readback recording");
   barrier(command.command);
   VkBufferCopy region{offset+done,0,chunk};
   vkCmdCopyBuffer(command.command,scratch_.handle,staging_.handle,1,&region);
   barrier(command.command);
   hostRead(command.command);
   check(vkEndCommandBuffer(command.command),"postprocess readback recording");
   gpu_reference::submitAndWait(context_,command.command,"postprocess readback");
   staging_.invalidate(0,chunk);
   std::memcpy(static_cast<unsigned char*>(target)+done,staging_.mapped,size_t(chunk));
   done+=chunk;
  }
 }
 struct ReadbackCopy { uint64_t source=0,destination=0,bytes=0; void* target=nullptr; };
 bool copyTogether(std::vector<ReadbackCopy>& copies){
  uint64_t total=0;
  for(auto& copy:copies){
   if(!copy.bytes)continue;
   total=(total+3u)&~uint64_t(3u);copy.destination=total;
   if(copy.bytes>staging_.bytes-total)return false;
   total+=copy.bytes;
  }
  if(!total)return true;
  gpu_reference::CommandOwner command(context_);command.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command.command,&begin),"postprocess batched readback recording");
  barrier(command.command);
  for(const auto& copy:copies)if(copy.bytes){
   VkBufferCopy region{copy.source,copy.destination,copy.bytes};
   vkCmdCopyBuffer(command.command,scratch_.handle,staging_.handle,1,&region);
  }
  barrier(command.command);hostRead(command.command);
  check(vkEndCommandBuffer(command.command),"postprocess batched readback recording");
  gpu_reference::submitAndWait(context_,command.command,"postprocess batched readback");
  staging_.invalidate(0,total);
  for(const auto& copy:copies)if(copy.bytes)
   std::memcpy(copy.target,static_cast<const unsigned char*>(staging_.mapped)+copy.destination,
     size_t(copy.bytes));
  return true;
 }
 void downloadMetadataHeader(VkCommandBuffer command){
  VkBufferCopy metaRead{0,0,uint64_t(hostMetaWords)*4};
  vkCmdCopyBuffer(command,metadata_->handle,metadataHost_->handle,1,&metaRead);
  if(trace_){
   VkBufferCopy diagnostic{metadata_->bytes-traceWords*4u,4u*(hostObserveWord+1u),traceWords*4u};
   vkCmdCopyBuffer(command,metadata_->handle,metadataHost_->handle,1,&diagnostic);
  }
  if(useSharedSumFf_){
   VkBufferCopy statsRead{uint64_t(cfarStatsWord_)*4u,uint64_t(hostObserveWord+1u)*4u,cfarStatsWords*4u};
   vkCmdCopyBuffer(command,metadata_->handle,metadataHost_->handle,1,&statsRead);
  }
 }
public:
 const auto& evidenceStatus()const{return evidenceStatus_;}
 // Qualify the actual current-CPI kernel and its uploaded threshold table.
 // Only use idle scratch before the first frame. Never advance the integration ring.
 void qualifyCurrentCfar(){
  if(productsOnly_||!config_.detection||config_.integrationCpis<=2)return;
  const auto started=std::chrono::steady_clock::now();
  const uint32_t pass=track_before_detect::detectorPassCount(config_.integrationCpis);
  const long double p=track_before_detect::passPfa(config_.pfa,config_.integrationCpis,
   config_.integrationDelayMotionBins,config_.integrationDopplerMotionBins,pass-1);
  uint32_t row=0;
  while(row<rows_&&std::abs(config_.dopplerAxis[row])<config_.minDoppler)++row;
  int col=-1,n=0;
  const auto span=config_.train+config_.guard;
  for(int j=0;j<int(columns_);++j)if(config_.delayAxis[j]>=config_.minDelay){
   const int count=std::min(config_.train,std::max(0,j-config_.guard))+
    std::min(config_.train,std::max(0,int(columns_)-1-j-config_.guard));
   if(count>n){col=j;n=count;if(n==2*config_.train)break;}
  }
  if(!n||row==rows_)throw std::runtime_error("CPU parity: empty CFAR support");
  const int left=std::max(0,col-span),right=std::min(int(columns_)-1,col+span);
  std::vector<double> v(size_t(right-left+1),0.);
  long double sum=0;
  for(int j=left;j<=right;++j)if(std::abs(j-col)>config_.guard)
   sum+=(v[j-left]=.5+double((j*7u)%13u)/16.);
  const long double threshold=sum*std::expm1(-std::log(p)/n);
  if(!(threshold>0)||!std::isfinite(threshold))throw std::runtime_error("CPU parity: invalid threshold");
  if(v.size()>65536/sizeof(double)||staging_.bytes<8)throw std::logic_error("CPU parity: invalid staging size");
  for(const auto margin:{0x1p-17L,0x1p-25L})for(int side:{-1,1}){
   v[col-left]=double(threshold*(1+side*margin));
   gpu_reference::CommandOwner cmd(context_);cmd.allocate();const auto cb=cmd.command;
   VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(cb,&bi),"CPU CFAR parity begin");
   appendPrepare(cb);
   vkCmdFillBuffer(cb,currentPower_->handle,0,currentPower_->bytes,0);
   barrier(cb);
   vkCmdUpdateBuffer(cb,currentPower_->handle,8ull*(row*columns_+left),8*v.size(),v.data());
   barrier(cb);
   appendCfar(cb,pass,1,1);barrier(cb);
   VkBufferCopy flag{4ull*(layout_.flags+row*columns_+col),0,4},status{0,4,4};
   vkCmdCopyBuffer(cb,scratch_.handle,staging_.handle,1,&flag);
   vkCmdCopyBuffer(cb,metadata_->handle,staging_.handle,1,&status);
   hostRead(cb);
   check(vkEndCommandBuffer(cb),"CPU CFAR parity end");
   gpu_reference::submitAndWait(context_,cb,"CPU CFAR parity");
   staging_.invalidate(0,8);
   const auto* words=static_cast<const uint32_t*>(staging_.mapped);
   if(words[1]||bool(words[0]&1u)!=(side>0))throw std::runtime_error("CPU parity: current CFAR decision mismatch");
  }
  // Also qualify depth-2 baseline2 CFAR (pass=1) and its uploaded alpha table without touching history.
  const long double p2=track_before_detect::passPfa(config_.pfa,config_.integrationCpis,
   config_.integrationDelayMotionBins,config_.integrationDopplerMotionBins,0);
  const long double alpha2=detection::integrated_cfar::alpha(double(p2),size_t(n),2u);
  const long double threshold2=(sum/n)*alpha2;
  if(!(threshold2>0)||!std::isfinite(threshold2))throw std::runtime_error("CPU parity: invalid baseline2 threshold");
  if(!tbdBanks_)throw std::logic_error("CPU parity: missing tbdBanks buffer");
  for(const auto margin:{0x1p-17L,0x1p-25L})for(int side:{-1,1}){
   v[col-left]=double(threshold2*(1+side*margin));
   gpu_reference::CommandOwner cmd(context_);cmd.allocate();const auto cb=cmd.command;
   VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(cb,&bi),"CPU baseline2 CFAR parity begin");
   appendPrepare(cb);
   vkCmdFillBuffer(cb,tbdBanks_->handle,0,uint64_t(layout_.cells)*8u,0);
   barrier(cb);
   vkCmdUpdateBuffer(cb,tbdBanks_->handle,8ull*(row*columns_+left),8*v.size(),v.data());
   barrier(cb);
   appendCfar(cb,1u,1,1);barrier(cb);
   VkBufferCopy flag{4ull*(layout_.bankCandidates+row*columns_+col),0,4},status{0,4,4};
   vkCmdCopyBuffer(cb,scratch_.handle,staging_.handle,1,&flag);
   vkCmdCopyBuffer(cb,metadata_->handle,staging_.handle,1,&status);
   vkCmdFillBuffer(cb,tbdBanks_->handle,0,uint64_t(layout_.cells)*8u,0);
   hostRead(cb);
   check(vkEndCommandBuffer(cb),"CPU baseline2 CFAR parity end");
   gpu_reference::submitAndWait(context_,cb,"CPU baseline2 CFAR parity");
   staging_.invalidate(0,8);
   const auto* words=static_cast<const uint32_t*>(staging_.mapped);
   if(words[1]||bool(words[0]&1u)!=(side>0))throw std::runtime_error("CPU parity: baseline2 CFAR decision mismatch");
  }
  std::fprintf(stderr,"VW_CPU_CFAR tests=8 n=%d pass=%u threshold=%.12Lg b2_threshold=%.12Lg ms=%.3f\n",n,pass,threshold,threshold2,
   std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count());
 }
 bool tracing() const{return trace_;}
 void logCross(uint64_t seq,uint64_t epoch,uint64_t first,uint32_t lane,double ccr,const std::complex<double>* map,const double* real){
  if(!trace_ || (!map&&!real) || (seq!=1 && seq!=19))return;
  metadataHost_->invalidate(0,metadataHost_->bytes);
  const auto* src=static_cast<const uint32_t*>(metadataHost_->mapped)+hostObserveWord+1u;
  for(unsigned k=0;k<traceCells;k++){
   float vals[6]{};std::memcpy(vals,src+7*k,sizeof(vals));
   const auto r=traceRow_+k/7; const auto c=int(traceColumn_+k%7);
   const auto power=[&](int j){const long double x=real?real[r*columns_+j]:map[r*columns_+j].real();return x*x;};
   long double sum=0;int n=0;
   for(int dc=config_.guard+1;dc<=config_.guard+config_.train;++dc)for(int j:{c-dc,c+dc})
    if(j>=0&&j<int(columns_)){sum+=power(j);++n;}
   const auto pp=track_before_detect::detectorPassCount(config_.integrationCpis)-1u;
   const long double p=track_before_detect::passPfa(config_.pfa,config_.integrationCpis,
    config_.integrationDelayMotionBins,config_.integrationDopplerMotionBins,pp);
   if(!n||src[7*k+6]>1u){
    std::fprintf(stderr,"VW_CROSS_MISSING lane=%u index=%u\n",lane,k);continue;
   }
   const long double limit=sum*std::expm1(-std::log(p)/n);
   std::fprintf(stderr,"VW_CROSS seq=%llu epoch=%llu first=%llu lane=%u ccr=%.9g d=%d f=%.5f cut=%.17g threshold=%.17g train=%.17g flags=%u tiled=%d cpu_cut=%.17Lg cpu_limit=%.17Lg cpu_pass=%d\n",
    static_cast<unsigned long long>(seq),static_cast<unsigned long long>(epoch),static_cast<unsigned long long>(first),lane,
    ccr,int(config_.delayAxis[traceColumn_+k%7]),double(config_.dopplerAxis[traceRow_+k/7]),
    vals[0]+double(vals[3]),vals[1]+double(vals[4]),vals[2]+double(vals[5]),src[7*k+6],int(useTiled32_),power(c),limit,int(power(c)>limit));
  }
 }
 // Called at a fenced frame boundary. Resident commands are recorded once,
 // so this per-frame request must live in metadata, not a baked push constant.
 // CUT counting remains inside the dispatched CFAR kernel after exclusions.
 void observeDetector(bool enabled){
  if(productsOnly_&&enabled)throw std::logic_error("GPU_POSTPROCESS_UNSUPPORTED observeDetector on productsOnly stage");
  if(enabled==observeDetector_)return;
  static_cast<uint32_t*>(metadataHost_->mapped)[hostObserveWord]=enabled?1u:0u;
  metadataHost_->flush(hostObserveWord*4,4);observeDetector_=enabled;
 }
 const gpu_native::Timestamps& evidenceTimes()const{return *timestamps_;}
 double milliseconds(uint32_t stage){return timestamps_->milliseconds(stage);}
 static std::vector<PrecompileSpec> precompileSpecs(const PostprocessConfig& config,uint32_t rows,uint32_t columns,bool productsOnly){
  std::vector<PrecompileSpec> out;
  if(!rows||!columns)return out;
  const char* checkCross=std::getenv("VW_DIAG_CROSSMATH");
  if(checkCross&&std::string(checkCross)=="1"&&!productsOnly&&config.integrationCpis>2&&config.detection)return out;
  const bool tbd=config.integrationCpis>2;
  const bool powerHistory32=productsOnly&&tbd&&!config.replaySnapshot;
  const uint32_t tilesPerRow=(columns+127u)/128u;
  const bool useTiled32=powerHistory32&&config.detection&&(config.guard+config.train<=254)&&
   (uint64_t(rows)*tilesPerRow*128ull<=UINT32_MAX);
  const bool useSharedSumFf=optFlag("VW_OPT_CFAR_SHARED_SUM",true)&&!useTiled32&&!powerHistory32&&
   !config.replaySnapshot&&config.detection&&(config.guard+config.train<=254)&&
   (uint64_t(rows)*tilesPerRow*128ull<=UINT32_MAX);
  const uint32_t offsetWords=tbd?track_before_detect::fractionalDelayTableWords(rows,
   config.integrationCpis,config.integrationDopplerMotionBins,config.integrationDelayDriftPerHz):0;
  const uint32_t bindingCount=config.replaySnapshot?11u:10u;
  const auto sources=shaderSources(config.replaySnapshot,tbdWorkgroupSize(config));
  for(size_t idx=0;idx<sources.size();++idx){
   const bool need=useTiled32
    ?(idx==0u||idx==1u||idx==13u||(idx>=4u&&idx<=9u)||idx==11u||idx==14u||idx==15u||idx==16u||
      (idx==10u&&offsetWords!=0)||(idx==12u&&config.beamCount))
    :((idx<=2u||idx==13u)||(config.detection&&((idx==3u&&!useSharedSumFf)||(idx>=4u&&idx<=9u)||(idx==17u&&useSharedSumFf)))||
      (tbd&&(idx==10u||idx==11u||idx==14u))||(tbd&&config.beamCount&&idx==12u));
   if(need)out.push_back(PrecompileSpec{sources[idx].second,bindingCount,sizeof(Push)});
  }
  return out;
 }
 Stage(Context& context,const PostprocessConfig& config,uint32_t rows,uint32_t columns,uint32_t fs,Buffer& fused,Buffer& scratch,Buffer& staging,
  Buffer* channelMaps=nullptr,Buffer* refinementWeights=nullptr,uint32_t channels=0,uint32_t refinementBeams=0,bool productsOnly=false,
  std::shared_ptr<Buffer> sharedCurrentPower={},std::shared_ptr<Buffer> sharedTbdBanks={})
  :context_(context),config_(config),tbdLocalSize_(tbdWorkgroupSize(config)),rows_(rows),columns_(columns),layout_(validate(config,rows,columns,fs)),fused_(fused),scratch_(scratch),staging_(staging){
  productsOnly_=productsOnly;
  const bool tbd=config.integrationCpis>2;
  powerHistory32_=productsOnly&&tbd&&!config.replaySnapshot;
  const uint32_t banks=tbd?track_before_detect::bankCount(config.integrationCpis):0;
  const uint32_t detectorPasses=tbd?track_before_detect::detectorPassCount(config.integrationCpis):1u;
  if(tbd&&config.beamCount&&(!channelMaps||!refinementWeights||!channels||
    refinementBeams!=(config.bearingScanBeams?config.bearingScanBeams:config.beamCount*4u)))
   throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED track-before-detect refinement binding");
  if(config.bearingScanBeams){std::vector<bool> used(channels,false);
   if(config.bearingChannelMapping.size()!=channels)throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED bearing channel mapping");
   for(auto channel:config.bearingChannelMapping){if(channel>=channels||used[channel])throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED bearing channel mapping");used[channel]=true;}}
  if(fused.bytes<uint64_t(layout_.cells)*16||scratch.bytes<layout_.bytes||staging.bytes<8||!staging.mapped||staging.bytes%8||
     fused.handle==scratch.handle||fused.handle==staging.handle||scratch.handle==staging.handle)
   throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED scratch/staging binding");
  const uint32_t doppler=track_before_detect::postprocessAxesWord,delay=doppler+2*rows,windows=(delay+columns+1)&~1u,windowWords=tbd?16u:8u,
   rowBounds=windows+windowWords*columns,colBounds=rowBounds+2*rows;
  const uint32_t offsetWords=tbd?track_before_detect::fractionalDelayTableWords(rows,
   config.integrationCpis,config.integrationDopplerMotionBins,config.integrationDelayDriftPerHz):0;
  const uint32_t offsetBase=colBounds+2*columns;
  if(uint64_t(offsetBase+offsetWords)*4>context.candidate.properties.limits.maxStorageBufferRange)
   throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED metadata storage range");
  std::vector<uint32_t> words(offsetBase+offsetWords,0);
  words[32]=rows;
  words[33]=columns;
  words[34]=layout_.cells;
  words[35]=offsetWords?offsetBase:0;
  words[36]=layout_.levels;
  words[37]=layout_.powers;
  words[38]=layout_.snr;
  words[39]=layout_.flags;
  words[40]=layout_.keep;
  words[41]=layout_.indices;
  words[42]=layout_.candidates;
  words[43]=layout_.records;
  words[57]=layout_.bankCandidates;
  words[58]=layout_.bankMotion;
  words[86]=layout_.direction;
  words[44]=doppler;
  words[45]=delay;
  words[46]=windows;
  words[47]=rowBounds;
  words[48]=colBounds;
  words[49]=config.detection?1:0;
  words[50]=(config.interpolateDelay?1u:0u)|(config.interpolateDoppler?2u:0u);
  words[51]=uint32_t(config.minDelay);
  putD(words.data(),52,config.minDoppler);
  words[60]=fs;
  words[72]=uint32_t(config.epoch);
  words[73]=uint32_t(config.epoch>>32);
  words[74]=config.integrationCpis;
  words[75]=config.beamCount;
  words[76]=config.integrationDelayMotionBins;
  words[77]=config.integrationBeamTolerance;
  words[78]=tbd?(1u|(powerHistory32_?2u:0u)):0u;
  words[79]=0;
  words[80]=banks;
  words[81]=tbd?(config.bearingScanBeams?config.bearingScanBeams/config.beamCount:4u):0u;
  words[82]=channels;
  words[83]=refinementBeams;
  words[84]=windowWords;
  words[85]=config.bearingExclusionBins;
  words[87]=config.bearingMethod;
  words[88]=config.bearingGuardRadius;
  words[89]=config.bearingTrainingRadius;
  words[91]=layout_.metricPartials;
  words[92]=layout_.metricPartialCount;
  words[93]=config.integrationDopplerMotionBins;
  putD(words.data(),94,config.integrationDelayDriftPerHz);
  putD(words.data(),96,config.currentCpiPreferenceSnr);
  std::memcpy(words.data()+90,&config.bearingDiagonalLoading,4);
  putD(words.data(),68,double(config.centroidDelay));
  putD(words.data(),70,config.centroidDoppler*config.centroidDopplerResolution);
  for(uint32_t r=0;r<rows;++r)putD(words.data(),doppler+2*r,config.dopplerAxis[r]);
  for(uint32_t j=0;j<columns;++j)words[delay+j]=uint32_t(config.delayAxis[j]);
  if(config.detection){
   for(uint32_t j=0;j<columns;++j){const int column=int(j),n=int(columns);
   uint32_t at=windows+windowWords*j;
    const int lb=std::max(0,column-config.guard-config.train),le=std::max(0,column-config.guard),rb=std::min(n,column+config.guard+1),re=std::min(n,column+config.guard+config.train+1),count=le-lb+re-rb;
    words[at]=uint32_t(lb);
    words[at+1]=uint32_t(le);
    words[at+2]=uint32_t(rb);
    words[at+3]=uint32_t(re);
    words[at+4]=uint32_t(count);
    for(uint32_t pass=0;pass<detectorPasses;++pass){const uint32_t cpis=tbd?track_before_detect::passDepth(config.integrationCpis,pass):config.integrationCpis;
     const double pfaForPass=tbd?track_before_detect::passPfa(config.pfa,config.integrationCpis,
      config.integrationDelayMotionBins,config.integrationDopplerMotionBins,pass):config.pfa;
     const double alpha=count?(cpis==1?count*(std::pow(pfaForPass,-1.0/count)-1):
      detection::integrated_cfar::alpha(pfaForPass,uint32_t(count),cpis)):0;
     if(!std::isfinite(alpha)||alpha<0)throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED CFAR alpha");
     putD(words.data(),at+6+2*pass,alpha);
    }
    if(config.delayAxis[j]>=config.minDelay)for(uint32_t r=0;r<rows;++r)if(std::abs(config.dopplerAxis[r])>=config.minDoppler)expectedTrainingAdds_+=uint32_t(count);
    const double low=double(config.delayAxis[j])-double(config.centroidDelay),high=double(config.delayAxis[j])+double(config.centroidDelay);
    uint32_t first=0,last=0;
    while(first<columns&&!(double(config.delayAxis[first])>low))++first;
    last=first;
    while(last<columns&&double(config.delayAxis[last])<high)++last;
    words[colBounds+2*j]=first;
    words[colBounds+2*j+1]=last;
   }
   const double width=config.centroidDoppler*config.centroidDopplerResolution;
   for(uint32_t r=0;r<rows;++r){const double low=config.dopplerAxis[r]-width,high=config.dopplerAxis[r]+width;
    if(!std::isfinite(low)||!std::isfinite(high))throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED centroid extent");
    uint32_t first=0,last=0;
    while(first<rows&&!(config.dopplerAxis[first]>low))++first;
    last=first;
    while(last<rows&&config.dopplerAxis[last]<high)++last;
    words[rowBounds+2*r]=first;
    words[rowBounds+2*r+1]=last;
   }
  }
  if(tbd&&config.detection)appendTemporalAlphas(words,config.pfa,config.integrationCpis,
    config.integrationDelayMotionBins,config.integrationDopplerMotionBins,uint32_t(config.train));
  const char* checkCross=std::getenv("VW_DIAG_CROSSMATH");
  if (checkCross && std::string(checkCross)=="1" && !productsOnly && tbd && config.detection) {
   for(uint32_t r=2;r+2<rows;++r)if(std::abs(config.dopplerAxis[r]+390.)<.5)
    for(uint32_t c=3;c+3<columns;++c)if(config.delayAxis[c]==234){
      trace_=true; traceRow_=r-2;traceColumn_=c-3;
    }
   if(trace_)words.resize(words.size()+traceWords,0u);
  }
  const uint32_t tilesPerRow=(columns+127u)/128u;
  useTiled32_=powerHistory32_&&config.detection&&(config.guard+config.train<=254)&&
   (uint64_t(rows)*tilesPerRow*128ull<=UINT32_MAX);
  cfarForceRepair_=optFlag("VW_OPT_CFAR_FORCE_REPAIR",false);
  cfarShadow_=optFlag("VW_OPT_CFAR_SHADOW",false);
  cfarLogStats_=optFlag("VW_OPT_CFAR_STATS",false);
  useSharedSumFf_=optFlag("VW_OPT_CFAR_SHARED_SUM",true)&&!useTiled32_&&!powerHistory32_&&
   !config.replaySnapshot&&!trace_&&config.detection&&(config.guard+config.train<=254)&&
   (uint64_t(rows)*tilesPerRow*128ull<=UINT32_MAX);
  if(useSharedSumFf_){
   cfarStatsWord_=uint32_t(words.size());
   words.resize(words.size()+cfarStatsWords,0u);
  }
  const auto& limits=context.candidate.properties.limits;
  const uint32_t neededStorage=config.replaySnapshot?11u:10u;
  if(limits.maxPerStageDescriptorStorageBuffers<neededStorage||limits.maxDescriptorSetStorageBuffers<neededStorage)
   throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED storage descriptor limit");
  if(uint64_t(words.size())*4>limits.maxStorageBufferRange||layout_.bytes>limits.maxStorageBufferRange||
     scratch.bytes>limits.maxStorageBufferRange||fused.bytes>limits.maxStorageBufferRange)
   throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED storage buffer exceeds device range");
  metadata_=std::make_unique<Buffer>(context,words.size()*4,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  const uint32_t extraHostWords=(trace_?traceWords:0u)+(useSharedSumFf_?cfarStatsWords:0u);
  metadataHost_=std::make_unique<Buffer>(context,uint64_t(hostMetaWords+1u+extraHostWords)*4,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  std::memset(metadataHost_->mapped,0,size_t(metadataHost_->bytes));
  std::memcpy(metadataHost_->mapped,words.data(),uint64_t(hostMetaWords)*4);
  metadataHost_->flush(0,metadataHost_->bytes);
  integration_=std::make_unique<Buffer>(context,powerHistory32_?16ull:uint64_t(layout_.cells)*(tbd?config.integrationCpis:1u)*8,
   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  integration32_=std::make_unique<Buffer>(context,powerHistory32_?uint64_t(layout_.cells)*(tbd?config.integrationCpis:1u)*4:16ull,
   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  currentPower_=(sharedCurrentPower&&sharedCurrentPower->bytes==uint64_t(layout_.cells)*8)?std::move(sharedCurrentPower):std::make_shared<Buffer>(context,uint64_t(layout_.cells)*8,
   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  const uint64_t angleWords=track_before_detect::angleHistoryWords(layout_.cells,
   config.integrationCpis,config.integrationBeamTolerance);
  angleHistory_=std::make_unique<Buffer>(context,angleWords*4,
   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if(tbd)tbdBanks_=(sharedTbdBanks&&sharedTbdBanks->bytes==uint64_t(layout_.cells)*(banks+1u)*8)?std::move(sharedTbdBanks):std::make_shared<Buffer>(context,uint64_t(layout_.cells)*(banks+1u)*8,
   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if(config.replaySnapshot)replayStatistics_=std::make_unique<Buffer>(context,
   uint64_t(layout_.cells)*detectorPasses*40,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  timestamps_=std::make_unique<gpu_native::Timestamps>(context);
  Buffer* bankBinding=tbd?tbdBanks_.get():currentPower_.get();
  Buffer* mapBinding=tbd&&config.beamCount?channelMaps:&fused_;
  Buffer* weightBinding=tbd&&config.beamCount?refinementWeights:currentPower_.get();
  std::vector<Buffer*> bindings{metadata_.get(),&fused_,&scratch_,integration_.get(),currentPower_.get(),bankBinding,mapBinding,weightBinding,angleHistory_.get(),integration32_.get()};
  if(replayStatistics_)bindings.push_back(replayStatistics_.get());
  for(const Buffer* buffer:bindings)
   if(!buffer||buffer->bytes>limits.maxStorageBufferRange)
    throw std::invalid_argument("GPU_POSTPROCESS_UNSUPPORTED bound buffer exceeds storage range");
  if(productsOnly)for(const Buffer* buffer:bindings)
   buffer->requireDeviceLocal("ordinary detection and temporal history");
  auto sources=shaderSources(config.replaySnapshot,tbdLocalSize_);
  if(trace_) {
    const std::string traceStart="if(currentPass(pass) && uint(row)-"+std::to_string(traceRow_)+"u<5u && uint(@COL@)-"+std::to_string(traceColumn_)+"u<7u){uint t=uint(m.length())-245u+7u*((uint(row)-"+std::to_string(traceRow_)+"u)*7u+uint(@COL@)-"+std::to_string(traceColumn_)+"u);";
    for(auto idx:{3u,15u}){
      std::string t=traceStart;
      while(t.find("@COL@")!=std::string::npos)t.replace(t.find("@COL@"),5,idx==3?"column":"col");
      auto& src=sources.at(idx).second;
      const auto where=src.find(idx==3?"if(cfarPassed){":"if(cutF>threshold){");
      if(where==std::string::npos)throw std::logic_error("CFAR trace predicate missing");
      src.insert(where,t+(idx==3?
        "m[t]=floatBitsToUint(cut.x);m[t+1u]=floatBitsToUint(threshold.x);m[t+2u]=floatBitsToUint(train.x);m[t+3u]=floatBitsToUint(cut.y);m[t+4u]=floatBitsToUint(threshold.y);m[t+5u]=floatBitsToUint(train.y);m[t+6u]=uint(cfarPassed);}" :
        "m[t]=floatBitsToUint(cutF);m[t+1u]=floatBitsToUint(threshold);m[t+2u]=floatBitsToUint(train);m[t+3u]=0u;m[t+4u]=0u;m[t+5u]=0u;m[t+6u]=uint(cutF>threshold);}"));
    }
  }
  survivorCap_=useTiled32_&&layout_.cells>64u?std::min<uint32_t>(65536u,(layout_.cells-64u)/6u):0u;
  std::vector<KernelSpec> specs;
  specs.reserve(sources.size());
  for(size_t idx=0;idx<sources.size();++idx){
   const bool need=useTiled32_
    ?(idx==0u||idx==1u||idx==13u||(idx>=4u&&idx<=9u)||idx==11u||idx==14u||idx==15u||idx==16u||
      (idx==10u&&offsetWords!=0)||(idx==12u&&config.beamCount))
    :((idx<=2u||idx==13u)||(config.detection&&((idx==3u&&!useSharedSumFf_)||(idx>=4u&&idx<=9u)||(idx==17u&&useSharedSumFf_)))||
      (tbd&&(idx==10u||idx==11u||idx==14u))||(tbd&&config.beamCount&&idx==12u));
   specs.push_back(KernelSpec{need?sources[idx].second.c_str():nullptr,need?bindings:std::vector<Buffer*>{}});
  }
  kernels_=createKernelsParallel(context,specs);
  {
   Buffer initUpload(context,words.size()*4,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   std::memcpy(initUpload.mapped,words.data(),words.size()*4);
   initUpload.flush(0,initUpload.bytes);
   gpu_reference::CommandOwner command(context);command.allocate();
   VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(command.command,&begin),"postprocess initialization recording");
   VkBufferCopy metaInit{0,0,metadata_->bytes};
   vkCmdCopyBuffer(command.command,initUpload.handle,metadata_->handle,1,&metaInit);
   barrier(command.command);
   appendInputReset(command.command);
   if(offsetWords){kernels_[10]->append(command.command,{offsetWords,3,0,0,0},tbdLocalSize_);barrier(command.command);}
   check(vkEndCommandBuffer(command.command),"postprocess initialization recording end");
   ensureContextNotTimedOut(context,"postprocess initialization submit");
   VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&command.command;
   check(vkQueueSubmit(context.queue,1,&submit,context.fence),"postprocess initialization submit");
   checkFenceWait(context, context.fence, waitFenceBounded(context, context.fence, "postprocess initialization fence"),"postprocess initialization fence");
   check(vkResetFences(context.device,1,&context.fence),"postprocess initialization fence reset");
  }
 }
 const Layout& scratchLayout()const{return layout_;}
 // Per-key interpolated records and bank/source bits (3..31) persist through
 // stable compaction. Final centroid clears only bit 2. The fixed-publication
 // consumer uses every bank winner, including an ordinary suppressed neighbour.
 OrdinaryWinners ordinaryWinners(){
  if(!config_.detection||config_.integrationCpis<=2)
   throw std::invalid_argument("Fixed publication requires ordinary temporal bank winners");
  return {*metadata_,scratch_,layout_};
 }
 uint32_t expectedTrainingAdds()const{return expectedTrainingAdds_;}
 Buffer& metadataBuffer(){return *metadata_;} // Tracker reads final count before diagnostic reconstruction.
 Buffer& metadataHostBuffer(){return *metadataHost_;}
 Buffer& integrationBuffer(){return *integration_;} // Rolling power history; remains device resident.
 Buffer& integration32Buffer(){return *integration32_;}
 bool powerHistoryFloat32()const{return powerHistory32_;}
 bool fastProductsOnly()const{return useTiled32_;}
 bool cfarSharedSumEnabled()const{return useSharedSumFf_;}
 CfarSharedStats cfarSharedStats()const{
  CfarSharedStats out{};
  if(!useSharedSumFf_)return out;
  metadataHost_->invalidate(uint64_t(hostObserveWord+1u)*4u,cfarStatsWords*4u);
  const auto* src=static_cast<const uint32_t*>(metadataHost_->mapped)+(hostObserveWord+1u);
  out.certifiedRejected=src[0];
  out.certifiedAccepted=src[1];
  out.repaired=src[2];
  out.unsafeTiles=src[3];
  return out;
 }
 Buffer& currentPowerBuffer(){return *currentPower_;} // Current CPI power map; remains device resident.
 Buffer& angleHistoryBuffer(){return *angleHistory_;}
 Buffer* temporalBanksBuffer(){return tbdBanks_.get();}
 Buffer* replayStatisticsBuffer(){return replayStatistics_.get();}
 // Called only at a fenced idle boundary. Retain immutable axes, kernels and
 // plans, but no integration/TBD/angle history may bridge an input gap.
 void appendInputReset(VkCommandBuffer command){
  vkCmdFillBuffer(command,metadata_->handle,0,statusWords*4,0);
  vkCmdFillBuffer(command,metadata_->handle,61*4,2*4,0);
  vkCmdFillBuffer(command,metadata_->handle,63*4,4,0);
  vkCmdFillBuffer(command,metadata_->handle,64*4,4*4,0);
  vkCmdFillBuffer(command,metadata_->handle,79*4,4,0);
  // Repeated 0x7ff80000 words form a quiet FP64 NaN: the cold-history sentinel.
  vkCmdFillBuffer(command,integration_->handle,0,integration_->bytes,0x7ff80000u);
  vkCmdFillBuffer(command,integration32_->handle,0,integration32_->bytes,0x7fc00000u);
  for(Buffer* buffer:{currentPower_.get(),angleHistory_.get(),tbdBanks_.get(),replayStatistics_.get()})
   if(buffer)vkCmdFillBuffer(command,buffer->handle,0,buffer->bytes,0);
  barrier(command);if(!productsOnly_){downloadMetadataHeader(command);barrier(command);hostRead(command);}
 }
 void completeInputReset(){
  metadataHost_->invalidate(0,uint64_t(hostMetaWords)*4);
  const auto* words=static_cast<const uint32_t*>(metadataHost_->mapped);
  if(words[0]||words[79])throw std::runtime_error("Resident temporal history reset not acknowledged");
  evidenceStatus_={};
 }
 void appendPrepare(VkCommandBuffer command){
  if(trace_)vkCmdFillBuffer(command,metadata_->handle,metadata_->bytes-traceWords*4u,traceWords*4u,UINT32_MAX);
  if(!productsOnly_){
   VkMemoryBarrier observation{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
   observation.srcAccessMask=VK_ACCESS_HOST_WRITE_BIT;observation.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
   vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
    0,1,&observation,0,nullptr,0,nullptr);
   VkBufferCopy obsCopy{hostObserveWord*4,59*4,4};
   vkCmdCopyBuffer(command,metadataHost_->handle,metadata_->handle,1,&obsCopy);
  }
  vkCmdFillBuffer(command,metadata_->handle,0,statusWords*4,0);
  vkCmdFillBuffer(command,metadata_->handle,61*4,2*4,0);
  vkCmdFillBuffer(command,metadata_->handle,63*4,4,0);
  if(useSharedSumFf_)vkCmdFillBuffer(command,metadata_->handle,uint64_t(cfarStatsWord_)*4u,cfarStatsWords*4u,0);
  if(useTiled32_){
   vkCmdFillBuffer(command,scratch_.handle,uint64_t(layout_.indices)*4,uint64_t(layout_.cells)*4,0);
   vkCmdFillBuffer(command,scratch_.handle,uint64_t(5u*layout_.cells)*4,16u*4,0);
  }
  VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  ready.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
  ready.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
   0,1,&ready,0,nullptr,0,nullptr);
 }
 void append(VkCommandBuffer command,bool levelsFused=false,bool deferAdvance=false){
  const bool tbd=config_.integrationCpis>2;
  const uint32_t banks=tbd?track_before_detect::bankCount(config_.integrationCpis):0;
  if(!levelsFused){
   appendPrepare(command);
   barrier(command);
  }
  timestamps_->begin(command,0);
  if(useTiled32_){
   if(!levelsFused){
    kernels_[0]->append(command,{layout_.cells,1,0,0,0});
    computeBarrier(command);
   }
   const uint32_t tilesPerRow=(columns_+127u)/128u;
   const uint32_t tiledCells=rows_*tilesPerRow*128u;
   kernels_[16]->append(command,{tiledCells,0,tilesPerRow,0,0});
   computeBarrier(command);
   timestamps_->end(command,0);
   timestamps_->begin(command,1);
   for(uint32_t pass=1;pass<=banks+2u;++pass){
    const uint32_t reportMetrics=(pass==banks+2u)?1u:0u;
    kernels_[1]->append(command,{layout_.cells,pass,reportMetrics,0,0});computeBarrier(command);
    kernels_[13]->append(command,{1,pass,0,0,0});computeBarrier(command);
    kernels_[15]->append(command,{tiledCells,pass,tilesPerRow,uint32_t(config_.guard+config_.train),int32_t(survivorCap_)});computeBarrier(command);
   }
   timestamps_->end(command,1);
   for(uint32_t stage=2;stage<=3;++stage){timestamps_->begin(command,stage);
    for(uint32_t pass=1;pass<=banks+2u;++pass)kernels_[stage+2]->append(command,{layout_.cells,0,pass,0,int32_t(survivorCap_)});
    computeBarrier(command);
    timestamps_->end(command,stage);}
   timestamps_->begin(command,4);
   kernels_[14]->append(command,{layout_.cells,0,0,0,int32_t(survivorCap_)});computeBarrier(command);
   if(survivorCap_!=0u){kernels_[14]->append(command,{layout_.cells,5,0,0,int32_t(survivorCap_)});computeBarrier(command);}
   for(uint32_t pass=1;pass<=banks+2u;++pass){kernels_[14]->append(command,{layout_.cells,1,pass,0,int32_t(survivorCap_)});computeBarrier(command);}
   kernels_[14]->append(command,{layout_.cells,2,0,0,int32_t(survivorCap_)});computeBarrier(command);
   kernels_[14]->append(command,{layout_.cells,3,0,0,int32_t(survivorCap_)});computeBarrier(command);
   kernels_[14]->append(command,{layout_.cells,4,0,0,int32_t(survivorCap_)});computeBarrier(command);
   if(config_.beamCount){kernels_[12]->append(command,{layout_.cells,0,0,0,int32_t(survivorCap_)});computeBarrier(command);}
   appendStableCompaction(command,kernels_,layout_.cells,0);
   kernels_[7]->append(command,{layout_.cells,0,0,0,0});
   computeBarrier(command);
   timestamps_->end(command,4);
   timestamps_->begin(command,5);
   timestamps_->end(command,5);
   if(!deferAdvance){kernels_[11]->append(command,{1,0,0,0,0});computeBarrier(command);}
   return;
  }
  kernels_[0]->append(command,{layout_.cells,0,0,0,0});
  barrier(command);
  if(tbd){
   kernels_[10]->append(command,{layout_.cells,0,0,0,0},tbdLocalSize_);barrier(command);
   kernels_[10]->append(command,{layout_.cells,1,0,0,0},tbdLocalSize_);barrier(command);
   kernels_[10]->append(command,{layout_.cells,2,0,0,0},tbdLocalSize_);barrier(command);
  }
  else {VkBufferCopy powerCopy{0,0,integration_->bytes};
   vkCmdCopyBuffer(command,currentPower_->handle,integration_->handle,1,&powerCopy);barrier(command);}
  kernels_[1]->append(command,{layout_.cells,0,0,0,0});
  barrier(command);
  kernels_[13]->append(command,{1,0,0,0,0});
  barrier(command);
  if(config_.detection){kernels_[2]->append(command,{layout_.cells,0,0,0,0});
  barrier(command);}timestamps_->end(command,0);
  if(config_.detection){
   timestamps_->begin(command,1);
   if(tbd){
    timestamps_->begin(command,6);
    for(uint32_t pass=1;pass<=banks+2u;++pass){
     kernels_[1]->append(command,{layout_.cells,pass,0,0,0});barrier(command);
     kernels_[13]->append(command,{1,pass,0,0,0});barrier(command);}
    timestamps_->end(command,6);
    timestamps_->begin(command,7);
    for(uint32_t pass=1;pass<=banks+2u;++pass){
     appendCfar(command,pass,1,1);barrier(command);}
    timestamps_->end(command,7);
   }else{
    timestamps_->begin(command,6);
    timestamps_->end(command,6);
    timestamps_->begin(command,7);
    appendCfar(command,0,1,0);barrier(command);
    timestamps_->end(command,7);
   }
   timestamps_->end(command,1);
   for(uint32_t stage=2;stage<=3;++stage){timestamps_->begin(command,stage);
    if(tbd)for(uint32_t pass=1;pass<=banks+2u;++pass){kernels_[stage+2]->append(command,{layout_.cells,0,pass,0,0});barrier(command);}
    else {kernels_[stage+2]->append(command,{layout_.cells,0,0,0,0});barrier(command);}
    timestamps_->end(command,stage);}
   timestamps_->begin(command,4);
   if(tbd){kernels_[14]->append(command,{layout_.cells,0,0,0,0});barrier(command);
    for(uint32_t pass=1;pass<=banks+2u;++pass){kernels_[14]->append(command,{layout_.cells,1,pass,0,0});barrier(command);}
    kernels_[14]->append(command,{layout_.cells,2,0,0,0});barrier(command);
    kernels_[14]->append(command,{layout_.cells,3,0,0,0});barrier(command);
    kernels_[14]->append(command,{layout_.cells,4,0,0,0});barrier(command);
    if(config_.beamCount){kernels_[12]->append(command,{layout_.cells,0,0,0,0});barrier(command);}}
   appendStableCompaction(command,kernels_,layout_.cells,0);
   kernels_[7]->append(command,{layout_.cells,0,0,0,0});
   barrier(command);
   timestamps_->end(command,4);
  }
  if(!config_.omitFinalDisplay){
   timestamps_->begin(command,5);
   kernels_[2]->append(command,{layout_.cells,config_.amplitudeOutput?3u:1u,0,0,0});
   barrier(command);
   timestamps_->end(command,5);
  }
  if(!deferAdvance){
   if(tbd){kernels_[11]->append(command,{1,0,0,0,0});barrier(command);}
   if(!productsOnly_){downloadMetadataHeader(command);barrier(command);hostRead(command);}
  }
 }
 struct InlineStagingLayout {
  uint32_t detCap=0;
  bool includeDisplay=false,includeFlags=false,includeDetCells=false;
  uint64_t displayOffset=0,displayBytes=0;
  uint64_t flagsOffset=0,flagsBytes=0;
  uint64_t detectionsOffset=0,detectionsBytes=0;
  uint64_t detCellsOffset=0,detCellsBytes=0;
  uint64_t totalBytes=0;
 };
 InlineStagingLayout inlineStagingLayout(uint32_t requestedDetCap)const{
  InlineStagingLayout il{};
  il.detCap=config_.detection?std::min<uint32_t>(layout_.cells,requestedDetCap):0u;
  il.includeDisplay=!config_.omitFinalDisplay;
  il.includeFlags=config_.detection&&config_.integrationCpis>1u;
  il.includeDetCells=config_.detection&&config_.integrationCpis>1u;
  auto alloc=[&](uint64_t bytes)->uint64_t{
   il.totalBytes=(il.totalBytes+15u)&~uint64_t(15u);
   const uint64_t off=il.totalBytes;
   il.totalBytes+=bytes;
   return off;
  };
  if(il.includeDisplay){il.displayBytes=uint64_t(layout_.cells)*8u;il.displayOffset=alloc(il.displayBytes);}
  if(il.includeFlags){il.flagsBytes=uint64_t(layout_.cells)*4u;il.flagsOffset=alloc(il.flagsBytes);}
  if(il.detCap){il.detectionsBytes=uint64_t(il.detCap)*32u;il.detectionsOffset=alloc(il.detectionsBytes);}
  if(il.includeDetCells&&il.detCap){il.detCellsBytes=uint64_t(il.detCap)*4u;il.detCellsOffset=alloc(il.detCellsBytes);}
  return il;
 }
 void appendMetadataDownload(VkCommandBuffer command){
  if(!productsOnly_)downloadMetadataHeader(command);
 }
 void appendInlineStaging(VkCommandBuffer command,Buffer& staging,const InlineStagingLayout& il){
  if(!il.totalBytes)return;
  if(staging.bytes<il.totalBytes)throw std::invalid_argument("Inline postprocess staging too small");
  std::vector<VkBufferCopy> regions;
  regions.reserve(4);
  if(il.displayBytes)regions.push_back({uint64_t(layout_.powers)*4u,il.displayOffset,il.displayBytes});
  if(il.flagsBytes)regions.push_back({uint64_t(layout_.flags)*4u,il.flagsOffset,il.flagsBytes});
  if(il.detectionsBytes)regions.push_back({uint64_t(layout_.records)*4u,il.detectionsOffset,il.detectionsBytes});
  if(il.detCellsBytes)regions.push_back({uint64_t(layout_.indices)*4u,il.detCellsOffset,il.detCellsBytes});
  if(!regions.empty())vkCmdCopyBuffer(command,scratch_.handle,staging.handle,uint32_t(regions.size()),regions.data());
 }
 bool copyStagedOutputs(PostprocessOutputs out,Buffer& staging,const InlineStagingLayout& il){
  validateOutputs(out);
  const auto s=checkStatus();
  if(out.levels||out.unflooredSnr||out.cfar||out.centroid)return false;
  if(s[detectionCount]>il.detCap||staging.bytes<il.totalBytes)return false;
  if((out.display!=nullptr)!=il.includeDisplay)return false;
  if((out.decisionFlags!=nullptr)!=il.includeFlags)return false;
  if((out.detectionCells!=nullptr)!=il.includeDetCells)return false;
  if(il.totalBytes)staging.invalidate(0,il.totalBytes);
  const auto* base=static_cast<const unsigned char*>(staging.mapped);
  if(il.displayBytes)std::memcpy(out.display,base+il.displayOffset,size_t(il.displayBytes));
  if(il.flagsBytes)std::memcpy(out.decisionFlags,base+il.flagsOffset,size_t(il.flagsBytes));
  const uint64_t detBytes=uint64_t(s[detectionCount])*32u;
  if(detBytes)std::memcpy(out.detections,base+il.detectionsOffset,size_t(detBytes));
  const uint64_t cellBytes=uint64_t(s[detectionCount])*4u;
  if(il.includeDetCells&&cellBytes)std::memcpy(out.detectionCells,base+il.detCellsOffset,size_t(cellBytes));
  const auto* words=static_cast<const uint32_t*>(metadataHost_->mapped);
  const uint32_t cfarDiagnostic=config_.integrationCpis>2?words[61]:s[cfarAccepted],
   centroidDiagnostic=config_.integrationCpis>2?words[62]:s[centroidKept];
  out.metrics->noisePower=getD(words,64);
  out.metrics->maxPower=getD(words,66);
  out.metrics->cfarCount=s[cfarAccepted];
  out.metrics->centroidCount=s[centroidKept];
  out.metrics->detectionCount=s[detectionCount];
  out.metrics->cfarDiagnosticCount=cfarDiagnostic;
  out.metrics->centroidDiagnosticCount=centroidDiagnostic;
  out.metrics->availableCpis=config_.integrationCpis>2?std::min(words[79],config_.integrationCpis):
   config_.integrationCpis==2?(s[28]?2u:1u):1u;
  out.metrics->detectorObserved=observeDetector_&&config_.detection;
  out.metrics->evaluatedCells=words[63];
  if((!out.metrics->detectorObserved&&words[63])||
     (out.metrics->detectorObserved&&(words[63]>s[cfarCells]||s[cfarAccepted]>words[63])))
   throw std::runtime_error("GPU observed CFAR population differs from executed tests evaluatedCells="+
    std::to_string(words[63])+" cfarCells="+std::to_string(s[cfarCells])+
    " cfarAccepted="+std::to_string(s[cfarAccepted])+" detectorPasses="+
    std::to_string(config_.integrationCpis>2?track_before_detect::detectorPassCount(config_.integrationCpis):1u)+
    " observed="+std::to_string(out.metrics->detectorObserved));
  return true;
 }
 std::array<uint32_t,statusWords> checkStatus(){
  metadataHost_->invalidate(0,uint64_t(hostMetaWords)*4);
  std::array<uint32_t,statusWords> s{};
  std::memcpy(s.data(),metadataHost_->mapped,sizeof(s));
  evidenceStatus_=s;
  if(s[error])throw ClutterRejected("GPU postprocess numeric rejection code="+std::to_string(s[error]));
  const uint32_t motionEcho=track_before_detect::motionEcho({config_.integrationDelayMotionBins,
    config_.integrationDopplerMotionBins,config_.integrationDelayDriftPerHz!=0});
  if(s[18]!=uint32_t(config_.epoch)||s[19]!=uint32_t(config_.epoch>>32)||s[20]!=(config_.detection?1u:0u)||s[21]!=rows_||s[22]!=columns_||s[27]!=config_.integrationCpis||s[29]!=motionEcho||s[30]!=config_.integrationBeamTolerance||s[31]!=config_.beamCount)throw std::runtime_error("GPU postprocess configuration echo mismatch");
  if(s[levelCells]!=layout_.cells||s[metricCells]!=layout_.cells||s[displayCells]!=(config_.omitFinalDisplay?0u:layout_.cells))
   throw std::runtime_error("GPU postprocess map coverage mismatch");
  const bool tbd=config_.integrationCpis>2;
  const uint32_t detectorPasses=tbd?track_before_detect::detectorPassCount(config_.integrationCpis):1u;
  if(config_.detection){if(s[cfarCells]!=layout_.cells*detectorPasses||s[trainingAdds]!=expectedTrainingAdds_*detectorPasses||s[cfarAccepted]>layout_.cells*detectorPasses||
    s[centroidExamined]!=s[cfarAccepted]||s[centroidKept]>s[centroidExamined]||s[interpolationExamined]!=s[centroidKept]||
    s[interpolationRejected]>s[interpolationExamined]||s[detectionCount]>s[interpolationExamined]-s[interpolationRejected]||
    (!tbd&&s[detectionCount]!=s[interpolationExamined]-s[interpolationRejected])||
    s[compactCells]!=layout_.cells||s[recordCells]!=s[detectionCount]||
    s[refinedCandidates]!=(tbd&&config_.beamCount?s[detectionCount]:0u))throw std::runtime_error("GPU postprocess detection coverage mismatch");}
  else for(uint32_t i=cfarCells;i<=centroidDiagnosticRecords;++i)if(s[i])throw std::runtime_error("Disabled GPU detection executed work");
  const uint32_t kinds=s[compactKinds],passes=(kinds&1u)+((kinds>>1u)&1u)+((kinds>>2u)&1u);
  if((config_.detection?(!(kinds&1u)||(kinds&~7u)):(kinds!=0u))||
     s[compactTileCounts]!=passes*((layout_.cells+127u)/128u)||s[compactPrefixTiles]!=s[compactTileCounts]||
     s[compactScatterCells]!=passes*layout_.cells)
   throw std::runtime_error("GPU stable compaction coverage mismatch");
  const auto* metadata=static_cast<const uint32_t*>(metadataHost_->mapped);
  if(s[cfarDiagnosticRecords]&&s[cfarDiagnosticRecords]!=(tbd?metadata[61]:s[cfarAccepted]))throw std::runtime_error("GPU CFAR diagnostic coverage mismatch");
  if(s[centroidDiagnosticRecords]&&s[centroidDiagnosticRecords]!=(tbd?metadata[62]:s[centroidKept]))throw std::runtime_error("GPU centroid diagnostic coverage mismatch");
  return s;
 }
 void validateOutputs(PostprocessOutputs out)const{
  const auto optional=[&](const void* p,size_t n){return (!p&&!n)||(p&&n==layout_.cells);};
  if(!optional(out.levels,out.levelCount)||!optional(out.unflooredSnr,out.unflooredSnrCount)||
     !optional(out.cfar,out.cfarCapacity)||!optional(out.centroid,out.centroidCapacity)||
     !optional(out.decisionFlags,out.decisionFlagCount)||!optional(out.detectionCells,out.detectionCellCapacity)||
     (!config_.detection&&(out.unflooredSnr||out.cfar||out.centroid||out.decisionFlags||out.detectionCells))||
     !out.metrics||
     (config_.omitFinalDisplay?(out.display!=nullptr||out.displayCount!=0):(!out.display||out.displayCount!=layout_.cells))||
     (config_.detection?(!out.detections||out.detectionCapacity!=layout_.cells):(out.detections||out.detectionCapacity)))
   throw std::invalid_argument("GPU postprocess output dimensions changed");
  std::vector<std::pair<uintptr_t,uintptr_t>> ranges;
  const auto add=[&](const void* p,size_t count,size_t width){if(!p)return;
   const uintptr_t start=reinterpret_cast<uintptr_t>(p);
   if(count>SIZE_MAX/width||count*width>UINTPTR_MAX-start)throw std::invalid_argument("GPU postprocess host range overflow");
   ranges.emplace_back(start,start+count*width);};
  add(out.metrics,1,sizeof(PostprocessMetrics));
  add(out.display,out.displayCount,8);
  add(out.detections,out.detectionCapacity,32);
  add(out.levels,out.levelCount,8);
  add(out.unflooredSnr,out.unflooredSnrCount,8);
  add(out.cfar,out.cfarCapacity,32);
  add(out.centroid,out.centroidCapacity,32);
  add(out.decisionFlags,out.decisionFlagCount,4);
  add(out.detectionCells,out.detectionCellCapacity,4);
  add(fused_.mapped,size_t(fused_.bytes),1);
  add(scratch_.mapped,size_t(scratch_.bytes),1);
  add(staging_.mapped,size_t(staging_.bytes),1);
  add(metadata_->mapped,size_t(metadata_->bytes),1);
  add(metadataHost_->mapped,size_t(metadataHost_->bytes),1);
  add(integration_->mapped,size_t(integration_->bytes),1);
  for(size_t i=0;i<ranges.size();++i)for(size_t j=0;j<i;++j)if(ranges[i].first<ranges[j].second&&ranges[j].first<ranges[i].second)
   throw std::invalid_argument("GPU postprocess host buffers overlap");
 }
 void copyOutputs(PostprocessOutputs out){
  validateOutputs(out);
  const auto s=checkStatus();
  // Map-only temporal execution previously submitted and fenced once per
  // host output. Those independent waits dominate short GPU kernels and make
  // otherwise qualified multi-lane AUTO routes miss live cadence. Copy the
  // already-complete regions in one command whenever they fit the existing
  // bounded staging allocation; extreme all-cell detection output retains the
  // exact chunked fallback below.
  std::vector<ReadbackCopy> copies;
  if(!config_.omitFinalDisplay)
   copies.push_back({uint64_t(layout_.powers)*4,0,uint64_t(layout_.cells)*8,out.display});
  copies.push_back({uint64_t(layout_.records)*4,0,uint64_t(s[detectionCount])*32,out.detections});
  if(out.levels)copies.push_back({uint64_t(layout_.levels)*4,0,uint64_t(layout_.cells)*8,out.levels});
  if(out.unflooredSnr)copies.push_back({uint64_t(layout_.snr)*4,0,uint64_t(layout_.cells)*8,out.unflooredSnr});
  if(out.decisionFlags)copies.push_back({uint64_t(layout_.flags)*4,0,uint64_t(layout_.cells)*4,out.decisionFlags});
  if(out.detectionCells)copies.push_back({uint64_t(layout_.indices)*4,0,uint64_t(s[detectionCount])*4,out.detectionCells});
  if(!copyTogether(copies))for(const auto& request:copies)if(request.bytes)
   copy(request.source,request.target,request.bytes);
  if(out.decisionFlags){
   if(config_.integrationCpis<=1)for(size_t i=0;i<out.decisionFlagCount;++i)out.decisionFlags[i]&=7u;}
  const auto* words=static_cast<const uint32_t*>(metadataHost_->mapped);
  const uint32_t cfarDiagnostic=config_.integrationCpis>2?words[61]:s[cfarAccepted],
   centroidDiagnostic=config_.integrationCpis>2?words[62]:s[centroidKept];
  if(out.cfar)copyDiagnostic(1,out.cfar,cfarDiagnostic);
  if(out.centroid)copyDiagnostic(2,out.centroid,centroidDiagnostic);
  out.metrics->noisePower=getD(words,64);
  out.metrics->maxPower=getD(words,66);
  out.metrics->cfarCount=s[cfarAccepted];
  out.metrics->centroidCount=s[centroidKept];
  out.metrics->detectionCount=s[detectionCount];
  out.metrics->cfarDiagnosticCount=cfarDiagnostic;
  out.metrics->centroidDiagnosticCount=centroidDiagnostic;
  out.metrics->availableCpis=config_.integrationCpis>2?std::min(words[79],config_.integrationCpis):
   config_.integrationCpis==2?(s[28]?2u:1u):1u;
  out.metrics->detectorObserved=observeDetector_&&config_.detection;
  out.metrics->evaluatedCells=words[63];
  if((!out.metrics->detectorObserved&&words[63])||
     (out.metrics->detectorObserved&&(words[63]>s[cfarCells]||s[cfarAccepted]>words[63])))
   throw std::runtime_error("GPU observed CFAR population differs from executed tests evaluatedCells="+
    std::to_string(words[63])+" cfarCells="+std::to_string(s[cfarCells])+
    " cfarAccepted="+std::to_string(s[cfarAccepted])+" detectorPasses="+
    std::to_string(config_.integrationCpis>2?track_before_detect::detectorPassCount(config_.integrationCpis):1u)+
    " observed="+std::to_string(out.metrics->detectorObserved));
 }
private:
 // Optional qualifier materialization: original flags/SNRs survive interpolation.
 // Final records must be copied first; this reuses their now-dead device region.
 void copyDiagnostic(uint32_t kind,PostprocessDetection* target,uint32_t expected){
  gpu_reference::CommandOwner command(context_);
  command.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command.command,&begin),"postprocess diagnostic recording");
  barrier(command.command);
  appendStableCompaction(command.command,kernels_,layout_.cells,kind);
  kernels_[7]->append(command.command,{layout_.cells,kind,0,0,0});
  barrier(command.command);
  downloadMetadataHeader(command.command);
  barrier(command.command);
  hostRead(command.command);
  check(vkEndCommandBuffer(command.command),"postprocess diagnostic recording");
  gpu_reference::submitAndWait(context_,command.command,"postprocess diagnostic");
  const auto s=checkStatus();
  if(s[diagnosticCount]!=expected||s[kind==1?cfarDiagnosticRecords:centroidDiagnosticRecords]!=expected)throw std::runtime_error("GPU postprocess diagnostic count mismatch");
  if(expected)copy(uint64_t(layout_.records)*4,target,uint64_t(expected)*32);
 }
public:
 void log(uint64_t frame){const auto s=checkStatus();
 context_.diagnostics.stream()<<std::setprecision(12)<<"GPU_POSTPROCESS_READY frame="<<frame<<" epoch="<<config_.epoch<<" detection="<<config_.detection<<" tracker=0"
  <<" device_epoch_low="<<s[18]<<" device_epoch_high="<<s[19]<<" device_detection="<<s[20]<<" device_rows="<<s[21]<<" device_columns="<<s[22]
  <<" device_level_cells="<<s[levelCells]<<" device_metric_cells="<<s[metricCells]<<" device_display_cells="<<s[displayCells]
  <<" device_cfar_cells="<<s[cfarCells]<<" device_training_adds="<<s[trainingAdds]<<" device_cfar_accepted="<<s[cfarAccepted]
  <<" device_centroid_examined="<<s[centroidExamined]<<" device_centroid_kept="<<s[centroidKept]
  <<" device_interpolation_examined="<<s[interpolationExamined]<<" device_interpolation_rejected="<<s[interpolationRejected]
  <<" device_compact_cells="<<s[compactCells]<<" device_records="<<s[recordCells]<<" detection_count="<<s[detectionCount]
  <<" device_cfar_diagnostic_records="<<s[cfarDiagnosticRecords]<<" device_centroid_diagnostic_records="<<s[centroidDiagnosticRecords]
  <<" device_compact_tile_counts="<<s[compactTileCounts]<<" device_compact_prefix_tiles="<<s[compactPrefixTiles]
  <<" device_compact_scatter_cells="<<s[compactScatterCells]<<" device_compact_kinds="<<s[compactKinds]
  <<" integration_cpis="<<s[27]<<" delay_motion_bins="<<(s[29]&0xffffu)<<" doppler_motion_bins="<<((s[29]>>16u)&31u)<<" fractional_delay="<<bool(s[29]&track_before_detect::fractionalDelayFlag)<<" integration_beam_tolerance="<<s[30]<<" beam_count="<<s[31]
  <<" track_before_detect="<<(config_.integrationCpis>2)<<" tbd_banks="<<(config_.integrationCpis>2?track_before_detect::bankCount(config_.integrationCpis):0)
  <<" joint_angle_tbd="<<(config_.integrationCpis>2&&config_.integrationBeamTolerance!=UINT32_MAX)
  <<" bearing_manifold="<<(config_.bearingManifoldResponses.empty()?"ideal":"measured")
  <<" bearing_exclusion_bins="<<config_.bearingExclusionBins
  <<" coherent_refined_candidates="<<s[refinedCandidates]<<" scratch_bytes="<<layout_.bytes
  <<" fractional_offset_table_bytes="<<(config_.integrationCpis>2?uint64_t(track_before_detect::fractionalDelayTableWords(rows_,config_.integrationCpis,config_.integrationDopplerMotionBins,config_.integrationDelayDriftPerHz))*4:0)
  <<" gpu_map_ms="<<timestamps_->milliseconds(0)<<" gpu_display_ms="<<(config_.omitFinalDisplay?0.0:timestamps_->milliseconds(5));
  if(config_.detection){
   const double cfarStageMs=timestamps_->milliseconds(1);
   context_.diagnostics.stream()<<" gpu_cfar_ms="<<cfarStageMs;
   double bankMetricsMs=0.0,cfarOnlyMs=0.0;
   if(!useTiled32_){
    bankMetricsMs=timestamps_->milliseconds(6);
    cfarOnlyMs=timestamps_->milliseconds(7);
    context_.diagnostics.stream()<<" gpu_bank_metrics_ms="<<bankMetricsMs<<" gpu_cfar_only_ms="<<cfarOnlyMs;
   }
   context_.diagnostics.stream()<<" gpu_centroid_ms="<<timestamps_->milliseconds(2)<<" gpu_interpolation_ms="<<timestamps_->milliseconds(3)<<" gpu_compact_ms="<<timestamps_->milliseconds(4);
   if(cfarLogStats_&&!useTiled32_){
    const auto st=cfarSharedStats();
    const char* mode=useSharedSumFf_?(cfarShadow_?"shadow":(cfarForceRepair_?"force_repair":"shared_sum")):"baseline";
    std::fprintf(stderr,"VW_CFAR_STATS frame=%llu mode=%s cfar_stage_ms=%.6f bank_metrics_ms=%.6f cfar_only_ms=%.6f cert_reject=%u cert_accept=%u repaired=%u unsafe_tiles=%u accepted=%u\n",
     static_cast<unsigned long long>(frame),mode,cfarStageMs,bankMetricsMs,cfarOnlyMs,
     st.certifiedRejected,st.certifiedAccepted,st.repaired,st.unsafeTiles,s[cfarAccepted]);
   }
  }
  context_.diagnostics.stream()<<" cpu_map_calls=0 cpu_cfar_calls=0 cpu_centroid_calls=0 cpu_interpolation_calls=0 cpu_conversion_calls=0\n";
 }
};
// Map-only execution adapter for the same qualified kernels. No FFT/reference/
// clutter capacity is admitted or allocated at this post-fusion boundary.
class MapStage {
 Context& context_;
 Buffer upload_,fused_,scratch_,staging_;
 Stage stage_;
 gpu_reference::CommandOwner frame_,reset_;
 static PostprocessConfig deviceConfig(PostprocessConfig config){config.deviceHistory=true;return config;}
 void submit(VkCommandBuffer command){
  ensureContextNotTimedOut(context_,"temporal map submit");
  VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};info.commandBufferCount=1;info.pCommandBuffers=&command;
  check(vkQueueSubmit(context_.queue,1,&info,context_.fence),"temporal map submit");
  checkFenceWait(context_, context_.fence, waitFenceBounded(context_, context_.fence, "temporal map fence"),"temporal map fence");
  check(vkResetFences(context_.device,1,&context_.fence),"temporal map fence reset");
 }
public:
 MapStage(Context& context,const PostprocessConfig& config,uint32_t fs)
  :context_(context),
   upload_(context,uint64_t(config.delayAxis.size())*config.dopplerAxis.size()*16,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
   fused_(context,upload_.bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
   scratch_(context,layout(uint32_t(config.dopplerAxis.size()),uint32_t(config.delayAxis.size()),
    config.integrationCpis).bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
   staging_(context,upload_.bytes,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT),
   stage_(context,deviceConfig(config),uint32_t(config.dopplerAxis.size()),uint32_t(config.delayAxis.size()),
    fs,fused_,scratch_,staging_),frame_(context),reset_(context){
  if(config.beamCount||config.tracker)throw std::invalid_argument("Temporal map seam requires noncoherent host tracking");
  stage_.observeDetector(true);
  frame_.allocate();reset_.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(frame_.command,&begin),"temporal map recording");
  VkBufferCopy copy{0,0,upload_.bytes};vkCmdCopyBuffer(frame_.command,upload_.handle,fused_.handle,1,&copy);
  barrier(frame_.command);stage_.append(frame_.command);
  check(vkEndCommandBuffer(frame_.command),"temporal map recording end");
  check(vkBeginCommandBuffer(reset_.command,&begin),"temporal map reset recording");
  stage_.appendInputReset(reset_.command);
  check(vkEndCommandBuffer(reset_.command),"temporal map reset recording end");
  reset();
 }
 void reset(){submit(reset_.command);stage_.completeInputReset();}
 void upload(const std::complex<double>* values){
  if(!values)throw std::invalid_argument("Temporal map input absent");
  std::memcpy(upload_.mapped,values,size_t(upload_.bytes));upload_.flush(0,upload_.bytes);
 }
 void execute(){submit(frame_.command);}
 void readback(PostprocessOutputs output){stage_.copyOutputs(output);}
 double milliseconds(uint32_t stage){return stage_.milliseconds(stage);}
 bool cfarSharedSumEnabled()const{return stage_.cfarSharedSumEnabled();}
 CfarSharedStats cfarSharedStats()const{return stage_.cfarSharedStats();}
 const std::array<uint32_t,32>& evidenceStatus()const{return stage_.evidenceStatus();}
};
} // namespace gpu_postprocess
