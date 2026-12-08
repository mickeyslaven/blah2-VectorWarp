#pragma once
// Input is one dense bank of repaired canonical maxima. Leave the sorted
// prefix resident for nomination consumers; the IPC oracle copies only top K.
class MatchedPeakRankVulkan {
  using RankShape=integration::matched_cfar::RankShape;
  using RankRequest=integration::matched_cfar::RankRequest;
  using Peak=integration::matched_cfar::Peak;
  Context& ctx_;
  std::unique_ptr<Kernel> kernel_, kernel2048_, kernelRadix_, kernelRadixSort4096_;
  std::unique_ptr<Buffer> axes_,axesUpload_,a_,b_,ordered_,status_,hostMax_,readback_,stampBuffer_;
  integration::matched_cfar::FrameStamp frame_{};
  bool inFlight_=false,issued_=false; uint64_t version_=0; Buffer* maximum_=nullptr;
  RankShape shape_{};
  std::vector<double> uploadedAxes_;bool axesPending_=false;
  bool resultB_=false,deviceLimit_=false,fastFp32_=false,useRadix_=false;
  struct SlotState {
    RankShape shape{};
    integration::matched_cfar::FrameStamp frame{};
    Buffer* maximum=nullptr;
    uint64_t version=0;
    bool issued=false,deviceLimit=false,fastFp32=false,useRadix=false;
  };
  std::array<SlotState,3> slots_{};
  static uint64_t radixScratchBytes(const RankShape& s) {
    const uint64_t maxPeaks=uint64_t(s.rows)*((uint64_t(s.columns)+1u)/2u);
    return (18464ull+2ull*maxPeaks)*sizeof(uint32_t);
  }
  static void dependency(VkCommandBuffer cb,VkPipelineStageFlags from,VkAccessFlags writes,
      VkPipelineStageFlags to,VkAccessFlags reads) {
    VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER}; m.srcAccessMask=writes; m.dstAccessMask=reads;
    vkCmdPipelineBarrier(cb,from,to,0,1,&m,0,nullptr,0,nullptr);
  }
  void reserve(std::unique_ptr<Buffer>& b,uint64_t n,bool host) {
    if (b && b->bytes>=n) return;
    b.reset(); b=std::make_unique<Buffer>(ctx_,n,host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      host ? VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT):0u);
  }
public:
  MatchedPeakRankVulkan(Context& ctx,bool strict,bool denormPreserve=true) : ctx_(ctx) {
    if (!strict || ctx.candidate.properties.limits.maxPerStageDescriptorStorageBuffers<9 ||
        ctx.candidate.properties.limits.maxDescriptorSetStorageBuffers<9)
      throw std::invalid_argument("Matched nomination unavailable");
    Buffer initial(ctx,16,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    std::string code=integration::matched_cfar::rankShader;
    if(!denormPreserve){
      const std::string denorm="spirv_execution_mode(extensions=[\"SPV_KHR_float_controls\"], capabilities=[4464], 4459, 64);\n";
      auto pos=code.find(denorm); if(pos!=std::string::npos) code.erase(pos,denorm.size());
    }
    kernel_=std::make_unique<Kernel>(ctx,code.c_str(),std::vector<Buffer*>(9,&initial),88,nullptr,3u);
    const auto& l=ctx.candidate.properties.limits;
    if(l.maxComputeSharedMemorySize>=25088 && l.maxComputeWorkGroupInvocations>=128 && l.maxComputeWorkGroupSize[0]>=128) {
      std::string code2048=integration::matched_cfar::rank2048Shader;
      if(!denormPreserve){
        const std::string denorm="spirv_execution_mode(extensions=[\"SPV_KHR_float_controls\"], capabilities=[4464], 4459, 64);\n";
        auto pos=code2048.find(denorm); if(pos!=std::string::npos) code2048.erase(pos,denorm.size());
      }
      kernel2048_=std::make_unique<Kernel>(ctx,code2048.c_str(),std::vector<Buffer*>(9,&initial),88,nullptr,3u);
    }
    if(l.maxComputeSharedMemorySize>=16384 && l.maxComputeWorkGroupInvocations>=128 && l.maxComputeWorkGroupSize[0]>=128) {
      std::string codeRadix=integration::matched_cfar::rankRadixShader;
      if(!denormPreserve){
        const std::string denorm="spirv_execution_mode(extensions=[\"SPV_KHR_float_controls\"], capabilities=[4464], 4459, 64);\n";
        auto pos=codeRadix.find(denorm); if(pos!=std::string::npos) codeRadix.erase(pos,denorm.size());
      }
      kernelRadix_=std::make_unique<Kernel>(ctx,codeRadix.c_str(),std::vector<Buffer*>(9,&initial),88,nullptr,3u);
    }
    if(l.maxComputeSharedMemorySize>=32768 && l.maxComputeWorkGroupInvocations>=256 && l.maxComputeWorkGroupSize[0]>=256) {
      std::string codeSort=integration::matched_cfar::rankRadixSort4096Shader;
      if(!denormPreserve){
        const std::string denorm="spirv_execution_mode(extensions=[\"SPV_KHR_float_controls\"], capabilities=[4464], 4459, 64);\n";
        auto pos=codeSort.find(denorm); if(pos!=std::string::npos) codeSort.erase(pos,denorm.size());
      }
      kernelRadixSort4096_=std::make_unique<Kernel>(ctx,codeSort.c_str(),std::vector<Buffer*>(9,&initial),88,nullptr,3u);
    }
  }
  bool prepareSlot(uint32_t slot,const RankRequest& input,Buffer* native=nullptr,Buffer* producerStamp=nullptr,Buffer* eligibility=nullptr,bool fastFp32=false) {
    if(slot>=3u || inFlight_) return false;
    auto& st=slots_[slot]; st={};
    if(slot==0u){shape_={}; issued_=false; maximum_=nullptr; fastFp32_=false; useRadix_=false;}
    if(!input.validAxes() || version_==UINT64_MAX) return false;
    if((native!=nullptr)!=(producerStamp!=nullptr) || (native && (!input.frame.valid() || input.frame.batch ||
        &producerStamp->context!=&ctx_ || !producerStamp->handle || producerStamp->bytes<sizeof(frame_) ||
        !(producerStamp->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))) return false;
    if(eligibility && (!native || &eligibility->context!=&ctx_ || !eligibility->handle || eligibility->bytes<21*4 ||
        !(eligibility->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))return false;
    const bool devLim=eligibility!=nullptr;
    const auto fr=input.frame; reserve(stampBuffer_,sizeof(frame_),false);
    const auto& s=input.shape; const auto& limits=ctx_.candidate.properties.limits;
    const uint64_t words=uint64_t(s.cells())*s.words;
    if(native && (&native->context!=&ctx_ || !(native->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !native->handle || (uint64_t(s.base)+words)*4>native->bytes || native->bytes>limits.maxStorageBufferRange)) return false;
    if(s.recordBytes()>limits.maxStorageBufferRange || words*4>limits.maxStorageBufferRange ||
        input.axes.size()*8>limits.maxStorageBufferRange) return false;
    if(!native) {
      if(!input.validHost()) return false;
      reserve(hostMax_,words*4,true);
      std::memcpy(hostMax_->mapped,input.maxima,words*4); hostMax_->flush(0,words*4); native=hostMax_.get();
    }
    if(uploadedAxes_!=input.axes) {
      const uint64_t size=input.axes.size()*8;
      reserve(axes_,size,false);reserve(axesUpload_,size,true);
      std::memcpy(axesUpload_->mapped,input.axes.data(),size);axesUpload_->flush(0,size);
      uploadedAxes_=input.axes;axesPending_=true;
    }
    const uint64_t radixBytes=radixScratchBytes(s);
    const bool radix=fastFp32 && kernelRadix_ && s.rowLimit>=(s.columns+1u)/2u &&
      radixBytes<=limits.maxStorageBufferRange;
    if(radix) {
      reserve(a_,std::max<uint64_t>(16,uint64_t(s.keep)*sizeof(Peak)),false);
      reserve(b_,radixBytes,false);
    } else {
      reserve(a_,s.recordBytes(),false); reserve(b_,s.recordBytes(),false);
    }
    reserve(status_,12,false);
    uint32_t count=1; while(count<(s.selected?s.selected:s.keep)) count*=2;
    reserve(ordered_,uint64_t(count)*sizeof(Peak),false);
    const std::vector<Buffer*> bindings{native,axes_.get(),a_.get(),b_.get(),status_.get(),producerStamp ? producerStamp : stampBuffer_.get(),stampBuffer_.get(),ordered_.get(),eligibility?eligibility:stampBuffer_.get()};
    if(radix) {
      kernelRadix_->bindBuffersSlot(slot,bindings);
      if(kernelRadixSort4096_) kernelRadixSort4096_->bindBuffersSlot(slot,bindings);
    } else {
      kernel_->bindBuffersSlot(slot,bindings);
      if(kernel2048_) kernel2048_->bindBuffersSlot(slot,bindings);
    }
    ++version_;
    st={s,fr,native,version_,false,devLim,fastFp32,radix};
    if(slot==0u){frame_=fr;deviceLimit_=devLim;maximum_=native;shape_=s;resultB_=false;fastFp32_=fastFp32;useRadix_=radix;}
    return true;
  }
  bool prepare(const RankRequest& input,Buffer* native=nullptr,Buffer* producerStamp=nullptr,Buffer* eligibility=nullptr,bool fastFp32=false) {
    return prepareSlot(0u,input,native,producerStamp,eligibility,fastFp32);
  }
  void recordSlot(uint32_t slot,VkCommandBuffer cb,bool allowBatchedInFlight=false) {
    if(slot>=3u) throw std::out_of_range("Peak rank slot out of range");
    auto& st=slots_[slot];
    if(!st.shape.valid() || (!allowBatchedInFlight && inFlight_) || vkGetFenceStatus(ctx_.device,ctx_.fence)!=VK_NOT_READY)
      throw std::logic_error("Missing peak nomination plan");
    const auto compute=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    inFlight_=true; st.issued=true; if(slot==0u) issued_=true;
    vkCmdUpdateBuffer(cb,stampBuffer_->handle,0,sizeof(st.frame),&st.frame);
    if(axesPending_){
      const VkBufferCopy axes{0,0,uploadedAxes_.size()*8};
      vkCmdCopyBuffer(cb,axesUpload_->handle,axes_->handle,1,&axes);axesPending_=false;
    }
    vkCmdFillBuffer(cb,status_->handle,0,st.useRadix?12:8,0);
    if(st.useRadix) vkCmdFillBuffer(cb,b_->handle,0,6176u*4u,0);
    dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_HOST_BIT|compute,
      VK_ACCESS_TRANSFER_WRITE_BIT|VK_ACCESS_HOST_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT,compute,
      VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    struct Push { RankShape s; uint32_t stage,padded,span,step,fromB,prior,groupRows,groupsX,deviceLimit,fastFp32; } p{};
    static_assert(sizeof(Push)==88);
    p.s=st.shape;p.deviceLimit=st.deviceLimit; p.padded=st.shape.padded(); p.fastFp32=st.fastFp32?1u:0u;
    if(st.useRadix) {
      const VkDescriptorSet rset=kernelRadix_->descriptorSet(slot);
      vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernelRadix_->pipeline);
      vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernelRadix_->layout,0,1,&rset,0,nullptr);
      const uint32_t maxWgX=ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0];
      const auto runRadix=[&](uint32_t stage,uint32_t gx,uint32_t gy=1u) {
        p.stage=stage; p.groupsX=gx;
        vkCmdPushConstants(cb,kernelRadix_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
        vkCmdDispatch(cb,gx,gy,1);
        dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
      };
      if(st.shape.columns<=2048u) {
        const uint32_t gx=std::min(st.shape.rows,maxWgX);
        runRadix(0u,gx,(st.shape.rows+gx-1u)/gx);
      } else {
        const uint32_t totalWg=(st.shape.cells()+127u)/128u;
        const uint32_t gx=std::min(totalWg,std::min(maxWgX,1024u));
        runRadix(1u,gx,1u);
      }
      const uint32_t maxPeaks=st.shape.rows*((st.shape.columns+1u)/2u);
      const uint32_t filterWg=std::max(1u,std::min((maxPeaks+127u)/128u,std::min(maxWgX,256u)));
      runRadix(2u,1u);
      runRadix(3u,filterWg);
      runRadix(4u,1u);
      runRadix(5u,filterWg);
      runRadix(6u,1u);
      runRadix(7u,filterWg);
      runRadix(8u,1u);
      runRadix(9u,filterWg);
      runRadix(10u,1u);
      runRadix(11u,filterWg);
      uint32_t sortCap=1u; while(sortCap<st.shape.keep) sortCap*=2u;
      uint32_t orderedCap=1u; while(orderedCap<(st.shape.selected?st.shape.selected:st.shape.keep)) orderedCap*=2u;
      if(sortCap<=2048u) {
        p.span=sortCap; p.step=orderedCap;
        runRadix(12u,1u);
      } else if(kernelRadixSort4096_) {
        p.span=sortCap; p.step=orderedCap;
        const VkDescriptorSet sset=kernelRadixSort4096_->descriptorSet(slot);
        vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernelRadixSort4096_->pipeline);
        vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernelRadixSort4096_->layout,0,1,&sset,0,nullptr);
        vkCmdPushConstants(cb,kernelRadixSort4096_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
        vkCmdDispatch(cb,1,1,1);
        dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
      } else {
        runRadix(13u,2u);
        runRadix(14u,1u);
        runRadix(15u,2u);
        if(orderedCap<=2048u) {
          p.step=orderedCap;
          runRadix(16u,1u);
        } else {
          runRadix(17u,2u);
          runRadix(18u,1u);
          runRadix(19u,2u);
        }
      }
      resultB_=false;
      return;
    }
    const VkDescriptorSet mset=kernel_->descriptorSet(slot);
    const auto bindMain=[&]{
      vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->pipeline);
      vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->layout,0,1,&mset,0,nullptr);
    };
    const auto dispatch=[&](uint32_t invocations) {
      const uint32_t groups=(invocations+63)/64;
      p.groupsX=std::min(groups,ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0]);
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
      vkCmdDispatch(cb,p.groupsX,(groups+p.groupsX-1)/p.groupsX,1);
      dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    };
    const uint32_t slots=st.shape.rows*p.padded;
    if(kernel2048_ && st.shape.columns<=2048u && st.shape.rows<=ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0]) {
      p.stage=6; p.groupsX=st.shape.rows;
      const VkDescriptorSet s2048=kernel2048_->descriptorSet(slot);
      vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel2048_->pipeline);
      vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel2048_->layout,0,1,&s2048,0,nullptr);
      vkCmdPushConstants(cb,kernel2048_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
      vkCmdDispatch(cb,st.shape.rows,1,1);
      dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
      bindMain();
    } else if(p.padded<=512u && st.shape.rows<=ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0]) {
      bindMain();
      p.stage=6; p.groupsX=st.shape.rows;
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
      vkCmdDispatch(cb,st.shape.rows,1,1);
      dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    } else if(p.padded>512u && (p.padded%512u)==0u) {
      bindMain();
      const uint32_t groups=st.shape.rows*(p.padded/512u);
      p.stage=8; p.groupsX=std::min(groups,ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0]);
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
      vkCmdDispatch(cb,p.groupsX,(groups+p.groupsX-1)/p.groupsX,1);
      dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
      for(p.span=1024;p.span<=p.padded;p.span*=2) {
        p.stage=1;
        for(p.step=p.span/2;p.step>=512;p.step/=2) dispatch(slots);
        p.stage=9; p.groupsX=std::min(groups,ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0]);
        vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
        vkCmdDispatch(cb,p.groupsX,(groups+p.groupsX-1)/p.groupsX,1);
        dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
      }
      p.stage=2; dispatch(slots);
    } else {
      bindMain();
      p.stage=0; dispatch(slots);
      p.stage=1;
      for(p.span=2;p.span<=p.padded;p.span*=2) for(p.step=p.span/2;p.step;p.step/=2) dispatch(slots);
      p.stage=2; dispatch(slots);
    }
    p.stage=3; p.prior=std::min(st.shape.rowLimit,p.padded);
    for(p.groupRows=1;p.groupRows<st.shape.rows;p.groupRows*=2) {
      const uint32_t groups=(st.shape.rows+2*p.groupRows-1)/(2*p.groupRows);
      const uint32_t stride=std::min(st.shape.keep,2*p.prior);
      dispatch(groups*stride); p.prior=stride; p.fromB^=1;
    }
    resultB_=bool(p.fromB);
    uint32_t capacity=1; while(capacity<(st.shape.selected?st.shape.selected:st.shape.keep)) capacity*=2;
    p.stage=4; p.step=capacity; dispatch(capacity);
    const uint32_t localBlock=std::min(capacity,512u);
    if(localBlock>=2u) {
      p.stage=7; p.step=localBlock; p.groupsX=capacity/localBlock;
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
      vkCmdDispatch(cb,p.groupsX,1,1);
      dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    }
    p.stage=5;
    for(p.span=localBlock*2u;p.span<=capacity;p.span*=2) for(p.step=p.span/2;p.step;p.step/=2) dispatch(capacity);
  }
  void record(VkCommandBuffer cb) { recordSlot(0u,cb,false); }
  uint64_t version() const {return version_;}
  uint64_t slotVersion(uint32_t slot) const {return slots_.at(slot).version;}
  bool issued(uint64_t version) const {return issued_ && version==version_;}
  bool slotIssued(uint32_t slot,uint64_t version) const {const auto& st=slots_.at(slot); return st.issued && st.version==version;}
  bool admitsDescriptorSlot(uint32_t slot,const integration::matched_cfar::FrameStamp& expected,uint32_t rows,uint32_t cols,uint32_t keep,
      const Buffer& maxima,uint32_t base,uint32_t words)const {
    const auto& st=slots_.at(slot);
    return st.maximum==&maxima && st.shape.base==base && st.shape.words==words && st.shape.valid() && st.frame.valid() && !st.frame.batch && !std::memcmp(&expected,&st.frame,sizeof(st.frame)) &&
      st.shape.rows==rows && st.shape.columns==cols && (st.shape.selected?st.shape.selected:st.shape.keep)==keep;
  }
  bool admitsDescriptor(const integration::matched_cfar::FrameStamp& expected,uint32_t rows,uint32_t cols,uint32_t keep,
      const Buffer& maxima,uint32_t base,uint32_t words)const {
    return admitsDescriptorSlot(0u,expected,rows,cols,keep,maxima,base,words);
  }
  bool retireAfterFence() {
    if(!inFlight_ || vkGetFenceStatus(ctx_.device,ctx_.fence)!=VK_SUCCESS) return false;
    inFlight_=false; return true;
  }
  Buffer& identityBuffer() const {return *stampBuffer_;}
  Buffer& selectedByCellBuffer() const {return *ordered_;}
  Buffer& rankedBuffer() const {return resultB_ ? *b_ : *a_;}
  Buffer& statusBuffer() const {return *status_;} // uint32 total,error
  bool run(const RankRequest& input,integration::matched_cfar::Ranked& out,bool fastFp32=false) {
    out={}; if(!prepare(input,nullptr,nullptr,nullptr,fastFp32)) return false;
    const uint64_t size=std::min<uint64_t>(shape_.keep,uint64_t(shape_.rows)*shape_.padded())*sizeof(Peak);
    reserve(readback_,16+size,true);
    submitMatchedCommand(ctx_,[&](VkCommandBuffer cb){
      record(cb);
      dependency(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
      const VkBufferCopy stats{0,0,8}, peaks{0,16,size};
      vkCmdCopyBuffer(cb,status_->handle,readback_->handle,1,&stats);
      vkCmdCopyBuffer(cb,rankedBuffer().handle,readback_->handle,1,&peaks);
      dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
    });
    inFlight_=false; readback_->invalidate(0,16+size);
    const auto* header=static_cast<const uint32_t*>(readback_->mapped);
    if(header[1] || header[0]>shape_.cells()) return false;
    out.total=header[0]; out.peaks.resize(std::min(shape_.keep,out.total));
    for(size_t i=0;i<out.peaks.size();++i) {
      const auto* record=header+4+4*i;
      std::memcpy(&out.peaks[i].ratio,record,sizeof(double));
      out.peaks[i].cell=record[2];out.peaks[i].valid=record[3];
    }
    return integration::matched_cfar::validRanked(shape_,out);
  }
};
