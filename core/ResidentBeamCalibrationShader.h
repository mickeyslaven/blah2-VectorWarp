#pragma once
#include "FloatFloatShader.h"
namespace resident_beam_calibration {
inline const std::string shaderStr=std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(std430,binding=0) readonly buffer Ref {uint ref[];};
layout(std430,binding=1) readonly buffer Geometry {uvec4 geom[];};
layout(std430,binding=2) writeonly buffer History {uvec4 coherentWeights[];};
layout(std430,binding=3) writeonly buffer Fusion {vec2 ordinaryWeights[];};
layout(std430,binding=4) writeonly buffer Bearing {vec2 bearingWeights[];};
layout(std430,binding=5) buffer Eligibility {uint state[];};
layout(std430,binding=6) readonly buffer Endpoint {uint endpoint[];};
layout(push_constant) uniform Push {
 uint count,mode,channels,beams,slot,targets,anchors,measured,fixedSite,projected,whiten,restart,anchorChannel;
} p;
)glsl") + float_float::glsl + R"glsl(
vec2 rd(uint at){return ff_from_f64_bits(uvec2(ref[at],ref[at+1u]));}
vec4 rz(uint at){return vec4(rd(at),rd(at+2u));}
vec2 sd(uint at){return ff_from_f64_bits(uvec2(state[at],state[at+1u]));}
void store(uint at,vec2 x){uvec2 v=f64_bits_from_ff(x);state[at]=v.x;state[at+1u]=v.y;}
vec2 gx(uint at){return ff_from_f64_bits(geom[at].xy);}
vec2 gy(uint at){return ff_from_f64_bits(geom[at].zw);}
vec4 gz(uint at){return vec4(gx(at),gy(at));}
void error(){atomicOr(state[3],1u);}
void status(){
 uint n=p.channels;
 uint prior=p.restart!=0u?0u:state[2],previousFault=p.restart!=0u?0u:state[3];
 if(p.restart==0u && state[21]!=ref[30])prior=0u;
 state[21]=ref[30];state[3]=previousFault;
 for(uint i=0u;i<16u;++i)state[4u+i]=endpoint[i];
 if(ref[0]!=0u||ref[452]!=0x504c5431u||ref[454]!=p.anchorChannel||ref[455]!=ref[16]||ref[453]>3u){
   error();prior=0u;
 }
 vec4 pilot=rz(456u),gauge=rz(460u);
 vec2 power=cff_norm2(pilot);
 bool good=(ref[453]&1u)!=0u&&ff_ge(power,gx(0u))&&ff_le(power,ff_add(vec2(1.0,0.0),vec2(1e-9,0.0)));
 if(p.beams!=0u)good=good&&(ref[453]&2u)!=0u;
 vec4 correction=good?cff_div_real(cff_conj(pilot),ff_sqrt(power)):vec4(1.0,0.0,0.0,0.0);
 if(!good || p.beams==0u)gauge=vec4(1.0,0.0,0.0,0.0);
 store(40u,gauge.xy);store(42u,gauge.zw);store(44u,correction.xy);store(46u,correction.zw);
 uint streak=good?min(prior+1u,8u):0u;
 state[0]=(streak>=2u?1u:0u)|(streak>=4u?2u:0u)|(streak>=8u?4u:0u);
 state[1]=good?1u:0u;state[2]=streak;state[20]=uint(gx(2u+state[0]).x);
 for(uint c=0u;c<n;++c)store(24u+2u*c,vec2(1.0,0.0));
 if(p.beams==0u)return;
 if(ref[132]!=n){error();return;}
 if(p.whiten==0u||ref[464]==0u)return;
 vec2 trace=vec2(0.0);vec4 ray=vec4(0.0);
 for(uint c=0u;c<n;++c)trace=ff_add(trace,rz(192u+4u*(c*n+c)).xy);
 vec2 g0y=gy(0u);
 vec2 rawTrace=ff_div(trace,ff_add(vec2(1.0,0.0),g0y));
 vec2 loading=ff_div(ff_mul(g0y,rawTrace),ff_from_u32(n));
 for(uint l=0u;l<n;++l)for(uint r=0u;r<n;++r){
   vec4 cov=rz(192u+4u*(l*n+r));if(!cff_finite(cov))error();
   ray=cff_add(ray,cff_mul(cff_mul(cff_conj(rz(136u+4u*l)),cov),rz(136u+4u*r)));
 }
 vec2 principal=ff_max(vec2(0.0),ff_sub(ray.xy,loading)),total=vec2(0.0);
 vec2 noise[8],ordered[8];
 for(uint c=0u;c<n;++c){
   noise[c]=ff_max(vec2(0.0),ff_sub(rz(192u+4u*(c*n+c)).xy,ff_mul(principal,cff_norm2(rz(136u+4u*c)))));
   total=ff_add(total,noise[c]);
 }
 vec2 floorValue=ff_max(loading,ff_div(ff_mul_f32(total,0.05),ff_from_u32(n)));
 for(uint c=0u;c<n;++c){noise[c]=ff_max(noise[c],floorValue);ordered[c]=noise[c];}
 for(uint c=1u;c<n;++c){vec2 v=ordered[c];uint k=c;while(k>0u&&ff_gt(ordered[k-1u],v)){ordered[k]=ordered[k-1u];--k;}ordered[k]=v;}
 vec2 median=ordered[n/2u];
 if(ff_finite(median)&&median.x>0.0)for(uint c=0u;c<n;++c){
   vec2 r=ff_div(median,noise[c]);
   r=ff_min(vec2(2.0,0.0),ff_max(vec2(0.5,0.0),r));
   store(24u+2u*c,r);
 }
}
void calibrate(uint beam){
 uint n=p.channels;
 vec4 weights[8],direct[8],anchor[8];vec2 modelNorm=vec2(0.0),directNorm=vec2(0.0),steerNorm=vec2(0.0);
 vec2 minN2=vec2(0.0),maxN2=vec2(0.0);uint peakC=0u;bool allFinite=true;
 for(uint c=0u;c<n;++c){
   direct[c]=rz(136u+4u*c);
   vec2 n2=cff_norm2(direct[c]);
   if(!ff_finite(n2))allFinite=false;
   if(c==0u||ff_lt(n2,minN2))minN2=n2;
   if(c==0u||ff_gt(n2,maxN2)){maxN2=n2;peakC=c;}
 }
 bool multipathGuard=p.fixedSite==0u&&p.measured==0u&&n>=2u&&allFinite&&ff_gt(maxN2,ff_mul_f32(minN2,4.0));
 vec4 globalPhase=vec4(1.0,0.0,0.0,0.0);
 if(multipathGuard&&maxN2.x>0.0)globalPhase=cff_div_real(direct[peakC],ff_sqrt(maxN2));
 for(uint c=0u;c<n;++c){
   anchor[c]=p.fixedSite!=0u?gz(p.anchors+c):(multipathGuard?cff_mul(globalPhase,gz(p.anchors+c)):direct[c]);
   vec4 coeff=gz(p.targets+beam*n+c);
   weights[c]=p.fixedSite!=0u&&p.measured!=0u?coeff:cff_mul(anchor[c],coeff);
   if(p.mode==1u&&p.measured!=0u){
     vec4 d=gz(p.anchors+c);vec2 scale=gx(p.anchors+n+c);
     d=cff_mul_real(d,scale);
     weights[c]=cff_mul_real(cff_div_real(cff_mul(weights[c],cff_conj(d)),cff_norm2(d)),scale);
   }
   if(!cff_finite(weights[c])||!cff_finite(direct[c])||!cff_finite(anchor[c]))error();
   modelNorm=ff_add(modelNorm,cff_norm2(weights[c]));directNorm=ff_add(directNorm,cff_norm2(direct[c]));
 }
 if(p.mode==1u&&p.measured!=0u){
   if(!(modelNorm.x>0.0)||!ff_finite(modelNorm)){error();return;}
   vec2 normalize=ff_sqrt(ff_div(directNorm,modelNorm));
   for(uint c=0u;c<n;++c)weights[c]=cff_mul_real(weights[c],normalize);
 }
 if(p.projected!=0u){
   vec4 projection=vec4(0.0);
   for(uint c=0u;c<n;++c)projection=cff_add(projection,cff_mul(cff_conj(direct[c]),weights[c]));
   projection=cff_div_real(projection,directNorm);vec2 observed=vec2(0.0);
   for(uint c=0u;c<n;++c){weights[c]=cff_sub(weights[c],cff_mul(projection,direct[c]));observed=ff_add(observed,cff_norm2(weights[c]));}
   if(!ff_gt(observed,ff_mul_f32(modelNorm,1e-12))||!ff_finite(observed)){
     for(uint c=0u;c<n;++c)bearingWeights[beam*n+c]=vec2(0.0);return;
   }
   vec2 scale=ff_div(vec2(1.0,0.0),ff_sqrt(observed));for(uint c=0u;c<n;++c)weights[c]=cff_mul_real(weights[c],scale);
 }
 vec2 anchorNorm=vec2(0.0);
 for(uint c=0u;c<n;++c){
   anchorNorm=ff_add(anchorNorm,cff_norm2(anchor[c]));if(p.mode!=1u)weights[c]=cff_mul_real(weights[c],sd(24u+2u*c));
   steerNorm=ff_add(steerNorm,cff_norm2(weights[c]));
 }
 if(!(anchorNorm.x>0.0)||!(steerNorm.x>0.0)||!ff_finite(steerNorm)||!ff_finite(anchorNorm)){error();return;}
 vec2 inv=ff_div(vec2(1.0,0.0),ff_sqrt(steerNorm)),invAnchor=ff_div(vec2(1.0,0.0),ff_sqrt(anchorNorm));
 vec4 alpha=vec4(0.0);
 for(uint c=0u;c<n;++c){weights[c]=cff_mul_real(weights[c],inv);anchor[c]=cff_mul_real(anchor[c],invAnchor);alpha=cff_add(alpha,cff_mul(cff_conj(anchor[c]),weights[c]));}
 vec2 g1x=gx(1u);
 for(uint c=0u;c<n;++c){
   if(g1x.x>0.0)weights[c]=cff_sub(weights[c],cff_mul(cff_mul_real(alpha,g1x),anchor[c]));
   vec4 w=cff_conj(weights[c]);
   if(p.mode==1u){
     w=cff_mul(cff_mul(w,vec4(sd(40u),sd(42u))),vec4(sd(44u),sd(46u)));
     coherentWeights[(p.slot*p.beams+beam)*n+c]=uvec4(f64_bits_from_ff(w.xy),f64_bits_from_ff(w.zw));
   }
   else if(p.mode==2u)ordinaryWeights[beam*n+c]=cff_to_vec2(w);
   else bearingWeights[beam*n+c]=cff_to_vec2(w);
 }
}
void main(){uint i=gl_GlobalInvocationID.x;if(i>=p.count)return;if(p.mode==0u)status();else calibrate(i);}
)glsl";
inline const char* const shader = shaderStr.c_str();
}
