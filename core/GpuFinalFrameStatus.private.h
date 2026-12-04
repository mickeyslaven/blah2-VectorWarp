// One invocation immediately before association. A failure becomes the sticky
// candidate header error which the tracker checks before touching pending state.
#pragma once
namespace gpu_final_frame {
inline constexpr char shader[]=R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Reference {uint r[];};
layout(binding=1) readonly buffer Resident {uint s[];};
layout(binding=2) readonly buffer Native {uint n[];};
layout(binding=3) readonly buffer Post {uint t[];};
layout(binding=4) readonly buffer Eligibility {uint e[];};
layout(binding=5) buffer Candidates {uint d[];};
layout(binding=6) readonly buffer Control {uint p[];};
uint checkStatus(){
 for(uint i=0u;i<16u;++i)if(e[4u+i]!=p[i])return 761u;
 uint available=p[16],raw=p[17],streak=e[2],mask=e[0];
 uint ready=(available>=2u?1u:0u)|(available>=4u?2u:0u)|(available==8u?4u:0u);
 if(available==0u||available>8u||raw!=ready||e[3]!=0u||e[1]>1u||streak>available||
    (e[1]!=0u)!=(streak!=0u)||mask!=((streak>=2u?1u:0u)|(streak>=4u?2u:0u)|(streak==8u?4u:0u))||
    (mask & ~raw)!=0u||e[20]>4096u||((mask==0u)!=(e[20]==0u)))return 762u;
 uint samples=p[18],channels=p[19],live=p[20],cells=p[21],capacity=p[22],blocks=p[23],refs=r[18];
 bool array=p[24]!=0u,analyzed=r[1]!=0u;
 if(r[0]!=0u||r[1]>1u||(!array&&analyzed)||r[2]!=(analyzed?r[28]:0u)||r[3]!=(analyzed?refs*refs:0u)||
  r[4]!=(analyzed?r[22]*refs:0u)||r[5]!=samples||r[6]!=(array?samples:0u)||r[7]!=(array?r[29]:0u)||
  r[8]!=0u||r[9]!=0u||r[10]!=1u||r[11]!=(analyzed?p[25]:0u)||r[12]!=(analyzed?refs*refs:0u))return 763u;
 if(s[0]!=0u||s[1]!=samples||s[2]!=live||s[3]!=channels*samples||s[4]!=channels*live||
  s[5]!=channels*live||s[6]!=channels*cells||s[7]!=cells)return 764u;
 if(n[0]!=0u||n[4]!=blocks||n[12]!=1u||n[11]!=0u||capacity==0u)return 765u;
 for(uint b=0u;b<8u;++b){
  uint i=16u*(b+1u),first=b*capacity;
  if(first>=channels){for(uint j=0u;j<16u;++j)if(n[i+j]!=0u)return 766u;continue;}
  uint a=min(capacity,channels-first);
  if(n[i]!=0u||n[i+5u]!=a*blocks||n[i+6u]!=a*samples||n[i+7u]!=a*samples||
   n[i+8u]!=2u*a||n[i+9u]!=2u*a||n[i+10u]!=a*samples||n[i+11u]!=a)return 767u;
 }
 uint passes=p[26],beams=p[27],tiles=(cells+127u)/128u;
 if(t[0]!=0u||t[1]!=cells||t[2]!=cells||t[3]!=cells||t[4]!=cells*passes||
  t[5]!=p[28]*passes||t[6]>t[4]||t[7]!=t[6]||t[8]>t[7]||t[9]!=t[8]||
  t[10]>t[9]||t[11]>t[9]-t[10]||t[11]>cells||t[12]!=cells||t[13]!=t[11]||
  t[15]!=(beams!=0u?t[11]:0u)||t[16]!=0u||t[17]!=0u||t[18]!=p[29]||t[19]!=p[30]||
  t[20]!=1u||t[21]!=p[31]||t[22]!=p[32]||t[23]!=tiles||t[24]!=tiles||t[25]!=cells||
  t[26]!=1u||t[27]!=8u||t[28]!=(available==8u?1u:0u)||t[29]!=p[33]||t[30]!=p[34]||
  t[31]!=beams||min(8u,t[79])!=available)return 768u;
 return 0u;
}
void main(){if(gl_GlobalInvocationID.x!=0u)return;uint code=checkStatus();if(code!=0u)atomicCompSwap(d[1],0u,code);}
)glsl";
}
