#pragma once
// Same-context consumer used by the resident coherent producer. The rank,
// fixed-family descriptor and CFAR owners retain every intermediate in device
// memory. Only immutable geometry/threshold controls arrive from the host.
class ResidentMatchedConsumer {
  using Plan=integration::matched_cfar::DescriptorPlan;
  using Request=integration::matched_cfar::RankRequest;
  using Stamp=integration::matched_cfar::FrameStamp;
  Context& context_;
  MatchedPeakRankVulkan rank_;
  bool externalDescriptor_=false;
  std::shared_ptr<MatchedDescriptorVulkan> descriptor_;
  MatchedFamilyCfarVulkan cfar_;
  bool poisoned_=false;
  template<class Record,class Retire> void submit(const char* phase,Record&& record,Retire&& retire) {
    gpu_reference::CommandOwner command(context_);command.allocate();
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(command.command,&begin),phase);
    record(command.command);
    check(vkEndCommandBuffer(command.command),phase);
    gpu_reference::submitAndWait(context_,command.command,phase,std::forward<Retire>(retire));
  }
public:
  explicit ResidentMatchedConsumer(Context& context,std::shared_ptr<MatchedDescriptorVulkan> sharedDescriptor={})
    :context_(context),rank_(context,context.cafRingFloat64,context.cafRingStrictFloat64),
     externalDescriptor_(bool(sharedDescriptor)),
     descriptor_(sharedDescriptor?std::move(sharedDescriptor):std::make_shared<MatchedDescriptorVulkan>(context,context.cafRingFloat64)),
     cfar_(context,context.cafRingFloat64,context.cafRingStrictFloat64) {}
  ResidentMatchedConsumer(const ResidentMatchedConsumer&)=delete;
  ResidentMatchedConsumer& operator=(const ResidentMatchedConsumer&)=delete;
  // consume appends the merge to this same command; the owner fences all stages
  // before any input binding is reused. A fixed number of
  // chunks includes empty tails; actual family counts and refusals are read
  // only by the following GPU stages. batch is shared across all banks of
  // this acquisition endpoint and starts at zero once per frame.
  template<class Consume> void run(const Plan& plan,const Request& request,
      const MatchedDescriptorVulkan::Maximum& maximum,Buffer& raw,Buffer& rawStamp,
      uint64_t& batch,Consume&& consume,const MatchedDescriptorVulkan::NativeWeights* weights=nullptr) {
    const auto& shape=request.shape;
    const uint32_t selected=shape.selected?shape.selected:shape.keep;
    if(poisoned_ || !plan.valid() || !request.validAxes() ||
       shape.rows!=plan.shape.rows || shape.columns!=plan.shape.columns ||
       shape.words!=maximum.cellWords || shape.base!=maximum.baseWords ||
       std::memcmp(&request.frame,&plan.frame,sizeof(Stamp)) ||
       shape.guard!=plan.shape.guard || shape.training!=plan.shape.training ||
       !selected || selected>4096 ||
       batch>UINT64_MAX-(selected+integration::matched_cfar::maximumFamilies-1)/
          integration::matched_cfar::maximumFamilies)
      throw std::invalid_argument("Resident matched bank plan differs from source or nomination");
    try {
      const uint32_t maxChunk=std::min(integration::matched_cfar::maximumFamilies,selected);
      auto initialStamp=plan.frame;initialStamp.batch=batch+1;
      if(!rank_.prepare(request,&maximum.values,&maximum.stamp,weights?weights->eligibility:nullptr) ||
         !(externalDescriptor_?descriptor_->matchesPlan(plan):descriptor_->beginBank(plan,weights)) ||
         !descriptor_->prepareChunk(rank_,maximum,initialStamp,0,maxChunk,selected) ||
         !cfar_.prepareGenerated(*descriptor_,raw,rawStamp))
        throw std::invalid_argument("Resident matched bank capacity or source refused");
      submit("resident coherent bank",[&](VkCommandBuffer cb){
        rank_.record(cb);
        for(uint32_t first=0;first<selected;first+=integration::matched_cfar::maximumFamilies) {
          const uint32_t slots=std::min(integration::matched_cfar::maximumFamilies,selected-first);
          auto stamp=plan.frame;stamp.batch=++batch;
          descriptor_->recordBatchedChunk(cb,first,slots,stamp);
          cfar_.recordBatchedChunk(cb,slots,true);
          consume(cb,cfar_.familyDescriptorBuffer(),cfar_.outputBuffer(),cfar_.identityBuffer(),
            cfar_.batchStatusBuffer(),slots,slots*plan.shape.phases);
        }
      },[&]{
        const bool ranked=rank_.retireAfterFence();
        const bool descriptors=descriptor_->retireAfterFence();
        const bool cfar=cfar_.retireAfterFence();
        if(!ranked || !descriptors || !cfar)throw std::logic_error("Resident coherent bank fence not retired");
      });
    } catch(...) {poisoned_=true;throw;}
  }
};
