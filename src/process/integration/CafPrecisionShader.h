#pragma once
#include <string>
namespace blah2::integration::caf_ring_trial::precision {
inline const char* source(bool pair) {
  return pair?R"glslPAIR(#version 450
#define PAIR_MODE 1
#extension GL_EXT_spirv_intrinsics : require
spirv_execution_mode(extensions=["SPV_KHR_float_controls"], capabilities=[4467], 4462, 32);
spirv_execution_mode(extensions=["SPV_KHR_float_controls"], capabilities=[4466], 4461, 32);
// Offline qualification only. Bindings and logical addresses mirror ProjectionRequest.
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Meta { uint m[]; };
layout(binding=1) readonly buffer WeightWords {uint weights[];};
layout(binding=3) readonly buffer NativeHistory {uvec2 nativeBits[];};
layout(binding=2) writeonly buffer OutputWords { uint o[]; };
layout(push_constant) uniform Dimensions { uint count,channels,pointBase,weightBase,nativeStride; } p;
#if PAIR_MODE
#define Scalar vec2
precise vec2 twoSum(float a,float b) {
  precise float t=a+b,v=t-a,err=(a-(t-v))+(b-v);
  return vec2(t,err);
}
precise vec2 plus_(vec2 a,vec2 b) {
  precise vec2 h=twoSum(a.x,b.x),l=twoSum(a.y,b.y),u=twoSum(h.y,l.x),v=twoSum(h.x,u.x);
  return twoSum(v.x,(v.y+u.y)+l.y);
}
precise vec2 times_(vec2 a,vec2 b) {
  // Restrict nonzero high factors to unbiased exponents [-40,40].
  // Their source quanta are >= 2^-63, and every correction product
  // has nonzero quantum >= 2^-126; 4097 * either operand is finite.
  uint ax=floatBitsToUint(a.x)&0x7fffffffu,bx=floatBitsToUint(b.x)&0x7fffffffu;
  const uint lower=87u<<23,upper=168u<<23;
  if(ax>=0x7f800000u || bx>=0x7f800000u ||
     (ax!=0u && bx!=0u && (ax<lower || ax>=upper || bx<lower || bx>=upper)))
    return vec2(uintBitsToFloat(0x7fc00000u),0.);
  precise float h=a.x*b.x,res=0.;
  if(ax!=0u && bx!=0u){
    precise float ca=4097.*a.x, cb=4097.*b.x;
    precise float ah=ca-(ca-a.x), al=a.x-ah, bh=cb-(cb-b.x), bl=b.x-bh;
    precise float e1=h-ah*bh, e2=e1-al*bh, e3=e2-ah*bl;
    res=al*bl-e3;
  }
  precise vec2 cross=twoSum(a.x*b.y,a.y*b.x);
  return plus_(vec2(h,res),plus_(cross,vec2(a.y*b.y,0.)));
}
vec2 readScalar(uint at){return vec2(uintBitsToFloat(m[at]),uintBitsToFloat(m[at+1u]));}

bool finite_(vec2 a){return !any(isnan(a)) && !any(isinf(a));}
#else
#define Scalar float
precise float plus_(float a,float b){precise float c=a+b;return c;}
precise float times_(float a,float b){precise float c=a*b;return c;}
float readScalar(uint at){return uintBitsToFloat(m[at]);}

bool finite_(float a){return !isnan(a) && !isinf(a);}
#endif
struct C { Scalar r,i; };
C zero_(){return C(Scalar(0.),Scalar(0.));}
C add_(C a,C b){return C(plus_(a.r,b.r),plus_(a.i,b.i));}
C mul_(C a,C b){return C(plus_(times_(a.r,b.r),-times_(a.i,b.i)),plus_(times_(a.r,b.i),times_(a.i,b.r)));}
C coeff(uint at){return C(readScalar(at),readScalar(at+2u));}
float sourceHi(uint bits){
  uint magnitude=bits&0x7fffffffu;
  if(magnitude!=0u&&magnitude<0x00800000u)return uintBitsToFloat(0x7fc00000u);
  return uintBitsToFloat(bits);
}
C nativeSample(uint at){
  uvec2 bits=nativeBits[at];
#if PAIR_MODE
  return C(vec2(sourceHi(bits.x),0.0),vec2(sourceHi(bits.y),0.0));
#else
  return C(sourceHi(bits.x),sourceHi(bits.y));
#endif
}
C weight(uint at){
  at*=4u;
#if PAIR_MODE
  return C(vec2(uintBitsToFloat(weights[at]),uintBitsToFloat(weights[at+1u])),
           vec2(uintBitsToFloat(weights[at+2u]),uintBitsToFloat(weights[at+3u])));
#else
  return C(uintBitsToFloat(weights[at]),uintBitsToFloat(weights[at+2u]));
#endif
}
bool finiteC(C a){return finite_(a.r) && finite_(a.i);}
// Return low/high IEEE binary64 words for round-to-nearest-even(double(a)+double(b))
// using only uint32 operations. All finite binary32 inputs, including subnormals,
// have exact normal binary64 images. Exceptional pairs take the ordinary repair.
uvec2 addLow(uvec2 x,uint y) { uint lo=x.x+y;return uvec2(lo,x.y+uint(lo<x.x)); }
uvec2 subLow(uvec2 x,uint y) { return uvec2(x.x-y,x.y-uint(x.x<y)); }
uvec2 left64(uvec2 v,uint n) {
  if(n==0u)return v;
  if(n<32u)return uvec2(v.x<<n,(v.y<<n)|(v.x>>(32u-n)));
  return uvec2(0u,v.x<<(n-32u));
}
uvec2 normalized64(uvec2 magnitude,int unit,uint sign) {
  if((magnitude.x|magnitude.y)==0u)return uvec2(0u,0u);
  int k=magnitude.y!=0u?32+findMSB(magnitude.y):findMSB(magnitude.x);
  uvec2 mantissa=k<=52?left64(magnitude,uint(52-k)):
      uvec2((magnitude.y<<31u)|(magnitude.x>>1u),magnitude.y>>1u);
  return uvec2(mantissa.x,sign|(uint(unit+k+1023)<<20u)|(mantissa.y&0xfffffu));
}
void unpackFloatMagnitude(uint bits,out uint significand,out int exponent) {
  uint e=(bits>>23u)&255u;significand=bits&0x7fffffu;
  if(e!=0u){significand|=0x800000u;exponent=int(e)-127;return;}
  int top=findMSB(significand);
  significand<<=uint(23-top);exponent=top-149;
}
uvec2 pairOutput(uint a,uint b) {
  uint am=a&0x7fffffffu,bm=b&0x7fffffffu;
  if(am<bm){uint tmp=a;a=b;b=tmp;tmp=am;am=bm;bm=tmp;}
  uint sign=a&0x80000000u;
  if(am>=0x7f800000u)return uvec2(0u,0x7ff80000u);
  if(am==0u)return uvec2(0u,a&b&0x80000000u);
  uint big;int ea;unpackFloatMagnitude(a,big,ea);
  if(bm==0u)return normalized64(uvec2(big,0u),ea-23,sign);
  uint small;int eb;unpackFloatMagnitude(b,small,eb);
  uint gap=uint(ea-eb);bool subtract=((a^b)&0x80000000u)!=0u;
  // All significant bits fit into 53 bits at exponent of the small operand.
  if(gap<=29u) {
    uvec2 wide=left64(uvec2(big,0u),gap);
    return normalized64(subtract?subLow(wide,small):addLow(wide,small),eb-23,sign);
  }
  // Below an exact power of two the next binary64 is half as far away.
  uint extra=(subtract && big==0x800000u)?30u:29u;
  uint discarded=gap-extra;
  uint rounded=small;
  if(discarded>24u)rounded=0u;
  else if(discarded!=0u) {
    uint halfway=1u<<(discarded-1u),rest=small&((1u<<discarded)-1u);
    rounded=small>>discarded;
    if(rest>halfway || (rest==halfway && (rounded&1u)!=0u))++rounded;
  }
  uvec2 wide=left64(uvec2(big,0u),extra);
  return normalized64(subtract?subLow(wide,rounded):addLow(wide,rounded),ea-23-int(extra),sign);
}

void main() {
 uint at=(gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x)*128u+gl_LocalInvocationID.x;
 if(at>=p.count)return;
 uint word=m[(p.pointBase&0x7fffffffu)+at], profile=(word&16383u)*72u;
 uint base=m[profile],stride=m[profile+1u],taps=m[profile+2u];
 int column=int((word>>14u)&511u),first=int(m[profile+3u]);uint weightBase=word>>23u,repair=0u;
 C value=zero_();
 for(uint ch=0u;ch<p.channels;++ch){
   C v=zero_();
   if(taps==0u)v=nativeSample(base+ch*stride+uint(column)*p.nativeStride);
   else for(uint tap=0u;tap<16u;++tap){
     C z=nativeSample(base+ch*stride+uint(column+first+int(tap))*p.nativeStride);
     if(!finiteC(z))repair=1u;
     v=add_(v,mul_(z,coeff(profile+8u+tap*4u)));
   }
   if(!finiteC(v))repair=1u;
   value=add_(value,mul_(weight(weightBase+ch),v));if(!finiteC(value))repair=1u;
 }
 C z=mul_(value,coeff(profile+4u));if(!finiteC(z))repair=1u;
#if PAIR_MODE
 uvec2 re=pairOutput(floatBitsToUint(z.r.x),floatBitsToUint(z.r.y));
 uvec2 im=pairOutput(floatBitsToUint(z.i.x),floatBitsToUint(z.i.y));
#else
 uint realWord=floatBitsToUint(z.r), imagWord=floatBitsToUint(z.i);
 // Widen a single value including its zero sign, independently of the
 // IEEE-754 addition rule for opposite signed zeros.
 uvec2 re=pairOutput(realWord,realWord&0x80000000u);
 uvec2 im=pairOutput(imagWord,imagWord&0x80000000u);
#endif
 uint off=at*6u;o[off]=re.x;o[off+1]=re.y;o[off+2]=im.x;o[off+3]=im.y;
 o[off+4]=repair;o[off+5]=0u;
}
)glslPAIR":R"glslFP(#version 450
#define PAIR_MODE 0
#extension GL_EXT_spirv_intrinsics : require
spirv_execution_mode(extensions=["SPV_KHR_float_controls"], capabilities=[4467], 4462, 32);
spirv_execution_mode(extensions=["SPV_KHR_float_controls"], capabilities=[4466], 4461, 32);
// Offline qualification only. Bindings and logical addresses mirror ProjectionRequest.
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Meta { uint m[]; };
layout(binding=1) readonly buffer WeightWords {uint weights[];};
layout(binding=3) readonly buffer NativeHistory {uvec2 nativeBits[];};
layout(binding=2) writeonly buffer OutputWords { uint o[]; };
layout(push_constant) uniform Dimensions { uint count,channels,pointBase,weightBase,nativeStride; } p;
#if PAIR_MODE
#define Scalar vec2
precise vec2 twoSum(float a,float b) {
  precise float t=a+b,v=t-a,err=(a-(t-v))+(b-v);
  return vec2(t,err);
}
precise vec2 plus_(vec2 a,vec2 b) {
  precise vec2 h=twoSum(a.x,b.x),l=twoSum(a.y,b.y),u=twoSum(h.y,l.x),v=twoSum(h.x,u.x);
  return twoSum(v.x,(v.y+u.y)+l.y);
}
precise vec2 times_(vec2 a,vec2 b) {
  // Restrict nonzero high factors to unbiased exponents [-40,40].
  // Their source quanta are >= 2^-63, and every correction product
  // has nonzero quantum >= 2^-126; 4097 * either operand is finite.
  uint ax=floatBitsToUint(a.x)&0x7fffffffu,bx=floatBitsToUint(b.x)&0x7fffffffu;
  const uint lower=87u<<23,upper=168u<<23;
  if(ax>=0x7f800000u || bx>=0x7f800000u ||
     (ax!=0u && bx!=0u && (ax<lower || ax>=upper || bx<lower || bx>=upper)))
    return vec2(uintBitsToFloat(0x7fc00000u),0.);
  precise float h=a.x*b.x,res=0.;
  if(ax!=0u && bx!=0u){
    precise float ca=4097.*a.x, cb=4097.*b.x;
    precise float ah=ca-(ca-a.x), al=a.x-ah, bh=cb-(cb-b.x), bl=b.x-bh;
    precise float e1=h-ah*bh, e2=e1-al*bh, e3=e2-ah*bl;
    res=al*bl-e3;
  }
  precise vec2 cross=twoSum(a.x*b.y,a.y*b.x);
  return plus_(vec2(h,res),plus_(cross,vec2(a.y*b.y,0.)));
}
vec2 readScalar(uint at){return vec2(uintBitsToFloat(m[at]),uintBitsToFloat(m[at+1u]));}

bool finite_(vec2 a){return !any(isnan(a)) && !any(isinf(a));}
#else
#define Scalar float
precise float plus_(float a,float b){precise float c=a+b;return c;}
precise float times_(float a,float b){precise float c=a*b;return c;}
float readScalar(uint at){return uintBitsToFloat(m[at]);}

bool finite_(float a){return !isnan(a) && !isinf(a);}
#endif
struct C { Scalar r,i; };
C zero_(){return C(Scalar(0.),Scalar(0.));}
C add_(C a,C b){return C(plus_(a.r,b.r),plus_(a.i,b.i));}
C mul_(C a,C b){return C(plus_(times_(a.r,b.r),-times_(a.i,b.i)),plus_(times_(a.r,b.i),times_(a.i,b.r)));}
C coeff(uint at){return C(readScalar(at),readScalar(at+2u));}
float sourceHi(uint bits){
  uint magnitude=bits&0x7fffffffu;
  if(magnitude!=0u&&magnitude<0x00800000u)return uintBitsToFloat(0x7fc00000u);
  return uintBitsToFloat(bits);
}
C nativeSample(uint at){
  uvec2 bits=nativeBits[at];
#if PAIR_MODE
  return C(vec2(sourceHi(bits.x),0.0),vec2(sourceHi(bits.y),0.0));
#else
  return C(sourceHi(bits.x),sourceHi(bits.y));
#endif
}
C weight(uint at){
  at*=4u;
#if PAIR_MODE
  return C(vec2(uintBitsToFloat(weights[at]),uintBitsToFloat(weights[at+1u])),
           vec2(uintBitsToFloat(weights[at+2u]),uintBitsToFloat(weights[at+3u])));
#else
  return C(uintBitsToFloat(weights[at]),uintBitsToFloat(weights[at+2u]));
#endif
}
bool finiteC(C a){return finite_(a.r) && finite_(a.i);}
// Return low/high IEEE binary64 words for round-to-nearest-even(double(a)+double(b))
// using only uint32 operations. All finite binary32 inputs, including subnormals,
// have exact normal binary64 images. Exceptional pairs take the ordinary repair.
uvec2 addLow(uvec2 x,uint y) { uint lo=x.x+y;return uvec2(lo,x.y+uint(lo<x.x)); }
uvec2 subLow(uvec2 x,uint y) { return uvec2(x.x-y,x.y-uint(x.x<y)); }
uvec2 left64(uvec2 v,uint n) {
  if(n==0u)return v;
  if(n<32u)return uvec2(v.x<<n,(v.y<<n)|(v.x>>(32u-n)));
  return uvec2(0u,v.x<<(n-32u));
}
uvec2 normalized64(uvec2 magnitude,int unit,uint sign) {
  if((magnitude.x|magnitude.y)==0u)return uvec2(0u,0u);
  int k=magnitude.y!=0u?32+findMSB(magnitude.y):findMSB(magnitude.x);
  uvec2 mantissa=k<=52?left64(magnitude,uint(52-k)):
      uvec2((magnitude.y<<31u)|(magnitude.x>>1u),magnitude.y>>1u);
  return uvec2(mantissa.x,sign|(uint(unit+k+1023)<<20u)|(mantissa.y&0xfffffu));
}
void unpackFloatMagnitude(uint bits,out uint significand,out int exponent) {
  uint e=(bits>>23u)&255u;significand=bits&0x7fffffu;
  if(e!=0u){significand|=0x800000u;exponent=int(e)-127;return;}
  int top=findMSB(significand);
  significand<<=uint(23-top);exponent=top-149;
}
uvec2 pairOutput(uint a,uint b) {
  uint am=a&0x7fffffffu,bm=b&0x7fffffffu;
  if(am<bm){uint tmp=a;a=b;b=tmp;tmp=am;am=bm;bm=tmp;}
  uint sign=a&0x80000000u;
  if(am>=0x7f800000u)return uvec2(0u,0x7ff80000u);
  if(am==0u)return uvec2(0u,a&b&0x80000000u);
  uint big;int ea;unpackFloatMagnitude(a,big,ea);
  if(bm==0u)return normalized64(uvec2(big,0u),ea-23,sign);
  uint small;int eb;unpackFloatMagnitude(b,small,eb);
  uint gap=uint(ea-eb);bool subtract=((a^b)&0x80000000u)!=0u;
  // All significant bits fit into 53 bits at exponent of the small operand.
  if(gap<=29u) {
    uvec2 wide=left64(uvec2(big,0u),gap);
    return normalized64(subtract?subLow(wide,small):addLow(wide,small),eb-23,sign);
  }
  // Below an exact power of two the next binary64 is half as far away.
  uint extra=(subtract && big==0x800000u)?30u:29u;
  uint discarded=gap-extra;
  uint rounded=small;
  if(discarded>24u)rounded=0u;
  else if(discarded!=0u) {
    uint halfway=1u<<(discarded-1u),rest=small&((1u<<discarded)-1u);
    rounded=small>>discarded;
    if(rest>halfway || (rest==halfway && (rounded&1u)!=0u))++rounded;
  }
  uvec2 wide=left64(uvec2(big,0u),extra);
  return normalized64(subtract?subLow(wide,rounded):addLow(wide,rounded),ea-23-int(extra),sign);
}

void main() {
 uint at=(gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x)*128u+gl_LocalInvocationID.x;
 if(at>=p.count)return;
 uint word=m[(p.pointBase&0x7fffffffu)+at], profile=(word&16383u)*72u;
 uint base=m[profile],stride=m[profile+1u],taps=m[profile+2u];
 int column=int((word>>14u)&511u),first=int(m[profile+3u]);uint weightBase=word>>23u,repair=0u;
 C value=zero_();
 for(uint ch=0u;ch<p.channels;++ch){
   C v=zero_();
   if(taps==0u)v=nativeSample(base+ch*stride+uint(column)*p.nativeStride);
   else for(uint tap=0u;tap<16u;++tap){
     C z=nativeSample(base+ch*stride+uint(column+first+int(tap))*p.nativeStride);
     if(!finiteC(z))repair=1u;
     v=add_(v,mul_(z,coeff(profile+8u+tap*4u)));
   }
   if(!finiteC(v))repair=1u;
   value=add_(value,mul_(weight(weightBase+ch),v));if(!finiteC(value))repair=1u;
 }
 C z=mul_(value,coeff(profile+4u));if(!finiteC(z))repair=1u;
#if PAIR_MODE
 uvec2 re=pairOutput(floatBitsToUint(z.r.x),floatBitsToUint(z.r.y));
 uvec2 im=pairOutput(floatBitsToUint(z.i.x),floatBitsToUint(z.i.y));
#else
 uint realWord=floatBitsToUint(z.r), imagWord=floatBitsToUint(z.i);
 // Widen a single value including its zero sign, independently of the
 // IEEE-754 addition rule for opposite signed zeros.
 uvec2 re=pairOutput(realWord,realWord&0x80000000u);
 uvec2 im=pairOutput(imagWord,imagWord&0x80000000u);
#endif
 uint off=at*6u;o[off]=re.x;o[off+1]=re.y;o[off+2]=im.x;o[off+3]=im.y;
 o[off+4]=repair;o[off+5]=0u;
}
)glslFP";
}
}
