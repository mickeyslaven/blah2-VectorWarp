#pragma once
// Included in the resident module namespace. A single issuer owns the raw
// upload, canonical wideband DSP and every lane ring on the worker's device.
#include "GpuSlidingEca.private.h"
class ResidentWidebandIngress {
 using Device=wideband_stage::VulkanWideband;
 using Stamp=integration::matched_cfar::FrameStamp;
 static std::string promoteSource(){return R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Ring { uvec2 samples[]; };
layout(binding=1) writeonly buffer Cpi { uvec4 outputIq[]; };
layout(push_constant) uniform P { uint count,window,capacity,head; } p;
uvec2 f64_bits_from_f32_bits(uint u){
 uint sign=u&0x80000000u,ex=(u>>23u)&0xffu,mx=u&0x007fffffu;
 if(ex==0u){
  if(mx==0u)return uvec2(0u,sign);
  int msb=findMSB(mx);
  uint exp64=uint(874+msb),norm=(mx<<uint(23-msb))&0x007fffffu;
  return uvec2(norm<<29u,sign|(exp64<<20u)|(norm>>3u));
 }
 if(ex==0xffu)return uvec2(mx<<29u,sign|0x7ff00000u|(mx>>3u));
 return uvec2(mx<<29u,sign|((ex+896u)<<20u)|(mx>>3u));
}
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.count)return;
 uint ch=i/p.window;
 uint laneSample=i-ch*p.window;
 uint at=p.head+laneSample;
 if(at>=p.capacity)at-=p.capacity;
 uvec2 bits=samples[ch*p.capacity+at];
 outputIq[i]=uvec4(f64_bits_from_f32_bits(bits.x),f64_bits_from_f32_bits(bits.y));
})glsl";}
 struct Lane {
  uint32_t decimation=0,window=0,capacity=0;
  uint64_t epoch=0,plan=0,oldest=0,end=0;
  // [oldest,end) in absolute decimated sample indices.
  std::unique_ptr<Buffer> ring;
  std::unique_ptr<Kernel> promote;
  std::unique_ptr<gpu_sliding_eca::Stage> slidingEca;
  Buffer* destination=nullptr;
 };
 std::shared_ptr<Context> context_;
 std::vector<Lane> lanes_;
 std::unique_ptr<Device> frontend_;
 gpu_reference::CommandOwner command_;
 uint64_t epoch_=0,first_=0,end_=0,blockCount_=0,uploadedBytes_=0;
 uint32_t completedLaneMask_=0;
 bool started_=false,poisoned_=false,inputStarted_=false;
 void begin(){
  check(vkResetCommandBuffer(command_.command,0),"wideband lane command reset");
  VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command_.command,&info),"wideband lane command begin");
  barrier(command_.command);
 }
 void submit(){
  barrier(command_.command);
  check(vkEndCommandBuffer(command_.command),"wideband lane command end");
  gpu_reference::submitAndWait(*context_,command_.command,"wideband lane handoff");
 }
public:
 struct Coverage {uint64_t firstSample,endSample;};
 ResidentWidebandIngress(std::shared_ptr<Context> context,wideband_gpu::Config config,
     const std::vector<resident::Config>& radar,std::shared_ptr<Buffer> sharedRaw={})
  :context_(std::move(context)),command_(*context_){
  if(radar.size()!=config.lanes.size())throw std::invalid_argument("Wideband radar lane count differs");
  lanes_.reserve(radar.size());
  std::vector<std::pair<Buffer*,uint32_t>> directRings;
  directRings.reserve(radar.size());
  for(size_t index=0;index<radar.size();++index){
   const auto& r=radar[index];const auto& source=config.lanes[index];
   if(!r.coherent.deviceSource||r.inputChannels!=config.channels||
      !source.decimation||!r.coherent.sourcePlan||r.coherent.sourceLane!=index||
      r.geometry.clutterSamples==0||r.coherent.captureSampleRateHz!=config.inputRateHz||
      r.sampleRate!=config.inputRateHz/source.decimation||r.reference.centreHz!=double(source.frequencyHz)||
      r.coherent.sourceSamplesPerCpi!=uint64_t(r.geometry.clutterSamples)*source.decimation)
    throw std::invalid_argument("Wideband acquisition plan differs from canonical radar lane");
   Lane lane;
   lane.decimation=source.decimation;lane.window=r.geometry.clutterSamples;
   lane.epoch=r.coherent.sourceEpoch;lane.plan=r.coherent.sourcePlan;
   const uint64_t block=(uint64_t(config.maxInputSamples)+lane.decimation-1)/lane.decimation;
   const bool useSlidingEca=r.slidingEca.enabled&&r.reference.mode==resident::ReferenceMode::capturedDedicated;
   uint64_t extraContext=0;
   if(useSlidingEca){
    const auto ecaGeom=clutter::SlidingEcaGeometry::resolve(r.slidingEca,uint32_t(r.sampleRate),lane.window);
    extraContext=uint64_t(ecaGeom.contextSamples)+64u;
   }
   const uint64_t cap=uint64_t(lane.window)+std::max<uint64_t>(block,useSlidingEca?uint64_t(lane.window):0u)+extraContext;
   const uint64_t elements=cap*config.channels;
   if(elements>UINT32_MAX||elements*8>context_->candidate.properties.limits.maxStorageBufferRange)
    throw std::invalid_argument("Wideband resident lane ring exceeds device limits");
   lane.capacity=uint32_t(cap);
   lane.ring=std::make_unique<Buffer>(*context_,elements*8,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   lane.ring->requireDeviceLocal("channelized lane ring");
   if(useSlidingEca){
    lane.slidingEca=std::make_unique<gpu_sliding_eca::Stage>(
     *context_,r.slidingEca,uint32_t(r.sampleRate),lane.window,
     r.reference.channels.front(),r.surveillanceChannels,*lane.ring);
   }
   directRings.emplace_back(lane.ring.get(),lane.capacity);
   lanes_.push_back(std::move(lane));
  }
  frontend_=std::make_unique<Device>(context_,std::move(config),true,std::move(directRings),std::move(sharedRaw));
  command_.allocate();
  frontend_->wake();
 }
 void prepareLaneOutput(size_t index,Buffer& dest){
  if(poisoned_)throw std::logic_error("Discard failed wideband device session");
  auto& lane=lanes_.at(index);
  const uint32_t count=config().channels*lane.window;
  dest.requireDeviceLocal("canonical lane CPI");
  if(dest.mapped||dest.bytes!=uint64_t(count)*16||(lane.destination&&lane.destination!=&dest))
   throw std::logic_error("Wideband device destination or geometry changed");
  if(lane.slidingEca){
   lane.slidingEca->preparePromote(dest,config().channels);
   lane.destination=&dest;
  }else if(!lane.promote){
   lane.promote=std::make_unique<Kernel>(*context_,promoteSource().c_str(),std::vector<Buffer*>{lane.ring.get(),&dest},16);
   lane.destination=&dest;
  }
 }
 bool liveInputStarted()const noexcept{return inputStarted_;}
 bool poisoned()const noexcept{return poisoned_;}
 const wideband_gpu::Config& config()const{return frontend_->config();}
 // Raw samples and FIR history stay in physical order. Route the gather
 // into prepared slots before either sliding ECA or direct promotion.
 void bindLaneInputOrder(size_t index,const std::vector<uint32_t>& physical){
  if(inputStarted_||poisoned_)
   throw std::invalid_argument("Cannot bind wideband channels after capture");
  frontend_->bindRingChannels(index,physical);
 }
 uint64_t rawUploadedBytes()const{return uploadedBytes_;}
 uint64_t rawBlockCount()const{return blockCount_;}
 uint64_t sourceLastEnd()const{return end_;}
 uint32_t completedLaneMask()const{return completedLaneMask_;}
 uint32_t decimationOffset(size_t lane,uint64_t first)const{
  const auto d=lanes_.at(lane).decimation;return uint32_t((d-first%d)%d);
 }
 static uint64_t outputIndex(uint64_t first,uint32_t d){return first/d+uint64_t(first%d!=0);}
 Coverage coverage(size_t index)const{
  const auto& lane=lanes_.at(index);
  if(!started_||poisoned_||lane.oldest==lane.end)return {};
  return {lane.oldest*lane.decimation,lane.end*lane.decimation};
 }
 void reset(){
  if(poisoned_)throw std::logic_error("Discard failed wideband device session");
  frontend_->reset();started_=false;epoch_=first_=end_=blockCount_=uploadedBytes_=0;completedLaneMask_=0;
  for(auto& lane:lanes_)lane.oldest=lane.end=0;
 }
 void pushRaw(const wideband_gpu::Backend::InputView& samples,uint64_t first,uint64_t epoch){
  pushRawImpl(samples,first,epoch,true);
 }
 // Startup-only synthetic warmup path. Leaves inputStarted_ false so pre-capture
 // automatic channel role binding remains valid after reset().
 void pushWarmupRaw(const wideband_gpu::Backend::InputView& samples,uint64_t first,uint64_t epoch){
  if(inputStarted_)throw std::logic_error("Cannot run wideband warmup after live capture");
  pushRawImpl(samples,first,epoch,false);
 }
private:
 void pushRawImpl(const wideband_gpu::Backend::InputView& samples,uint64_t first,uint64_t epoch,bool markLiveInput){
  if(poisoned_||!samples.samples||samples.samples>config().maxInputSamples||
     first>UINT64_MAX-samples.samples||epoch==UINT64_MAX||
     (lanes_.front().epoch!=UINT64_MAX&&epoch!=lanes_.front().epoch)||
     (started_&&(epoch!=epoch_||first!=end_)))
   throw std::invalid_argument("Wideband raw acquisition is discontinuous or outside the source plan");
  for(const auto& lane:lanes_)if(lane.epoch!=lanes_.front().epoch)
   throw std::invalid_argument("Wideband radar lane source epochs differ");
  const uint64_t rawBytes=uint64_t(samples.samples)*config().channels*8;
  if(rawBytes>UINT64_MAX-uploadedBytes_||blockCount_==UINT64_MAX)
   throw std::overflow_error("Wideband acquisition accounting overflow");
  try{
   const auto block=frontend_->processDevice(samples,first,epoch);
   uint32_t copiedLanes=0;
   for(uint32_t index=0;index<lanes_.size();++index){
    auto& lane=lanes_[index];const auto& produced=block.dispatch.lanes[index];
    const uint32_t n=produced.outputSamples;
    if(!n)continue;
    const uint64_t head=(first+produced.firstRemainder)/lane.decimation;
    // coverage() must represent the exclusive raw end exactly.
    if(head>UINT64_MAX/lane.decimation-n||(lane.end!=lane.oldest&&head!=lane.end))
     throw std::invalid_argument("Wideband device lane sample interval changed");
    const uint64_t next=head+n;
    lane.oldest=std::max(lane.end==lane.oldest?head:lane.oldest,next>lane.capacity?next-lane.capacity:0);
    lane.end=next;copiedLanes|=1u<<index;
   }
   if(!started_)first_=first;
   started_=true;
   if(markLiveInput)inputStarted_=true;
   epoch_=epoch;end_=first+samples.samples;
   completedLaneMask_=copiedLanes;
   ++blockCount_;uploadedBytes_+=rawBytes;
  }catch(...){poisoned_=true;throw;}
 }
 friend struct WidebandIngressQualification;
 void recordPromoteWindow(VkCommandBuffer cb,size_t index,Buffer& dest,const Stamp& stamp){
  auto& lane=lanes_.at(index);
  if(!covers(index,stamp))throw std::invalid_argument("Wideband device lane does not cover stamped CPI");
  const uint32_t count=config().channels*lane.window;
  dest.requireDeviceLocal("canonical lane CPI");
  if(dest.mapped||dest.bytes!=uint64_t(count)*16||(lane.destination&&lane.destination!=&dest))
   throw std::logic_error("Wideband device destination or geometry changed");
  try{
   const uint64_t cpiFirst=outputIndex(stamp.firstSample,lane.decimation);
   const uint64_t cpiEnd=cpiFirst+lane.window;
   const uint32_t head=uint32_t(cpiFirst%lane.capacity);
   if(lane.slidingEca){
    lane.destination=&dest;
    const uint32_t leftAvail=uint32_t(std::min<uint64_t>(cpiFirst-lane.oldest,lane.slidingEca->geometry().contextSamples));
    const uint32_t rightAvail=uint32_t(std::min<uint64_t>(lane.end-cpiEnd,lane.slidingEca->geometry().contextSamples));
    lane.slidingEca->record(cb,*lane.ring,dest,config().channels,lane.capacity,head,leftAvail,rightAvail);
   }else{
    if(!lane.promote){
     lane.promote=std::make_unique<Kernel>(*context_,promoteSource().c_str(),std::vector<Buffer*>{lane.ring.get(),&dest},16);
     lane.destination=&dest;
    }
    const std::array<uint32_t,4> p{{count,lane.window,lane.capacity,head}};
    lane.promote->appendWide(cb,p,count);
    computeBarrier(cb);
   }
  }catch(...){poisoned_=true;throw;}
 }
 void promoteWindow(size_t index,Buffer& dest,const Stamp& stamp){
  try{
   begin();
   recordPromoteWindow(command_.command,index,dest,stamp);
   submit();
  }catch(...){poisoned_=true;throw;}
 }
 bool covers(size_t index,const Stamp& stamp)const{
  const auto& lane=lanes_.at(index);
  return !poisoned_&&started_&&stamp.epoch==epoch_&&stamp.lane==index&&stamp.plan==lane.plan&&
    stamp.firstSample>=first_&&stamp.endSample<=end_&&
    outputIndex(stamp.firstSample,lane.decimation)>=lane.oldest&&outputIndex(stamp.endSample,lane.decimation)<=lane.end&&
    stamp.endSample>stamp.firstSample&&stamp.endSample-stamp.firstSample==uint64_t(lane.window)*lane.decimation;
 }
public:
 bool prepareLane(size_t index,ResidentFramePipeline& pipeline,const Stamp& stamp){
  if(&pipeline.context_!=context_.get()||!pipeline.deviceIngress_||!pipeline.canonical_||
     !pipeline.canonical_->accepts(stamp,pipeline.generation_+1))
   throw std::invalid_argument("Wideband device lane owner or frame generation differs");
  pipeline.requireCaptured(true);
  if(pipeline.retryCanonical_||pipeline.canonicalResetRequired_)
   throw std::logic_error("Resolve previous wideband CPI before acquisition");
  auto& dest=pipeline.work_->radarInput();
  if(!covers(index,stamp))throw std::invalid_argument("Wideband device lane does not cover stamped CPI");
  if(pipeline.sharedPool_){
   pipeline.deferredPromote_=[this,index,&pipeline,stamp](VkCommandBuffer cb){
    if(cb)recordPromoteWindow(cb,index,pipeline.work_->radarInput(),stamp);
    else promoteWindow(index,pipeline.work_->radarInput(),stamp);
   };
  }else{
   promoteWindow(index,dest,stamp);
  }
  try{
   if(!pipeline.prepareCapturedBound(nullptr,dest.bytes/16,{},&stamp)){pipeline.deferredPromote_={};pipeline.canonicalResetRequired_=true;return false;}
   pipeline.canonicalEndpoint_.stamp=stamp;return true;
  }catch(...){pipeline.deferredPromote_={};poisoned_=true;throw;}
 }
 bool prepareNonCanonicalLane(size_t index,ResidentFramePipeline& pipeline,const Stamp& stamp,ReferenceOutputs out){
  if(&pipeline.context_!=context_.get()||!pipeline.deviceIngress_||pipeline.canonical_)
   throw std::invalid_argument("Wideband non-canonical device lane owner differs");
  pipeline.requireCaptured(true);
  auto& dest=pipeline.work_->radarInput();
  if(!covers(index,stamp))throw std::invalid_argument("Wideband device lane does not cover stamped CPI");
  promoteWindow(index,dest,stamp);
  try{
   return pipeline.prepareCapturedBound(nullptr,dest.bytes/16,out,nullptr);
  }catch(...){poisoned_=true;throw;}
 }
};
