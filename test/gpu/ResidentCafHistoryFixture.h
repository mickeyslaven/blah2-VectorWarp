#pragma once
// Bit-exact software-device transaction witness, including a rejected candidate
// that writes its provisional slot while all eight committed slots remain live.
void residentCafHistoryParity(Context& context){
 using Stamp=integration::matched_cfar::FrameStamp;
 for(uint32_t rows:{17u,18u}){
  constexpr uint32_t cols=19,channels=2;
  const uint32_t n=rows*cols*channels;
  ResidentCafHistory history(context,rows,cols,channels);
  Buffer native(context,8ull*n,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  Buffer returned(context,history.buffer().bytes+sizeof(Stamp),host,preferred);
  VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool=context.pool;alloc.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;alloc.commandBufferCount=1;
  const auto submit=[&](auto action){
   VkCommandBuffer cb{};check(vkAllocateCommandBuffers(context.device,&alloc,&cb),"history fixture command");
   VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(cb,&b),"history fixture begin");
   action(cb);barrier(cb);check(vkEndCommandBuffer(cb),"history fixture end");
   VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};sub.commandBufferCount=1;sub.pCommandBuffers=&cb;
   check(vkQueueSubmit(context.queue,1,&sub,context.fence),"history fixture submit");
   check(vkWaitForFences(context.device,1,&context.fence,VK_TRUE,UINT64_C(10000000000)),"history fixture fence");
   check(vkResetFences(context.device,1,&context.fence),"history fixture reset");vkFreeCommandBuffers(context.device,context.pool,1,&cb);
  };
  const auto write=[&](uint32_t seq,bool commit,uint64_t plan=13){
   Stamp stamp{};stamp.epoch=19;stamp.sequence=seq;stamp.sourceGeneration=seq;stamp.plan=plan;
   stamp.firstSample=seq*32;stamp.endSample=stamp.firstSample+64;stamp.lane=1;
   std::vector<uint32_t> bits(2*n);
   for(uint32_t i=0;i<n;++i){bits[2*i]=seq*100000+i;bits[2*i+1]=~bits[2*i];}
   submit([&](VkCommandBuffer cb){
    vkCmdUpdateBuffer(cb,native.handle,0,bits.size()*4,bits.data());history.record(cb,native,stamp);
   });
   if(commit)history.commit();else history.abort();
  };
  const auto verify=[&](uint32_t seq,uint32_t expected){
   require(history.available()==expected,"CAF history depth");
   submit([&](VkCommandBuffer cb){
    VkBufferCopy data{0,0,history.buffer().bytes},id{0,history.buffer().bytes,sizeof(Stamp)};
    vkCmdCopyBuffer(cb,history.buffer().handle,returned.handle,1,&data);
    vkCmdCopyBuffer(cb,history.identityBuffer().handle,returned.handle,1,&id);
   });
   returned.invalidate(0,returned.bytes);const auto* raw=words(returned);
   const auto& ages=history.ages();require(!std::memcmp(raw+history.buffer().bytes/4,&ages[0].stamp,sizeof(Stamp)),"CAF history device identity");
   for(uint32_t a=0;a<expected;++a){
    const auto& age=ages[a];require(age.stamp.sequence==seq-a&&age.rowStride==cols*channels&&age.channelStride==cols,"CAF history support order");
    for(uint32_t r=0;r<rows;++r)for(uint32_t c=0;c<cols;++c)for(uint32_t ch=0;ch<channels;++ch){
     uint32_t src=(ch*cols+c)*rows+(r+rows/2+1)%rows;
     uint32_t bit=(seq-a)*100000+src;
     uint64_t to=2*(age.base+r*age.rowStride+ch*age.channelStride+c);
     require(raw[to]==bit&&raw[to+1]==~bit,"CAF history rotated transpose or slot corruption");
    }
   }
  };
  for(uint32_t s=1;s<=12;++s)write(s,true);
  verify(12,8);write(13,false);verify(12,8);write(13,true);verify(13,8);
  bool stale=false;try{auto frame=history.ages()[0].stamp;history.record(VK_NULL_HANDLE,native,frame);}catch(const std::invalid_argument&){stale=true;}
  require(stale,"CAF history accepted stale endpoint");
  write(14,true,14);verify(14,1); // A new plan cannot use prior-plan support.
  history.reset();require(!history.available(),"CAF history reset did not clear support");
  bool empty=false;try{(void)history.identityBuffer();}catch(const std::logic_error&){empty=true;}
  require(empty,"CAF history exposed a reset stamp");
 }
 std::cout<<"PASS CAF history: odd/even non-square transpose, nine-slot rollover, abort, source identity, reset\n";
}
