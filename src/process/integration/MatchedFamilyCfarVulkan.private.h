#pragma once
// Include inside namespace blah2 after the caller's Context, Buffer and Kernel.
// The owning queue serializes prepare/record/fence and downstream consumers.
template<class Record,class Complete> void submitMatchedCommand(Context& context_,Record&& record,Complete&& afterFence) {
    struct Command {
      Context& ctx; VkCommandBuffer cb=VK_NULL_HANDLE;
      ~Command(){ctx.quarantine.retireCommandBuffer(ctx.device,ctx.pool,cb);}
    } command{context_};
    VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    a.commandPool=context_.pool; a.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY; a.commandBufferCount=1;
    check(vkAllocateCommandBuffers(context_.device,&a,&command.cb),"matched CFAR command allocation");
    VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; b.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(command.cb,&b),"matched command begin");
    record(command.cb);
    check(vkEndCommandBuffer(command.cb),"matched CFAR command end");
    ensureContextNotTimedOut(context_,"matched CFAR submit");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO}; submit.commandBufferCount=1; submit.pCommandBuffers=&command.cb;
    check(vkQueueSubmit(context_.queue,1,&submit,context_.fence),"matched CFAR submit");
    checkFenceWait(context_, context_.fence, waitFenceBounded(context_, context_.fence, "matched CFAR fence"),"matched CFAR fence");
    afterFence();
    check(vkResetFences(context_.device,1,&context_.fence),"matched CFAR reset");
}
template<class Record> void submitMatchedCommand(Context& context,Record&& record) {
  submitMatchedCommand(context,std::forward<Record>(record),[]{});
}
class MatchedFamilyCfarVulkan {
  Context& context_;
  std::unique_ptr<Kernel> kernel_, fusedKernel_;
  std::array<std::unique_ptr<Buffer>,5> storage_;
  std::unique_ptr<Buffer> oracleReadback_, familyUpload_, stampBuffer_, hostChunk_;
  Buffer* boundFamilies_=nullptr; Buffer* boundStamp_=nullptr; Buffer* boundStatus_=nullptr;
  bool generated_=false, fp32_=false, compactReduce_=false;
  integration::matched_cfar::FrameStamp frame_{};
  bool inFlight_=false;
  uint64_t familyBytes_=0;
  bool readbackReady_ = false;
  uint32_t width_ = 0, families_ = 0, phases_ = 0;
  struct BankSlot { uint32_t width=0, families=0, phases=0; bool fp32=false, compactReduce=false, prepared=false; };
  std::array<BankSlot,3> bankSlots_{};
  static void dependency(VkCommandBuffer cb, VkPipelineStageFlags from, VkAccessFlags writes,
      VkPipelineStageFlags to, VkAccessFlags reads) {
    VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    m.srcAccessMask = writes; m.dstAccessMask = reads;
    vkCmdPipelineBarrier(cb,from,to,0,1,&m,0,nullptr,0,nullptr);
  }
public:
  MatchedFamilyCfarVulkan(Context& context, bool strictFloat64, bool denormPreserve = true) : context_(context) {
    const auto& l=context_.candidate.properties.limits;
    if (!strictFloat64 || l.maxPerStageDescriptorStorageBuffers<10 || l.maxDescriptorSetStorageBuffers<10 ||
        l.maxComputeWorkGroupInvocations<64 || l.maxComputeWorkGroupSize[0]<64)
      throw std::invalid_argument("Matched CFAR FP64 shader unsupported");
    const auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    Buffer initial(context_,16,host,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    std::string code=integration::matched_cfar::shader;
    if(!denormPreserve){
      const std::string denorm="spirv_execution_mode(extensions=[\"SPV_KHR_float_controls\"], capabilities=[4464], 4459, 64);\n";
      auto pos=code.find(denorm); if(pos!=std::string::npos) code.erase(pos,denorm.size());
    }
    kernel_=std::make_unique<Kernel>(context_,code.c_str(),
      std::vector<Buffer*>(10,&initial),2*sizeof(uint32_t),nullptr,3u);
    if(l.maxComputeSharedMemorySize>=8192) {
      std::string fusedCode=integration::matched_cfar::fusedCompactShader;
      if(!denormPreserve){
        const std::string denorm="spirv_execution_mode(extensions=[\"SPV_KHR_float_controls\"], capabilities=[4464], 4459, 64);\n";
        auto pos=fusedCode.find(denorm); if(pos!=std::string::npos) fusedCode.erase(pos,denorm.size());
      }
      fusedKernel_=std::make_unique<Kernel>(context_,fusedCode.c_str(),
        std::vector<Buffer*>(10,&initial),2*sizeof(uint32_t),nullptr,3u);
    }
  }
  bool compactFusedSupported() const noexcept { return fusedKernel_!=nullptr; }
  // The resident producer proves epoch/sequence and the source generation.
  // sourceSamples is the sealed extent beginning at raw element zero.
  bool prepare(const integration::matched_cfar::View& input, Buffer* native=nullptr,Buffer* producerStamp=nullptr,bool fp32=false) {
    using namespace integration::matched_cfar;
    if(inFlight_) return false;
    phases_=families_=width_=0; readbackReady_=false; generated_=false; fp32_=fp32; compactReduce_=false;
    if (!input.valid() || (native!=nullptr)!=(input.counts.sourceSamples!=0)) return false;
    if((fp32 && !native) || (native!=nullptr)!=(producerStamp!=nullptr) || (native && (!input.frame.valid() || !input.frame.batch ||
        &producerStamp->context!=&context_ || !producerStamp->handle || producerStamp->bytes<sizeof(FrameStamp) ||
        !(producerStamp->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))) return false;
    frame_=input.frame;
    if(!stampBuffer_) stampBuffer_=std::make_unique<Buffer>(context_,sizeof(frame_),VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const auto& n=input.counts; const auto& l=context_.candidate.properties.limits;
    if (n.families>l.maxComputeWorkGroupCount[1] || (509u+2u+63u)/64u>l.maxComputeWorkGroupCount[0]) return false;
    if (native && (&native->context!=&context_ || !native->handle || !(native->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        uint64_t(n.sourceSamples)*(fp32?8:16)>native->bytes || native->bytes>l.maxStorageBufferRange)) return false;
    const std::array<uint64_t,5> bytes{n.families*sizeof(Family),n.profiles*sizeof(Profile),n.pool*16u,
      n.scratch*16u,n.outputs*sizeof(Phase)};
    for(size_t i=0;i<bytes.size();++i) {
      if(bytes[i]>l.maxStorageBufferRange) return false;
      if(!storage_[i] || storage_[i]->bytes < bytes[i]) {
        storage_[i].reset(); // release old high-water allocation first
        const auto flags=(i==0 || i>=3) ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        storage_[i]=std::make_unique<Buffer>(context_,std::max(uint64_t(16),bytes[i]),flags,
          (i==0 || i>=3) ? 0u : VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT));
      }
    }
    familyBytes_=bytes[0];
    if(!familyUpload_ || familyUpload_->bytes<familyBytes_) {
      familyUpload_.reset();
      familyUpload_=std::make_unique<Buffer>(context_,familyBytes_,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    const void* sources[]{input.families,input.profiles,input.pool};
    for (size_t i=0;i<3;++i) if(bytes[i]) {
      auto& b=i==0 ? *familyUpload_ : *storage_[i];
      std::memcpy(b.mapped,sources[i],bytes[i]); b.flush(0,bytes[i]);
    }
    if(!hostChunk_) hostChunk_=std::make_unique<Buffer>(context_,16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    boundFamilies_=storage_[0].get(); boundStatus_=hostChunk_.get(); boundStamp_=stampBuffer_.get();
    kernel_->bindBuffers({storage_[0].get(),storage_[1].get(),storage_[2].get(),storage_[3].get(),
      storage_[4].get(),native ? native : storage_[2].get(),producerStamp ? producerStamp : stampBuffer_.get(),stampBuffer_.get(),boundStatus_,storage_[2].get()});
    for(uint32_t i=0;i<n.families;++i) width_=std::max(width_,input.families[i].width+2);
    families_=n.families; phases_=n.outputs; return true;
  }
  void reserveGeneratedShared(uint64_t scratch,uint64_t output) {
    if(inFlight_) throw std::logic_error("Cannot reserve matched CFAR buffers while in flight");
    if(scratch+output>integration::matched_cfar::maximumBytes)
      throw std::invalid_argument("Matched CFAR shared buffer extent exceeded");
    for(auto role:{3u,4u}) {
      const auto bytes=role==3 ? scratch : output;
      if(bytes && (!storage_[role] || storage_[role]->bytes<bytes)) {
        storage_[role].reset();
        storage_[role]=std::make_unique<Buffer>(context_,bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      }
    }
  }
  template<class Generated> bool prepareGeneratedSlot(uint32_t bankIndex,Generated& d,Buffer& native,Buffer& producerStamp,bool compactReduce=false) {
    using namespace integration::matched_cfar;
    if(inFlight_ || bankIndex>=3u) return false;
    auto& st=bankSlots_[bankIndex]; st={};
    const bool bFp32=d.bankFloat32(bankIndex);
    const uint32_t bSlots=d.bankSlots(bankIndex), bWidth=d.bankWidth(bankIndex), bPhases=d.bankPhases(bankIndex), bSources=d.bankSources(bankIndex);
    const uint32_t maxSlots=bFp32?residentMaximumFamilies:maximumFamilies;
    if(!d.frame().valid() || !d.frame().batch || !bSlots || bSlots>maxSlots ||
        !bWidth || bWidth>509 || !bPhases || bPhases>16 || !bSources ||
        &d.familyDescriptorBuffer().context!=&context_ || &producerStamp.context!=&context_ ||
        &native.context!=&context_ || !native.handle || !producerStamp.handle || producerStamp.bytes<sizeof(FrameStamp) ||
        !(producerStamp.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) || !(native.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        native.bytes>context_.candidate.properties.limits.maxStorageBufferRange ||
        uint64_t(bSources)*(bFp32?8:16)>native.bytes) return false;
    const bool useCompact=compactReduce && bFp32 && fusedKernel_!=nullptr;
    const uint64_t scratch=useCompact ? 16u : uint64_t(bSlots)*(bWidth+2)*bPhases*(bFp32?8u:16u);
    const uint64_t output=useCompact ? uint64_t(bSlots)*sizeof(CompactFamily) : uint64_t(bSlots)*bPhases*sizeof(Phase);
    if(scratch+output>maximumBytes) return false;
    for(auto role:{3u,4u}) {
      const auto bytes=role==3 ? scratch:output;
      if(!storage_[role] || storage_[role]->bytes<bytes) {
        storage_[role].reset(); storage_[role]=std::make_unique<Buffer>(context_,bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      }
    }
    generated_=true; readbackReady_=false; frame_=d.frame();
    boundFamilies_=&d.familyDescriptorBuffer(); boundStatus_=&d.batchStatusBuffer(); boundStamp_=&d.identityBuffer();
    const std::vector<Buffer*> bindings{boundFamilies_,&d.profileBuffer(),&d.bankPoolBuffer(bankIndex),storage_[3].get(),storage_[4].get(),
      &native,&producerStamp,boundStamp_,boundStatus_,&d.bankPool32Buffer(bankIndex)};
    if(useCompact) fusedKernel_->bindBuffersSlot(bankIndex,bindings);
    else kernel_->bindBuffersSlot(bankIndex,bindings);
    st={bWidth+2,bSlots,bSlots*bPhases,bFp32,useCompact,true};
    return true;
  }
  void recordBatchedChunkSlot(uint32_t bankIndex,VkCommandBuffer cb,uint32_t slots,bool fastFp32) {
    if(bankIndex>=3u) throw std::out_of_range("Matched CFAR bank slot out of range");
    const auto& st=bankSlots_[bankIndex];
    if(!st.prepared || !st.families || !generated_ || !slots || slots>st.families ||
        (!fastFp32 && slots>integration::matched_cfar::maximumFamilies) || (st.compactReduce && !fastFp32))
      throw std::logic_error("Matched CFAR batched chunk invalid");
    inFlight_=true;
    dependency(cb,VK_PIPELINE_STAGE_HOST_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_HOST_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
    if(st.compactReduce) {
      const VkDescriptorSet fset=fusedKernel_->descriptorSet(bankIndex);
      vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,fusedKernel_->pipeline);
      vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,fusedKernel_->layout,0,1,&fset,0,nullptr);
      const std::array<uint32_t,2> push{0u,2u};
      vkCmdPushConstants(cb,fusedKernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),push.data());
      vkCmdDispatch(cb,1,slots,1);
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_HOST_READ_BIT);
      return;
    }
    const VkDescriptorSet kset=kernel_->descriptorSet(bankIndex);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->pipeline);
    vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->layout,0,1,&kset,0,nullptr);
    const uint32_t fpMode=(st.fp32&&fastFp32)?2u:(st.fp32?1u:0u);
    for(uint32_t stage=0;stage<2;++stage) {
      const std::array<uint32_t,2> push{stage,fpMode};
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),push.data());
      vkCmdDispatch(cb,stage ? 1 : (st.width+63)/64,slots,1);
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_HOST_READ_BIT);
    }
  }
  template<class Generated> bool prepareGenerated(Generated& d,Buffer& native,Buffer& producerStamp,bool compactReduce=false) {
    using namespace integration::matched_cfar;
    if(inFlight_) return false;
    phases_=families_=width_=0; readbackReady_=false; compactReduce_=false;
    const uint32_t maxSlots=d.float32()?residentMaximumFamilies:maximumFamilies;
    if(!d.frame().valid() || !d.frame().batch || !d.slots() || d.slots()>maxSlots ||
        !d.width() || d.width()>509 || !d.phases() || d.phases()>16 || !d.sources() ||
        &d.familyDescriptorBuffer().context!=&context_ || &producerStamp.context!=&context_ ||
        &native.context!=&context_ || !native.handle || !producerStamp.handle || producerStamp.bytes<sizeof(FrameStamp) ||
        !(producerStamp.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) || !(native.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        native.bytes>context_.candidate.properties.limits.maxStorageBufferRange ||
        uint64_t(d.sources())*(d.float32()?8:16)>native.bytes) return false;
    const bool useCompact=compactReduce && d.float32() && fusedKernel_!=nullptr;
    const uint64_t scratch=useCompact ? 16u : uint64_t(d.slots())*(d.width()+2)*d.phases()*(d.float32()?8u:16u);
    const uint64_t output=useCompact ? uint64_t(d.slots())*sizeof(CompactFamily) : uint64_t(d.slots())*d.phases()*sizeof(Phase);
    if(scratch+output>maximumBytes) return false;
    for(auto role:{3u,4u}) {
      const auto bytes=role==3 ? scratch:output;
      if(!storage_[role] || storage_[role]->bytes<bytes) {
        storage_[role].reset(); storage_[role]=std::make_unique<Buffer>(context_,bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      }
    }
    generated_=true; fp32_=d.float32(); compactReduce_=useCompact; frame_=d.frame(); families_=d.slots(); phases_=families_*d.phases(); width_=d.width()+2;
    boundFamilies_=&d.familyDescriptorBuffer(); boundStatus_=&d.batchStatusBuffer(); boundStamp_=&d.identityBuffer();
    const std::vector<Buffer*> bindings{boundFamilies_,&d.profileBuffer(),&d.poolBuffer(),storage_[3].get(),storage_[4].get(),
      &native,&producerStamp,boundStamp_,boundStatus_,&d.pool32Buffer()};
    if(useCompact) fusedKernel_->bindBuffers(bindings);
    else kernel_->bindBuffers(bindings);
    return true;
  }
  void recordBatchedChunk(VkCommandBuffer cb,uint32_t slots,bool fastFp32) {
    if(!families_ || !generated_ || !slots || slots>families_ || (!fastFp32 && slots>integration::matched_cfar::maximumFamilies) || (compactReduce_ && !fastFp32))
      throw std::logic_error("Matched CFAR batched chunk invalid");
    inFlight_=true;
    dependency(cb,VK_PIPELINE_STAGE_HOST_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_HOST_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
    if(compactReduce_) {
      vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,fusedKernel_->pipeline);
      vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,fusedKernel_->layout,0,1,&fusedKernel_->set,0,nullptr);
      const std::array<uint32_t,2> push{0u,2u};
      vkCmdPushConstants(cb,fusedKernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),push.data());
      vkCmdDispatch(cb,1,slots,1);
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_HOST_READ_BIT);
      return;
    }
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->pipeline);
    vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->layout,0,1,&kernel_->set,0,nullptr);
    const uint32_t fpMode=(fp32_&&fastFp32)?2u:(fp32_?1u:0u);
    for(uint32_t stage=0;stage<2;++stage) {
      const std::array<uint32_t,2> push{stage,fpMode};
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),push.data());
      vkCmdDispatch(cb,stage ? 1 : (width_+63)/64,slots,1);
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_HOST_READ_BIT);
    }
  }
  void record(VkCommandBuffer cb) {
    if (!families_ || compactReduce_ || inFlight_ || vkGetFenceStatus(context_.device,context_.fence)!=VK_NOT_READY) throw std::logic_error("Matched CFAR missing admitted input");
    inFlight_=true;
    if(!generated_) {
    const std::array<uint32_t,4> status{families_,0,phases_,0};
    vkCmdUpdateBuffer(cb,boundStatus_->handle,0,sizeof(status),status.data());
    vkCmdUpdateBuffer(cb,stampBuffer_->handle,0,sizeof(frame_),&frame_);
    dependency(cb,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_WRITE_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy upload{0,0,familyBytes_};
    vkCmdCopyBuffer(cb,familyUpload_->handle,familyDescriptorBuffer().handle,1,&upload);
    }
    dependency(cb,VK_PIPELINE_STAGE_HOST_BIT|VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_ACCESS_HOST_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->pipeline);
    vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->layout,0,1,&kernel_->set,0,nullptr);
    for(uint32_t stage=0;stage<2;++stage) {
      const std::array<uint32_t,2> push{stage,fp32_?1u:0u};
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),push.data());
      vkCmdDispatch(cb,stage ? 1 : (width_+63)/64,families_,1);
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_HOST_READ_BIT);
    }
  }
  // Standalone optional worker operation. The shared resident chain instead
  // calls prepare()/record() between its producer and downstream consumer.
  bool run(const integration::matched_cfar::View& input) {
    if(!prepare(input)) return false;
    const uint64_t n=uint64_t(phases_)*sizeof(integration::matched_cfar::Phase);
    if (!oracleReadback_ || oracleReadback_->bytes<n) {
      oracleReadback_.reset();
      oracleReadback_=std::make_unique<Buffer>(context_,n,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    }
    submitMatchedCommand(context_,[&](VkCommandBuffer cb) {
      record(cb);
    dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy copy{0,0,n};
    vkCmdCopyBuffer(cb,outputBuffer().handle,oracleReadback_->handle,1,&copy);
    dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
    }); inFlight_=false; readbackReady_=true; return true;
  }
  bool retireAfterFence() {
    if(!inFlight_ || vkGetFenceStatus(context_.device,context_.fence)!=VK_SUCCESS) return false;
    inFlight_=false; return true;
  }
  Buffer& identityBuffer() const {return *boundStamp_;}
  Buffer& batchStatusBuffer() const {return *boundStatus_;}
  Buffer& outputBuffer() const { return *storage_[4]; }
  Buffer& familyDescriptorBuffer() const { return *boundFamilies_; }
  uint32_t phaseCount() const { return phases_; }
  void read(std::vector<integration::matched_cfar::Phase>& output) {
    if (!readbackReady_) throw std::logic_error("Matched CFAR host copy unavailable");
    output.resize(phases_); const uint64_t n=output.size()*sizeof(output[0]);
    oracleReadback_->invalidate(0,n); std::memcpy(output.data(),oracleReadback_->mapped,n);
  }
};
