#pragma once
// Input is one dense bank of repaired canonical maxima. Leave the sorted
// prefix resident for nomination consumers; the IPC oracle copies only top K.
class MatchedPeakRankVulkan {
  using RankShape=integration::matched_cfar::RankShape;
  using RankRequest=integration::matched_cfar::RankRequest;
  using Peak=integration::matched_cfar::Peak;
  Context& ctx_;
  std::unique_ptr<Kernel> kernel_;
  std::unique_ptr<Buffer> axes_,axesUpload_,a_,b_,ordered_,status_,hostMax_,readback_,stampBuffer_;
  integration::matched_cfar::FrameStamp frame_{};
  bool inFlight_=false,issued_=false; uint64_t version_=0; Buffer* maximum_=nullptr;
  RankShape shape_{};
  std::vector<double> uploadedAxes_;bool axesPending_=false;
  bool resultB_=false,deviceLimit_=false;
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
    kernel_=std::make_unique<Kernel>(ctx,code.c_str(),std::vector<Buffer*>(9,&initial),88);
  }
  bool prepare(const RankRequest& input,Buffer* native=nullptr,Buffer* producerStamp=nullptr,Buffer* eligibility=nullptr) {
    if(inFlight_) return false;
    shape_={}; issued_=false; maximum_=nullptr; if(!input.validAxes() || version_==UINT64_MAX) return false;
    if((native!=nullptr)!=(producerStamp!=nullptr) || (native && (!input.frame.valid() || input.frame.batch ||
        &producerStamp->context!=&ctx_ || !producerStamp->handle || producerStamp->bytes<sizeof(frame_) ||
        !(producerStamp->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))) return false;
    if(eligibility && (!native || &eligibility->context!=&ctx_ || !eligibility->handle || eligibility->bytes<21*4 ||
        !(eligibility->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))return false;
    deviceLimit_=eligibility!=nullptr;
    frame_=input.frame; reserve(stampBuffer_,sizeof(frame_),false);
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
    reserve(a_,s.recordBytes(),false); reserve(b_,s.recordBytes(),false); reserve(status_,12,false);
    uint32_t count=1; while(count<(s.selected?s.selected:s.keep)) count*=2;
    reserve(ordered_,uint64_t(count)*sizeof(Peak),false);
    kernel_->bindBuffers({native,axes_.get(),a_.get(),b_.get(),status_.get(),producerStamp ? producerStamp : stampBuffer_.get(),stampBuffer_.get(),ordered_.get(),eligibility?eligibility:stampBuffer_.get()});
    maximum_=native; ++version_; shape_=s; resultB_=false; return true;
  }
  void record(VkCommandBuffer cb) {
    if(!shape_.valid() || inFlight_ || vkGetFenceStatus(ctx_.device,ctx_.fence)!=VK_NOT_READY) throw std::logic_error("Missing peak nomination plan");
    const auto compute=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    inFlight_=true; issued_=true; vkCmdUpdateBuffer(cb,stampBuffer_->handle,0,sizeof(frame_),&frame_);
    if(axesPending_){
      const VkBufferCopy axes{0,0,uploadedAxes_.size()*8};
      vkCmdCopyBuffer(cb,axesUpload_->handle,axes_->handle,1,&axes);axesPending_=false;
    }
    vkCmdFillBuffer(cb,status_->handle,0,8,0);
    dependency(cb,VK_PIPELINE_STAGE_TRANSFER_BIT|VK_PIPELINE_STAGE_HOST_BIT|compute,
      VK_ACCESS_TRANSFER_WRITE_BIT|VK_ACCESS_HOST_WRITE_BIT|VK_ACCESS_SHADER_WRITE_BIT,compute,
      VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    struct Push { RankShape s; uint32_t stage,padded,span,step,fromB,prior,groupRows,groupsX,deviceLimit; } p{};
    static_assert(sizeof(Push)==88);
    p.s=shape_;p.deviceLimit=deviceLimit_; p.padded=shape_.padded();
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->pipeline);
    vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,kernel_->layout,0,1,&kernel_->set,0,nullptr);
    const auto dispatch=[&](uint32_t invocations) {
      const uint32_t groups=(invocations+63)/64;
      p.groupsX=std::min(groups,ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0]);
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
      vkCmdDispatch(cb,p.groupsX,(groups+p.groupsX-1)/p.groupsX,1);
      dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    };
    const uint32_t slots=shape_.rows*p.padded;
    if(p.padded<=512u && shape_.rows<=ctx_.candidate.properties.limits.maxComputeWorkGroupCount[0]) {
      p.stage=6; p.groupsX=shape_.rows;
      vkCmdPushConstants(cb,kernel_->layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);
      vkCmdDispatch(cb,shape_.rows,1,1);
      dependency(cb,compute,VK_ACCESS_SHADER_WRITE_BIT,compute,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT);
    } else {
      p.stage=0; dispatch(slots);
      p.stage=1;
      for(p.span=2;p.span<=p.padded;p.span*=2) for(p.step=p.span/2;p.step;p.step/=2) dispatch(slots);
      p.stage=2; dispatch(slots);
    }
    p.stage=3; p.prior=std::min(shape_.rowLimit,p.padded);
    for(p.groupRows=1;p.groupRows<shape_.rows;p.groupRows*=2) {
      const uint32_t groups=(shape_.rows+2*p.groupRows-1)/(2*p.groupRows);
      const uint32_t stride=std::min(shape_.keep,2*p.prior);
      dispatch(groups*stride); p.prior=stride; p.fromB^=1;
    }
    resultB_=bool(p.fromB);
    uint32_t capacity=1; while(capacity<(shape_.selected?shape_.selected:shape_.keep)) capacity*=2;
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
  uint64_t version() const {return version_;}
  bool issued(uint64_t version) const {return issued_ && version==version_;}
  bool admitsDescriptor(const integration::matched_cfar::FrameStamp& expected,uint32_t rows,uint32_t cols,uint32_t keep,
      const Buffer& maxima,uint32_t base,uint32_t words)const {
    return maximum_==&maxima && shape_.base==base && shape_.words==words && shape_.valid() && frame_.valid() && !frame_.batch && !std::memcmp(&expected,&frame_,sizeof(frame_)) &&
      shape_.rows==rows && shape_.columns==cols && (shape_.selected?shape_.selected:shape_.keep)==keep;
  }
  bool retireAfterFence() {
    if(!inFlight_ || vkGetFenceStatus(ctx_.device,ctx_.fence)!=VK_SUCCESS) return false;
    inFlight_=false; return true;
  }
  Buffer& identityBuffer() const {return *stampBuffer_;}
  Buffer& selectedByCellBuffer() const {return *ordered_;}
  Buffer& rankedBuffer() const {return resultB_ ? *b_ : *a_;}
  Buffer& statusBuffer() const {return *status_;} // uint32 total,error
  bool run(const RankRequest& input,integration::matched_cfar::Ranked& out) {
    out={}; if(!prepare(input)) return false;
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
