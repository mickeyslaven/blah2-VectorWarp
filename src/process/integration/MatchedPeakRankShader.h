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
 uint stage,padded,span,step,fromB,prior,groupRows,groupsX,deviceLimit;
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
 if(p.words==5u) {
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
Peak score(uint col,uint row) {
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
} // namespace blah2::integration::matched_cfar
