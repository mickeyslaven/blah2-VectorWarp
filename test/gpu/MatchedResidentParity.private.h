// Exercises rank -> compact GPU geometry -> matched projection/CFAR on the
// same queue and native float aperture, checking each phase against the
// canonical fixed patch, ordered training, strict decision, and interpolation.
void matchedResidentParity(std::shared_ptr<blah2::Instance> instance,const blah2::Candidate& candidate) {
  namespace cf=blah2::integration::matched_cfar;
  using Engine=blah2::integration::CoherentPathEvidence;
  using Complex=std::complex<double>;
  using blah2::Buffer;
  constexpr uint32_t ny=7,nx=53,ch=2,n=ny*nx,depth=2,train=3,guard=1,k=8;
  Engine::Config config; config.minimumCoherence=0; config.maximumCpis=depth; config.refineDopplerPhase=true;
  config.beamCount=1; config.delayMotionBins=config.dopplerMotionBins=1;
  config.interpolateDelay=true; config.delayDriftPerHz=-.21; config.heterodyneCenterHz=7;
  Engine cpu(config); Engine::ResidentGeometry metadata(config);
  std::array<Engine::Bank,3> banks;
  blah2::integration::TemporalEvidence::Result guide;
  std::vector<uint32_t> beams(n,1);
  for(auto& bank:guide.banks) {
    bank.ready=true; bank.validCells.assign(n,1); bank.motion.resize(n);
    for(uint32_t i=0;i<n;++i) bank.motion[i]={0,0};
  }
  std::vector<std::complex<float>> raw(ch*n*depth);
  cf::FrameStamp frame{}; frame.epoch=19; frame.sourceGeneration=23; frame.plan=31; frame.lane=2;
  Engine::MatchedNativeAperture aperture; aperture.epoch=frame.epoch; aperture.rows=ny;
  aperture.columns=nx; aperture.channels=ch; aperture.samples=uint32_t(raw.size()); aperture.float32=true;
  std::deque<int> delay; std::deque<double> doppler;
  for(uint32_t c=0;c<nx;++c) delay.push_back(int(c));
  for(uint32_t r=0;r<ny;++r) doppler.push_back(int(r)-3);
  for(uint32_t seq=1;seq<=depth;++seq) {
    frame.sequence=seq; frame.firstSample=seq*10; frame.endSample=frame.firstSample+10;
    Engine::SpatialInput spatial; spatial.beams=1;
    for(uint32_t channel=0;channel<ch;++channel) {
      auto map=std::make_shared<Map<Complex>>(ny,nx); map->delay=delay; map->doppler=doppler;
      for(uint32_t r=0;r<ny;++r) for(uint32_t c=0;c<nx;++c) {
        const auto signal=(c==26 && r==4 ? 52. : 0.) + (c==26 && r==3 ? 7. : 0.);
        const std::complex<float> z(float(signal+.3+std::sin(.19*(seq+2*channel+r*nx+c))),
          float(.75*std::cos(.17*(seq*3+channel+r+c*5))));
        raw[(((seq-1)*ny+r)*ch+channel)*nx+c]=z; map->data[r][c]=Complex(z);
      }
      spatial.channels.push_back(map.get()); spatial.owners.push_back(std::move(map));
      spatial.weights.push_back(std::polar(.7,.13*seq*(channel?1:-1)));
    }
    metadata.admit(frame,100,delay,doppler,ch,spatial.weights);
    banks=cpu.process(*spatial.channels[0],frame.epoch,seq,frame.firstSample,100,&beams,frame.endSample,nullptr,nullptr,&spatial,&guide);
    const uint32_t age=depth-seq; aperture.sequence[age]=seq; aperture.first[age]=frame.firstSample;
    aperture.end[age]=frame.endSample; aperture.source[age]=(seq-1)*ny*ch*nx;
    aperture.rowStride[age]=ch*nx; aperture.channelStride[age]=nx;
  }
  aperture.stamp=frame; auto& bank=banks[0]; require(bank.ready,"Matched native aperture warmup failed");
  CfarDetector1D detector(.015,guard,train,0,0);
  std::vector<double> alphas(2*train+1); for(uint32_t i=1;i<alphas.size();++i) alphas[i]=detector.matchedThreshold({double(i),i});
  const auto plan=metadata.descriptorPlan(depth,guard,train,alphas,aperture);
  {
    auto next=aperture; ++next.stamp.sequence;next.stamp.firstSample+=10;next.stamp.endSample+=10;
    metadata.admit(next.stamp,100,delay,doppler,ch,std::vector<Complex>(ch,Complex(.25,.5)));
    for(uint32_t age=0;age<depth;++age) {
      ++next.sequence[age];next.first[age]+=10;next.end[age]+=10;
    }
    std::swap(next.source[0],next.source[1]);
    const auto reused=metadata.descriptorPlan(depth,guard,train,alphas,next);
    require(plan.geometry() && reused.geometry()==plan.geometry() && reused.valid() &&
      reused.pool[0].real()==next.source[0] && plan.pool[0].real()==aperture.source[0],
      "Matched source geometry cache failed to move between ring slots");
    auto bad=reused;bad.pool[0]=double(next.samples);
    require(!bad.valid(),"Matched cached geometry accepted an invalid native base");
    const auto different=metadata.descriptorPlan(depth,guard+1,train,alphas,next);
    require(different.geometry()!=plan.geometry(),"Matched cache reused different guard geometry");
  }
  cf::RankRequest req; req.frame=frame; req.shape={ny,nx,0,14,guard,train,256,k,0,k,0};
  req.axes.insert(req.axes.end(),delay.begin(),delay.end()); req.axes.insert(req.axes.end(),doppler.begin(),doppler.end());
  req.axes.insert(req.axes.end(),alphas.begin(),alphas.end());
  std::vector<Reduction::Cell> maxima(n);
  for(uint32_t i=0;i<n;++i) {auto& m=maxima[i];m.valid=bank.valid[i];m.amplitude=bank.map->data[i/nx][i%nx];
    m.delayMotion=bank.motion[i].delay; m.dopplerMotion=bank.motion[i].doppler;}
  blah2::Context ctx(instance,candidate,true);
  blah2::MatchedPeakRankVulkan rank(ctx,ctx.projectionFloat64);
  blah2::MatchedDescriptorVulkan descriptor(ctx,ctx.projectionFloat64);
  blah2::MatchedFamilyCfarVulkan cfar(ctx,ctx.projectionFloat64);
  const auto local=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  const auto staging=[&](const void* p,uint64_t size) {
    auto b=std::make_unique<Buffer>(ctx,size,host,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    std::memcpy(b->mapped,p,size); b->flush(0,size); return b;
  };
  auto srcUpload=staging(raw.data(),raw.size()*sizeof(raw[0])),maxUpload=staging(maxima.data(),n*sizeof(maxima[0])),
    beamUpload=staging(beams.data(),n*4);
  Buffer native(ctx,srcUpload->bytes,local),maxDevice(ctx,maxUpload->bytes,local),beamDevice(ctx,beamUpload->bytes,local),
    noise(ctx,8,local),stamp(ctx,sizeof(frame),local),rawStamp(ctx,sizeof(frame),local);
  const uint32_t phases=plan.shape.phases;
  Buffer transcript(ctx,16+k*sizeof(cf::Family)+k*phases*sizeof(cf::Phase),host,VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  require(descriptor.beginBank(plan),"Matched GPU plan upload refused");
  uint32_t retained=0;
  for(bool stale:{false,true}) {
    require(rank.prepare(req,&maxDevice,&stamp),"GPU peak nomination plan refused");
    auto chunk=frame; chunk.batch=1;
    const blah2::MatchedDescriptorVulkan::Maximum maximum{maxDevice,beamDevice,stamp,0,14,0,0,0,&noise,0};
    require(descriptor.prepareChunk(rank,maximum,chunk,0,k,k),"GPU compact descriptor plan refused");
    require(cfar.prepareGenerated(descriptor,native,rawStamp),"GPU generated CFAR binding refused");
    bool retired=false;
    blah2::submitMatchedCommand(ctx,[&](VkCommandBuffer cb) {
      const auto copy=[&](Buffer& a,Buffer& b) {const VkBufferCopy region{0,0,a.bytes}; vkCmdCopyBuffer(cb,a.handle,b.handle,1,&region);};
      copy(*srcUpload,native); copy(*maxUpload,maxDevice); copy(*beamUpload,beamDevice);
      vkCmdUpdateBuffer(cb,noise.handle,0,8,&bank.map->noisePower);
      auto actual=frame; if(stale) ++actual.sourceGeneration;
      vkCmdUpdateBuffer(cb,stamp.handle,0,sizeof(frame),&frame); vkCmdUpdateBuffer(cb,rawStamp.handle,0,sizeof(actual),&actual);
      rank.record(cb); descriptor.record(cb); cfar.record(cb);
      VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      barrier.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT; barrier.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
      vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&barrier,0,nullptr,0,nullptr);
      const VkBufferCopy status{0,0,16},families{0,16,k*sizeof(cf::Family)},results{0,16+k*sizeof(cf::Family),k*phases*sizeof(cf::Phase)};
      vkCmdCopyBuffer(cb,cfar.batchStatusBuffer().handle,transcript.handle,1,&status);
      vkCmdCopyBuffer(cb,cfar.familyDescriptorBuffer().handle,transcript.handle,1,&families);
      vkCmdCopyBuffer(cb,cfar.outputBuffer().handle,transcript.handle,1,&results);
      barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&barrier,0,nullptr,0,nullptr);
    },[&]{retired=rank.retireAfterFence() && descriptor.retireAfterFence() && cfar.retireAfterFence();});
    require(retired,"Matched GPU fence retirement not bound");
    transcript.invalidate(0,transcript.bytes); const auto* data=static_cast<const uint32_t*>(transcript.mapped);
    require(data[0] && data[0]<=k && !data[1] && data[2]==data[0]*phases && !data[3],"GPU matched descriptor status differs");
    const auto* families=reinterpret_cast<const cf::Family*>(data+4);
    const auto* result=reinterpret_cast<const cf::Phase*>(families+k);
    const auto near=[](double x,double y){return std::abs(x-y)<1e-10*std::max(1.,std::abs(y));};
    for(uint32_t i=0;i<data[0];++i) {
      const auto& f=families[i]; require(f.cell<n && (!i || families[i-1].cell<f.cell),"GPU nomination cell order differs");
      const auto family=cpu.fixedHypothesisFamily(depth,f.cell,bank.motion[f.cell]);
      require(f.firstLo==family.first && !f.firstHi && f.beam==1 && (f.lineage&255u)==5,"GPU fixed family identity differs");
      cpu.forEachBorrowedFixedPhasePatch(family.first,f.cell,guard+train,
        [&](uint64_t,const Engine::FixedHypothesis& h,const Engine::FixedMap& fixed) {
          const auto& output=result[f.output+h.phase];
          if(stale) {require(output.error!=0,"Stale GPU CAF aperture accepted");return;}
          require(!output.error,"Matched GPU declined well-conditioned native fixture");
          const uint32_t r=f.cell/nx?1:0,c=std::min(f.cell%nx,guard+train);
          CfarDetector1D::Training training;
          for(uint32_t j=0;j<fixed.map->cols();++j) if(std::abs(int(j)-int(c))>int(guard) && fixed.valid[r*fixed.map->cols()+j]) {
            training.sum+=std::norm(fixed.map->data[r][j]); ++training.count;
          }
          if(!fixed.valid[r*fixed.map->cols()+c] || !training.count) {
            require(!output.evaluated && !output.count,"GPU geometric support differs"); return;
          }
          fixed.map->noisePower=bank.map->noisePower;
          CfarDetector1D::Trials trials; auto decision=detector.processMatchedCut(*fixed.map,r,c,training,trials);
          require(output.evaluated==1 && output.count==training.count && near(output.sum,training.sum) &&
            near(output.power,decision.power) && near(output.ratio,decision.ratio) &&
            output.accepted==bool(decision.detection),"GPU native matched statistic differs");
          if(!decision.detection) return;
          Interpolate interpolation(true,true); auto expected=interpolation.process(decision.detection.get(),fixed.map.get());
          require(output.retained==expected->get_nDetections(),"GPU interpolation retention differs");
          if(output.retained) {
            require(near(output.delay,expected->get_delay()[0]) && near(output.doppler,expected->get_doppler()[0]) &&
              near(output.snr,expected->get_snr()[0]),"GPU interpolation measurement differs"); ++retained;
          }
        });
    }
  }
  require(retained,"Matched resident fixture emitted no detections");
}
