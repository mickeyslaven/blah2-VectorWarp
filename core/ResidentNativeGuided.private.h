#pragma once
#include "ResidentNativeGuidedShader.h"
// Full-bank preparation from retained signal and immutable motion geometry.
// The projection workspace is bounded by a row tile; each op1 output is
// expanded into persistent per-bank storage before that workspace is reused.
class ResidentNativeGuided {
 using Plan=integration::matched_cfar::DescriptorPlan;
 using Shape=integration::matched_cfar::DescriptorShape;
 using Reduce=integration::coherent_gpu::ReductionPush;
 struct Commands {uint32_t count,stage,first,ny,nx,rows,bank,depth,dx,df,beams,fp32,paths,guide,powerFp32;};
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
 std::unique_ptr<Buffer> beams_,samples_,compact_;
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
public:
 ResidentNativeGuided(Context& ctx,uint32_t rows,uint32_t columns)
  :ctx_(ctx),reduction_(ctx),rows_(rows),cols_(columns){
  if(!rows||!columns||uint64_t(rows)*columns>integration::CoherentReduction::maximumCells||
     ctx.candidate.properties.limits.maxPerStageDescriptorStorageBuffers<15||
     ctx.candidate.properties.limits.maxDescriptorSetStorageBuffers<15)
   throw std::invalid_argument("Native coherent bank device geometry unavailable");
  reserve(beams_,uint64_t(rows)*columns*4);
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
  const uint32_t motions=(2*s.dx+1)*(2*s.df+1),factor=s.beams?1u:motions;
  const uint64_t sampleStride=plan.float32?8ull:16ull;
  const uint64_t rowBytes=uint64_t(cols_)*(factor*s.depth*sampleStride+8*4+4)+uint64_t(motions)*54*4+4;
  const uint64_t budget=std::min<uint64_t>({integration::CoherentReduction::maximumBytes,
    uint64_t(32)<<20,ctx_.candidate.properties.limits.maxStorageBufferRange});
  if(budget<4096||rowBytes>budget-4096)throw std::invalid_argument("Native coherent row exceeds workspace limit");
  const uint32_t tile=uint32_t(std::min<uint64_t>({rows_,128,(budget-4096)/rowBytes}));
  const uint32_t path=(556u+tile+2u)&~1u,guide=path+54u*tile*motions;
  const uint32_t cells=tile*cols_;
  auto& b=slots_[s.bank];
  if(!b.metadata||b.metadata->bytes<uint64_t(guide+cells)*4)b.headerSealed=false;
  reserve(b.metadata,uint64_t(guide+cells)*4);reserve(samples_,uint64_t(cells)*factor*s.depth*sampleStride);
  reserve(compact_,uint64_t(cells)*8*4);
  const auto& view=input.winners;
  std::vector<Buffer*> bindings{&view.metadata,&view.scratch,&input.temporalBanks,&input.powers,
   &input.angles,&input.fused,&geometry.geometryRowBuffer(),&geometry.geometryProfileBuffer(),
   &geometry.poolBuffer(),&source.buffer(),b.metadata.get(),samples_.get(),beams_.get(),&output.problemBuffer(),
   &geometry.pool32Buffer()};
  if(b.projection)b.projection->bindBuffers(bindings);
  else {const auto shader=resident_native_guided::shader();b.projection=std::make_unique<Kernel>(ctx_,shader.c_str(),bindings,sizeof(Commands));}
  const uint32_t lanes=s.beams||motions==1u?1u:integration::coherent_gpu::parallelPathLanes;
  Reduce request{cells,cols_,s.depth,s.phases,path,0,0,0,s.beams?0u:motions};
  auto& op1=reduction_.prepareNativeBank(request,*b.metadata,*samples_,*compact_,lanes);
  const auto words=header(plan,path,guide);
  const bool uploadHeader=!b.headerSealed||!std::equal(b.header.begin(),b.header.end(),words.begin());
  b.headerRecorded=false;
  if(uploadHeader){
   b.headerSealed=false;std::copy_n(words.begin(),b.header.size(),b.header.begin());
   vkCmdUpdateBuffer(cb,b.metadata->handle,0,sizeof(b.header),b.header.data());barrier(cb);
  }
  for(uint32_t first=0;first<rows_;first+=tile){
   const uint32_t n=std::min(tile,rows_-first),count=n*cols_;
   Commands p{0,0,first,n,cols_,rows_,s.bank,s.depth,s.dx,s.df,s.beams,uint32_t(plan.float32?2u:0u),path,guide,uint32_t(input.powerFloat32?1u:0u)};
   const auto step=[&](uint32_t stage,uint32_t invocations){
    p.stage=stage;p.count=invocations;b.projection->appendWide(cb,p,invocations);barrier(cb);
   };
   if(s.beams){step(0,count);step(1,count*128);}
   step(2,count*s.depth*factor);step(3,n*motions);
   request.count=count;reduction_.recordNativeBank(cb,op1,request,plan.minimumCoherence,lanes);barrier(cb);
   output.appendBank(cb,s.bank,first,n,*compact_,*b.metadata,source.identityBuffer(),
    {count,0,0,0,0,0,path,n*motions,s.phases,1,0},true);
  }
  b.headerRecorded=uploadHeader;
  return uploadHeader;
 }
 // The owner calls this after successfully fencing this bank. Abandoned or
 // failed recordings leave the header unsealed and the next attempt uploads it.
 void completeBank(uint32_t bank){
  auto& b=slots_.at(bank);
  if(b.headerRecorded){b.headerSealed=true;b.headerRecorded=false;}
 }
};
