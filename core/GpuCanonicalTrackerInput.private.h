#pragma once
// The detector owns the final compact product buffer. The tracker retains the
// exact matched record in its candidate bank for publication and transactional
// retries. Reinforcement annotations never participate in association or votes.
constexpr const char* canonicalInputGlsl=R"glsl(
#ifdef CANONICAL_TRACKER_INPUT
layout(binding=6) readonly buffer CanonicalProducts {uint inputWords[];};
layout(binding=7) buffer CanonicalState {uint cs[];};
uint endpointBank(uint bank){return 8u+bank*32u*(1u+m[3]);}
uint ridgeBank(uint bank){return endpointBank(2u)+bank*(1u+5u*cs[0]);}
uint ca(uint i){return 32u+32u*i;}
uvec2 inputPair(uint at){return uvec2(inputWords[at],inputWords[at+1u]);}
vec2 inputReal(uint at){return ff_from_f64_bits(inputPair(at));}
bool validCanonicalFrame(){
 uint available=inputWords[12],cap=inputWords[3];
 if(inputWords[0]!=1u||inputWords[1]!=0u||inputWords[2]>cap||cap!=(uint(inputWords.length())-32u)/32u||
    inputWords[2]>m[4]||available==0u||available>8u||
    any(notEqual(inputPair(8u),pairM(10u)))||any(notEqual(inputPair(10u),pairM(12u)))||
    any(notEqual(inputPair(6u),inputPair(16u)))||
    (inputWords[13]|inputWords[14]|inputWords[15])!=0u)return false;
 for(uint j=0u;j<8u;++j){
  uvec2 q=inputPair(16u+2u*j);
  if(j>=available){if(any(notEqual(q,uvec2(0u))))return false;}
  else if(all(equal(q,uvec2(0u)))||(j!=0u&&any(notEqual(plusOne(q),inputPair(14u+2u*j)))))return false;
 }
 return true;
}
bool boundCanonicalFrame(){
 uint at=endpointBank(m[1]);
 return all(equal(inputPair(4u),uvec2(cs[at+4u],cs[at+5u])))&&
  lineageCounterNext(cs[at+6u],cs[at+7u],inputWords[6],inputWords[7]);
}
uint inputDepth(uint i){return (inputWords[ca(i)+8u]>>8u)&255u;}
bool validCanonicalRecord(uint i){
 uint at=ca(i),word=inputWords[at+8u],bank=word&255u,depth=inputDepth(i);
 uint expected=bank==0u?1u:(bank<=2u||bank==5u?2u:(bank==3u||bank==6u?4u:8u));
 if(bank>7u||depth!=expected||depth>inputWords[12]||depth>post[74]||
    inputWords[at+6u]>=m[4]||(inputWords[at+9u]|inputWords[at+10u]|inputWords[at+11u]|
    inputWords[at+30u]|inputWords[at+31u])!=0u)return false;
 uint spatial=inputWords[at+7u];
 if((spatial&0x80000000u)!=0u){uint a=spatial&127u,b=(spatial>>7u)&127u,c=(spatial>>14u)&127u;
  if(a==0u||a>post[83]||b>post[83]||c>post[83])return false;
 }else{uint coarse=spatial&511u,fine=(spatial>>9u)&2047u;
  if(coarse>post[75]||fine>post[75]*4u||(coarse==0u&&fine!=0u))return false;}
 for(uint family=0u;family<3u;++family){
  uint s=at+12u+6u*family,f=inputWords[s];
  if(f==0u){for(uint k=1u;k<6u;++k)if(inputWords[s+k]!=0u)return false;continue;}
  uint d=2u<<family,bp=inputWords[s+3u];vec2 ratio=inputReal(s+4u);
  if(bank!=0u||(f&65535u)!=((d<<8u)|(5u+family))||d>inputWords[12]||d>post[74]||
     inputWords[s+1u]>=post[32]||inputWords[s+2u]>=post[33]||(bp&65535u)>511u||
     (bp>>16u)>=2u*d||!finiteD(ratio)||ff_le(ratio,vec2(1.0,0.0)))return false;
 }
 return finiteD(inputReal(at))&&finiteD(inputReal(at+2u))&&finiteD(inputReal(at+4u));
}
void retainMeasurement(uint target,uint match){
 uint outAt=endpointBank(1u-m[1])+32u+32u*target;
 for(uint k=0u;k<32u;++k)cs[outAt+k]=match==0xffffffffu?0u:inputWords[ca(match)+k];
}
bool learnedRidge(uint candidate){
 uint base=ridgeBank(1u-m[1]);vec2 f=inputReal(ca(candidate)+2u);
 vec2 tolerance=ff_from_f64_bits(uvec2(cs[2],cs[3]));
 for(uint j=0u;j<cs[base];++j){uint at=base+1u+5u*j;
  if(cs[at+2u]>=cs[1]&&ff_le(ff_abs(ff_sub(ff_from_f64_bits(uvec2(cs[at],cs[at+1u])),f)),tolerance))return true;}
 return false;
}
#endif
)glsl";
constexpr const char* ridgeBroadBody=R"glsl(
void main(){
 uint i=indexOf();if(m[0]!=0u||m[2]!=2u||i>=m[19])return;
 uint base=m[7]+2u*m[4];vec2 d=policyDelay(i),f=inputReal(ca(i)+2u);
 vec2 tolerance=ff_from_f64_bits(uvec2(cs[2],cs[3])),separation=ff_from_f64_bits(uvec2(cs[4],cs[5]));
 s[base+i]=0u;
 for(uint j=0u;j<m[19];++j)
  if(ff_le(ff_abs(ff_sub(f,inputReal(ca(j)+2u))),tolerance)&&ff_ge(ff_abs(ff_sub(d,policyDelay(j))),separation)){
   s[base+i]=1u;break;
  }
}
)glsl";
constexpr const char* ridgeUpdateBody=R"glsl(
shared uint skip[128];shared vec2 distances[128];shared uint choices[128];
void main(){
 if(m[0]!=0u||m[2]!=2u)return;
 uint lane=gl_LocalInvocationID.x,base=ridgeBank(1u-m[1]),flags=m[7]+2u*m[4];
 vec2 tolerance=ff_from_f64_bits(uvec2(cs[2],cs[3]));
 for(uint j=lane;j<cs[base];j+=128u)cs[base+5u+5u*j]=0u;
 memoryBarrierBuffer();barrier();
 for(uint i=0u;i<m[19];++i){
  if(s[flags+i]==0u)continue;
  vec2 f=inputReal(ca(i)+2u);uint seen=0u;
  for(uint j=lane;j<i;j+=128u)if(s[flags+j]==2u&&ff_le(ff_abs(ff_sub(inputReal(ca(j)+2u),f)),tolerance)){seen=1u;break;}
  skip[lane]=seen;vec2 best=ff_pos_inf();uint nearest=0xffffffffu;
  for(uint j=lane;j<cs[base];j+=128u){uint at=base+1u+5u*j;
   vec2 distance=ff_abs(ff_sub(ff_from_f64_bits(uvec2(cs[at],cs[at+1u])),f));
   if(ff_le(distance,tolerance)&&ff_lt(distance,best)){nearest=j;best=distance;}}
  choices[lane]=nearest;distances[lane]=best;barrier();
  for(uint width=64u;width>0u;width>>=1u){if(lane<width){uint other=lane+width;skip[lane]|=skip[other];
   if(ff_lt(distances[other],distances[lane])||(ff_eq(distances[other],distances[lane])&&choices[other]<choices[lane])){
    choices[lane]=choices[other];distances[lane]=distances[other];}}
   barrier();}
  if(lane==0u&&skip[0]==0u){
   s[flags+i]=2u;uint j=choices[0];
   if(j==0xffffffffu&&cs[base]>=cs[0])reject(328u);
   else{
    if(j==0xffffffffu){j=cs[base]++;uint at=base+1u+5u*j;uvec2 bits=f64_bits_from_ff(f);
     cs[at]=bits.x;cs[at+1u]=bits.y;cs[at+2u]=1u;}
    else{uint at=base+1u+5u*j;
     vec2 cur=ff_from_f64_bits(uvec2(cs[at],cs[at+1u]));
     vec2 next=ff_add(ff_mul(vec2(0.800000011920929,-1.1920928955078125e-08),cur),ff_mul(vec2(0.20000000298023224,-2.9802322387695312e-09),f));
     uvec2 bits=f64_bits_from_ff(next);cs[at]=bits.x;cs[at+1u]=bits.y;
     if(cs[at+2u]!=0xffffffffu)cs[at+2u]++;}
    uint at=base+1u+5u*j;cs[at+3u]=0u;cs[at+4u]=1u;
   }
  }
  memoryBarrierBuffer();barrier();if(m[0]!=0u)return;
 }
 if(lane==0u){uint retained=0u;
  for(uint j=0u;j<cs[base];++j){uint at=base+1u+5u*j;
   if(cs[at+4u]==0u&&++cs[at+3u]>=4u){cs[at+2u]--;cs[at+3u]=0u;}
   if(cs[at+2u]!=0u){for(uint k=0u;k<5u;++k)cs[base+1u+5u*retained+k]=cs[at+k];++retained;}}
  cs[base]=retained;
 }
}
)glsl";
