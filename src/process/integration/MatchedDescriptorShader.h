#pragma once
#include <string>
#include "../../../core/FloatFloatShader.h"
namespace blah2::integration::matched_cfar {
inline const std::string descriptorShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=64) in;
struct Peak {uvec2 ratio; uint cell,valid;};
struct Family {uvec4 shape,coeff,address; uvec4 bands[3]; uvec4 identity,lineage;};
struct Profile {uvec4 span,spatial;};
struct Reference { Profile p; int shift; uint beamStride,pad0,pad1;};
layout(std430,binding=0) readonly buffer Sorted {Peak selected[];};
layout(std430,binding=1) readonly buffer RankStatus {uint total,error,resolvedCount;};
layout(std430,binding=2) readonly buffer Maximum {uint words[];};
layout(std430,binding=3) readonly buffer Guides {uint meta[];};
layout(std430,binding=4) readonly buffer NativeRows {uvec4 rows[];};
layout(std430,binding=5) readonly buffer SourceGeometry {Reference templates[];};
layout(std430,binding=6) buffer Constants {uvec4 pool[];};
layout(std430,binding=7) writeonly buffer Families {Family families[];};
layout(std430,binding=8) writeonly buffer Profiles {Profile profiles[];};
layout(std430,binding=9) buffer BatchStatus {uint count,problem,phases,reserved;};
layout(std430,binding=10) readonly buffer RankStamp {uint rankFrame[];};
layout(std430,binding=11) readonly buffer Frame {uint expected[];};
layout(std430,binding=12) readonly buffer MaxStamp {uint maxFrame[];};
layout(std430,binding=13) readonly buffer Noise {uvec2 nativeNoise[];};
layout(push_constant) uniform Plan {
 uint ny,nx,depth,trials,dx,df,beams,bank,guard,training,residuals,root,alphas,axes,firstId,samples;
 uint start,slots,keep,maxBase,wordStride,pathBase,pathCount,beamBase,extraAxes,noiseIndex;
} p;
)glsl") + float_float::glsl + R"glsl(
shared uint used[512], offset[512], chunkSum[64];
shared uint sCell[512], sPack[512];
shared uint fault;
void main() {
 uint i=gl_LocalInvocationIndex; if(i==0u) fault=error; barrier();
 if(i<14u && (rankFrame[i]!=expected[i] || maxFrame[i]!=expected[i])) atomicOr(fault,1u);
 if(i==0u && !f64_bits_finite(nativeNoise[p.noiseIndex])) atomicOr(fault,1u);
 if(i==0u && (rankFrame[14]|rankFrame[15]|maxFrame[14]|maxFrame[15])!=0u) atomicOr(fault,1u);
 uint limit=min(p.keep,resolvedCount);
 for(uint s=i;s<p.slots;s+=64u) {
   uint at=p.start+s, cell=0u, beam=0u; int dx=0, df=0;
   bool eligible=at<limit;
   if(eligible) {
     Peak peak=selected[at]; cell=peak.cell;
     if(peak.valid!=1u || cell>=p.ny*p.nx) {atomicOr(fault,1u); eligible=false;}
   }
   if(eligible) {
     uint m=p.maxBase+cell*p.wordStride;
     if(p.wordStride==4u) {
       uint pk=words[m+2u];
       if(words[m+3u]!=1u || (pk&0x80000000u)!=0u) atomicOr(fault,1u);
       dx=int(pk<<24u)>>24; df=int(pk<<16u)>>24;
     } else if(p.wordStride==14u) {
       if(words[m+12u]!=1u || words[m+13u]!=0u) atomicOr(fault,1u);
       dx=int(words[m+10u]); df=int(words[m+11u]);
     } else {
       uint path=words[m+6u];
       if(path>=p.pathCount || (words[m+7u]&0x80000000u)!=0u) {atomicOr(fault,1u); eligible=false;}
       else {uint b=p.pathBase+54u*path; dx=int(meta[b+2u]); df=int(meta[b+3u]);}
     }
     beam=p.beams!=0u?meta[p.beamBase+cell]:0u;
     if(p.beams!=0u && beam==0u) eligible=false;
     if(beam>p.beams || dx < -int(p.dx) || dx>int(p.dx) || df < -int(p.df) || df>int(p.df)) {
       atomicOr(fault,1u); eligible=false;
     }
   }
   used[s]=eligible?1u:0u;
   sCell[s]=cell;
   sPack[s]=(uint(dx)&0xffu)|((uint(df)&0xffu)<<8u)|(beam<<16u);
 }
 barrier();
 uint vals[8];
 uint localSum=0u;
 uint baseIdx=i*8u;
 for(uint j=0u;j<8u;++j) {
   uint idx=baseIdx+j;
   uint v=idx<p.slots?used[idx]:0u;
   vals[j]=v; localSum+=v;
 }
 chunkSum[i]=localSum;
 barrier();
 for(uint stride=1u;stride<64u;stride<<=1u) {
   uint add=i>=stride?chunkSum[i-stride]:0u;
   barrier();
   chunkSum[i]+=add;
   barrier();
 }
 uint prefix=i>0u?chunkSum[i-1u]:0u;
 for(uint j=0u;j<8u;++j) {
   uint idx=baseIdx+j;
   if(idx<p.slots) { offset[idx]=prefix; prefix+=vals[j]; }
 }
 if(i==63u) {
   uint totalCount=chunkSum[63];
   count=totalCount; phases=totalCount*p.trials; problem=fault; reserved=0u;
 }
 barrier();
 if(fault!=0u) return;
 uint radius=p.guard+p.training;
 uint pathCount=(2u*p.dx+1u)*(2u*p.df+1u);
 for(uint s=i;s<p.slots;s+=64u) {
   if(used[s]==0u) continue;
   uint cell=sCell[s];
   uint pk=sPack[s];
   int dx=int(pk<<24u)>>24;
   int df=int(pk<<16u)>>24;
   uint beam=pk>>16u;
   uint k=offset[s],r=cell/p.nx,c=cell%p.nx;
   uint col0=c>radius?c-radius:0u,col1=min(p.nx,c+radius+1u);
   uint motion=(uint(df+int(p.df))*(2u*p.dx+1u))+uint(dx+int(p.dx));
   uint family=p.firstId+((beam>0u?beam-1u:0u)*pathCount+motion)*p.trials;
   Family f; f.shape=uvec4(p.depth,p.trials,col1-col0,c-col0); f.coeff=uvec4(p.guard,p.residuals,p.root,p.alphas);
   f.address=uvec4(k*(min(p.nx,2u*radius+1u)+2u)*p.trials,k*p.trials,p.training,p.extraAxes+2u*k);
   vec2 endpointX=ff_from_f64_bits(pool[p.axes].xy);
   uvec2 dopplerBits=pool[p.axes+1u+r].xy;
   vec2 dopplerFF=ff_from_f64_bits(dopplerBits);
   pool[f.address.w]=uvec4(f64_bits_from_ff(ff_add(endpointX,ff_from_u32(c))),dopplerBits);
   uvec2 stepBits=(r+1u<p.ny)?f64_bits_from_ff(ff_sub(ff_from_f64_bits(pool[p.axes+2u+r].xy),dopplerFF)):uvec2(0u);
   pool[f.address.w+1u]=uvec4(stepBits,nativeNoise[p.noiseIndex]);
   for(uint b=0u;b<3u;++b) {
     f.bands[b]=uvec4(0u);
     if((b==1u && r==0u)||(b==2u && r+1u==p.ny)) continue;
     uint sourceRow=b==1u?r-1u:b==2u?r+1u:r;
     uvec4 row=rows[motion*p.ny+sourceRow];
     uint lo=b!=0u?c:col0,hi=b!=0u?c+1u:col1;
     uint first=max(lo,row.x),end=min(hi,row.y); if(first>=end) continue;
     uint base=(k*3u+b)*p.depth; f.bands[b]=uvec4(first-lo,end-lo,base,0u);
     for(uint age=0u;age<p.depth;++age) {
       Reference t=templates[row.z+age]; Profile a=t.p;
       if(t.pad0!=0u){int sb=0;if(f64_bits_llround(pool[t.pad0-1u].xy,sb))a.span.x+=uint(sb);}
       a.span.x+=uint(int(first)+t.shift);
       if(a.spatial.x!=0xffffffffu && beam>0u) a.spatial.x+=(beam-1u)*t.beamStride;
       profiles[base+age]=a;
     }
   }
   f.identity=uvec4(cell,family,0u,p.bank);
   f.lineage=uvec4((5u+p.bank)|(p.depth<<8u)|((uint(dx)&255u)<<16u)|((uint(df)&255u)<<24u),beam,0u,0u);
   families[k]=f;
 }
}
)glsl";
inline const char* const descriptorShader = descriptorShaderStr.c_str();
} // namespace blah2::integration::matched_cfar
