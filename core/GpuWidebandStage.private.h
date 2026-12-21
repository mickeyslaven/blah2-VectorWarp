#pragma once
// Shared FFT channelizer owner. Include after the matching Vulkan resources.
#include "SharedSourceTrace.private.h"
#include "process/ambiguity/GpuWidebandChannelizer.h"
#include "process/ambiguity/GpuWidebandGather.h"
#include "process/conditioning/SamplePhase.h"
#include <fftw3.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <vector>
namespace blah2::wideband_stage
{
namespace {
// Offline SC16 fixture contract: one word per sample, I in the low half,
// Q in the high half, both scaled by 2^-15 as in BLAH2IQ v1 S16 replay.
// This is an explicit input representation, never inferred from FC32.
struct PackedSc16View {
 std::vector<const uint32_t*> channels;
 size_t samples=0;
};
struct PackedDecodePush { uint32_t count,start,inputStride,rawStride,overlap; };
constexpr const char* packedDecodeSource=R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Packed{uint words[];};
layout(binding=1) writeonly buffer Raw{vec2 values[];};
layout(push_constant) uniform P{uint count;uint start;uint inputStride;uint rawStride;uint overlap;}p;
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uint channel=gl_WorkGroupID.z;
 uint sampleIndex=p.start+i;
 int word=int(words[channel*p.inputStride+sampleIndex]);
 values[channel*p.rawStride+p.overlap+sampleIndex]=
   vec2(bitfieldExtract(word,0,16),bitfieldExtract(word,16,16))*(1.0/32768.0);
}
)glsl";

constexpr const char* packSource=R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint SPEC_FFT=0u;
layout(constant_id=1) const uint SPEC_WGS_PER_SLOT=0u;
layout(constant_id=2) const uint SPEC_WGS_SHIFT=0u;
layout(binding=0) readonly buffer Raw{vec2 raw[];};
layout(binding=1) readonly buffer Lanes{uvec4 words[];};
layout(binding=2) writeonly buffer Work{vec2 work[];};
layout(binding=3) readonly buffer Turns{vec2 turns[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;
const float tau=6.283185307179586476925286766559;
int reducePhaseIndex(int index,uint period){uint mask=period-1u;if((period&mask)==0u)return int(uint(index)&mask);int value=index%int(period);return value<0?value+int(period):value;}
uint rowSlot(uint column);
void main(){
 uint fftLen=SPEC_FFT!=0u?SPEC_FFT:p.fft;
 uint column,slot,j;
 if(SPEC_WGS_PER_SLOT!=0u){
  uint wg=gl_WorkGroupID.x;
  if(SPEC_WGS_PER_SLOT==1u){slot=wg;j=gl_LocalInvocationID.x;}
  else if(SPEC_WGS_SHIFT!=0u){slot=wg>>SPEC_WGS_SHIFT;j=((wg&(SPEC_WGS_PER_SLOT-1u))<<7u)+gl_LocalInvocationID.x;}
  else{uint wgsDiv=max(SPEC_WGS_PER_SLOT,1u);slot=wg/wgsDiv;j=((wg-slot*wgsDiv)<<7u)+gl_LocalInvocationID.x;}
  if(slot>=p.blocks)return;
  column=(wg<<7u)+gl_LocalInvocationID.x;
 }else{
  column=gl_GlobalInvocationID.x;
  if(column>=p.count)return;
  slot=rowSlot(column);j=column-slot*fftLen;
 }
 uint channel=gl_WorkGroupID.y,lane=gl_WorkGroupID.z;
 uint i=(lane*p.channels+channel)*p.count+column;
 if(slot>=p.activeBlocks){work[i]=vec2(0);return;}uint block=p.firstBlock+slot;
 uvec4 b=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];int sampleIndex=int(block*p.hop+j)-int(p.overlap);
 if(sampleIndex<0&&uint(-sampleIndex)>b.z){work[i]=vec2(0);return;}if(sampleIndex>=int(p.inputSamples)){work[i]=vec2(0);return;}
 vec2 x=raw[channel*p.stride+uint(int(p.overlap)+sampleIndex)];
 vec2 turn,base;if(d.w!=0u){turn=turns[d.z+uint(reducePhaseIndex(sampleIndex,d.w))];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}else{uint phaseIndex=uint(sampleIndex+int(p.overlap));turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}
 work[i]=vec2(x.x*(base.x*turn.x-base.y*turn.y)-x.y*(base.x*turn.y+base.y*turn.x),x.x*(base.x*turn.y+base.y*turn.x)+x.y*(base.x*turn.x-base.y*turn.y));})glsl";
constexpr const char* productSource=R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint SPEC_FFT=0u;
layout(constant_id=1) const uint SPEC_WGS_PER_SLOT=0u;
layout(constant_id=2) const uint SPEC_WGS_SHIFT=0u;
layout(binding=0) buffer Work{vec2 work[];};layout(binding=1) readonly buffer Spectra{vec2 spectra[];};layout(binding=2) readonly buffer Lanes{uvec4 words[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;
uint rowSlot(uint column);
void main(){
 uint fftLen=SPEC_FFT!=0u?SPEC_FFT:p.fft;
 uint column,slot,j;
 if(SPEC_WGS_PER_SLOT!=0u){
  uint wg=gl_WorkGroupID.x;
  if(SPEC_WGS_PER_SLOT==1u){slot=wg;j=gl_LocalInvocationID.x;}
  else if(SPEC_WGS_SHIFT!=0u){slot=wg>>SPEC_WGS_SHIFT;j=((wg&(SPEC_WGS_PER_SLOT-1u))<<7u)+gl_LocalInvocationID.x;}
  else{uint wgsDiv=max(SPEC_WGS_PER_SLOT,1u);slot=wg/wgsDiv;j=((wg-slot*wgsDiv)<<7u)+gl_LocalInvocationID.x;}
  if(slot>=p.blocks)return;
  column=(wg<<7u)+gl_LocalInvocationID.x;
 }else{
  column=gl_GlobalInvocationID.x;
  if(column>=p.count)return;
  slot=rowSlot(column);j=column-slot*fftLen;
 }
 uint channel=gl_WorkGroupID.y,lane=gl_WorkGroupID.z;
 uint i=(lane*p.channels+channel)*p.count+column;
 uint spec=words[lane*4u+1u].w;vec2 a=work[i],b=spectra[spec*fftLen+j];work[i]=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);})glsl";
constexpr const char* sharedPackSource=R"glsl(#version 450
layout(local_size_x=128) in;layout(binding=0) readonly buffer Raw{vec2 raw[];};layout(binding=1) readonly buffer Lanes{uvec4 words[];};layout(binding=2) writeonly buffer Forward{vec2 forwardData[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;
void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;uint batch=i/p.fft,j=i-batch*p.fft,channel=batch/p.blocks,slot=batch-channel*p.blocks;if(slot>=p.activeBlocks){forwardData[i]=vec2(0);return;}uint block=p.firstBlock+slot;int sampleIndex=int(block*p.hop+j)-int(p.overlap);uint history=words[1].z;if(sampleIndex<0&&uint(-sampleIndex)>history){forwardData[i]=vec2(0);return;}if(sampleIndex>=int(p.inputSamples)){forwardData[i]=vec2(0);return;}forwardData[i]=raw[channel*p.stride+uint(int(p.overlap)+sampleIndex)];})glsl";
constexpr const char* sharedProductSource=R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint SPEC_FFT=0u;
layout(constant_id=1) const uint SPEC_WGS_PER_SLOT=0u;
layout(constant_id=2) const uint SPEC_WGS_SHIFT=0u;
layout(constant_id=3) const uint SPEC_PHASE_MODE=0u;
layout(binding=0) readonly buffer Forward{vec2 forwardData[];};layout(binding=1) readonly buffer Spectra{vec2 spectra[];};layout(binding=2) readonly buffer Lanes{uvec4 words[];};layout(binding=3) writeonly buffer Work{vec2 work[];};layout(binding=4) readonly buffer Turns{vec2 turns[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;
uint rowSlot(uint column);
void main(){
 uint fftLen=SPEC_FFT!=0u?SPEC_FFT:p.fft;
 uint column,slot,j;
 if(SPEC_WGS_PER_SLOT!=0u){
  uint wg=gl_WorkGroupID.x;
  if(SPEC_WGS_PER_SLOT==1u){slot=wg;j=gl_LocalInvocationID.x;}
  else if(SPEC_WGS_SHIFT!=0u){slot=wg>>SPEC_WGS_SHIFT;j=((wg&(SPEC_WGS_PER_SLOT-1u))<<7u)+gl_LocalInvocationID.x;}
  else{uint wgsDiv=max(SPEC_WGS_PER_SLOT,1u);slot=wg/wgsDiv;j=((wg-slot*wgsDiv)<<7u)+gl_LocalInvocationID.x;}
  if(slot>=p.blocks)return;
  column=(wg<<7u)+gl_LocalInvocationID.x;
 }else{
  column=gl_GlobalInvocationID.x;
  if(column>=p.count)return;
  slot=rowSlot(column);j=column-slot*fftLen;
 }
 uint channel=gl_WorkGroupID.y,lane=gl_WorkGroupID.z;
 uint i=(lane*p.channels+channel)*p.count+column;
 if(slot>=p.activeBlocks){work[i]=vec2(0);return;}
 uvec4 b0=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];
 uint source=j+c.z;if(source>=fftLen)source-=fftLen;
 vec2 a=forwardData[(channel*p.blocks+slot)*fftLen+source],b=spectra[b0.w*fftLen+j];
 uint block=p.firstBlock+slot;
 vec2 turn,base;
 if(SPEC_PHASE_MODE==1u){turn=turns[d.z+(block&(d.w-1u))];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}
 else if(SPEC_PHASE_MODE==2u){uint mask=d.w-1u;uint phaseIdx=((d.w&mask)==0u)?(block&mask):(block%d.w);turn=turns[d.z+phaseIdx];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}
 else if(d.w!=0u){uint mask=d.w-1u;uint phaseIdx=((d.w&mask)==0u)?(block&mask):(block%d.w);turn=turns[d.z+phaseIdx];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}
 else{uint phaseIndex=block*p.hop;turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}
 vec2 rotated=vec2(a.x*(base.x*turn.x-base.y*turn.y)-a.y*(base.x*turn.y+base.y*turn.x),a.x*(base.x*turn.y+base.y*turn.x)+a.y*(base.x*turn.x-base.y*turn.y));
 work[i]=vec2(rotated.x*b.x-rotated.y*b.y,rotated.x*b.y+rotated.y*b.x);})glsl";
// firstRemainder (a0.z) is in [0,d), so phaseOffset mod d is a0.z
// even when the zero-remainder lane takes phaseOffset = d. Both paths use it.
constexpr const char* foldedProductSource=R"glsl(#version 450
layout(local_size_x=128) in;
layout(constant_id=0) const uint SPEC_FFT=0u;
layout(constant_id=1) const uint SPEC_INVERSE=0u;
layout(constant_id=2) const uint SPEC_DECIMATION=0u;
layout(constant_id=3) const uint SPEC_WGS_PER_SLOT=0u;
layout(constant_id=4) const uint SPEC_WGS_SHIFT=0u;
layout(constant_id=5) const uint SPEC_PHASE_MODE=0u;
layout(constant_id=6) const uint SPEC_REM_MODE=0u;
layout(binding=0) readonly buffer Forward{vec2 forwardData[];};layout(binding=1) readonly buffer Spectra{vec2 spectra[];};layout(binding=2) readonly buffer Lanes{uvec4 words[];};layout(binding=3) writeonly buffer Work{vec2 work[];};layout(binding=4) readonly buffer Turns{vec2 turns[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;uint decimation;uint inverse;uint foldRoots;}p;
uint foldPhaseAdvance(uint phase,uint step,uint fft){return phase>=fft-step?phase-(fft-step):phase+step;}
#ifdef WB_FOLD_FMA_EXACT_OPS
#define WB_FOLD_PRECISE
vec2 foldComplexMul(vec2 a,vec2 b){
 float axbx=fma(a.x,b.x,0.0);
 float ayby=fma(a.y,b.y,0.0);
 float re=fma(-1.0,ayby,axbx);
 float axby=fma(a.x,b.y,0.0);
 float aybx=fma(a.y,b.x,0.0);
 float im=fma(1.0,axby,aybx);
 return vec2(re,im);
}
vec2 foldComplexAccum(vec2 s,vec2 a,vec2 b){
 vec2 prod=foldComplexMul(a,b);
 return vec2(fma(1.0,s.x,prod.x),fma(1.0,s.y,prod.y));
}
#else
#define WB_FOLD_PRECISE precise
vec2 foldComplexMul(vec2 a,vec2 b){
 precise float axbx=a.x*b.x;
 precise float ayby=a.y*b.y;
 precise float re=axbx-ayby;
 precise float axby=a.x*b.y;
 precise float aybx=a.y*b.x;
 precise float im=axby+aybx;
 return vec2(re,im);
}
vec2 foldComplexAccum(vec2 s,vec2 a,vec2 b){
 precise vec2 prod=foldComplexMul(a,b);
 precise float sr=s.x+prod.x;
 precise float si=s.y+prod.y;
 return vec2(sr,si);
}
#endif
uint rowSlot(uint column);
void main(){
 uint fftLen=SPEC_FFT!=0u?SPEC_FFT:p.fft;
 uint invLen=SPEC_INVERSE!=0u?SPEC_INVERSE:p.inverse;
 uint dec=SPEC_DECIMATION!=0u?SPEC_DECIMATION:p.decimation;
 uint column,slot,k;
 if(SPEC_WGS_PER_SLOT!=0u){
  uint wg=gl_WorkGroupID.x;
  if(SPEC_WGS_PER_SLOT==1u){slot=wg;k=gl_LocalInvocationID.x;}
  else if(SPEC_WGS_SHIFT!=0u){slot=wg>>SPEC_WGS_SHIFT;k=((wg&(SPEC_WGS_PER_SLOT-1u))<<7u)+gl_LocalInvocationID.x;}
  else{uint wgsDiv=max(SPEC_WGS_PER_SLOT,1u);slot=wg/wgsDiv;k=((wg-slot*wgsDiv)<<7u)+gl_LocalInvocationID.x;}
  if(slot>=p.blocks)return;
  column=(wg<<7u)+gl_LocalInvocationID.x;
 }else{
  column=gl_GlobalInvocationID.x;
  if(column>=p.count)return;
  slot=rowSlot(column);k=column-slot*invLen;
 }
 uint channel=gl_WorkGroupID.y,lane=gl_WorkGroupID.z;
 uint i=(lane*p.channels+channel)*p.count+column;
 if(slot>=p.activeBlocks){work[i]=vec2(0);return;}
 uvec4 a0=words[lane*4u],b0=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];
 uint phaseOffset=(SPEC_REM_MODE==1u)?dec:((SPEC_REM_MODE==2u)?a0.z:(a0.z==0u?dec:a0.z));
 uint phase=k*phaseOffset,step=(SPEC_REM_MODE==1u)?0u:(a0.z*invLen);
 WB_FOLD_PRECISE vec2 sum=vec2(0);
 uint fwdBase=(channel*p.blocks+slot)*fftLen,specBase=b0.w*fftLen;
 if(SPEC_REM_MODE==1u||(SPEC_REM_MODE==0u&&step==0u)){
  for(uint r=0u;r<dec;++r){
   uint j=k+r*invLen,source=j+c.z;if(source>=fftLen)source-=fftLen;
   vec2 a=forwardData[fwdBase+source],b=spectra[specBase+j];
   sum=foldComplexAccum(sum,a,b);
  }
  vec2 foldTurn=turns[p.foldRoots+phase];
  sum=foldComplexMul(sum,foldTurn);
 }else{
  for(uint r=0u;r<dec;++r){
   uint j=k+r*invLen,source=j+c.z;if(source>=fftLen)source-=fftLen;
   vec2 a=forwardData[fwdBase+source],b=spectra[specBase+j],product=foldComplexMul(a,b),foldTurn=turns[p.foldRoots+phase];
   sum=foldComplexAccum(sum,product,foldTurn);
   if(SPEC_FFT!=0u){phase=foldPhaseAdvance(phase,step,SPEC_FFT);}else{phase=foldPhaseAdvance(phase,step,p.fft);}
  }
 }
 uint block=p.firstBlock+slot;
 vec2 turn,base;
 if(SPEC_PHASE_MODE==1u){turn=turns[d.z+(block&(d.w-1u))];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}
 else if(SPEC_PHASE_MODE==2u){uint mask=d.w-1u;uint phaseIdx=((d.w&mask)==0u)?(block&mask):(block%d.w);turn=turns[d.z+phaseIdx];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}
 else if(d.w!=0u){uint mask=d.w-1u;uint phaseIdx=((d.w&mask)==0u)?(block&mask):(block%d.w);turn=turns[d.z+phaseIdx];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}
 else{uint phaseIndex=block*p.hop;turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}
 WB_FOLD_PRECISE vec2 rotation=foldComplexMul(base,turn);
 WB_FOLD_PRECISE vec2 outVal=foldComplexMul(sum,rotation);
 work[i]=outVal;})glsl";
inline std::string foldedProductGlsl(bool useExactOps){
 std::string src(foldedProductSource);
 if(!useExactOps)return src;
 const auto nl=src.find('\n');
 if(nl==std::string::npos)return src;
 src.insert(nl+1,"#define WB_FOLD_FMA_EXACT_OPS 1\n");
 return src;
}
struct WidePush{uint32_t count,channels,lanes,fft,hop,overlap,blocks,stride,inputSamples,inputRate,firstBlock,activeBlocks,decimation,inverse,foldRoots;};
struct FfComplex{float rHi,rLo,iHi,iLo;};
inline FfComplex toFf(std::complex<double> z){
 const float rh=float(z.real()),ih=float(z.imag());
 return {rh,float(z.real()-double(rh)),ih,float(z.imag()-double(ih))};
}
struct FfFftPush{uint32_t count,n,halfN,m,q,twStride;int32_t dir;uint32_t pad;};
struct FfSharedPush{uint32_t batches,R,C,log2R,log2C,fftHalf,twStride;int32_t dir;};
struct FfInputPush{
 FfSharedPush fft;
 uint32_t first,hop,stride,validBegin,validEnd;
};
static_assert(sizeof(FfInputPush)==52,"Shared forward input push layout changed");
struct FfOutputPush{
 FfSharedPush fft;
 uint32_t inputBase,trim,hop,samples,destinationBase,destinationStride,ringCapacity,channelOrder;
};
static_assert(sizeof(FfOutputPush)==64,"Shared inverse output push layout changed");
// Each outer FFT pass handles the corresponding layout conversion. Interior
// four-step passes use contiguous vec4 buffers and a flat batch dimension.
enum class FfIo { raw, intermediate, output };
inline std::string ffIoGlsl(FfIo io){
 if(io==FfIo::raw)return R"glsl(
layout(binding=0) readonly buffer Raw{vec2 raw[];};
layout(binding=1) writeonly buffer Dst{vec4 dst[];};
layout(push_constant) uniform P{
 uint batches,R,C,log2R,log2C,fftHalf,twStride;int dir;
 uint first,hop,stride,validBegin,validEnd;
}p;
vec4 loadBin(uint block,uint bin,uint n){
 // Coordinates include the reserved history prefix. Never read stale
 // samples on reset, or the unused tail of the last transform.
 uint at=p.first+block*p.hop+bin;
 if(at<p.validBegin||at>=p.validEnd)return vec4(0.0);
 vec2 v=raw[gl_WorkGroupID.z*p.stride+at];
 return vec4(v.x,0.0,v.y,0.0);
}
void storeBin(uint block,uint bin,uint n,vec4 v){
 dst[(gl_WorkGroupID.z*p.batches+block)*n+bin]=v;
}
)glsl";
 if(io==FfIo::intermediate)return R"glsl(
layout(binding=0) readonly buffer Src{vec4 src[];};
layout(binding=1) writeonly buffer Dst{vec4 dst[];};
layout(push_constant) uniform P{uint batches;uint R;uint C;uint log2R;uint log2C;uint fftHalf;uint twStride;int dir;}p;
vec4 loadBin(uint block,uint bin,uint n){return src[block*n+bin];}
void storeBin(uint block,uint bin,uint n,vec4 v){dst[block*n+bin]=v;}
)glsl";
 return R"glsl(
layout(binding=0) readonly buffer Src{vec4 src[];};
layout(binding=1) writeonly buffer Dst{vec2 dst[];};
layout(push_constant) uniform P{
 uint batches,R,C,log2R,log2C,fftHalf,twStride;int dir;
 uint inputBase,trim,hop,samples,destinationBase,destinationStride,ringCapacity,channelOrder;
}p;
vec4 loadBin(uint block,uint bin,uint n){
 uint physical=(p.channelOrder>>(4u*gl_WorkGroupID.z))&15u;
 return src[p.inputBase+(physical*p.batches+block)*n+bin];
}
void storeBin(uint block,uint bin,uint n,vec4 v){
 // Invert the folded gather. All shared inverse lengths are powers of two.
 uint j=(bin-p.trim)&(n-1u);
 if(j>=p.hop)return;
 uint i=block*p.hop+j;
 if(i>=p.samples)return;
 uint at=p.destinationBase+i;
 if(p.ringCapacity!=0u && at>=p.ringCapacity)at-=p.ringCapacity;
 dst[gl_WorkGroupID.z*p.destinationStride+at]=vec2(v.x+v.y,v.z+v.w);
}
)glsl";
}
inline std::string ffBitrevGlsl(){
 return R"glsl(
uint bitrevN(uint x, uint bits) {
 // Both shared FFT modes pass a positive log2 of their local axis.
 return bitfieldReverse(x) >> (32u-bits);
}
)glsl";
}
inline std::string ffSinglePassGlsl(FfIo io){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + ffBitrevGlsl() +
  ffIoGlsl(io) + R"glsl(layout(binding=2) readonly buffer Tw{vec4 tw[];};
shared vec4 sh[512];
void main(){
 uint lid=gl_LocalInvocationID.x;
 uint batch=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 if(batch>=p.batches)return;
 uint N=p.R, log2N=p.log2R;
 for(uint i=lid;i<N;i+=128u){
  sh[bitrevN(i,log2N)]=loadBin(batch,i,N);
 }
 memoryBarrierShared();barrier();
 uint halfN=N>>1u;
 for(uint st=0u;st<log2N;++st){
  uint halfLen=1u<<st, mask=halfLen-1u, twStep=p.fftHalf>>st;
  for(uint bf=lid;bf<halfN;bf+=128u){
   uint j=bf&mask, grp=bf>>st;
   uint i0=(grp<<(st+1u))+j, i1=i0+halfLen;
   vec4 u=sh[i0], v=sh[i1];
   if(j!=0u){
    vec4 w=tw[j*twStep];
    if(p.dir>0)w=cff_conj(w);
    v=cff_mul_sloppy(v,w);
   }
   sh[i0]=cff_add_sloppy(u,v);
   sh[i1]=cff_sub_sloppy(u,v);
  }
  memoryBarrierShared();barrier();
 }
 for(uint i=lid;i<N;i+=128u){
  vec4 v=sh[i];
  storeBin(batch,i,N,v);
 }
})glsl";
}
inline std::string ffFourStep1Glsl(FfIo io){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + ffBitrevGlsl() +
  ffIoGlsl(io) + R"glsl(layout(binding=2) readonly buffer Tw{vec4 tw[];};
shared vec4 sh[128][5];
void main(){
 uint lid=gl_LocalInvocationID.x;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 if(p.batches==0u)return; // Zero-work wake dispatch.
 uint tilesPerBatch=p.C>>2u;
 uint batch=wg/tilesPerBatch;
 if(batch>=p.batches)return;
 uint c0=(wg-batch*tilesPerBatch)<<2u;
 uint N=p.R<<p.log2C;
 uint totalElems=p.R<<2u;
 for(uint idx=lid;idx<totalElems;idx+=128u){
  uint r=idx>>2u, dc=idx&3u;
  sh[bitrevN(r,p.log2R)][dc]=loadBin(batch,(r<<p.log2C)+c0+dc,N);
 }
 memoryBarrierShared();barrier();
 uint totalBfs=(p.R>>1u)<<2u;
 for(uint st=0u;st<p.log2R;++st){
  uint halfLen=1u<<st, mask=halfLen-1u, twStep=p.fftHalf>>st;
  for(uint bf=lid;bf<totalBfs;bf+=128u){
   uint dc=bf&3u, bIdx=bf>>2u;
   uint j=bIdx&mask, grp=bIdx>>st;
   uint i0=(grp<<(st+1u))+j, i1=i0+halfLen;
   vec4 u=sh[i0][dc], v=sh[i1][dc];
   if(j!=0u){
    vec4 w=tw[j*twStep];
    if(p.dir>0)w=cff_conj(w);
    v=cff_mul_sloppy(v,w);
   }
   sh[i0][dc]=cff_add_sloppy(u,v);
   sh[i1][dc]=cff_sub_sloppy(u,v);
  }
  memoryBarrierShared();barrier();
 }
 for(uint idx=lid;idx<totalElems;idx+=128u){
  uint k1=idx>>2u, dc=idx&3u, c=c0+dc;
  vec4 val=sh[k1][dc];
  uint m=(k1*c)*p.twStride;
  if(m!=0u){
   vec4 w=(m<p.fftHalf)?tw[m]:(-tw[m-p.fftHalf]);
   if(p.dir>0)w=cff_conj(w);
   val=cff_mul_sloppy(val,w);
  }
  storeBin(batch,(k1<<p.log2C)+c,N,val);
 }
})glsl";
}
inline std::string ffFourStep2Glsl(FfIo io){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + ffBitrevGlsl() +
  ffIoGlsl(io) + R"glsl(layout(binding=2) readonly buffer Tw{vec4 tw[];};
shared vec4 sh[128][5];
void main(){
 uint lid=gl_LocalInvocationID.x;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 if(p.batches==0u)return; // Zero-work wake dispatch.
 uint tilesPerBatch=p.R>>2u;
 uint batch=wg/tilesPerBatch;
 if(batch>=p.batches)return;
 uint k1Base=(wg-batch*tilesPerBatch)<<2u;
 uint N=p.R<<p.log2C;
 uint totalElems=p.C<<2u, cMask=p.C-1u;
 for(uint idx=lid;idx<totalElems;idx+=128u){
  uint dk=idx>>p.log2C, c=idx&cMask;
  sh[bitrevN(c,p.log2C)][dk]=loadBin(batch,((k1Base+dk)<<p.log2C)+c,N);
 }
 memoryBarrierShared();barrier();
 uint totalBfs=(p.C>>1u)<<2u;
 for(uint st=0u;st<p.log2C;++st){
  uint halfLen=1u<<st, mask=halfLen-1u, twStep=p.fftHalf>>st;
  for(uint bf=lid;bf<totalBfs;bf+=128u){
   uint dk=bf&3u, bIdx=bf>>2u;
   uint j=bIdx&mask, grp=bIdx>>st;
   uint i0=(grp<<(st+1u))+j, i1=i0+halfLen;
   vec4 u=sh[i0][dk], v=sh[i1][dk];
   if(j!=0u){
    vec4 w=tw[j*twStep];
    if(p.dir>0)w=cff_conj(w);
    v=cff_mul_sloppy(v,w);
   }
   sh[i0][dk]=cff_add_sloppy(u,v);
   sh[i1][dk]=cff_sub_sloppy(u,v);
  }
  memoryBarrierShared();barrier();
 }
 for(uint idx=lid;idx<totalElems;idx+=128u){
  uint k2=idx>>2u, dk=idx&3u;
  vec4 v=sh[k2][dk];
  storeBin(batch,(k2<<p.log2R)+k1Base+dk,N,v);
 }
})glsl";
}
inline std::string ffSharedPackGlsl(){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n"
  "layout(binding=0) readonly buffer Raw{vec2 raw[];};\n"
  "layout(binding=1) readonly buffer Lanes{uvec4 words[];};\n"
  "layout(binding=2) writeonly buffer Forward{vec4 forwardData[];};\n"
  "layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;uint decimation;uint inverse;uint foldRoots;}p;\n"
  "void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;"
  "uint batch=i/p.fft,j=i-batch*p.fft,channel=batch/p.blocks,slot=batch-channel*p.blocks;"
  "if(slot>=p.activeBlocks){forwardData[i]=vec4(0.0);return;}"
  "uint block=p.firstBlock+slot;int sampleIndex=int(block*p.hop+j)-int(p.overlap);uint history=words[1].z;"
  "if(sampleIndex<0&&uint(-sampleIndex)>history){forwardData[i]=vec4(0.0);return;}"
  "if(sampleIndex>=int(p.inputSamples)){forwardData[i]=vec4(0.0);return;}"
  "vec2 x=raw[channel*p.stride+uint(int(p.overlap)+sampleIndex)];"
  "forwardData[i]=vec4(x.x,0.0,x.y,0.0);}");
}
inline std::string ffStockhamGlsl(){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + R"glsl(
layout(binding=0) readonly buffer Src{vec4 src[];};
layout(binding=1) writeonly buffer Dst{vec4 dst[];};
layout(binding=2) readonly buffer Tw{vec4 tw[];};
layout(push_constant) uniform P{uint count;uint n;uint halfN;uint m;uint q;uint twStride;int dir;uint pad;}p;
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uint b=i/p.halfN,t=i-b*p.halfN;
 uint j=t&(p.m-1u),k=t/p.m;
 uint base=b*p.n;
 vec4 u=src[base+k*p.m+j],v=src[base+(k+p.q)*p.m+j];
 if(p.m==1u){
  if(p.dir<0){
   dst[base+2u*k]=vec4(ff_two_sum(u.x,v.x),ff_two_sum(u.z,v.z));
   dst[base+2u*k+1u]=vec4(ff_two_sum(u.x,-v.x),ff_two_sum(u.z,-v.z));
  }else{
   dst[base+2u*k]=cff_add_sloppy(u,v);
   dst[base+2u*k+1u]=cff_sub_sloppy(u,v);
  }
  return;
 }
 vec4 tv=v;
 if(j!=0u){
  vec4 w=tw[j*p.q*p.twStride];
  if(p.dir>0)w=cff_conj(w);
  tv=cff_mul_sloppy(v,w);
 }
 dst[base+(2u*k)*p.m+j]=cff_add_sloppy(u,tv);
 dst[base+(2u*k+1u)*p.m+j]=cff_sub_sloppy(u,tv);
})glsl";
}
inline std::string ffFoldedProductGlsl(){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + R"glsl(
layout(constant_id=0) const uint SPEC_FFT=0u;
layout(constant_id=1) const uint SPEC_INVERSE=0u;
layout(constant_id=2) const uint SPEC_DECIMATION=0u;
layout(constant_id=3) const uint SPEC_WGS_PER_SLOT=0u;
layout(constant_id=4) const uint SPEC_WGS_SHIFT=0u;
layout(constant_id=5) const uint SPEC_PHASE_MODE=0u;
layout(constant_id=6) const uint SPEC_REM_MODE=0u;
layout(binding=0) readonly buffer Forward{vec4 forwardData[];};
layout(binding=1) readonly buffer Spectra{vec4 spectra[];};
layout(binding=2) readonly buffer Lanes{uvec4 words[];};
layout(binding=3) writeonly buffer Work{vec4 work[];};
layout(binding=4) readonly buffer Turns{vec4 turns[];};
layout(binding=5) readonly buffer Bases{vec4 bases[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;uint decimation;uint inverse;uint foldRoots;}p;
uint foldPhaseAdvance(uint phase,uint step,uint fft){return phase>=fft-step?phase-(fft-step):phase+step;}
uint rowSlot(uint column);
void main(){
 uint fftLen=SPEC_FFT!=0u?SPEC_FFT:p.fft;
 uint invLen=SPEC_INVERSE!=0u?SPEC_INVERSE:p.inverse;
 uint dec=SPEC_DECIMATION!=0u?SPEC_DECIMATION:p.decimation;
 uint column,slot,k;
 if(SPEC_WGS_PER_SLOT!=0u){
  uint wg=gl_WorkGroupID.x;
  if(SPEC_WGS_PER_SLOT==1u){slot=wg;k=gl_LocalInvocationID.x;}
  else if(SPEC_WGS_SHIFT!=0u){slot=wg>>SPEC_WGS_SHIFT;k=((wg&(SPEC_WGS_PER_SLOT-1u))<<7u)+gl_LocalInvocationID.x;}
  else{uint wgsDiv=max(SPEC_WGS_PER_SLOT,1u);slot=wg/wgsDiv;k=((wg-slot*wgsDiv)<<7u)+gl_LocalInvocationID.x;}
  if(slot>=p.blocks)return;
  column=(wg<<7u)+gl_LocalInvocationID.x;
 }else{
  column=gl_GlobalInvocationID.x;
  if(column>=p.count)return;
  slot=rowSlot(column);k=column-slot*invLen;
 }
 uint channel=gl_WorkGroupID.y,lane=gl_WorkGroupID.z;
 uint i=(lane*p.channels+channel)*p.count+column;
 if(slot>=p.activeBlocks){work[i]=vec4(0.0);return;}
 uvec4 a0=words[lane*4u],b0=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];
 uint phaseOffset=(SPEC_REM_MODE==1u)?dec:((SPEC_REM_MODE==2u)?a0.z:(a0.z==0u?dec:a0.z));
 uint phase=k*phaseOffset,step=(SPEC_REM_MODE==1u)?0u:(a0.z*invLen);
 vec4 sum=vec4(0.0);
 uint fwdBase=(channel*p.blocks+slot)*fftLen,specBase=b0.w*fftLen;
 if(SPEC_REM_MODE==1u||(SPEC_REM_MODE==0u&&step==0u)){
  for(uint r=0u;r<dec;++r){
   uint j=k+r*invLen,source=j+c.z;if(source>=fftLen)source-=fftLen;
   sum=cff_madd(sum,forwardData[fwdBase+source],spectra[specBase+j]);
  }
  sum=cff_mul_sloppy(sum,turns[p.foldRoots+phase]);
 }else{
  for(uint r=0u;r<dec;++r){
   uint j=k+r*invLen,source=j+c.z;if(source>=fftLen)source-=fftLen;
   vec4 prod=cff_mul_sloppy(forwardData[fwdBase+source],spectra[specBase+j]);
   sum=cff_madd(sum,prod,turns[p.foldRoots+phase]);
   phase=foldPhaseAdvance(phase,step,fftLen);
  }
 }
 uint block=p.firstBlock+slot;
 vec4 turn,base;
 if(SPEC_PHASE_MODE==1u){turn=turns[d.z+(block&(d.w-1u))];base=bases[lane];}
 else if(SPEC_PHASE_MODE==2u){uint mask=d.w-1u;uint phaseIdx=((d.w&mask)==0u)?(block&mask):(block%d.w);turn=turns[d.z+phaseIdx];base=bases[lane];}
 else if(d.w!=0u){uint mask=d.w-1u;uint phaseIdx=((d.w&mask)==0u)?(block&mask):(block%d.w);turn=turns[d.z+phaseIdx];base=bases[lane];}
 else{uint phaseIndex=block*p.hop;turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}
 vec4 outVal=cff_mul_sloppy(sum,cff_mul_sloppy(base,turn));
 work[i]=outVal;
})glsl";
}
inline uint64_t blockPhaseCycleLength(uint64_t samplePeriod,uint32_t hop){
 return samplePeriod?samplePeriod/std::gcd<uint64_t>(samplePeriod,hop):0u;
}
inline uint64_t blockPhaseTurnIndex(uint64_t block,uint64_t samplePeriod,uint32_t hop,uint32_t overlap){
 const uint64_t stepMod=uint64_t(hop)%samplePeriod;
 const uint64_t startMod=(samplePeriod-(uint64_t(overlap)%samplePeriod))%samplePeriod;
 return (startMod+(block%samplePeriod)*stepMod%samplePeriod)%samplePeriod;
}
struct FoldSpec {
 std::array<uint32_t,7> data{};
 std::array<VkSpecializationMapEntry,7> entries{};
 VkSpecializationInfo info{};
 FoldSpec(uint32_t fft,uint32_t inverse,uint32_t decimation,uint32_t wgsPerSlot,
          uint32_t wgsShift,uint32_t phaseMode,uint32_t remMode)
  :data{fft,inverse,decimation,wgsPerSlot,wgsShift,phaseMode,remMode}{
  for(uint32_t i=0;i<7u;++i)entries[i]={i,uint32_t(i*sizeof(uint32_t)),sizeof(uint32_t)};
  info={7u,entries.data(),sizeof(data),data.data()};
 }
};
struct RowSpec {
 std::array<uint32_t,4> data{};
 std::array<VkSpecializationMapEntry,4> entries{};
 VkSpecializationInfo info{};
 RowSpec(uint32_t fft,uint32_t wgsPerSlot,uint32_t wgsShift,uint32_t phaseMode,uint32_t count)
  :data{fft,wgsPerSlot,wgsShift,phaseMode}{
  for(uint32_t i=0;i<count;++i)entries[i]={i,uint32_t(i*sizeof(uint32_t)),sizeof(uint32_t)};
  info={count,entries.data(),count*sizeof(uint32_t),data.data()};
 }
};
class WidebandCopyPool {
public:
 struct Slice { uint8_t* dst; const uint8_t* src; size_t len; };
 WidebandCopyPool()=default;
 WidebandCopyPool(const WidebandCopyPool&)=delete;
 WidebandCopyPool& operator=(const WidebandCopyPool&)=delete;
 ~WidebandCopyPool(){
  {std::lock_guard<std::mutex> lock(mutex_);stop_=true;}
  workCv_.notify_all();
  for(auto& t:threads_)if(t.joinable())t.join();
 }
 void run(const Slice* slices,size_t count){
  if(!count)return;
  if(count==1){std::memcpy(slices[0].dst,slices[0].src,slices[0].len);return;}
  const size_t hw=std::max<size_t>(1u,std::thread::hardware_concurrency());
  const size_t want=std::min(count-1,std::min<size_t>(hw>1?hw-1:1,7u));
  if(threads_.size()<want){
   threads_.reserve(want);
   while(threads_.size()<want)threads_.emplace_back(&WidebandCopyPool::workerLoop,this,epoch_);
  }
  {
   std::lock_guard<std::mutex> lock(mutex_);
   slices_=slices;count_=count;
   next_.store(1,std::memory_order_relaxed);
   remaining_=threads_.size();
   ++epoch_;
  }
  workCv_.notify_all();
  std::memcpy(slices[0].dst,slices[0].src,slices[0].len);
  for(;;){
   const size_t idx=next_.fetch_add(1,std::memory_order_relaxed);
   if(idx>=count)break;
   std::memcpy(slices[idx].dst,slices[idx].src,slices[idx].len);
  }
  std::unique_lock<std::mutex> lock(mutex_);
  doneCv_.wait(lock,[&]{return remaining_==0;});
 }
private:
 std::mutex mutex_;
 std::condition_variable workCv_,doneCv_;
 std::vector<std::thread> threads_;
 const Slice* slices_=nullptr;
 size_t count_=0,remaining_=0;
 std::atomic<size_t> next_{0};
 uint64_t epoch_=0;
 bool stop_=false;
 void workerLoop(uint64_t seen){
  for(;;){
   const Slice* slices=nullptr;size_t count=0;
   {
    std::unique_lock<std::mutex> lock(mutex_);
    workCv_.wait(lock,[&]{return stop_||epoch_!=seen;});
    if(stop_)return;
    seen=epoch_;slices=slices_;count=count_;
   }
   for(;;){
    const size_t idx=next_.fetch_add(1,std::memory_order_relaxed);
    if(idx>=count)break;
    std::memcpy(slices[idx].dst,slices[idx].src,slices[idx].len);
   }
   std::lock_guard<std::mutex> lock(mutex_);
   if(--remaining_==0)doneCv_.notify_one();
  }
 }
};

class VulkanWideband final:public wideband_gpu::Backend,
  public wideband_gpu::BorrowedOutputBackend,
  public wideband_gpu::StageProgressBackend,
  public wideband_gpu::WakeableBackend
{
#ifdef VECTORWARP_TEST_GATHER_VULKAN
 friend struct PackedSc16Qualification;
#endif
 wideband_gpu::ProgressHook progressHook_=nullptr;
 void* progressContext_=nullptr;
 void reportStep(wideband_gpu::WorkerStep step,uint64_t a=0,uint64_t b=0)const noexcept{
  if(progressHook_)progressHook_(progressContext_,uint32_t(step),a,b);
 }
 struct BatchPlan {
  uint32_t blocks=0;
  std::unique_ptr<NativePlan> forward,inverse;
 };
 std::shared_ptr<Context> contextOwner_;
 Context& context_;
 bool deviceOutput_;
 wideband_gpu::Plan plan_;uint32_t fft_=0,inverse_=0,decimation_=0,overlap_=0,hop_=0,blocks_=0,blockBatch_=0,batches_=0,stride_=0,foldRoots_=0;bool sharedForward_=false,decimated_=false,useFf_=false,rawAliased_=false;uint32_t ffFwdMode_=0,ffInvMode_=0;
 std::unique_ptr<Buffer> rawUpload_,deviceHistory_,forward_,work_,spectra_,dispatch_,turns_,output_,outputHost_;
 std::unique_ptr<Buffer> ffForwardB_,ffWorkA_,ffWorkB_,ffTwiddles_,ffBases_;
 std::shared_ptr<Buffer> raw_;
 std::unique_ptr<Buffer> packedUpload_,packedDevice_;
 std::unique_ptr<Kernel> unpack_;
 void preparePacked(){
  if(unpack_)return;
  const uint64_t bytes=uint64_t(plan_.config().maxInputSamples)*plan_.config().channels*4;
  auto upload=std::make_unique<Buffer>(context_,bytes,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  std::unique_ptr<Buffer> device;
  if(!context_.topology.unifiedDirect)
   device=std::make_unique<Buffer>(context_,bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  auto kernel=std::make_unique<Kernel>(context_,packedDecodeSource,
    std::vector<Buffer*>{device?device.get():upload.get(),raw_.get()},sizeof(PackedDecodePush));
  packedUpload_=std::move(upload);
  packedDevice_=std::move(device);
  unpack_=std::move(kernel);
 }
 void recordPackedDecode(VkCommandBuffer cmd,uint32_t start,uint32_t count){
  if(!count)return;
  const uint32_t pitch=plan_.config().maxInputSamples;
  const uint32_t channels=plan_.config().channels;
  if(packedDevice_){
   for(uint32_t c=0;c<channels;++c){
    const uint64_t offset=(uint64_t(c)*pitch+start)*4;
    const VkBufferCopy copy{offset,offset,uint64_t(count)*4};
    vkCmdCopyBuffer(cmd,packedUpload_->handle,packedDevice_->handle,1,&copy);
   }
   stageBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
  }
  unpack_->appendWide(cmd,PackedDecodePush{count,start,pitch,stride_,overlap_},count,channels);
 }
 std::vector<FfComplex> ffBasesHost_;std::vector<uint8_t> anchorScratch_;
 static void updateDevice(VkCommandBuffer cmd,VkBuffer dst,uint64_t off,const void* src,uint64_t bytes){
  const auto* p=static_cast<const uint8_t*>(src);
  for(uint64_t pos=0;pos<bytes;pos+=65536u)vkCmdUpdateBuffer(cmd,dst,off+pos,std::min<uint64_t>(65536u,bytes-pos),p+pos);
 }
 Buffer* rawUploadPtr()const{return rawAliased_?raw_.get():rawUpload_.get();}
 template<class P> static void dispatchWgs(VkCommandBuffer cmd,Kernel& k,const P& push,uint32_t wgs,uint32_t depth=1,uint32_t slot=0){
  if(!wgs)return;
  if(sizeof(P)!=k.pushBytes)throw std::logic_error("Wideband push constant ABI differs");
  const auto set=k.descriptorSet(slot);
  vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.pipeline);
  vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.layout,0,1,&set,0,nullptr);
  vkCmdPushConstants(cmd,k.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(P),&push);
  const uint32_t x=std::min(wgs,65535u);
  vkCmdDispatch(cmd,x,(wgs+x-1u)/x,depth);
 }
 static uint32_t selectFfMode(uint32_t n,uint32_t maxShmem){
  if(maxShmem<10240u)return 0u;
  if(n>=16u&&n<=512u)return 1u;
  if(n>=1024u&&n<=16384u)return 2u;
  return 0u;
 }
 bool readOverlap_=false;
 std::unique_ptr<NativePlan> forwardTransform_,transform_;
 std::vector<BatchPlan> tailPlans_;
 uint32_t lastCustomTail_=0;
 std::unique_ptr<Kernel> pack_,product_,productZeroRem_,productNonZeroRem_,gather_,ffFwdAB_,ffFwdBA_,ffWorkAB_,ffWorkBA_;
 std::vector<uint32_t> ringCapacities_,ringChannelOrders_,spectrumIndices_;
 struct CommandResources {
  Context& context;
  VkCommandBuffer command=VK_NULL_HANDLE;
  std::array<VkCommandBuffer,2> chunkCommands{VK_NULL_HANDLE,VK_NULL_HANDLE};
  std::array<VkFence,2> chunkFences{VK_NULL_HANDLE,VK_NULL_HANDLE};
  std::array<VkQueryPool,2> traceQueryPools{VK_NULL_HANDLE,VK_NULL_HANDLE};
  explicit CommandResources(Context& c):context(c){}
  CommandResources(const CommandResources&)=delete;
  CommandResources& operator=(const CommandResources&)=delete;
  ~CommandResources(){
   for(auto& qp:traceQueryPools)context.quarantine.retireQueryPool(context.device,qp);
   for(auto& f:chunkFences){if(context.device&&f)vkDestroyFence(context.device,f,nullptr);f=VK_NULL_HANDLE;}
   context.quarantine.retireCommandBuffers(context.device,context.pool,chunkCommands.data(),uint32_t(chunkCommands.size()));
   chunkCommands.fill(VK_NULL_HANDLE);
   context.quarantine.retireCommandBuffer(context.device,context.pool,command);
  }
 };
 std::vector<std::complex<float>> history_;std::vector<uint32_t> turnOffsets_,anchorOffsets_,blockPhasePeriods_;
 CommandResources cmds_;
 WidebandCopyPool copyPool_;
 static void stageBarrier(VkCommandBuffer cmd,VkPipelineStageFlags s,VkAccessFlags sa,VkPipelineStageFlags d,VkAccessFlags da){
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,sa,da};vkCmdPipelineBarrier(cmd,s,d,0,1,&b,0,nullptr,0,nullptr);
 }
 static bool isPow2(uint64_t n){return n>=2&&(n&(n-1))==0;}
 static uint32_t log2Pow2(uint32_t n){uint32_t s=0;while(n>1u){n>>=1u;++s;}return s;}
 static uint32_t fftSize(uint32_t taps,uint64_t bank,uint64_t target){uint64_t n=1;while(n<uint64_t(taps)*2)n*=2;uint64_t best=0;double bestCost=0;for(;n<=UINT32_MAX&&n*bank*8<=target;n*=2){const double cost=double(n)*std::log2(double(n))/double(n-(taps-1));if(!best||cost<bestCost){best=n;bestCost=cost;}}if(!best)throw std::runtime_error("Wideband FFT minimum batch exceeds device range");return uint32_t(best);}
 static bool smooth(uint64_t n){for(uint64_t p:{2,3,5,7})while(n%p==0)n/=p;return n==1;}
 static uint32_t commonDecimation(const wideband_gpu::Config& config){if(config.lanes.empty())return 0;const uint32_t value=config.lanes.front().decimation;for(const auto& lane:config.lanes)if(lane.decimation!=value)return 0;return value;}
 static uint32_t sharedSize(const wideband_gpu::Config& config,uint32_t taps,uint64_t bank,uint64_t target,uint32_t required){uint64_t period=std::max(1u,required);for(const auto& lane:config.lanes){const int64_t center=std::llround(lane.centerOffsetHz);if(std::abs(lane.centerOffsetHz-double(center))>1e-9)return 0;const uint64_t magnitude=center<0?uint64_t(-(center+1))+1:uint64_t(center);const uint64_t needed=config.inputRateHz/std::gcd<uint64_t>(config.inputRateHz,magnitude%config.inputRateHz);const uint64_t divisor=std::gcd(period,needed);if(period>UINT32_MAX/(needed/divisor))return 0;period*=needed/divisor;}if(isPow2(period)){uint64_t n=period;while(n<uint64_t(taps)*2&&n<=UINT32_MAX/2)n*=2;uint64_t bestPow2=0;double bestPow2Cost=0;for(;n<=UINT32_MAX&&n*bank*16<=target;n*=2){const double cost=double(n)*std::log2(double(n))/double(n-(taps-1));if(!bestPow2||cost<bestPow2Cost){bestPow2=n;bestPow2Cost=cost;}}if(bestPow2)return uint32_t(bestPow2);}uint64_t best=0;double bestCost=0;const uint64_t first=(uint64_t(taps)*2+period-1)/period;const uint64_t last=std::min<uint64_t>(UINT32_MAX/period,target/(8*bank)/period);for(uint64_t k=first;k<=last;++k){const uint64_t n=k*period;if(!smooth(n))continue;const double cost=double(n)*std::log2(double(n))/double(n-(taps-1));if(!best||cost<bestCost){best=n;bestCost=cost;}if(best&&n>best*4)break;}return uint32_t(best);}
 void submit(VkCommandBuffer command,bool reportSteps=false,uint64_t detailA=0,uint64_t detailB=0,
   uint64_t* submitNsOut=nullptr,uint64_t* waitNsOut=nullptr){
  ensureContextNotTimedOut(context_,"wideband submit");
  VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};s.commandBufferCount=1;s.pCommandBuffers=&command;
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_submit_begin,detailA,detailB);
  const uint64_t tSub0=submitNsOut?::blah2::vw_trace::nowNs():0u;
  check(vkQueueSubmit(context_.queue,1,&s,context_.fence),"wideband submit");
  const uint64_t tSub1=(submitNsOut||waitNsOut)?::blah2::vw_trace::nowNs():0u;
  if(submitNsOut)*submitNsOut+=tSub1-tSub0;
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_submit_done,detailA,detailB);
  const VkResult waited=waitFenceBounded(context_,context_.fence,"wideband wait");
  checkFenceWait(context_,context_.fence,waited,"wideband wait");
  if(waitNsOut)*waitNsOut+=::blah2::vw_trace::nowNs()-tSub1;
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_fence_done,detailA,uint64_t(waited));
  check(vkResetFences(context_.device,1,&context_.fence),"wideband fence reset");
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_fence_reset_done,detailA,0);
 }
 bool readTraceTimestamps(uint32_t slot,uint64_t& copyNs,uint64_t& fftNs)const{
  if(slot>=cmds_.traceQueryPools.size())return false;
  VkQueryPool qp=cmds_.traceQueryPools[slot];
  if(!qp||!context_.timestampValidBits)return false;
  uint64_t ticks[4]{};
  // Never pass VK_QUERY_RESULT_WAIT_BIT: the slot fence has already signaled via
  // waitFenceBounded(), and WAIT_BIT can hang on dedicated compute queues if a
  // driver delays query availability. Poll non-blocking with a strict bound.
  VkResult r=VK_NOT_READY;
  const uint64_t deadlineNs=::blah2::vw_trace::nowNs()+2000000ull;
  for(uint32_t attempt=0;attempt<64u;++attempt){
   r=vkGetQueryPoolResults(context_.device,qp,0u,4u,sizeof(ticks),ticks,sizeof(uint64_t),
     VK_QUERY_RESULT_64_BIT);
   if(r!=VK_NOT_READY)break;
   if(::blah2::vw_trace::nowNs()>=deadlineNs)break;
   std::this_thread::yield();
  }
  if(r!=VK_SUCCESS)return false;
  const uint64_t mask=context_.timestampValidBits==64u?UINT64_MAX:((uint64_t(1)<<context_.timestampValidBits)-1u);
  const double period=double(context_.candidate.properties.limits.timestampPeriod);
  copyNs+=uint64_t(double((ticks[1]-ticks[0])&mask)*period);
  fftNs+=uint64_t(double((ticks[3]-ticks[2])&mask)*period);
  return true;
 }
 // The shared scratch pool and the FFT owner must agree on the per-channel
 // pitch before the pool is allocated. All dimensions below are complex samples.
 struct InputLayout {
  uint64_t bank,target;
  uint32_t overlap,decimation,sharedFft,stride;
  bool readOverlap;
 };
 static InputLayout inputLayout(const wideband_gpu::Config& cfg,uint64_t maxRange){
  uint32_t taps=0;
  for(const auto& lane:cfg.lanes)taps=std::max(taps,uint32_t(lane.taps.size()));
  if(!taps||!cfg.channels)throw std::invalid_argument("Empty wideband input geometry");
  const uint64_t bank=uint64_t(cfg.lanes.size())*cfg.channels;
  const uint64_t target=std::min<uint64_t>(32ULL<<20,maxRange/2);
  const uint32_t decimation=commonDecimation(cfg),overlap=taps-1;
  const uint32_t shared=sharedSize(cfg,taps,bank,target,std::max(1u,decimation));
  const uint64_t compact=uint64_t(cfg.maxInputSamples)+overlap;
  if(compact>UINT32_MAX)throw std::invalid_argument("Wideband input pitch overflow");
  InputLayout result{bank,target,overlap,decimation,shared,uint32_t(compact),false};
#ifdef VKFFT_BACKEND
  // Keep the original packed layout for unaligned transforms (a 324-point
  // formatted plan changed rounding) and the shared float-float path.
  if(shared&&!isPow2(shared)&&shared%128u==0u){
   const uint64_t hop=shared-overlap;
   const uint64_t padded=overlap+((uint64_t(cfg.maxInputSamples)+hop-1)/hop)*hop;
   if(padded<=maxRange/(8ULL*cfg.channels)){
    result.stride=uint32_t(padded);
    result.readOverlap=true;
   }
  }
#endif
  return result;
 }
 std::unique_ptr<NativePlan> widebandPlan(Buffer& buffer,uint32_t length,uint32_t batches,
   const NativePlan::OverlapInput* input=nullptr){
  // Repeated 256/384-point FP32 transforms in a single 32-thread group
  // gave unstable results on MoltenVK. Group independent transforms for
  // both full and tail plans. No change to the transform length or padding.
  const uint32_t group=(length==256u||length==384u)?4u:0u;
  return std::make_unique<NativePlan>(context_,buffer,length,batches,false,false,0u,0u,group,input);
 }
 std::unique_ptr<NativePlan> forwardPlan(uint32_t blocks){
  const uint32_t channels=plan_.config().channels;
  const NativePlan::OverlapInput input{raw_.get(),blocks,channels,hop_,stride_};
  return widebandPlan(*forward_,fft_,channels*blocks,readOverlap_?&input:nullptr);
 }
 BatchPlan createBatchPlan(uint32_t blockCount){
  BatchPlan bp;bp.blocks=blockCount;
  const uint32_t invBatches=uint32_t(uint64_t(plan_.config().lanes.size())*plan_.config().channels*blockCount);
  bp.inverse=widebandPlan(*work_,inverse_,invBatches);
  if(sharedForward_)bp.forward=forwardPlan(blockCount);
  return bp;
 }
 uint32_t selectBatchPlan(uint32_t activeBlocks,NativePlan*& fwdOut,NativePlan*& invOut){
  if(activeBlocks>=blockBatch_){fwdOut=forwardTransform_.get();invOut=transform_.get();return blockBatch_;}
  for(auto& bp:tailPlans_)if(bp.blocks==activeBlocks){fwdOut=bp.forward.get();invOut=bp.inverse.get();return bp.blocks;}
  if(activeBlocks==lastCustomTail_&&tailPlans_.size()<4){
   try{
    tailPlans_.push_back(createBatchPlan(activeBlocks));
    auto& bp=tailPlans_.back();fwdOut=bp.forward.get();invOut=bp.inverse.get();return bp.blocks;
   }catch(const blah2_vk_quarantine::GpuFenceTimeoutError&){throw;}
   catch(...){}
  }
  lastCustomTail_=activeBlocks;
  const BatchPlan* best=nullptr;
  for(const auto& bp:tailPlans_)if(bp.blocks>=activeBlocks&&(!best||bp.blocks<best->blocks))best=&bp;
  if(best){fwdOut=best->forward.get();invOut=best->inverse.get();return best->blocks;}
  fwdOut=forwardTransform_.get();invOut=transform_.get();return blockBatch_;
 }
 template<class Sample>
 void copyRawRange(const std::vector<const Sample*>& channels,Buffer* up,uint32_t pitch,
   uint32_t prefix,uint32_t startSample,uint32_t sampleCount){
  if(!sampleCount)return;
  const uint32_t chCount=plan_.config().channels;
  const uint64_t bytes=uint64_t(sampleCount)*sizeof(Sample);
  auto* raw=static_cast<uint8_t*>(up->mapped);
  if(bytes*chCount>=(2u<<20)&&chCount>0){
   const size_t slicesPerCh=chCount==1?4u:(chCount<=2?2u:1u);
   const size_t tasks=size_t(chCount)*slicesPerCh;
   std::array<WidebandCopyPool::Slice,32> slices{};
   for(size_t t=0;t<tasks;++t){
    const uint32_t c=uint32_t(t/slicesPerCh);const size_t sl=t%slicesPerCh;
    const uint64_t offset=(uint64_t(c)*pitch+prefix+startSample)*sizeof(Sample);
    const size_t off=sl*(bytes/slicesPerCh),len=(sl+1==slicesPerCh)?(bytes-off):(bytes/slicesPerCh);
    slices[t]={raw+offset+off,
      reinterpret_cast<const uint8_t*>(channels[c]+startSample)+off,len};
   }
   copyPool_.run(slices.data(),tasks);
  }else{
   for(uint32_t c=0;c<chCount;++c){
    const uint64_t offset=(uint64_t(c)*pitch+prefix+startSample)*sizeof(Sample);
    std::memcpy(raw+offset,channels[c]+startSample,bytes);
   }
  }
  if(!(up->properties&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)){
   for(uint32_t c=0;c<chCount;++c)up->flush((uint64_t(c)*pitch+prefix+startSample)*sizeof(Sample),bytes);
  }
 }
 // Axis lengths are fixed for the lifetime of each pipeline, including
 // short batches. Bake the divisor into GLSL once and shift for powers of two.
 static std::string rowShader(std::string source,uint32_t length){
  if(!length)throw std::logic_error("Empty wideband shader axis");
  source+="\nuint rowSlot(uint column){return column";
  source+=isPow2(length)?">>"+std::to_string(log2Pow2(length)):"/"+std::to_string(length);
  return source+"u;}\n";
 }
 // X spans one lane/channel row. The 32 MiB batch cap bounds it
 // to 4,194,304 complex values, within the portable X dispatch limit.
 static void dispatchRows(VkCommandBuffer cmd,Kernel& k,WidePush p,uint32_t length){
  if(sizeof(p)!=k.pushBytes)throw std::logic_error("Wideband row push constant ABI differs");
  p.count=length*p.blocks;
  vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.pipeline);
  vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.layout,0,1,&k.set,0,nullptr);
  vkCmdPushConstants(cmd,k.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
  vkCmdDispatch(cmd,(p.count+127u)/128u,p.channels,p.lanes);
 }
 void recordBatch(VkCommandBuffer cmd,const wideband_gpu::Dispatch& d,uint64_t first,uint32_t n,uint32_t firstBlock,uint32_t activeBlocks,uint32_t remMode){
  const uint32_t channels=plan_.config().channels,lanes=uint32_t(plan_.config().lanes.size());
  FfSharedPush finalFft{};
  uint32_t outputGroups=0;
  uint32_t effBlocks=activeBlocks;
  Kernel& activeProduct=(remMode==1u&&productZeroRem_)?*productZeroRem_
    :((remMode==2u&&productNonZeroRem_)?*productNonZeroRem_:*product_);
  if(useFf_){
   const uint32_t fwdBatches=channels*effBlocks;
   const uint32_t effBatches=uint32_t(uint64_t(lanes)*channels*effBlocks);
   WidePush p{uint32_t(uint64_t(fft_)*fwdBatches),channels,lanes,fft_,hop_,overlap_,effBlocks,stride_,n,plan_.config().inputRateHz,firstBlock,activeBlocks,decimation_,inverse_,foldRoots_};
   // Shared kernels load raw IQ directly. Only Stockham needs the
   // materialized expanded overlap-save bank before its first butterfly.
   FfInputPush input{{},firstBlock*hop_,hop_,stride_,overlap_-d.historySamples,overlap_+n};
   const uint32_t fwdStages=log2Pow2(fft_),fwdHalf=fft_>>1u;
   if(ffFwdMode_==1u){
    input.fft={effBlocks,fft_,1u,fwdStages,0u,fwdHalf,1u,-1};
    dispatchWgs(cmd,*ffFwdAB_,input,effBlocks,channels);computeBarrier(cmd);
   }else if(ffFwdMode_==2u){
    const uint32_t log2R=(fwdStages+1u)>>1u,log2C=fwdStages>>1u,R=1u<<log2R,C=1u<<log2C;
    const FfSharedPush fp{fwdBatches,R,C,log2R,log2C,fwdHalf,1u,-1};
    input.fft=fp;input.fft.batches=effBlocks;
    dispatchWgs(cmd,*ffFwdAB_,input,effBlocks*(C>>2u),channels);computeBarrier(cmd);
    dispatchWgs(cmd,*ffFwdBA_,fp,fwdBatches*(R>>2u));computeBarrier(cmd);
   }else{
    pack_->appendWide(cmd,p,p.count);computeBarrier(cmd);
    for(uint32_t s=0;s<fwdStages;++s){
     const uint32_t m=1u<<s,q=fwdHalf>>s;
     const FfFftPush fp{fwdBatches*fwdHalf,fft_,fwdHalf,m,q,1u,-1,0u};
     ((s&1u)==0u?ffFwdAB_:ffFwdBA_)->appendWide(cmd,fp,fp.count);computeBarrier(cmd);
    }
   }
   dispatchRows(cmd,activeProduct,p,inverse_);computeBarrier(cmd);
   const uint32_t invStages=log2Pow2(inverse_),invHalf=inverse_>>1u;
   if(ffInvMode_==1u){
    finalFft={effBlocks,inverse_,1u,invStages,0u,fwdHalf,decimation_,1};
    outputGroups=effBlocks;
   }else if(ffInvMode_==2u){
    const uint32_t log2R=(invStages+1u)>>1u,log2C=invStages>>1u,R=1u<<log2R,C=1u<<log2C;
    const FfSharedPush fp{effBatches,R,C,log2R,log2C,fwdHalf,decimation_,1};
    dispatchWgs(cmd,*ffWorkAB_,fp,effBatches*(C>>2u));computeBarrier(cmd);
    finalFft=fp;finalFft.batches=effBlocks;
    outputGroups=effBlocks*(R>>2u);
   }else{
    for(uint32_t s=0;s<invStages;++s){
     const uint32_t m=1u<<s,q=invHalf>>s;
     const FfFftPush fp{effBatches*invHalf,inverse_,invHalf,m,q,decimation_,1,0u};
     ((s&1u)==0u?ffWorkAB_:ffWorkBA_)->appendWide(cmd,fp,fp.count);computeBarrier(cmd);
    }
   }
  }else{
   NativePlan* fwdPlan=nullptr;NativePlan* invPlan=nullptr;
   effBlocks=selectBatchPlan(activeBlocks,fwdPlan,invPlan);
   const uint32_t effBatches=uint32_t(uint64_t(lanes)*channels*effBlocks);
   WidePush p{uint32_t(uint64_t(inverse_)*effBatches),channels,lanes,fft_,hop_,overlap_,effBlocks,stride_,n,plan_.config().inputRateHz,firstBlock,activeBlocks,decimation_,inverse_,foldRoots_};
   if(sharedForward_){
#ifdef VKFFT_BACKEND
    if(readOverlap_){
     // Valid history is already in the prefix. Clear only the missing suffix
     // of the last batch, including unused slots of a larger cached tail.
     const uint64_t end=(uint64_t(firstBlock)+effBlocks)*hop_;
     if(end+overlap_>stride_)throw std::logic_error("Wideband FFT exceeds input pitch");
     if(end>n){
      for(uint32_t c=0;c<channels;++c)
       vkCmdFillBuffer(cmd,raw_->handle,8*(uint64_t(c)*stride_+overlap_+n),8*(end-n),0);
      stageBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
     }
     fwdPlan->appendOverlap(cmd,firstBlock);
    }else
#endif
    {
     p.count=uint32_t(uint64_t(fft_)*channels*effBlocks);
     pack_->appendWide(cmd,p,p.count);computeBarrier(cmd);
     fwdPlan->append(cmd,-1);
    }
    computeBarrier(cmd);
    dispatchRows(cmd,activeProduct,p,inverse_);
   }else{
    dispatchRows(cmd,*pack_,p,fft_);computeBarrier(cmd);
    invPlan->append(cmd,-1);computeBarrier(cmd);
    dispatchRows(cmd,*product_,p,fft_);
   }
   computeBarrier(cmd);invPlan->append(cmd,1);computeBarrier(cmd);
  }
  // All lanes share a pipeline. Each device ring has an immutable descriptor
  // set so successive batches can be in flight without host rebinding.
  for(uint32_t lane=0;lane<d.lanes.size();++lane){
   const auto& desc=d.lanes[lane];
   const uint32_t cap=ringCapacities_.empty()?0:ringCapacities_[lane];
   const uint32_t head=cap?uint32_t(((first+desc.firstRemainder)/desc.decimation)%cap):0;
   auto push=wideband_gpu::prepareGather(desc,lane,channels,fft_,overlap_,effBlocks,
     firstBlock,activeBlocks,decimated_,cap,head);
   if(push.samples){
    if(cap)push.channelOrder=ringChannelOrders_[lane];
    const uint32_t slot=cap?lane:0;
    if(outputGroups){
     const uint32_t offset=lane*channels*push.sourceStride;
     const uint32_t trim=push.circularPrevious?inverse_-1:push.sourceBase-offset;
     const FfOutputPush out{finalFft,offset,trim,push.hop,push.samples,
       push.destinationBase,push.destinationStride,cap,push.channelOrder};
     dispatchWgs(cmd,*gather_,out,outputGroups,channels,slot);
    }else{
     gather_->appendWide(cmd,push,push.samples,channels,slot);
    }
   }
  }
  computeBarrier(cmd);
 }
public:
 // Run once per Vulkan Context at startup: qualify the actual compiled FP32
 // foldedProductSource shader against the grouped complex fold arithmetic contract,
 // explicitly checking the RADV GFX1151 FMA-reassociation counterexample
 // s=(2^-24,0), a=b=(1,1) -> (2^-24,0) (never 0) plus intra-product and multi-tap cases.
 static void qualifyWidebandFold(Context& ctx){
  if(ctx.verifiedWidebandFoldProbed){
   if(!ctx.verifiedWidebandFold)
    throw std::runtime_error("CPU parity: wideband complex fold arithmetic mismatch");
   return;
  }
#ifdef VECTORWARP_RESIDENT_READBACK_GUARD
  if(ctx.strictSignalInterval)return;
#endif
  const auto started=std::chrono::steady_clock::now();
  constexpr uint32_t kCases=8u,kDec=4u,kFft=kCases*kDec;
  auto f32Bits=[](float v){uint32_t u=0;std::memcpy(&u,&v,4);return u;};
  auto groupedMul=[](std::complex<float> a,std::complex<float> b)->std::complex<float>{
   const volatile float axbx=a.real()*b.real();
   const volatile float ayby=a.imag()*b.imag();
   const volatile float re=axbx-ayby;
   const volatile float axby=a.real()*b.imag();
   const volatile float aybx=a.imag()*b.real();
   const volatile float im=axby+aybx;
   return {re,im};
  };
  auto groupedAccum=[&](std::complex<float> s,std::complex<float> a,std::complex<float> b)->std::complex<float>{
   const auto prod=groupedMul(a,b);
   const volatile float sr=s.real()+prod.real();
   const volatile float si=s.imag()+prod.imag();
   return {sr,si};
  };
  const float eps24=std::ldexp(1.0f,-24);
  const float p23=1.0f+std::ldexp(1.0f,-23);
  const float m23=1.0f-std::ldexp(1.0f,-23);
  std::array<std::complex<float>,kFft> fwd{},spec{};
  auto setTap=[&](uint32_t k,uint32_t r,std::complex<float> a,std::complex<float> b){
   fwd[k+r*kCases]=a;spec[k+r*kCases]=b;
  };
  // Case 0: exact RADV GFX1151 real-part FMA reassociation counterexample.
  setTap(0,0,{eps24,0.0f},{1.0f,0.0f});
  setTap(0,1,{1.0f,1.0f},{1.0f,1.0f});
  setTap(0,2,{1.0f,-1.0f},{1.0f,-1.0f});
  setTap(0,3,{0.0f,0.0f},{0.0f,0.0f});
  // Case 1: imaginary-part FMA reassociation counterexample.
  setTap(1,0,{0.0f,eps24},{1.0f,0.0f});
  setTap(1,1,{1.0f,1.0f},{1.0f,-1.0f});
  setTap(1,2,{-1.0f,1.0f},{1.0f,1.0f});
  setTap(1,3,{0.0f,0.0f},{0.0f,0.0f});
  // Case 2: negative-real / positive-imag cancellation counterexample.
  setTap(2,0,{-eps24,eps24},{1.0f,0.0f});
  setTap(2,1,{1.0f,1.0f},{1.0f,1.0f});
  setTap(2,2,{1.0f,-1.0f},{1.0f,-1.0f});
  setTap(2,3,{0.0f,0.0f},{0.0f,0.0f});
  // Case 3: intra-product real FMA contraction check (ax*bx - ay*by == 0, not -2^-46).
  setTap(3,0,{p23,p23},{m23,m23});
  // Case 4: intra-product imag FMA contraction check (ax*by + ay*bx == 0, not -2^-46).
  setTap(4,0,{p23,-p23},{m23,m23});
  // Case 5: chained multi-product cancelling taps preserving 2^-24.
  setTap(5,0,{eps24,0.0f},{1.0f,0.0f});
  setTap(5,1,{2.0f,2.0f},{0.5f,0.5f});
  setTap(5,2,{4.0f,-4.0f},{0.25f,-0.25f});
  setTap(5,3,{0.5f,0.5f},{2.0f,-2.0f});
  // Case 6 & 7: multi-product non-dyadic FP32 accumulations.
  setTap(6,0,{0.3f,-0.7f},{1.33333337f,0.625f});
  setTap(6,1,{-0.9f,0.4f},{-0.25f,1.125f});
  setTap(6,2,{1.25f,-0.375f},{0.7f,-0.3f});
  setTap(6,3,{-0.6f,-0.8f},{0.875f,0.125f});
  setTap(7,0,{1.1f,0.9f},{-0.6f,0.8f});
  setTap(7,1,{-0.75f,1.3f},{0.4f,-0.95f});
  setTap(7,2,{0.2f,-1.4f},{-1.2f,-0.35f});
  setTap(7,3,{0.85f,0.45f},{0.65f,-0.55f});

  // Turns layout: [0]=blockTurn(1,0), [1]=blockTurn(rot), [2..33]=foldRoots (32 entries).
  // Keep foldRoots[0..23]=(1,0) so cases 0..5 stay exact; use non-trivial unit turns on 24..31.
  constexpr uint32_t kFoldRootsBase=2u;
  std::array<std::complex<float>,kFoldRootsBase+kFft> turns{};
  turns[0]={1.0f,0.0f};
  turns[1]={0.6f,0.8f};
  for(uint32_t idx=0;idx<kFft;++idx){
   turns[kFoldRootsBase+idx]=(idx>=24u)
     ?std::complex<float>(channelizer::mixerTurn(idx,-1,kFft))
     :std::complex<float>(1.0f,0.0f);
  }
  std::array<wideband_gpu::LaneDispatch,kDec> lanesAll{};
  for(uint32_t r=0;r<kDec;++r){
   lanesAll[r].firstRemainder=r;lanesAll[r].decimation=kDec;
   lanesAll[r].baseReal=f32Bits(1.0f);lanesAll[r].baseImaginary=f32Bits(0.0f);
   lanesAll[r].padding2=0u;lanesAll[r].padding3=1u; // T = 1 -> turns[0] = (1,0)
  }

  auto computeOracle=[&](uint32_t firstRem)->std::array<std::complex<float>,kCases>{
   std::array<std::complex<float>,kCases> out{};
   for(uint32_t k=0;k<kCases;++k){
    const uint32_t phaseOffset=firstRem==0u?kDec:firstRem;
    uint32_t phase=k*phaseOffset;
    const uint32_t step=firstRem*kCases;
    std::complex<float> sum{0.0f,0.0f};
    if(step==0u){
     for(uint32_t r=0;r<kDec;++r)sum=groupedAccum(sum,fwd[k+r*kCases],spec[k+r*kCases]);
     sum=groupedMul(sum,turns[kFoldRootsBase+phase]);
    }else{
     for(uint32_t r=0;r<kDec;++r){
      const auto prod=groupedMul(fwd[k+r*kCases],spec[k+r*kCases]);
      sum=groupedAccum(sum,prod,turns[kFoldRootsBase+phase]);
      phase=phase>=kFft-step?phase-(kFft-step):phase+step;
     }
    }
    const auto rot=groupedMul({1.0f,0.0f},turns[0]);
    out[k]=groupedMul(sum,rot);
   }
   return out;
  };
  std::array<std::array<std::complex<float>,kCases>,kDec> expected{};
  for(uint32_t r=0;r<kDec;++r)expected[r]=computeOracle(r);
  if(f32Bits(expected[0][0].real())!=f32Bits(eps24)||f32Bits(expected[0][0].imag())!=0u)
   throw std::logic_error("CPU parity: wideband fold oracle failed counterexample");

  constexpr auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  constexpr auto preferred=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  Buffer probeFwd(ctx,sizeof(fwd),host,preferred);
  Buffer probeSpec(ctx,sizeof(spec),host,preferred);
  Buffer probeLaneZ(ctx,sizeof(wideband_gpu::LaneDispatch),host,preferred);
  Buffer probeLaneN(ctx,(kDec-1u)*sizeof(wideband_gpu::LaneDispatch),host,preferred);
  Buffer probeLaneM(ctx,kDec*sizeof(wideband_gpu::LaneDispatch),host,preferred);
  Buffer probeOutZ(ctx,kCases*sizeof(std::complex<float>),host,preferred);
  Buffer probeOutN(ctx,(kDec-1u)*kCases*sizeof(std::complex<float>),host,preferred);
  Buffer probeOutM(ctx,kDec*kCases*sizeof(std::complex<float>),host,preferred);
  Buffer probeTurns(ctx,sizeof(turns),host,preferred);
  std::memcpy(probeFwd.mapped,fwd.data(),sizeof(fwd));probeFwd.flush(0,probeFwd.bytes);
  std::memcpy(probeSpec.mapped,spec.data(),sizeof(spec));probeSpec.flush(0,probeSpec.bytes);
  std::memcpy(probeLaneZ.mapped,&lanesAll[0],sizeof(lanesAll[0]));probeLaneZ.flush(0,probeLaneZ.bytes);
  std::memcpy(probeLaneN.mapped,&lanesAll[1],(kDec-1u)*sizeof(lanesAll[0]));probeLaneN.flush(0,probeLaneN.bytes);
  std::memcpy(probeLaneM.mapped,lanesAll.data(),kDec*sizeof(lanesAll[0]));probeLaneM.flush(0,probeLaneM.bytes);
  std::memcpy(probeTurns.mapped,turns.data(),sizeof(turns));probeTurns.flush(0,probeTurns.bytes);
  std::memset(probeOutZ.mapped,0xa5,probeOutZ.bytes);probeOutZ.flush(0,probeOutZ.bytes);
  std::memset(probeOutN.mapped,0xa5,probeOutN.bytes);probeOutN.flush(0,probeOutN.bytes);
  std::memset(probeOutM.mapped,0xa5,probeOutM.bytes);probeOutM.flush(0,probeOutM.bytes);

  auto runProbeVariant=[&](bool exactOps,uint32_t& zeroPass,uint32_t& nonZeroPass,uint32_t& mixedPass,bool throwOnMismatch)->bool{
   std::memset(probeOutZ.mapped,0xa5,probeOutZ.bytes);probeOutZ.flush(0,probeOutZ.bytes);
   std::memset(probeOutN.mapped,0xa5,probeOutN.bytes);probeOutN.flush(0,probeOutN.bytes);
   std::memset(probeOutM.mapped,0xa5,probeOutM.bytes);probeOutM.flush(0,probeOutM.bytes);
   const auto probeSrc=rowShader(foldedProductGlsl(exactOps),kCases);
   const FoldSpec specZ(kFft,kCases,kDec,0u,0u,1u,1u);
   const FoldSpec specN(kFft,kCases,kDec,0u,0u,1u,2u);
   const FoldSpec specM(kFft,kCases,kDec,0u,0u,1u,0u);
   Kernel kZero(ctx,probeSrc.c_str(),{&probeFwd,&probeSpec,&probeLaneZ,&probeOutZ,&probeTurns},sizeof(WidePush),&specZ.info);
   Kernel kNonZero(ctx,probeSrc.c_str(),{&probeFwd,&probeSpec,&probeLaneN,&probeOutN,&probeTurns},sizeof(WidePush),&specN.info);
   Kernel kMixed(ctx,probeSrc.c_str(),{&probeFwd,&probeSpec,&probeLaneM,&probeOutM,&probeTurns},sizeof(WidePush),&specM.info);
   VkCommandBuffer cmd=VK_NULL_HANDLE;
   VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
   ai.commandPool=ctx.pool;ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=1;
   check(vkAllocateCommandBuffers(ctx.device,&ai,&cmd),"wideband fold probe alloc");
   try{
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd,&bi),"wideband fold probe begin");
    stageBarrier(cmd,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_WRITE_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
    WidePush wpZ{kCases,1u,1u,kFft,kFft,0u,1u,kFft,kFft,1u,0u,1u,kDec,kCases,kFoldRootsBase};
    WidePush wpN=wpZ;wpN.lanes=kDec-1u;
    WidePush wpM=wpZ;wpM.lanes=kDec;
    dispatchRows(cmd,kZero,wpZ,kCases);
    dispatchRows(cmd,kNonZero,wpN,kCases);
    dispatchRows(cmd,kMixed,wpM,kCases);
    stageBarrier(cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
      VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
    check(vkEndCommandBuffer(cmd),"wideband fold probe end");
    ensureContextNotTimedOut(ctx,"wideband fold probe submit");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};si.commandBufferCount=1;si.pCommandBuffers=&cmd;
    check(vkQueueSubmit(ctx.queue,1,&si,ctx.fence),"wideband fold probe submit");
    checkFenceWait(ctx,ctx.fence,waitFenceBounded(ctx,ctx.fence,"wideband fold probe wait"),"wideband fold probe wait");
    check(vkResetFences(ctx.device,1,&ctx.fence),"wideband fold probe fence reset");
   }catch(...){
    ctx.quarantine.retireCommandBuffer(ctx.device,ctx.pool,cmd);
    throw;
   }
   ctx.quarantine.retireCommandBuffer(ctx.device,ctx.pool,cmd);
   probeOutZ.invalidate(0,probeOutZ.bytes);
   probeOutN.invalidate(0,probeOutN.bytes);
   probeOutM.invalidate(0,probeOutM.bytes);
   const auto* outZ=static_cast<const std::complex<float>*>(probeOutZ.mapped);
   const auto* outN=static_cast<const std::complex<float>*>(probeOutN.mapped);
   const auto* outM=static_cast<const std::complex<float>*>(probeOutM.mapped);
   auto checkLane=[&](const char* mode,uint32_t rem,const std::complex<float>* got,uint32_t& passed)->bool{
    for(uint32_t k=0;k<kCases;++k){
     if(f32Bits(got[k].real())!=f32Bits(expected[rem][k].real())||
        f32Bits(got[k].imag())!=f32Bits(expected[rem][k].imag())){
      if(throwOnMismatch){
       ctx.verifiedWidebandFoldProbed=true;ctx.verifiedWidebandFold=false;
       std::fprintf(stderr,"VW_CPU_WB_FOLD mode=%s rem=%u case=%u device=(%08x,%08x) expected=(%08x,%08x)\n",
         mode,rem,k,f32Bits(got[k].real()),f32Bits(got[k].imag()),
         f32Bits(expected[rem][k].real()),f32Bits(expected[rem][k].imag()));
       throw std::runtime_error(std::string("CPU parity: wideband complex fold arithmetic mismatch (")+mode+")");
      }
      return false;
     }
     ++passed;
    }
    return true;
   };
   zeroPass=0u;nonZeroPass=0u;mixedPass=0u;
   if(!checkLane("zero_rem",0u,outZ,zeroPass))return false;
   for(uint32_t r=1u;r<kDec;++r)if(!checkLane("non_zero_rem",r,outN+(r-1u)*kCases,nonZeroPass))return false;
   for(uint32_t r=0u;r<kDec;++r)if(!checkLane("mixed",r,outM+r*kCases,mixedPass))return false;
   return true;
  };
  uint32_t zeroPass=0u,nonZeroPass=0u,mixedPass=0u;
  (void)runProbeVariant(false,zeroPass,nonZeroPass,mixedPass,true);
  bool exactOpsOk=false;
  if(ensureVerifiedFma(ctx)&&ctx.verifiedFmaExactOps){
   uint32_t ez=0u,en=0u,em=0u;
   exactOpsOk=runProbeVariant(true,ez,en,em,false);
  }
  ctx.verifiedWidebandFold=true;
  ctx.verifiedWidebandFoldExactOps=exactOpsOk;
  ctx.verifiedWidebandFoldProbed=true;
  const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
  std::fprintf(stderr,"VW_CPU_WB_FOLD cases=%u zero_rem_pass=%u non_zero_rem_pass=%u mixed_pass=%u verified_fma=%d exact_ops=%d ms=%.3f\n",
    kCases,zeroPass,nonZeroPass,mixedPass,int(ctx.verifiedFma),int(ctx.verifiedWidebandFoldExactOps),ms);
 }
 static uint64_t rawStorageBytes(const wideband_gpu::Config& cfg,const Context& context){
  const auto layout=inputLayout(cfg,context.candidate.properties.limits.maxStorageBufferRange);
  return uint64_t(layout.stride)*cfg.channels*8;
 }
 VulkanWideband(std::shared_ptr<Instance> instance,Candidate candidate,wideband_gpu::Config config)
  :VulkanWideband(std::make_shared<Context>(std::move(instance),std::move(candidate),Context::Arithmetic::fp32),std::move(config),false){}
 VulkanWideband(std::shared_ptr<Context> context,wideband_gpu::Config config,bool deviceOutput,
   std::vector<std::pair<Buffer*,uint32_t>> directRings={},std::shared_ptr<Buffer> sharedRaw={})
  :contextOwner_(std::move(context)),context_(contextOwner_?*contextOwner_:throw std::invalid_argument("Missing wideband context")),deviceOutput_(deviceOutput),plan_(std::move(config)),cmds_(context_){
  const uint64_t maxRange=context_.candidate.properties.limits.maxStorageBufferRange;
  const auto layout=inputLayout(plan_.config(),maxRange);
  const uint64_t bank=layout.bank,target=layout.target;
  overlap_=layout.overlap;decimation_=layout.decimation;stride_=layout.stride;
  sharedForward_=layout.sharedFft!=0;readOverlap_=layout.readOverlap;
  const VkMemoryPropertyFlags device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  const uint32_t compact=plan_.config().maxInputSamples+overlap_;
  const uint64_t rowBytes=uint64_t(plan_.config().channels)*8;
  // Keep the packed route only when it lets us reuse a compact pool.
  if(readOverlap_&&sharedRaw&&(sharedRaw->properties&device)==device&&
     sharedRaw->bytes>=rowBytes*compact&&sharedRaw->bytes<rowBytes*stride_){
   readOverlap_=false;
   stride_=compact;
  }
  fft_=sharedForward_?layout.sharedFft:fftSize(overlap_+1,bank,target);
  hop_=fft_-overlap_;
  decimated_=sharedForward_&&decimation_>=2&&fft_%decimation_==0&&overlap_%decimation_==0;
  inverse_=decimated_?fft_/decimation_:fft_;
  blocks_=uint32_t((uint64_t(plan_.config().maxInputSamples)+hop_-1)/hop_);
  useFf_=sharedForward_&&decimated_&&isPow2(fft_)&&isPow2(inverse_)&&uint64_t(fft_)*plan_.config().channels*16<=maxRange&&uint64_t(inverse_)*bank*16<=maxRange;
  const uint64_t bytesPerBlock=useFf_?(32ULL*plan_.config().channels*fft_+40ULL*plan_.config().channels*uint64_t(inverse_)*plan_.config().lanes.size()):(sharedForward_?8ULL*plan_.config().channels*(fft_+uint64_t(inverse_)*plan_.config().lanes.size()):8ULL*fft_*bank);uint64_t maxBlockBatch=std::max<uint64_t>(1,target/bytesPerBlock);if(sharedForward_){const uint64_t fwdBytesPerBlock=(useFf_?16ULL:8ULL)*plan_.config().channels*fft_;if(fwdBytesPerBlock)maxBlockBatch=std::min(maxBlockBatch,std::max<uint64_t>(1,(8ULL<<20)/fwdBytesPerBlock));}blockBatch_=uint32_t(std::min<uint64_t>(blocks_,maxBlockBatch));batches_=uint32_t(bank*blockBatch_);
  // Folding/shared transforms keep the same capacity and numerical guards as FP32.
  const uint64_t workCount=uint64_t(inverse_)*batches_,outputCount=plan_.layout().outputElements;if(workCount*8>maxRange)throw std::runtime_error("Wideband FFT work exceeds device range");
  if(useFf_&&(workCount*16>maxRange||uint64_t(fft_)*plan_.config().channels*blockBatch_*16>maxRange))useFf_=false;
  // Deduplicate identical lane filter spectra to cut VRAM, FFTW setup, and L2 footprint.
  std::vector<uint32_t> uniqueLanes;
  spectrumIndices_.resize(plan_.config().lanes.size());
  for(size_t lane=0;lane<plan_.config().lanes.size();++lane){
   const auto& laneTaps=plan_.config().lanes[lane].taps;
   uint32_t found=UINT32_MAX;
   for(size_t u=0;u<uniqueLanes.size();++u){
    if(plan_.config().lanes[uniqueLanes[u]].taps==laneTaps){found=uint32_t(u);break;}
   }
   if(found==UINT32_MAX){found=uint32_t(uniqueLanes.size());uniqueLanes.push_back(uint32_t(lane));}
   spectrumIndices_[lane]=found;
  }
  const VkMemoryPropertyFlags host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  const VkMemoryPropertyFlags preferred=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  // Short integer periods keep fast lookup; shared-forward lanes precompute the exact
  // block phase cycle T = P / gcd(P, H) with table[b] = existingTurn[floorMod(b*H - O, P)].
  // Others use 4096-sample turns + exact anchors.
  std::vector<std::complex<double>> turnValuesDouble(1,{1.0,0.0});
  turnOffsets_.resize(plan_.config().lanes.size());
  anchorOffsets_.assign(plan_.config().lanes.size(),UINT32_MAX);
  blockPhasePeriods_.assign(plan_.config().lanes.size(),0u);
  constexpr uint32_t maxLaneTurns=65536,maxTotalTurns=1048576;
  const uint32_t anchors=1+(stride_-1)/4096;
  for(size_t lane=0;lane<plan_.config().lanes.size();++lane){
   const double center=plan_.config().lanes[lane].centerOffsetHz;
   uint64_t samplePeriod=0;
   uint32_t tablePeriod=0;
   if(std::trunc(center)==center){
    const uint64_t magnitude=uint64_t(std::abs(center));
    samplePeriod=plan_.config().inputRateHz/std::gcd<uint64_t>(plan_.config().inputRateHz,magnitude%plan_.config().inputRateHz);
    const uint64_t cycle=sharedForward_?blockPhaseCycleLength(samplePeriod,hop_):samplePeriod;
    if(cycle<=maxLaneTurns&&turnValuesDouble.size()+cycle<=maxTotalTurns)tablePeriod=uint32_t(cycle);
   }
   const uint32_t count=tablePeriod?tablePeriod:4096u;
   const uint64_t total=turnValuesDouble.size()+count+(tablePeriod?0u:anchors);
   if(total>UINT32_MAX||total*8>context_.candidate.properties.limits.maxStorageBufferRange)
    throw std::runtime_error("Wideband phase table exceeds device range");
   turnOffsets_[lane]=uint32_t(turnValuesDouble.size());
   blockPhasePeriods_[lane]=tablePeriod;
   if(tablePeriod&&sharedForward_){
    for(uint32_t b=0;b<tablePeriod;++b){
     const uint64_t idx=blockPhaseTurnIndex(b,samplePeriod,hop_,overlap_);
     turnValuesDouble.emplace_back(channelizer::mixerTurn(idx,center,plan_.config().inputRateHz));
    }
   }else{
    for(uint32_t index=0;index<count;++index)
     turnValuesDouble.emplace_back(channelizer::mixerTurn(index,center,plan_.config().inputRateHz));
   }
   if(!tablePeriod){anchorOffsets_[lane]=uint32_t(turnValuesDouble.size());turnValuesDouble.resize(total);}
  }
  // Exact modular fold roots reuse the canonical phase table.
  if(decimated_){
   const uint64_t total=turnValuesDouble.size()+uint64_t(fft_);
   if(total>UINT32_MAX||total*8>context_.candidate.properties.limits.maxStorageBufferRange)
    throw std::runtime_error("Wideband fold phase table exceeds device range");
   foldRoots_=uint32_t(turnValuesDouble.size());
   for(uint32_t index=0;index<fft_;++index)
    turnValuesDouble.emplace_back(channelizer::mixerTurn(index,-1,fft_));
  }
  if(useFf_&&turnValuesDouble.size()*16>maxRange)useFf_=false;
  const bool useDirectRings=deviceOutput_&&!directRings.empty();
  if(useDirectRings&&directRings.size()!=plan_.config().lanes.size())
   throw std::invalid_argument("Wideband direct ring count differs from lane count");
  const uint64_t rawBytes=uint64_t(stride_)*plan_.config().channels*8;
  if(context_.topology.unifiedDirect&&!sharedRaw){
   raw_=std::make_shared<Buffer>(context_,rawBytes,host|device,preferred);
   rawAliased_=true;
  }else{
   rawUpload_=std::make_unique<Buffer>(context_,rawBytes,host,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if(sharedRaw&&sharedRaw->bytes>=rawBytes&&(sharedRaw->properties&device)==device)raw_=std::move(sharedRaw);
   else raw_=std::make_shared<Buffer>(context_,rawBytes,device);
  }
  const uint64_t elemBytes=useFf_?16ULL:8ULL;
  if(useFf_){
   const uint32_t maxShmem=context_.candidate.properties.limits.maxComputeSharedMemorySize;
   ffFwdMode_=selectFfMode(fft_,maxShmem);
   ffInvMode_=selectFfMode(inverse_,maxShmem);
   ffForwardB_=std::make_unique<Buffer>(context_,uint64_t(fft_)*plan_.config().channels*blockBatch_*16ULL,device);
   ffWorkA_=std::make_unique<Buffer>(context_,workCount*16ULL,device);
   if(ffInvMode_!=1u)ffWorkB_=std::make_unique<Buffer>(context_,workCount*16ULL,device);
   ffTwiddles_=std::make_unique<Buffer>(context_,uint64_t(fft_/2)*16ULL,device);
   ffBases_=std::make_unique<Buffer>(context_,uint64_t(plan_.config().lanes.size())*16ULL,device);
   ffBasesHost_.resize(plan_.config().lanes.size());
  }
  if(sharedForward_&&ffFwdMode_!=1u)forward_=std::make_unique<Buffer>(context_,uint64_t(fft_)*plan_.config().channels*blockBatch_*elemBytes,device);
  const bool gatherNarrow=useFf_&&ffInvMode_==0u;
  if(!useFf_)work_=std::make_unique<Buffer>(context_,workCount*8,device);
  spectra_=std::make_unique<Buffer>(context_,uint64_t(fft_)*uniqueLanes.size()*elemBytes,device);dispatch_=std::make_unique<Buffer>(context_,plan_.config().lanes.size()*sizeof(wideband_gpu::LaneDispatch),device);
  turns_=std::make_unique<Buffer>(context_,turnValuesDouble.size()*elemBytes,device);
  if(!useDirectRings){
   if(deviceOutput_)output_=std::make_unique<Buffer>(context_,outputCount*8,device);
   else if(context_.topology.unifiedDirect)output_=std::make_unique<Buffer>(context_,outputCount*8,host|device,preferred);
   else{output_=std::make_unique<Buffer>(context_,outputCount*8,device);outputHost_=std::make_unique<Buffer>(context_,outputCount*8,host,preferred);}
  }
  Buffer spectraUpload(context_,spectra_->bytes,host,preferred),turnsUpload(context_,turns_->bytes,host,preferred);
  if(useFf_){auto* p=static_cast<FfComplex*>(turnsUpload.mapped);for(size_t i=0;i<turnValuesDouble.size();++i)p[i]=toFf(turnValuesDouble[i]);}
  else{auto* p=static_cast<std::complex<float>*>(turnsUpload.mapped);for(size_t i=0;i<turnValuesDouble.size();++i)p[i]=std::complex<float>(turnValuesDouble[i]);}
  turnsUpload.flush(0,turnsUpload.bytes);
  std::unique_ptr<Buffer> twiddlesUpload;
  if(useFf_){
   twiddlesUpload=std::make_unique<Buffer>(context_,ffTwiddles_->bytes,host,preferred);
   auto* tw=static_cast<FfComplex*>(twiddlesUpload->mapped);
   const double twoPi=2.0*std::acos(-1.0);
   for(uint32_t k=0;k<fft_/2;++k){
    const double ang=-twoPi*double(k)/double(fft_);
    tw[k]=toFf({std::cos(ang),std::sin(ang)});
   }
   twiddlesUpload->flush(0,twiddlesUpload->bytes);
  }
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=context_.pool;ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=1;check(vkAllocateCommandBuffers(context_.device,&ai,&cmds_.command),"wideband command");
  if(deviceOutput_){
   VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
   cai.commandPool=context_.pool;cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;cai.commandBufferCount=2;
   check(vkAllocateCommandBuffers(context_.device,&cai,cmds_.chunkCommands.data()),"wideband chunk commands");
   VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   for(auto& f:cmds_.chunkFences)check(vkCreateFence(context_.device,&fi,nullptr,&f),"wideband chunk fence");
  }
  if(::blah2::vw_trace::enabled()&&context_.timestampValidBits>0){
   VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
   qi.queryType=VK_QUERY_TYPE_TIMESTAMP;
   qi.queryCount=4u;
   for(auto& qp:cmds_.traceQueryPools){
    if(vkCreateQueryPool(context_.device,&qi,nullptr,&qp)!=VK_SUCCESS)
     qp=VK_NULL_HANDLE;
   }
  }
  std::vector<std::complex<double>> in(fft_),out(fft_);auto* a=reinterpret_cast<fftw_complex*>(in.data());auto* b=reinterpret_cast<fftw_complex*>(out.data());fftw_plan fp=fftw_plan_dft_1d(int(fft_),a,b,FFTW_FORWARD,FFTW_ESTIMATE);if(!fp)throw std::runtime_error("Wideband filter FFT plan failed");
  const double invFft=1.0/double(fft_);
  for(size_t u=0;u<uniqueLanes.size();++u){std::fill(in.begin(),in.end(),std::complex<double>{});const auto&t=plan_.config().lanes[uniqueLanes[u]].taps;for(size_t i=0;i<t.size();++i)in[i]=t[i];fftw_execute(fp);
   if(useFf_){auto* sp=static_cast<FfComplex*>(spectraUpload.mapped)+u*fft_;for(uint32_t i=0;i<fft_;++i)sp[i]=toFf(out[i]*invFft);}
   else{auto* sp=static_cast<std::complex<float>*>(spectraUpload.mapped)+u*fft_;for(uint32_t i=0;i<fft_;++i)sp[i]=std::complex<float>(out[i]*invFft);}
  }fftw_destroy_plan(fp);spectraUpload.flush(0,spectraUpload.bytes);VkCommandBufferBeginInfo uploadBegin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};uploadBegin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;check(vkBeginCommandBuffer(cmds_.command,&uploadBegin),"wideband spectra upload recording");VkBufferCopy spectraCopy{0,0,spectra_->bytes},turnsCopy{0,0,turns_->bytes};vkCmdCopyBuffer(cmds_.command,spectraUpload.handle,spectra_->handle,1,&spectraCopy);vkCmdCopyBuffer(cmds_.command,turnsUpload.handle,turns_->handle,1,&turnsCopy);if(twiddlesUpload){VkBufferCopy twCopy{0,0,ffTwiddles_->bytes};vkCmdCopyBuffer(cmds_.command,twiddlesUpload->handle,ffTwiddles_->handle,1,&twCopy);}check(vkEndCommandBuffer(cmds_.command),"wideband spectra upload recording");submit(cmds_.command);
  qualifyWidebandFold(context_);
  bool allPrecomputed=true,allPow2Cycle=true;
  for(size_t lane=0;lane<plan_.config().lanes.size();++lane){
   if(anchorOffsets_[lane]!=UINT32_MAX||blockPhasePeriods_[lane]==0u){allPrecomputed=false;allPow2Cycle=false;break;}
   const uint32_t t=blockPhasePeriods_[lane];
   if((t&(t-1u))!=0u)allPow2Cycle=false;
  }
  const uint32_t phaseMode=allPow2Cycle?1u:(allPrecomputed?2u:0u);
  const auto wgSplit=[](uint32_t length)->std::pair<uint32_t,uint32_t>{
   if(length%128u!=0u)return {0u,0u};
   const uint32_t wgs=length/128u;
   return {wgs,(wgs>1u&&isPow2(wgs))?log2Pow2(wgs):0u};
  };
  if(useFf_){
   const auto prodSrc=rowShader(ffFoldedProductGlsl(),inverse_);
   Buffer* fwdOut=nullptr;
   if(ffFwdMode_!=0u){
    const auto first=ffFwdMode_==1u?ffSinglePassGlsl(FfIo::raw):ffFourStep1Glsl(FfIo::raw);
    ffFwdAB_=std::make_unique<Kernel>(context_,first.c_str(),
      std::vector<Buffer*>{raw_.get(),ffForwardB_.get(),ffTwiddles_.get()},sizeof(FfInputPush));
    fwdOut=ffForwardB_.get();
    if(ffFwdMode_==2u){
     const auto second=ffFourStep2Glsl(FfIo::intermediate);
     ffFwdBA_=std::make_unique<Kernel>(context_,second.c_str(),
       std::vector<Buffer*>{ffForwardB_.get(),forward_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
     fwdOut=forward_.get();
    }
   }else{
    const auto packSrc=ffSharedPackGlsl();
    pack_=std::make_unique<Kernel>(context_,packSrc.c_str(),std::vector<Buffer*>{raw_.get(),dispatch_.get(),forward_.get()},sizeof(WidePush));
    const auto fftSrc=ffStockhamGlsl();
    ffFwdAB_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{forward_.get(),ffForwardB_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
    ffFwdBA_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{ffForwardB_.get(),forward_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
    fwdOut=(log2Pow2(fft_)&1u)?ffForwardB_.get():forward_.get();
   }
   const auto [wgsPerSlot,wgsShift]=wgSplit(inverse_);
   const FoldSpec specGen(fft_,inverse_,decimation_,wgsPerSlot,wgsShift,phaseMode,0u);
   const FoldSpec specZero(fft_,inverse_,decimation_,wgsPerSlot,wgsShift,phaseMode,1u);
   const FoldSpec specNonZero(fft_,inverse_,decimation_,wgsPerSlot,wgsShift,phaseMode,2u);
   const std::vector<Buffer*> prodBindings{fwdOut,spectra_.get(),dispatch_.get(),ffWorkA_.get(),turns_.get(),ffBases_.get()};
   product_=std::make_unique<Kernel>(context_,prodSrc.c_str(),prodBindings,sizeof(WidePush),&specGen.info);
   productZeroRem_=std::make_unique<Kernel>(context_,prodSrc.c_str(),prodBindings,sizeof(WidePush),&specZero.info);
   productNonZeroRem_=std::make_unique<Kernel>(context_,prodSrc.c_str(),prodBindings,sizeof(WidePush),&specNonZero.info);
   if(ffInvMode_==2u){
    const auto p1=ffFourStep1Glsl(FfIo::intermediate);
    ffWorkAB_=std::make_unique<Kernel>(context_,p1.c_str(),std::vector<Buffer*>{ffWorkA_.get(),ffWorkB_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
   }else if(ffInvMode_==0u){
    const auto fftSrc=ffStockhamGlsl();
    ffWorkAB_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{ffWorkA_.get(),ffWorkB_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
    ffWorkBA_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{ffWorkB_.get(),ffWorkA_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
   }
  }else{
   transform_=widebandPlan(*work_,inverse_,batches_);
   if(sharedForward_){
    forwardTransform_=forwardPlan(blockBatch_);
    pack_=std::make_unique<Kernel>(context_,sharedPackSource,
      std::vector<Buffer*>{raw_.get(),dispatch_.get(),forward_.get()},sizeof(WidePush));
    const auto prodSrc=rowShader(decimated_?foldedProductGlsl(context_.verifiedWidebandFoldExactOps):std::string(sharedProductSource),inverse_);
    const std::vector<Buffer*> prodBindings{forward_.get(),spectra_.get(),dispatch_.get(),work_.get(),turns_.get()};
    const auto [wgsPerSlot,wgsShift]=wgSplit(inverse_);
    if(decimated_){
     const FoldSpec specGen(fft_,inverse_,decimation_,wgsPerSlot,wgsShift,phaseMode,0u);
     const FoldSpec specZero(fft_,inverse_,decimation_,wgsPerSlot,wgsShift,phaseMode,1u);
     const FoldSpec specNonZero(fft_,inverse_,decimation_,wgsPerSlot,wgsShift,phaseMode,2u);
     product_=std::make_unique<Kernel>(context_,prodSrc.c_str(),prodBindings,sizeof(WidePush),&specGen.info);
     productZeroRem_=std::make_unique<Kernel>(context_,prodSrc.c_str(),prodBindings,sizeof(WidePush),&specZero.info);
     productNonZeroRem_=std::make_unique<Kernel>(context_,prodSrc.c_str(),prodBindings,sizeof(WidePush),&specNonZero.info);
    }else{
     const RowSpec specRow(fft_,wgsPerSlot,wgsShift,phaseMode,4u);
     product_=std::make_unique<Kernel>(context_,prodSrc.c_str(),prodBindings,sizeof(WidePush),&specRow.info);
    }
   }else{
    const auto packSrc=rowShader(packSource,fft_),prodSrc=rowShader(productSource,fft_);
    const auto [wgsPerSlot,wgsShift]=wgSplit(fft_);
    const RowSpec specRow(fft_,wgsPerSlot,wgsShift,0u,3u);
    pack_=std::make_unique<Kernel>(context_,packSrc.c_str(),
      std::vector<Buffer*>{raw_.get(),dispatch_.get(),work_.get(),turns_.get()},sizeof(WidePush),&specRow.info);
    product_=std::make_unique<Kernel>(context_,prodSrc.c_str(),
      std::vector<Buffer*>{work_.get(),spectra_.get(),dispatch_.get()},sizeof(WidePush),&specRow.info);
   }
   if(blocks_>blockBatch_){const uint32_t tail=blocks_%blockBatch_;if(tail)tailPlans_.push_back(createBatchPlan(tail));}
  }
  const auto gatherSource=ffInvMode_==1u?ffSinglePassGlsl(FfIo::output):
    ffInvMode_==2u?ffFourStep2Glsl(FfIo::output):wideband_gpu::gatherShaderSource(gatherNarrow);
  Buffer* gathered=work_.get();
  if(useFf_){
   const bool useB=ffInvMode_==2u||(gatherNarrow&&(log2Pow2(inverse_)&1u));
   gathered=useB?ffWorkB_.get():ffWorkA_.get();
  }
  if(useDirectRings){
   ringCapacities_.reserve(directRings.size());
   ringChannelOrders_.assign(directRings.size(),wideband_gpu::identityChannelOrder);
   for(const auto& target:directRings){
    if(!target.first||!target.second)throw std::invalid_argument("Wideband direct ring target invalid");
    target.first->requireDeviceLocal("wideband direct lane ring");
    ringCapacities_.push_back(target.second);
   }
  }
  const uint32_t slots=useDirectRings?uint32_t(directRings.size()):1;
  std::vector<Buffer*> bindings{gathered,useDirectRings?directRings[0].first:output_.get()};
  if(ffInvMode_)bindings.push_back(ffTwiddles_.get());
  gather_=std::make_unique<Kernel>(context_,gatherSource.c_str(),bindings,
    ffInvMode_?sizeof(FfOutputPush):sizeof(wideband_gpu::GatherPush),nullptr,slots);
  for(uint32_t i=1;i<slots;++i){
   bindings[1]=directRings[i].first;
   gather_->bindBuffersSlot(i,bindings);
  }
  if(deviceOutput_){
   if(overlap_)deviceHistory_=std::make_unique<Buffer>(context_,uint64_t(overlap_)*plan_.config().channels*8,device);
   for(Buffer* buffer:{raw_.get(),forward_.get(),ffForwardB_.get(),work_.get(),ffWorkA_.get(),ffWorkB_.get(),spectra_.get(),ffTwiddles_.get(),
                      dispatch_.get(),turns_.get(),ffBases_.get(),output_.get(),deviceHistory_.get()})
    if(buffer)buffer->requireDeviceLocal("wideband FFT, gather or phase data");
  }else history_.assign(uint64_t(overlap_)*plan_.config().channels,{});
 }
 // Never flush VW_TRACE inside ~VulkanWideband(): this destructor runs inside
 // SharedSourceModule::shutdown() BEFORE the worker sends its quit ACK, which
 // can deadlock on a bounded stderr pipe. Flushed after quit ACK / atexit.
 ~VulkanWideband()override=default;
 // The wire/status identity must distinguish identical-named physical devices.
 std::string deviceName()const override{return context_.candidate.info.id;}
 void reset()override{++generation_;plan_.reset();std::fill(history_.begin(),history_.end(),std::complex<float>{});}
 std::vector<wideband_gpu::LaneOutput> process(const std::vector<std::vector<std::complex<float>>>& input,uint64_t first)override{wideband_gpu::Backend::InputView view;view.samples=input.empty()?0:input.front().size();for(const auto& channel:input){if(channel.size()!=view.samples)throw std::invalid_argument("Wideband input channels unpaired");view.channels.push_back(channel.data());}return processView(view,first);}
 std::vector<wideband_gpu::LaneOutput> processView(const wideband_gpu::Backend::InputView& input,uint64_t first)override{
  const auto borrowed=processBorrowed(input,first);
  const auto& d=borrowed.dispatch;
  const auto* values=borrowed.data;
  std::vector<wideband_gpu::LaneOutput> result;
  for(size_t lane=0;lane<d.lanes.size();++lane){const auto&m=d.lanes[lane];wideband_gpu::LaneOutput o;o.frequencyHz=plan_.config().lanes[lane].frequencyHz;o.inputSamplesPerOutput=m.decimation;o.hasFirstInputSample=m.outputSamples!=0;if(o.hasFirstInputSample)o.firstInputSample=first+m.firstRemainder;o.channels.resize(plan_.config().channels);for(uint32_t c=0;c<plan_.config().channels;++c)o.channels[c].assign(values+m.outputOffset+c*m.outputSamples,values+m.outputOffset+(c+1)*m.outputSamples);result.push_back(std::move(o));}
  return result;
 }
 // Lease survives until next dispatch or reset; only metadata crosses CPU.
 struct DeviceBlock {
  const VulkanWideband* producer;
  uint64_t generation,epoch;
  wideband_gpu::Dispatch dispatch;
 };
 DeviceBlock processDevice(const wideband_gpu::Backend::InputView& input,uint64_t first,uint64_t epoch){
  if(!deviceOutput_||!input.samples)throw std::invalid_argument("Wideband device ingress requires nonempty raw IQ and epoch");
  if(epoch!=epoch_){reset();epoch_=epoch;}
  ++generation_;
  return {this,generation_,epoch,dispatch(input,first)};
 }
 DeviceBlock processPackedDevice(const PackedSc16View& input,uint64_t first,uint64_t epoch){
  if(!deviceOutput_||!input.samples||input.samples>plan_.config().maxInputSamples||
     input.channels.size()!=plan_.config().channels||
     std::any_of(input.channels.begin(),input.channels.end(),[](const auto* channel){return !channel;}))
   throw std::invalid_argument("Invalid packed device input");
  preparePacked();
  if(epoch!=epoch_){reset();epoch_=epoch;}
  ++generation_;
  return {this,generation_,epoch,dispatch({{},input.samples},first,&input)};
 }
 Buffer& deviceBuffer(const DeviceBlock& block)const{
  if(!deviceOutput_||block.producer!=this||block.generation!=generation_||block.epoch!=epoch_)
   throw std::invalid_argument("Expired wideband device block");
  return *output_;
 }
 const wideband_gpu::Config& config()const{return plan_.config();}
 void bindRingChannels(size_t lane,const std::vector<uint32_t>& physical){
  if(physical.size()!=config().channels)
   throw std::invalid_argument("Wideband ring channel count differs");
  uint32_t seen=0,order=0;
  for(uint32_t slot=0;slot<physical.size();++slot){
   const auto ch=physical[slot];
   if(ch>=physical.size()||(seen&(1u<<ch)))
    throw std::invalid_argument("Wideband lane input order is not a permutation");
   seen|=1u<<ch;
   order|=ch<<(4u*slot);
  }
  ringChannelOrders_.at(lane)=order;
 }
 Context& context()const{return context_;}
 void setProgressHook(wideband_gpu::ProgressHook hook,void* context)noexcept override{
  progressHook_=hook;progressContext_=context;
 }
 void wake()override{
  check(vkResetCommandBuffer(cmds_.command,0),"wideband wake command reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmds_.command,&bi),"wideband wake recording");
  // Zero-count dispatches bind the input, product and every output ring
  // without reading or writing IQ. This is a wake-up hint, not a memory pin.
  WidePush wp{};
  if(pack_)dispatchWgs(cmds_.command,*pack_,wp,1u);
  else dispatchWgs(cmds_.command,*ffFwdAB_,FfInputPush{},1u);
  if(product_)dispatchWgs(cmds_.command,*product_,wp,1u);
  if(productZeroRem_)dispatchWgs(cmds_.command,*productZeroRem_,wp,1u);
  if(productNonZeroRem_)dispatchWgs(cmds_.command,*productNonZeroRem_,wp,1u);
  const auto slots=std::max(1u,uint32_t(ringCapacities_.size()));
  for(uint32_t slot=0;slot<slots;++slot){
   if(ffInvMode_)dispatchWgs(cmds_.command,*gather_,FfOutputPush{},1u,1u,slot);
   else dispatchWgs(cmds_.command,*gather_,wideband_gpu::GatherPush{},1u,1u,slot);
  }
  check(vkEndCommandBuffer(cmds_.command),"wideband wake recording");
  reportStep(wideband_gpu::WorkerStep::gpu_record_done,0ULL,0ULL);
  submit(cmds_.command,true,0ULL,0ULL);
 }
 wideband_gpu::BorrowedOutput processBorrowed(const wideband_gpu::Backend::InputView& input,uint64_t first)override{
  if(deviceOutput_)throw std::logic_error("A resident wideband stream requires device output");
  auto geometry=dispatch(input,first);
  return {std::move(geometry),static_cast<const std::complex<float>*>((outputHost_?outputHost_:output_)->mapped)};
 }
private:
 uint64_t epoch_=0,generation_=0;
 wideband_gpu::Dispatch dispatch(const wideband_gpu::Backend::InputView& input,uint64_t first,
   const PackedSc16View* packed=nullptr){
  if(!packed&&input.channels.size()!=plan_.config().channels)
    throw std::invalid_argument("Wideband input channels changed");
  uint32_t n=uint32_t(input.samples);
  if(input.samples>plan_.config().maxInputSamples)
    throw std::invalid_argument("Wideband input exceeds capacity");
  for(const auto* channel:input.channels)if(!channel&&n)
    throw std::invalid_argument("Wideband input channel is null");
  auto d=plan_.prepare(first,n);
  auto laneWords=d.lanes;
  struct AnchorSlice{uint64_t dst,src,bytes;};
  std::vector<AnchorSlice> anchorSlices;anchorScratch_.clear();
  uint32_t neededBlocks=0;
  bool allZeroRem=true,allNonZeroRem=true;
  for(size_t lane=0;lane<laneWords.size();++lane){
   laneWords[lane].reserved=spectrumIndices_[lane];
   laneWords[lane].padding2=turnOffsets_[lane];
   laneWords[lane].padding3=blockPhasePeriods_[lane];
   if(laneWords[lane].firstRemainder==0u)allNonZeroRem=false;
   else allZeroRem=false;
   if(laneWords[lane].outputSamples){
    const uint64_t lastInput=uint64_t(laneWords[lane].firstRemainder)+uint64_t(laneWords[lane].outputSamples-1u)*laneWords[lane].decimation;
    neededBlocks=std::max(neededBlocks,uint32_t(lastInput/hop_)+1u);
   }
   if(useFf_)ffBasesHost_[lane]=toFf(channelizer::mixerTurn(first,plan_.config().lanes[lane].centerOffsetHz,plan_.config().inputRateHz));
   if(anchorOffsets_[lane]!=UINT32_MAX){
    laneWords[lane].padding3=0;laneWords[lane].padding1=anchorOffsets_[lane];
    const double center=plan_.config().lanes[lane].centerOffsetHz;
    const auto base=channelizer::mixerTurn(first,center,plan_.config().inputRateHz)*
      std::conj(channelizer::mixerTurn(overlap_,center,plan_.config().inputRateHz));
    const uint32_t count=n?1+(overlap_+n-1)/4096:0;
    if(count){
     const uint64_t eb=useFf_?16ULL:8ULL,bytes=uint64_t(count)*eb,srcOff=anchorScratch_.size();
     anchorScratch_.resize(srcOff+bytes);
     anchorSlices.push_back({uint64_t(anchorOffsets_[lane])*eb,srcOff,bytes});
     if(useFf_){auto* a=reinterpret_cast<FfComplex*>(anchorScratch_.data()+srcOff);for(uint32_t i=0;i<count;++i)a[i]=toFf(base*channelizer::mixerTurn(uint64_t(i)*4096,center,plan_.config().inputRateHz));}
     else{auto* a=reinterpret_cast<std::complex<float>*>(anchorScratch_.data()+srcOff);for(uint32_t i=0;i<count;++i)a[i]=std::complex<float>(base*channelizer::mixerTurn(uint64_t(i)*4096,center,plan_.config().inputRateHz));}
    }
   }
   if(sharedForward_){const auto shift=std::llround(plan_.config().lanes[lane].centerOffsetHz*fft_/plan_.config().inputRateHz);
    laneWords[lane].padding0=uint32_t((shift%int64_t(fft_)+fft_)%fft_);}
  }
  const uint32_t remMode=allZeroRem?1u:(allNonZeroRem?2u:0u);
  auto uploadControls=[&](VkCommandBuffer cmd){
   updateDevice(cmd,dispatch_->handle,0,laneWords.data(),laneWords.size()*sizeof(laneWords[0]));
   if(useFf_)updateDevice(cmd,ffBases_->handle,0,ffBasesHost_.data(),ffBasesHost_.size()*sizeof(FfComplex));
   for(const auto& s:anchorSlices)updateDevice(cmd,turns_->handle,s.dst,anchorScratch_.data()+s.src,s.bytes);
  };
  if(!n){
   if(!deviceOutput_&&d.resetHistory)std::fill(history_.begin(),history_.end(),std::complex<float>{});
   return d;
  }
  const bool traceOn=::blah2::vw_trace::enabled();
  const uint64_t tDispatch0=traceOn?::blah2::vw_trace::nowNs():0u;
  uint64_t copyInNs=0,submitNs=0,waitNs=0,gpuCopyNs=0,gpuFftNs=0;
  bool tsValid=false;
  const uint32_t totalBatches=neededBlocks?(neededBlocks+blockBatch_-1u)/blockBatch_:0u;
  Buffer* upBuf=packed?packedUpload_.get():rawUploadPtr();
  const auto copyInput=[&](uint32_t start,uint32_t count){
   const uint64_t tCp0=traceOn?::blah2::vw_trace::nowNs():0u;
   if(packed)copyRawRange(packed->channels,upBuf,plan_.config().maxInputSamples,0,start,count);
   else copyRawRange(input.channels,upBuf,stride_,overlap_,start,count);
   if(traceOn)copyInNs+=::blah2::vw_trace::nowNs()-tCp0;
  };
  const bool useChunked=deviceOutput_&&totalBatches>=2u&&uint64_t(n)*8>=(4u<<20)&&
    (upBuf->properties&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)!=0;
  if(useChunked){
   const uint32_t numChunks=std::min<uint32_t>(totalBatches,16u);
   const uint32_t chCount=plan_.config().channels;
   const uint64_t prefix=uint64_t(overlap_)*8;
   std::array<bool,2> inFlight{false,false};
   std::array<bool,2> slotHasTs{false,false};
   uint32_t tsValidChunks=0u;
   const auto waitSlot=[&](uint32_t slot){
    if(!inFlight[slot])return;
    const uint64_t tW0=traceOn?::blah2::vw_trace::nowNs():0u;
    const VkResult waited=waitFenceBounded(context_,cmds_.chunkFences[slot],"wideband chunk wait");
    if(waited==VK_TIMEOUT){
     inFlight[slot]=false;
     slotHasTs[slot]=false;
     checkFenceWait(context_,cmds_.chunkFences[slot],waited,"wideband chunk wait");
    }
    check(waited,"wideband chunk wait");
    if(traceOn){
     waitNs+=::blah2::vw_trace::nowNs()-tW0;
     if(slotHasTs[slot]){
      if(readTraceTimestamps(slot,gpuCopyNs,gpuFftNs))++tsValidChunks;
      slotHasTs[slot]=false;
     }
    }
    check(vkResetFences(context_.device,1,&cmds_.chunkFences[slot]),"wideband chunk fence reset");
    inFlight[slot]=false;
   };
   try{
    uint32_t prevSampleEnd=0;
    for(uint32_t chunk=0;chunk<numChunks;++chunk){
     const uint32_t batchStart=(chunk*totalBatches)/numChunks;
     const uint32_t batchEnd=((chunk+1u)*totalBatches)/numChunks;
     const uint32_t blockEnd=std::min(neededBlocks,batchEnd*blockBatch_);
     const uint32_t sampleStart=prevSampleEnd;
     const uint32_t sampleEnd=(chunk+1u==numChunks)?n:std::min<uint32_t>(n,uint32_t(std::min<uint64_t>(n,uint64_t(blockEnd)*hop_)));
     // Overlap CPU memcpy with previous chunk GPU execution.
     copyInput(sampleStart,sampleEnd-sampleStart);
     const uint32_t slot=chunk&1u;
     waitSlot(slot);
     ensureContextNotTimedOut(context_,"wideband chunk submit");
     VkCommandBuffer cmd=cmds_.chunkCommands[slot];
     check(vkResetCommandBuffer(cmd,0),"wideband chunk command reset");
     VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
     check(vkBeginCommandBuffer(cmd,&bi),"wideband chunk recording");
     VkQueryPool slotQp=cmds_.traceQueryPools[slot];
     const bool recordTs=traceOn&&slotQp!=VK_NULL_HANDLE;
     if(recordTs){
      vkCmdResetQueryPool(cmd,slotQp,0u,4u);
      vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,slotQp,0u);
     }
     stageBarrier(cmd,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_SHADER_READ_BIT);
     if(chunk==0){
      uploadControls(cmd);
      if(prefix)for(uint32_t c=0;c<chCount;++c){
       const uint64_t base=uint64_t(c)*stride_*8;
       if(d.resetHistory)vkCmdFillBuffer(cmd,raw_->handle,base,prefix,0);
       else{VkBufferCopy restore{uint64_t(c)*prefix,base,prefix};vkCmdCopyBuffer(cmd,deviceHistory_->handle,raw_->handle,1,&restore);}
      }
     }
     if(packed)recordPackedDecode(cmd,sampleStart,sampleEnd-sampleStart);
     else if(!rawAliased_&&sampleEnd>sampleStart){
      const uint64_t copyBytes=uint64_t(sampleEnd-sampleStart)*8;
      for(uint32_t c=0;c<chCount;++c){
       const uint64_t off=(uint64_t(c)*stride_+overlap_+sampleStart)*8;
       VkBufferCopy copy{off,off,copyBytes};
       vkCmdCopyBuffer(cmd,upBuf->handle,raw_->handle,1,&copy);
      }
     }
     if(packed||!rawAliased_||chunk==0)barrier(cmd);
     if(chunk+1u==numChunks&&deviceHistory_){
      for(uint32_t c=0;c<chCount;++c){
       VkBufferCopy save{(uint64_t(c)*stride_+n)*8,uint64_t(c)*prefix,prefix};
       vkCmdCopyBuffer(cmd,raw_->handle,deviceHistory_->handle,1,&save);
      }
     }
     if(recordTs){
      vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,slotQp,1u);
      vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,slotQp,2u);
     }
     for(uint32_t b=batchStart;b<batchEnd;++b){
      const uint32_t firstBlock=b*blockBatch_;
      const uint32_t activeBlocks=std::min(blockBatch_,neededBlocks-firstBlock);
      recordBatch(cmd,d,first,n,firstBlock,activeBlocks,remMode);
     }
     if(recordTs){
      vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,slotQp,3u);
     }
     check(vkEndCommandBuffer(cmd),"wideband chunk recording");
     VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};s.commandBufferCount=1;s.pCommandBuffers=&cmd;
     const uint64_t tSub0=traceOn?::blah2::vw_trace::nowNs():0u;
     check(vkQueueSubmit(context_.queue,1,&s,cmds_.chunkFences[slot]),"wideband chunk submit");
     if(traceOn)submitNs+=::blah2::vw_trace::nowNs()-tSub0;
     inFlight[slot]=true;
     slotHasTs[slot]=recordTs;
     prevSampleEnd=sampleEnd;
    }
    waitSlot(0);waitSlot(1);
   }catch(...){
    for(uint32_t slot=0;slot<2;++slot){
     if(!inFlight[slot])continue;
     if(context_.quarantine.isTimedOut()){
      context_.quarantine.markTimedOut(cmds_.chunkFences[slot]);
     }else{
      const VkResult waited=waitFenceBounded(context_,cmds_.chunkFences[slot],"wideband chunk unwind");
      if(waited==VK_SUCCESS)vkResetFences(context_.device,1,&cmds_.chunkFences[slot]);
      else context_.quarantine.markTimedOut(cmds_.chunkFences[slot]);
     }
     inFlight[slot]=false;
    }
    throw;
   }
   if(traceOn){
    tsValid=(numChunks>0u&&tsValidChunks==numChunks);
    if(!tsValid){gpuCopyNs=0u;gpuFftNs=0u;}
    const uint64_t tDispatch1=::blah2::vw_trace::nowNs();
    ::blah2::vw_trace::recordWidebandDispatch(first,n,numChunks,true,tsValid,copyInNs,submitNs,waitNs,gpuCopyNs,gpuFftNs,tDispatch1-tDispatch0,tDispatch0,tDispatch1);
   }
   return d;
  }
  auto* raw=static_cast<std::complex<float>*>(upBuf->mapped);
  reportStep(wideband_gpu::WorkerStep::upload_begin,neededBlocks,blockBatch_);
  // Only initialize history + active capture bytes the shader can consume.
  if(deviceOutput_){
   copyInput(0,n);
  }else{
   const uint64_t tCp0=traceOn?::blah2::vw_trace::nowNs():0u;
   for(uint32_t c=0;c<plan_.config().channels;++c){auto* history=history_.data()+uint64_t(c)*overlap_;auto* destination=raw+uint64_t(c)*stride_;if(d.resetHistory)std::fill_n(destination,overlap_,std::complex<float>{});else std::copy_n(history,overlap_,destination);if(n)std::copy_n(input.channels[c],n,destination+overlap_);if(n>=overlap_)std::copy_n(input.channels[c]+n-overlap_,overlap_,history);else{if(d.resetHistory){std::fill_n(history,overlap_-n,std::complex<float>{});}else std::move(history+n,history+overlap_,history);if(n)std::copy_n(input.channels[c],n,history+overlap_-n);}upBuf->flush(uint64_t(c)*stride_*8,uint64_t(overlap_+n)*8);}
   if(traceOn)copyInNs+=::blah2::vw_trace::nowNs()-tCp0;
  }
  reportStep(wideband_gpu::WorkerStep::upload_done,
    uint64_t(packed?n:overlap_+n)*plan_.config().channels*(packed?4:8),
    (packed?!packedDevice_:rawAliased_)?1ULL:0ULL);
  if(neededBlocks||deviceHistory_){
   check(vkResetCommandBuffer(cmds_.command,0),"wideband command reset");
   VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(cmds_.command,&bi),"wideband recording");
   VkQueryPool qp0=cmds_.traceQueryPools[0];
   const bool recordTs=traceOn&&qp0!=VK_NULL_HANDLE;
   if(recordTs){
    vkCmdResetQueryPool(cmds_.command,qp0,0u,4u);
    vkCmdWriteTimestamp(cmds_.command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,qp0,0u);
   }
   stageBarrier(cmds_.command,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_SHADER_READ_BIT);
   bool didTransfer=false;
   for(uint32_t c=0;c<plan_.config().channels;++c){
    const uint64_t base=uint64_t(c)*stride_*8, prefix=uint64_t(overlap_)*8;
    if(deviceOutput_&&prefix){
     if(d.resetHistory)vkCmdFillBuffer(cmds_.command,raw_->handle,base,prefix,0);
     else{
      VkBufferCopy restore{uint64_t(c)*prefix,base,prefix};
      vkCmdCopyBuffer(cmds_.command,deviceHistory_->handle,raw_->handle,1,&restore);
     }
     didTransfer=true;
    }
    if(!packed&&!rawAliased_){
     const uint64_t off=deviceOutput_?prefix:0;
     VkBufferCopy copy{base+off,base+off,prefix+uint64_t(n)*8-off};
     vkCmdCopyBuffer(cmds_.command,upBuf->handle,raw_->handle,1,&copy);
     didTransfer=true;
    }
   }
   if(packed){recordPackedDecode(cmds_.command,0,n);didTransfer=true;}
   if(deviceHistory_){
    if(didTransfer)barrier(cmds_.command);
    const uint64_t prefix=uint64_t(overlap_)*8;
    for(uint32_t c=0;c<plan_.config().channels;++c){
     VkBufferCopy save{(uint64_t(c)*stride_+n)*8,uint64_t(c)*prefix,prefix};
     vkCmdCopyBuffer(cmds_.command,raw_->handle,deviceHistory_->handle,1,&save);
    }
    didTransfer=true;
   }
   if(recordTs){
    vkCmdWriteTimestamp(cmds_.command,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,qp0,1u);
    vkCmdWriteTimestamp(cmds_.command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,qp0,2u);
   }
   if(neededBlocks){
    if(packed&&!deviceHistory_)barrier(cmds_.command);
    uploadControls(cmds_.command);
    stageBarrier(cmds_.command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
    for(uint32_t firstBlock=0;firstBlock<neededBlocks;firstBlock+=blockBatch_)recordBatch(cmds_.command,d,first,n,firstBlock,std::min(blockBatch_,neededBlocks-firstBlock),remMode);
   }
   if(recordTs){
    vkCmdWriteTimestamp(cmds_.command,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,qp0,3u);
   }
   if(deviceOutput_)barrier(cmds_.command);
   else if(outputHost_&&d.outputElements){
    stageBarrier(cmds_.command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferCopy oc{0,0,uint64_t(d.outputElements)*8};vkCmdCopyBuffer(cmds_.command,output_->handle,outputHost_->handle,1,&oc);
    stageBarrier(cmds_.command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
   }else stageBarrier(cmds_.command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
   check(vkEndCommandBuffer(cmds_.command),"wideband recording");
   reportStep(wideband_gpu::WorkerStep::gpu_record_done,neededBlocks,uint64_t(fft_)|(uint64_t(useFf_?1u:0u)<<32));
   submit(cmds_.command,true,outputHost_?uint64_t(d.outputElements)*8:0ULL,output_?uint64_t(output_->bytes):0ULL,
     traceOn?&submitNs:nullptr,traceOn?&waitNs:nullptr);
   if(recordTs)tsValid=readTraceTimestamps(0u,gpuCopyNs,gpuFftNs);
   if(!deviceOutput_&&d.outputElements)(outputHost_?outputHost_:output_)->invalidate(0,uint64_t(d.outputElements)*8);
   reportStep(wideband_gpu::WorkerStep::readback_done,uint64_t(d.outputElements)*8,outputHost_?1ULL:0ULL);
  }
  if(traceOn){
   const uint64_t tDispatch1=::blah2::vw_trace::nowNs();
   ::blah2::vw_trace::recordWidebandDispatch(first,n,1u,false,tsValid,copyInNs,submitNs,waitNs,gpuCopyNs,gpuFftNs,tDispatch1-tDispatch0,tDispatch0,tDispatch1);
  }
  return d;
 }
};
}
}
