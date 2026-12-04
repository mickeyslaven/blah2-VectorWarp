#pragma once
#include "process/conditioning/AtscPilotReceipt.h"
#include "process/conditioning/AtscPilotProjector.h"

namespace atsc_pilot_fixture {
inline void run(blah2::Context& ctx){
 using namespace blah2;
 using Complex=std::complex<double>;
 constexpr uint32_t rate=6144000,n=61513;
 constexpr double tau=6.283185307179586476925286766559;
 const auto mappedLocal=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
 Buffer raw(ctx,uint64_t(n)*16,mappedLocal);
 Buffer meta(ctx,512,mappedLocal);
 std::memset(meta.mapped,0,meta.bytes);meta.flush(0,meta.bytes);
 gpu_reference::AtscPilotStage device(ctx,raw,meta,n,rate);
 conditioning::AtscPilotProjector cpu({rate});
 std::vector<std::complex<float>> input(n);
 std::vector<Complex> projected;
 const std::array<uint32_t,15> scenario{0,0,0,3,0,1,1,1,0,0,0,2,2,2,0};
 bool seenApplied=false,seenRejected=false,seenUnlock=false;
 double maxOutput=0,maxCfo=0;
 for(uint32_t frame=0;frame<scenario.size();++frame){
  if(frame==11u){device.reset();cpu.reset();}
  const auto type=scenario[frame];const double offset=type==3?487.0:423.375;
  const Complex pilotStep=std::polar(1.0,tau*(-4.5e6*684.0/286.0/4.0+offset)/rate);
  const Complex backgroundStep=std::polar(1.0,tau*303000.0/rate);
  Complex pilot{1,0},background{0,1};
  for(uint32_t i=0;i<n;++i){
   auto z=type==2?Complex{}:0.2*pilot+(type==1?0.0:0.95)*background;
   input[i]=std::complex<float>(z);static_cast<Complex*>(raw.mapped)[i]=Complex(input[i]);
   pilot*=pilotStep;background*=backgroundStep;
  }
  raw.flush(0,raw.bytes);
  conditioning::AtscPilotQuality quality(rate);
  const uint64_t first=168572077292ULL+uint64_t(frame)*n*4;
  quality.observe(n,[&](size_t i){return input[i];},first,4,128.5);
  const auto& q=quality.metrics();
  auto expected=cpu.process(input.data(),n,projected,q.cfoHz,q.available&&q.pilotCandidate);
  gpu_reference::CommandOwner cmd(ctx);cmd.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(cmd.command,&begin),"ATSC oracle start");barrier(cmd.command);
  device.append(cmd.command);
  VkBufferCopy copy{0,0,raw.bytes},state{0,256,device.stateBuffer().bytes};
  vkCmdCopyBuffer(cmd.command,device.resultBuffer().handle,raw.handle,1,&copy);
  vkCmdCopyBuffer(cmd.command,device.stateBuffer().handle,meta.handle,1,&state);barrier(cmd.command);
  check(vkEndCommandBuffer(cmd.command),"ATSC oracle record");
  gpu_reference::submitAndWait(ctx,cmd.command,"ATSC oracle wait");
  raw.invalidate(0,raw.bytes);meta.invalidate(0,meta.bytes);
  const auto* words=static_cast<const uint32_t*>(meta.mapped);
  const auto* status=words+64;
  const auto read=[&](uint32_t i){double value;std::memcpy(&value,status+i,8);return value;};
  if(status[4]!=uint32_t(q.pilotCandidate)||status[6]!=uint32_t(expected.applied)||
     status[1]!=uint32_t(expected.cfoLocked)||status[2]!=expected.qualifiedCpis||
     status[3]!=expected.failedCpis||words[30]!=1u+uint32_t(expected.applied))
   throw std::runtime_error("ATSC lock, qualification or conditioning identity differs on CPI "+std::to_string(frame));
  conditioning::AtscPilotReceipt::Words receiptWords{};std::copy_n(status,receiptWords.size(),receiptWords.begin());
  auto diagnostic=conditioning::AtscPilotReceipt::decode(receiptWords,n,rate);
  diagnostic.stampQuality(first,4,128.5);
  if(diagnostic.quality.firstInputSample!=q.firstInputSample||diagnostic.quality.endInputSample!=q.endInputSample||
     diagnostic.quality.groupDelayInputSamples!=q.groupDelayInputSamples||diagnostic.quality.inputSamplesPerOutput!=q.inputSamplesPerOutput)
   throw std::runtime_error("ATSC closed acquisition interval differs from CPU");
  if(diagnostic.projection.reason!=expected.reason||diagnostic.quality.available!=q.available||
     std::abs(diagnostic.quality.pilotToResidualDb-q.pilotToResidualDb)>std::max(1e-6,1e-14*std::pow(10.0,q.pilotToResidualDb/10.0))||
     std::abs(diagnostic.projection.heldoutSuppressionDb-expected.heldoutSuppressionDb)>1e-4||
     std::abs(diagnostic.projection.removedPowerFraction-expected.removedPowerFraction)>1e-8)
   throw std::runtime_error("ATSC final scalar diagnostic differs on CPI "+std::to_string(frame)+
    " reason="+diagnostic.projection.reason+"/"+expected.reason+
    " avail="+std::to_string(diagnostic.quality.available)+"/"+std::to_string(q.available)+
    " p2r="+std::to_string(diagnostic.quality.pilotToResidualDb)+"/"+std::to_string(q.pilotToResidualDb)+
    " dp2r="+std::to_string(diagnostic.quality.pilotToResidualDb-q.pilotToResidualDb)+
    " hs="+std::to_string(diagnostic.projection.heldoutSuppressionDb)+"/"+std::to_string(expected.heldoutSuppressionDb)+
    " dhs="+std::to_string(diagnostic.projection.heldoutSuppressionDb-expected.heldoutSuppressionDb)+
    " rpf="+std::to_string(diagnostic.projection.removedPowerFraction)+"/"+std::to_string(expected.removedPowerFraction)+
    " drpf="+std::to_string(diagnostic.projection.removedPowerFraction-expected.removedPowerFraction));
  maxCfo=std::max(maxCfo,std::max(std::abs(read(8)-q.cfoHz),std::abs(read(12)-expected.cfoHz)));
  if(std::abs(read(14)-q.coherence)>1e-12||maxCfo>2e-6)
   throw std::runtime_error("ATSC quality or retained CFO differs from CPU frame="+std::to_string(frame)+
    " coh="+std::to_string(read(14))+"/"+std::to_string(q.coherence)+" dcoh="+std::to_string(read(14)-q.coherence)+
    " cfo8="+std::to_string(read(8))+"/"+std::to_string(q.cfoHz)+" cfo12="+std::to_string(read(12))+"/"+std::to_string(expected.cfoHz));
  auto* actual=static_cast<const Complex*>(raw.mapped);
  for(uint32_t i=0;i<n;++i){
   const Complex oracle=expected.applied?projected[i]:Complex(input[i]);
   if(!std::isfinite(actual[i].real())||!std::isfinite(actual[i].imag()))throw std::runtime_error("ATSC projection non-finite");
   maxOutput=std::max(maxOutput,std::abs(actual[i]-oracle));
   if(!expected.applied&&actual[i]!=oracle)throw std::runtime_error("ATSC raw bypass changed input");
  }
  seenApplied|=expected.applied;seenRejected|=expected.reason=="removed_power_unqualified";
  seenUnlock|=frame>=3&&expected.failedCpis==0&&!expected.cfoLocked;
 }
 if(!seenApplied||!seenRejected||!seenUnlock||maxOutput>1e-7)throw std::runtime_error("ATSC conditioning fixture coverage or sample tolerance failed");
 std::cout<<"ATSC conditioning frames="<<scenario.size()<<" samples="<<n<<" max_cfo_error_hz="<<maxCfo<<" max_complex_error="<<maxOutput<<'\n';
}
}
