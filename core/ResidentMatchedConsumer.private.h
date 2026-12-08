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
      uint64_t& batch,Consume&& consume,const MatchedDescriptorVulkan::NativeWeights* weights=nullptr,
      MatchedDescriptorVulkan* overrideDescriptor=nullptr) {
    MatchedDescriptorVulkan& desc=overrideDescriptor?*overrideDescriptor:*descriptor_;
    const bool useExternal=overrideDescriptor!=nullptr||externalDescriptor_;
    const auto& shape=request.shape;
    const uint32_t selected=shape.selected?shape.selected:shape.keep;
    const uint32_t chunkCap=plan.float32?integration::matched_cfar::residentMaximumFamilies:integration::matched_cfar::maximumFamilies;
    if(poisoned_ || !plan.valid() || !request.validAxes() ||
       shape.rows!=plan.shape.rows || shape.columns!=plan.shape.columns ||
       shape.words!=maximum.cellWords || shape.base!=maximum.baseWords ||
       std::memcmp(&request.frame,&plan.frame,sizeof(Stamp)) ||
       shape.guard!=plan.shape.guard || shape.training!=plan.shape.training ||
       !selected || selected>4096 ||
       batch>UINT64_MAX-(selected+chunkCap-1)/chunkCap)
      throw std::invalid_argument("Resident matched bank plan differs from source or nomination");
    try {
      const uint32_t maxChunk=std::min(chunkCap,selected);
      auto initialStamp=plan.frame;initialStamp.batch=batch+1;
      if(useExternal && !desc.selectBank(plan.shape.bank))
        throw std::invalid_argument("Resident matched bank selection refused");
      const bool compactFused=plan.float32 && cfar_.compactFusedSupported();
      if(!rank_.prepare(request,&maximum.values,&maximum.stamp,weights?weights->eligibility:nullptr,plan.float32) ||
         !(useExternal?desc.matchesPlan(plan):desc.beginBank(plan,weights)) ||
         !desc.prepareChunk(rank_,maximum,initialStamp,0,maxChunk,selected) ||
         !cfar_.prepareGenerated(desc,raw,rawStamp,compactFused))
        throw std::invalid_argument("Resident matched bank capacity or source refused");
      submit("resident coherent bank",[&](VkCommandBuffer cb){
        rank_.record(cb);
        for(uint32_t first=0;first<selected;first+=chunkCap) {
          const uint32_t slots=std::min(chunkCap,selected-first);
          auto stamp=plan.frame;stamp.batch=++batch;
          desc.recordBatchedChunk(cb,first,slots,stamp);
          cfar_.recordBatchedChunk(cb,slots,true);
          const uint32_t phaseArg=(slots*plan.shape.phases)|
            (compactFused?integration::matched_cfar::compactSummaryFlag:0u);
          consume(cb,cfar_.familyDescriptorBuffer(),cfar_.outputBuffer(),cfar_.identityBuffer(),
            cfar_.batchStatusBuffer(),slots,phaseArg);
        }
      },[&]{
        const bool ranked=rank_.retireAfterFence();
        const bool descriptors=desc.retireAfterFence();
        const bool cfar=cfar_.retireAfterFence();
        if(!ranked || !descriptors || !cfar)throw std::logic_error("Resident coherent bank fence not retired");
      });
    } catch(...) {poisoned_=true;throw;}
  }
  // Record all active coherent banks (and optional pre-record fused maxima) into
  // an externally owned command buffer so the caller can batch with upstream/downstream
  // stages into a single Vulkan submission + fence wait.
  template<class PreRecord,class Consume> std::function<void()> recordBatched(VkCommandBuffer cb,
      uint32_t mask,const std::array<Plan,3>& plans,const Request& request,
      const std::array<MatchedDescriptorVulkan::Maximum,3>& maxima,Buffer& raw,Buffer& rawStamp,
      uint64_t& batch,PreRecord&& preRecord,Consume&& consume,
      const std::array<MatchedDescriptorVulkan::NativeWeights,3>& weights,
      MatchedDescriptorVulkan& desc) {
    const auto& shape=request.shape;
    const uint32_t selected=shape.selected?shape.selected:shape.keep;
    if(poisoned_ || !cb || !mask || (mask&~7u)!=0u || !request.validAxes() || !selected || selected>4096)
      throw std::invalid_argument("Resident matched batched plan invalid");
    try {
      uint32_t maxSlots=0, maxDepth=0;
      uint64_t maxScratch=0, maxOutput=0;
      std::array<uint32_t,3> chunkCaps{};
      std::array<bool,3> compactFlags{};
      uint64_t totalChunks=0;
      for(uint32_t bank=0;bank<3;++bank) if(mask&(1u<<bank)) {
        const auto& plan=plans[bank];
        const auto& maximum=maxima[bank];
        const uint32_t chunkCap=plan.float32?integration::matched_cfar::residentMaximumFamilies:integration::matched_cfar::maximumFamilies;
        if(!plan.valid() || plan.shape.bank!=bank ||
           shape.rows!=plan.shape.rows || shape.columns!=plan.shape.columns ||
           shape.words!=maximum.cellWords || shape.base!=maximum.baseWords ||
           std::memcmp(&request.frame,&plan.frame,sizeof(Stamp)) ||
           shape.guard!=plan.shape.guard || shape.training!=plan.shape.training)
          throw std::invalid_argument("Resident matched batched bank plan differs from source or nomination");
        chunkCaps[bank]=chunkCap;
        totalChunks+=(selected+chunkCap-1)/chunkCap;
        const uint32_t maxChunk=std::min(chunkCap,selected);
        maxSlots=std::max(maxSlots,maxChunk);
        maxDepth=std::max(maxDepth,plan.shape.depth);
        const bool compactFused=plan.float32 && cfar_.compactFusedSupported();
        compactFlags[bank]=compactFused;
        const uint64_t scratch=compactFused ? 16u :
          uint64_t(maxChunk)*(plan.width()+2)*plan.shape.phases*(plan.float32?8u:16u);
        const uint64_t output=compactFused ?
          uint64_t(maxChunk)*sizeof(integration::matched_cfar::CompactFamily) :
          uint64_t(maxChunk)*plan.shape.phases*sizeof(integration::matched_cfar::Phase);
        maxScratch=std::max(maxScratch,scratch);
        maxOutput=std::max(maxOutput,output);
      }
      if(batch>UINT64_MAX-totalChunks)
        throw std::invalid_argument("Resident matched batched sequence overflow");
      desc.reserveSharedBuffers(maxSlots,maxDepth);
      cfar_.reserveGeneratedShared(maxScratch,maxOutput);
      for(uint32_t bank=0;bank<3;++bank) if(mask&(1u<<bank)) {
        const auto& plan=plans[bank];
        const auto& maximum=maxima[bank];
        const uint32_t maxChunk=std::min(chunkCaps[bank],selected);
        auto initialStamp=plan.frame; initialStamp.batch=batch+1;
        if(!rank_.prepareSlot(bank,request,&maximum.values,&maximum.stamp,weights[bank].eligibility,plan.float32) ||
           !desc.matchesBankPlan(bank,plan) ||
           !desc.prepareChunkSlot(bank,rank_,bank,maximum,initialStamp,0,maxChunk,selected) ||
           !cfar_.prepareGeneratedSlot(bank,desc,raw,rawStamp,compactFlags[bank]))
          throw std::invalid_argument("Resident matched batched bank capacity or source refused");
      }
      preRecord(cb);
      computeBarrier(cb);
      for(uint32_t bank=0;bank<3;++bank) if(mask&(1u<<bank)) {
        const auto& plan=plans[bank];
        const uint32_t chunkCap=chunkCaps[bank];
        const bool compactFused=compactFlags[bank];
        rank_.recordSlot(bank,cb,true);
        for(uint32_t first=0;first<selected;first+=chunkCap) {
          const uint32_t slots=std::min(chunkCap,selected-first);
          auto stamp=plan.frame; stamp.batch=++batch;
          desc.recordBatchedChunkSlot(bank,cb,first,slots,stamp);
          cfar_.recordBatchedChunkSlot(bank,cb,slots,true);
          const uint32_t phaseArg=(slots*plan.shape.phases)|
            (compactFused?integration::matched_cfar::compactSummaryFlag:0u);
          consume(cb,cfar_.familyDescriptorBuffer(),cfar_.outputBuffer(),cfar_.identityBuffer(),
            cfar_.batchStatusBuffer(),slots,phaseArg);
        }
        computeBarrier(cb);
      }
      return [this,&desc]{
        const bool ranked=rank_.retireAfterFence();
        const bool descriptors=desc.retireAfterFence();
        const bool cfar=cfar_.retireAfterFence();
        if(!ranked || !descriptors || !cfar)throw std::logic_error("Resident coherent batched fence not retired");
      };
    } catch(...) {poisoned_=true;throw;}
  }
  // Batch all active coherent banks (and optional pre-record fused maxima) into
  // a single Vulkan submission + fence wait, eliminating per-bank queue drains.
  template<class PreRecord,class Consume,class PostFence> void runBatched(uint32_t mask,
      const std::array<Plan,3>& plans,const Request& request,
      const std::array<MatchedDescriptorVulkan::Maximum,3>& maxima,Buffer& raw,Buffer& rawStamp,
      uint64_t& batch,PreRecord&& preRecord,Consume&& consume,PostFence&& postFence,
      const std::array<MatchedDescriptorVulkan::NativeWeights,3>& weights,
      MatchedDescriptorVulkan& desc) {
    try {
      std::function<void()> retire;
      submit("resident coherent multi-bank batched",[&](VkCommandBuffer cb){
        retire=recordBatched(cb,mask,plans,request,maxima,raw,rawStamp,batch,
          std::forward<PreRecord>(preRecord),std::forward<Consume>(consume),weights,desc);
      },[&]{
        retire();
        postFence();
      });
    } catch(...) {poisoned_=true;throw;}
  }
};
