#pragma once
// Production resident CAF retention. The resident frame controller owns this
// object and serializes record -> fence -> commit. Nine slots preserve eight
// committed source frames while a new frame is still provisional. Numerical
// conversion reuses CafWideHistory's bit-exact transpose.
class ResidentCafHistory {
public:
  using Stamp = integration::matched_cfar::FrameStamp;
  struct Age {
    Stamp stamp{};
    uint64_t base=0;
    uint32_t rowStride=0,channelStride=0;
  };
private:
  Context& context_;
  const uint32_t rows_,columns_,channels_,groups_;
  const uint64_t frameElements_;
  std::unique_ptr<Buffer> history_;
  std::array<std::unique_ptr<Buffer>,9> stamps_;
  std::unique_ptr<Kernel> transpose_;
  uint64_t boundNativeId_=0;
  std::array<Age,8> ages_{};
  uint32_t count_=0,next_=0;
  uint64_t hop_=0;
  Stamp pending_{};
  bool recorded_=false;
  static uint64_t elements(uint32_t rows,uint32_t columns,uint32_t channels) {
    if(!rows || !columns || !channels ||
       uint64_t(rows)*columns>UINT32_MAX/uint64_t(channels)/9)
      throw std::invalid_argument("Resident CAF history geometry exceeds address range");
    return uint64_t(rows)*columns*channels;
  }
  static uint32_t groups(uint32_t rows,uint32_t columns,uint32_t channels) {
    const uint64_t n=((uint64_t(rows)+15)/16)*((uint64_t(columns)+15)/16)*channels;
    if(n>UINT32_MAX/128)throw std::invalid_argument("Resident CAF history dispatch overflow");
    return uint32_t(n);
  }
  static bool valid(const Stamp& s) {
    return s.valid() && s.batch==0;
  }
  bool continues(const Stamp& s) const {
    if(!count_)return false;
    const auto& p=ages_[0].stamp;
    return s.epoch==p.epoch && s.plan==p.plan && s.lane==p.lane &&
      p.sequence!=UINT64_MAX && s.sequence==p.sequence+1 &&
      s.sourceGeneration>p.sourceGeneration &&
      s.firstSample>p.firstSample &&
      s.endSample-s.firstSample==p.endSample-p.firstSample &&
      (!hop_ || s.firstSample-p.firstSample==hop_);
  }
public:
  ResidentCafHistory(Context& context,uint32_t rows,uint32_t columns,uint32_t channels)
    :context_(context),rows_(rows),columns_(columns),channels_(channels),
     groups_(groups(rows,columns,channels)),frameElements_(elements(rows,columns,channels)) {
    const auto& l=context_.candidate.properties.limits;
    const uint64_t bytes=frameElements_*9*8;
    if(bytes>l.maxStorageBufferRange || groups_>l.maxComputeWorkGroupCount[0] ||
       l.maxComputeWorkGroupInvocations<128 || l.maxComputeWorkGroupSize[0]<128 ||
       l.maxComputeSharedMemorySize<16*17*8 ||
       l.maxPerStageDescriptorStorageBuffers<2 || l.maxDescriptorSetStorageBuffers<2)
      throw std::invalid_argument("Resident CAF history exceeds device capacity");
    history_=std::make_unique<Buffer>(context_,bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    for(auto& stamp:stamps_)stamp=std::make_unique<Buffer>(context_,sizeof(Stamp),VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  }
  ResidentCafHistory(const ResidentCafHistory&)=delete;
  ResidentCafHistory& operator=(const ResidentCafHistory&)=delete;
  // Must be called before any submission using this frame. Record never
  // changes the eight committed slots, so discarding an unsubmitted command
  // does not destroy useful history.
  void record(VkCommandBuffer cb,Buffer& native,const Stamp& stamp) {
    if(recorded_ || !valid(stamp) || &native.context!=&context_ ||
       !native.handle || native.bytes<frameElements_*8 ||
       !(native.properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      throw std::invalid_argument("Resident CAF history source or transaction invalid");
    if(count_ && stamp.epoch==ages_[0].stamp.epoch &&
       (stamp.sequence<=ages_[0].stamp.sequence ||
        stamp.sourceGeneration<=ages_[0].stamp.sourceGeneration))
      throw std::invalid_argument("Resident CAF history source is stale");
    const std::vector<Buffer*> bindings{&native,history_.get()};
    if(transpose_){
      if(boundNativeId_!=native.id){transpose_->bindBuffers(bindings);boundNativeId_=native.id;}
    }else{
      const auto code=integration::caf_ring_trial::wide_history::shader(
        integration::caf_ring_trial::wide_history::Layout::transposed32);
      transpose_=std::make_unique<Kernel>(context_,code.c_str(),bindings,
        sizeof(integration::caf_ring_trial::wide_history::Push));
      boundNativeId_=native.id;
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&mb,0,nullptr,0,nullptr);
    transpose_->appendWide(cb,integration::caf_ring_trial::wide_history::Push{
      rows_,columns_,channels_,next_},groups_*128);
    vkCmdUpdateBuffer(cb,stamps_[next_]->handle,0,sizeof(Stamp),&stamp);
    mb.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&mb,0,nullptr,0,nullptr);
    pending_=stamp;recorded_=true;
  }
  // Preview post-commit ages and count for batched same-submission recording
  // before the queue fence retires commit(). Does not mutate committed state.
  uint32_t previewCommit(std::array<Age,8>& outAges) const {
    if(!recorded_)throw std::logic_error("Resident CAF history has no pending recording");
    uint32_t nextCount=1u;
    outAges={};
    if(continues(pending_)){
      nextCount=std::min(8u,count_+1u);
      for(uint32_t a=nextCount-1u;a>0u;--a)outAges[a]=ages_[a-1u];
    }
    outAges[0]={pending_,uint64_t(next_)*frameElements_,channels_*columns_,columns_};
    return nextCount;
  }
  Buffer& pendingIdentityBuffer() {
    if(!recorded_)throw std::logic_error("Resident CAF history has no pending identity");
    return *stamps_[next_];
  }
  uint32_t activeAvailable() const {
    if(!recorded_)return count_;
    return continues(pending_)?std::min(8u,count_+1u):1u;
  }
  const Stamp& activeTopStamp() const {
    if(recorded_)return pending_;
    if(!count_)throw std::logic_error("Resident CAF history empty");
    return ages_[0].stamp;
  }
  Buffer& activeIdentityBuffer() {
    return recorded_?pendingIdentityBuffer():identityBuffer();
  }
  // Caller has observed this queue's successful fence. No source data is read
  // by the CPU; only immutable acquisition identity is committed here.
  void commit() {
    if(!recorded_)throw std::logic_error("Resident CAF history has no completed recording");
    if(continues(pending_)) {
      if(!hop_)hop_=pending_.firstSample-ages_[0].stamp.firstSample;
      count_=std::min(8u,count_+1);
    } else {count_=1;hop_=0;ages_={};}
    for(uint32_t a=count_-1;a>0;--a)ages_[a]=ages_[a-1];
    ages_[0]={pending_,uint64_t(next_)*frameElements_,channels_*columns_,columns_};
    next_=(next_+1)%9;pending_={};recorded_=false;
  }
  // Only after an unsubmitted command is discarded or all submitted work has
  // completed. On device loss the entire context and this owner are discarded.
  void abort() noexcept {pending_={};recorded_=false;}
  void reset() {
    if(recorded_)throw std::logic_error("Resident CAF history reset during pending work");
    count_=0;next_=0;hop_=0;ages_={};
  }
  Buffer& buffer() {return *history_;}
  Buffer& identityBuffer() {
    if(recorded_ || !count_)throw std::logic_error("Resident CAF history identity unavailable");
    return *stamps_[ages_[0].base/frameElements_];
  }
  uint32_t nextSlot()const{return next_;}
  uint32_t available() const {return count_;}
  const std::array<Age,8>& ages() const {
    if(recorded_)throw std::logic_error("Resident CAF history read before fence");
    return ages_;
  }
};
