#pragma once
// Geometry/weights and FIR arithmetic come from the same matched plan used by
// fixed-family CFAR. Only the nearest power trajectory is searched here.
namespace resident_native_guided {
inline std::string shader(){
 return std::string(R"glsl(#version 450
layout(local_size_x=128) in;
struct Profile {uvec4 span,spatial;};
struct Reference {Profile p;int shift;uint beamStride;uvec2 reserved;};
layout(binding=0) readonly buffer Post {uint m[];};
layout(binding=1) readonly buffer Scratch {uint s[];};
layout(binding=2) readonly buffer Banks {uvec2 banks[];};
layout(binding=3) readonly buffer Power {uint powerWords[];};
layout(binding=4) readonly buffer Angles {uint angles[];};
layout(binding=5) readonly buffer Fused {uvec4 fused[];};
layout(binding=6) readonly buffer Rows {uvec4 geometry[];};
layout(binding=7) readonly buffer Profiles {Reference profiles[];};
layout(binding=8) readonly buffer Constants {uvec4 pool[];};
layout(binding=9) readonly buffer Raw {uint rawWords[];};
layout(binding=10) buffer Op1 {uint meta[];};
layout(binding=11) buffer Samples {uint sampleWords[];};
layout(binding=12) buffer Beams {uint beams[];};
layout(binding=13) buffer Status {uint problem;uint eligible;};
layout(binding=14) readonly buffer Constants32 {vec2 pool32[];};
layout(push_constant) uniform P{uint count,stage,first,ny,nx,allRows,bank,depth,dx,df,beamCount,fp32,paths,guide,powerFp32,ageBegin,ageEnd,slotsPerRow,flags;}op;
)glsl") + float_float::glsl + float_float::logGlsl + integration::matched_cfar::profileShader + track_before_detect::pathRankingShaderSource + R"glsl(
const uint omitted=65536u,reselect=131072u;
uint nMotion(){return (2u*op.dx+1u)*(2u*op.df+1u);}
uint indexOf(){return gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;}
int signedLow(uint word){return int(word<<24u)>>24;}
uint motionWord(uint path){int dx=int(path%(2u*op.dx+1u))-int(op.dx),df=int(path/(2u*op.dx+1u))-int(op.df);
 return (uint(dx)&255u)|((uint(df)&255u)<<8u);}
uint motionIndex(uint word){int dx=signedLow(word),df=signedLow(word>>8u);
 return uint(df+int(op.df))*(2u*op.dx+1u)+uint(dx+int(op.dx));}
bool supported(uint path,uint row,uint col){
 uvec4 g=geometry[path*op.allRows+row];return col>=g.x&&col<g.y;
}
void selectPrimary(uint i){
 uint cell=op.first*op.nx+i,row=cell/op.nx,col=cell%op.nx;
 uint at=op.guide+i;meta[at]=omitted;
 if((eligible&(1u<<op.bank))==0u)return;
 beams[cell]=0u;
 if(m[0]!=0u||m[32]!=op.allRows||m[33]!=op.nx||m[74]<op.depth||m[79]<op.depth||
    m[75]!=op.beamCount||(op.powerFp32!=0u?uint(powerWords.length()):uint(powerWords.length())/2u)/m[34]<m[74]||
    (m[77]!=0xffffffffu&&uint(angles.length())/m[34]<m[74])){atomicOr(problem,1u);return;}
 uvec2 zBits=banks[(op.bank+1u)*m[34]+cell], codeBits=fused[cell].zw;
 vec2 z=ff_from_f64_bits(zBits), code=ff_from_f64_bits(codeBits);
 if(!ff_finite(code)||code.x<0.0||ff_ge(code,ff_from_u32(op.beamCount))||!ff_eq(ff_floor(code),code)){atomicOr(problem,1u);return;}
 beams[cell]=uint(code.x)+1u;if(z.x<0.0)return;
 if(!ff_finite(z)){atomicOr(problem,1u);return;}
 uint word=s[m[58]+(op.bank+1u)*m[34]+cell],path=motionIndex(word);
 if((word&0xffff0000u)!=0u||abs(signedLow(word))>int(m[76])||abs(signedLow(word>>8u))>int(m[93])){atomicOr(problem,1u);return;}
 bool inBounds=abs(signedLow(word))<=int(op.dx)&&abs(signedLow(word>>8u))<=int(op.df);
 meta[at]=inBounds&&supported(path,row,col)?word:reselect;
}
float auditPath(uint cell,uint path){
 uint row=cell/op.nx,col=cell%op.nx,code=motionWord(path);
 int dx=signedLow(code),df=signedLow(code>>8u);
 if(abs(dx)>int(m[76])||abs(df)>int(m[93]))return -1.0;
 uint ring=m[74],newest=(m[79]-1u)%ring,beam=beams[cell];
 float sum=0.0;
 for(uint age=0u;age<op.depth;++age){
  int r=int(row)-df*int(age);if(r<0||r>=int(op.allRows))return -1.0;
  uint width=2u*m[93]+1u;
  int drift=m[35]==0u?0:int(m[m[35]+(row*width+uint(df+int(m[93])))*ring+age]);
  int c=int(col)-dx*int(age)-drift;if(c<0||c>=int(op.nx))return -1.0;
  uint at=((newest+ring-age)%ring)*m[34]+uint(r)*op.nx+uint(c);
  float value=op.powerFp32!=0u?uintBitsToFloat(powerWords[at]):f32_from_f64_bits(uvec2(powerWords[2u*at],powerWords[2u*at+1u]));
  if(isnan(value)||isinf(value)||value<0.0)return -1.0;
  if(m[77]!=0xffffffffu){uint other=angles[at];if(other>m[75])return -1.0;
   uint d=beam>other?beam-other:other-beam;if(other!=0u&&min(d,m[75]-d)>m[77])return -1.0;}
  sum+=value;
 }
 return isinf(sum)||isnan(sum)?-1.0:sum/float(op.depth);
}
shared float scores[128];shared uint choice[128];
void fallback(uint i){
 if(meta[op.guide+i]!=reselect)return;
 uint cell=op.first*op.nx+i,row=cell/op.nx,col=cell%op.nx,lane=gl_LocalInvocationID.x;
 float best=-1.0;uint bestPath=0xffffffffu;
 for(uint path=lane;path<nMotion();path+=128u)if(supported(path,row,col)){
  float score=auditPath(cell,path);if(score>best){best=score;bestPath=path;}
 }
 scores[lane]=best;choice[lane]=bestPath;barrier();
 for(uint width=64u;width>0u;width>>=1u){if(lane<width){
  float a=scores[lane+width],b=scores[lane];
  if(a>b||(a==b&&a>=0.0&&choice[lane+width]<choice[lane])){
   scores[lane]=a;choice[lane]=choice[lane+width];}}
  barrier();}
 if(lane==0u)meta[op.guide+i]=choice[0]==0xffffffffu?omitted:motionWord(choice[0]);
}
void storeSampleFF(uint dst,vec4 v){
 uvec2 rx=f64_bits_from_ff(v.xy),ry=f64_bits_from_ff(v.zw);
 sampleWords[4u*dst]=rx.x;sampleWords[4u*dst+1u]=rx.y;sampleWords[4u*dst+2u]=ry.x;sampleWords[4u*dst+3u]=ry.y;
}
void storeSample32(uint dst,vec2 v){
 sampleWords[2u*dst]=floatBitsToUint(v.x);sampleWords[2u*dst+1u]=floatBitsToUint(v.y);
}
void project(uint i){
 if((eligible&(1u<<op.bank))==0u)return;
 if(op.beamCount==0u){
  uint c=i%op.nx,rem=i/op.nx;
  uint age=rem%op.depth; rem/=op.depth;
  uint nm=nMotion(),path=rem%nm,localRow=rem/nm;
  uint row=op.first+localRow;
  uvec4 g=geometry[path*op.allRows+row];
  uint dst=((localRow*nm+path)*op.depth+age)*op.nx+c;
  if(c<g.x||c>=g.y){if(op.fp32==2u)storeSample32(dst,vec2(0.0));else storeSampleFF(dst,vec4(0.0));return;}
  Reference t=profiles[g.z+age];Profile pr=t.p;
  if(t.reserved.x!=0u){int sb=0;if(f64_bits_llround(pool[t.reserved.x-1u].xy,sb))pr.span.x+=uint(sb);}
  if(pr.spatial.x!=0xffffffffu||pr.spatial.w!=1u){atomicOr(problem,1u);return;}
  if(op.fp32==2u){
   vec2 v32=matchedRangeSpatial32(pr,uint(int(c)+t.shift));
   if(any(isnan(v32))||any(isinf(v32)))atomicOr(problem,1u);
   storeSample32(dst,v32);return;
  }
  vec4 v=matchedRangeSpatialFF(pr,uint(int(c)+t.shift));
  if(!cff_finite(v))atomicOr(problem,1u);
  storeSampleFF(dst,v);return;
 }
 uint col=i%op.nx,rem=i/op.nx;
 uint age=rem%op.depth,localRow=rem/op.depth;
 uint localCell=localRow*op.nx+col,cell=(op.first+localRow)*op.nx+col;
 uint word=meta[op.guide+localCell],dst=(localRow*op.depth+age)*op.nx+col;
 if(word==omitted){if(op.fp32==2u)storeSample32(dst,vec2(0.0));else storeSampleFF(dst,vec4(0.0));return;}
 uvec4 row=geometry[motionIndex(word)*op.allRows+cell/op.nx];
 Reference t=profiles[row.z+age];Profile prof=t.p;uint beam=beams[cell];
 if(t.reserved.x!=0u){int sb=0;if(f64_bits_llround(pool[t.reserved.x-1u].xy,sb))prof.span.x+=uint(sb);}
 if(prof.spatial.x==0xffffffffu||beam==0u||beam>op.beamCount){atomicOr(problem,1u);return;}
 prof.spatial.x+=(beam-1u)*t.beamStride;
 if(op.fp32==2u){
  vec2 v32=prod32(matchedRangeSpatial32(prof,uint(int(col)+t.shift)),pool32[prof.spatial.y]);
  if(any(isnan(v32))||any(isinf(v32)))atomicOr(problem,1u);
  storeSample32(dst,v32);return;
 }
 vec4 v=cff_mul(matchedRangeSpatialFF(prof,uint(int(col)+t.shift)),poolFF(prof.spatial.y));
 if(!cff_finite(v))atomicOr(problem,1u);storeSampleFF(dst,v);
}
void pathMetadata(uint i){
 uint motions=nMotion(),row=i/motions,path=i%motions,b=op.paths+i*54u;
 uvec4 g=geometry[path*op.allRows+op.first+row];uint word=motionWord(path);
 if((eligible&(1u<<op.bank))==0u)g.xy=uvec2(0u);
 if(path==0u){meta[556u+row]=i;if(row+1u==op.ny)meta[557u+row]=i+motions;}
 meta[b]=g.x;meta[b+1u]=g.y;meta[b+2u]=uint(signedLow(word));meta[b+3u]=uint(signedLow(word>>8u));
 uvec2 gain=g.x<g.y?pool[g.w].xy:uvec2(0u);
 meta[b+4u]=gain.x;meta[b+5u]=gain.y;
 for(uint age=0u;age<op.depth;++age){meta[b+6u+age]=0u;meta[b+14u+age]=((op.beamCount==0u?row*motions+path:row)*op.depth+age)*op.nx;
  uint z=b+22u+4u*age;
  if(op.fp32==2u){
   vec2 rot=vec2(1.0,0.0);
   if(op.beamCount==0u&&g.x<g.y)rot=pool32[profiles[g.z+age].p.spatial.y];
   meta[z]=floatBitsToUint(rot.x);meta[z+1u]=floatBitsToUint(rot.y);meta[z+2u]=0u;meta[z+3u]=0u;
  }else{
   uvec4 rot=uvec4(0u,0x3ff00000u,0u,0u);
   if(op.beamCount==0u&&g.x<g.y)rot=pool[profiles[g.z+age].p.spatial.y];
   meta[z]=rot.x;meta[z+1u]=rot.y;meta[z+2u]=rot.z;meta[z+3u]=rot.w;
  }}
}
shared vec2 shTaps[16];
shared float shTapsR[16];
shared vec2 shStrip[144];
void projectDedup(uint i){
 uint activeMask=((op.flags>>1u)&7u)!=0u?((op.flags>>1u)&7u):(1u<<op.bank);
 if((eligible&activeMask)==0u)return;
 bool hoistPhase=(op.flags&1u)!=0u;
 uint nDx=2u*op.dx+1u, nDf=2u*op.df+1u;
 if(op.ageBegin==0u&&op.ageEnd==1u){
  uint c=i%op.nx, localRow=i/op.nx, row=op.first+localRow;
  uint dst=(localRow*op.slotsPerRow)*op.nx+c;
  uint motions=nDx*nDf;
  uvec4 g=uvec4(0u);
  for(uint path=0u;path<motions;++path){
   uvec4 cand=geometry[path*op.allRows+row];
   if(cand.x<cand.y){g=cand;break;}
  }
  if(g.x>=g.y){storeSample32(dst,vec2(0.0));return;}
  Reference t=profiles[g.z];Profile pr=t.p;
  if(t.reserved.x!=0u){int sb=0;if(f64_bits_llround(pool[t.reserved.x-1u].xy,sb))pr.span.x+=uint(sb);}
  if(pr.spatial.x!=0xffffffffu||pr.spatial.w!=1u){atomicOr(problem,1u);return;}
  if(pr.span.z>0u&&c+pr.span.z>op.nx){storeSample32(dst,vec2(0.0));return;}
  vec2 v32;
  if(pr.span.z==0u){
   v32=nativeSample32(pr.span.x+c);
   if(pr.spatial.z!=0xffffffffu)v32=prod32(v32,pool32[pr.spatial.z]);
  }else if(t.reserved.y!=0u){
   v32=vec2(0.0);
   for(uint k=0u;k<pr.span.z;++k)v32+=nativeSample32(pr.span.x+c+k)*pool32[pr.span.w+k].x;
   if(pr.spatial.z!=0xffffffffu)v32=prod32(v32,pool32[pr.spatial.z]);
  }else{
   v32=matchedRangeSpatial32(pr,c);
  }
  if(hoistPhase)v32=prod32(v32,pool32[pr.spatial.y]);
  if(any(isnan(v32))||any(isinf(v32)))atomicOr(problem,1u);
  storeSample32(dst,v32);return;
 }
 uint colBlocks=(op.nx+127u)>>7u;
 uint wg=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint colBlock=wg%colBlocks, rem=wg/colBlocks;
 uint ageSpan=op.ageEnd-op.ageBegin;
 uint age=op.ageBegin+(rem%ageSpan); rem/=ageSpan;
 uint dfIdx=rem%nDf, localRow=rem/nDf;
 if(localRow>=op.ny)return;
 uint row=op.first+localRow;
 uint lane=gl_LocalInvocationID.x, baseCol=colBlock*128u, c=baseCol+lane;
 uint slot=1u+(age-1u)*nDf+dfIdx;
 uint dst=(localRow*op.slotsPerRow+slot)*op.nx+c;
 uvec4 g=uvec4(0u);
 for(uint dxIdx=0u;dxIdx<nDx;++dxIdx){
  uvec4 cand=geometry[(dfIdx*nDx+dxIdx)*op.allRows+row];
  if(cand.x<cand.y){g=cand;break;}
 }
 if(g.x>=g.y){if(c<op.nx)storeSample32(dst,vec2(0.0));return;}
 Reference t=profiles[g.z+age];Profile pr=t.p;
 if(t.reserved.x!=0u){int sb=0;if(f64_bits_llround(pool[t.reserved.x-1u].xy,sb))pr.span.x+=uint(sb);}
 if(pr.spatial.x!=0xffffffffu||pr.spatial.w!=1u){if(lane==0u)atomicOr(problem,1u);return;}
 vec2 postRot=vec2(1.0,0.0);
 bool hasPostRot=false;
 if(pr.spatial.z!=0xffffffffu){postRot=pool32[pr.spatial.z];hasPostRot=true;}
 if(hoistPhase){vec2 ph=pool32[pr.spatial.y];postRot=hasPostRot?prod32(postRot,ph):ph;hasPostRot=true;}
 uint tapsN=pr.span.z;
 if(tapsN==0u){
  if(c>=op.nx)return;
  vec2 v32=nativeSample32(pr.span.x+c);
  if(hasPostRot)v32=prod32(v32,postRot);
  if(any(isnan(v32))||any(isinf(v32)))atomicOr(problem,1u);
  storeSample32(dst,v32);return;
 }
 bool realOnly=t.reserved.y!=0u;
 if(lane<tapsN){
  if(realOnly)shTapsR[lane]=pool32[pr.span.w+lane].x;
  else shTaps[lane]=pool32[pr.span.w+lane];
 }
 uint load0=baseCol+lane;
 shStrip[lane]=load0<op.nx?nativeSample32(pr.span.x+load0):vec2(0.0);
 if(lane<tapsN-1u){
  uint load1=baseCol+128u+lane;
  shStrip[128u+lane]=load1<op.nx?nativeSample32(pr.span.x+load1):vec2(0.0);
 }
 barrier();
 if(c>=op.nx)return;
 if(c+tapsN>op.nx){storeSample32(dst,vec2(0.0));return;}
 vec2 v32=vec2(0.0);
 if(realOnly){
  for(uint k=0u;k<tapsN;++k)v32+=shStrip[lane+k]*shTapsR[k];
 }else{
  for(uint k=0u;k<tapsN;++k)v32+=prod32(shStrip[lane+k],shTaps[k]);
 }
 if(hasPostRot)v32=prod32(v32,postRot);
 if(any(isnan(v32))||any(isinf(v32)))atomicOr(problem,1u);
 storeSample32(dst,v32);
}
void pathMetadataDedup(uint i){
 uint nDx=2u*op.dx+1u, nDf=2u*op.df+1u, motions=nDx*nDf;
 uint row=i/motions, path=i%motions, dfIdx=path/nDx, b=op.paths+i*54u;
 uvec4 g=geometry[path*op.allRows+op.first+row];uint word=motionWord(path);
 if((eligible&(1u<<op.bank))==0u)g.xy=uvec2(0u);
 if(path==0u){meta[556u+row]=i;if(row+1u==op.ny)meta[557u+row]=i+motions;}
 meta[b]=g.x;meta[b+1u]=g.y;meta[b+2u]=uint(signedLow(word));meta[b+3u]=uint(signedLow(word>>8u));
 uvec2 gain=g.x<g.y?pool[g.w].xy:uvec2(0u);
 meta[b+4u]=gain.x;meta[b+5u]=gain.y;
 for(uint age=0u;age<op.depth;++age){
  uint slot=age==0u?0u:(1u+(age-1u)*nDf+dfIdx);
  meta[b+14u+age]=(row*op.slotsPerRow+slot)*op.nx;
  meta[b+6u+age]=g.x<g.y?uint(profiles[g.z+age].shift):0u;
  uint z=b+22u+4u*age;
  vec2 rot=(g.x<g.y&&(op.flags&1u)==0u)?pool32[profiles[g.z+age].p.spatial.y]:vec2(1.0,0.0);
  meta[z]=floatBitsToUint(rot.x);meta[z+1u]=floatBitsToUint(rot.y);meta[z+2u]=0u;meta[z+3u]=0u;
 }
}
void fusedPathMeta(uint i){
 uint nDx=2u*op.dx+1u, nDf=2u*op.df+1u, motions=nDx*nDf;
 uint row=i/motions, path=i%motions;
 uint pb=128u+i*36u;
 uvec4 g=geometry[path*op.allRows+op.first+row];
 meta[pb+2u*op.bank]=g.x;meta[pb+2u*op.bank+1u]=g.y;
 uvec2 gain=g.x<g.y?pool[g.w].xy:uvec2(0u);
 meta[pb+14u+2u*op.bank]=gain.x;meta[pb+15u+2u*op.bank]=gain.y;
 if((op.flags&16u)!=0u){
  uint mask=(op.flags>>1u)&7u;
  for(uint b=0u;b<3u;++b)if((mask&(1u<<b))==0u){
   meta[pb+2u*b]=0u;meta[pb+2u*b+1u]=0u;
   meta[pb+14u+2u*b]=0u;meta[pb+15u+2u*b]=0u;
  }
 }
 for(uint age=op.ageBegin;age<op.ageEnd;++age){
  meta[pb+6u+age]=g.x<g.y?uint(profiles[g.z+age].shift):0u;
  if((op.flags&1u)==0u){
   vec2 rot=g.x<g.y?pool32[profiles[g.z+age].p.spatial.y]:vec2(1.0,0.0);
   meta[pb+20u+2u*age]=floatBitsToUint(rot.x);meta[pb+21u+2u*age]=floatBitsToUint(rot.y);
  }
 }
}
void main(){
 if(op.stage==1u){uint i=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;if(i<op.ny*op.nx)fallback(i);return;}
 if(op.stage==4u&&op.ageBegin>=1u){projectDedup(0u);return;}
 uint i=indexOf();if(i>=op.count)return;
 if(op.stage==0u)selectPrimary(i);else if(op.stage==2u)project(i);else if(op.stage==3u)pathMetadata(i);
 else if(op.stage==4u)projectDedup(i);else if(op.stage==5u)pathMetadataDedup(i);else if(op.stage==6u)fusedPathMeta(i);
}
)glsl";
}
}
