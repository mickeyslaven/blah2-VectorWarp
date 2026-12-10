#pragma once
// Software Vulkan fixture. Ordinary input is the actual pre-final postprocess
// layout. The hand-calculated expected records use Centroid's open rectangle,
// canonical (depth,CUT) iteration order and the original support coordinates.
void candidateMergeParity(Context& context){
 using namespace gpu_candidate_merge;
 constexpr uint32_t rows=5,columns=31,cells=rows*columns,capacity=8,missing=UINT32_MAX;
 const auto layout=gpu_postprocess::layout(rows,columns,8);
 const auto key=[](int delay,int row){return uint32_t(row*int(columns)+delay+8);};
 constexpr auto local=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
 Buffer ordinary(context,layout.bytes,local),metadata(context,256*4,local),
  descriptors(context,capacity*128,local),phases(context,16*160,local),stamp(context,64,local),
  batch(context,16,local),download(context,32768,host,preferred);
 std::vector<uint32_t> post(256),power(layout.bytes/4),families(capacity*32),values(16*40);
 post[32]=rows;post[33]=columns;post[34]=cells;post[39]=layout.flags;post[42]=layout.candidates;
 post[44]=110;post[45]=124;post[74]=8;post[78]=1;post[79]=8;post[86]=layout.direction;
 for(uint32_t r=0;r<rows;++r)real(post.data(),110+2*r,2*(int(r)-2));
 for(uint32_t c=0;c<columns;++c)post[124+c]=uint32_t(int(c)-8);
 real(post.data(),68,2);real(post.data(),70,1.5);real(post.data(),96,7);
 const auto ordinaryRecord=[&](uint32_t k,uint32_t flags,double d,double f,double snr){
  power[layout.flags+k]=flags;
  auto* record=power.data()+layout.candidates+6*k;real(record,0,d);real(record,2,f);real(record,4,snr);
 };
 const uint32_t stationary=130u<<17u;
 // Current suppresses baseline by preference. Baseline still vetoes coherent
 // C at +0.5 delay. The original current CUT is one column right of its key.
 ordinaryRecord(key(-3,2),128u|4u|(3u<<8u)|stationary|(6u<<26u),-2.8,0,8);
 ordinaryRecord(key(-1,2),8u|(2u<<8u)|stationary|(5u<<26u),-1.2,0,50);
 power[layout.direction+key(-3,2)]=0x80000002u; // CPU publication uses the originating coarse beam.
 uint32_t phaseCount=0;
 const auto family=[&](uint32_t id,uint32_t bank,uint32_t cell,uint32_t n){
  auto* v=families.data()+32*id;v[0]=2u<<bank;v[1]=n;v[9]=phaseCount;v[24]=cell;
  v[25]=id==1?UINT32_MAX:100u*id;v[26]=4;v[27]=bank;
  v[28]=canonical_gpu_detections::lineage(5+bank,v[0],1,-2);v[29]=bank+1;
 };
 const auto phase=[&](double delay,double doppler,double snr,double ratio,bool keep=true){
  auto* v=values.data()+40*phaseCount++;v[29]=1;v[30]=1;v[38]=uint32_t(keep);
  real(v,26,ratio);real(v,32,delay);real(v,34,doppler);real(v,36,snr);
 };
 family(0,0,key(0,2),1);phase(.5,0,90,8); // veto from suppressed ordinary neighbour
 family(1,0,key(3,2),4);phase(4.3,1,15,4);phase(3.5,1,10,9);phase(3.4,1,30,9);phase(3,1,60,15,false);
 family(2,2,key(4,2),1);phase(4.1,.8,10,8); // same key/SNR as 1: lower bank wins
 family(3,1,key(5,2),1);phase(4.7,.7,9,8); // two stronger neighbours: first key wins
 family(4,1,key(6,2),1);phase(5.6,1,11,8);
 family(5,0,key(2,2),1);phase(1.5,.5,10,8); // strict boundary with 3.5
 family(6,1,key(11,4),1);phase(11,4,7,8); // survivor in a second compact tile
 family(7,1,key(0,0),1);phase(std::nextafter(-.5,0.),-3.,3,4); // nearest Doppler tie picks row 0
 integration::matched_cfar::FrameStamp frame{};frame.epoch=51;frame.sequence=18;frame.firstSample=2048;
 frame.endSample=3072;frame.sourceGeneration=90;frame.plan=17;frame.lane=2;frame.version=1;
 const std::array<uint64_t,8> support{18,17,16,15,14,13,12,11};
 enum Scenario { positive,overflow,staleStamp,wrongOrdinal,shortBatch,failedBatch,duplicate,overlappingPhases,gappedPhases,unclaimedTail,empty,noAccepted };
 const auto run=[&](Scenario test){
  const uint32_t cap=test==overflow?3:capacity;
  Stage stage(context,gpu_postprocess::OrdinaryWinners{metadata,ordinary,layout},cap,capacity);
  auto seal=frame;seal.batch=test==wrongOrdinal?2:1;if(test==staleStamp)--seal.sourceGeneration;
  auto submitted=families;
  if(test==duplicate)submitted[32+24]=submitted[24];
  if(test==overlappingPhases)--submitted[3*32+9];
  if(test==gappedPhases)for(uint32_t i=3;i<capacity;++i)++submitted[32*i+9];
  const uint32_t actual=test==empty?0u:test==shortBatch?6u:capacity;
  std::array<uint32_t,4> population{actual,uint32_t(test==failedBatch),actual?phaseCount-(capacity-actual):0u,0};
  if(test==gappedPhases||test==unclaimedTail)++population[2];
  auto outputPhases=values;
  if(test==noAccepted)for(uint32_t i=0;i<phaseCount;++i){auto*v=outputPhases.data()+40*i;v[29]=i%2u;v[30]=v[38]=0u;}
  VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool=context.pool;alloc.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;alloc.commandBufferCount=1;
  VkCommandBuffer cb{};check(vkAllocateCommandBuffers(context.device,&alloc,&cb),"merge fixture command");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(cb,&begin),"merge fixture begin");
  vkCmdUpdateBuffer(cb,metadata.handle,0,post.size()*4,post.data());
  vkCmdUpdateBuffer(cb,ordinary.handle,0,power.size()*4,power.data());
  vkCmdUpdateBuffer(cb,descriptors.handle,0,submitted.size()*4,submitted.data());
  vkCmdUpdateBuffer(cb,phases.handle,0,outputPhases.size()*4,outputPhases.data());
  vkCmdUpdateBuffer(cb,stamp.handle,0,sizeof(seal),&seal);
  vkCmdUpdateBuffer(cb,batch.handle,0,sizeof(population),population.data());
  stage.begin(cb,frame,37,66,support,8);
  stage.appendBatch(cb,descriptors,phases,stamp,batch,capacity,16);
  stage.finish(cb);
  const uint64_t outBytes=stage.outputBuffer().bytes;
  VkBufferCopy copy{0,0,outBytes};vkCmdCopyBuffer(cb,stage.outputBuffer().handle,download.handle,1,&copy);
  copy={uint64_t(stage.familyDecisionWord(0))*4,outBytes,uint64_t(capacity)*familyWords*4};
  vkCmdCopyBuffer(cb,stage.decisionBuffer().handle,download.handle,1,&copy);
  const auto accountAt=outBytes+uint64_t(capacity)*familyWords*4;
  copy={Stage::accountingByteOffset,accountAt,Stage::accountingBytes};
  vkCmdCopyBuffer(cb,stage.accountingBuffer().handle,download.handle,1,&copy);
  VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};read.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;read.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&read,0,nullptr,0,nullptr);
  check(vkEndCommandBuffer(cb),"merge fixture end");VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount=1;submit.pCommandBuffers=&cb;check(vkQueueSubmit(context.queue,1,&submit,context.fence),"merge fixture submit");
  check(vkWaitForFences(context.device,1,&context.fence,VK_TRUE,UINT64_C(10000000000)),"merge fixture fence");
  check(vkResetFences(context.device,1,&context.fence),"merge fixture reset");
  vkFreeCommandBuffers(context.device,context.pool,1,&cb);download.invalidate(0,download.bytes);
  const auto* o=words(download);
  const uint32_t error=test==overflow?405u:test==staleStamp||test==wrongOrdinal?407u:test==failedBatch?408u:test==duplicate?402u:
   test==overlappingPhases||test==gappedPhases||test==unclaimedTail?410u:0u;
  require(o[1]==error,"merge error classification");if(error){require(!o[2],"merge exposed partial result");return;}
  require(o[0]==1&&o[3]==cap&&o[4]==51&&o[6]==18&&o[8]==37&&o[10]==66&&o[12]==8,"merge header identity");
  require(o[2]==(test==empty||test==noAccepted?1u:test==shortBatch?4u:6u),"merge final count");
  std::array<uint32_t,accountingWords> expectedCounts{};
  const std::array<uint32_t,capacity> fates{7,10,8,9,10,10,10,10};
  for(uint32_t i=0;i<actual;++i){
   const auto* f=submitted.data()+32*i;auto* bank=expectedCounts.data()+16*f[27];
   ++bank[0];bank[1]+=f[1];bool acceptedFamily=false;
   for(uint32_t j=0;j<f[1];++j){
    const auto* ph=outputPhases.data()+40*(f[9]+j);
    bank[2]+=ph[29];bank[3]+=ph[30];bank[4]+=ph[38];
    bank[11]+=1-ph[29];bank[12]+=ph[30]-ph[38];acceptedFamily|=ph[38]!=0u;
   }
   ++bank[acceptedFamily?5:6];if(acceptedFamily)++bank[fates[i]];
  }
  expectedCounts[48]=1;
  require(std::equal(expectedCounts.begin(),expectedCounts.end(),o+accountAt/4),"merge exact per-bank accounting");
  if(test==empty||test==noAccepted)return;
  const uint32_t offset=test==shortBatch?0u:1u;
  const auto* current=o+32+32*offset;double d=0;std::memcpy(&d,current,8);
  require(d==-2.8&&current[6]==key(-2,2)&&current[7]==3&&current[8]==256,"merge original current CPI and beam");
  for(uint32_t j=9;j<32;++j)require(current[j]==0,"merge fabricated reinforcement or reserved data");
  const auto* fitted=current+64;std::memcpy(&d,fitted,8);
  require(d==3.5&&fitted[6]==key(3,2)&&fitted[7]==1&&fitted[8]==families[32+28],"merge phase, original CUT or lineage");
  const auto* decisions=o+outBytes/4;
  const auto decision=[&](uint32_t f,uint32_t field){return decisions[familyWords*f+field];};
  require(decision(0,12)==powerOverlap&&decision(1,12)==published&&decision(2,12)==keyCompetition&&
   decision(3,12)==centroidCompetition&&decision(3,13)==key(4,2)&&decision(4,12)==published&&
   decision(5,12)==published,"merge selected family fates");
  require(decision(1,9)==key(4,2)&&decision(1,10)==0&&decision(1,11)==5&&decision(1,13)==missing,
   "merge lower phase tie, carried hypothesis, interpolated grid key");
  if(test==positive)require(decision(7,9)==key(0,0)&&o[32+6]==key(0,0)&&o[32+5*32+6]==key(11,4),
   "merge near half rounding, Doppler midpoint, stable multi-tile order");
 };
 for(auto test:{positive,overflow,staleStamp,wrongOrdinal,shortBatch,failedBatch,duplicate,overlappingPhases,gappedPhases,unclaimedTail,empty,noAccepted})run(test);
 {
  const uint32_t tiles=(cells+127u)/128u;
  auto dirtyWork=std::make_shared<Buffer>(context,(5ull*cells+tiles)*4,local);
  Stage stage(context,gpu_postprocess::OrdinaryWinners{metadata,ordinary,layout},capacity,0u,dirtyWork);
  VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool=context.pool;alloc.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;alloc.commandBufferCount=1;
  VkCommandBuffer cb{};check(vkAllocateCommandBuffers(context.device,&alloc,&cb),"merge dirty-work command");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(cb,&begin),"merge dirty-work begin");
  vkCmdUpdateBuffer(cb,metadata.handle,0,post.size()*4,post.data());
  vkCmdUpdateBuffer(cb,ordinary.handle,0,power.size()*4,power.data());
  vkCmdFillBuffer(cb,dirtyWork->handle,0,dirtyWork->bytes,0xDEADBEEFu);
  stage.begin(cb,frame,37,66,support,8);
  stage.finish(cb);
  const uint64_t outBytes=stage.outputBuffer().bytes;
  VkBufferCopy copy{0,0,outBytes};vkCmdCopyBuffer(cb,stage.outputBuffer().handle,download.handle,1,&copy);
  copy={Stage::accountingByteOffset,outBytes,Stage::accountingBytes};
  vkCmdCopyBuffer(cb,stage.accountingBuffer().handle,download.handle,1,&copy);
  VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};read.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;read.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&read,0,nullptr,0,nullptr);
  check(vkEndCommandBuffer(cb),"merge dirty-work end");VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount=1;submit.pCommandBuffers=&cb;check(vkQueueSubmit(context.queue,1,&submit,context.fence),"merge dirty-work submit");
  check(vkWaitForFences(context.device,1,&context.fence,VK_TRUE,UINT64_C(10000000000)),"merge dirty-work fence");
  check(vkResetFences(context.device,1,&context.fence),"merge dirty-work reset");
  vkFreeCommandBuffers(context.device,context.pool,1,&cb);download.invalidate(0,download.bytes);
  const auto* o=words(download);
  require(o[1]==0&&o[2]==1&&o[32+6]==key(-2,2)&&o[32+8]==256,"merge zero-family dirty work buffer must not fabricate detections");
  require(o[outBytes/4+48]==1,"merge zero-family dirty work ordinary count");
 }
 std::cout<<"PASS merge: power overlap before centroid, exact keys, stable compaction, reject stale/partial/overlapping or gapped phase records\n";
}
