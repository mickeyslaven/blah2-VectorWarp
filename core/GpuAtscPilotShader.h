#pragma once
// Unified FP32 + float-float ATSC pilot quality/CFO/projection shader.
// Zero GL_ARB_gpu_shader_fp64; preserves exact 48-bit phase/accumulator accuracy.
#include "FloatFloatShader.h"
inline const std::string atscPilotShader=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) buffer State { uint s[]; };
layout(binding=1) readonly buffer Input { uvec4 raw[]; };
layout(binding=2) writeonly buffer Output { uvec4 result[]; };
layout(binding=3) buffer Partial { vec4 work[]; };
layout(binding=4) readonly buffer Config { uvec4 config[]; };
layout(binding=5) buffer SourceMetadata { uint metadata[]; };
layout(push_constant) uniform Params { uint count,mode,n,block,qualityBlock; } p;
const uint tile=256u;
)glsl")+float_float::glsl+R"glsl(
vec2 rd(uint at){return ff_from_f64_bits(uvec2(s[at],s[at+1u]));}
void wr(uint at,vec2 x){uvec2 bits=f64_bits_from_ff(x);s[at]=bits.x;s[at+1u]=bits.y;}
vec4 rz(uint at){return vec4(rd(at),rd(at+2u));}
void wz(uint at,vec4 v){wr(at,v.xy);wr(at+2u,v.zw);}
vec2 cfgX(uint idx){return ff_from_f64_bits(config[idx].xy);}
vec2 cfgY(uint idx){return ff_from_f64_bits(config[idx].zw);}
vec4 cfgZ(uint idx){return vec4(cfgX(idx),cfgY(idx));}
vec4 unitZ(vec4 a){return cff_div_real(a,ff_sqrt(cff_norm2(a)));}
vec2 angle(vec4 z){return ff_atan2(z.zw,z.xy);}
vec4 stepAt(vec2 cfo){
 vec2 theta=ff_div(ff_mul(FF_TAU,ff_add(cfgY(17u),cfo)),cfgX(17u));
 return ff_cos_sin(theta);
}
vec4 powerZ(vec4 z,uint n){
 vec4 acc=vec4(1.0,0.0,0.0,0.0);
 while(n!=0u){if((n&1u)!=0u)acc=cff_mul(acc,z);n>>=1u;if(n!=0u)z=cff_mul(z,z);}
 return acc;
}
vec4 phaseAt(vec4 step,uint first){
 uint segment=first/4096u;
 vec4 origin=segment==0u?vec4(1.0,0.0,0.0,0.0):
   unitZ(powerZ(unitZ(powerZ(step,4096u)),segment));
 return cff_mul(origin,powerZ(step,first%4096u));
}
uint ceilDiv(uint v,uint by){return v/by+uint(v%by!=0u);}
uint tilesPerBlock(){return ceilDiv(p.block,tile);}
uint blocks(){return ceilDiv(p.n,p.block);}
uint refineTiles(){return tilesPerBlock()*blocks();}
void failCpi(){
 if(++s[3]>=uint(cfgY(20u).x)){for(uint j=0u;j<4u;++j)s[j]=0u;wr(12u,vec2(0.0));}
}
void qualityPartial(uint i){
 uint first=i*p.qualityBlock;
 vec4 osc=cfgZ(i),step=cfgZ(16u);
 vec4 sum=vec4(0.0);bool valid=true;
 for(uint j=first;j<first+p.qualityBlock&&j<p.n;++j){
  uvec4 b=raw[j];
  vec4 value=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
  if(!cff_finite(value))valid=false;else sum=cff_add(sum,cff_mul(value,osc));
  osc=cff_mul(osc,step);
 }
 vec4 avg=cff_div_real(sum,ff_from_u32(p.qualityBlock));
 work[2u*i]=avg;
 work[2u*i+1u]=vec4(valid?1.0:0.0,0.0,0.0,0.0);
}
void qualityFinal(){
 s[4]=0u;s[5]=1u;s[6]=0u;s[7]=0u;
 wr(20u,vec2(0.0));wr(8u,vec2(0.0));wr(10u,vec2(0.0));wr(14u,vec2(0.0));wr(16u,vec2(0.0));wr(18u,vec2(0.0));
 vec2 power=vec2(0.0);vec4 correlation=vec4(0.0);vec4 prior=vec4(0.0);
 bool valid=p.n>=16u*p.qualityBlock;
 for(uint j=0u;j<16u;++j){
  vec4 v=work[2u*j]; valid=valid&&work[2u*j+1u].x>0.0;
  power=ff_add(power,cff_norm2(v));
  if(j!=0u)correlation=cff_add(correlation,cff_mul(v,cff_conj(prior)));
  prior=v;
 }
 if(valid&&power.x>0.0){
  vec2 coherentMagnitude=ff_div_f32(ff_sqrt(cff_norm2(correlation)),15.0);
  vec2 meanPower=ff_div_f32(power,16.0);
  vec2 coh=ff_min(vec2(1.0,0.0),ff_div(coherentMagnitude,meanPower));
  s[7]=1u;
  vec2 num=ff_max(vec2(1e-15,0.0),coherentMagnitude);
  vec2 den=ff_max(vec2(1e-15,0.0),ff_sub(meanPower,coherentMagnitude));
  wr(20u,ff_mul_f32(ff_log10(ff_div(num,den)),10.0));
  vec2 cfo=ff_div(ff_mul(angle(correlation),cfgX(17u)),ff_mul(FF_TAU,ff_from_u32(p.qualityBlock)));
  wr(8u,cfo);wr(14u,coh);
  if(ff_ge(coh,vec2(0.7,0.0))){s[4]=1u;s[5]=2u;wz(22u,stepAt(cfo));return;}
 }
 failCpi();
}
void refineTile(uint i){
 if(s[4]==0u)return;
 uint blockId=i/tilesPerBlock(),start=blockId*p.block,first=start+(i%tilesPerBlock())*tile;
 uint end=min(min(start+p.block,p.n),first+tile);
 vec4 step=rz(22u),osc=phaseAt(step,first);
 vec4 sum=vec4(0.0);bool valid=true;
 for(uint j=first;j<end;++j){
  uvec4 b=raw[j];
  vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
  if(!cff_finite(x))valid=false;
  sum=cff_add(sum,cff_mul(x,cff_conj(osc)));
  osc=cff_mul(osc,step);if((j&4095u)==4095u)osc=unitZ(osc);
 }
 work[2u*i]=sum;
 work[2u*i+1u]=vec4(valid?1.0:0.0,0.0,0.0,0.0);
}
void refineBlock(uint i){
 if(s[4]==0u)return;
 vec4 sum=vec4(0.0);bool valid=true;
 for(uint j=0u;j<tilesPerBlock();++j){
  uint idx=i*tilesPerBlock()+j;
  sum=cff_add(sum,work[2u*idx]);valid=valid&&work[2u*idx+1u].x>0.0;
 }
 uint dst=refineTiles()+i;
 work[2u*dst]=sum;work[2u*dst+1u]=vec4(valid?1.0:0.0,0.0,0.0,0.0);
}
void refineFinal(){
 if(s[4]==0u)return;
 vec4 correlation=vec4(0.0),prior=vec4(0.0);bool valid=p.n/p.block>=8u;
 for(uint j=0u;j<blocks();++j){
  uint idx=refineTiles()+j;
  vec4 v=work[2u*idx];valid=valid&&work[2u*idx+1u].x>0.0;
  if(j>0u&&j<p.n/p.block)correlation=cff_add(correlation,cff_mul(v,cff_conj(prior)));
  prior=v;
 }
 vec2 residual=ff_div(ff_mul(angle(correlation),cfgX(17u)),ff_mul(FF_TAU,ff_from_u32(p.block)));
 if(!valid||!(cff_norm2(correlation).x>0.0)||!ff_finite(residual)||ff_ge(ff_abs(residual),cfgX(20u))){failCpi();return;}
 wr(10u,residual);vec2 value=ff_add(rd(8u),residual),estimate=rd(12u);
 if(s[0]==0u){estimate=value;s[0]=1u;s[2]=1u;}
 else if(ff_le(ff_abs(ff_sub(value,estimate)),cfgX(21u))){estimate=ff_add(ff_mul_f32(estimate,0.75),ff_mul_f32(value,0.25));++s[2];}
 else if(s[1]!=0u){s[5]=4u;failCpi();return;}
 else {estimate=value;s[2]=1u;}
 wr(12u,estimate);if(s[2]>=uint(cfgY(21u).x))s[1]=1u;
 if(s[1]==0u){s[5]=3u;return;}
 if(p.n<uint(cfgX(18u).x)){s[5]=5u;failCpi();return;}
 if(ff_gt(ff_abs(estimate),cfgY(18u))){s[5]=6u;failCpi();return;}
 s[5]=7u;wz(22u,stepAt(estimate));
}
void projectTile(uint i){
 if(s[5]!=7u)return;
 uint first=i*tile,split=p.n/2u;vec4 step=rz(22u),osc=phaseAt(step,first);
 vec4 training=vec4(0.0),heldout=vec4(0.0);vec2 energy=vec2(0.0);bool valid=true;
 for(uint j=first;j<min(first+tile,p.n);++j){
  uvec4 b=raw[j];
  vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
  if(!cff_finite(x))valid=false;
  vec4 pr=cff_mul(x,cff_conj(osc));
  if(j<split)training=cff_add(training,pr);else heldout=cff_add(heldout,pr);
  energy=ff_add(energy,cff_norm2(x));
  osc=cff_mul(osc,step);if((j&4095u)==4095u)osc=unitZ(osc);
 }
 work[4u*i]=training;work[4u*i+1u]=heldout;work[4u*i+2u]=vec4(energy,valid?1.0:0.0,0.0);
}
void projectFinal(){
 if(s[5]!=7u)return;
 vec4 a=vec4(0.0),b=vec4(0.0);vec2 energy=vec2(0.0);bool valid=true;
 for(uint i=0u;i<ceilDiv(p.n,tile);++i){
  a=cff_add(a,work[4u*i]);b=cff_add(b,work[4u*i+1u]);
  vec4 w=work[4u*i+2u];energy=ff_add(energy,w.xy);valid=valid&&w.z>0.0;
 }
 if(!valid){failCpi();return;}
 uint split=p.n/2u;a=cff_div_real(a,ff_from_u32(split));b=cff_div_real(b,ff_from_u32(p.n-split));
 vec2 ratio=ff_div(ff_max(cff_norm2(b),vec2(1e-30,0.0)),ff_max(cff_norm2(cff_sub(b,a)),vec2(1e-30,0.0)));
 vec2 fraction=ff_div(cff_norm2(a),ff_max(ff_div(energy,ff_from_u32(p.n)),vec2(1e-30,0.0)));
 vec2 suppression=(ratio.x>0.0&&ff_finite(ratio))?ff_mul_f32(ff_log10(ratio),10.0):vec2(0.0);
 wr(16u,suppression);wr(18u,fraction);
 if(!ff_finite(ratio)||!ff_finite(fraction)||!(ratio.x>0.0)||ff_lt(suppression,cfgX(19u))){s[5]=8u;failCpi();return;}
 if(ff_le(fraction,vec2(2.220446e-16,0.0))||ff_gt(fraction,cfgY(19u))){s[5]=9u;failCpi();return;}
 s[5]=10u;s[6]=1u;s[3]=0u;wz(26u,a);
}
void emitTile(uint i){
 uint first=i*tile;bool applied=s[6]!=0u;
 vec4 step=rz(22u),osc=applied?phaseAt(step,first):vec4(0.0);
 vec4 amp=applied?rz(26u):vec4(0.0);
 for(uint j=first;j<min(first+tile,p.n);++j){
  if(!applied){result[j]=raw[j];continue;}
  uvec4 b=raw[j];
  vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
  vec4 sub=cff_sub(x,cff_mul(amp,osc));
  result[j]=uvec4(f64_bits_from_ff(sub.xy),f64_bits_from_ff(sub.zw));
  osc=cff_mul(osc,step);if((j&4095u)==4095u)osc=unitZ(osc);
 }
 if(i==0u)metadata[30]=1u+s[6];
}
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 if(p.mode==0u)qualityPartial(i);else if(p.mode==1u)qualityFinal();
 else if(p.mode==2u)refineTile(i);else if(p.mode==3u)refineBlock(i);
 else if(p.mode==4u)refineFinal();else if(p.mode==5u)projectTile(i);
 else if(p.mode==6u)projectFinal();else emitTile(i);
}
)glsl";
