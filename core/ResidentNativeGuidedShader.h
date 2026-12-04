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
layout(push_constant) uniform P{uint count,stage,first,ny,nx,allRows,bank,depth,dx,df,beamCount,fp32,paths,guide,powerFp32;}op;
)glsl") + float_float::glsl + integration::matched_cfar::profileShader + track_before_detect::pathRankingShaderSource + R"glsl(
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
void main(){
 if(op.stage==1u){uint i=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;if(i<op.ny*op.nx)fallback(i);return;}
 uint i=indexOf();if(i>=op.count)return;
 if(op.stage==0u)selectPrimary(i);else if(op.stage==2u)project(i);else pathMetadata(i);
}
)glsl";
}
}
