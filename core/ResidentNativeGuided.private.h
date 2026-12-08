#pragma once
#include "ResidentNativeGuidedShader.h"
// Full-bank preparation from retained signal and immutable motion geometry.
// The projection workspace is bounded by a row tile; each op1 output is
// expanded into persistent per-bank storage before that workspace is reused.
class ResidentNativeGuided {
 using Plan=integration::matched_cfar::DescriptorPlan;
 using Shape=integration::matched_cfar::DescriptorShape;
 using Reduce=integration::coherent_gpu::ReductionPush;
 struct Commands {uint32_t count,stage,first,ny,nx,rows,bank,depth,dx,df,beams,fp32,paths,guide,powerFp32,ageBegin,ageEnd,slotsPerRow,flags;};
 struct Bank {
  std::unique_ptr<Buffer> metadata;
  std::unique_ptr<Kernel> projection;
  // Words preceding the per-tile row table are immutable until the phase
  // controls or geometry change. Only a successful submission seals them.
  std::array<uint32_t,556> header{};
  bool headerSealed=false,headerRecorded=false;
 };
 Context& ctx_;
 ResidentGuidedConsumer reduction_;
 const uint32_t rows_,cols_;
 std::array<Bank,3> slots_;
 std::unique_ptr<Buffer> beams_,samples_,compact_,fusedMeta_;
 std::array<uint32_t,128> fusedHeader_{};
 bool fusedHeaderSealed_=false,fusedHeaderRecorded_=false;
 void reserve(std::unique_ptr<Buffer>& buffer,uint64_t bytes){
  if(!bytes||bytes>ctx_.candidate.properties.limits.maxStorageBufferRange)
   throw std::invalid_argument("Native coherent bank exceeds storage range");
  if(!buffer||buffer->bytes<bytes){buffer.reset();buffer=std::make_unique<Buffer>(ctx_,bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);}
 }
 static std::array<uint32_t,557> header(const Plan& plan,uint32_t path,uint32_t guide){
  using namespace integration::coherent_gpu;
  integration::CoherentReduction::Request req;
  const auto& s=plan.shape;req.depth=s.depth;req.phaseTrials=s.phases;
  req.minimumCoherence=plan.minimumCoherence;req.rootDepth=plan.pool[s.root].real();req.offsetsHz=plan.offsetsHz;
  for(uint32_t ph=0;ph<s.phases;++ph)for(uint32_t age=0;age<s.depth;++age)
   req.residualPhase[ph][age]=plan.pool[s.residuals+ph*s.depth+age];
  std::array<uint32_t,557> words{};
  metadata::pack(words.data(),req,{},path,0,guide,0,metadata::canonicalTransformDirection(req),false,false);
  words[553]=s.beams?2u:0u;return words;
 }
 static bool packFusedHeader(uint32_t mask,const std::array<Plan,3>& plans,
     std::array<uint32_t,128>& words,bool& refinePhase){
  using namespace integration::coherent_gpu;
  words={}; bool seen=false; refinePhase=false;
  const auto f32Bits=[](float v){uint32_t u=0;std::memcpy(&u,&v,4);return u;};
  for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi)){
   const auto& pl=plans[bi]; const auto& s=pl.shape;
   const bool bankRefine=s.phases>1u;
   if(!seen){refinePhase=bankRefine;seen=true;}
   else if(refinePhase!=bankRefine)return false;
   integration::CoherentReduction::Request req;
   req.depth=s.depth;req.phaseTrials=s.phases;
   req.minimumCoherence=pl.minimumCoherence;req.rootDepth=pl.pool[s.root].real();req.offsetsHz=pl.offsetsHz;
   for(uint32_t ph=0;ph<s.phases;++ph)for(uint32_t age=0;age<s.depth;++age)
    req.residualPhase[ph][age]=pl.pool[s.residuals+ph*s.depth+age];
   const uint32_t dir=metadata::canonicalTransformDirection(req);
   if(bankRefine&&dir==0u)return false;
   words[bi]=f32Bits(float(pl.minimumCoherence));
   words[3u+bi]=f32Bits(float(1.0/pl.pool[s.root].real()));
   words[6u+bi]=dir;
   words[9u+bi]=s.phases;
   for(uint32_t t=0;t<16u;++t){
    const double hz=pl.offsetsHz[t];
    std::memcpy(words.data()+12u+32u*bi+2u*t,&hz,sizeof(double));
   }
  }
  return seen;
 }
public:
 ResidentNativeGuided(Context& ctx,uint32_t rows,uint32_t columns)
  :ctx_(ctx),reduction_(ctx),rows_(rows),cols_(columns){
  if(!rows||!columns||uint64_t(rows)*columns>integration::CoherentReduction::maximumCells||
     ctx.candidate.properties.limits.maxPerStageDescriptorStorageBuffers<15||
     ctx.candidate.properties.limits.maxDescriptorSetStorageBuffers<15)
   throw std::invalid_argument("Native coherent bank device geometry unavailable");
  reserve(beams_,uint64_t(rows)*columns*4);
 }
 void prewarm(bool refineDopplerPhase){
  Buffer dummy(ctx_,16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  std::vector<Buffer*> bindings(15,&dummy);
  const auto shader=resident_native_guided::shader();
  for(auto& b:slots_)if(!b.projection)b.projection=std::make_unique<Kernel>(ctx_,shader.c_str(),bindings,sizeof(Commands));
  reduction_.prewarmNativeBanks(refineDopplerPhase);
 }
 Buffer& beamBuffer()const{return *beams_;}
 struct OrdinaryInput {gpu_postprocess::OrdinaryWinners winners;Buffer& temporalBanks;Buffer& powers;Buffer& angles;Buffer& fused;bool powerFloat32=false;};
 // beginBank(plan) on the descriptor owner precedes this operation. Keep all
 // bound bank resources alive and unmodified until the submission is fenced.
 bool recordBank(VkCommandBuffer cb,const Plan& plan,MatchedDescriptorVulkan& geometry,
       gpu_postprocess::Stage& post,Buffer& fused,ResidentCafHistory& source,ResidentGuidedMaxima& output){
  if(!post.temporalBanksBuffer())throw std::invalid_argument("Native coherent temporal banks absent");
  return recordBank(cb,plan,geometry,OrdinaryInput{post.ordinaryWinners(),*post.temporalBanksBuffer(),
    post.powerHistoryFloat32()?post.integration32Buffer():post.integrationBuffer(),post.angleHistoryBuffer(),fused,post.powerHistoryFloat32()},source,output);
 }
 bool recordBank(VkCommandBuffer cb,const Plan& plan,MatchedDescriptorVulkan& geometry,
       const OrdinaryInput& input,ResidentCafHistory& source,ResidentGuidedMaxima& output){
  const auto& s=plan.shape;const uint64_t cellsTotal=uint64_t(rows_)*cols_;
  const auto fits=[&](const Buffer& b,uint64_t bytes){return &b.context==&ctx_&&b.handle&&
   b.bytes>=bytes&&b.bytes<=ctx_.candidate.properties.limits.maxStorageBufferRange;};
  if(!cb||!plan.valid()||s.rows!=rows_||s.columns!=cols_||source.available()<s.depth||
     !plan.float32||source.buffer().bytes!=uint64_t(s.sourceSamples)*8||
     std::memcmp(&source.ages()[0].stamp,&plan.frame,sizeof(plan.frame))||
     input.winners.layout.cells!=cellsTotal||!fits(input.winners.metadata,98*4)||!fits(input.winners.scratch,input.winners.layout.bytes)||
     !fits(input.fused,cellsTotal*16)||!fits(input.temporalBanks,uint64_t(s.bank+2)*cellsTotal*8)||
     !fits(input.powers,uint64_t(s.depth)*cellsTotal*(input.powerFloat32?4ull:8ull))||!fits(input.angles,4))
   throw std::invalid_argument("Native coherent geometry or frame identity differs");
  // Each selected projection samples only the exact shapes present in the
  // immutable plan uploaded by this owner; mixing frames could fabricate votes.
  if(!geometry.matchesPlan(plan))throw std::invalid_argument("Native coherent descriptor plan differs");
  geometry.recordPlanUpload(cb);
  const uint32_t nDf=2u*s.df+1u, motions=(2u*s.dx+1u)*nDf;
  const bool dedup=(s.beams==0u && plan.float32);
  const uint32_t slotsPerRow=dedup?(1u+nDf*(s.depth-1u)):(s.beams?s.depth:motions*s.depth);
  const uint64_t sampleStride=plan.float32?8ull:16ull;
  const uint64_t rowBytes=uint64_t(cols_)*(slotsPerRow*sampleStride+8*4+4)+uint64_t(motions)*54*4+4;
  const uint64_t budget=std::min<uint64_t>({integration::CoherentReduction::maximumBytes,
    uint64_t(32)<<20,ctx_.candidate.properties.limits.maxStorageBufferRange});
  if(budget<4096||rowBytes>budget-4096)throw std::invalid_argument("Native coherent row exceeds workspace limit");
  const uint32_t tile=uint32_t(std::min<uint64_t>({rows_,96u,(budget-4096)/rowBytes}));
  const uint32_t path=(556u+tile+2u)&~1u,guide=path+54u*tile*motions;
  const uint32_t cells=tile*cols_;
  auto& b=slots_[s.bank];
  if(!b.metadata||b.metadata->bytes<uint64_t(guide+cells)*4)b.headerSealed=false;
  reserve(b.metadata,uint64_t(guide+cells)*4);reserve(samples_,uint64_t(cells)*slotsPerRow*sampleStride);
  reserve(compact_,uint64_t(cells)*8*4);
  const auto& view=input.winners;
  std::vector<Buffer*> bindings{&view.metadata,&view.scratch,&input.temporalBanks,&input.powers,
   &input.angles,&input.fused,&geometry.geometryRowBuffer(),&geometry.geometryProfileBuffer(),
   &geometry.poolBuffer(),&source.buffer(),b.metadata.get(),samples_.get(),beams_.get(),&output.problemBuffer(),
   &geometry.pool32Buffer()};
  if(b.projection)b.projection->bindBuffers(bindings);
  else {const auto shader=resident_native_guided::shader();b.projection=std::make_unique<Kernel>(ctx_,shader.c_str(),bindings,sizeof(Commands));}
  const uint32_t lanes=1u;
  const bool hoistPhase=dedup&&!reduction_.portable()&&geometry.bankPhaseHoistable(s.bank);
  Reduce request{cells,cols_,s.depth,s.phases,path,0,0,0,s.beams?0u:motions};
  auto& op1=reduction_.prepareNativeBank(request,*b.metadata,*samples_,*compact_,lanes,hoistPhase);
  const auto words=header(plan,path,guide);
  const bool uploadHeader=!b.headerSealed||!std::equal(b.header.begin(),b.header.end(),words.begin());
  b.headerRecorded=false;
  if(uploadHeader){
   b.headerSealed=false;std::copy_n(words.begin(),b.header.size(),b.header.begin());
   vkCmdUpdateBuffer(cb,b.metadata->handle,0,sizeof(b.header),b.header.data());barrier(cb);
  }
  const uint32_t pFlags=hoistPhase?1u:0u;
  for(uint32_t first=0;first<rows_;first+=tile){
   const uint32_t n=std::min(tile,rows_-first),count=n*cols_;
   Commands p{0,0,first,n,cols_,rows_,s.bank,s.depth,s.dx,s.df,s.beams,uint32_t(plan.float32?2u:0u),path,guide,uint32_t(input.powerFloat32?1u:0u),0u,0u,slotsPerRow,pFlags};
   const auto step=[&](uint32_t stage,uint32_t invocations){
    p.stage=stage;p.count=invocations;b.projection->appendWide(cb,p,invocations);computeBarrier(cb);
   };
   if(s.beams){step(0,count);step(1,count*128);step(2,count*s.depth);step(3,n*motions);}
   else if(dedup){
    const uint32_t colBlocks=(cols_+127u)/128u;
    p.stage=4;p.ageBegin=0;p.ageEnd=1;p.count=count;b.projection->appendWide(cb,p,count);
    p.ageBegin=1;p.ageEnd=s.depth;p.count=n*nDf*(s.depth-1u)*colBlocks*128u;b.projection->appendWide(cb,p,p.count);
    computeBarrier(cb);
    step(5,n*motions);
   }else{step(2,count*s.depth*motions);step(3,n*motions);}
   request.count=count;reduction_.recordNativeBank(cb,op1,request,plan.minimumCoherence,lanes);computeBarrier(cb);
   output.appendBank(cb,s.bank,first,n,*compact_,*b.metadata,source.identityBuffer(),
    {count,0,0,0,0,0,path,n*motions,s.phases,1,0},true);
  }
  b.headerRecorded=uploadHeader;
  return uploadHeader;
 }
 // Single-pass fused 3-bank fastFp32 reduction (scalar beams==0). Writes either
 // 16 B compact bank cells (when output.compact16()) or 56 B canonical cells
 // directly into ResidentGuidedMaxima, along with per-workgroup noise partials.
 void recordFusedMultiBankFast32(VkCommandBuffer cb,uint32_t mask,const std::array<Plan,3>& plans,
       MatchedDescriptorVulkan& geometry,ResidentCafHistory& source,ResidentGuidedMaxima& output){
  if(!cb||!mask||(mask&~7u)||output.singleBank()||!output.isOpen()||reduction_.portable())
   throw std::invalid_argument("Native coherent fused multi-bank unavailable");
  uint32_t maxBank=0, minBank0=3;
  bool hoistPhase=true, refInit=false;
  uint32_t refDx=0, refDf=0;
  for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi)){
   maxBank=bi;
   if(minBank0==3)minBank0=bi;
   const auto& pl=plans[bi]; const auto& s=pl.shape;
   if(!pl.valid()||s.bank!=bi||s.rows!=rows_||s.columns!=cols_||s.beams!=0u||!pl.float32||
      source.activeAvailable()<s.depth||source.buffer().bytes!=uint64_t(s.sourceSamples)*8||
      std::memcmp(&source.activeTopStamp(),&pl.frame,sizeof(pl.frame))||
      !geometry.matchesBankPlan(bi,pl)||!geometry.bankZeroAge0Shift(bi)||!output.rawBankBuffer(bi))
    throw std::invalid_argument("Native coherent fused multi-bank plan differs");
   if(!refInit){refDx=s.dx;refDf=s.df;refInit=true;}
   else if(s.dx!=refDx||s.df!=refDf)throw std::invalid_argument("Native coherent fused motion geometry differs");
   hoistPhase&=geometry.bankPhaseHoistable(bi);
   geometry.recordBankUpload(cb,bi);
  }
  std::array<uint32_t,128> hdr{};
  bool refinePhase=false;
  if(!packFusedHeader(mask,plans,hdr,refinePhase))
   throw std::invalid_argument("Native coherent fused multi-bank requires canonical phase banks");
  const uint32_t nDx=2u*refDx+1u, nDf=2u*refDf+1u, motions=nDx*nDf;
  const uint32_t maxDepth=plans[maxBank].shape.depth, slotsPerRow=1u+nDf*(maxDepth-1u);
  const uint64_t rowBytes=uint64_t(cols_)*(slotsPerRow*8ull)+uint64_t(motions)*integration::coherent_gpu::fusedPathWords*4ull;
  const uint64_t budget=std::min<uint64_t>({integration::CoherentReduction::maximumBytes,
    uint64_t(32)<<20,ctx_.candidate.properties.limits.maxStorageBufferRange});
  if(budget<4096||rowBytes>budget-4096)throw std::invalid_argument("Native coherent fused row exceeds workspace limit");
  const uint32_t tile=uint32_t(std::min<uint64_t>({rows_,96u,(budget-4096)/rowBytes}));
  const uint32_t cells=tile*cols_;
  const uint64_t metaBytes=uint64_t(integration::coherent_gpu::fusedHeaderWords+tile*motions*integration::coherent_gpu::fusedPathWords)*4ull;
  if(!fusedMeta_||fusedMeta_->bytes<metaBytes)fusedHeaderSealed_=false;
  reserve(fusedMeta_,metaBytes);
  reserve(samples_,uint64_t(cells)*slotsPerRow*8ull);
  Buffer* dummy=&output.problemBuffer();
  const auto shader=resident_native_guided::shader();
  for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi)){
   auto& b=slots_[bi];
   std::vector<Buffer*> bindings{dummy,dummy,dummy,dummy,dummy,dummy,
    &geometry.bankRowBuffer(bi),&geometry.bankProfileBuffer(bi),&geometry.bankPoolBuffer(bi),
    &source.buffer(),fusedMeta_.get(),samples_.get(),beams_.get(),&output.problemBuffer(),
    &geometry.bankPool32Buffer(bi)};
   if(b.projection)b.projection->bindBuffers(bindings);
   else b.projection=std::make_unique<Kernel>(ctx_,shader.c_str(),bindings,sizeof(Commands));
  }
  const bool uploadHdr=!fusedHeaderSealed_||!std::equal(fusedHeader_.begin(),fusedHeader_.end(),hdr.begin());
  fusedHeaderRecorded_=uploadHdr;
  if(uploadHdr){
   fusedHeaderSealed_=false;fusedHeader_=hdr;
   vkCmdUpdateBuffer(cb,fusedMeta_->handle,0,sizeof(fusedHeader_),fusedHeader_.data());
  }
  Buffer* out0=output.rawBankBuffer(0)?output.rawBankBuffer(0):output.rawBankBuffer(maxBank);
  Buffer* out1=output.rawBankBuffer(1)?output.rawBankBuffer(1):output.rawBankBuffer(maxBank);
  Buffer* out2=output.rawBankBuffer(2)?output.rawBankBuffer(2):output.rawBankBuffer(maxBank);
  std::vector<Buffer*> fusedBindings{fusedMeta_.get(),samples_.get(),out0,out1,out2,
   &output.partialsBuffer(),&source.activeIdentityBuffer(),&output.stampBuffer(),&output.problemBuffer()};
  auto& fusedKernel=reduction_.prepareFusedNativeBanks(refinePhase,hoistPhase,output.compact16(),fusedBindings);
  barrier(cb);
  const uint32_t colBlocks=(cols_+127u)/128u;
  const uint32_t baseFlags=(hoistPhase?1u:0u)|(mask<<1u);
  uint32_t partialBase=0u;
  for(uint32_t first=0;first<rows_;first+=tile){
   const uint32_t n=std::min(tile,rows_-first), count=n*cols_, tileWgs=n*colBlocks;
   uint32_t prevDepth=0u;
   for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi)){
    const auto& s=plans[bi].shape;
    const uint32_t ageBegin=prevDepth, ageEnd=s.depth;
    prevDepth=ageEnd;
    if(ageBegin==0u){
     Commands p0{count,4u,first,n,cols_,rows_,bi,s.depth,s.dx,s.df,0u,2u,0u,0u,0u,0u,1u,slotsPerRow,baseFlags};
     slots_[bi].projection->appendWide(cb,p0,count);
     const uint32_t inv=n*nDf*(ageEnd-1u)*colBlocks*128u;
     Commands p1{inv,4u,first,n,cols_,rows_,bi,s.depth,s.dx,s.df,0u,2u,0u,0u,0u,1u,ageEnd,slotsPerRow,baseFlags};
     slots_[bi].projection->appendWide(cb,p1,inv);
    }else{
     const uint32_t inv=n*nDf*(ageEnd-ageBegin)*colBlocks*128u;
     Commands pa{inv,4u,first,n,cols_,rows_,bi,s.depth,s.dx,s.df,0u,2u,0u,0u,0u,ageBegin,ageEnd,slotsPerRow,baseFlags};
     slots_[bi].projection->appendWide(cb,pa,inv);
    }
    const uint32_t metaFlags=baseFlags|(bi==minBank0?16u:0u);
    Commands pm{n*motions,6u,first,n,cols_,rows_,bi,s.depth,s.dx,s.df,0u,2u,0u,0u,0u,ageBegin,ageEnd,slotsPerRow,metaFlags};
    slots_[bi].projection->appendWide(cb,pm,n*motions);
   }
   computeBarrier(cb);
   const integration::coherent_gpu::FusedReductionPush push{
    n,first*cols_,cols_,nDx,nDf,slotsPerRow,mask,partialBase,output.maxTilesPerBank(),
    int32_t(refDx),int32_t(refDf),first==0u?1u:0u};
   reduction_.recordFusedNativeBanks(cb,fusedKernel,push,tileWgs*128u);
   output.advanceFusedRows(mask,first,n,tileWgs);
   partialBase+=tileWgs;
   computeBarrier(cb);
  }
 }
 void recordMultiBank(VkCommandBuffer cb,uint32_t mask,const std::array<Plan,3>& plans,MatchedDescriptorVulkan& geometry,
       gpu_postprocess::Stage& post,Buffer& fused,ResidentCafHistory& source,ResidentGuidedMaxima& output){
  if(!post.temporalBanksBuffer())throw std::invalid_argument("Native coherent temporal banks absent");
  const OrdinaryInput input{post.ordinaryWinners(),*post.temporalBanksBuffer(),
    post.powerHistoryFloat32()?post.integration32Buffer():post.integrationBuffer(),post.angleHistoryBuffer(),fused,post.powerHistoryFloat32()};
  const uint64_t cellsTotal=uint64_t(rows_)*cols_;
  const auto fits=[&](const Buffer& b,uint64_t bytes){return &b.context==&ctx_&&b.handle&&
   b.bytes>=bytes&&b.bytes<=ctx_.candidate.properties.limits.maxStorageBufferRange;};
  if(!cb||!mask||(mask&~7u)||input.winners.layout.cells!=cellsTotal||!fits(input.winners.metadata,98*4)||
     !fits(input.winners.scratch,input.winners.layout.bytes)||!fits(input.fused,cellsTotal*16)||!fits(input.angles,4))
   throw std::invalid_argument("Native coherent multi-bank input differs");
  uint32_t maxBank=0, minBank0=3, minBank1=3;
  bool canFuse=!reduction_.portable()&&!output.singleBank()&&output.isOpen();
  bool refInit=false; uint32_t refDx=0, refDf=0;
  for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi)){
   maxBank=bi;
   if(minBank0==3)minBank0=bi;
   if(bi>=1&&minBank1==3)minBank1=bi;
   const auto& pl=plans[bi]; const auto& s=pl.shape;
   if(!pl.valid()||s.bank!=bi||s.rows!=rows_||s.columns!=cols_||s.beams!=0u||!pl.float32||
      source.available()<s.depth||source.buffer().bytes!=uint64_t(s.sourceSamples)*8||
      std::memcmp(&source.ages()[0].stamp,&pl.frame,sizeof(pl.frame))||
      !fits(input.temporalBanks,uint64_t(s.bank+2)*cellsTotal*8)||
      !fits(input.powers,uint64_t(s.depth)*cellsTotal*(input.powerFloat32?4ull:8ull))||
      !geometry.matchesBankPlan(bi,pl))
    throw std::invalid_argument("Native coherent multi-bank plan differs");
   if(!refInit){refDx=s.dx;refDf=s.df;refInit=true;}
   else if(s.dx!=refDx||s.df!=refDf)canFuse=false;
   canFuse&=geometry.bankZeroAge0Shift(bi)&&(output.rawBankBuffer(bi)!=nullptr);
  }
  if(canFuse){
   std::array<uint32_t,128> hdr{}; bool refinePhase=false;
   if(packFusedHeader(mask,plans,hdr,refinePhase)){
    recordFusedMultiBankFast32(cb,mask,plans,geometry,source,output);
    return;
   }
  }
  for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi))geometry.recordBankUpload(cb,bi);
  const auto& refShape=plans[maxBank].shape;
  const uint32_t nDf=2u*refShape.df+1u, motions=(2u*refShape.dx+1u)*nDf;
  const uint32_t maxDepth=refShape.depth, slotsPerRow=1u+nDf*(maxDepth-1u);
  const uint64_t rowBytes=uint64_t(cols_)*(slotsPerRow*8ull+8*4+4)+uint64_t(motions)*54*4+4;
  const uint64_t budget=std::min<uint64_t>({integration::CoherentReduction::maximumBytes,
    uint64_t(32)<<20,ctx_.candidate.properties.limits.maxStorageBufferRange});
  if(budget<4096||rowBytes>budget-4096)throw std::invalid_argument("Native coherent row exceeds workspace limit");
  const uint32_t tile=uint32_t(std::min<uint64_t>({rows_,96u,(budget-4096)/rowBytes}));
  const uint32_t path=(556u+tile+2u)&~1u, guide=path+54u*tile*motions;
  const uint32_t cells=tile*cols_;
  reserve(samples_,uint64_t(cells)*slotsPerRow*8ull);
  reserve(compact_,uint64_t(cells)*8*4);
  const auto& view=input.winners;
  std::array<Kernel*,3> op1{};
  std::array<Reduce,3> requests{};
  const auto shader=resident_native_guided::shader();
  for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi)){
   const auto& pl=plans[bi]; const auto& s=pl.shape;
   auto& b=slots_[bi];
   if(!b.metadata||b.metadata->bytes<uint64_t(guide+cells)*4)b.headerSealed=false;
   reserve(b.metadata,uint64_t(guide+cells)*4);
   std::vector<Buffer*> bindings{&view.metadata,&view.scratch,&input.temporalBanks,&input.powers,
    &input.angles,&input.fused,&geometry.bankRowBuffer(bi),&geometry.bankProfileBuffer(bi),
    &geometry.bankPoolBuffer(bi),&source.buffer(),b.metadata.get(),samples_.get(),beams_.get(),&output.problemBuffer(),
    &geometry.bankPool32Buffer(bi)};
   if(b.projection)b.projection->bindBuffers(bindings);
   else b.projection=std::make_unique<Kernel>(ctx_,shader.c_str(),bindings,sizeof(Commands));
   requests[bi]=Reduce{cells,cols_,s.depth,s.phases,path,0,0,0,motions};
   op1[bi]=&reduction_.prepareNativeBank(requests[bi],*b.metadata,*samples_,*compact_,1u);
   const auto words=header(pl,path,guide);
   const bool uploadHeader=!b.headerSealed||!std::equal(b.header.begin(),b.header.end(),words.begin());
   b.headerRecorded=uploadHeader;
   if(uploadHeader){
    b.headerSealed=false;std::copy_n(words.begin(),b.header.size(),b.header.begin());
    vkCmdUpdateBuffer(cb,b.metadata->handle,0,sizeof(b.header),b.header.data());
   }
  }
  barrier(cb);
  const uint32_t colBlocks=(cols_+127u)/128u;
  for(uint32_t first=0;first<rows_;first+=tile){
   const uint32_t n=std::min(tile,rows_-first), count=n*cols_;
   const auto projRange=[&](uint32_t bi,uint32_t aBeg,uint32_t aEnd){
    const auto& s=plans[bi].shape;
    const uint32_t inv=(aBeg==0u&&aEnd==1u)?count:(n*nDf*(aEnd-aBeg)*colBlocks*128u);
    Commands p{inv,4u,first,n,cols_,rows_,bi,s.depth,s.dx,s.df,0u,2u,path,guide,uint32_t(input.powerFloat32?1u:0u),aBeg,aEnd,slotsPerRow,mask<<1u};
    slots_[bi].projection->appendWide(cb,p,inv);
   };
   projRange(minBank0,0u,1u);
   projRange(minBank0,1u,2u);
   if(minBank1<3)projRange(minBank1,2u,4u);
   if(mask&4u)projRange(2u,4u,8u);
   computeBarrier(cb);
   for(uint32_t bi=0;bi<3;++bi)if(mask&(1u<<bi)){
    const auto& pl=plans[bi]; const auto& s=pl.shape;
    Commands pm{n*motions,5u,first,n,cols_,rows_,bi,s.depth,s.dx,s.df,0u,2u,path,guide,uint32_t(input.powerFloat32?1u:0u),0u,s.depth,slotsPerRow,0u};
    slots_[bi].projection->appendWide(cb,pm,n*motions);computeBarrier(cb);
    requests[bi].count=count;
    reduction_.recordNativeBank(cb,*op1[bi],requests[bi],pl.minimumCoherence,1u);computeBarrier(cb);
    output.appendBank(cb,bi,first,n,*compact_,*slots_[bi].metadata,source.identityBuffer(),
     {count,0,0,0,0,0,path,n*motions,s.phases,1,0},true);
   }
  }
 }
 // The owner calls this after successfully fencing this bank. Abandoned or
 // failed recordings leave the header unsealed and the next attempt uploads it.
 void completeBank(uint32_t bank){
  auto& b=slots_.at(bank);
  if(b.headerRecorded){b.headerSealed=true;b.headerRecorded=false;}
  if(fusedHeaderRecorded_){fusedHeaderSealed_=true;fusedHeaderRecorded_=false;}
 }
};
