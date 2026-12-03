#pragma once
// Independent complex<double> oracle for spatial guided and scalar full-bank
// maxima, using real GPU CAF rotation, trajectory selection and original op1.
void residentNativeGuidedParity(Context& context){
 using namespace integration::matched_cfar;
 constexpr uint32_t rows=17,cols=23,cells=rows*cols;
 constexpr auto local=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
 const auto submit=[&](auto append){
  VkCommandBuffer cb{};VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  a.commandPool=context.pool;a.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;a.commandBufferCount=1;
  check(vkAllocateCommandBuffers(context.device,&a,&cb),"guided test command");
  VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(cb,&b),"guided test begin");
  append(cb);barrier(cb);check(vkEndCommandBuffer(cb),"guided test end");
  VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};sub.commandBufferCount=1;sub.pCommandBuffers=&cb;
  check(vkQueueSubmit(context.queue,1,&sub,context.fence),"guided test submit");
  check(vkWaitForFences(context.device,1,&context.fence,VK_TRUE,UINT64_C(10000000000)),"guided test fence");
  check(vkResetFences(context.device,1,&context.fence),"guided test reset");vkFreeCommandBuffers(context.device,context.pool,1,&cb);
 };
 for(bool spatial:{false,true})for(uint32_t depth:{2u,4u,8u})for(uint32_t trials:{1u,2u*depth}){
  const uint32_t channels=spatial?2:1,beamCount=spatial?2:0;
  ResidentCafHistory source(context,rows,cols,channels);Buffer input(context,channels*cells*8,local);
  FrameStamp frame{};frame.epoch=12;frame.plan=77;frame.lane=1;
  const auto raw=[&](uint32_t seq,uint32_t r,int c,uint32_t ch){
   return std::complex<float>(float(.414+seq*.897+r*.013+c*.147+ch*.215),
    float(-.721+seq*.198+r*.033+c*.115-ch*.117));
  };
  for(uint32_t seq=1;seq<=depth;++seq){
   std::vector<std::complex<float>> native(channels*cells);
   for(uint32_t r=0;r<rows;++r)for(uint32_t c=0;c<cols;++c)for(uint32_t ch=0;ch<channels;++ch)
    native[(ch*cols+c)*rows+(r+rows/2+1)%rows]=raw(seq,r,int(c),ch);
   frame.sequence=seq;frame.sourceGeneration=seq;frame.firstSample=seq*17;frame.endSample=frame.firstSample+32;
   submit([&](VkCommandBuffer cb){vkCmdUpdateBuffer(cb,input.handle,0,native.size()*8,native.data());source.record(cb,input,frame);});source.commit();
  }
  DescriptorPlan plan{};plan.frame=frame;plan.float32=true;plan.minimumCoherence=.0001;
  auto& s=plan.shape;s.rows=rows;s.columns=cols;s.depth=depth;s.phases=trials;s.dx=1;s.df=0;s.beams=beamCount;s.bank=depth==2?0u:depth==4?1u:2u;s.training=1;
  s.sourceSamples=uint32_t(source.buffer().bytes/8);
  const auto residual=[&](uint32_t ph,uint32_t age){
   const int index=!ph?0:ph<=depth?int(ph)-int(depth)-1:int(ph)-int(depth);
   return std::polar(1.,2*std::acos(-1.)*double(index)*age/double(2*depth));
  };
  for(uint32_t age=0;age<depth;++age)plan.pool.push_back({double(source.ages()[age].base),0});
  s.root=uint32_t(plan.pool.size());plan.pool.push_back({std::sqrt(double(depth)),0});s.residuals=uint32_t(plan.pool.size());
  for(uint32_t ph=0;ph<trials;++ph){
   plan.offsetsHz[ph]=double(ph)*10;
   for(uint32_t age=0;age<depth;++age)plan.pool.push_back(residual(ph,age));
  }
  s.alphas=uint32_t(plan.pool.size());plan.pool.insert(plan.pool.end(),3,{1.,0.});
  s.axes=uint32_t(plan.pool.size());plan.pool.push_back({0,0});
  for(uint32_t r=0;r<rows;++r)plan.pool.push_back({double(r),0});
  const uint32_t gain=uint32_t(plan.pool.size());plan.pool.push_back({1.,0.});
  const uint32_t taps=uint32_t(plan.pool.size());plan.pool.push_back({.625,.0625});plan.pool.push_back({.375,-.0625});
  plan.pool.resize(plan.pool.size()+14);
  const auto rotation=[&](uint32_t age){return std::polar(1.,double(age)*(trials==1?.416:2.32));};
  const std::array<std::complex<double>,4> weights{{{1.,.2},{.3,-.1},{-.3,.6},{.8,.1}}};
  const uint32_t weight=uint32_t(plan.pool.size());plan.pool.insert(plan.pool.end(),weights.begin(),weights.end());
  const uint32_t phase=uint32_t(plan.pool.size());
  for(uint32_t age=0;age<depth;++age)plan.pool.push_back(rotation(age));

  for(int dx=-1;dx<=1;++dx)for(uint32_t row=0;row<rows;++row){
   const bool fir=row%5==1;
   int first=0,end=int(cols);
   for(uint32_t age=1;age<depth;++age){first=std::max(first,dx*int(age)+(fir?7:0));end=std::min(end,int(cols)+dx*int(age)-(fir?8:0));}
   PlanRow pr{uint32_t(first),uint32_t(end),uint32_t(plan.profiles.size()),gain};plan.rows.push_back(pr);
   for(uint32_t age=0;age<depth;++age){
    const auto& a=source.ages()[age];PlanProfile ref{};auto& p=ref.base;
    p.source=uint32_t(row*a.rowStride);ref.sourceBaseSlot=1+age;p.stride=cols;p.channels=channels;p.rotation=phase+age;
    p.weights=spatial?weight:UINT32_MAX;ref.beamStride=channels;ref.shift=-dx*int(age);
    if(fir&&age){p.taps=16;p.coefficients=taps;ref.shift-=7;}
    plan.profiles.push_back(ref);
   }
  }
  require(plan.valid(),"native test canonical descriptor plan");
  auto layout=gpu_postprocess::layout(rows,cols,8);
  Buffer meta(context,128*4,local),scratch(context,layout.bytes,local),banks(context,cells*(s.bank+2)*8,local),powers(context,cells*8*8,local),
   angles(context,cells*8*4,local),fused(context,cells*16,local),out(context,cells*(56+4)+128,host,preferred);
  ResidentNativeGuided stage(context,rows,cols);ResidentGuidedMaxima atlas(context,rows,cols,1u<<s.bank);
  MatchedDescriptorVulkan descriptor(context,true);require(descriptor.beginBank(plan),"native descriptor geometry upload");
  Buffer gate(context,21*4,local);
  std::array<uint32_t,21> mask{};mask[0]=1u<<s.bank;mask[1]=1;mask[2]=depth;mask[20]=4096;
  std::memcpy(mask.data()+4,&frame,sizeof(frame));
  std::array<uint32_t,128> post{};post[32]=rows;post[33]=cols;post[34]=cells;post[58]=layout.bankMotion;post[74]=8;
  post[75]=beamCount;post[76]=1;post[77]=UINT32_MAX;post[78]=1;post[79]=depth;
  std::vector<uint32_t> ordinary(layout.bytes/4);std::vector<double> power(cells*8),observed(cells*(s.bank+2),1.);
  std::vector<std::complex<double>> f(cells);
  for(uint32_t i=0;i<cells;++i){
   f[i]={1.,spatial?double(i%2):0.};
   ordinary[layout.bankMotion+(s.bank+1)*cells+i]=1; // unsupported first column forces fallback.
   for(uint32_t slot=0;slot<depth;++slot)power[slot*cells+i]=3.+i%cols+slot;
  }
  submit([&](VkCommandBuffer cb){
   vkCmdUpdateBuffer(cb,meta.handle,0,sizeof(post),post.data());vkCmdUpdateBuffer(cb,scratch.handle,uint64_t(layout.bankMotion+(s.bank+1)*cells)*4,cells*4,ordinary.data()+layout.bankMotion+(s.bank+1)*cells);
   vkCmdUpdateBuffer(cb,banks.handle,0,banks.bytes,observed.data());vkCmdUpdateBuffer(cb,powers.handle,0,powers.bytes,power.data());
   vkCmdFillBuffer(cb,angles.handle,0,angles.bytes,0);vkCmdUpdateBuffer(cb,fused.handle,0,fused.bytes,f.data());barrier(cb);
   vkCmdUpdateBuffer(cb,gate.handle,0,sizeof(mask),mask.data());barrier(cb);atlas.begin(cb,frame,&gate);
   require(stage.recordBank(cb,plan,descriptor,ResidentNativeGuided::OrdinaryInput{{meta,scratch,layout},banks,powers,angles,fused},source,atlas),"initial native phase header upload");
   atlas.finish(cb);
   VkBufferCopy copy{0,0,cells*56};vkCmdCopyBuffer(cb,atlas.bankBuffer(s.bank).handle,out.handle,1,&copy);
   copy={0,cells*56,64};vkCmdCopyBuffer(cb,atlas.identityBuffer().handle,out.handle,1,&copy);
   copy={s.bank*8u,cells*56+64,8};vkCmdCopyBuffer(cb,atlas.noiseBuffer().handle,out.handle,1,&copy);
   if(spatial){copy={0,cells*56+72,cells*4};vkCmdCopyBuffer(cb,stage.beamBuffer().handle,out.handle,1,&copy);}
  });
  stage.completeBank(s.bank);
  out.invalidate(0,out.bytes);const auto* bytes=static_cast<const uint8_t*>(out.mapped);
  require(!std::memcmp(bytes+cells*56,&frame,64),"native coherent source stamp rejected");
  double level=0;uint32_t levelCount=0;
  for(uint32_t i=0;i<cells;++i){
   int bestDx=0;uint32_t bestPhase=0;double best=-1,coherence=0;std::complex<double> bestZ{};
   const bool fir=(i/cols)%5==1;const int c=int(i%cols);
   const auto supported=[&](int dx){for(uint32_t age=1;age<depth;++age)if(c-dx*int(age)<(fir?7:0)||c-dx*int(age)>=int(cols)-(fir?8:0))return false;return true;};
   int selected=1;
   if(!supported(selected)){
    selected=2;double score=-1;
    for(int dx=-1;dx<=1;++dx)if(supported(dx)){
     double sum=0;for(uint32_t age=0;age<depth;++age)sum+=3+c-dx*int(age)+int(depth-1-age);double mean=sum/depth;if(mean>score){selected=dx;score=mean;}
    }
   }
   for(int dx=-1;dx<=1;++dx){
    if(!supported(dx)||(spatial&&dx!=selected))continue;
    std::array<std::complex<double>,8> projected{};double powerSum=0;
    for(uint32_t age=0;age<depth;++age){
     std::complex<double> z{};
     for(uint32_t ch=0;ch<channels;++ch){
      const int col=c-dx*int(age);
      const auto sample=[&](int x){return std::complex<double>(raw(depth-age,i/cols,x,ch));};
      const auto ranged=fir&&age ? sample(col-7)*std::complex<double>(.625,.0625)+sample(col-6)*std::complex<double>(.375,-.0625) : sample(col);
      z+=ranged*(spatial?weights[(i%2)*channels+ch]:std::complex<double>(1,0));
     }
     z*=rotation(age);projected[age]=z;powerSum+=std::norm(z);
    }
    for(uint32_t ph=0;ph<trials;++ph){
     std::complex<double> sum{};for(uint32_t age=0;age<depth;++age)sum+=projected[age]*residual(ph,age);
     const double coh=std::norm(sum)/(depth*powerSum),amplitude=std::abs(sum)/std::sqrt(double(depth));
     if(coh>=plan.minimumCoherence&&amplitude>best){best=amplitude;coherence=coh;bestZ=sum/std::sqrt(double(depth));bestDx=dx;bestPhase=ph;}
    }
   }
   integration::CoherentReduction::Cell got;std::memcpy(&got,bytes+i*56,56);
   if(best<0){require(got.valid==0&&!got.reserved,"native coherent unsupported FIR border");continue;}
   ++levelCount;const bool matches=got.valid==1&&!got.reserved&&got.delayMotion==bestDx&&got.dopplerMotion==0&&
    got.whiteNoiseGain==1&&got.phaseOffsetHz==plan.offsetsHz[bestPhase]&&
    std::abs(got.amplitude-bestZ)<1e-5*std::max(1.0,std::abs(bestZ))&&
    std::abs(got.coherence-coherence)<1e-5;
   if(!matches){
    std::cerr<<"Native op1 mismatch spatial="<<spatial<<" depth="<<depth<<" trials="<<trials<<" cell="<<i
     <<" motion="<<got.delayMotion<<"/"<<bestDx<<" phaseHz="<<got.phaseOffsetHz<<"/"<<plan.offsetsHz[bestPhase]
     <<" amplitude="<<got.amplitude<<"/"<<bestZ<<" coherence="<<got.coherence<<"/"<<coherence<<'\n';
    throw std::runtime_error("native coherent full/selected path or op1 scalar oracle");
   }
   if(spatial){uint32_t beam;std::memcpy(&beam,bytes+cells*56+72+i*4,4);require(beam==1+i%2,"native newest beam provenance");}
   level+=10*std::log10(std::max(1e-30,std::abs(bestZ)));
  }
  double noise;std::memcpy(&noise,bytes+cells*56+64,8);require(levelCount&&std::abs(noise-level/levelCount)<1e-4,"native valid-cell map noise");
  if(depth==8&&trials==16){
   // A poor pilot does not reject ordinary processing. It omits the
   // coherent bank before any compact result can enter nomination.
   const auto gated=[&]{
    submit([&](VkCommandBuffer cb){
     vkCmdUpdateBuffer(cb,gate.handle,0,sizeof(mask),mask.data());barrier(cb);
     atlas.begin(cb,frame,&gate);
     require(!stage.recordBank(cb,plan,descriptor,ResidentNativeGuided::OrdinaryInput{{meta,scratch,layout},banks,powers,angles,fused},source,atlas),"immutable native phase header reuploaded");
     atlas.finish(cb);VkBufferCopy copy{0,0,cells*56};vkCmdCopyBuffer(cb,atlas.bankBuffer(s.bank).handle,out.handle,1,&copy);
     copy={0,cells*56,64};vkCmdCopyBuffer(cb,atlas.identityBuffer().handle,out.handle,1,&copy);
     copy={s.bank*8u,cells*56+64,8};vkCmdCopyBuffer(cb,atlas.noiseBuffer().handle,out.handle,1,&copy);
    });
    out.invalidate(0,out.bytes);
   };
   mask[0]=mask[1]=mask[2]=mask[20]=0u;gated();
   require(!std::memcmp(bytes+cells*56,&frame,64),"gated bank poisoned a valid frame");
   require(std::all_of(bytes,bytes+cells*56,[](uint8_t x){return x==0;}),"gated bank leaked a previous maximum");
   std::memcpy(&noise,bytes+cells*56+64,8);require(noise==0.,"gated bank noise");
   ++mask[12];gated();require(words(out)[14*cells+13]==0u,"stale pilot eligibility bound to a new endpoint");
  }
  auto wrong=frame;++wrong.sourceGeneration;
  submit([&](VkCommandBuffer cb){
   atlas.begin(cb,wrong);
   require(!stage.recordBank(cb,plan,descriptor,ResidentNativeGuided::OrdinaryInput{{meta,scratch,layout},banks,powers,angles,fused},source,atlas),"immutable native phase header reuploaded");
   atlas.finish(cb);VkBufferCopy copy{0,0,64};vkCmdCopyBuffer(cb,atlas.identityBuffer().handle,out.handle,1,&copy);
  });
  out.invalidate(0,64);
  require(words(out)[13]==0,"native maxima accepted mismatched source stamp");
 }
 std::cout<<"PASS native coherent scalar full motion, spatial supported fallback, original op1, lineage and map noise\n";
}
