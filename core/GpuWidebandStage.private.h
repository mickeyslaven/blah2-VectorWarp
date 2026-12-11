#pragma once
// Shared FFT channelizer owner. Include after the matching Vulkan resources.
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
constexpr const char* packSource=R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Raw{vec2 raw[];};
layout(binding=1) readonly buffer Lanes{uvec4 words[];};
layout(binding=2) writeonly buffer Work{vec2 work[];};
layout(binding=3) readonly buffer Turns{vec2 turns[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;
const float tau=6.283185307179586476925286766559;
int reducePhaseIndex(int index,uint period){uint mask=period-1u;if((period&mask)==0u)return int(uint(index)&mask);int value=index%int(period);return value<0?value+int(period):value;}
void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;
 uint batch=i/p.fft,j=i-batch*p.fft,q=batch/p.blocks,slot=batch-q*p.blocks,lane=q/p.channels,channel=q-lane*p.channels;if(slot>=p.activeBlocks){work[i]=vec2(0);return;}uint block=p.firstBlock+slot;
 uvec4 b=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];int sampleIndex=int(block*p.hop+j)-int(p.overlap);
 if(sampleIndex<0&&uint(-sampleIndex)>b.z){work[i]=vec2(0);return;}if(sampleIndex>=int(p.inputSamples)){work[i]=vec2(0);return;}
 vec2 x=raw[channel*p.stride+uint(int(p.overlap)+sampleIndex)];
 vec2 turn,base;if(d.w!=0u){turn=turns[d.z+uint(reducePhaseIndex(sampleIndex,d.w))];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}else{uint phaseIndex=uint(sampleIndex+int(p.overlap));turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}
 work[i]=vec2(x.x*(base.x*turn.x-base.y*turn.y)-x.y*(base.x*turn.y+base.y*turn.x),x.x*(base.x*turn.y+base.y*turn.x)+x.y*(base.x*turn.x-base.y*turn.y));})glsl";
constexpr const char* productSource=R"glsl(#version 450
layout(local_size_x=128) in;layout(binding=0) buffer Work{vec2 work[];};layout(binding=1) readonly buffer Spectra{vec2 spectra[];};layout(binding=2) readonly buffer Lanes{uvec4 words[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;
void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;uint batch=i/p.fft,j=i-batch*p.fft,lane=(batch/p.blocks)/p.channels,spec=words[lane*4u+1u].w;vec2 a=work[i],b=spectra[spec*p.fft+j];work[i]=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);})glsl";
constexpr const char* sharedPackSource=R"glsl(#version 450
layout(local_size_x=128) in;layout(binding=0) readonly buffer Raw{vec2 raw[];};layout(binding=1) readonly buffer Lanes{uvec4 words[];};layout(binding=2) writeonly buffer Forward{vec2 forwardData[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;
void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;uint batch=i/p.fft,j=i-batch*p.fft,channel=batch/p.blocks,slot=batch-channel*p.blocks;if(slot>=p.activeBlocks){forwardData[i]=vec2(0);return;}uint block=p.firstBlock+slot;int sampleIndex=int(block*p.hop+j)-int(p.overlap);uint history=words[1].z;if(sampleIndex<0&&uint(-sampleIndex)>history){forwardData[i]=vec2(0);return;}if(sampleIndex>=int(p.inputSamples)){forwardData[i]=vec2(0);return;}forwardData[i]=raw[channel*p.stride+uint(int(p.overlap)+sampleIndex)];})glsl";
constexpr const char* sharedProductSource=R"glsl(#version 450
layout(local_size_x=128) in;layout(binding=0) readonly buffer Forward{vec2 forwardData[];};layout(binding=1) readonly buffer Spectra{vec2 spectra[];};layout(binding=2) readonly buffer Lanes{uvec4 words[];};layout(binding=3) writeonly buffer Work{vec2 work[];};layout(binding=4) readonly buffer Turns{vec2 turns[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;}p;const float tau=6.283185307179586476925286766559;
int reducePhaseIndex(int index,uint period){uint mask=period-1u;if((period&mask)==0u)return int(uint(index)&mask);int value=index%int(period);return value<0?value+int(period):value;}
void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;uint batch=i/p.fft,j=i-batch*p.fft,q=batch/p.blocks,slot=batch-q*p.blocks,lane=q/p.channels,channel=q-lane*p.channels;if(slot>=p.activeBlocks){work[i]=vec2(0);return;}uvec4 b0=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];uint source=j+c.z;if(source>=p.fft)source-=p.fft;vec2 a=forwardData[(channel*p.blocks+slot)*p.fft+source],b=spectra[b0.w*p.fft+j];uint block=p.firstBlock+slot;int relativeSample=int(block*p.hop)-int(p.overlap);vec2 turn,base;if(d.w!=0u){turn=turns[d.z+uint(reducePhaseIndex(relativeSample,d.w))];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}else{uint phaseIndex=block*p.hop;turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}vec2 rotated=vec2(a.x*(base.x*turn.x-base.y*turn.y)-a.y*(base.x*turn.y+base.y*turn.x),a.x*(base.x*turn.y+base.y*turn.x)+a.y*(base.x*turn.x-base.y*turn.y));work[i]=vec2(rotated.x*b.x-rotated.y*b.y,rotated.x*b.y+rotated.y*b.x);})glsl";
constexpr const char* foldedProductSource=R"glsl(#version 450
layout(local_size_x=128) in;layout(binding=0) readonly buffer Forward{vec2 forwardData[];};layout(binding=1) readonly buffer Spectra{vec2 spectra[];};layout(binding=2) readonly buffer Lanes{uvec4 words[];};layout(binding=3) writeonly buffer Work{vec2 work[];};layout(binding=4) readonly buffer Turns{vec2 turns[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;uint decimation;uint inverse;uint foldRoots;}p;
int reducePhaseIndex(int index,uint period){uint mask=period-1u;if((period&mask)==0u)return int(uint(index)&mask);int value=index%int(period);return value<0?value+int(period):value;}
uint foldPhaseAdvance(uint phase,uint step,uint fft){return phase>=fft-step?phase-(fft-step):phase+step;}
void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;uint batch=i/p.inverse,k=i-batch*p.inverse,q=batch/p.blocks,slot=batch-q*p.blocks,lane=q/p.channels,channel=q-lane*p.channels;if(slot>=p.activeBlocks){work[i]=vec2(0);return;}uvec4 a0=words[lane*4u],b0=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];uint phaseOffset=a0.z==0u?p.decimation:a0.z,phase=k*phaseOffset,step=(phaseOffset%p.decimation)*p.inverse;vec2 sum=vec2(0);uint fwdBase=(channel*p.blocks+slot)*p.fft,specBase=b0.w*p.fft;if(step==0u){for(uint r=0u;r<p.decimation;++r){uint j=k+r*p.inverse,source=j+c.z;if(source>=p.fft)source-=p.fft;vec2 a=forwardData[fwdBase+source],b=spectra[specBase+j];sum+=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);}vec2 foldTurn=turns[p.foldRoots+phase];sum=vec2(sum.x*foldTurn.x-sum.y*foldTurn.y,sum.x*foldTurn.y+sum.y*foldTurn.x);}else{for(uint r=0u;r<p.decimation;++r){uint j=k+r*p.inverse,source=j+c.z;if(source>=p.fft)source-=p.fft;vec2 a=forwardData[fwdBase+source],b=spectra[specBase+j],product=vec2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x),foldTurn=turns[p.foldRoots+phase];sum+=vec2(product.x*foldTurn.x-product.y*foldTurn.y,product.x*foldTurn.y+product.y*foldTurn.x);phase=foldPhaseAdvance(phase,step,p.fft);}}uint block=p.firstBlock+slot;int relativeSample=int(block*p.hop)-int(p.overlap);vec2 turn,base;if(d.w!=0u){turn=turns[d.z+uint(reducePhaseIndex(relativeSample,d.w))];base=vec2(uintBitsToFloat(d.x),uintBitsToFloat(d.y));}else{uint phaseIndex=block*p.hop;turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}vec2 rotation=vec2(base.x*turn.x-base.y*turn.y,base.x*turn.y+base.y*turn.x);work[i]=vec2(sum.x*rotation.x-sum.y*rotation.y,sum.x*rotation.y+sum.y*rotation.x);})glsl";
struct WidePush{uint32_t count,channels,lanes,fft,hop,overlap,blocks,stride,inputSamples,inputRate,firstBlock,activeBlocks,decimation,inverse,foldRoots;};
struct FfComplex{float rHi,rLo,iHi,iLo;};
inline FfComplex toFf(std::complex<double> z){
 const float rh=float(z.real()),ih=float(z.imag());
 return {rh,float(z.real()-double(rh)),ih,float(z.imag()-double(ih))};
}
struct FfFftPush{uint32_t count,n,halfN,m,q,twStride;int32_t dir;uint32_t pad;};
struct FfSharedPush{uint32_t batches,R,C,log2R,log2C,fftHalf,twStride;int32_t dir;};
struct FfNarrowPush{uint32_t count;};
inline std::string ffBitrevGlsl(){
 return R"glsl(
uint bitrevN(uint x, uint bits) {
 uint r = 0u;
 for (uint b = 0u; b < bits; ++b) { r = (r << 1u) | (x & 1u); x >>= 1u; }
 return r;
}
)glsl";
}
inline std::string ffSinglePassGlsl(bool narrowOut){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + ffBitrevGlsl() +
  "layout(binding=0) readonly buffer Src{vec4 src[];};\n" +
  (narrowOut ? "layout(binding=1) writeonly buffer Dst{vec2 dst[];};\n"
             : "layout(binding=1) writeonly buffer Dst{vec4 dst[];};\n") +
  R"glsl(layout(binding=2) readonly buffer Tw{vec4 tw[];};
layout(push_constant) uniform P{uint batches;uint R;uint C;uint log2R;uint log2C;uint fftHalf;uint twStride;int dir;}p;
shared vec4 sh[512];
void main(){
 uint lid=gl_LocalInvocationID.x;
 uint batch=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 if(batch>=p.batches)return;
 uint N=p.R, log2N=p.log2R, base=batch*N;
 for(uint i=lid;i<N;i+=128u){
  sh[bitrevN(i,log2N)]=src[base+i];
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
)glsl" + (narrowOut ? "  dst[base+i]=vec2(v.x+v.y,v.z+v.w);\n" : "  dst[base+i]=v;\n") + " }\n}\n";
}
inline std::string ffFourStep1Glsl(){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + ffBitrevGlsl() + R"glsl(
layout(binding=0) readonly buffer Src{vec4 src[];};
layout(binding=1) writeonly buffer Dst{vec4 dst[];};
layout(binding=2) readonly buffer Tw{vec4 tw[];};
layout(push_constant) uniform P{uint batches;uint R;uint C;uint log2R;uint log2C;uint fftHalf;uint twStride;int dir;}p;
shared vec4 sh[128][5];
void main(){
 uint lid=gl_LocalInvocationID.x;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint tilesPerBatch=p.C>>2u;
 uint batch=wg/tilesPerBatch;
 if(batch>=p.batches)return;
 uint c0=(wg-batch*tilesPerBatch)<<2u;
 uint N=p.R<<p.log2C, base=batch*N;
 uint totalElems=p.R<<2u;
 for(uint idx=lid;idx<totalElems;idx+=128u){
  uint r=idx>>2u, dc=idx&3u;
  sh[bitrevN(r,p.log2R)][dc]=src[base+(r<<p.log2C)+c0+dc];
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
  dst[base+(k1<<p.log2C)+c]=val;
 }
})glsl";
}
inline std::string ffFourStep2Glsl(bool narrowOut){
 return std::string("#version 450\nlayout(local_size_x=128) in;\n") + float_float::glsl + ffBitrevGlsl() +
  "layout(binding=0) readonly buffer Src{vec4 src[];};\n" +
  (narrowOut ? "layout(binding=1) writeonly buffer Dst{vec2 dst[];};\n"
             : "layout(binding=1) writeonly buffer Dst{vec4 dst[];};\n") +
  R"glsl(layout(binding=2) readonly buffer Tw{vec4 tw[];};
layout(push_constant) uniform P{uint batches;uint R;uint C;uint log2R;uint log2C;uint fftHalf;uint twStride;int dir;}p;
shared vec4 sh[128][5];
void main(){
 uint lid=gl_LocalInvocationID.x;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint tilesPerBatch=p.R>>2u;
 uint batch=wg/tilesPerBatch;
 if(batch>=p.batches)return;
 uint k1Base=(wg-batch*tilesPerBatch)<<2u;
 uint N=p.R<<p.log2C, base=batch*N;
 uint totalElems=p.C<<2u, cMask=p.C-1u;
 for(uint idx=lid;idx<totalElems;idx+=128u){
  uint dk=idx>>p.log2C, c=idx&cMask;
  sh[bitrevN(c,p.log2C)][dk]=src[base+((k1Base+dk)<<p.log2C)+c];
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
)glsl" + (narrowOut ? "  dst[base+(k2<<p.log2R)+k1Base+dk]=vec2(v.x+v.y,v.z+v.w);\n"
                     : "  dst[base+(k2<<p.log2R)+k1Base+dk]=v;\n") + " }\n}\n";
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
layout(binding=0) readonly buffer Forward{vec4 forwardData[];};
layout(binding=1) readonly buffer Spectra{vec4 spectra[];};
layout(binding=2) readonly buffer Lanes{uvec4 words[];};
layout(binding=3) writeonly buffer Work{vec4 work[];};
layout(binding=4) readonly buffer Turns{vec4 turns[];};
layout(binding=5) readonly buffer Bases{vec4 bases[];};
layout(push_constant) uniform P{uint count;uint channels;uint lanes;uint fft;uint hop;uint overlap;uint blocks;uint stride;uint inputSamples;uint inputRate;uint firstBlock;uint activeBlocks;uint decimation;uint inverse;uint foldRoots;}p;
int reducePhaseIndex(int index,uint period){uint mask=period-1u;if((period&mask)==0u)return int(uint(index)&mask);int value=index%int(period);return value<0?value+int(period):value;}
uint foldPhaseAdvance(uint phase,uint step,uint fft){return phase>=fft-step?phase-(fft-step):phase+step;}
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uint batch=i/p.inverse,k=i-batch*p.inverse,q=batch/p.blocks,slot=batch-q*p.blocks,lane=q/p.channels,channel=q-lane*p.channels;
 if(slot>=p.activeBlocks){work[i]=vec4(0.0);return;}
 uvec4 a0=words[lane*4u],b0=words[lane*4u+1u],c=words[lane*4u+2u],d=words[lane*4u+3u];
 uint phaseOffset=a0.z==0u?p.decimation:a0.z,phase=k*phaseOffset,step=(phaseOffset%p.decimation)*p.inverse;
 vec4 sum=vec4(0.0);
 uint fwdBase=(channel*p.blocks+slot)*p.fft,specBase=b0.w*p.fft;
 if(step==0u){
  for(uint r=0u;r<p.decimation;++r){
   uint j=k+r*p.inverse,source=j+c.z;if(source>=p.fft)source-=p.fft;
   sum=cff_madd(sum,forwardData[fwdBase+source],spectra[specBase+j]);
  }
  sum=cff_mul_sloppy(sum,turns[p.foldRoots+phase]);
 }else{
  for(uint r=0u;r<p.decimation;++r){
   uint j=k+r*p.inverse,source=j+c.z;if(source>=p.fft)source-=p.fft;
   vec4 prod=cff_mul_sloppy(forwardData[fwdBase+source],spectra[specBase+j]);
   sum=cff_madd(sum,prod,turns[p.foldRoots+phase]);
   phase=foldPhaseAdvance(phase,step,p.fft);
  }
 }
 uint block=p.firstBlock+slot;int relativeSample=int(block*p.hop)-int(p.overlap);
 vec4 turn,base;
 if(d.w!=0u){turn=turns[d.z+uint(reducePhaseIndex(relativeSample,d.w))];base=bases[lane];}
 else{uint phaseIndex=block*p.hop;turn=turns[d.z+(phaseIndex&4095u)];base=turns[c.w+(phaseIndex>>12u)];}
 vec4 outVal=cff_mul_sloppy(sum,cff_mul_sloppy(base,turn));
 work[i]=outVal;
})glsl";
}
constexpr const char* ffToWorkSource=R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Src{vec4 src[];};
layout(binding=1) writeonly buffer Work{vec2 work[];};
layout(push_constant) uniform P{uint count;}p;
void main(){uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;if(i>=p.count)return;vec4 v=src[i];work[i]=vec2(v.x+v.y,v.z+v.w);})glsl";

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
 std::vector<FfComplex> ffBasesHost_;std::vector<uint8_t> anchorScratch_;
 static void updateDevice(VkCommandBuffer cmd,VkBuffer dst,uint64_t off,const void* src,uint64_t bytes){
  const auto* p=static_cast<const uint8_t*>(src);
  for(uint64_t pos=0;pos<bytes;pos+=65536u)vkCmdUpdateBuffer(cmd,dst,off+pos,std::min<uint64_t>(65536u,bytes-pos),p+pos);
 }
 Buffer* rawUploadPtr()const{return rawAliased_?raw_.get():rawUpload_.get();}
 template<class P> static void dispatchWgs(VkCommandBuffer cmd,Kernel& k,const P& push,uint32_t wgs){
  if(!wgs)return;
  vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.pipeline);
  vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,k.layout,0,1,&k.set,0,nullptr);
  vkCmdPushConstants(cmd,k.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(P),&push);
  const uint32_t x=std::min(wgs,65535u);
  vkCmdDispatch(cmd,x,(wgs+x-1u)/x,1);
 }
 static uint32_t selectFfMode(uint32_t n,uint32_t maxShmem){
  if(maxShmem<10240u)return 0u;
  if(n>=16u&&n<=512u)return 1u;
  if(n>=1024u&&n<=16384u)return 2u;
  return 0u;
 }
 std::unique_ptr<NativePlan> forwardTransform_,transform_;
 std::vector<BatchPlan> tailPlans_;
 uint32_t lastCustomTail_=0;
 std::unique_ptr<Kernel> pack_,product_,gather_,ffFwdAB_,ffFwdBA_,ffWorkAB_,ffWorkBA_,ffToWork_;
 std::vector<std::unique_ptr<Kernel>> gatherRings_;
 std::vector<uint32_t> ringCapacities_,spectrumIndices_;
 struct CommandResources {
  Context& context;
  VkCommandBuffer command=VK_NULL_HANDLE;
  std::array<VkCommandBuffer,2> chunkCommands{VK_NULL_HANDLE,VK_NULL_HANDLE};
  std::array<VkFence,2> chunkFences{VK_NULL_HANDLE,VK_NULL_HANDLE};
  explicit CommandResources(Context& c):context(c){}
  CommandResources(const CommandResources&)=delete;
  CommandResources& operator=(const CommandResources&)=delete;
  ~CommandResources(){
   for(auto& f:chunkFences){if(context.device&&f)vkDestroyFence(context.device,f,nullptr);f=VK_NULL_HANDLE;}
   context.quarantine.retireCommandBuffers(context.device,context.pool,chunkCommands.data(),uint32_t(chunkCommands.size()));
   chunkCommands.fill(VK_NULL_HANDLE);
   context.quarantine.retireCommandBuffer(context.device,context.pool,command);
  }
 };
 std::vector<std::complex<float>> history_;std::vector<uint32_t> turnOffsets_,anchorOffsets_;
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
 void submit(VkCommandBuffer command,bool reportSteps=false,uint64_t detailA=0,uint64_t detailB=0){
  ensureContextNotTimedOut(context_,"wideband submit");
  VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};s.commandBufferCount=1;s.pCommandBuffers=&command;
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_submit_begin,detailA,detailB);
  check(vkQueueSubmit(context_.queue,1,&s,context_.fence),"wideband submit");
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_submit_done,detailA,detailB);
  const VkResult waited=waitFenceBounded(context_,context_.fence,"wideband wait");
  checkFenceWait(context_,context_.fence,waited,"wideband wait");
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_fence_done,detailA,uint64_t(waited));
  check(vkResetFences(context_.device,1,&context_.fence),"wideband fence reset");
  if(reportSteps)reportStep(wideband_gpu::WorkerStep::gpu_fence_reset_done,detailA,0);
 }
 BatchPlan createBatchPlan(uint32_t blockCount){
  BatchPlan bp;bp.blocks=blockCount;
  const uint32_t invBatches=uint32_t(uint64_t(plan_.config().lanes.size())*plan_.config().channels*blockCount);
  bp.inverse=std::make_unique<NativePlan>(context_,*work_,inverse_,invBatches);
  if(sharedForward_)bp.forward=std::make_unique<NativePlan>(context_,*forward_,fft_,plan_.config().channels*blockCount);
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
 void copyRawRange(const wideband_gpu::Backend::InputView& input,uint32_t startSample,uint32_t sampleCount){
  if(!sampleCount)return;
  const uint32_t chCount=plan_.config().channels;
  const uint64_t bytes=uint64_t(sampleCount)*8;
  Buffer* up=rawUploadPtr();
  auto* raw=static_cast<std::complex<float>*>(up->mapped);
  if(bytes*chCount>=(2u<<20)&&chCount>0){
   const size_t slicesPerCh=chCount==1?4u:(chCount<=2?2u:1u);
   const size_t tasks=size_t(chCount)*slicesPerCh;
   std::array<WidebandCopyPool::Slice,32> slices{};
   for(size_t t=0;t<tasks;++t){
    const uint32_t c=uint32_t(t/slicesPerCh);const size_t sl=t%slicesPerCh;
    const uint64_t offset=uint64_t(c)*stride_+overlap_+startSample;
    const size_t off=sl*(bytes/slicesPerCh),len=(sl+1==slicesPerCh)?(bytes-off):(bytes/slicesPerCh);
    slices[t]={reinterpret_cast<uint8_t*>(raw+offset)+off,
      reinterpret_cast<const uint8_t*>(input.channels[c]+startSample)+off,len};
   }
   copyPool_.run(slices.data(),tasks);
  }else{
   for(uint32_t c=0;c<chCount;++c){
    const uint64_t offset=uint64_t(c)*stride_+overlap_+startSample;
    std::memcpy(raw+offset,input.channels[c]+startSample,bytes);
   }
  }
  if(!(up->properties&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)){
   for(uint32_t c=0;c<chCount;++c)up->flush((uint64_t(c)*stride_+overlap_+startSample)*8,bytes);
  }
 }
 void recordBatch(VkCommandBuffer cmd,const wideband_gpu::Dispatch& d,uint64_t first,uint32_t n,uint32_t firstBlock,uint32_t activeBlocks){
  const uint32_t channels=plan_.config().channels,lanes=uint32_t(plan_.config().lanes.size());
  uint32_t effBlocks=activeBlocks;
  if(useFf_){
   const uint32_t fwdBatches=channels*effBlocks;
   const uint32_t effBatches=uint32_t(uint64_t(lanes)*channels*effBlocks);
   WidePush p{uint32_t(uint64_t(fft_)*fwdBatches),channels,lanes,fft_,hop_,overlap_,effBlocks,stride_,n,plan_.config().inputRateHz,firstBlock,activeBlocks,decimation_,inverse_,foldRoots_};
   pack_->appendWide(cmd,p,p.count);computeBarrier(cmd);
   const uint32_t fwdStages=log2Pow2(fft_),fwdHalf=fft_>>1u;
   if(ffFwdMode_==1u){
    const FfSharedPush fp{fwdBatches,fft_,1u,fwdStages,0u,fwdHalf,1u,-1};
    dispatchWgs(cmd,*ffFwdAB_,fp,fwdBatches);computeBarrier(cmd);
   }else if(ffFwdMode_==2u){
    const uint32_t log2R=(fwdStages+1u)>>1u,log2C=fwdStages>>1u,R=1u<<log2R,C=1u<<log2C;
    const FfSharedPush fp{fwdBatches,R,C,log2R,log2C,fwdHalf,1u,-1};
    dispatchWgs(cmd,*ffFwdAB_,fp,fwdBatches*(C>>2u));computeBarrier(cmd);
    dispatchWgs(cmd,*ffFwdBA_,fp,fwdBatches*(R>>2u));computeBarrier(cmd);
   }else{
    for(uint32_t s=0;s<fwdStages;++s){
     const uint32_t m=1u<<s,q=fwdHalf>>s;
     const FfFftPush fp{fwdBatches*fwdHalf,fft_,fwdHalf,m,q,1u,-1,0u};
     ((s&1u)==0u?ffFwdAB_:ffFwdBA_)->appendWide(cmd,fp,fp.count);computeBarrier(cmd);
    }
   }
   p.count=uint32_t(uint64_t(inverse_)*effBatches);
   product_->appendWide(cmd,p,p.count);computeBarrier(cmd);
   const uint32_t invStages=log2Pow2(inverse_),invHalf=inverse_>>1u;
   if(ffInvMode_==1u){
    const FfSharedPush fp{effBatches,inverse_,1u,invStages,0u,fwdHalf,decimation_,1};
    dispatchWgs(cmd,*ffWorkAB_,fp,effBatches);computeBarrier(cmd);
   }else if(ffInvMode_==2u){
    const uint32_t log2R=(invStages+1u)>>1u,log2C=invStages>>1u,R=1u<<log2R,C=1u<<log2C;
    const FfSharedPush fp{effBatches,R,C,log2R,log2C,fwdHalf,decimation_,1};
    dispatchWgs(cmd,*ffWorkAB_,fp,effBatches*(C>>2u));computeBarrier(cmd);
    dispatchWgs(cmd,*ffWorkBA_,fp,effBatches*(R>>2u));computeBarrier(cmd);
   }else{
    for(uint32_t s=0;s<invStages;++s){
     const uint32_t m=1u<<s,q=invHalf>>s;
     const FfFftPush fp{effBatches*invHalf,inverse_,invHalf,m,q,decimation_,1,0u};
     ((s&1u)==0u?ffWorkAB_:ffWorkBA_)->appendWide(cmd,fp,fp.count);computeBarrier(cmd);
    }
    const FfNarrowPush np{uint32_t(uint64_t(inverse_)*effBatches)};
    ffToWork_->appendWide(cmd,np,np.count);computeBarrier(cmd);
   }
  }else{
   NativePlan* fwdPlan=nullptr;NativePlan* invPlan=nullptr;
   effBlocks=selectBatchPlan(activeBlocks,fwdPlan,invPlan);
   const uint32_t effBatches=uint32_t(uint64_t(lanes)*channels*effBlocks);
   WidePush p{uint32_t(uint64_t(inverse_)*effBatches),channels,lanes,fft_,hop_,overlap_,effBlocks,stride_,n,plan_.config().inputRateHz,firstBlock,activeBlocks,decimation_,inverse_,foldRoots_};
   if(sharedForward_){
    p.count=uint32_t(uint64_t(fft_)*channels*effBlocks);
    pack_->appendWide(cmd,p,p.count);computeBarrier(cmd);
    fwdPlan->append(cmd,-1);computeBarrier(cmd);
    p.count=uint32_t(uint64_t(inverse_)*effBatches);
    product_->appendWide(cmd,p,p.count);
   }else{
    p.count=uint32_t(uint64_t(fft_)*effBatches);
    pack_->appendWide(cmd,p,p.count);computeBarrier(cmd);
    invPlan->append(cmd,-1);computeBarrier(cmd);
    product_->appendWide(cmd,p,p.count);
   }
   computeBarrier(cmd);invPlan->append(cmd,1);computeBarrier(cmd);
  }
  // Separate per-lane gather dispatches avoid full-output scans while preserving lane/channel layout.
  for(uint32_t lane=0;lane<d.lanes.size();++lane){
   const auto range=wideband_gpu::gatherRange(d.lanes[lane],firstBlock,activeBlocks,hop_);
   if(!range.outputSamples)continue;
   if(!gatherRings_.empty()){
    const uint32_t cap=ringCapacities_[lane];
    const uint32_t head=uint32_t(((first+d.lanes[lane].firstRemainder)/d.lanes[lane].decimation)%cap);
    const wideband_gpu::GatherRingPush gather{
     range.outputSamples*channels,channels,fft_,hop_,overlap_,effBlocks,
     firstBlock,activeBlocks,decimation_,inverse_,lane,range.firstOutput,cap,head};
    gatherRings_[lane]->appendWide(cmd,gather,gather.count);
   }else{
    const wideband_gpu::GatherPush gather{
     range.outputSamples*channels,channels,fft_,hop_,overlap_,effBlocks,
     firstBlock,activeBlocks,decimation_,inverse_,lane,range.firstOutput};
    gather_->appendWide(cmd,gather,gather.count);
   }
  }
  computeBarrier(cmd);
 }
public:
 VulkanWideband(std::shared_ptr<Instance> instance,Candidate candidate,wideband_gpu::Config config)
  :VulkanWideband(std::make_shared<Context>(std::move(instance),std::move(candidate),Context::Arithmetic::fp32),std::move(config),false){}
 VulkanWideband(std::shared_ptr<Context> context,wideband_gpu::Config config,bool deviceOutput,
   std::vector<std::pair<Buffer*,uint32_t>> directRings={},std::shared_ptr<Buffer> sharedRaw={})
  :contextOwner_(std::move(context)),context_(contextOwner_?*contextOwner_:throw std::invalid_argument("Missing wideband context")),deviceOutput_(deviceOutput),plan_(std::move(config)),cmds_(context_){
  uint32_t taps=0;for(const auto& lane:plan_.config().lanes)taps=std::max(taps,uint32_t(lane.taps.size()));const uint64_t bank=uint64_t(plan_.config().lanes.size())*plan_.config().channels;const uint64_t maxRange=context_.candidate.properties.limits.maxStorageBufferRange;const uint64_t target=std::min<uint64_t>(32ULL<<20,maxRange/2);decimation_=commonDecimation(plan_.config());const uint32_t foldedRequirement=decimation_>=2?decimation_:1;fft_=sharedSize(plan_.config(),taps,bank,target,foldedRequirement);sharedForward_=fft_!=0;if(!fft_)fft_=fftSize(taps,bank,target);overlap_=taps-1;hop_=fft_-overlap_;decimated_=sharedForward_&&decimation_>=2&&fft_%decimation_==0&&overlap_%decimation_==0;inverse_=decimated_?fft_/decimation_:fft_;blocks_=(plan_.config().maxInputSamples+hop_-1)/hop_;
  useFf_=sharedForward_&&decimated_&&isPow2(fft_)&&isPow2(inverse_)&&uint64_t(fft_)*plan_.config().channels*16<=maxRange&&uint64_t(inverse_)*bank*16<=maxRange;
  const uint64_t bytesPerBlock=useFf_?(32ULL*plan_.config().channels*fft_+40ULL*plan_.config().channels*uint64_t(inverse_)*plan_.config().lanes.size()):(sharedForward_?8ULL*plan_.config().channels*(fft_+uint64_t(inverse_)*plan_.config().lanes.size()):8ULL*fft_*bank);uint64_t maxBlockBatch=std::max<uint64_t>(1,target/bytesPerBlock);if(sharedForward_){const uint64_t fwdBytesPerBlock=(useFf_?16ULL:8ULL)*plan_.config().channels*fft_;if(fwdBytesPerBlock)maxBlockBatch=std::min(maxBlockBatch,std::max<uint64_t>(1,(8ULL<<20)/fwdBytesPerBlock));}blockBatch_=uint32_t(std::min<uint64_t>(blocks_,maxBlockBatch));batches_=uint32_t(bank*blockBatch_);stride_=overlap_+plan_.config().maxInputSamples;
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
  const VkMemoryPropertyFlags device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  // Short integer periods keep fast lookup; others use 4096-sample turns + exact anchors.
  std::vector<std::complex<double>> turnValuesDouble(1,{1.0,0.0});
  turnOffsets_.resize(plan_.config().lanes.size());
  anchorOffsets_.assign(plan_.config().lanes.size(),UINT32_MAX);
  constexpr uint32_t maxLaneTurns=65536,maxTotalTurns=1048576;
  const uint32_t anchors=1+(stride_-1)/4096;
  for(size_t lane=0;lane<plan_.config().lanes.size();++lane){
   const double center=plan_.config().lanes[lane].centerOffsetHz;
   uint32_t period=0;
   if(std::trunc(center)==center){const uint64_t magnitude=uint64_t(std::abs(center));
    period=uint32_t(plan_.config().inputRateHz/std::gcd<uint64_t>(plan_.config().inputRateHz,magnitude%plan_.config().inputRateHz));
    if(period>maxLaneTurns||turnValuesDouble.size()+period>maxTotalTurns)period=0;}
   const uint32_t count=period?period:4096;
   const uint64_t total=turnValuesDouble.size()+count+(period?0:anchors);
   if(total>UINT32_MAX||total*8>context_.candidate.properties.limits.maxStorageBufferRange)
    throw std::runtime_error("Wideband phase table exceeds device range");
   turnOffsets_[lane]=uint32_t(turnValuesDouble.size());
   for(uint32_t index=0;index<count;++index)
    turnValuesDouble.emplace_back(channelizer::mixerTurn(index,center,plan_.config().inputRateHz));
   if(!period){anchorOffsets_[lane]=uint32_t(turnValuesDouble.size());turnValuesDouble.resize(total);}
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
  if(sharedForward_)forward_=std::make_unique<Buffer>(context_,uint64_t(fft_)*plan_.config().channels*blockBatch_*elemBytes,device);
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
  work_=std::make_unique<Buffer>(context_,workCount*8,device);spectra_=std::make_unique<Buffer>(context_,uint64_t(fft_)*uniqueLanes.size()*elemBytes,device);dispatch_=std::make_unique<Buffer>(context_,plan_.config().lanes.size()*sizeof(wideband_gpu::LaneDispatch),device);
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
  std::vector<std::complex<double>> in(fft_),out(fft_);auto* a=reinterpret_cast<fftw_complex*>(in.data());auto* b=reinterpret_cast<fftw_complex*>(out.data());fftw_plan fp=fftw_plan_dft_1d(int(fft_),a,b,FFTW_FORWARD,FFTW_ESTIMATE);if(!fp)throw std::runtime_error("Wideband filter FFT plan failed");
  const double invFft=1.0/double(fft_);
  for(size_t u=0;u<uniqueLanes.size();++u){std::fill(in.begin(),in.end(),std::complex<double>{});const auto&t=plan_.config().lanes[uniqueLanes[u]].taps;for(size_t i=0;i<t.size();++i)in[i]=t[i];fftw_execute(fp);
   if(useFf_){auto* sp=static_cast<FfComplex*>(spectraUpload.mapped)+u*fft_;for(uint32_t i=0;i<fft_;++i)sp[i]=toFf(out[i]*invFft);}
   else{auto* sp=static_cast<std::complex<float>*>(spectraUpload.mapped)+u*fft_;for(uint32_t i=0;i<fft_;++i)sp[i]=std::complex<float>(out[i]*invFft);}
  }fftw_destroy_plan(fp);spectraUpload.flush(0,spectraUpload.bytes);VkCommandBufferBeginInfo uploadBegin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};uploadBegin.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;check(vkBeginCommandBuffer(cmds_.command,&uploadBegin),"wideband spectra upload recording");VkBufferCopy spectraCopy{0,0,spectra_->bytes},turnsCopy{0,0,turns_->bytes};vkCmdCopyBuffer(cmds_.command,spectraUpload.handle,spectra_->handle,1,&spectraCopy);vkCmdCopyBuffer(cmds_.command,turnsUpload.handle,turns_->handle,1,&turnsCopy);if(twiddlesUpload){VkBufferCopy twCopy{0,0,ffTwiddles_->bytes};vkCmdCopyBuffer(cmds_.command,twiddlesUpload->handle,ffTwiddles_->handle,1,&twCopy);}check(vkEndCommandBuffer(cmds_.command),"wideband spectra upload recording");submit(cmds_.command);
  if(useFf_){
   const auto packSrc=ffSharedPackGlsl();
   const auto prodSrc=ffFoldedProductGlsl();
   pack_=std::make_unique<Kernel>(context_,packSrc.c_str(),std::vector<Buffer*>{raw_.get(),dispatch_.get(),forward_.get()},sizeof(WidePush));
   Buffer* fwdOut=nullptr;
   if(ffFwdMode_==1u){
    const auto s1=ffSinglePassGlsl(false);
    ffFwdAB_=std::make_unique<Kernel>(context_,s1.c_str(),std::vector<Buffer*>{forward_.get(),ffForwardB_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
    fwdOut=ffForwardB_.get();
   }else if(ffFwdMode_==2u){
    const auto p1=ffFourStep1Glsl(),p2=ffFourStep2Glsl(false);
    ffFwdAB_=std::make_unique<Kernel>(context_,p1.c_str(),std::vector<Buffer*>{forward_.get(),ffForwardB_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
    ffFwdBA_=std::make_unique<Kernel>(context_,p2.c_str(),std::vector<Buffer*>{ffForwardB_.get(),forward_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
    fwdOut=forward_.get();
   }else{
    const auto fftSrc=ffStockhamGlsl();
    ffFwdAB_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{forward_.get(),ffForwardB_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
    ffFwdBA_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{ffForwardB_.get(),forward_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
    fwdOut=(log2Pow2(fft_)&1u)?ffForwardB_.get():forward_.get();
   }
   product_=std::make_unique<Kernel>(context_,prodSrc.c_str(),std::vector<Buffer*>{fwdOut,spectra_.get(),dispatch_.get(),ffWorkA_.get(),turns_.get(),ffBases_.get()},sizeof(WidePush));
   if(ffInvMode_==1u){
    const auto s1=ffSinglePassGlsl(true);
    ffWorkAB_=std::make_unique<Kernel>(context_,s1.c_str(),std::vector<Buffer*>{ffWorkA_.get(),work_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
   }else if(ffInvMode_==2u){
    const auto p1=ffFourStep1Glsl(),p2=ffFourStep2Glsl(true);
    ffWorkAB_=std::make_unique<Kernel>(context_,p1.c_str(),std::vector<Buffer*>{ffWorkA_.get(),ffWorkB_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
    ffWorkBA_=std::make_unique<Kernel>(context_,p2.c_str(),std::vector<Buffer*>{ffWorkB_.get(),work_.get(),ffTwiddles_.get()},sizeof(FfSharedPush));
   }else{
    const auto fftSrc=ffStockhamGlsl();
    ffWorkAB_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{ffWorkA_.get(),ffWorkB_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
    ffWorkBA_=std::make_unique<Kernel>(context_,fftSrc.c_str(),std::vector<Buffer*>{ffWorkB_.get(),ffWorkA_.get(),ffTwiddles_.get()},sizeof(FfFftPush));
    Buffer* invOut=(log2Pow2(inverse_)&1u)?ffWorkB_.get():ffWorkA_.get();
    ffToWork_=std::make_unique<Kernel>(context_,ffToWorkSource,std::vector<Buffer*>{invOut,work_.get()},sizeof(FfNarrowPush));
   }
  }else{
   transform_=std::make_unique<NativePlan>(context_,*work_,inverse_,batches_);if(sharedForward_){forwardTransform_=std::make_unique<NativePlan>(context_,*forward_,fft_,plan_.config().channels*blockBatch_);pack_=std::make_unique<Kernel>(context_,sharedPackSource,std::vector<Buffer*>{raw_.get(),dispatch_.get(),forward_.get()},sizeof(WidePush));product_=std::make_unique<Kernel>(context_,decimated_?foldedProductSource:sharedProductSource,std::vector<Buffer*>{forward_.get(),spectra_.get(),dispatch_.get(),work_.get(),turns_.get()},sizeof(WidePush));}else{pack_=std::make_unique<Kernel>(context_,packSource,std::vector<Buffer*>{raw_.get(),dispatch_.get(),work_.get(),turns_.get()},sizeof(WidePush));product_=std::make_unique<Kernel>(context_,productSource,std::vector<Buffer*>{work_.get(),spectra_.get(),dispatch_.get()},sizeof(WidePush));}
   if(blocks_>blockBatch_){const uint32_t tail=blocks_%blockBatch_;if(tail)tailPlans_.push_back(createBatchPlan(tail));}
  }
  if(useDirectRings){
   const auto ringSource=wideband_gpu::gatherRingShaderSource(decimated_);
   gatherRings_.reserve(directRings.size());ringCapacities_.reserve(directRings.size());
   for(const auto& target:directRings){
    if(!target.first||!target.second)throw std::invalid_argument("Wideband direct ring target invalid");
    target.first->requireDeviceLocal("wideband direct lane ring");
    gatherRings_.push_back(std::make_unique<Kernel>(context_,ringSource.c_str(),std::vector<Buffer*>{work_.get(),dispatch_.get(),target.first},sizeof(wideband_gpu::GatherRingPush)));
    ringCapacities_.push_back(target.second);
   }
  }else{
   const auto gatherSource=wideband_gpu::gatherShaderSource(decimated_);
   gather_=std::make_unique<Kernel>(context_,gatherSource.c_str(),std::vector<Buffer*>{work_.get(),dispatch_.get(),output_.get()},sizeof(wideband_gpu::GatherPush));
  }
  if(deviceOutput_){
   if(overlap_)deviceHistory_=std::make_unique<Buffer>(context_,uint64_t(overlap_)*plan_.config().channels*8,device);
   for(Buffer* buffer:{raw_.get(),forward_.get(),ffForwardB_.get(),work_.get(),ffWorkA_.get(),ffWorkB_.get(),spectra_.get(),ffTwiddles_.get(),
                      dispatch_.get(),turns_.get(),ffBases_.get(),output_.get(),deviceHistory_.get()})
    if(buffer)buffer->requireDeviceLocal("wideband FFT, gather or phase data");
  }else history_.assign(uint64_t(overlap_)*plan_.config().channels,{});
 }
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
 Buffer& deviceBuffer(const DeviceBlock& block)const{
  if(!deviceOutput_||block.producer!=this||block.generation!=generation_||block.epoch!=epoch_)
   throw std::invalid_argument("Expired wideband device block");
  return *output_;
 }
 const wideband_gpu::Config& config()const{return plan_.config();}
 Context& context()const{return context_;}
 void setProgressHook(wideband_gpu::ProgressHook hook,void* context)noexcept override{
  progressHook_=hook;progressContext_=context;
 }
 void wake()override{
  check(vkResetCommandBuffer(cmds_.command,0),"wideband wake command reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmds_.command,&bi),"wideband wake recording");
  // Zero-count dispatches return immediately on lane 0 with zero buffer writes
  // while binding every device storage buffer into the CS BO list so runtime-PM
  // resume revalidates VRAM residency ahead of the real CPI frame deadline.
  WidePush wp{};
  if(pack_)dispatchWgs(cmds_.command,*pack_,wp,1u);
  if(product_)dispatchWgs(cmds_.command,*product_,wp,1u);
  if(gather_){wideband_gpu::GatherPush gp{};dispatchWgs(cmds_.command,*gather_,gp,1u);}
  else if(!gatherRings_.empty()){wideband_gpu::GatherRingPush grp{};dispatchWgs(cmds_.command,*gatherRings_[0],grp,1u);}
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
 wideband_gpu::Dispatch dispatch(const wideband_gpu::Backend::InputView& input,uint64_t first){
  if(input.channels.size()!=plan_.config().channels)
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
  for(size_t lane=0;lane<laneWords.size();++lane){
   laneWords[lane].reserved=spectrumIndices_[lane];
   laneWords[lane].padding2=turnOffsets_[lane];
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
  auto uploadControls=[&](VkCommandBuffer cmd){
   updateDevice(cmd,dispatch_->handle,0,laneWords.data(),laneWords.size()*sizeof(laneWords[0]));
   if(useFf_)updateDevice(cmd,ffBases_->handle,0,ffBasesHost_.data(),ffBasesHost_.size()*sizeof(FfComplex));
   for(const auto& s:anchorSlices)updateDevice(cmd,turns_->handle,s.dst,anchorScratch_.data()+s.src,s.bytes);
  };
  if(!n){
   if(!deviceOutput_&&d.resetHistory)std::fill(history_.begin(),history_.end(),std::complex<float>{});
   return d;
  }
  const uint32_t totalBatches=neededBlocks?(neededBlocks+blockBatch_-1u)/blockBatch_:0u;
  Buffer* upBuf=rawUploadPtr();
  const bool useChunked=deviceOutput_&&totalBatches>=2u&&uint64_t(n)*8>=(4u<<20)&&
    (upBuf->properties&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)!=0;
  if(useChunked){
   const uint32_t numChunks=std::min<uint32_t>(totalBatches,16u);
   const uint32_t chCount=plan_.config().channels;
   const uint64_t prefix=uint64_t(overlap_)*8;
   std::array<bool,2> inFlight{false,false};
   const auto waitSlot=[&](uint32_t slot){
    if(!inFlight[slot])return;
    const VkResult waited=waitFenceBounded(context_,cmds_.chunkFences[slot],"wideband chunk wait");
    if(waited==VK_TIMEOUT){
     inFlight[slot]=false;
     checkFenceWait(context_,cmds_.chunkFences[slot],waited,"wideband chunk wait");
    }
    check(waited,"wideband chunk wait");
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
     copyRawRange(input,sampleStart,sampleEnd-sampleStart);
     const uint32_t slot=chunk&1u;
     waitSlot(slot);
     ensureContextNotTimedOut(context_,"wideband chunk submit");
     VkCommandBuffer cmd=cmds_.chunkCommands[slot];
     check(vkResetCommandBuffer(cmd,0),"wideband chunk command reset");
     VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
     check(vkBeginCommandBuffer(cmd,&bi),"wideband chunk recording");
     stageBarrier(cmd,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_SHADER_READ_BIT);
     if(chunk==0){
      uploadControls(cmd);
      if(prefix)for(uint32_t c=0;c<chCount;++c){
       const uint64_t base=uint64_t(c)*stride_*8;
       if(d.resetHistory)vkCmdFillBuffer(cmd,raw_->handle,base,prefix,0);
       else{VkBufferCopy restore{uint64_t(c)*prefix,base,prefix};vkCmdCopyBuffer(cmd,deviceHistory_->handle,raw_->handle,1,&restore);}
      }
     }
     if(!rawAliased_&&sampleEnd>sampleStart){
      const uint64_t copyBytes=uint64_t(sampleEnd-sampleStart)*8;
      for(uint32_t c=0;c<chCount;++c){
       const uint64_t off=(uint64_t(c)*stride_+overlap_+sampleStart)*8;
       VkBufferCopy copy{off,off,copyBytes};
       vkCmdCopyBuffer(cmd,upBuf->handle,raw_->handle,1,&copy);
      }
     }
     if(!rawAliased_||chunk==0)barrier(cmd);
     if(chunk+1u==numChunks&&deviceHistory_){
      for(uint32_t c=0;c<chCount;++c){
       VkBufferCopy save{(uint64_t(c)*stride_+n)*8,uint64_t(c)*prefix,prefix};
       vkCmdCopyBuffer(cmd,raw_->handle,deviceHistory_->handle,1,&save);
      }
     }
     for(uint32_t b=batchStart;b<batchEnd;++b){
      const uint32_t firstBlock=b*blockBatch_;
      const uint32_t activeBlocks=std::min(blockBatch_,neededBlocks-firstBlock);
      recordBatch(cmd,d,first,n,firstBlock,activeBlocks);
     }
     check(vkEndCommandBuffer(cmd),"wideband chunk recording");
     VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};s.commandBufferCount=1;s.pCommandBuffers=&cmd;
     check(vkQueueSubmit(context_.queue,1,&s,cmds_.chunkFences[slot]),"wideband chunk submit");
     inFlight[slot]=true;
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
   return d;
  }
  auto* raw=static_cast<std::complex<float>*>(upBuf->mapped);
  reportStep(wideband_gpu::WorkerStep::upload_begin,neededBlocks,blockBatch_);
  // Only initialize history + active capture bytes the shader can consume.
  if(deviceOutput_){
   copyRawRange(input,0,n);
  }else for(uint32_t c=0;c<plan_.config().channels;++c){auto* history=history_.data()+uint64_t(c)*overlap_;auto* destination=raw+uint64_t(c)*stride_;if(d.resetHistory)std::fill_n(destination,overlap_,std::complex<float>{});else std::copy_n(history,overlap_,destination);if(n)std::copy_n(input.channels[c],n,destination+overlap_);if(n>=overlap_)std::copy_n(input.channels[c]+n-overlap_,overlap_,history);else{if(d.resetHistory){std::fill_n(history,overlap_-n,std::complex<float>{});}else std::move(history+n,history+overlap_,history);if(n)std::copy_n(input.channels[c],n,history+overlap_-n);}upBuf->flush(uint64_t(c)*stride_*8,uint64_t(overlap_+n)*8);}
  reportStep(wideband_gpu::WorkerStep::upload_done,uint64_t(overlap_+n)*plan_.config().channels*8,rawAliased_?1ULL:0ULL);
  if(neededBlocks||deviceHistory_){
   check(vkResetCommandBuffer(cmds_.command,0),"wideband command reset");
   VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   check(vkBeginCommandBuffer(cmds_.command,&bi),"wideband recording");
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
    if(!rawAliased_){
     const uint64_t off=deviceOutput_?prefix:0;
     VkBufferCopy copy{base+off,base+off,prefix+uint64_t(n)*8-off};
     vkCmdCopyBuffer(cmds_.command,upBuf->handle,raw_->handle,1,&copy);
     didTransfer=true;
    }
   }
   if(deviceHistory_){
    if(didTransfer)barrier(cmds_.command);
    const uint64_t prefix=uint64_t(overlap_)*8;
    for(uint32_t c=0;c<plan_.config().channels;++c){
     VkBufferCopy save{(uint64_t(c)*stride_+n)*8,uint64_t(c)*prefix,prefix};
     vkCmdCopyBuffer(cmds_.command,raw_->handle,deviceHistory_->handle,1,&save);
    }
    didTransfer=true;
   }
   if(neededBlocks){
    uploadControls(cmds_.command);
    stageBarrier(cmds_.command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
    for(uint32_t firstBlock=0;firstBlock<neededBlocks;firstBlock+=blockBatch_)recordBatch(cmds_.command,d,first,n,firstBlock,std::min(blockBatch_,neededBlocks-firstBlock));
   }
   if(deviceOutput_)barrier(cmds_.command);
   else if(outputHost_&&d.outputElements){
    stageBarrier(cmds_.command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferCopy oc{0,0,uint64_t(d.outputElements)*8};vkCmdCopyBuffer(cmds_.command,output_->handle,outputHost_->handle,1,&oc);
    stageBarrier(cmds_.command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
   }else stageBarrier(cmds_.command,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
   check(vkEndCommandBuffer(cmds_.command),"wideband recording");
   reportStep(wideband_gpu::WorkerStep::gpu_record_done,neededBlocks,uint64_t(fft_)|(uint64_t(useFf_?1u:0u)<<32));
   submit(cmds_.command,true,outputHost_?uint64_t(d.outputElements)*8:0ULL,output_?uint64_t(output_->bytes):0ULL);
   if(!deviceOutput_&&d.outputElements)(outputHost_?outputHost_:output_)->invalidate(0,uint64_t(d.outputElements)*8);
   reportStep(wideband_gpu::WorkerStep::readback_done,uint64_t(d.outputElements)*8,outputHost_?1ULL:0ULL);
  }
  return d;
 }
};
}
}
