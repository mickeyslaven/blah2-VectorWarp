#pragma once
#include "GpuAtscPilotShader.h"

// Each instance belongs to one lane and one reference stage. Its estimator
// survives adjacent CPIs and is cleared with that stage's stream epoch.
class AtscPilotStage {
 using Complex = std::complex<double>;
 static constexpr uint32_t tileSize = 2048u;
 Context& context_;
 uint32_t samples_,block_,qualityBlock_,tiles_,refineBlocks_,refineTiles_;
 std::unique_ptr<Buffer> state_,config_,partial_;
 std::shared_ptr<Buffer> resultOwned_;
 Buffer* result_=nullptr;
 std::unique_ptr<Kernel> kernel_;
 static uint32_t divideUp(uint32_t value,uint32_t divisor){return value/divisor+uint32_t(value%divisor!=0);}
public:
 AtscPilotStage(Context& context,Buffer& raw,Buffer& metadata,uint32_t n,uint32_t rate,
     std::shared_ptr<Buffer> sharedResult={},Buffer* externalResult=nullptr)
   :context_(context),samples_(n) {
  const ::blah2::conditioning::AtscPilotProjector::Config policy{rate};
  constexpr double pilot=-4.5e6*684.0/286.0/4.0,pi=3.14159265358979323846;
  const auto limit=context.candidate.properties.limits.maxStorageBufferRange;
  if(!n||rate<=-2*pilot||raw.bytes<uint64_t(n)*16||metadata.bytes<31u*4||
     uint64_t(n)*16>limit||&raw.context!=&context||&metadata.context!=&context)
   throw std::invalid_argument("ATSC resident source geometry invalid");
  block_=std::max(256u,uint32_t(std::llround(policy.cfoBlockSeconds*rate)));
  qualityBlock_=std::max(1u,rate/4000u);tiles_=divideUp(n,tileSize);
  refineBlocks_=divideUp(n,block_);
  const uint64_t count=uint64_t(refineBlocks_)*divideUp(block_,tileSize);
  const uint64_t work=std::max({uint64_t(16),count+refineBlocks_,uint64_t(2)*tiles_});
  if(work>limit/32 || count>UINT32_MAX)throw std::invalid_argument("ATSC resident partial allocation exceeds device bound");
  refineTiles_=uint32_t(count);
  std::array<Complex,24> constants{};
  const Complex step=std::polar(1.0,-2*pi*pilot/rate);
  Complex oscillator{1,0};
  for(uint32_t block=0;block<16;++block){
   constants[block]=oscillator;
   for(uint32_t j=0;j<qualityBlock_;++j)oscillator*=step;
  }
  const double holdFloorDb=std::min(policy.minimumHeldoutSuppressionDb,
    std::max(1.0,policy.minimumHeldoutSuppressionDb-policy.holdHeldoutSuppressionMarginDb));
  constants[16]=step;constants[17]={double(rate),pilot};
  constants[18]={std::max(2.0,std::ceil(policy.minimumDurationSeconds*rate)),policy.maximumAbsoluteCfoHz};
  constants[19]={policy.minimumHeldoutSuppressionDb,policy.maximumRemovedPowerFraction};
  constants[20]={.45/policy.cfoBlockSeconds,double(policy.unlockFailures)};
  constants[21]={policy.maximumCfoStepHz,double(policy.qualificationCpis)};
  constants[22]={holdFloorDb,double(policy.maxHoldGraceCpis)};
  constants[23]={double(policy.maxFailedCpisBeforeUnlock),0.0};
  const auto local=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  config_=std::make_unique<Buffer>(context,sizeof(constants),local);
  state_=std::make_unique<Buffer>(context,32*4,local);
  partial_=std::make_unique<Buffer>(context,work*32,local);
  if(externalResult&&externalResult->bytes>=uint64_t(n)*16&&&externalResult->context==&context){
   result_=externalResult;
  }else if(sharedResult&&sharedResult->bytes>=uint64_t(n)*16&&&sharedResult->context==&context){
   resultOwned_=std::move(sharedResult);result_=resultOwned_.get();
  }else{
   resultOwned_=std::make_shared<Buffer>(context,uint64_t(n)*16,local);result_=resultOwned_.get();
  }
  const std::vector<Buffer*> bindings{state_.get(),&raw,result_,partial_.get(),config_.get(),&metadata};
  for(const auto* binding:bindings)binding->requireDeviceLocal("ATSC pilot conditioning");
  kernel_=std::make_unique<Kernel>(context,atscPilotShader.c_str(),bindings);
  CommandOwner command(context);command.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command.command,&begin),"ATSC immutable initialization");
  vkCmdUpdateBuffer(command.command,config_->handle,0,sizeof(constants),constants.data());
  vkCmdFillBuffer(command.command,state_->handle,0,state_->bytes,0);barrier(command.command);
  check(vkEndCommandBuffer(command.command),"ATSC immutable initialization");
  submitAndWait(context,command.command,"ATSC immutable initialization");
 }
 Buffer& resultBuffer(){return *result_;}
 Buffer& stateBuffer(){return *state_;}
 void append(VkCommandBuffer cb){
  const std::array<uint32_t,8> counts{16u,1u,refineTiles_*128u,refineBlocks_,128u,tiles_*128u,128u,tiles_*128u};
  for(uint32_t mode=0;mode<counts.size();++mode){
   kernel_->append(cb,{counts[mode],mode,samples_,block_,int32_t(qualityBlock_)});barrier(cb);
  }
 }
 void reset(){
  CommandOwner command(context_);command.allocate();
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  check(vkBeginCommandBuffer(command.command,&begin),"ATSC epoch reset");
  vkCmdFillBuffer(command.command,state_->handle,0,state_->bytes,0);barrier(command.command);
  check(vkEndCommandBuffer(command.command),"ATSC epoch reset");
  submitAndWait(context_,command.command,"ATSC epoch reset");
 }
};
