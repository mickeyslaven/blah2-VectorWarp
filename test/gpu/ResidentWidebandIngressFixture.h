#pragma once
// Source-only qualification. The readback below is confined to this oracle.
#include "process/ambiguity/GpuResidentBackend.h"
#include "../../core/GpuWidebandStage.private.h"
namespace blah2 {namespace {
#include "../../core/ResidentWidebandIngress.private.h"
struct WidebandIngressQualification {
 static void run(const std::shared_ptr<Context>& context,bool folded){
  wideband_gpu::Config front{120,2,7,{{100000000,4,0,{.125,.25,.375,.125,.125}},
    {100000030,4,folded?30.:30.25,{-.125,.25,.5,.25,.125}}}};
  std::vector<resident::Config> radar(2);
  constexpr uint32_t window=5;
  for(uint32_t i=0;i<2;++i){auto& r=radar[i];r.inputChannels=2;r.sampleRate=30;
   r.geometry.clutterSamples=window;r.reference.centreHz=double(front.lanes[i].frequencyHz);r.coherent.enabled=true;r.coherent.deviceSource=true;
   r.coherent.sourceEpoch=0;r.coherent.sourcePlan=30+i;r.coherent.sourceLane=i;
   r.coherent.sourceSamplesPerCpi=window*4;r.coherent.captureSampleRateHz=front.inputRateHz;
  }
  ResidentWidebandIngress stream(context,front,radar);
  bool invalidOrder=false;
  try{stream.bindLaneInputOrder(1,{1,1});}
  catch(const std::invalid_argument&){invalidOrder=true;}
  if(!invalidOrder)throw std::runtime_error("Wideband lane accepted a duplicate channel");
  stream.bindLaneInputOrder(1,{1,0});
  std::array<std::unique_ptr<Buffer>,2> destination;
  for(auto& d:destination)d=std::make_unique<Buffer>(*context,2*window*16,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  Buffer readback(*context,2*window*16,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  const auto signal=[](uint32_t ch,uint64_t t){
   return std::complex<float>(float(int((t*3+ch*13)%19)-9)/11,float(int((t*7+ch)%17)-8)/13);
  };
  const auto expect=[](bool ok,const char* msg){if(!ok)throw std::runtime_error(msg);};
  for(uint64_t start:{UINT64_C(168572077290),UINT64_C(211)}){
   stream.reset();uint64_t first=start,rawBytes=0,blocks=0;bool wrapped=false;
   for(uint32_t n:{1u,2u,7u,3u,7u,5u,6u,7u,7u}){
    std::array<std::vector<std::complex<float>>,2> raw;
    for(uint32_t ch=0;ch<2;++ch)for(uint32_t j=0;j<n;++j)raw[ch].push_back(signal(ch,first+j));
    wideband_gpu::Backend::InputView input{{raw[0].data(),raw[1].data()},n};
    stream.pushRaw(input,first,0);first+=n;rawBytes+=n*2*8;++blocks;
    expect(stream.rawUploadedBytes()==rawBytes&&stream.rawBlockCount()==blocks,"Wideband raw upload repeated");
    for(uint32_t i=0;i<2;++i){
     const auto coverage=stream.coverage(i);
     if(first-start<window*4)continue;
     auto& lane=stream.lanes_[i];
     integration::matched_cfar::FrameStamp stamp{0,blocks,first-window*4,first,blocks,30+i,i,1,0};
     stream.promoteWindow(i,*destination[i],stamp);
     stream.begin();VkBufferCopy copy{0,0,readback.bytes};
     vkCmdCopyBuffer(stream.command_.command,destination[i]->handle,readback.handle,1,&copy);
     gpu_resident::hostRead(stream.command_.command);stream.submit();readback.invalidate(0,readback.bytes);
     const auto* measured=static_cast<const std::complex<double>*>(readback.mapped);
     for(uint32_t ch=0;ch<2;++ch)for(uint32_t j=0;j<window;++j){
      const uint64_t t=stamp.firstSample+stream.decimationOffset(i,stamp.firstSample)+4*j;std::complex<double> expected{};
      const auto& def=front.lanes[i];
      for(uint32_t age=0;age<def.taps.size();++age)if(t>=start+age){
       expected+=def.taps[age]*std::complex<double>(signal(i==1?1-ch:ch,t-age))*
          channelizer::mixerTurn(t-age,def.centerOffsetHz,front.inputRateHz);
      }
      expect(std::abs(measured[ch*window+j]-expected)<2e-5,"Wideband device CPI differs from absolute-phase FIR oracle");
     }
     if(stream.outputIndex(stamp.firstSample,4)%lane.capacity+window>lane.capacity)wrapped=true;
     auto stale=stamp;stale.epoch++;
     expect(!stream.covers(i,stale),"Wideband source accepted stale epoch");
     stale=stamp;stale.plan++;
     expect(!stream.covers(i,stale),"Wideband source accepted foreign lane plan");
     stale=stamp;stale.firstSample+=4;stale.endSample+=4;
     expect(!stream.covers(i,stale),"Wideband source accepted unavailable future sample");
     if(coverage.firstSample>4){
      stale=stamp;stale.firstSample=coverage.firstSample-4;stale.endSample=stale.firstSample+window*4;
      expect(!stream.covers(i,stale),"Wideband source accepted expired ring sample");
     }
    }
   }
   expect(wrapped,"Wideband fixture did not exercise wrapped CPI window");
   bool lateBinding=false;
   try{stream.bindLaneInputOrder(1,{0,1});}
   catch(const std::invalid_argument&){lateBinding=true;}
   expect(lateBinding,"Wideband lane allowed a role change after capture");
   const auto oldBlocks=stream.rawBlockCount();bool rejected=false;
   std::complex<float> zero{};try{stream.pushRaw({{&zero,&zero},1},first+1,0);}
    catch(const std::invalid_argument&){rejected=true;}
   expect(rejected&&stream.rawBlockCount()==oldBlocks,"Discontinuous source accepted or counted");
  }
 }
};
}}
