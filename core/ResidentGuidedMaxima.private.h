#pragma once
// Fenced resident-guided tile sink. Sparse op1 results are expanded into
// canonical row-major Cells on device for ranking and descriptor generation.
class ResidentGuidedMaxima {
 using Host=integration::resident_guided::Transaction;
 using Stamp=integration::matched_cfar::FrameStamp;
 Context& ctx_;
 uint32_t rows_,cols_,mask_;
 std::array<uint32_t,3> nextRow_{};
 std::array<std::unique_ptr<Buffer>,3> banks_;
 std::unique_ptr<Buffer> sharedBank_;
 std::array<std::unique_ptr<Kernel>,3> expand_,metrics_;
 std::unique_ptr<Buffer> state_,stamp_,partials_,noise_;
 std::unique_ptr<Kernel> finish_;
 bool singleBank_=false,compact16_=false,open_=false,finished_=false;
 uint32_t activeBank_=0,cellWords_=14u,maxTilesPerBank_=0u,partialsReadyMask_=0u;
 std::array<uint32_t,3> partialsCount_{};
 Buffer* bankPtr(uint32_t b)const{
  if(b>=3||!(mask_&(1u<<b)))return nullptr;
  return singleBank_?sharedBank_.get():banks_[b].get();
 }
public:
 struct Params {
  uint32_t count,metadataBase,outputBase,firstCell,columns,rows,pathBase,paths,trials,dense,operation,bank;
 };
private:
 struct MetricPush {
  uint32_t n,stage,bank,tiles;
  int32_t fastFp32;
  uint32_t partialBase,cellWords;
 };
 static_assert(sizeof(MetricPush)==28);
 static std::string expandSource(){
  return std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Compact {uint v[];};
layout(binding=1) readonly buffer Geometry {uint m[];};
layout(binding=2) buffer Maxima {uint outWords[];};
layout(binding=3) readonly buffer Actual {uint sourceStamp[];};
layout(binding=4) buffer Frame {uint stamp[];};
layout(binding=5) buffer Status {uint error;uint eligibility[];};
layout(push_constant) uniform P{uint count,mb,ob,base,cols,rows,pathBase,paths,trials,dense,op,bank;}p;
)glsl") + float_float::glsl + R"glsl(
uvec2 realBits(uint offset){return uvec2(m[p.mb+offset],m[p.mb+offset+1u]);}
void fail(){atomicOr(error,1u);}
void zeroOut(uint cellIdx,bool compact){
 if(compact){
  uint outAt=4u*cellIdx;
  outWords[outAt]=0u;outWords[outAt+1u]=0u;outWords[outAt+2u]=0u;outWords[outAt+3u]=0u;
 }else{
  uint outAt=14u*cellIdx;
  for(uint k=0u;k<14u;++k)outWords[outAt+k]=0u;
 }
}
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 if(p.op==2u){
  if(eligibility[3]!=0u||(eligibility[0]&~p.paths)!=0u)fail();
  for(uint k=0u;k<16u;++k)if(eligibility[4u+k]!=stamp[k])fail();
  return;
 }
 if(p.op==1u){if(i==0u && error!=0u)stamp[13]=0u;return;}
 if(i==0u)for(uint k=0u;k<16u;++k)if(sourceStamp[k]!=stamp[k])fail();
 bool isDense=(p.dense&1u)!=0u;
 bool isCompact=(p.dense&2u)!=0u;
 if((eligibility[0]&(1u<<p.bank))==0u){if(isDense)zeroOut(p.base+i,isCompact);return;}
 uint c=p.ob+8u*i,path=v[c+6u],trial=v[c+7u];
 uint localCell=isDense?i:m[p.mb+m[p.mb+550u]+i];
 if(localCell>=p.cols*p.rows){fail();return;}
 if((trial&0x80000000u)!=0u){fail();if(isDense)zeroOut(p.base+localCell,isCompact);return;}
 if(path==0xffffffffu){if(trial!=0u)fail();if(isDense)zeroOut(p.base+localCell,isCompact);return;}
 if(path>=p.paths||trial>=p.trials){fail();if(isDense)zeroOut(p.base+localCell,isCompact);return;}
 uint pathWord=p.pathBase+54u*path;
 uvec2 zx=uvec2(v[c],v[c+1u]),zy=uvec2(v[c+2u],v[c+3u]),cohB=uvec2(v[c+4u],v[c+5u]);
 uvec2 hzB=realBits(4u+2u*trial),gainB=realBits(pathWord+4u),minB=realBits(0u);
 float gainF=f32_from_f64_bits(gainB);
 if(!f64_bits_finite(zx)||!f64_bits_finite(zy)||!f64_bits_finite(cohB)||
     f64_bits_lt(cohB,minB)||f64_bits_gt(cohB,uvec2(0u,0x3ff00000u))||
     !f64_bits_finite(hzB)||!f64_bits_finite(gainB)||!(gainF>0.0)){
  fail();if(isDense)zeroOut(p.base+localCell,isCompact);return;
 }
 if(isCompact){
  uint outAt=4u*(p.base+localCell);
  uint dx=m[p.mb+pathWord+2u]&0xffu,df=m[p.mb+pathWord+3u]&0xffu;
  outWords[outAt]=floatBitsToUint(f32_from_f64_bits(zx));
  outWords[outAt+1u]=floatBitsToUint(f32_from_f64_bits(zy));
  outWords[outAt+2u]=dx|(df<<8u)|(trial<<16u);
  outWords[outAt+3u]=1u;
  return;
 }
 uint outAt=14u*(p.base+localCell);
 for(uint k=0u;k<6u;++k)outWords[outAt+k]=v[c+k];
 outWords[outAt+6u]=m[p.mb+4u+2u*trial];outWords[outAt+7u]=m[p.mb+5u+2u*trial];
 for(uint k=0u;k<2u;++k){
  outWords[outAt+8u+k]=m[p.mb+pathWord+4u+k];
  outWords[outAt+10u+k]=m[p.mb+pathWord+2u+k];
 }
 outWords[outAt+12u]=1u;
 outWords[outAt+13u]=0u;
}
)glsl";
 }
 static std::string metricSource(){
  return std::string(R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Cells {uint v[];};
layout(binding=1) buffer Partials {vec4 partials[];};
layout(binding=2) buffer Status {uint error;};
layout(binding=3) buffer Noise {uvec2 noise[];};
layout(push_constant) uniform P {uint n,stage,bank,tiles;int fastFp32;uint partialBase,cellWords;} p;
)glsl") + float_float::glsl + float_float::logGlsl + integration::matched_cfar::logMagnitudeShader + R"glsl(
shared vec4 values[128];
void main(){
 uint lane=gl_LocalInvocationID.x,tile=gl_WorkGroupID.x+gl_WorkGroupID.y*gl_NumWorkGroups.x;
 uint cell=128u*tile+lane;
 if(p.stage==0u){
  if(tile>=p.tiles)return;
  bool valid=false;
  if(p.cellWords==4u){
   uint at=4u*cell;
   valid=cell<p.n && v[at+3u]==1u;
   if(valid && (v[at+2u]&0x80000000u)!=0u)atomicOr(error,1u);
   if(p.fastFp32!=0){
    float level=0.0;
    if(valid){
     float rx=uintBitsToFloat(v[at]),ry=uintBitsToFloat(v[at+1u]);
     float ax=abs(rx),ay=abs(ry),hi=max(ax,ay),lo=min(ax,ay);
     float mag=hi==0.0?0.0:hi*sqrt(1.0+(lo/hi)*(lo/hi));
     if(isnan(mag)||isinf(mag))atomicOr(error,1u);
     else level=mag<=0.0?-300.0:max(-300.0,10.0*0.3010299956639812*log2(mag));
    }
    values[lane]=vec4(level,0.0,valid?1.0:0.0,0.0);barrier();
    for(uint s=64u;s>0u;s>>=1u){
     if(lane<s){values[lane].x+=values[lane+s].x;values[lane].z+=values[lane+s].z;}
     barrier();
    }
    if(lane==0u)partials[p.partialBase+tile]=vec4(ff_from_f32(values[0].x),ff_from_f32(values[0].z));
   }else{
    vec2 level=vec2(0.0);
    if(valid){
     float rx=uintBitsToFloat(v[at]),ry=uintBitsToFloat(v[at+1u]);
     if(rx==0.0&&ry==0.0)level=vec2(-300.0,0.0);
     else{
      level=snrAtFF(vec4(ff_from_f32(rx),ff_from_f32(ry)),vec2(0.0));
      if(!ff_finite(level))atomicOr(error,1u);
      else if(level.x<-300.0)level=vec2(-300.0,0.0);
     }
    }
    values[lane]=vec4(level,valid?1.0:0.0,0.0);barrier();
    for(uint s=64u;s>0u;s>>=1u){
     if(lane<s){values[lane]=vec4(ff_add(values[lane].xy,values[lane+s].xy),ff_add(values[lane].zw,values[lane+s].zw));}
     barrier();
    }
    if(lane==0u)partials[p.partialBase+tile]=values[0];
   }
  }else{
   uint at=14u*cell;
   valid=cell<p.n && v[at+12u]==1u;
   if(p.fastFp32!=0){
    float level=0.0;
    if(valid){
     uvec2 zx=uvec2(v[at],v[at+1u]),zy=uvec2(v[at+2u],v[at+3u]);
     if(f64_bits_is_zero(zx)&&f64_bits_is_zero(zy))level=-300.0;
     else{
      float rx=f32_from_f64_bits(zx),ry=f32_from_f64_bits(zy);
      float ax=abs(rx),ay=abs(ry),hi=max(ax,ay),lo=min(ax,ay);
      float mag=hi==0.0?0.0:hi*sqrt(1.0+(lo/hi)*(lo/hi));
      if(isnan(mag)||isinf(mag))atomicOr(error,1u);
      else level=mag<=0.0?-300.0:max(-300.0,10.0*0.3010299956639812*log2(mag));
     }
    }
    values[lane]=vec4(level,0.0,valid?1.0:0.0,0.0);barrier();
    for(uint s=64u;s>0u;s>>=1u){
     if(lane<s){values[lane].x+=values[lane+s].x;values[lane].z+=values[lane+s].z;}
     barrier();
    }
    if(lane==0u)partials[p.partialBase+tile]=vec4(ff_from_f32(values[0].x),ff_from_f32(values[0].z));
   }else{
    vec2 level=vec2(0.0);
    if(valid){
     uvec2 zx=uvec2(v[at],v[at+1u]),zy=uvec2(v[at+2u],v[at+3u]);
     if(f64_bits_is_zero(zx)&&f64_bits_is_zero(zy))level=vec2(-300.0,0.0);
     else{
      level=snrAtFF(vec4(ff_from_f64_bits(zx),ff_from_f64_bits(zy)),vec2(0.0));
      if(!ff_finite(level))atomicOr(error,1u);
      else if(level.x<-300.0)level=vec2(-300.0,0.0);
     }
    }
    values[lane]=vec4(level,valid?1.0:0.0,0.0);barrier();
    for(uint s=64u;s>0u;s>>=1u){
     if(lane<s){values[lane]=vec4(ff_add(values[lane].xy,values[lane+s].xy),ff_add(values[lane].zw,values[lane+s].zw));}
     barrier();
    }
    if(lane==0u)partials[p.partialBase+tile]=values[0];
   }
  }
 }else{
  vec2 sum=vec2(0.0),cnt=vec2(0.0);
  for(uint j=lane;j<p.tiles;j+=128u){vec4 pt=partials[p.partialBase+j];sum=ff_add(sum,pt.xy);cnt=ff_add(cnt,pt.zw);}
  values[lane]=vec4(sum,cnt);barrier();
  for(uint s=64u;s>0u;s>>=1u){
   if(lane<s){values[lane]=vec4(ff_add(values[lane].xy,values[lane+s].xy),ff_add(values[lane].zw,values[lane+s].zw));}
   barrier();
  }
  if(lane==0u){
   vec2 tot=values[0].xy,vc=values[0].zw;
   vec2 res=vc.x>0.0?ff_div(tot,vc):vec2(0.0);
   if(!ff_finite(res))atomicOr(error,1u);
   noise[p.bank]=f64_bits_from_ff(res);
  }
 }
}
)glsl";
 }
 void recordMetric(VkCommandBuffer cb,uint32_t b,bool fastFp32){
  const uint32_t partialBase=b*maxTilesPerBank_;
  const int32_t fp=fastFp32?1:0;
  if(partialsReadyMask_&(1u<<b)){
   metrics_[b]->appendWide(cb,MetricPush{1u,1u,b,partialsCount_[b],fp,partialBase,cellWords_},1u);computeBarrier(cb);
  }else{
   const uint32_t cells=rows_*cols_,tiles=(cells+127u)/128u;
   metrics_[b]->appendWide(cb,MetricPush{cells,0u,b,tiles,fp,partialBase,cellWords_},cells);computeBarrier(cb);
   metrics_[b]->appendWide(cb,MetricPush{1u,1u,b,tiles,fp,partialBase,cellWords_},1u);computeBarrier(cb);
  }
 }
 void local(const Buffer& buffer,uint64_t extent)const{
  if(&buffer.context!=&ctx_||!buffer.handle||!(buffer.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)||
      buffer.bytes<extent||buffer.bytes>ctx_.candidate.properties.limits.maxStorageBufferRange)
   throw std::invalid_argument("Resident maxima source binding invalid");
 }
public:
 ResidentGuidedMaxima(Context& ctx,uint32_t rows,uint32_t columns,uint32_t mask,bool singleBank=false,bool compact16=false)
   :ctx_(ctx),rows_(rows),cols_(columns),mask_(mask),singleBank_(singleBank),compact16_(compact16),
    cellWords_(compact16?4u:14u){
  const uint64_t cells=uint64_t(rows)*columns,bytes=cells*uint64_t(cellWords_)*4ull;
  const auto& limits=ctx_.candidate.properties.limits;
  if(!rows||!columns||!mask_||(mask_&~7u)||cells>integration::CoherentReduction::maximumCells||
      bytes>limits.maxStorageBufferRange||limits.maxPerStageDescriptorStorageBuffers<6||
      limits.maxDescriptorSetStorageBuffers<6)throw std::invalid_argument("Resident maxima geometry not admitted");
  maxTilesPerBank_=uint32_t((cells+127ull)/128ull+rows);
  const auto localFlag=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  state_=std::make_unique<Buffer>(ctx,22*4,localFlag);stamp_=std::make_unique<Buffer>(ctx,sizeof(Stamp),localFlag);
  partials_=std::make_unique<Buffer>(ctx,3ull*maxTilesPerBank_*16ull,localFlag);
  noise_=std::make_unique<Buffer>(ctx,3*sizeof(double),localFlag);
  if(singleBank_)sharedBank_=std::make_unique<Buffer>(ctx,bytes,localFlag);
  const auto expandCode=expandSource();const auto metric=metricSource();
  const std::vector<Buffer*> initial(6,stamp_.get());
  for(uint32_t b=0;b<3;++b)if(mask_&(1u<<b)){
   if(!singleBank_)banks_[b]=std::make_unique<Buffer>(ctx,bytes,localFlag);
   expand_[b]=std::make_unique<Kernel>(ctx,expandCode.c_str(),initial,sizeof(Params));
   metrics_[b]=std::make_unique<Kernel>(ctx,metric.c_str(),
    std::vector<Buffer*>{bankPtr(b),partials_.get(),state_.get(),noise_.get()},sizeof(MetricPush));
  }
  finish_=std::make_unique<Kernel>(ctx,expandCode.c_str(),
    std::vector<Buffer*>{stamp_.get(),stamp_.get(),stamp_.get(),stamp_.get(),stamp_.get(),state_.get()},sizeof(Params));
 }
 void begin(VkCommandBuffer cb,const Stamp& frame,Buffer* eligibility=nullptr){
  if(singleBank_)throw std::logic_error("Single-bank resident maxima requires beginBank");
  if(!cb||!frame.valid()||frame.batch)throw std::invalid_argument("Resident maxima frame identity invalid");
  if(eligibility)local(*eligibility,21*4);
  barrier(cb);
  for(auto& bank:banks_)if(bank)vkCmdFillBuffer(cb,bank->handle,0,bank->bytes,0);
  vkCmdFillBuffer(cb,state_->handle,0,4,0);
  vkCmdUpdateBuffer(cb,stamp_->handle,0,sizeof(frame),&frame);
  if(eligibility){
   // Capture this frame's pilot-dependent mask before reusing any bindings.
   const VkBufferCopy copy{0,4,21*4};vkCmdCopyBuffer(cb,eligibility->handle,state_->handle,1,&copy);
  }else{
   std::array<uint32_t,21> allowed{};allowed[0]=mask_;
   std::memcpy(allowed.data()+4,&frame,sizeof(frame));
   vkCmdUpdateBuffer(cb,state_->handle,4,sizeof(allowed),allowed.data());
  }
  barrier(cb);const Params validate{1,0,0,0,0,0,0,mask_,0,0,2,0};
  finish_->appendWide(cb,validate,1);barrier(cb);nextRow_={};partialsReadyMask_=0u;partialsCount_={};open_=true;finished_=false;
 }
 void beginMask(VkCommandBuffer cb,uint32_t activeMask,const Stamp& frame,Buffer* eligibility=nullptr,bool clearBanks=false){
  if(singleBank_)throw std::logic_error("Single-bank resident maxima requires beginBank");
  if(!cb||!frame.valid()||frame.batch||!activeMask||(activeMask&~mask_))throw std::invalid_argument("Resident maxima frame mask invalid");
  if(eligibility)local(*eligibility,21*4);
  barrier(cb);
  if(clearBanks)for(uint32_t b=0;b<3;++b)if((activeMask&(1u<<b))&&banks_[b])vkCmdFillBuffer(cb,banks_[b]->handle,0,banks_[b]->bytes,0);
  vkCmdFillBuffer(cb,state_->handle,0,4,0);
  vkCmdUpdateBuffer(cb,stamp_->handle,0,sizeof(frame),&frame);
  if(eligibility){
   const VkBufferCopy copy{0,4,21*4};vkCmdCopyBuffer(cb,eligibility->handle,state_->handle,1,&copy);
  }else{
   std::array<uint32_t,21> allowed{};allowed[0]=activeMask;
   std::memcpy(allowed.data()+4,&frame,sizeof(frame));
   vkCmdUpdateBuffer(cb,state_->handle,4,sizeof(allowed),allowed.data());
  }
  barrier(cb);const Params validate{1,0,0,0,0,0,0,activeMask,0,0,2,0};
  finish_->appendWide(cb,validate,1);barrier(cb);nextRow_={};partialsReadyMask_=0u;partialsCount_={};open_=true;finished_=false;
 }
 void beginBank(VkCommandBuffer cb,uint32_t bank,uint32_t activeMask,const Stamp& frame,Buffer* eligibility=nullptr,bool clearBank=false){
  Buffer* target=bankPtr(bank);
  if(!cb||!frame.valid()||frame.batch||!target||!(activeMask&(1u<<bank))||(activeMask&~mask_))
   throw std::invalid_argument("Resident maxima single-bank identity invalid");
  if(eligibility)local(*eligibility,21*4);
  barrier(cb);
  if(clearBank)vkCmdFillBuffer(cb,target->handle,0,target->bytes,0);
  vkCmdFillBuffer(cb,state_->handle,0,4,0);
  vkCmdUpdateBuffer(cb,stamp_->handle,0,sizeof(frame),&frame);
  if(eligibility){
   const VkBufferCopy copy{0,4,21*4};vkCmdCopyBuffer(cb,eligibility->handle,state_->handle,1,&copy);
  }else{
   std::array<uint32_t,21> allowed{};allowed[0]=activeMask;
   std::memcpy(allowed.data()+4,&frame,sizeof(frame));
   vkCmdUpdateBuffer(cb,state_->handle,4,sizeof(allowed),allowed.data());
  }
  barrier(cb);const Params validate{1,0,0,0,0,0,0,activeMask,0,0,2,0};
  finish_->appendWide(cb,validate,1);barrier(cb);nextRow_={};partialsReadyMask_=0u;partialsCount_={};activeBank_=bank;open_=true;finished_=false;
 }
 // All source/compact/metadata buffers must belong to this tile until its
 // queue fence. Independent banks own independent descriptor sets.
 void appendBank(VkCommandBuffer cb,uint32_t bank,uint32_t firstRow,uint32_t tileRows,
     Buffer& compact,Buffer& meta,Buffer& actual,Params params,bool fixedBankBindings=false){
  Buffer* target=bankPtr(bank);
  if(!cb||!open_||!target||(singleBank_&&bank!=activeBank_)||!tileRows||firstRow!=nextRow_[bank]||
      firstRow>rows_||tileRows>rows_-firstRow||params.count>uint64_t(tileRows)*cols_)
   throw std::invalid_argument("Resident maxima tile coverage is discontinuous");
  local(compact,(uint64_t(params.outputBase)+8ull*params.count)*4);
  local(meta,(uint64_t(params.metadataBase)+params.pathBase+54ull*params.paths)*4);local(actual,sizeof(Stamp));
  params.firstCell=firstRow*cols_;params.columns=cols_;params.rows=tileRows;params.operation=0;params.bank=bank;
  if(compact16_)params.dense|=2u;
  if(!fixedBankBindings||!firstRow)expand_[bank]->bindBuffers({&compact,&meta,target,&actual,stamp_.get(),state_.get()});
  // Verify every stamp word even when this sparse tile has <16 outputs.
  // Invocation zero compares the entire producer identity.
  if(!params.count)throw std::invalid_argument("Resident maxima tile has no addressed output");
  computeBarrier(cb);expand_[bank]->appendWide(cb,params,params.count);
  computeBarrier(cb);nextRow_[bank]+=tileRows;partialsReadyMask_&=~(1u<<bank);
 }
 void advanceFusedRows(uint32_t activeMask,uint32_t firstRow,uint32_t tileRows,uint32_t tileWorkgroups){
  if(!open_||singleBank_||!activeMask||(activeMask&~mask_)||!tileRows||firstRow>rows_||tileRows>rows_-firstRow)
   throw std::invalid_argument("Resident maxima fused tile coverage invalid");
  for(uint32_t b=0;b<3;++b)if(activeMask&(1u<<b)){
   if(!banks_[b]||firstRow!=nextRow_[b]||partialsCount_[b]+tileWorkgroups>maxTilesPerBank_)
    throw std::invalid_argument("Resident maxima fused tile discontinuity");
   nextRow_[b]+=tileRows;
   partialsCount_[b]+=tileWorkgroups;
   partialsReadyMask_|=(1u<<b);
  }
 }
 void appendTile(VkCommandBuffer cb,const Host& tx,uint32_t firstRow,Buffer& compact,Buffer& meta,Buffer& actual){
  if(tx.geometry.columns!=cols_||(tx.geometry.bankMask&~mask_))
   throw std::invalid_argument("Resident maxima tile dimensions differ");
  for(const auto& b:tx.dispatch.banks){
   const auto& p=b.push;
   appendBank(cb,b.slot,firstRow,tx.geometry.rowCount,compact,meta,actual,
    {p.count,p.metadataBase,p.outputBase,0,0,0,p.pathBase,
     uint32_t(tx.requests[b.slot]->pathValues().size()),p.trials,uint32_t(tx.geometry.banks[b.slot].dense),0});
  }
 }
 void finish(VkCommandBuffer cb,bool fastFp32=false){
  if(singleBank_)throw std::logic_error("Single-bank resident maxima requires finishBank");
  if(!cb||!open_)throw std::logic_error("Resident maxima frame unavailable");
  for(uint32_t b=0;b<3;++b)if(banks_[b]&&nextRow_[b]!=rows_)
   throw std::logic_error("Resident maxima frame missing rows");
  for(uint32_t b=0;b<3;++b)if(banks_[b])recordMetric(cb,b,fastFp32);
  const Params p{1,0,0,0,0,0,0,0,0,0,1};finish_->appendWide(cb,p,1);barrier(cb);open_=false;finished_=true;
 }
 void finishMask(VkCommandBuffer cb,uint32_t activeMask,bool fastFp32=false){
  if(singleBank_)throw std::logic_error("Single-bank resident maxima requires finishBank");
  if(!cb||!open_||!activeMask||(activeMask&~mask_))throw std::logic_error("Resident maxima mask unavailable");
  for(uint32_t b=0;b<3;++b)if((activeMask&(1u<<b))&&nextRow_[b]!=rows_)
   throw std::logic_error("Resident maxima frame missing rows");
  for(uint32_t b=0;b<3;++b)if(activeMask&(1u<<b))recordMetric(cb,b,fastFp32);
  const Params p{1,0,0,0,0,0,0,0,0,0,1};finish_->appendWide(cb,p,1);computeBarrier(cb);open_=false;finished_=true;
 }
 void finishBank(VkCommandBuffer cb,uint32_t bank,bool fastFp32=false){
  if(!cb||!open_||!bankPtr(bank)||(singleBank_&&bank!=activeBank_))throw std::logic_error("Resident maxima bank unavailable");
  if(nextRow_[bank]!=rows_)throw std::logic_error("Resident maxima bank missing rows");
  recordMetric(cb,bank,fastFp32);
  const Params p{1,0,0,0,0,0,0,0,0,0,1};finish_->appendWide(cb,p,1);barrier(cb);open_=false;finished_=true;
 }
 void abort() noexcept {open_=false;finished_=false;}
 bool singleBank()const{return singleBank_;}
 bool compact16()const{return compact16_;}
 uint32_t cellWords()const{return cellWords_;}
 uint32_t maxTilesPerBank()const{return maxTilesPerBank_;}
 bool isOpen()const{return open_;}
 Buffer* rawBankBuffer(uint32_t b)const{return bankPtr(b);}
 Buffer& rawNoiseBuffer()const{return *noise_;}
 Buffer& partialsBuffer()const{return *partials_;}
 Buffer& stampBuffer()const{return *stamp_;}
 Buffer& bankBuffer(uint32_t b)const{
  if(!finished_)throw std::logic_error("Resident maxima frame not sealed");
  Buffer* target=bankPtr(b);
  if(!target||(singleBank_&&b!=activeBank_))throw std::out_of_range("Resident maxima bank absent");
  return *target;
 }
 Buffer& problemBuffer()const{return *state_;}
 Buffer& noiseBuffer()const{
  if(!finished_)throw std::logic_error("Resident maxima noise not sealed");
  return *noise_;
 }
 Buffer& identityBuffer()const{
  if(!finished_)throw std::logic_error("Resident maxima identity not sealed");
  return *stamp_;
 }
};
