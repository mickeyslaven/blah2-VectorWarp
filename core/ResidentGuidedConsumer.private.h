#pragma once
// Included in the resident Vulkan translation unit after Context, Buffer and
// Kernel. All resource creation goes through the resident context's allocator.
#include "ResidentGuidedMaxima.private.h"
class ResidentGuidedConsumer {
  using Reduction=integration::CoherentReduction;
  using HostTransaction=integration::resident_guided::Transaction;
  Context& ctx_;
  using ReductionPush=integration::coherent_gpu::ReductionPush;
  struct SinglePush {ReductionPush canonical;::radar_reduction_numeric::GuardGrid grid;};
  static_assert(sizeof(SinglePush)==60 && offsetof(SinglePush,grid)==36);
  const bool portable_;
  uint64_t completedBanks_=0,completedCells_=0,refusedTransactions_=0;
  static bool requestedMode() {
    const char* v=std::getenv("VECTORWARP_CAF_OP1_PRECISION");
    if(!v || !*v || !std::strcmp(v,"native64"))return false;
    if(!std::strcmp(v,"native32"))return true;
    throw std::invalid_argument("unknown guided reduction precision");
  }
  std::array<std::unique_ptr<Kernel>,36> kernels_;
  std::array<std::unique_ptr<Kernel>,8> fusedKernels_;
  std::unique_ptr<Kernel> expandKernel_;
  std::mutex transaction_;

  Kernel& pipeline(const integration::coherent_gpu::ReductionPush& push,
                   Buffer& metadata,Buffer& samples,Buffer& output,uint32_t lanes=1,bool fastFp32=false,bool phaseHoisted=false) {
    const unsigned b=push.depth==2?0u:push.depth==4?1u:2u;
    const bool fast=fastFp32&&!portable_;
    const bool hoisted=fast&&phaseHoisted;
    const unsigned slot=(hoisted?24u:fast?12u:0u)+(lanes==1?0u:6u)+2*b+(push.trials>1);
    auto& kernel=kernels_[slot];
    const std::vector<Buffer*> bindings{&metadata,&samples,&output};
    if(kernel) {
      kernel->bindBuffers(bindings);
    } else {
      const std::array<VkSpecializationMapEntry,7> entries{{{0,0,4},{1,4,4},{2,8,4},{3,12,4},{4,16,4},{5,20,4},{6,24,4}}};
      const std::array<uint32_t,7> values{push.depth,push.trials,0,1,lanes,uint32_t(fast),uint32_t(hoisted)};
      const uint32_t specCount=portable_?5u:7u;
      const VkSpecializationInfo spec{specCount,entries.data(),specCount*sizeof(uint32_t),values.data()};
      kernel=std::make_unique<Kernel>(ctx_,portable_?integration::coherent_gpu::portableReductionShader:integration::coherent_gpu::reductionShader,
          bindings,portable_?sizeof(SinglePush):sizeof(push),&spec);
    }
    return *kernel;
  }
  Kernel& fusedPipeline(bool refinePhase,bool phaseHoisted,bool compactOut,const std::vector<Buffer*>& bindings) {
    const unsigned slot=(refinePhase?4u:0u)+(phaseHoisted?2u:0u)+(compactOut?1u:0u);
    auto& kernel=fusedKernels_[slot];
    if(kernel) {
      kernel->bindBuffers(bindings);
    } else {
      const std::array<VkSpecializationMapEntry,3> entries{{{0,0,4},{1,4,4},{2,8,4}}};
      const std::array<uint32_t,3> values{uint32_t(refinePhase),uint32_t(phaseHoisted),uint32_t(compactOut)};
      const VkSpecializationInfo spec{3u,entries.data(),sizeof(values),values.data()};
      kernel=std::make_unique<Kernel>(ctx_,integration::coherent_gpu::fusedReductionShader,
          bindings,sizeof(integration::coherent_gpu::FusedReductionPush),&spec);
    }
    return *kernel;
  }
  static void dependency(VkCommandBuffer cb,VkPipelineStageFlags from,VkAccessFlags writes,
                         VkPipelineStageFlags to,VkAccessFlags reads) {
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask=writes;barrier.dstAccessMask=reads;
    vkCmdPipelineBarrier(cb,from,to,0,1,&barrier,0,nullptr,0,nullptr);
  }
public:
  struct Receipt {
    uint64_t metadataUpload=0,sampleUpload=0,compactReadback=0,metadataAuditBytes=0;
    std::string metadataAuditSha;
    uint64_t metadataAllocation=0,sampleAllocation=0,outputAllocation=0,readbackAllocation=0;
    uint32_t metadataHeap=0,sampleHeap=0,outputHeap=0,sampleFlags=0,outputFlags=0;
    uint32_t dispatchedBanks=0,acceptedBanks=0;
  };
  explicit ResidentGuidedConsumer(Context& context):ctx_(context),portable_(requestedMode()){}
  ~ResidentGuidedConsumer(){
    if(portable_)std::fprintf(stderr,"caf_portable_reduction accepted_banks=%llu accepted_cells=%llu numeric_refused_transactions=%llu\n",
      (unsigned long long)completedBanks_,(unsigned long long)completedCells_,(unsigned long long)refusedTransactions_);
  }
  bool portable()const{return portable_;}
  // A resident bank owner keeps the bindings fixed while it records all
  // row tiles in order and retires that bank before rebinding any workspace.
  Kernel& prepareNativeBank(const ReductionPush& push,Buffer& meta,Buffer& samples,Buffer& output,uint32_t lanes,bool phaseHoisted=false){
    if(lanes!=1u&&(lanes!=integration::coherent_gpu::parallelPathLanes||
       ctx_.candidate.properties.limits.maxComputeSharedMemorySize<integration::coherent_gpu::parallelPathSharedBytes))
      throw std::invalid_argument("Resident reduction path lanes unavailable");
    if(portable_?!ctx_.cafRingPortableFloat32:!ctx_.residentReductionFloat64Enabled)
      throw std::invalid_argument("Resident guided reduction precision unavailable");
    return pipeline(push,meta,samples,output,lanes,true,phaseHoisted);
  }
  Kernel& prepareFusedNativeBanks(bool refinePhase,bool phaseHoisted,bool compactOut,const std::vector<Buffer*>& bindings){
    if(portable_||!ctx_.residentReductionFloat64Enabled)
      throw std::invalid_argument("Resident fused reduction unavailable");
    if(bindings.size()!=9u||ctx_.candidate.properties.limits.maxPerStageDescriptorStorageBuffers<9||
       ctx_.candidate.properties.limits.maxDescriptorSetStorageBuffers<9)
      throw std::invalid_argument("Resident fused reduction bindings invalid");
    return fusedPipeline(refinePhase,phaseHoisted,compactOut,bindings);
  }
  void recordFusedNativeBanks(VkCommandBuffer cb,Kernel& kernel,const integration::coherent_gpu::FusedReductionPush& push,uint32_t totalInvocations=0u){
    kernel.appendWide(cb,push,totalInvocations?totalInvocations:push.count);
  }
  void prewarmNativeBanks(bool refineDopplerPhase){
    if(portable_?!ctx_.cafRingPortableFloat32:!ctx_.residentReductionFloat64Enabled)return;
    Buffer dummy(ctx_,16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    for(uint32_t depth:{2u,4u,8u}){
      ReductionPush p{};p.depth=depth;p.trials=refineDopplerPhase?2u*depth:1u;
      pipeline(p,dummy,dummy,dummy,1u,true,false);
      if(!portable_)pipeline(p,dummy,dummy,dummy,1u,true,true);
    }
    if(!portable_&&ctx_.candidate.properties.limits.maxPerStageDescriptorStorageBuffers>=9&&
       ctx_.candidate.properties.limits.maxDescriptorSetStorageBuffers>=9){
      std::vector<Buffer*> fusedBindings(9,&dummy);
      fusedPipeline(refineDopplerPhase,true,false,fusedBindings);
      fusedPipeline(refineDopplerPhase,true,true,fusedBindings);
    }
  }
  void recordNativeBank(VkCommandBuffer cb,Kernel& kernel,const ReductionPush& push,double minimumCoherence,uint32_t lanes){
    if(portable_)kernel.appendWide(cb,SinglePush{push,::radar_reduction_numeric::guardGrid(minimumCoherence,push.depth)},push.count*lanes);
    else kernel.appendWide(cb,push,push.count*lanes);
  }
  // submitSealed proves epoch/sequence/row geometry and native sample ownership,
  // records its op4/scatter before append(cb), waits for that same queue's fence,
  // then checks all repair/validation flags. A producer failure returns false or
  // propagates its native submission failure to the context recovery owner.
  struct NoMark { void operator()(VkCommandBuffer,uint32_t)const{} };
  template<class SubmitSealed,class Mark=NoMark> bool run(const HostTransaction& tx,Buffer& samples,
      SubmitSealed&& submitSealed,std::array<std::vector<Reduction::Cell>,3>& accepted,Receipt& receipt,Mark afterReduction={}) {
    return process(tx,samples,submitSealed,&accepted,receipt,afterReduction,nullptr,0,nullptr);
  }
  template<class SubmitSealed,class Mark=NoMark> bool runResident(const HostTransaction& tx,Buffer& samples,
      SubmitSealed&& submitSealed,ResidentGuidedMaxima& atlas,uint32_t firstRow,Buffer& actualFrameStamp,
      Receipt& receipt,Mark afterReduction={}) {
    try {
      if(process(tx,samples,submitSealed,nullptr,receipt,afterReduction,&atlas,firstRow,&actualFrameStamp))return true;
      atlas.abort();return false;
    }catch(...){atlas.abort();throw;}
  }
private:
  template<class SubmitSealed,class Mark> bool process(const HostTransaction& tx,Buffer& samples,
      SubmitSealed& submitSealed,std::array<std::vector<Reduction::Cell>,3>* accepted,Receipt& receipt,Mark& afterReduction,
      ResidentGuidedMaxima* atlas,uint32_t firstRow,Buffer* actualFrameStamp) {
    std::lock_guard<std::mutex> lock(transaction_);receipt={};
    const uint64_t sampleBytes=uint64_t(tx.geometry.sampleCount)*16;
    const uint64_t metaBytes=tx.dispatch.metadata.size()*sizeof(uint32_t),outBytes=tx.dispatch.outputBytes;
    const auto& limits=ctx_.candidate.properties.limits;
    if((portable_?!ctx_.cafRingPortableFloat32:!ctx_.residentReductionFloat64Enabled) || &samples.context!=&ctx_ ||
       !samples.handle || !(samples.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) || samples.bytes<sampleBytes ||
       samples.bytes>limits.maxStorageBufferRange ||
       !(metaBytes&&outBytes) || std::max({sampleBytes,metaBytes,outBytes})>limits.maxStorageBufferRange ||
       limits.maxComputeWorkGroupInvocations<128 || limits.maxComputeWorkGroupSize[0]<128 ||
       limits.maxPerStageDescriptorStorageBuffers<3 || limits.maxDescriptorSetStorageBuffers<3 ||
       limits.maxPushConstantsSize<(portable_?sizeof(SinglePush):sizeof(ReductionPush)))return false;
    for(const auto& bank:tx.dispatch.banks)
      if((uint64_t(bank.push.count)+127)/128>limits.maxComputeWorkGroupCount[0])return false;
    const auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const auto preferred=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    namespace path=integration::resident_guided::compact_paths;
    path::Upload uploadData;
    if(tx.compactGroups)uploadData=path::prepareUpload(tx,*tx.compactGroups);
    const bool grouped=!uploadData.banks.empty();
    const uint64_t hostBytes=grouped?uploadData.host.size()*4:metaBytes;
    const auto device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if(!hostBytes || hostBytes>limits.maxStorageBufferRange ||
       uint64_t(uploadData.compactWords)*4>limits.maxStorageBufferRange ||
       (grouped && limits.maxPushConstantsSize<sizeof(path::Expansion)))return false;
    for(const auto& group:uploadData.banks)
      if((uint64_t(group.count)+127)/128>limits.maxComputeWorkGroupCount[0])return false;
    Buffer metaHost(ctx_,hostBytes,host,preferred),meta(ctx_,metaBytes,device);
    std::unique_ptr<Buffer> compactDevice,metadataAudit;
    if(grouped){
      const auto* audit=std::getenv("VECTORWARP_CAF_RING_GUIDED_AUDIT");
      if(!atlas && audit && !std::strcmp(audit,"1"))metadataAudit=std::make_unique<Buffer>(ctx_,metaBytes,host,preferred);
      compactDevice=std::make_unique<Buffer>(ctx_,uint64_t(uploadData.compactWords)*4,device);
      const std::vector<Buffer*> bindings{compactDevice.get(),&meta};
      if(expandKernel_)expandKernel_->bindBuffers(bindings);
      else expandKernel_=std::make_unique<Kernel>(ctx_,path::shader,bindings,sizeof(path::Expansion));
    }
    Buffer output(ctx_,outBytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    std::unique_ptr<Buffer> readback;
    if(!atlas)readback=std::make_unique<Buffer>(ctx_,outBytes,host,preferred);
    std::memcpy(metaHost.mapped,grouped?uploadData.host.data():tx.dispatch.metadata.data(),hostBytes);
    metaHost.flush(0,hostBytes);
    std::array<Kernel*,3> prepared{};
    std::array<SinglePush,3> singlePushes{};
    for(const auto& b:tx.dispatch.banks) {
      if(portable_)singlePushes[b.slot]={b.push,::radar_reduction_numeric::guardGrid(tx.requests[b.slot]->minimumCoherence,b.push.depth)};
      prepared[b.slot]=&pipeline(b.push,meta,samples,output);
    }
    receipt.metadataAllocation=meta.allocationBytes+metaHost.allocationBytes+
      (compactDevice?compactDevice->allocationBytes:0)+(metadataAudit?metadataAudit->allocationBytes:0);
    receipt.sampleAllocation=samples.allocationBytes;receipt.outputAllocation=output.allocationBytes;
    receipt.readbackAllocation=readback?readback->allocationBytes:0;receipt.metadataHeap=meta.heap;
    receipt.sampleHeap=samples.heap;receipt.outputHeap=output.heap;
    receipt.sampleFlags=samples.properties;receipt.outputFlags=output.properties;
    bool uploaded=false,dispatched=false;
    auto upload=[&](VkCommandBuffer cb) {
      if(uploaded)throw std::logic_error("Resident reduction metadata recorded twice");
      if(grouped){
        const auto copy=[&](const path::Copy& r,Buffer& target){
          const VkBufferCopy span{uint64_t(r.from)*4,uint64_t(r.to)*4,uint64_t(r.words)*4};
          vkCmdCopyBuffer(cb,metaHost.handle,target.handle,1,&span);
        };
        for(const auto& r:uploadData.direct)copy(r,meta);
        for(const auto& r:uploadData.encoded)copy(r,*compactDevice);
        dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
        for(const auto& e:uploadData.banks)expandKernel_->appendWide(cb,e,e.count);
      }else{
        const VkBufferCopy copy{0,0,metaBytes};
        vkCmdCopyBuffer(cb,metaHost.handle,meta.handle,1,&copy);
      }
      dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_ACCESS_TRANSFER_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
      uploaded=true;receipt.metadataUpload=hostBytes;
    };
    auto append=[&](VkCommandBuffer cb) {
      if(!uploaded||dispatched)throw std::logic_error("Resident reduction dispatch sequence invalid");
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
      for(const auto& b:tx.dispatch.banks) {
        if(portable_)prepared[b.slot]->appendWide(cb,singlePushes[b.slot],b.push.count);
        else prepared[b.slot]->appendWide(cb,b.push,b.push.count);
        ++receipt.dispatchedBanks;
      }
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
      afterReduction(cb,4);
      if(atlas){
        atlas->appendTile(cb,tx,firstRow,output,meta,*actualFrameStamp);afterReduction(cb,5);
        dispatched=true;return;
      }
      VkBufferCopy copy{0,0,outBytes};vkCmdCopyBuffer(cb,output.handle,readback->handle,1,&copy);
      dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
      afterReduction(cb,5);
      if(metadataAudit){
        dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy auditCopy{0,0,metaBytes};
        vkCmdCopyBuffer(cb,meta.handle,metadataAudit->handle,1,&auditCopy);
        dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
      }
      dispatched=true;receipt.compactReadback=outBytes;
    };
    if(!submitSealed(tx,meta,upload,append)||!dispatched)return false;
    if(atlas)return true; // Complete-frame stamp validation precedes ranking.
    if(metadataAudit){
      metadataAudit->invalidate(0,metaBytes);
      if(std::memcmp(metadataAudit->mapped,tx.dispatch.metadata.data(),metaBytes))return false;
      Sha256 sha;sha.update(metadataAudit->mapped,metaBytes);
      receipt.metadataAuditBytes=metaBytes;receipt.metadataAuditSha=sha.finish();
    }
    readback->invalidate(0,outBytes);
    if(!integration::resident_guided::expand(tx.requests,tx.dispatch,readback->mapped,outBytes,*accepted)){
      if(portable_)++refusedTransactions_;
      return false;
    }
    if(portable_) {
      completedBanks_+=tx.dispatch.banks.size();
      completedCells_+=outBytes/sizeof(integration::coherent_gpu::CompactCell);
    }
    receipt.acceptedBanks=receipt.dispatchedBanks;return true;
  }
};
