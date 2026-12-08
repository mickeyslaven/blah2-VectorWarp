#pragma once
#include "ResidentBeamCalibration.private.h"
// Thin resident implementation of the canonical fixed-hypothesis product
// owner. Acquisition, geometry, projection/reduction, nomination, CFAR and
// final tracking retain their existing numerical owners.
struct SharedCoherentScratch {
 struct Entry {
  uint32_t rows=0,columns=0; bool f64=false;
  std::shared_ptr<MatchedDescriptorVulkan> sourceGeometry;
  std::shared_ptr<ResidentNativeGuided> native;
  std::shared_ptr<ResidentMatchedConsumer> matched;
  uint32_t maximaMask=0;
  bool maximaCompact16=false;
  std::shared_ptr<ResidentGuidedMaxima> maxima;
 };
 std::vector<Entry> entries;
 Entry& get(Context& ctx,uint32_t rows,uint32_t columns){
  for(auto& e:entries)if(e.rows==rows&&e.columns==columns&&e.f64==ctx.cafRingFloat64)return e;
  Entry e;e.rows=rows;e.columns=columns;e.f64=ctx.cafRingFloat64;
  e.sourceGeometry=std::make_shared<MatchedDescriptorVulkan>(ctx,ctx.cafRingFloat64);
  e.native=std::make_shared<ResidentNativeGuided>(ctx,rows,columns);
  e.matched=std::make_shared<ResidentMatchedConsumer>(ctx,e.sourceGeometry);
  entries.push_back(std::move(e));
  return entries.back();
 }
};
class ResidentCoherentProducer final : public ResidentFramePipeline::CanonicalProducer {
  using Engine=integration::CoherentPathEvidence;
  using Stamp=integration::matched_cfar::FrameStamp;
  using Receipt=ResidentFramePipeline::ProducerReceipt;
  using Reason=canonical_gpu_detections::ExclusionReason;
  const resident::Config config_;
  Engine::ResidentGeometry geometry_;
  std::deque<int> delay_;
  std::deque<double> doppler_;
  std::unique_ptr<CoherentBeamBank> beams_;
  Context* context_=nullptr;
  std::shared_ptr<SharedCoherentScratch> sharedScratch_;
  std::unique_ptr<ResidentCafHistory> history_;
  std::shared_ptr<MatchedDescriptorVulkan> sourceGeometry_;
  std::shared_ptr<ResidentNativeGuided> native_;
  std::shared_ptr<ResidentGuidedMaxima> maxima_;
  std::shared_ptr<ResidentMatchedConsumer> matched_;
  std::unique_ptr<ResidentBeamCalibration> calibration_;
  Stamp preparedSource_{};
  integration::matched_cfar::RankRequest rankRequest_;
  std::vector<double> alphas_;
  uint32_t maximaMask_=0;
  const bool phaseCoherent_;
  std::unique_ptr<Buffer> powerEligibility_;
  bool failed_=false;
  static Engine::Config geometryConfig(const resident::Config& config) {
    const auto& c=config.coherent;Engine::Config out;
    out.maximumCpis=8;out.delayMotionBins=c.delayMotionBins;out.dopplerMotionBins=c.dopplerMotionBins;
    out.cpiHopSeconds=c.cpiHopSeconds;out.minimumCoherence=0;out.phaseDirection=c.phaseDirection;
    out.delayDriftPerHz=c.delayDriftPerHz;out.beamCount=c.beamCount;
    out.refineDopplerPhase=c.refineDopplerPhase;out.interpolateDelay=c.interpolateDelay;
    out.heterodyneCenterHz=c.heterodyneCenterHz;out.delaySampleRateHz=c.delaySampleRateHz;
    out.localDftPhaseOriginTwiceSamples=c.localDftPhaseOriginTwiceSamples;
    out.sourceDomain={c.sourceDomainEnabled,c.minimumDelay,c.minimumAbsDopplerHz};
    return out;
  }
  detection::CoherentCfarUnion::Config publicationPolicy(const Engine::FixedPlan& plan) const {
    const auto& c=config_.coherent;
      detection::CoherentCfarUnion::Config policy;
      policy.pfa=c.nominalPfa;policy.familyPfaFraction=c.familyPfaFraction;
      policy.guard=uint32_t(config_.detector.guard);policy.training=uint32_t(config_.detector.train);
      policy.minimumDelay=c.minimumDelay;policy.minimumAbsDopplerHz=c.minimumAbsDopplerHz;
      policy.spatialTrials=plan.beams;policy.selectedCandidateLimit=c.selectedCandidateLimit;
      policy.maximumWork=uint64_t(1)<<31;
      policy.workers=std::min(4u,std::max(1u,std::thread::hardware_concurrency()));
    return policy;
  }
  std::array<uint32_t,8> selectedCapacities(const Engine::FixedPlan& base) const {
    const auto& c=config_.coherent;std::array<uint32_t,8> result{};
    const uint64_t paths=uint64_t(base.beams)*(2*base.delayMotionBins+1)*(2*base.dopplerMotionBins+1);
    detection::CoherentCfarUnion owner(publicationPolicy(base));
    for(uint32_t mask:{1u,3u,7u}) {
      auto plan=base;plan.readyTrials=0;uint32_t banks=0;
      for(uint32_t bank=0;bank<3;++bank)if(mask&(1u<<bank)) {
        ++banks;plan.readyTrials+=paths*Engine::phaseTrials(2u<<bank,c.refineDopplerPhase);
      }
      detection::CoherentCfarUnion::Result admission;
      admission.declaredTrials=plan.declaredTrials;
      admission.declaredSearchTrials=plan.declaredTrials*uint64_t(plan.rows)*plan.columns;
      if(!owner.requiresSelected(plan,admission) || !owner.admitSelected(plan,banks,admission))
        throw std::invalid_argument("Resident selected policy cannot admit the configured aperture population");
      result[mask]=uint32_t(admission.candidateCapacity);
    }
    return result;
  }
  void prepareNomination(const Engine::FixedPlan& plan) {
    const auto& c=config_.coherent;const auto& g=config_.geometry;
    if(plan.refusal || !plan.declaredTrials)throw std::invalid_argument(
      plan.refusal?plan.refusal:"Resident coherent trial inventory empty");
    const uint32_t guard=config_.detector.guard,train=config_.detector.train;
    const double pfa=c.nominalPfa*c.familyPfaFraction/double(plan.declaredTrials);
    ::CfarDetector1D detector(pfa,int8_t(guard),int8_t(train),c.minimumDelay,c.minimumAbsDopplerHz);
    alphas_.resize(2*train+1);
    for(uint32_t n=1;n<alphas_.size();++n)alphas_[n]=detector.matchedThreshold({double(n),n});
    const uint32_t rowLimit=g.delays>511?(g.delays+1)/2:256;
    rankRequest_.shape={g.doppler,g.delays,0,14,guard,train,std::min(rowLimit,c.selectedCandidateLimit),
      c.selectedCandidateLimit,c.minimumDelay,c.selectedCandidateLimit,c.minimumAbsDopplerHz};
    rankRequest_.axes.assign(delay_.begin(),delay_.end());
    rankRequest_.axes.insert(rankRequest_.axes.end(),doppler_.begin(),doppler_.end());
    rankRequest_.axes.insert(rankRequest_.axes.end(),alphas_.begin(),alphas_.end());
  }
  void initialize(Context& ctx) {
    if(context_ && context_!=&ctx)throw std::invalid_argument("Resident coherent context changed");
    if(!phaseCoherent_){
      if(powerEligibility_)return;
      context_=&ctx;
      powerEligibility_=std::make_unique<Buffer>(ctx,21u*4u,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      return;
    }
    if(history_)return;
    const auto& g=config_.geometry;
    context_=&ctx;
    history_=std::make_unique<ResidentCafHistory>(ctx,g.doppler,g.delays,g.channels);
    if(sharedScratch_){
      auto& e=sharedScratch_->get(ctx,g.doppler,g.delays);
      // Each lane owns its own MatchedDescriptorVulkan so lanes at different RF
      // carrier frequencies keep their static geometry/FIR pools resident without
      // thrashing uploads across lane switches, while still sharing native/rank/CFAR.
      sourceGeometry_=std::make_shared<MatchedDescriptorVulkan>(ctx,ctx.cafRingFloat64);
      native_=e.native;matched_=e.matched;
    }else{
      sourceGeometry_=std::make_shared<MatchedDescriptorVulkan>(ctx,ctx.cafRingFloat64);
      native_=std::make_shared<ResidentNativeGuided>(ctx,g.doppler,g.delays);
      matched_=std::make_shared<ResidentMatchedConsumer>(ctx,sourceGeometry_);
    }
    native_->prewarm(config_.coherent.refineDopplerPhase);
  }
  template<class Record> void submit(const char* phase,Record&& record) {
    gpu_reference::CommandOwner command(*context_);command.allocate();
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(command.command,&begin),phase);record(command.command);
    check(vkEndCommandBuffer(command.command),phase);
    gpu_reference::submitAndWait(*context_,command.command,phase);
  }
  Engine::MatchedNativeAperture apertureFrom(const Stamp& stamp,const std::array<ResidentCafHistory::Age,8>& ages,uint32_t available) const {
    Engine::MatchedNativeAperture out;out.stamp=stamp;out.epoch=stamp.epoch;
    out.rows=config_.geometry.doppler;out.columns=config_.geometry.delays;
    out.channels=config_.geometry.channels;out.samples=uint32_t(history_->buffer().bytes/8);out.float32=true;
    for(uint32_t age=0;age<available;++age) {
      out.sequence[age]=ages[age].stamp.sequence;out.first[age]=ages[age].stamp.firstSample;
      out.end[age]=ages[age].stamp.endSample;out.source[age]=uint32_t(ages[age].base);
      out.rowStride[age]=ages[age].rowStride;out.channelStride[age]=ages[age].channelStride;
    }
    return out;
  }
  Engine::MatchedNativeAperture aperture(const Stamp& stamp) const {
    return apertureFrom(stamp,history_->ages(),history_->available());
  }
  void ensureMaxima(const Engine::MatchedNativeAperture& source,bool useCompact16) {
    const auto& c=config_.coherent;
    if(!maxima_ || maximaMask_!=7u) {
      uint64_t deviceAvail=0;
      {std::lock_guard<std::mutex> lock(allocationsMutex);
       const auto& b=deviceAllocations.at(context_->device).budget;
       deviceAvail=b.deviceLimit()>b.deviceUsed()?b.deviceLimit()-b.deviceUsed():0;}
      const uint64_t cellBytes=useCompact16?16ull:sizeof(integration::CoherentReduction::Cell);
      const uint64_t threeBanks=3ull*source.rows*source.columns*cellBytes;
      const bool useSingleBank=(c.beamCount!=0u)||(deviceAvail<threeBanks+(128ull<<20));
      if(sharedScratch_){
        auto& e=sharedScratch_->get(*context_,source.rows,source.columns);
        if(!e.maxima || e.maximaMask!=7u || e.maximaCompact16!=useCompact16){
          maxima_.reset();e.maxima.reset();
          e.maxima=std::make_shared<ResidentGuidedMaxima>(*context_,source.rows,source.columns,7u,useSingleBank,useCompact16);
          e.maximaMask=7u;e.maximaCompact16=useCompact16;
        }
        maxima_=e.maxima;maximaMask_=7u;
      }else{
        maxima_.reset();
        maxima_=std::make_shared<ResidentGuidedMaxima>(*context_,source.rows,source.columns,7u,useSingleBank,useCompact16);maximaMask_=7u;
      }
    }
  }
  void prepareSourceImpl(VkCommandBuffer externalCb,Context& ctx,const ResidentFrameConfig& frame,gpu_reference::Stage& reference,
      Buffer* ordinary,Buffer* refinement,uint32_t refinementCount,const Stamp& stamp) {
    if(failed_ || preparedSource_.valid())throw std::logic_error("Resident coherent source transaction unavailable");
    initialize(ctx);
    try{
      const auto& c=config_.coherent;
      if(!phaseCoherent_){
        if(beams_ && !calibration_){
          const uint32_t anchor=config_.reference.mode==resident::ReferenceMode::capturedArray?
            config_.surveillanceChannels.front():config_.reference.channels.front();
          calibration_=std::make_unique<ResidentBeamCalibration>(ctx,frame,beams_.get(),refinement?refinementCount:0,
            anchor,c.minimumPilotCoherence,std::array<uint32_t,8>{});
        }
        std::array<uint32_t,21> elig{};
        static_assert(sizeof(stamp)==16u*4u);
        std::memcpy(elig.data()+4,&stamp,sizeof(stamp));
        const auto rec=[&](VkCommandBuffer cb){
          if(beams_) calibration_->record(cb,reference.metadataBuffer(),ordinary,refinement,stamp,0);
          vkCmdUpdateBuffer(cb,powerEligibility_->handle,0,sizeof(elig),elig.data());
        };
        if(externalCb)rec(externalCb);
        else submit("resident power canonical eligibility",rec);
        preparedSource_=stamp;
        return;
      }
      geometry_.admit(stamp,c.captureSampleRateHz,delay_,doppler_,beams_?config_.geometry.channels:0,
        {},nullptr,beams_!=nullptr);
      if(!calibration_){
        const auto plan=geometry_.fixedPlan();prepareNomination(plan);
        const uint32_t anchor=config_.reference.mode==resident::ReferenceMode::capturedArray?
          config_.surveillanceChannels.front():config_.reference.channels.front();
        calibration_=std::make_unique<ResidentBeamCalibration>(ctx,frame,beams_.get(),refinement?refinementCount:0,
          anchor,c.minimumPilotCoherence,selectedCapacities(plan));
      }
      const auto rec=[&](VkCommandBuffer cb){
        calibration_->record(cb,reference.metadataBuffer(),ordinary,refinement,stamp,history_->nextSlot());
      };
      if(externalCb)rec(externalCb);
      else submit("resident device source calibration",rec);
      preparedSource_=stamp;
    }catch(...){failed_=true;throw;}
  }
public:
  explicit ResidentCoherentProducer(const resident::Config& config,std::shared_ptr<SharedCoherentScratch> sharedScratch={})
    :config_(config),geometry_(geometryConfig(config)),
     delay_(config.delayAxis.begin(),config.delayAxis.end()),doppler_(config.dopplerAxis.begin(),config.dopplerAxis.end()),
     sharedScratch_(std::move(sharedScratch)),phaseCoherent_(config.coherent.selectedCandidateLimit!=0) {
    const auto& c=config.coherent;const auto& g=config.geometry;
    const bool validPhase=phaseCoherent_?(c.selectedCandidateLimit==4096&&c.familyPfaFraction==0.5&&(c.beamCount||g.channels==1)):
      (c.selectedCandidateLimit==0&&c.familyCapacity==0&&c.familyPfaFraction==0.0);
    if(!c.enabled || !validPhase || (c.beamCount && c.beamCount!=config.fusion.beams))
      throw std::invalid_argument("Resident coherent fixed-publication plan unsupported");
    if(c.beamCount) {
      CoherentBeamBank::Config b;b.frequencyHz=config.fusion.frequencyHz;b.beams=c.beamCount;
      b.directPathAzimuthRad=config.fusion.directPathAzimuthRad;b.directPathNullDb=config.fusion.directPathNullDb;
      b.positionsM=c.positionsM;
      if(b.positionsM.size()!=g.channels)throw std::invalid_argument("Resident coherent original geometry missing");
      b.measuredResponses.assign(config.fusion.manifoldResponses.begin(),config.fusion.manifoldResponses.end());
      b.measuredDirectResponse.assign(config.fusion.directResponse.begin(),config.fusion.directResponse.end());
      beams_=std::make_unique<CoherentBeamBank>(b);
    }
  }
  void warmup(Context& ctx) override { initialize(ctx); }
  bool supportsBatchedPrepare() const override { return true; }
  void recordPrepareSource(VkCommandBuffer cb,Context& ctx,const ResidentFrameConfig& frame,gpu_reference::Stage& reference,
      Buffer* ordinary,Buffer* refinement,uint32_t refinementCount,const Stamp& stamp) override {
    prepareSourceImpl(cb,ctx,frame,reference,ordinary,refinement,refinementCount,stamp);
  }
  void prepareSource(Context& ctx,const ResidentFrameConfig& frame,gpu_reference::Stage& reference,
      Buffer* ordinary,Buffer* refinement,uint32_t refinementCount,const Stamp& stamp) override {
    prepareSourceImpl(VK_NULL_HANDLE,ctx,frame,reference,ordinary,refinement,refinementCount,stamp);
  }
  Buffer* eligibilityBuffer()const override{return phaseCoherent_?(calibration_?&calibration_->eligibilityBuffer():nullptr):powerEligibility_.get();}
  bool tryRecordProduce(VkCommandBuffer cb,const ResidentFramePipeline::CanonicalInput& input,
      const ResidentFramePipeline::ConsumeBatch& consume,Receipt& outReceipt,std::function<void()>& postFence) override {
    const auto& stamp=input.endpoint.stamp;const auto& c=config_.coherent;
    if(failed_ || (phaseCoherent_&&!calibration_) || !preparedSource_.valid() || &input.context!=context_ ||
       std::memcmp(&preparedSource_,&stamp,sizeof(stamp)))
      throw std::logic_error("Resident coherent source calibration endpoint differs");
    if(!phaseCoherent_){
      preparedSource_={};
      const uint32_t avail=input.endpoint.available;
      const uint32_t raw=(avail>=2?1u:0u)|(avail>=4?2u:0u)|(avail>=8?4u:0u);
      outReceipt={0,raw,7u,Reason::pilotQuality,0};
      postFence={};
      return true;
    }
    if(c.beamCount!=0u)return false;
    try {
      history_->record(cb,input.nativeCaf,stamp);
      std::array<ResidentCafHistory::Age,8> previewAges{};
      const uint32_t available=history_->previewCommit(previewAges);
      const uint32_t mask=(available>=2?1u:0u)|(available>=4?2u:0u)|(available>=8?4u:0u);
      const uint32_t expectedMask=(input.endpoint.available>=2?1u:0u)|(input.endpoint.available>=4?2u:0u)|(input.endpoint.available>=8?4u:0u);
      if(mask!=expectedMask){history_->abort();return false;}
      const auto exclusion=mask==7u?Reason::none:Reason::warmup;
      if(!mask){
        preparedSource_={};
        postFence=[this]{history_->commit();};
        outReceipt={0,0,7,exclusion};
        return true;
      }
      const auto source=apertureFrom(stamp,previewAges,available);
      ensureMaxima(source,true);
      if(maxima_->singleBank()){
        history_->abort();
        if(sharedScratch_){maxima_.reset();maximaMask_=0;}
        return false;
      }
      preparedSource_={};
      rankRequest_.frame=stamp;
      const uint64_t frameElements=uint64_t(source.rows)*source.columns*source.channels;
      const uint32_t cellWords=maxima_->cellWords();
      rankRequest_.shape.words=cellWords;
      uint64_t batch=0;
      std::array<integration::matched_cfar::DescriptorPlan,3> plans{};
      std::array<MatchedDescriptorVulkan::NativeWeights,3> weights{};
      std::array<MatchedDescriptorVulkan::Maximum,3> bankMaxima{
        MatchedDescriptorVulkan::Maximum{*maxima_->rawBankBuffer(0),native_->beamBuffer(),maxima_->stampBuffer(),0,cellWords,0,0,0,&maxima_->rawNoiseBuffer(),0},
        MatchedDescriptorVulkan::Maximum{*maxima_->rawBankBuffer(1),native_->beamBuffer(),maxima_->stampBuffer(),0,cellWords,0,0,0,&maxima_->rawNoiseBuffer(),1},
        MatchedDescriptorVulkan::Maximum{*maxima_->rawBankBuffer(2),native_->beamBuffer(),maxima_->stampBuffer(),0,cellWords,0,0,0,&maxima_->rawNoiseBuffer(),2}};
      for(uint32_t bank=0;bank<3;++bank)if(mask&(1u<<bank)){
        plans[bank]=geometry_.descriptorPlan(2u<<bank,uint32_t(config_.detector.guard),
          uint32_t(config_.detector.train),alphas_,source);
        weights[bank]=calibration_->lease(previewAges,2u<<bank,frameElements);
        if(!sourceGeometry_->beginBank(plans[bank],&weights[bank]))
          throw std::invalid_argument("Resident coherent source geometry refused");
      }
      auto matchedRetire=matched_->recordBatched(cb,mask,plans,rankRequest_,bankMaxima,history_->buffer(),
        history_->pendingIdentityBuffer(),batch,[&](VkCommandBuffer c2){
          maxima_->beginMask(c2,mask,stamp,eligibilityBuffer());
          native_->recordFusedMultiBankFast32(c2,mask,plans,*sourceGeometry_,*history_,*maxima_);
          maxima_->finishMask(c2,mask,true);
        },consume,weights,*sourceGeometry_);
      postFence=[this,matchedRetire=std::move(matchedRetire),mask]{
        history_->commit();
        matchedRetire();
        for(uint32_t bank=0;bank<3;++bank)if(mask&(1u<<bank)) native_->completeBank(bank);
        if(sharedScratch_){maxima_.reset();maximaMask_=0;}
      };
      outReceipt={mask,mask,7u^mask,exclusion,c.selectedCandidateLimit};
      return true;
    } catch(...) {if(sharedScratch_){maxima_.reset();maximaMask_=0;}failed_=true;throw;}
  }
  Receipt produce(const ResidentFramePipeline::CanonicalInput& input,
      const ResidentFramePipeline::ConsumeBatch& consume) override {
    const auto& stamp=input.endpoint.stamp;const auto& c=config_.coherent;
    if(failed_ || (phaseCoherent_&&!calibration_) || !preparedSource_.valid() || &input.context!=context_ ||
       std::memcmp(&preparedSource_,&stamp,sizeof(stamp)))
      throw std::logic_error("Resident coherent source calibration endpoint differs");
    preparedSource_={};
    if(!phaseCoherent_){
      const uint32_t avail=input.endpoint.available;
      const uint32_t raw=(avail>=2?1u:0u)|(avail>=4?2u:0u)|(avail>=8?4u:0u);
      return {0,raw,7u,Reason::pilotQuality,0};
    }
    try {
      submit("resident coherent source retention",[&](VkCommandBuffer cb){
        history_->record(cb,input.nativeCaf,stamp);
      });
      history_->commit();
      const uint32_t available=history_->available();
      const uint32_t mask=(available>=2?1u:0u)|(available>=4?2u:0u)|(available>=8?4u:0u);
      const auto exclusion=mask==7u?Reason::none:Reason::warmup;
      if(!mask)return {0,0,7,exclusion};
      rankRequest_.frame=stamp;
      const auto source=aperture(stamp);
      const uint64_t frameElements=uint64_t(source.rows)*source.columns*source.channels;
      const bool useCompact16=(c.beamCount==0u);
      ensureMaxima(source,useCompact16);
      const uint32_t cellWords=maxima_->cellWords();
      rankRequest_.shape.words=cellWords;
      uint64_t batch=0;
      if(!maxima_->singleBank() && c.beamCount==0u){
        std::array<integration::matched_cfar::DescriptorPlan,3> plans{};
        std::array<MatchedDescriptorVulkan::NativeWeights,3> weights{};
        std::array<MatchedDescriptorVulkan::Maximum,3> bankMaxima{
          MatchedDescriptorVulkan::Maximum{*maxima_->rawBankBuffer(0),native_->beamBuffer(),maxima_->stampBuffer(),0,cellWords,0,0,0,&maxima_->rawNoiseBuffer(),0},
          MatchedDescriptorVulkan::Maximum{*maxima_->rawBankBuffer(1),native_->beamBuffer(),maxima_->stampBuffer(),0,cellWords,0,0,0,&maxima_->rawNoiseBuffer(),1},
          MatchedDescriptorVulkan::Maximum{*maxima_->rawBankBuffer(2),native_->beamBuffer(),maxima_->stampBuffer(),0,cellWords,0,0,0,&maxima_->rawNoiseBuffer(),2}};
        for(uint32_t bank=0;bank<3;++bank)if(mask&(1u<<bank)){
          plans[bank]=geometry_.descriptorPlan(2u<<bank,uint32_t(config_.detector.guard),
            uint32_t(config_.detector.train),alphas_,source);
          weights[bank]=calibration_->lease(history_->ages(),2u<<bank,frameElements);
          if(!sourceGeometry_->beginBank(plans[bank],&weights[bank]))
            throw std::invalid_argument("Resident coherent source geometry refused");
        }
        matched_->runBatched(mask,plans,rankRequest_,bankMaxima,history_->buffer(),history_->identityBuffer(),
          batch,[&](VkCommandBuffer cb){
            maxima_->beginMask(cb,mask,stamp,eligibilityBuffer());
            native_->recordFusedMultiBankFast32(cb,mask,plans,*sourceGeometry_,*history_,*maxima_);
            maxima_->finishMask(cb,mask,true);
          },consume,[&]{
            for(uint32_t bank=0;bank<3;++bank)if(mask&(1u<<bank)) native_->completeBank(bank);
          },weights,*sourceGeometry_);
      }else{
        for(uint32_t bank=0;bank<3;++bank)if(mask&(1u<<bank)) {
          const auto plan=geometry_.descriptorPlan(2u<<bank,uint32_t(config_.detector.guard),
            uint32_t(config_.detector.train),alphas_,source);
          const auto weight=calibration_->lease(history_->ages(),2u<<bank,frameElements);
          if(!sourceGeometry_->beginBank(plan,&weight))throw std::invalid_argument("Resident coherent source geometry refused");
          submit("resident coherent native reduction",[&](VkCommandBuffer cb){
            maxima_->beginBank(cb,bank,mask,stamp,eligibilityBuffer());
            native_->recordBank(cb,plan,*sourceGeometry_,input.postprocess,input.fused,*history_,*maxima_);
            maxima_->finishBank(cb,bank,true);
          });
          native_->completeBank(bank);
          const MatchedDescriptorVulkan::Maximum maximum{maxima_->bankBuffer(bank),native_->beamBuffer(),
            maxima_->identityBuffer(),0,cellWords,0,0,0,&maxima_->noiseBuffer(),bank};
          matched_->run(plan,rankRequest_,maximum,history_->buffer(),history_->identityBuffer(),batch,consume,&weight,sourceGeometry_.get());
        }
      }
      if(sharedScratch_){maxima_.reset();maximaMask_=0;}
      return {mask,mask,7u^mask,exclusion,c.selectedCandidateLimit};
    } catch(...) {if(sharedScratch_){maxima_.reset();maximaMask_=0;}failed_=true;throw;}
  }
  void abort() noexcept override {failed_=true;if(history_)history_->abort();if(maxima_)maxima_->abort();if(sharedScratch_){maxima_.reset();maximaMask_=0;}}
  void reset() override {
    // Preserve compiled Vulkan shaders and immutable buffers across ordinary
    // input resets (startup warmup completion and capture gaps) so live CPIs
    // never recompile coherent pipelines; only tear down on prior failure.
    if (failed_) {
      matched_.reset();maxima_.reset();native_.reset();sourceGeometry_.reset();history_.reset();
      calibration_.reset();powerEligibility_.reset();rankRequest_={};alphas_.clear();maximaMask_=0;
    } else {
      if (history_) history_->reset();
      if (calibration_) calibration_->reset();
      if (maxima_) maxima_->abort();
      if (sharedScratch_) { maxima_.reset(); maximaMask_ = 0; }
    }
    preparedSource_={};geometry_.reset();failed_=false;
  }
};
std::unique_ptr<ResidentFramePipeline::CanonicalRoute> makeResidentCoherentRoute(const resident::Config& config,std::shared_ptr<SharedCoherentScratch> sharedScratch={}) {
  const auto& c=config.coherent;if(!c.enabled)return {};
  auto route=std::make_unique<ResidentFramePipeline::CanonicalRoute>();
  route->producer=std::make_unique<ResidentCoherentProducer>(config,std::move(sharedScratch));
  route->sourceEpoch=c.sourceEpoch;route->sourcePlan=c.sourcePlan;route->sourceLane=c.sourceLane;
  route->sourceSamplesPerCpi=c.sourceSamplesPerCpi;route->detectionCapacity=c.detectionCapacity;
  route->familyCapacity=c.familyCapacity;route->nominalPfa=c.nominalPfa;
  route->ordinaryPfaFraction=c.ordinaryPfaFraction;route->upstreamSpatialTrials=c.upstreamSpatialTrials;
  route->refineDopplerPhase=c.refineDopplerPhase;
  route->trackerPolicy.ridge=c.ridge;route->trackerPolicy.maximumNis=c.maximumNis;
  return route;
}
