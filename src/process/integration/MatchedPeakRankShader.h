#pragma once
#include <string>
#include "../../../core/FloatFloatShader.h"
namespace blah2::integration::matched_cfar {
inline const std::string rankShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=64) in;
struct Peak { uvec2 ratio; uint cell,valid; };
layout(std430,binding=0) readonly buffer Maxima { uint m[]; };
layout(std430,binding=1) readonly buffer Axes { uvec2 axes[]; };
layout(std430,binding=2) buffer ListA { Peak a[]; };
layout(std430,binding=3) buffer ListB { Peak b[]; };
layout(std430,binding=4) buffer Result { uint total,error,resolvedCount; };
layout(std430,binding=5) readonly buffer ProducerStamp { uint produced[]; };
layout(std430,binding=6) readonly buffer FrameStamp { uint expected[]; };
layout(std430,binding=7) buffer Ordered { Peak ordered[]; };
layout(std430,binding=8) readonly buffer Eligibility {uint availability[];};
layout(push_constant) uniform Shape {
 uint rows,columns,base,words,guard,training,rowLimit,keep;
 int minDelay; uint selected; uvec2 minDoppler;
 uint stage,padded,span,step,fromB,prior,groupRows,groupsX,deviceLimit,fastFp32;
} p;
)glsl") + float_float::glsl + R"glsl(
bool better(Peak x,Peak y) {
 if(x.valid!=y.valid) return x.valid>y.valid;
 if(x.ratio!=y.ratio) return f64_bits_gt(x.ratio,y.ratio);
 return x.cell<y.cell;
}
vec2 powerFF(uint cell,out bool validOut) {
 uint off=p.base+cell*p.words;
 bool valid;
 if(p.words==4u) {
   if(m[off+3u]>1u) atomicOr(error,1u);
   valid=m[off+3u]!=0u;
   validOut=valid;
   if(!valid) return vec2(-1.0,0.0);
   vec2 re=vec2(uintBitsToFloat(m[off]),0.0), im=vec2(uintBitsToFloat(m[off+1u]),0.0);
   vec2 z=ff_add(ff_mul(re,re),ff_mul(im,im));
   if(!ff_finite(z)) atomicOr(error,1u);
   return z;
 } else if(p.words==5u) {
   if(m[off+4u]>1u) atomicOr(error,1u); valid=m[off+4u]!=0u;
 } else if(p.words==8u) {
   if((m[off+7u]&0x80000000u)!=0u) atomicOr(error,1u);
   valid=m[off+6]!=0xffffffffu;
 } else {
   if(m[off+12u]>1u || m[off+13u]!=0u) atomicOr(error,1u);
   valid=m[off+12u]!=0u;
 }
 validOut=valid;
 if(!valid) return vec2(-1.0,0.0);
 vec2 re=ff_from_f64_bits(uvec2(m[off],m[off+1u]));
 vec2 im=ff_from_f64_bits(uvec2(m[off+2u],m[off+3u]));
 vec2 z=ff_add(ff_mul(re,re),ff_mul(im,im));
 if(!ff_finite(z)) atomicOr(error,1u);
 return z;
}
float power32(uint cell,out bool validOut) {
 uint off=p.base+cell*p.words;
 bool valid;
 if(p.words==4u) {
   if(m[off+3u]>1u) atomicOr(error,1u);
   valid=m[off+3u]!=0u;
   validOut=valid;
   if(!valid) return -1.0;
   float re=uintBitsToFloat(m[off]), im=uintBitsToFloat(m[off+1u]);
   float z=re*re+im*im;
   if(isnan(z)||isinf(z)) atomicOr(error,1u);
   return z;
 } else if(p.words==5u) {
   if(m[off+4u]>1u) atomicOr(error,1u); valid=m[off+4u]!=0u;
 } else if(p.words==8u) {
   if((m[off+7u]&0x80000000u)!=0u) atomicOr(error,1u);
   valid=m[off+6]!=0xffffffffu;
 } else {
   if(m[off+12u]>1u || m[off+13u]!=0u) atomicOr(error,1u);
   valid=m[off+12u]!=0u;
 }
 validOut=valid;
 if(!valid) return -1.0;
 float re=f32_from_f64_bits(uvec2(m[off],m[off+1u]));
 float im=f32_from_f64_bits(uvec2(m[off+2u],m[off+3u]));
 float z=re*re+im*im;
 if(isnan(z)||isinf(z)) atomicOr(error,1u);
 return z;
}
Peak score32(uint col,uint row) {
 uint cell=row*p.columns+col; Peak none=Peak(uvec2(0u),cell,0u);
 if(col>=p.columns) return none;
 bool cv=false; float cut=power32(cell,cv);
 if(!cv || !(cut>0.0)) return none;
 float delayAx=f32_from_f64_bits(axes[col]);
 float doppAx=abs(f32_from_f64_bits(axes[p.columns+row]));
 if(delayAx<float(p.minDelay) || doppAx<f32_from_f64_bits(p.minDoppler)) return none;
 bool nv=false;
 if(col>0u) { float v=power32(cell-1u,nv); if(nv && v>=cut) return none; }
 if(col+1u<p.columns) { float v=power32(cell+1u,nv); if(nv && v>cut) return none; }
 if(row>0u) { float v=power32(cell-p.columns,nv); if(nv && v>=cut) return none; }
 if(row+1u<p.rows) { float v=power32(cell+p.columns,nv); if(nv && v>cut) return none; }
 int radius=int(p.guard+p.training); float sum=0.0; uint count=0u;
 for(int c=max(0,int(col)-radius);c<=min(int(p.columns)-1,int(col)+radius);++c) {
   if(abs(c-int(col))<=int(p.guard)) continue;
   float z=power32(row*p.columns+uint(c),nv); if(nv && z>=0.0) {sum+=z; ++count;}
 }
 if(count==0u) return none;
 float t=f32_from_f64_bits(axes[p.columns+p.rows+count])*(sum/float(count));
 if(isnan(t)||isinf(t)) return none;
 uvec2 largest=uvec2(0xffffffffu,0x7fefffffu);
 uvec2 ratioBits=t>0.0?f64_bits_from_f32(cut/t):largest;
 if(!f64_bits_finite(ratioBits)) ratioBits=largest;
 return Peak(ratioBits,cell,1u);
}
Peak score(uint col,uint row) {
 if(p.fastFp32!=0u) return score32(col,row);
 uint cell=row*p.columns+col; Peak none=Peak(uvec2(0u),cell,0u);
 if(col>=p.columns) return none;
 bool cv=false; vec2 cut=powerFF(cell,cv);
 if(!cv || !(cut.x>0.0)) return none;
 vec2 delayAx=ff_from_f64_bits(axes[col]);
 vec2 doppAx=ff_abs(ff_from_f64_bits(axes[p.columns+row]));
 if(ff_lt(delayAx,ff_from_i32(p.minDelay)) || ff_lt(doppAx,ff_from_f64_bits(p.minDoppler))) return none;
 bool nv=false;
 if(col>0u) { vec2 v=powerFF(cell-1u,nv); if(nv && ff_ge(v,cut)) return none; }
 if(col+1u<p.columns) { vec2 v=powerFF(cell+1u,nv); if(nv && ff_gt(v,cut)) return none; }
 if(row>0u) { vec2 v=powerFF(cell-p.columns,nv); if(nv && ff_ge(v,cut)) return none; }
 if(row+1u<p.rows) { vec2 v=powerFF(cell+p.columns,nv); if(nv && ff_gt(v,cut)) return none; }
 int radius=int(p.guard+p.training); vec2 sum=vec2(0.0); uint count=0u;
 for(int c=max(0,int(col)-radius);c<=min(int(p.columns)-1,int(col)+radius);++c) {
   if(abs(c-int(col))<=int(p.guard)) continue;
   vec2 z=powerFF(row*p.columns+uint(c),nv); if(nv && z.x>=0.0) {sum=ff_add(sum,z); ++count;}
 }
 if(count==0u) return none;
 vec2 t=ff_mul(ff_from_f64_bits(axes[p.columns+p.rows+count]),ff_div(sum,ff_from_u32(count)));
 if(!ff_finite(t)) return none;
 uvec2 largest=uvec2(0xffffffffu,0x7fefffffu);
 uvec2 ratioBits=t.x>0.0?f64_bits_from_ff(ff_div(cut,t)):largest;
 if(!f64_bits_finite(ratioBits)) ratioBits=largest;
 return Peak(ratioBits,cell,1u);
}
Peak getAt(uint i) { if(p.fromB!=0u) return b[i]; return a[i]; }
shared Peak shRow[512];
shared uint shCount[64];
void main() {
 uint lane=gl_LocalInvocationIndex;
 if(p.stage==6u) {
   uint row=gl_WorkGroupID.x;
   if(row>=p.rows) return;
   if(row==0u && lane==0u) {
     for(uint w=0u;w<16u;++w) if(produced[w]!=expected[w]) atomicOr(error,1u);
     if(p.deviceLimit!=0u) {
       for(uint w=0u;w<16u;++w) if(availability[4u+w]!=expected[w]) atomicOr(error,1u);
       if(availability[3]!=0u || availability[20]>4096u) atomicOr(error,1u);
     }
   }
   for(uint col=lane;col<p.padded;col+=64u) shRow[col]=score(col,row);
   barrier();
   for(uint span=2u;span<=p.padded;span<<=1u) {
     for(uint step=span>>1u;step>0u;step>>=1u) {
       for(uint col=lane;col<p.padded;col+=64u) {
         uint mate=col^step;
         if(mate>col) {
           Peak x=shRow[col], y=shRow[mate];
           bool asc=(col&span)==0u;
           if(asc?better(y,x):better(x,y)) { shRow[col]=y; shRow[mate]=x; }
         }
       }
       barrier();
     }
   }
   uint limit=min(p.padded,p.rowLimit), localValid=0u;
   for(uint col=lane;col<p.padded;col+=64u) {
     Peak v=shRow[col]; a[row*p.padded+col]=v;
     if(col<limit && v.valid!=0u) ++localValid;
   }
   shCount[lane]=localValid; barrier();
   for(uint s=32u;s>0u;s>>=1u) { if(lane<s) shCount[lane]+=shCount[lane+s]; barrier(); }
   if(lane==0u && shCount[0]!=0u) atomicAdd(total,shCount[0]);
   return;
 }
 if(p.stage==7u) {
   uint block=gl_WorkGroupID.x, count=p.step, base=block*count;
   for(uint col=lane;col<count;col+=64u) shRow[col]=ordered[base+col];
   barrier();
   for(uint span=2u;span<=count;span<<=1u) {
     for(uint step=span>>1u;step>0u;step>>=1u) {
       for(uint col=lane;col<count;col+=64u) {
         uint mate=col^step;
         if(mate>col) {
           Peak x=shRow[col], y=shRow[mate];
           bool asc=((base+col)&span)==0u;
           if(asc?(y.cell<x.cell):(y.cell>x.cell)) { shRow[col]=y; shRow[mate]=x; }
         }
       }
       barrier();
     }
   }
   for(uint col=lane;col<count;col+=64u) ordered[base+col]=shRow[col];
   return;
 }
 if(p.stage==8u) {
   uint blocksPerRow=p.padded>>9u;
   uint wg=gl_WorkGroupID.y*p.groupsX+gl_WorkGroupID.x;
   if(wg>=p.rows*blocksPerRow) return;
   uint row=wg/blocksPerRow, base=(wg%blocksPerRow)<<9u;
   if(wg==0u && lane==0u) {
     for(uint w=0u;w<16u;++w) if(produced[w]!=expected[w]) atomicOr(error,1u);
     if(p.deviceLimit!=0u) {
       for(uint w=0u;w<16u;++w) if(availability[4u+w]!=expected[w]) atomicOr(error,1u);
       if(availability[3]!=0u || availability[20]>4096u) atomicOr(error,1u);
     }
   }
   for(uint k=lane;k<512u;k+=64u) shRow[k]=score(base+k,row);
   barrier();
   for(uint span=2u;span<=512u;span<<=1u) {
     for(uint step=span>>1u;step>0u;step>>=1u) {
       for(uint k=lane;k<512u;k+=64u) {
         uint mate=k^step;
         if(mate>k) {
           Peak x=shRow[k], y=shRow[mate];
           bool asc=((base+k)&span)==0u;
           if(asc?better(y,x):better(x,y)) { shRow[k]=y; shRow[mate]=x; }
         }
       }
       barrier();
     }
   }
   for(uint k=lane;k<512u;k+=64u) a[row*p.padded+base+k]=shRow[k];
   return;
 }
 if(p.stage==9u) {
   uint blocksPerRow=p.padded>>9u;
   uint wg=gl_WorkGroupID.y*p.groupsX+gl_WorkGroupID.x;
   if(wg>=p.rows*blocksPerRow) return;
   uint row=wg/blocksPerRow, base=(wg%blocksPerRow)<<9u;
   for(uint k=lane;k<512u;k+=64u) shRow[k]=a[row*p.padded+base+k];
   barrier();
   for(uint step=256u;step>0u;step>>=1u) {
     for(uint k=lane;k<512u;k+=64u) {
       uint mate=k^step;
       if(mate>k) {
         Peak x=shRow[k], y=shRow[mate];
         bool asc=((base+k)&p.span)==0u;
         if(asc?better(y,x):better(x,y)) { shRow[k]=y; shRow[mate]=x; }
       }
     }
     barrier();
   }
   for(uint k=lane;k<512u;k+=64u) a[row*p.padded+base+k]=shRow[k];
   return;
 }
 uint linear=(gl_WorkGroupID.y*p.groupsX+gl_WorkGroupID.x)*64u+lane;
 uint row=linear/p.padded, col=linear%p.padded;
 if(p.stage==0u) {
   if(linear==0u) for(uint w=0u;w<16u;++w) if(produced[w]!=expected[w]) atomicOr(error,1u);
   if(linear==0u && p.deviceLimit!=0u) {
      for(uint w=0u;w<16u;++w)if(availability[4u+w]!=expected[w])atomicOr(error,1u);
      if(availability[3]!=0u || availability[20]>4096u)atomicOr(error,1u);
   }
   if(row<p.rows) a[linear]=score(col,row);
 } else if(p.stage==1u) {
   if(row>=p.rows) return;
   uint mate=col^p.step; if(mate<=col) return;
   uint other=row*p.padded+mate; Peak x=a[linear],y=a[other];
   bool ascending=(col&p.span)==0u;
   if(ascending?better(y,x):better(x,y)) {a[linear]=y; a[other]=x;}
 } else if(p.stage==2u) {
   if(row<p.rows && col<min(p.padded,p.rowLimit) && a[linear].valid!=0u) atomicAdd(total,1u);
 } else if(p.stage==4u) {
   if(linear>=p.step) return;
   uint count=min(total,p.selected!=0u?p.selected:p.keep);
   if(p.deviceLimit!=0u)count=min(count,availability[20]);
   if(linear==0u)resolvedCount=count;
   ordered[linear]=linear<count?getAt(linear):Peak(uvec2(0u),0xffffffffu,0u);
 } else if(p.stage==5u) {
   uint capacity=1u; while(capacity<(p.selected!=0u?p.selected:p.keep)) capacity*=2u;
   uint mate=linear^p.step; if(linear>=capacity || mate<=linear) return;
   Peak x=ordered[linear],y=ordered[mate];
   if((linear&p.span)==0u?y.cell<x.cell:y.cell>x.cell) {ordered[linear]=y; ordered[mate]=x;}
 } else {
   uint stride=min(p.keep,2u*p.prior),group=linear/stride,k=linear%stride;
   uint first=group*2u*p.groupRows; if(first>=p.rows) return;
   uint left=min(p.prior,min(p.groupRows,p.rows-first)*min(p.padded,p.rowLimit));
   uint mid=first+p.groupRows;
   uint right=mid<p.rows?min(p.prior,min(p.groupRows,p.rows-mid)*min(p.padded,p.rowLimit)):0u;
   if(k>=left+right) return;
   uint x=first*p.padded,y=mid*p.padded;
   // Lower merge diagonal. Equal keys belong to the lower input span.
   uint lo=k>right?k-right:0u, hi=min(k,left);
   while(lo<hi) {
     uint i=(hi+lo)/2u,j=k-i;
     if(j>0u && i<left && !better(getAt(y+j-1u),getAt(x+i))) lo=i+1u; else hi=i;
   }
   uint j=k-lo;
   Peak value;
   if(lo<left && (j>=right || !better(getAt(y+j),getAt(x+lo)))) value=getAt(x+lo); else value=getAt(y+j);
   if(p.fromB!=0u) a[x+k]=value; else b[x+k]=value;
 }
}
)glsl";
inline const char* const rankShader = rankShaderStr.c_str();
inline const std::string rank2048ShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=128) in;
struct Peak { uvec2 ratio; uint cell,valid; };
layout(std430,binding=0) readonly buffer Maxima { uint m[]; };
layout(std430,binding=1) readonly buffer Axes { uvec2 axes[]; };
layout(std430,binding=2) buffer ListA { Peak a[]; };
layout(std430,binding=3) buffer ListB { Peak b[]; };
layout(std430,binding=4) buffer Result { uint total,error,resolvedCount; };
layout(std430,binding=5) readonly buffer ProducerStamp { uint produced[]; };
layout(std430,binding=6) readonly buffer FrameStamp { uint expected[]; };
layout(std430,binding=7) buffer Ordered { Peak ordered[]; };
layout(std430,binding=8) readonly buffer Eligibility {uint availability[];};
layout(push_constant) uniform Shape {
 uint rows,columns,base,words,guard,training,rowLimit,keep;
 int minDelay; uint selected; uvec2 minDoppler;
 uint stage,padded,span,step,fromB,prior,groupRows,groupsX,deviceLimit,fastFp32;
} p;
)glsl") + float_float::glsl + R"glsl(
bool better(Peak x,Peak y) {
 if(x.valid!=y.valid) return x.valid>y.valid;
 if(x.ratio!=y.ratio) return f64_bits_gt(x.ratio,y.ratio);
 return x.cell<y.cell;
}
vec2 powerFF(uint cell,out bool validOut) {
 uint off=p.base+cell*p.words;
 bool valid;
 if(p.words==4u) {
   if(m[off+3u]>1u) atomicOr(error,1u);
   valid=m[off+3u]!=0u;
   validOut=valid;
   if(!valid) return vec2(-1.0,0.0);
   vec2 re=vec2(uintBitsToFloat(m[off]),0.0), im=vec2(uintBitsToFloat(m[off+1u]),0.0);
   vec2 z=ff_add(ff_mul(re,re),ff_mul(im,im));
   if(!ff_finite(z)) atomicOr(error,1u);
   return z;
 } else if(p.words==5u) {
   if(m[off+4u]>1u) atomicOr(error,1u); valid=m[off+4u]!=0u;
 } else if(p.words==8u) {
   if((m[off+7u]&0x80000000u)!=0u) atomicOr(error,1u);
   valid=m[off+6]!=0xffffffffu;
 } else {
   if(m[off+12u]>1u || m[off+13u]!=0u) atomicOr(error,1u);
   valid=m[off+12u]!=0u;
 }
 validOut=valid;
 if(!valid) return vec2(-1.0,0.0);
 vec2 re=ff_from_f64_bits(uvec2(m[off],m[off+1u]));
 vec2 im=ff_from_f64_bits(uvec2(m[off+2u],m[off+3u]));
 vec2 z=ff_add(ff_mul(re,re),ff_mul(im,im));
 if(!ff_finite(z)) atomicOr(error,1u);
 return z;
}
float power32(uint cell,out bool validOut) {
 uint off=p.base+cell*p.words;
 bool valid;
 if(p.words==4u) {
   if(m[off+3u]>1u) atomicOr(error,1u);
   valid=m[off+3u]!=0u;
   validOut=valid;
   if(!valid) return -1.0;
   float re=uintBitsToFloat(m[off]), im=uintBitsToFloat(m[off+1u]);
   float z=re*re+im*im;
   if(isnan(z)||isinf(z)) atomicOr(error,1u);
   return z;
 } else if(p.words==5u) {
   if(m[off+4u]>1u) atomicOr(error,1u); valid=m[off+4u]!=0u;
 } else if(p.words==8u) {
   if((m[off+7u]&0x80000000u)!=0u) atomicOr(error,1u);
   valid=m[off+6]!=0xffffffffu;
 } else {
   if(m[off+12u]>1u || m[off+13u]!=0u) atomicOr(error,1u);
   valid=m[off+12u]!=0u;
 }
 validOut=valid;
 if(!valid) return -1.0;
 float re=f32_from_f64_bits(uvec2(m[off],m[off+1u]));
 float im=f32_from_f64_bits(uvec2(m[off+2u],m[off+3u]));
 float z=re*re+im*im;
 if(isnan(z)||isinf(z)) atomicOr(error,1u);
 return z;
}
shared Peak shRow[1024];
shared float shPow[2048];
shared uint shValid;
Peak score32Cached(uint col,uint row) {
 uint cell=row*p.columns+col; Peak none=Peak(uvec2(0u),cell,0u);
 float cut=shPow[col];
 if(!(cut>0.0)) return none;
 if(col>0u) { float v=shPow[col-1u]; if(v>=0.0 && v>=cut) return none; }
 if(col+1u<p.columns) { float v=shPow[col+1u]; if(v>=0.0 && v>cut) return none; }
 float delayAx=f32_from_f64_bits(axes[col]);
 if(delayAx<float(p.minDelay)) return none;
 bool nv=false;
 if(row>0u) { float v=power32(cell-p.columns,nv); if(nv && v>=cut) return none; }
 if(row+1u<p.rows) { float v=power32(cell+p.columns,nv); if(nv && v>cut) return none; }
 int radius=int(p.guard+p.training); float sum=0.0; uint count=0u;
 int c0=max(0,int(col)-radius), c1=min(int(p.columns)-1,int(col)+radius);
 for(int c=c0;c<=c1;++c) {
   if(abs(c-int(col))<=int(p.guard)) continue;
   float z=shPow[c]; if(z>=0.0) {sum+=z; ++count;}
 }
 if(count==0u) return none;
 float t=f32_from_f64_bits(axes[p.columns+p.rows+count])*(sum/float(count));
 if(isnan(t)||isinf(t)) return none;
 uvec2 largest=uvec2(0xffffffffu,0x7fefffffu);
 uvec2 ratioBits=t>0.0?f64_bits_from_f32(cut/t):largest;
 if(!f64_bits_finite(ratioBits)) ratioBits=largest;
 return Peak(ratioBits,cell,1u);
}
Peak scoreFF(uint col,uint row) {
 uint cell=row*p.columns+col; Peak none=Peak(uvec2(0u),cell,0u);
 if(col>=p.columns) return none;
 bool cv=false; vec2 cut=powerFF(cell,cv);
 if(!cv || !(cut.x>0.0)) return none;
 vec2 delayAx=ff_from_f64_bits(axes[col]);
 vec2 doppAx=ff_abs(ff_from_f64_bits(axes[p.columns+row]));
 if(ff_lt(delayAx,ff_from_i32(p.minDelay)) || ff_lt(doppAx,ff_from_f64_bits(p.minDoppler))) return none;
 bool nv=false;
 if(col>0u) { vec2 v=powerFF(cell-1u,nv); if(nv && ff_ge(v,cut)) return none; }
 if(col+1u<p.columns) { vec2 v=powerFF(cell+1u,nv); if(nv && ff_gt(v,cut)) return none; }
 if(row>0u) { vec2 v=powerFF(cell-p.columns,nv); if(nv && ff_ge(v,cut)) return none; }
 if(row+1u<p.rows) { vec2 v=powerFF(cell+p.columns,nv); if(nv && ff_gt(v,cut)) return none; }
 int radius=int(p.guard+p.training); vec2 sum=vec2(0.0); uint count=0u;
 for(int c=max(0,int(col)-radius);c<=min(int(p.columns)-1,int(col)+radius);++c) {
   if(abs(c-int(col))<=int(p.guard)) continue;
   vec2 z=powerFF(row*p.columns+uint(c),nv); if(nv && z.x>=0.0) {sum=ff_add(sum,z); ++count;}
 }
 if(count==0u) return none;
 vec2 t=ff_mul(ff_from_f64_bits(axes[p.columns+p.rows+count]),ff_div(sum,ff_from_u32(count)));
 if(!ff_finite(t)) return none;
 uvec2 largest=uvec2(0xffffffffu,0x7fefffffu);
 uvec2 ratioBits=t.x>0.0?f64_bits_from_ff(ff_div(cut,t)):largest;
 if(!f64_bits_finite(ratioBits)) ratioBits=largest;
 return Peak(ratioBits,cell,1u);
}
void main() {
 uint lane=gl_LocalInvocationIndex;
 uint row=gl_WorkGroupID.x;
 if(row>=p.rows) return;
 if(lane==0u) shValid=0u;
 if(row==0u && lane==0u) {
   for(uint w=0u;w<16u;++w) if(produced[w]!=expected[w]) atomicOr(error,1u);
   if(p.deviceLimit!=0u) {
     for(uint w=0u;w<16u;++w) if(availability[4u+w]!=expected[w]) atomicOr(error,1u);
     if(availability[3]!=0u || availability[20]>4096u) atomicOr(error,1u);
   }
 }
 uint limit=min(p.padded,p.rowLimit);
 bool rowEligible=true;
 if(p.fastFp32!=0u) {
   float doppAx=abs(f32_from_f64_bits(axes[p.columns+row]));
   rowEligible=!(doppAx<f32_from_f64_bits(p.minDoppler));
   for(uint col=lane;col<p.columns;col+=128u) {
     bool cv=false;
     float pw=power32(row*p.columns+col,cv);
     shPow[col]=cv?pw:-1.0;
   }
 }
 barrier();
 if(rowEligible) {
   for(uint col=lane;col<p.columns;col+=128u) {
     Peak pk=p.fastFp32!=0u?score32Cached(col,row):scoreFF(col,row);
     if(pk.valid!=0u) {
       uint slot=atomicAdd(shValid,1u);
       if(slot<1024u) shRow[slot]=pk;
     }
   }
 }
 barrier();
 uint nValid=min(shValid,1024u);
 if(nValid>1u) {
   uint sortN=1u; while(sortN<nValid) sortN<<=1u;
   for(uint k=nValid+lane;k<sortN;k+=128u) shRow[k]=Peak(uvec2(0u),0xffffffffu,0u);
   barrier();
   for(uint span=2u;span<=sortN;span<<=1u) {
     for(uint step=span>>1u;step>0u;step>>=1u) {
       for(uint k=lane;k<sortN;k+=128u) {
         uint mate=k^step;
         if(mate>k) {
           Peak x=shRow[k], y=shRow[mate];
           bool asc=(k&span)==0u;
           if(asc?better(y,x):better(x,y)) { shRow[k]=y; shRow[mate]=x; }
         }
       }
       barrier();
     }
   }
 }
 uint outCount=min(nValid,limit);
 if(lane==0u && outCount!=0u) atomicAdd(total,outCount);
 for(uint col=lane;col<limit;col+=128u) {
   a[row*p.padded+col]=col<outCount?shRow[col]:Peak(uvec2(0u),0xffffffffu,0u);
 }
}
)glsl";
inline const char* const rank2048Shader = rank2048ShaderStr.c_str();

inline const std::string rankRadixShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=128) in;
struct Peak { uvec2 ratio; uint cell,valid; };
layout(std430,binding=0) readonly buffer Maxima { uint m[]; };
layout(std430,binding=1) readonly buffer Axes { uvec2 axes[]; };
layout(std430,binding=2) buffer ListA { Peak a[]; };
layout(std430,binding=3) buffer RadixScratch { uint scratch[]; };
layout(std430,binding=4) buffer Result { uint total,error,resolvedCount; };
layout(std430,binding=5) readonly buffer ProducerStamp { uint produced[]; };
layout(std430,binding=6) readonly buffer FrameStamp { uint expected[]; };
layout(std430,binding=7) buffer Ordered { Peak ordered[]; };
layout(std430,binding=8) readonly buffer Eligibility { uint availability[]; };
layout(push_constant) uniform Shape {
 uint rows,columns,base,words,guard,training,rowLimit,keep;
 int minDelay; uint selected; uvec2 minDoppler;
 uint stage,padded,span,step,fromB,prior,groupRows,groupsX,deviceLimit,fastFp32;
} p;
)glsl") + float_float::glsl + R"glsl(
const uint HDR_EFF_K       = 0u;
const uint HDR_ALL_IN      = 1u;
const uint HDR_THRESH0     = 2u;
const uint HDR_NEED0       = 3u;
const uint HDR_THRESH1     = 4u;
const uint HDR_NEED1       = 5u;
const uint HDR_THRESH2     = 6u;
const uint HDR_NEED2       = 7u;
const uint HDR_EXACT_KEY   = 8u;
const uint HDR_OUT_COUNT   = 9u;
const uint HDR_TIE_COUNT   = 10u;
const uint HDR_CELL_TH0    = 11u;
const uint HDR_CELL_NEED0  = 12u;
const uint HDR_CELL_CUTOFF = 13u;
const uint HDR_FAST_CAND1  = 15u;
const uint HDR_CAND1_COUNT = 16u;

const uint HIST0_BASE      = 32u;    // 1024 uints [32..1055]
const uint HIST1_BASE      = 1056u;  // 2048 uints [1056..3103]
const uint HIST2_BASE      = 3104u;  // 1024 uints [3104..4127]
const uint CELL_HIST0_BASE = 4128u;  // 1024 uints [4128..5151]
const uint CELL_HIST1_BASE = 5152u;  // 1024 uints [5152..6175]
const uint TOP_BASE        = 6176u;  // 4096 uvec2 = 8192 uints [6176..14367]
const uint CAND1_BASE      = 14368u; // 2048 uvec2 = 4096 uints [14368..18463]
const uint COMPACT_BASE    = 18464u; // compact uvec2(key, cell)

// 16 KB aliased shared memory across all radix stages (Vulkan 1.0 min spec).
// Stage 0: [0..2047] shPow (floatBits), [2048..3071] shHist0, [3072..3199] shFlag, [3200] shBase.
// Stage 1: [2048..3071] shHist0, [3072..3199] shFlag, [3200] shBase.
// Stage 2,4,6,8,10: [0..127] scan prefix.
// Stage 3: [0..2047] shHist1.
// Stage 5,7: [0..1023] shHist.
// Stage 12..19: [0..4095] 2048 uvec2(key, cell) entries.
shared uint shMem[4096];

float power32(uint cell,out bool validOut) {
 uint off=p.base+cell*p.words;
 bool valid;
 if(p.words==4u) {
   if(m[off+3u]>1u) atomicOr(error,1u);
   valid=m[off+3u]!=0u;
   validOut=valid;
   if(!valid) return -1.0;
   float re=uintBitsToFloat(m[off]), im=uintBitsToFloat(m[off+1u]);
   float z=re*re+im*im;
   if(isnan(z)||isinf(z)) atomicOr(error,1u);
   return z;
 } else if(p.words==5u) {
   if(m[off+4u]>1u) atomicOr(error,1u); valid=m[off+4u]!=0u;
 } else if(p.words==8u) {
   if((m[off+7u]&0x80000000u)!=0u) atomicOr(error,1u);
   valid=m[off+6]!=0xffffffffu;
 } else {
   if(m[off+12u]>1u || m[off+13u]!=0u) atomicOr(error,1u);
   valid=m[off+12u]!=0u;
 }
 validOut=valid;
 if(!valid) return -1.0;
 float re=f32_from_f64_bits(uvec2(m[off],m[off+1u]));
 float im=f32_from_f64_bits(uvec2(m[off+2u],m[off+3u]));
 float z=re*re+im*im;
 if(isnan(z)||isinf(z)) atomicOr(error,1u);
 return z;
}

uint ratioToKey(float cut,float t) {
 if(!(t>0.0)) return 0x7f800000u;
 float r=cut/t;
 if(isnan(r)||isinf(r)) return 0x7f800000u;
 return floatBitsToUint(r)&0x7fffffffu;
}

Peak peakFromKey(uvec2 kv) {
 if(kv.y==0xffffffffu) return Peak(uvec2(0u),0xffffffffu,0u);
 uvec2 ratioBits=(kv.x==0x7f800000u)?uvec2(0xffffffffu,0x7fefffffu):f64_bits_from_f32_bits(kv.x);
 return Peak(ratioBits,kv.y,1u);
}

bool betterKey(uvec2 x,uvec2 y) {
 bool vx=x.y!=0xffffffffu, vy=y.y!=0xffffffffu;
 if(vx!=vy) return vx;
 if(x.x!=y.x) return x.x>y.x;
 return x.y<y.y;
}

bool score32CachedKey(uint col,uint row,out uint outKey) {
 outKey=0u;
 float cut=uintBitsToFloat(shMem[col]);
 if(!(cut>0.0)) return false;
 if(col>0u) { float v=uintBitsToFloat(shMem[col-1u]); if(v>=0.0 && v>=cut) return false; }
 if(col+1u<p.columns) { float v=uintBitsToFloat(shMem[col+1u]); if(v>=0.0 && v>cut) return false; }
 float delayAx=f32_from_f64_bits(axes[col]);
 if(delayAx<float(p.minDelay)) return false;
 uint cell=row*p.columns+col;
 bool nv=false;
 if(row>0u) { float v=power32(cell-p.columns,nv); if(nv && v>=cut) return false; }
 if(row+1u<p.rows) { float v=power32(cell+p.columns,nv); if(nv && v>cut) return false; }
 int radius=int(p.guard+p.training); float sum=0.0; uint count=0u;
 int c0=max(0,int(col)-radius), c1=min(int(p.columns)-1,int(col)+radius);
 for(int c=c0;c<=c1;++c) {
   if(abs(c-int(col))<=int(p.guard)) continue;
   float z=uintBitsToFloat(shMem[uint(c)]); if(z>=0.0) { sum+=z; ++count; }
 }
 if(count==0u) return false;
 float t=f32_from_f64_bits(axes[p.columns+p.rows+count])*(sum/float(count));
 if(isnan(t)||isinf(t)) return false;
 outKey=ratioToKey(cut,t);
 return true;
}

bool score32UncachedKey(uint col,uint row,out uint outKey) {
 outKey=0u;
 uint cell=row*p.columns+col;
 bool cv=false; float cut=power32(cell,cv);
 if(!cv || !(cut>0.0)) return false;
 float delayAx=f32_from_f64_bits(axes[col]);
 float doppAx=abs(f32_from_f64_bits(axes[p.columns+row]));
 if(delayAx<float(p.minDelay) || doppAx<f32_from_f64_bits(p.minDoppler)) return false;
 bool nv=false;
 if(col>0u) { float v=power32(cell-1u,nv); if(nv && v>=cut) return false; }
 if(col+1u<p.columns) { float v=power32(cell+1u,nv); if(nv && v>cut) return false; }
 if(row>0u) { float v=power32(cell-p.columns,nv); if(nv && v>=cut) return false; }
 if(row+1u<p.rows) { float v=power32(cell+p.columns,nv); if(nv && v>cut) return false; }
 int radius=int(p.guard+p.training); float sum=0.0; uint count=0u;
 int c0=max(0,int(col)-radius), c1=min(int(p.columns)-1,int(col)+radius);
 for(int c=c0;c<=c1;++c) {
   if(abs(c-int(col))<=int(p.guard)) continue;
   float z=power32(row*p.columns+uint(c),nv); if(nv && z>=0.0) { sum+=z; ++count; }
 }
 if(count==0u) return false;
 float t=f32_from_f64_bits(axes[p.columns+p.rows+count])*(sum/float(count));
 if(isnan(t)||isinf(t)) return false;
 outKey=ratioToKey(cut,t);
 return true;
}

void checkStamps() {
 for(uint w=0u;w<16u;++w) if(produced[w]!=expected[w]) atomicOr(error,1u);
 if(p.deviceLimit!=0u) {
   for(uint w=0u;w<16u;++w) if(availability[4u+w]!=expected[w]) atomicOr(error,1u);
   if(availability[3]!=0u || availability[20]>4096u) atomicOr(error,1u);
 }
}

void scanDesc(uint lane,uint histBase,uint nBins,uint need,uint outThreshIdx,uint outNeedIdx) {
 uint perLane=nBins>>7u;
 uint hi=nBins-1u-lane*perLane;
 uint s=0u;
 for(uint k=0u;k<perLane;++k) s+=scratch[histBase+hi-k];
 shMem[lane]=s;
 barrier();
 for(uint off=1u;off<128u;off<<=1u) {
   uint add=(lane>=off)?shMem[lane-off]:0u;
   barrier();
   shMem[lane]+=add;
   barrier();
 }
 uint prev=(lane>0u)?shMem[lane-1u]:0u;
 if(prev<need && shMem[lane]>=need) {
   uint acc=prev;
   for(uint k=0u;k<perLane;++k) {
     uint bin=hi-k;
     uint c=scratch[histBase+bin];
     if(acc+c>=need) {
       scratch[outThreshIdx]=bin;
       scratch[outNeedIdx]=need-acc;
       break;
     }
     acc+=c;
   }
 }
}

void scanAsc(uint lane,uint histBase,uint nBins,uint need,uint outThreshIdx,uint outNeedIdx) {
 uint perLane=nBins>>7u;
 uint lo=lane*perLane;
 uint s=0u;
 for(uint k=0u;k<perLane;++k) s+=scratch[histBase+lo+k];
 shMem[lane]=s;
 barrier();
 for(uint off=1u;off<128u;off<<=1u) {
   uint add=(lane>=off)?shMem[lane-off]:0u;
   barrier();
   shMem[lane]+=add;
   barrier();
 }
 uint prev=(lane>0u)?shMem[lane-1u]:0u;
 if(prev<need && shMem[lane]>=need) {
   uint acc=prev;
   for(uint k=0u;k<perLane;++k) {
     uint bin=lo+k;
     uint c=scratch[histBase+bin];
     if(acc+c>=need) {
       scratch[outThreshIdx]=bin;
       scratch[outNeedIdx]=need-acc;
       break;
     }
     acc+=c;
   }
 }
}

uvec2 shLoad(uint idx) { return uvec2(shMem[2u*idx],shMem[2u*idx+1u]); }
void shStore(uint idx,uvec2 v) { shMem[2u*idx]=v.x; shMem[2u*idx+1u]=v.y; }
uvec2 topLoad(uint idx) { return uvec2(scratch[TOP_BASE+2u*idx],scratch[TOP_BASE+2u*idx+1u]); }
void topStore(uint idx,uvec2 v) { scratch[TOP_BASE+2u*idx]=v.x; scratch[TOP_BASE+2u*idx+1u]=v.y; }
void topAppend(uvec2 kv) {
 uint slot=atomicAdd(scratch[HDR_OUT_COUNT],1u);
 if(slot<4096u) topStore(slot,kv);
}

void main() {
 uint lane=gl_LocalInvocationIndex;

 // Stage 0: Row-cached extract + 1024-bin coarse MSB histogram (columns <= 2048).
 if(p.stage==0u) {
   uint row=gl_WorkGroupID.y*p.groupsX+gl_WorkGroupID.x;
   if(row>=p.rows) return;
   if(row==0u && lane==0u) checkStamps();
   float doppAx=abs(f32_from_f64_bits(axes[p.columns+row]));
   bool rowEligible=!(doppAx<f32_from_f64_bits(p.minDoppler));
   for(uint col=lane;col<p.columns;col+=128u) {
     bool cv=false;
     float pw=power32(row*p.columns+col,cv);
     shMem[col]=floatBitsToUint(cv?pw:-1.0);
   }
   if(!rowEligible) return;
   for(uint k=lane;k<1024u;k+=128u) shMem[2048u+k]=0u;
   barrier();
   for(uint base=0u;base<p.columns;base+=128u) {
     if(lane==0u) shMem[3072u]=0u;
     barrier();
     uint col=base+lane;
     uint key=0u;
     bool ok=(col<p.columns) && score32CachedKey(col,row,key);
     uint pos=0u;
     if(ok) {
       pos=atomicAdd(shMem[3072u],1u);
       atomicAdd(shMem[2048u+(key>>21u)],1u);
     }
     barrier();
     uint batchN=shMem[3072u];
     if(lane==0u && batchN>0u) shMem[3200u]=atomicAdd(total,batchN);
     barrier();
     if(ok) {
       uint dst=COMPACT_BASE+2u*(shMem[3200u]+pos);
       scratch[dst]=key;
       scratch[dst+1u]=row*p.columns+col;
     }
   }
   barrier();
   for(uint k=lane;k<1024u;k+=128u) {
     uint c=shMem[2048u+k];
     if(c!=0u) atomicAdd(scratch[HIST0_BASE+k],c);
   }
   return;
 }

 // Stage 1: Uncached grid-stride extract + 1024-bin coarse MSB histogram (columns > 2048).
 if(p.stage==1u) {
   uint wg=gl_WorkGroupID.y*p.groupsX+gl_WorkGroupID.x;
   if(wg==0u && lane==0u) checkStamps();
   for(uint k=lane;k<1024u;k+=128u) shMem[2048u+k]=0u;
   barrier();
   uint totalCells=p.rows*p.columns;
   uint numWgs=gl_NumWorkGroups.x*gl_NumWorkGroups.y;
   for(uint base=wg*128u;base<totalCells;base+=numWgs*128u) {
     if(lane==0u) shMem[3072u]=0u;
     barrier();
     uint cell=base+lane;
     uint key=0u;
     bool ok=false;
     if(cell<totalCells) {
       uint row=cell/p.columns, col=cell%p.columns;
       ok=score32UncachedKey(col,row,key);
     }
     uint pos=0u;
     if(ok) {
       pos=atomicAdd(shMem[3072u],1u);
       atomicAdd(shMem[2048u+(key>>21u)],1u);
     }
     barrier();
     uint batchN=shMem[3072u];
     if(lane==0u && batchN>0u) shMem[3200u]=atomicAdd(total,batchN);
     barrier();
     if(ok) {
       uint dst=COMPACT_BASE+2u*(shMem[3200u]+pos);
       scratch[dst]=key;
       scratch[dst+1u]=cell;
     }
   }
   barrier();
   for(uint k=lane;k<1024u;k+=128u) {
     uint c=shMem[2048u+k];
     if(c!=0u) atomicAdd(scratch[HIST0_BASE+k],c);
   }
   return;
 }

 // Stage 2: Select coarse bin 0 (bits 30..21).
 if(p.stage==2u) {
   if(lane==0u) {
     uint kLimit=p.keep;
     if(p.deviceLimit!=0u) kLimit=min(kLimit,availability[20]);
     uint effK=min(total,kLimit);
     scratch[HDR_EFF_K]=effK;
     scratch[HDR_ALL_IN]=(effK>0u && total<=effK)?1u:0u;
   }
   barrier();
   uint effK=scratch[HDR_EFF_K];
   if(effK==0u || scratch[HDR_ALL_IN]!=0u) return;
   scanDesc(lane,HIST0_BASE,1024u,effK,HDR_THRESH0,HDR_NEED0);
   barrier();
   if(lane==0u) {
     uint th0=scratch[HDR_THRESH0];
     scratch[HDR_FAST_CAND1]=(scratch[HIST0_BASE+th0]<=2048u)?1u:0u;
   }
   return;
 }

 // Stage 3: Filter bin 0 (> thresh0 -> topBuf) + either collect cand1 (<=2048) or build hist1.
 if(p.stage==3u) {
   uint effK=scratch[HDR_EFF_K];
   if(effK==0u) return;
   uint n=total;
   uint gid=gl_WorkGroupID.x*128u+lane;
   uint stride=gl_NumWorkGroups.x*128u;
   if(scratch[HDR_ALL_IN]!=0u) {
     for(uint i=gid;i<n;i+=stride) {
       uint src=COMPACT_BASE+2u*i;
       topStore(i,uvec2(scratch[src],scratch[src+1u]));
     }
     if(gid==0u) scratch[HDR_OUT_COUNT]=n;
     return;
   }
   uint th0=scratch[HDR_THRESH0];
   bool fastC1=(scratch[HDR_FAST_CAND1]!=0u);
   if(!fastC1) { for(uint k=lane;k<2048u;k+=128u) shMem[k]=0u; barrier(); }
   for(uint i=gid;i<n;i+=stride) {
     uint src=COMPACT_BASE+2u*i;
     uint key=scratch[src];
     uint b0=key>>21u;
     if(b0>th0) {
       topAppend(uvec2(key,scratch[src+1u]));
     } else if(b0==th0) {
       if(fastC1) {
         uint cSlot=atomicAdd(scratch[HDR_CAND1_COUNT],1u);
         if(cSlot<2048u) { scratch[CAND1_BASE+2u*cSlot]=key; scratch[CAND1_BASE+2u*cSlot+1u]=scratch[src+1u]; }
       } else {
         atomicAdd(shMem[(key>>10u)&2047u],1u);
       }
     }
   }
   if(!fastC1) {
     barrier();
     for(uint k=lane;k<2048u;k+=128u) {
       uint c=shMem[k];
       if(c!=0u) atomicAdd(scratch[HIST1_BASE+k],c);
     }
   }
   return;
 }

 // Stage 4: Either fast-finish cand1 (<=2048) in 1 WG, or select bin 1 (bits 20..10).
 if(p.stage==4u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u) return;
   if(scratch[HDR_FAST_CAND1]!=0u) {
     uint cn=scratch[HDR_CAND1_COUNT], need0=scratch[HDR_NEED0];
     uint cap=1u; while(cap<cn) cap<<=1u;
     for(uint k=lane;k<cap;k+=128u) {
       shStore(k,k<cn?uvec2(scratch[CAND1_BASE+2u*k],scratch[CAND1_BASE+2u*k+1u]):uvec2(0u,0xffffffffu));
     }
     barrier();
     for(uint sp=2u;sp<=cap;sp<<=1u) {
       for(uint st=sp>>1u;st>0u;st>>=1u) {
         for(uint k=lane;k<cap;k+=128u) {
           uint mate=k^st;
           if(mate>k) {
             uvec2 x=shLoad(k), y=shLoad(mate);
             bool asc=(k&sp)==0u;
             if(asc?betterKey(y,x):betterKey(x,y)) { shStore(k,y); shStore(mate,x); }
           }
         }
         barrier();
       }
     }
     uint outBase=scratch[HDR_OUT_COUNT];
     for(uint k=lane;k<need0;k+=128u) topStore(outBase+k,shLoad(k));
     if(lane==0u) scratch[HDR_OUT_COUNT]=outBase+need0;
     return;
   }
   scanDesc(lane,HIST1_BASE,2048u,scratch[HDR_NEED0],HDR_THRESH1,HDR_NEED1);
   return;
 }

 // Stage 5: Filter bin 1 (> thresh1 -> topBuf) + build hist2 (bits 9..0).
 if(p.stage==5u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u || scratch[HDR_FAST_CAND1]!=0u) return;
   uint n=total, th0=scratch[HDR_THRESH0], th1=scratch[HDR_THRESH1];
   uint gid=gl_WorkGroupID.x*128u+lane, stride=gl_NumWorkGroups.x*128u;
   for(uint k=lane;k<1024u;k+=128u) shMem[k]=0u;
   barrier();
   for(uint i=gid;i<n;i+=stride) {
     uint src=COMPACT_BASE+2u*i;
     uint key=scratch[src];
     if((key>>21u)!=th0) continue;
     uint b1=(key>>10u)&2047u;
     if(b1>th1) {
       topAppend(uvec2(key,scratch[src+1u]));
     } else if(b1==th1) {
       atomicAdd(shMem[key&1023u],1u);
     }
   }
   barrier();
   for(uint k=lane;k<1024u;k+=128u) {
     uint c=shMem[k];
     if(c!=0u) atomicAdd(scratch[HIST2_BASE+k],c);
   }
   return;
 }

 // Stage 6: Select bin 2 (bits 9..0) -> exact 31-bit key.
 if(p.stage==6u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u || scratch[HDR_FAST_CAND1]!=0u) return;
   scanDesc(lane,HIST2_BASE,1024u,scratch[HDR_NEED1],HDR_THRESH2,HDR_NEED2);
   barrier();
   if(lane==0u) {
     uint th2=scratch[HDR_THRESH2];
     scratch[HDR_EXACT_KEY]=(scratch[HDR_THRESH0]<<21u)|(scratch[HDR_THRESH1]<<10u)|th2;
     scratch[HDR_TIE_COUNT]=scratch[HIST2_BASE+th2];
   }
   return;
 }

 // Stage 7: Filter bin 2 + tie-break histogram cellHist0 (bits 19..10 of cell).
 if(p.stage==7u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u || scratch[HDR_FAST_CAND1]!=0u) return;
   uint n=total, exactKey=scratch[HDR_EXACT_KEY], top21=exactKey>>10u, th2=exactKey&1023u;
   bool needCellSplit=scratch[HDR_TIE_COUNT]>scratch[HDR_NEED2];
   uint gid=gl_WorkGroupID.x*128u+lane, stride=gl_NumWorkGroups.x*128u;
   if(needCellSplit) { for(uint k=lane;k<1024u;k+=128u) shMem[k]=0u; barrier(); }
   for(uint i=gid;i<n;i+=stride) {
     uint src=COMPACT_BASE+2u*i;
     uint key=scratch[src];
     if((key>>10u)!=top21) continue;
     uint b2=key&1023u;
     if(b2>th2) {
       topAppend(uvec2(key,scratch[src+1u]));
     } else if(b2==th2) {
       uint cell=scratch[src+1u];
       if(!needCellSplit) topAppend(uvec2(key,cell));
       else atomicAdd(shMem[cell>>10u],1u);
     }
   }
   if(needCellSplit) {
     barrier();
     for(uint k=lane;k<1024u;k+=128u) {
       uint c=shMem[k];
       if(c!=0u) atomicAdd(scratch[CELL_HIST0_BASE+k],c);
     }
   }
   return;
 }

 // Stage 8: Select tie cell bucket 0 (bits 19..10, ascending).
 if(p.stage==8u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u || scratch[HDR_FAST_CAND1]!=0u || scratch[HDR_TIE_COUNT]<=scratch[HDR_NEED2]) return;
   scanAsc(lane,CELL_HIST0_BASE,1024u,scratch[HDR_NEED2],HDR_CELL_TH0,HDR_CELL_NEED0);
   return;
 }

 // Stage 9: Filter tie cells (< cellTh0 -> topBuf) + bitmap cellHist1 (bits 9..0).
 if(p.stage==9u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u || scratch[HDR_FAST_CAND1]!=0u || scratch[HDR_TIE_COUNT]<=scratch[HDR_NEED2]) return;
   uint n=total, exactKey=scratch[HDR_EXACT_KEY], cth0=scratch[HDR_CELL_TH0];
   uint gid=gl_WorkGroupID.x*128u+lane, stride=gl_NumWorkGroups.x*128u;
   for(uint i=gid;i<n;i+=stride) {
     uint src=COMPACT_BASE+2u*i;
     uint key=scratch[src];
     if(key!=exactKey) continue;
     uint cell=scratch[src+1u];
     uint cb0=cell>>10u;
     if(cb0<cth0) topAppend(uvec2(key,cell));
     else if(cb0==cth0) scratch[CELL_HIST1_BASE+(cell&1023u)]=1u;
   }
   return;
 }

 // Stage 10: Select exact tie cell cutoff (bits 9..0, ascending).
 if(p.stage==10u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u || scratch[HDR_FAST_CAND1]!=0u || scratch[HDR_TIE_COUNT]<=scratch[HDR_NEED2]) return;
   scanAsc(lane,CELL_HIST1_BASE,1024u,scratch[HDR_CELL_NEED0],HDR_CELL_CUTOFF,14u);
   barrier();
   if(lane==0u) scratch[HDR_CELL_CUTOFF]=(scratch[HDR_CELL_TH0]<<10u)|scratch[HDR_CELL_CUTOFF];
   return;
 }

 // Stage 11: Append remaining exact-key ties with cell <= exactCellCutoff.
 if(p.stage==11u) {
   if(scratch[HDR_EFF_K]==0u || scratch[HDR_ALL_IN]!=0u || scratch[HDR_FAST_CAND1]!=0u || scratch[HDR_TIE_COUNT]<=scratch[HDR_NEED2]) return;
   uint n=total, exactKey=scratch[HDR_EXACT_KEY], cth0=scratch[HDR_CELL_TH0], cutoff=scratch[HDR_CELL_CUTOFF];
   uint gid=gl_WorkGroupID.x*128u+lane, stride=gl_NumWorkGroups.x*128u;
   for(uint i=gid;i<n;i+=stride) {
     uint src=COMPACT_BASE+2u*i;
     if(scratch[src]!=exactKey) continue;
     uint cell=scratch[src+1u];
     if((cell>>10u)==cth0 && cell<=cutoff) topAppend(uvec2(exactKey,cell));
   }
   return;
 }

 // Stage 12: Single-WG sort of a_ AND ordered_ when sortCap <= 2048.
 // p.span = sortCap (power of 2 <= 2048), p.step = orderedCap (power of 2 <= sortCap).
 if(p.stage==12u) {
   uint effK=scratch[HDR_EFF_K];
   uint sortCap=p.span, orderedCap=p.step;
   for(uint k=lane;k<sortCap;k+=128u) shStore(k,k<effK?topLoad(k):uvec2(0u,0xffffffffu));
   barrier();
   for(uint sp=2u;sp<=sortCap;sp<<=1u) {
     for(uint st=sp>>1u;st>0u;st>>=1u) {
       for(uint k=lane;k<sortCap;k+=128u) {
         uint mate=k^st;
         if(mate>k) {
           uvec2 x=shLoad(k), y=shLoad(mate);
           bool asc=(k&sp)==0u;
           if(asc?betterKey(y,x):betterKey(x,y)) { shStore(k,y); shStore(mate,x); }
         }
       }
       barrier();
     }
   }
   for(uint k=lane;k<p.keep;k+=128u) a[k]=peakFromKey(k<sortCap?shLoad(k):uvec2(0u,0xffffffffu));
   uint resolved=min(effK,p.selected!=0u?p.selected:p.keep);
   if(lane==0u) resolvedCount=resolved;
   barrier();
   for(uint k=resolved+lane;k<orderedCap;k+=128u) shStore(k,uvec2(0u,0xffffffffu));
   barrier();
   for(uint sp=2u;sp<=orderedCap;sp<<=1u) {
     for(uint st=sp>>1u;st>0u;st>>=1u) {
       for(uint k=lane;k<orderedCap;k+=128u) {
         uint mate=k^st;
         if(mate>k) {
           uvec2 x=shLoad(k), y=shLoad(mate);
           bool asc=(k&sp)==0u;
           if(asc?(y.y<x.y):(y.y>x.y)) { shStore(k,y); shStore(mate,x); }
         }
       }
       barrier();
     }
   }
   for(uint k=lane;k<orderedCap;k+=128u) ordered[k]=peakFromKey(shLoad(k));
   return;
 }

 // Stage 13: 4096-sort phase A (2 WGs of 2048: WG0 asc, WG1 desc by betterKey).
 if(p.stage==13u) {
   uint effK=scratch[HDR_EFF_K];
   uint base=gl_WorkGroupID.x*2048u;
   for(uint k=lane;k<2048u;k+=128u) shStore(k,(base+k)<effK?topLoad(base+k):uvec2(0u,0xffffffffu));
   barrier();
   for(uint sp=2u;sp<=2048u;sp<<=1u) {
     for(uint st=sp>>1u;st>0u;st>>=1u) {
       for(uint k=lane;k<2048u;k+=128u) {
         uint mate=k^st;
         if(mate>k) {
           uvec2 x=shLoad(k), y=shLoad(mate);
           bool asc=((base+k)&sp)==0u;
           if(asc?betterKey(y,x):betterKey(x,y)) { shStore(k,y); shStore(mate,x); }
         }
       }
       barrier();
     }
   }
   for(uint k=lane;k<2048u;k+=128u) topStore(base+k,shLoad(k));
   return;
 }

 // Stage 14: 4096-sort phase B (1 WG: step=2048 compare-swap by betterKey).
 if(p.stage==14u) {
   for(uint k=lane;k<2048u;k+=128u) {
     uvec2 x=topLoad(k), y=topLoad(k+2048u);
     if(betterKey(y,x)) { topStore(k,y); topStore(k+2048u,x); }
   }
   return;
 }

 // Stage 15: 4096-sort phase C (2 WGs: step=1024..1 asc by betterKey -> write a_, topBuf, resolvedCount).
 if(p.stage==15u) {
   uint base=gl_WorkGroupID.x*2048u;
   for(uint k=lane;k<2048u;k+=128u) shStore(k,topLoad(base+k));
   barrier();
   for(uint st=1024u;st>0u;st>>=1u) {
     for(uint k=lane;k<2048u;k+=128u) {
       uint mate=k^st;
       if(mate>k) {
         uvec2 x=shLoad(k), y=shLoad(mate);
         if(betterKey(y,x)) { shStore(k,y); shStore(mate,x); }
       }
     }
     barrier();
   }
   for(uint k=lane;k<2048u;k+=128u) {
     uvec2 v=shLoad(k);
     topStore(base+k,v);
     if(base+k<p.keep) a[base+k]=peakFromKey(v);
   }
   if(gl_WorkGroupID.x==0u && lane==0u) {
     uint effK=scratch[HDR_EFF_K];
     resolvedCount=min(effK,p.selected!=0u?p.selected:p.keep);
   }
   return;
 }

 // Stage 16: Ordered single-WG sort by cell ASC when sortCap==4096 && orderedCap<=2048.
 if(p.stage==16u) {
   uint orderedCap=p.step, resolved=resolvedCount;
   for(uint k=lane;k<orderedCap;k+=128u) shStore(k,k<resolved?topLoad(k):uvec2(0u,0xffffffffu));
   barrier();
   for(uint sp=2u;sp<=orderedCap;sp<<=1u) {
     for(uint st=sp>>1u;st>0u;st>>=1u) {
       for(uint k=lane;k<orderedCap;k+=128u) {
         uint mate=k^st;
         if(mate>k) {
           uvec2 x=shLoad(k), y=shLoad(mate);
           bool asc=(k&sp)==0u;
           if(asc?(y.y<x.y):(y.y>x.y)) { shStore(k,y); shStore(mate,x); }
         }
       }
       barrier();
     }
   }
   for(uint k=lane;k<orderedCap;k+=128u) ordered[k]=peakFromKey(shLoad(k));
   return;
 }

 // Stage 17: Ordered 4096-sort phase A (2 WGs: WG0 cell ASC, WG1 cell DESC).
 if(p.stage==17u) {
   uint resolved=resolvedCount;
   uint base=gl_WorkGroupID.x*2048u;
   for(uint k=lane;k<2048u;k+=128u) shStore(k,(base+k)<resolved?topLoad(base+k):uvec2(0u,0xffffffffu));
   barrier();
   for(uint sp=2u;sp<=2048u;sp<<=1u) {
     for(uint st=sp>>1u;st>0u;st>>=1u) {
       for(uint k=lane;k<2048u;k+=128u) {
         uint mate=k^st;
         if(mate>k) {
           uvec2 x=shLoad(k), y=shLoad(mate);
           bool asc=((base+k)&sp)==0u;
           if(asc?(y.y<x.y):(y.y>x.y)) { shStore(k,y); shStore(mate,x); }
         }
       }
       barrier();
     }
   }
   for(uint k=lane;k<2048u;k+=128u) topStore(base+k,shLoad(k));
   return;
 }

 // Stage 18: Ordered 4096-sort phase B (1 WG: step=2048 compare-swap by cell ASC).
 if(p.stage==18u) {
   for(uint k=lane;k<2048u;k+=128u) {
     uvec2 x=topLoad(k), y=topLoad(k+2048u);
     if(y.y<x.y) { topStore(k,y); topStore(k+2048u,x); }
   }
   return;
 }

 // Stage 19: Ordered 4096-sort phase C (2 WGs: step=1024..1 cell ASC -> write ordered_).
 if(p.stage==19u) {
   uint base=gl_WorkGroupID.x*2048u;
   for(uint k=lane;k<2048u;k+=128u) shStore(k,topLoad(base+k));
   barrier();
   for(uint st=1024u;st>0u;st>>=1u) {
     for(uint k=lane;k<2048u;k+=128u) {
       uint mate=k^st;
       if(mate>k) {
         uvec2 x=shLoad(k), y=shLoad(mate);
         if(y.y<x.y) { shStore(k,y); shStore(mate,x); }
       }
     }
     barrier();
   }
   for(uint k=lane;k<2048u;k+=128u) ordered[base+k]=peakFromKey(shLoad(k));
   return;
 }
}
)glsl";
inline const char* const rankRadixShader = rankRadixShaderStr.c_str();

// Single-WG 4096-element bitonic sort for a_ and ordered_ (32 KB shared memory).
// Replaces 6 multi-WG sort dispatches with 1 dispatch on GPUs with >= 32 KB LDS.
inline const std::string rankRadixSort4096ShaderStr = std::string(R"glsl(#version 450
layout(local_size_x=256) in;
struct Peak { uvec2 ratio; uint cell,valid; };
layout(std430,binding=0) readonly buffer Maxima { uint m[]; };
layout(std430,binding=1) readonly buffer Axes { uvec2 axes[]; };
layout(std430,binding=2) buffer ListA { Peak a[]; };
layout(std430,binding=3) buffer RadixScratch { uint scratch[]; };
layout(std430,binding=4) buffer Result { uint total,error,resolvedCount; };
layout(std430,binding=5) readonly buffer ProducerStamp { uint produced[]; };
layout(std430,binding=6) readonly buffer FrameStamp { uint expected[]; };
layout(std430,binding=7) buffer Ordered { Peak ordered[]; };
layout(std430,binding=8) readonly buffer Eligibility { uint availability[]; };
layout(push_constant) uniform Shape {
 uint rows,columns,base,words,guard,training,rowLimit,keep;
 int minDelay; uint selected; uvec2 minDoppler;
 uint stage,padded,span,step,fromB,prior,groupRows,groupsX,deviceLimit,fastFp32;
} p;
)glsl") + float_float::glsl + R"glsl(
const uint TOP_BASE = 6176u;
shared uvec2 shSort[4096];
Peak peakFromKey(uvec2 kv) {
 if(kv.y==0xffffffffu) return Peak(uvec2(0u),0xffffffffu,0u);
 uvec2 ratioBits=(kv.x==0x7f800000u)?uvec2(0xffffffffu,0x7fefffffu):f64_bits_from_f32_bits(kv.x);
 return Peak(ratioBits,kv.y,1u);
}
bool betterKey(uvec2 x,uvec2 y) {
 bool vx=x.y!=0xffffffffu, vy=y.y!=0xffffffffu;
 if(vx!=vy) return vx;
 if(x.x!=y.x) return x.x>y.x;
 return x.y<y.y;
}
void main() {
 uint lane=gl_LocalInvocationIndex;
 uint effK=scratch[0u];
 uint sortCap=p.span, orderedCap=p.step;
 for(uint k=lane;k<sortCap;k+=256u) {
   shSort[k]=k<effK?uvec2(scratch[TOP_BASE+2u*k],scratch[TOP_BASE+2u*k+1u]):uvec2(0u,0xffffffffu);
 }
 barrier();
 for(uint sp=2u;sp<=sortCap;sp<<=1u) {
   for(uint st=sp>>1u;st>0u;st>>=1u) {
     for(uint k=lane;k<sortCap;k+=256u) {
       uint mate=k^st;
       if(mate>k) {
         uvec2 x=shSort[k], y=shSort[mate];
         bool asc=(k&sp)==0u;
         if(asc?betterKey(y,x):betterKey(x,y)) { shSort[k]=y; shSort[mate]=x; }
       }
     }
     barrier();
   }
 }
 for(uint k=lane;k<p.keep;k+=256u) a[k]=peakFromKey(k<sortCap?shSort[k]:uvec2(0u,0xffffffffu));
 uint resolved=min(effK,p.selected!=0u?p.selected:p.keep);
 if(lane==0u) resolvedCount=resolved;
 barrier();
 for(uint k=resolved+lane;k<orderedCap;k+=256u) shSort[k]=uvec2(0u,0xffffffffu);
 barrier();
 for(uint sp=2u;sp<=orderedCap;sp<<=1u) {
   for(uint st=sp>>1u;st>0u;st>>=1u) {
     for(uint k=lane;k<orderedCap;k+=256u) {
       uint mate=k^st;
       if(mate>k) {
         uvec2 x=shSort[k], y=shSort[mate];
         bool asc=(k&sp)==0u;
         if(asc?(y.y<x.y):(y.y>x.y)) { shSort[k]=y; shSort[mate]=x; }
       }
     }
     barrier();
   }
 }
 for(uint k=lane;k<orderedCap;k+=256u) ordered[k]=peakFromKey(shSort[k]);
}
)glsl";
inline const char* const rankRadixSort4096Shader = rankRadixSort4096ShaderStr.c_str();
} // namespace blah2::integration::matched_cfar
