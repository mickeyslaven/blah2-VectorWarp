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
const uint tile=2048u;
)glsl")+float_float::glsl+float_float::logGlsl+float_float::trigGlsl+R"glsl(
vec2 rd(uint at){return ff_from_f64_bits(uvec2(s[at],s[at+1u]));}
void wr(uint at,vec2 x){uvec2 bits=f64_bits_from_ff(x);s[at]=bits.x;s[at+1u]=bits.y;}
vec4 rz(uint at){return vec4(rd(at),rd(at+2u));}
void wz(uint at,vec4 v){wr(at,v.xy);wr(at+2u,v.zw);}
vec2 cfgX(uint idx){return ff_from_f64_bits(config[idx].xy);}
vec2 cfgY(uint idx){return ff_from_f64_bits(config[idx].zw);}
vec4 cfgZ(uint idx){return vec4(cfgX(idx),cfgY(idx));}
vec4 unitZ(vec4 a){return cff_mul_real(a,ff_rsqrt(cff_norm2(a)));}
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
uint ceilDiv(uint v,uint by){return v/by+uint(v%by!=0u);}
uint tilesPerBlock(){return ceilDiv(p.block,tile);}
uint blocks(){return ceilDiv(p.n,p.block);}
uint refineTiles(){return tilesPerBlock()*blocks();}
void resetEstimator(){
 for(uint j=0u;j<4u;++j)s[j]=0u;
 wr(12u,vec2(0.0));
 s[30]=0u;s[31]=0u;
}
void failCpiWithLimit(uint limit){
 if(++s[3]>=limit)resetEstimator();
}
void failCpi(){
 failCpiWithLimit(uint(cfgY(20u).x));
}
shared vec4 shA[128], shB[128];
shared vec2 shE[128];
shared uint shOk[128];
shared vec4 shBaseOsc, shStep128, shPow[7];
void initTileOsc(vec4 step,uint first,uint lane){
 if(lane==0u){
  vec4 pw=step;
  shPow[0]=pw; pw=cff_mul(pw,pw);
  shPow[1]=pw; pw=cff_mul(pw,pw);
  shPow[2]=pw; pw=cff_mul(pw,pw);
  shPow[3]=pw; pw=cff_mul(pw,pw);
  shPow[4]=pw; pw=cff_mul(pw,pw);
  shPow[5]=pw; pw=cff_mul(pw,pw);
  shPow[6]=pw; pw=cff_mul(pw,pw);
  shStep128=unitZ(pw);
  vec4 p4096=pw;
  for(uint k=0u;k<5u;++k)p4096=cff_mul(p4096,p4096);
  uint segment=first/4096u;
  vec4 origin=segment==0u?vec4(1.0,0.0,0.0,0.0):
    unitZ(powerZ(unitZ(p4096),segment));
  shBaseOsc=cff_mul(origin,powerZ(step,first%4096u));
 }
 barrier();
}
vec4 laneOsc(uint lane){
 vec4 osc=shBaseOsc;
 if((lane&1u)!=0u)osc=cff_mul(osc,shPow[0]);
 if((lane&2u)!=0u)osc=cff_mul(osc,shPow[1]);
 if((lane&4u)!=0u)osc=cff_mul(osc,shPow[2]);
 if((lane&8u)!=0u)osc=cff_mul(osc,shPow[3]);
 if((lane&16u)!=0u)osc=cff_mul(osc,shPow[4]);
 if((lane&32u)!=0u)osc=cff_mul(osc,shPow[5]);
 if((lane&64u)!=0u)osc=cff_mul(osc,shPow[6]);
 return osc;
}
void qualityPartial(uint i){
 uint first=i*p.qualityBlock,end=min(first+p.qualityBlock,p.n);
 vec4 osc=cfgZ(i),step=cfgZ(16u);
 vec4 sum=vec4(0.0);bool valid=true;
 for(uint j=first;j<end;++j){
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
 s[30]=0u;s[31]=0u;
 failCpi();
}
void refineTile(uint tileIdx){
 if(s[4]==0u)return;
 uint lane=gl_LocalInvocationID.x;
 uint tpb=tilesPerBlock();
 uint blockId=tileIdx/tpb,start=blockId*p.block,first=start+(tileIdx-blockId*tpb)*tile;
 uint end=min(min(start+p.block,p.n),first+tile);
 if(first>=end){
  if(lane==0u){work[2u*tileIdx]=vec4(0.0);work[2u*tileIdx+1u]=vec4(1.0,0.0,0.0,0.0);}
  return;
 }
 vec4 step=rz(22u);
 initTileOsc(step,first,lane);
 vec4 osc=laneOsc(lane),step128=shStep128;
 vec4 sum=vec4(0.0);uint valid=1u;
 for(uint j=first+lane;j<end;j+=128u){
  uvec4 b=raw[j]; vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
  if(!cff_finite(x))valid=0u;
  sum=cff_madd(sum,x,cff_conj(osc));
  osc=cff_mul_sloppy(osc,step128);
 }
 shA[lane]=sum; shOk[lane]=valid; barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){
  if(lane<stride){shA[lane]=cff_add_sloppy(shA[lane],shA[lane+stride]);shOk[lane]&=shOk[lane+stride];}
  barrier();
 }
 if(lane==0u){
  work[2u*tileIdx]=shA[0];
  work[2u*tileIdx+1u]=vec4(shOk[0]!=0u?1.0:0.0,0.0,0.0,0.0);
 }
}
void refineBlock(uint i){
 if(s[4]==0u)return;
 vec4 sum=vec4(0.0);bool valid=true;
 uint tpb=tilesPerBlock();
 for(uint j=0u;j<tpb;++j){
  uint idx=i*tpb+j;
  sum=cff_add(sum,work[2u*idx]);valid=valid&&work[2u*idx+1u].x>0.0;
 }
 uint dst=refineTiles()+i;
 work[2u*dst]=sum;work[2u*dst+1u]=vec4(valid?1.0:0.0,0.0,0.0,0.0);
}
void refineFinal(){
 if(s[4]==0u)return;
 uint lane=gl_LocalInvocationID.x;
 uint nBlocks=blocks(),fullBlocks=p.n/p.block,base=refineTiles();
 vec4 corr=vec4(0.0);uint valid=fullBlocks>=8u?1u:0u;
 for(uint j=lane;j<nBlocks;j+=128u){
  uint idx=base+j;
  vec4 v=work[2u*idx];
  if(!(work[2u*idx+1u].x>0.0))valid=0u;
  if(j>0u&&j<fullBlocks){
   vec4 prior=work[2u*(idx-1u)];
   corr=cff_add(corr,cff_mul(v,cff_conj(prior)));
  }
 }
 shA[lane]=corr; shOk[lane]=valid; barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){
  if(lane<stride){shA[lane]=cff_add(shA[lane],shA[lane+stride]);shOk[lane]&=shOk[lane+stride];}
  barrier();
 }
 if(lane!=0u)return;
 vec4 correlation=shA[0];
 vec2 residual=ff_div(ff_mul(angle(correlation),cfgX(17u)),ff_mul(FF_TAU,ff_from_u32(p.block)));
 if(shOk[0]==0u||!(cff_norm2(correlation).x>0.0)||!ff_finite(residual)||ff_ge(ff_abs(residual),cfgX(20u))){s[30]=0u;s[31]=0u;failCpi();return;}
 wr(10u,residual);vec2 value=ff_add(rd(8u),residual),estimate=rd(12u);
 if(s[0]==0u){estimate=value;s[0]=1u;s[2]=1u;}
 else if(ff_le(ff_abs(ff_sub(value,estimate)),cfgX(21u))){estimate=ff_add(ff_mul_f32(estimate,0.75),ff_mul_f32(value,0.25));++s[2];}
 else if(s[1]!=0u){s[5]=4u;s[30]=0u;s[31]=0u;failCpi();return;}
 else {estimate=value;s[2]=1u;}
 wr(12u,estimate);if(s[2]>=uint(cfgY(21u).x))s[1]=1u;
 if(s[1]==0u){s[5]=3u;s[30]=0u;s[31]=0u;return;}
 if(p.n<uint(cfgX(18u).x)){s[5]=5u;s[30]=0u;s[31]=0u;failCpi();return;}
 if(!ff_finite(estimate)||ff_gt(ff_abs(estimate),cfgY(18u))){s[5]=6u;s[30]=0u;s[31]=0u;failCpi();return;}
 s[5]=7u;wz(22u,stepAt(estimate));
}
void projectTile(uint tileIdx){
 if(s[5]!=7u)return;
 uint lane=gl_LocalInvocationID.x;
 uint first=tileIdx*tile,end=min(first+tile,p.n),split=p.n/2u;
 vec4 step=rz(22u);
 initTileOsc(step,first,lane);
 vec4 osc=laneOsc(lane),step128=shStep128;
 vec2 energy=vec2(0.0);uint valid=1u;
 if(end<=split){
  vec4 training=vec4(0.0);
  for(uint j=first+lane;j<end;j+=128u){
   uvec4 b=raw[j]; vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
   if(!cff_finite(x))valid=0u;
   training=cff_madd(training,x,cff_conj(osc));
   energy=ff_add_sloppy(energy,cff_norm2(x));
   osc=cff_mul_sloppy(osc,step128);
  }
  shA[lane]=training; shE[lane]=energy; shOk[lane]=valid; barrier();
  for(uint stride=64u;stride>0u;stride>>=1u){
   if(lane<stride){
    shA[lane]=cff_add_sloppy(shA[lane],shA[lane+stride]);
    shE[lane]=ff_add_sloppy(shE[lane],shE[lane+stride]);
    shOk[lane]&=shOk[lane+stride];
   }
   barrier();
  }
  if(lane==0u){
   work[4u*tileIdx]=shA[0];work[4u*tileIdx+1u]=vec4(0.0);
   work[4u*tileIdx+2u]=vec4(shE[0],shOk[0]!=0u?1.0:0.0,0.0);
  }
  return;
 }
 if(first>=split){
  vec4 heldout=vec4(0.0);
  for(uint j=first+lane;j<end;j+=128u){
   uvec4 b=raw[j]; vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
   if(!cff_finite(x))valid=0u;
   heldout=cff_madd(heldout,x,cff_conj(osc));
   energy=ff_add_sloppy(energy,cff_norm2(x));
   osc=cff_mul_sloppy(osc,step128);
  }
  shB[lane]=heldout; shE[lane]=energy; shOk[lane]=valid; barrier();
  for(uint stride=64u;stride>0u;stride>>=1u){
   if(lane<stride){
    shB[lane]=cff_add_sloppy(shB[lane],shB[lane+stride]);
    shE[lane]=ff_add_sloppy(shE[lane],shE[lane+stride]);
    shOk[lane]&=shOk[lane+stride];
   }
   barrier();
  }
  if(lane==0u){
   work[4u*tileIdx]=vec4(0.0);work[4u*tileIdx+1u]=shB[0];
   work[4u*tileIdx+2u]=vec4(shE[0],shOk[0]!=0u?1.0:0.0,0.0);
  }
  return;
 }
 vec4 training=vec4(0.0),heldout=vec4(0.0);
 for(uint j=first+lane;j<end;j+=128u){
  uvec4 b=raw[j]; vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
  if(!cff_finite(x))valid=0u;
  if(j<split)training=cff_madd(training,x,cff_conj(osc));else heldout=cff_madd(heldout,x,cff_conj(osc));
  energy=ff_add_sloppy(energy,cff_norm2(x));
  osc=cff_mul_sloppy(osc,step128);
 }
 shA[lane]=training; shB[lane]=heldout; shE[lane]=energy; shOk[lane]=valid; barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){
  if(lane<stride){
   shA[lane]=cff_add_sloppy(shA[lane],shA[lane+stride]);
   shB[lane]=cff_add_sloppy(shB[lane],shB[lane+stride]);
   shE[lane]=ff_add_sloppy(shE[lane],shE[lane+stride]);
   shOk[lane]&=shOk[lane+stride];
  }
  barrier();
 }
 if(lane==0u){
  work[4u*tileIdx]=shA[0];work[4u*tileIdx+1u]=shB[0];
  work[4u*tileIdx+2u]=vec4(shE[0],shOk[0]!=0u?1.0:0.0,0.0);
 }
}
void projectFinal(){
 if(s[5]!=7u)return;
 uint lane=gl_LocalInvocationID.x,totalTiles=ceilDiv(p.n,tile);
 vec4 a=vec4(0.0),b=vec4(0.0);vec2 energy=vec2(0.0);uint valid=1u;
 for(uint i=lane;i<totalTiles;i+=128u){
  a=cff_add(a,work[4u*i]);b=cff_add(b,work[4u*i+1u]);
  vec4 w=work[4u*i+2u];energy=ff_add(energy,w.xy);if(!(w.z>0.0))valid=0u;
 }
 shA[lane]=a; shB[lane]=b; shE[lane]=energy; shOk[lane]=valid; barrier();
 for(uint stride=64u;stride>0u;stride>>=1u){
  if(lane<stride){
   shA[lane]=cff_add(shA[lane],shA[lane+stride]);
   shB[lane]=cff_add(shB[lane],shB[lane+stride]);
   shE[lane]=ff_add(shE[lane],shE[lane+stride]);
   shOk[lane]&=shOk[lane+stride];
  }
  barrier();
 }
 if(lane!=0u)return;
 if(shOk[0]==0u){s[30]=0u;s[31]=0u;failCpi();return;}
 a=shA[0]; b=shB[0]; energy=shE[0];
 uint split=p.n/2u;a=cff_div_real(a,ff_from_u32(split));b=cff_div_real(b,ff_from_u32(p.n-split));
 vec2 ratio=ff_div(ff_max(cff_norm2(b),vec2(1e-30,0.0)),ff_max(cff_norm2(cff_sub(b,a)),vec2(1e-30,0.0)));
 vec2 fraction=ff_div(cff_norm2(a),ff_max(ff_div(energy,ff_from_u32(p.n)),vec2(1e-30,0.0)));
 vec2 suppression=(ratio.x>0.0&&ff_finite(ratio))?ff_mul_f32(ff_log10(ratio),10.0):vec2(0.0);
 wr(16u,suppression);wr(18u,fraction);
 bool finiteMetrics=ff_finite(ratio)&&ff_finite(fraction)&&(ratio.x>0.0)&&ff_finite(suppression);
 bool allowHold=(s[1]!=0u)&&(s[30]!=0u)&&(s[31]<uint(cfgY(22u).x));
 bool inAcquire=finiteMetrics&&ff_ge(suppression,cfgX(19u));
 bool inHold=!inAcquire&&allowHold&&finiteMetrics&&ff_ge(suppression,cfgX(22u));
 if(!inAcquire&&!inHold){s[5]=8u;s[30]=0u;s[31]=0u;failCpiWithLimit(uint(cfgX(23u).x));return;}
 if(ff_le(fraction,vec2(2.220446e-16,0.0))||ff_gt(fraction,cfgY(19u))){s[5]=9u;s[30]=0u;s[31]=0u;failCpi();return;}
 s[5]=inHold?27u:10u;s[6]=1u;s[3]=0u;s[30]=1u;s[31]=inHold?(s[31]+1u):0u;wz(26u,a);
}
void emitTile(uint tileIdx){
 uint lane=gl_LocalInvocationID.x;
 uint first=tileIdx*tile,end=min(first+tile,p.n);bool applied=s[6]!=0u;
 if(!applied){
  for(uint j=first+lane;j<end;j+=128u)result[j]=raw[j];
  if(tileIdx==0u&&lane==0u)metadata[30]=1u;
  return;
 }
 vec4 step=rz(22u),amp=rz(26u);
 initTileOsc(step,first,lane);
 vec4 term=cff_mul(amp,laneOsc(lane)),step128=shStep128;
 for(uint j=first+lane;j<end;j+=128u){
  uvec4 b=raw[j]; vec4 x=vec4(ff_from_f64_bits(b.xy),ff_from_f64_bits(b.zw));
  vec4 sub=cff_sub(x,term);
  result[j]=uvec4(f64_bits_from_ff(sub.xy),f64_bits_from_ff(sub.zw));
  term=cff_mul_sloppy(term,step128);
 }
 if(tileIdx==0u&&lane==0u)metadata[30]=2u;
}
void main(){
 if(p.mode==2u||p.mode==5u||p.mode==7u){
  uint tileIdx=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
  if(tileIdx>=p.count/128u)return;
  if(p.mode==2u)refineTile(tileIdx);
  else if(p.mode==5u)projectTile(tileIdx);
  else emitTile(tileIdx);
  return;
 }
 if(p.mode==4u){refineFinal();return;}
 if(p.mode==6u){projectFinal();return;}
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 if(p.mode==0u)qualityPartial(i);else if(p.mode==1u)qualityFinal();else refineBlock(i);
}
)glsl";
