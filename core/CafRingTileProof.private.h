#pragma once
// Included inside the resident module namespace after the Vulkan pipeline.
class CafRingSubmissionFailure : public std::runtime_error { using std::runtime_error::runtime_error; };
class CafRingTileProof {
  using R=integration::CoherentReduction;
  using Header=integration::caf_ring_trial::Header;
  using Digest=integration::caf_ring_trial::Digest;
  static constexpr uint32_t rows=integration::caf_ring_trial::rows;
  static constexpr uint32_t columns=integration::caf_ring_trial::columns;
  static constexpr uint32_t channels=integration::caf_ring_trial::channels;
  static constexpr uint32_t ages=integration::caf_ring_trial::ages;
  static constexpr uint64_t frameBytes=integration::caf_ring_trial::frameBytes;
  static constexpr uint32_t frameCells=rows*columns;
  Context& ctx_;

  static bool requestedOption(const char* name) {
    const char* value=std::getenv(name);
    return value && !std::strcmp(value,"1");
  }
  const bool reuseScratch_=requestedOption("VECTORWARP_CAF_RING_FENCED_SCRATCH");
  const bool profileScratch_=requestedOption("VECTORWARP_CAF_RING_ALLOC_PROFILE");
  CafScratchWorkspace scratch_;
  std::unique_ptr<Buffer> ring_;
  using Layout=integration::caf_ring_trial::wide_history::Layout;
  Layout historyLayout_=Layout::native;
  std::unique_ptr<Buffer> imaginaryHistory_;
  std::unique_ptr<Kernel> historyKernel_;
  uint64_t historyRead_=0,historyWrite_=0,historyAudit_=0;
  static constexpr uint32_t historyGroups=((columns+15)/16)*((rows+15)/16)*channels;
  static_assert(historyGroups<=65535 && uint64_t(rows)*columns*channels*
                integration::caf_ring_trial::retainedCafFrames<=UINT32_MAX);
  void bindHistory(std::vector<Buffer*>& bindings) const {
    if(imaginaryHistory_) bindings.push_back(imaginaryHistory_.get());
  }
  void prepareHistory(Buffer& source) {
    using namespace integration::caf_ring_trial::wide_history;
    const auto wanted=requestedLayout();
    if(wanted==Layout::native || copies_)return;
    try {
      const auto& l=ctx_.candidate.properties.limits;
      const uint32_t requiredBindings=wanted==Layout::planar64?5:4;
      require(l.maxPerStageDescriptorStorageBuffers>=requiredBindings &&
              l.maxDescriptorSetStorageBuffers>=requiredBindings &&
              l.maxComputeWorkGroupCount[0]>=historyGroups &&
              l.maxComputeWorkGroupInvocations>=128 && l.maxComputeWorkGroupSize[0]>=128 &&
              l.maxComputeSharedMemorySize>=16*17*8,
              "CAF transposed history exceeds physical compute or binding limits");
      if(wanted==Layout::planar64) {
        require(ring_->bytes<=(256ULL<<20)/2,"CAF widened history exceeds retained source limit");
        auto imaginary=std::make_unique<Buffer>(ctx_,ring_->bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        require(!imaginary->mapped && (imaginary->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                imaginary->allocationBytes+ring_->allocationBytes<=256ULL<<20,
                "CAF widened history allocation outside device-local bound");
        imaginaryHistory_=std::move(imaginary);
      }
      std::vector<Buffer*> bindings{&source,ring_.get()};bindHistory(bindings);
      const auto code=shader(wanted);
      historyKernel_=std::make_unique<Kernel>(ctx_,code.c_str(),bindings,sizeof(integration::caf_ring_trial::wide_history::Push));
      historyLayout_=wanted;
    } catch(const std::exception& e) {
      historyKernel_.reset();imaginaryHistory_.reset();historyLayout_=Layout::native;
      std::fprintf(stderr,"caf_history_layout_refused reason=%s\n",e.what());
    }
  }
  void recordHistory(uint64_t sequence,uint32_t slot,Buffer& source,const void* ordinary) {
    namespace wh=integration::caf_ring_trial::wide_history;
    prepareHistory(source);
    const VkBufferCopy raw{0,uint64_t(slot)*frameBytes,frameBytes};
    if(historyLayout_==Layout::native) {
      submit([&](VkCommandBuffer cb){
        barrier(cb);vkCmdCopyBuffer(cb,source.handle,ring_->handle,1,&raw);barrier(cb);
      },"CAF producer history copy");
      copied_+=frameBytes;
      return;
    }
    const bool planar=historyLayout_==Layout::planar64;
    std::vector<Buffer*> bindings{&source,ring_.get()};bindHistory(bindings);
    historyKernel_->bindBuffers(bindings);
    const char* setting=std::getenv("VECTORWARP_CAF_RING_HISTORY_AUDIT");
    const bool audit=setting && !std::strcmp(setting,"1");
    std::array<std::unique_ptr<Buffer>,2> mirrors;
    const uint32_t planes=planar?2:1;
    if(audit)for(uint32_t i=0;i<planes;++i)
      mirrors[i]=std::make_unique<Buffer>(ctx_,frameBytes,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const auto start=std::chrono::steady_clock::now();
    submit([&](VkCommandBuffer cb){
      timestamps_.begin(cb);barrier(cb);historyKernel_->appendWide(cb,wh::Push{rows,columns,channels,slot},128*historyGroups);
      timestamps_.boundary(cb,1,VK_PIPELINE_STAGE_TRANSFER_BIT);barrier(cb);
      if(audit){
        const VkBufferCopy back{raw.dstOffset,0,frameBytes};
        for(uint32_t i=0;i<planes;++i)
          vkCmdCopyBuffer(cb,bindings[1+i]->handle,mirrors[i]->handle,1,&back);
        gpu_resident::hostRead(cb);
      }
    },"CAF producer transposed history");
    const auto stop=std::chrono::steady_clock::now();
    timestamps_.reportHistory(sequence);
    historyRead_+=frameBytes;historyWrite_+=planes*frameBytes;
    if(audit) {
      for(uint32_t i=0;i<planes;++i)mirrors[i]->invalidate(0,frameBytes);
      const auto* original=static_cast<const unsigned char*>(ordinary);
      for(uint32_t row=0;row<rows;++row) for(uint32_t channel=0;channel<channels;++channel)
        for(uint32_t col=0;col<columns;++col) {
          const uint64_t src=integration::caf_ring_trial::nativeIndex(0,channel,row,col,channels,rows,columns);
          const uint64_t dst=wh::planeIndex(0,row,channel,col,rows,channels,columns);
          uint32_t rawPair[2];std::memcpy(rawPair,original+src*8,8);
          for(uint32_t i=0;i<planes;++i) {
            uint64_t expected=0,observed=0;
            if(planar)expected=wh::extended(rawPair[i]);else std::memcpy(&expected,rawPair,8);
            std::memcpy(&observed,static_cast<const uint8_t*>(mirrors[i]->mapped)+dst*8,8);
            require(observed==expected,"CAF transformed native sample differs from original acquisition");
          }
        }
      historyAudit_+=planes*frameBytes;
    }
    if(!integration::caf_ring_trial::timingArm())
      std::fprintf(stderr,"caf_history_transform seq=%llu slot=%u layout=%s source_read=%llu device_write=%llu audit_readback=%llu submit_fence_us=%.3f real_heap=%u imag_heap=%u real_flags=%u imag_flags=%u retained_alloc=%llu\n",
         (unsigned long long)sequence,slot,wh::name(historyLayout_),(unsigned long long)frameBytes,
         (unsigned long long)(planes*frameBytes),(unsigned long long)(audit?planes*frameBytes:0),
         std::chrono::duration<double,std::micro>(stop-start).count(),ring_->heap,
         imaginaryHistory_?imaginaryHistory_->heap:UINT32_MAX,ring_->properties,
         imaginaryHistory_?imaginaryHistory_->properties:0,(unsigned long long)(ring_->allocationBytes+
                            (imaginaryHistory_?imaginaryHistory_->allocationBytes:0)));
  }
  std::unique_ptr<Kernel> projectionKernel_,packedProjectionKernel_,singleProjectionKernel_,pairProjectionKernel_,realProjectionKernel_;
  uint32_t realTiles_=0;uint64_t realPoints_=0;
  std::array<uint32_t,3> precisionTiles_{};
  std::array<uint64_t,3> precisionPoints_{};
  const uint32_t requestedStages_;
  ResidentGuidedConsumer guidedConsumer_;
  ProducerGuidedScatter guidedScatter_;
  uint32_t guidedSubmitted_=0;
  std::array<uint32_t,2> guidedFormats_{};
  std::array<uint64_t,2> guidedFormatPoints_{};
  struct DeviceTimestamps {
    Context& ctx;VkQueryPool queries=VK_NULL_HANDLE;uint32_t validBits=0;
    explicit DeviceTimestamps(Context& c):ctx(c){
      const char* trace=std::getenv("VECTORWARP_CAF_RING_GPU_TIMESTAMPS");
      if(!trace || std::strcmp(trace,"1") || integration::caf_ring_trial::timingArm())return;
      uint32_t n=0;vkGetPhysicalDeviceQueueFamilyProperties(ctx.candidate.physical,&n,nullptr);
      std::vector<VkQueueFamilyProperties> limits(n);
      vkGetPhysicalDeviceQueueFamilyProperties(ctx.candidate.physical,&n,limits.data());
      if(ctx.candidate.queue>=n)return;
      validBits=limits[ctx.candidate.queue].timestampValidBits;
      if(!validBits || validBits>64)return;
      VkQueryPoolCreateInfo q{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      q.queryType=VK_QUERY_TYPE_TIMESTAMP;q.queryCount=6;
      if(vkCreateQueryPool(ctx.device,&q,nullptr,&queries)!=VK_SUCCESS)queries=VK_NULL_HANDLE;
    }
    ~DeviceTimestamps(){ctx.quarantine.retireQueryPool(ctx.device,queries);}
    void begin(VkCommandBuffer cb)const{
      if(!queries)return;
      vkCmdResetQueryPool(cb,queries,0,6);
      vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,queries,0);
      vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,0,nullptr);
    }
    void boundary(VkCommandBuffer cb,uint32_t index,VkPipelineStageFlags next)const{
      if(!queries)return;
      vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queries,index);
      if(next)vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,next,0,0,nullptr,0,nullptr,0,nullptr);
    }
    void reportHistory(uint64_t sequence)const{
      if(!queries)return;
      uint64_t ticks[2]{};
      if(vkGetQueryPoolResults(ctx.device,queries,0,2,sizeof(ticks),ticks,sizeof(ticks[0]),VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS)return;
      const uint64_t mask=validBits==64?UINT64_MAX:(uint64_t(1)<<validBits)-1;
      const double us=double((ticks[1]-ticks[0])&mask)*ctx.candidate.properties.limits.timestampPeriod/1e3;
      std::fprintf(stderr,"caf_history_device_clock seq=%llu transform_us=%.3f bits=%u period_ns=%.9g\n",
        (unsigned long long)sequence,us,validBits,ctx.candidate.properties.limits.timestampPeriod);
    }
    void reportGraph(uint64_t sequence,uint32_t first)const{
      if(!queries)return;
      uint64_t ticks[6]{};
      if(vkGetQueryPoolResults(ctx.device,queries,0,6,sizeof(ticks),ticks,sizeof(ticks[0]),
         VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS)return;
      const uint64_t mask=validBits==64?UINT64_MAX:(uint64_t(1)<<validBits)-1;
      const auto us=[&](unsigned at){return double((ticks[at+1]-ticks[at])&mask)*ctx.candidate.properties.limits.timestampPeriod/1e3;};
      std::fprintf(stderr,"caf_guided_device_clock seq=%llu first=%u upload_expand_us=%.3f projection_us=%.3f scatter_us=%.3f reduction_us=%.3f readback_us=%.3f bits=%u period_ns=%.9g\n",
        (unsigned long long)sequence,first,us(0),us(1),us(2),us(3),us(4),validBits,ctx.candidate.properties.limits.timestampPeriod);
    }
    void report(uint64_t sequence,uint32_t points,uint32_t staged)const{
      if(!queries)return;
      uint64_t ticks[4]{};
      if(vkGetQueryPoolResults(ctx.device,queries,0,4,sizeof(ticks),ticks,sizeof(ticks[0]),VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS)return;
      const uint64_t mask=validBits==64?UINT64_MAX:(uint64_t(1)<<validBits)-1;
      const auto elapsed=[&](uint32_t at){return double((ticks[at+1]-ticks[at])&mask)*ctx.candidate.properties.limits.timestampPeriod/1e6;};
      std::fprintf(stderr,"caf_ring_gpu_timestamps seq=%llu points=%u staged=%u bits=%u period_ns=%.9g upload_ms=%.6f compute_ms=%.6f download_ms=%.6f\n",
        (unsigned long long)sequence,points,staged,validBits,ctx.candidate.properties.limits.timestampPeriod,elapsed(0),elapsed(1),elapsed(2));
    }
  };
  DeviceTimestamps timestamps_;
  std::array<uint32_t,8> stageCounts_{};
  std::array<uint64_t,3> transferBytes_{};
  std::array<std::array<uint64_t,3>,3> finalRoles_{}; // host heap, actual binding heap, binding flags
  uint64_t peakHostScratch_=0,peakLocalScratch_=0,peakDeviceUse_=0,pointCount_=0;
  void reportTotals() const {
    if(!submitted_)return;
    std::fprintf(stderr,"caf_ring_role_totals tiles=%u points=%llu requested=%u masks=%u,%u,%u,%u,%u,%u,%u,%u copies=%llu,%llu,%llu native_d2d=%llu source_upload=0 host_scratch_peak=%llu device_scratch_peak=%llu device_use_peak=%llu last_host_heaps=%llu,%llu,%llu last_kernel_heaps=%llu,%llu,%llu last_kernel_flags=%llu,%llu,%llu\n",
      submitted_,(unsigned long long)pointCount_,requestedStages_,stageCounts_[0],stageCounts_[1],stageCounts_[2],stageCounts_[3],stageCounts_[4],stageCounts_[5],stageCounts_[6],stageCounts_[7],
      (unsigned long long)transferBytes_[0],(unsigned long long)transferBytes_[1],(unsigned long long)transferBytes_[2],(unsigned long long)copied_,
      (unsigned long long)peakHostScratch_,(unsigned long long)peakLocalScratch_,(unsigned long long)peakDeviceUse_,
      (unsigned long long)finalRoles_[0][0],(unsigned long long)finalRoles_[1][0],(unsigned long long)finalRoles_[2][0],
      (unsigned long long)finalRoles_[0][1],(unsigned long long)finalRoles_[1][1],(unsigned long long)finalRoles_[2][1],
      (unsigned long long)finalRoles_[0][2],(unsigned long long)finalRoles_[1][2],(unsigned long long)finalRoles_[2][2]);
  }
  static uint32_t requestedStages(const Context& ctx) {
    const char* device=std::getenv("VECTORWARP_CAF_RING_STAGE_DEVICE");
    const char* flags=std::getenv("VECTORWARP_CAF_RING_STAGE_ROLES");
    if(!device || std::strcmp(device,ctx.candidate.properties.deviceName) ||
       ctx.candidate.properties.deviceType!=VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
       !flags || flags[0]<'0' || flags[0]>'7' || flags[1])return 0;
    return uint32_t(flags[0]-'0');
  }
  integration::caf_ring_trial::RingIndex index_;
  uint32_t copies_=0;
  uint64_t copied_=0,sourceChecked_=0;
  ::blah2::caf_source_hash::Function sourceHash_;
  integration::caf_ring_trial::SourceDigestCounts sourceDigestCounts_{"producer"};
  uint32_t submitted_=0;
  uint64_t verifiedReported_=0;
  static void require(bool ok,const char* reason){integration::caf_ring_trial::require(ok,reason);}
  template<class T> static void read(std::istream& input,T* out,size_t count){
    static_assert(std::is_trivially_copyable<T>::value);
    input.read(reinterpret_cast<char*>(out),std::streamsize(count*sizeof(T)));require(bool(input),"CAF fixture truncated");
  }
  template<class F> void submit(F record,const char* stage) {
    gpu_resident::Commands cmd(ctx_);cmd.allocate(1);
    const auto cb=cmd.handles[0];VkCommandBufferBeginInfo start{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    start.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cb,&start),"CAF command begin"); record(cb);
    check(vkEndCommandBuffer(cb),"CAF command end");
    try {gpu_reference::submitAndWait(ctx_,cb,stage);}
    catch(const blah2_vk_quarantine::GpuFenceTimeoutError&){throw;}
    catch(const std::exception& e){throw CafRingSubmissionFailure(e.what());}
  }
  void boundedBuffers(uint64_t meta,uint64_t weights,uint64_t output) const {
    const auto& l=ctx_.candidate.properties.limits;
    require(l.maxPerStageDescriptorStorageBuffers>=4 && l.maxDescriptorSetStorageBuffers>=4 &&
            std::max({meta,weights,output,frameBytes*integration::caf_ring_trial::retainedCafFrames})<=l.maxStorageBufferRange,
            "CAF ring storage unsupported");
  }
  static void put(uint32_t* words,size_t offset,double value){std::memcpy(words+offset,&value,sizeof(value));}
public:
  using Guided=integration::resident_guided::Transaction;
  using GuidedResults=std::array<std::vector<R::Cell>,3>;
  struct GuidedReceipt {
    ResidentGuidedConsumer::Receipt reduction{};
    uint64_t sourceVerificationBytes=0;
    uint64_t projectedBytes=0,projectedAllocation=0,scatterControlAllocation=0;
    uint64_t projectionMetadataUpload=0,projectionWeightUpload=0,rowUpload=0,statusReadback=0;
    uint64_t projectedReadback=0,guidedUpload=0;
    uint64_t sourceEpoch=0,sequence=0,sourceGeneration=0;
    uint64_t auditProjectedReadback=0,auditGuidedReadback=0;
    uint32_t projectionHeap=UINT32_MAX,guidedHeap=UINT32_MAX,firstRow=0,rows=0,points=0,mask=0;
  };
  // Both entry points parse and authenticate the same dynamic projection descriptor.
  // The reduced entry additionally requires metadata built from that exact tile's emit order.
  template<class Emit> void project(uint64_t epoch,uint64_t sequence,std::istream& input,size_t length,Emit emit) {
    try {projectImpl(epoch,sequence,input,length,emit,nullptr,0,0,0,0,nullptr,nullptr);}
    catch(...){releaseIdleScratch();throw;}
  }
  void projectGuided(uint64_t epoch,uint64_t sequence,std::istream& input,size_t length,
      uint64_t requestEpoch,uint64_t requestSequence,uint64_t requestGeneration,uint32_t firstRow,
      const Guided& guided,GuidedResults& results,GuidedReceipt& receipt) {
    auto noProjectedReturn=[](const uint8_t*,size_t,uint64_t) {
      throw std::logic_error("Resident guided request entered projected readback");
    };
    receipt={};
    try {projectImpl(epoch,sequence,input,length,noProjectedReturn,&guided,requestEpoch,
                     requestSequence,requestGeneration,firstRow,&results,&receipt);}
    catch(...){releaseIdleScratch();throw;}
  }
private:
  template<class Emit> void projectImpl(uint64_t epoch,uint64_t sequence,std::istream& input,size_t length,
      Emit emit,const Guided* guided,uint64_t requestEpoch,uint64_t requestSequence,uint64_t requestGeneration,
      uint32_t firstRow,GuidedResults* guidedResults,GuidedReceipt* guidedReceipt) {
    using namespace integration::caf_ring_trial;
    using namespace integration::coherent_gpu;
    namespace prec=integration::caf_ring_trial::precision;
    const auto arithmetic=guided?prec::requested():prec::Mode::native64;
    require(arithmetic==prec::Mode::native64?ctx_.cafRingStrictFloat64:ctx_.cafRingPortableFloat32,
            "CAF request arithmetic unavailable on this device");
    caf_scratch_clock::Scope allocationClock(guided && profileScratch_,"tile",requestSequence,firstRow);
    require(submitted_+guidedSubmitted_<95 && sequence>=2 && sequence<=20 && copies_>=2,"CAF causal input not ready");
    const auto requestStarted=std::chrono::steady_clock::now();
    Header h{};read(input,&h,1);
    require(h.magic==Header{}.magic && (h.version==1 || (h.version==2 && guided)) && h.rowCount==rows && h.columnCount==columns &&
            h.channelCount==channels && (h.ageCount==2 || h.ageCount==4 || h.ageCount==8) && h.firstRow<rows && h.sourceRows>0 && h.sourceRows<=rows-h.firstRow &&
            h.sequence>=h.ageCount && h.sequence<=sequence && h.profiles>0 && h.profiles<=9216 && h.points>0 && h.points<=881132 && h.weights>0 && h.weights<65536 && h.epoch,
            "CAF fixture header mismatch");
    const bool packed=h.version==2;
    const uint64_t fileBytes=guided_wire::prefixBytes(h);
    require(length==fileBytes,"CAF fixture length mismatch");
    std::array<uint32_t,ages> slots{};
    for(uint32_t age=0;age<h.ageCount;++age) {
      const auto& a=h.history[age];
      require(a.epoch==h.epoch && a.generation==h.history[0].generation && a.generation && (!h.firstRow ? a.seal!=0 : true) &&
              a.endSample>a.firstSample && a.sequence==h.sequence-age &&
              (!age || a.endSample==h.history[age-1].firstSample), "CAF fixture age discontinuity");
      slots[age]=index_.resolve(epoch,h.sequence-age,a.nativeDigest);
    }
    const uint64_t metaBytes=(uint64_t(h.profiles)*projectionProfileWords+uint64_t(h.points)*(packed?1:projectionPointWords))*4,
                   weightBytes=uint64_t(h.weights)*16, outBytes=uint64_t(h.points)*sizeof(R::ProjectionCell);
    boundedBuffers(metaBytes,weightBytes,outBytes);
    const auto host=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const auto prefer=VK_MEMORY_PROPERTY_HOST_CACHED_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const uint64_t sampleBytes=guided?uint64_t(guided->geometry.sampleCount)*16:0;
    const uint64_t rowBytes=guided?uint64_t(guided->geometry.rows.size())*sizeof(integration::resident_guided::Row):0;
    const CafScratchWorkspace::Sizes roleSizes{weightBytes,weightBytes,sampleBytes,rowBytes,8,8};
    CafScratchWorkspace::Loan scratchLoan(scratch_,ctx_,roleSizes,h.epoch,h.sequence,
        h.history[0].generation,reuseScratch_ && guided);
    Buffer meta(ctx_,metaBytes,host,prefer);
    CafScratchBinding hostWeightBinding;
    hostWeightBinding.bind(&scratchLoan,CafScratchWorkspace::hostWeights,ctx_,weightBytes,host,prefer);
    Buffer& weights=*hostWeightBinding.get();
    auto* words=static_cast<uint32_t*>(meta.mapped);std::memset(words,0,metaBytes);
    std::vector<R::ProjectionProfile> profiles(h.profiles);read(input,profiles.data(),profiles.size());
    const uint64_t ageStride=uint64_t(h.sourceRows)*channels*columns;
    for(size_t i=0;i<profiles.size();++i) {
      const auto& q=profiles[i];auto* m=words+i*projectionProfileWords;
      require(q.source<ageStride*h.ageCount && (q.source%ageStride)%(channels*columns)==0 &&
              q.channelStride==columns && (q.taps==0 || q.taps==16) && !q.reserved,"CAF fixture profile out of range");
      const uint32_t age=uint32_t(q.source/ageStride),row=uint32_t(q.source%ageStride/(channels*columns));
      m[0]=uint32_t(historyLayout_==Layout::native?
        nativeIndex(slots[age],0,h.firstRow+row,0,channels,rows,columns):
        wide_history::planeIndex(slots[age],h.firstRow+row,0,0,rows,channels,columns));
      m[1]=historyLayout_==Layout::native?frameCells:columns;m[2]=q.taps;m[3]=uint32_t(q.first);
      if(q.taps) for(uint32_t t=0;t<16;++t){put(m,8+t*4,q.coefficients[t].real());put(m,10+t*4,q.coefficients[t].imag());}
    }
    const uint32_t pointBase=h.profiles*projectionProfileWords;
    const auto validPoint=[&](uint32_t profile,uint32_t column,uint32_t weightBase) {
      require(profile<profiles.size() && column<columns && h.weights>=channels &&
              weightBase<=h.weights-channels,"CAF projection point exceeds geometry");
      const auto& q=profiles[profile];
      if(q.taps)require(int64_t(column)+q.first>=0 && int64_t(column)+q.first+15<columns,
                        "CAF projection FIR exceeds source");
    };
    if(packed) {
      std::vector<std::array<uint32_t,4>> phases(h.profiles);
      read(input,phases.data(),phases.size());
      for(size_t i=0;i<phases.size();++i)
        std::memcpy(words+i*projectionProfileWords+4,phases[i].data(),16);
      read(input,words+pointBase,h.points);
      for(uint32_t i=0;i<h.points;++i) {
        const uint32_t word=words[pointBase+i];
        validPoint(word&0x3fffu,(word>>14u)&511u,word>>23u);
      }
    } else {
      std::array<R::ProjectionPoint,256> batch{};
      for(uint32_t base=0;base<h.points;){
        const uint32_t count=std::min<uint32_t>(batch.size(),h.points-base);read(input,batch.data(),count);
        for(uint32_t j=0;j<count;++j){
          const auto& v=batch[j];require(!v.reserved,"CAF projection reserved words");
          validPoint(v.profile,v.column,v.weightBase);
          auto* m=words+pointBase+(base+j)*projectionPointWords;
          m[0]=v.profile;m[1]=v.column;m[2]=v.weightBase;put(m,4,v.phase.real());put(m,6,v.phase.imag());
        }
        base+=count;
      }
    }
    read(input,static_cast<std::complex<double>*>(weights.mapped),h.weights);
    if(arithmetic!=prec::Mode::native64){
      require(packed && historyLayout_!=Layout::planar64,
              "Requested reduced precision requires packed metadata, native or transposed binary32 history and RTE/sign32");
      prec::encode(words,profiles,weights.mapped,h.weights,arithmetic);
    }
    meta.flush(0,metaBytes);weights.flush(0,weightBytes);
    struct Push {uint32_t count,channels,pointBase,weightBase,nativeRows;};
    if(guided) {
      require(guidedResults && guidedReceipt && h.epoch==requestEpoch && h.sequence==requestSequence &&
              h.history[0].generation==requestGeneration && requestGeneration &&
              guided->geometry.columns==columns && guided->geometry.logicalPoints==h.points &&
              firstRow>=h.firstRow && firstRow<=rows && guided->geometry.rowCount<=rows-firstRow &&
              firstRow+guided->geometry.rowCount<=h.firstRow+h.sourceRows &&
              (guided->geometry.bankMask>>(h.ageCount==8?2:(h.ageCount==4?1:0)))==1 &&
              input.peek()==std::char_traits<char>::eof(),"CAF resident reduction tile identity differs");
      const auto device=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      Buffer localMeta(ctx_,metaBytes,device);
      CafScratchBinding deviceWeightBinding;
      deviceWeightBinding.bind(&scratchLoan,CafScratchWorkspace::deviceWeights,ctx_,weightBytes,device);
      Buffer projected(ctx_,outBytes,device);
      CafScratchBinding sampleBinding;
      sampleBinding.bind(&scratchLoan,CafScratchWorkspace::guidedSamples,ctx_,sampleBytes,device);
      Buffer& localWeights=*deviceWeightBinding.get();
      Buffer& samples=*sampleBinding.get();
      std::vector<Buffer*> bindings{&localMeta,&localWeights,&projected,ring_.get()};bindHistory(bindings);
      const char* realOption=std::getenv("VECTORWARP_CAF_RING_REAL_FIR");
      const bool realOnly=arithmetic==prec::Mode::native64 && packed && realOption && !std::strcmp(realOption,"1")
                         && integration::caf_ring_trial::real_fir::supports(profiles);
      auto& kernel=realOnly?realProjectionKernel_:arithmetic==prec::Mode::native32?singleProjectionKernel_:
          (arithmetic==prec::Mode::pair32?pairProjectionKernel_:(packed?packedProjectionKernel_:projectionKernel_));
      if(!kernel) {
        std::string source=arithmetic==prec::Mode::native64?
          integration::caf_ring_trial::shader(packed,historyLayout_==Layout::planar64):
          prec::source(arithmetic==prec::Mode::pair32);
        if(realOnly)source=integration::caf_ring_trial::real_fir::specialize(std::move(source));
        kernel=std::make_unique<Kernel>(ctx_,source.c_str(),bindings,sizeof(Push));
      } else kernel->bindBuffers(bindings);
      const char* setting=std::getenv("VECTORWARP_CAF_RING_GUIDED_AUDIT");
      const bool audit=setting && !std::strcmp(setting,"1");
      const char* numericWitness=std::getenv("VECTORWARP_CAF_RING_PRECISION_WITNESS");
      const bool sparseWitness=!audit && numericWitness && !std::strcmp(numericWitness,"1");
      const uint32_t witnessCount=std::min(129u,h.points);
      const uint64_t witnessBytes=uint64_t(witnessCount)*sizeof(R::ProjectionCell);
      std::array<VkBufferCopy,129> witnessRanges{};
      std::unique_ptr<Buffer> projectedProof,guidedProof;
      if(sparseWitness) {
        projectedProof=std::make_unique<Buffer>(ctx_,witnessBytes,host,prefer);
        for(uint32_t i=0;i<witnessCount;++i) {
          const uint64_t pos=witnessCount==1?0:uint64_t(h.points-1)*i/(witnessCount-1);
          witnessRanges[i]={pos*sizeof(R::ProjectionCell),uint64_t(i)*sizeof(R::ProjectionCell),sizeof(R::ProjectionCell)};
        }
      }
      if(audit) {
        projectedProof=std::make_unique<Buffer>(ctx_,projected.bytes,host,prefer);
        guidedProof=std::make_unique<Buffer>(ctx_,samples.bytes,host,prefer);
      }
      GuidedResults provisional;
      GuidedReceipt actual;
      const bool accepted=guidedConsumer_.run(*guided,samples,
        [&](const auto& tx,Buffer& op1Meta,auto upload,auto reduce) {
          ProducerGuidedScatter::Transaction scatter(guidedScatter_,tx,projected,samples,op1Meta,&scratchLoan);
          const auto beforeSubmit=integration::caf_ring_trial::guided_wire::stageNs();
          submit([&](VkCommandBuffer cb) {
            timestamps_.begin(cb);gpu_resident::hostWrite(cb);upload(cb);
            const VkBufferCopy metaCopy{0,0,metaBytes},weightCopy{0,0,weightBytes};
            vkCmdCopyBuffer(cb,meta.handle,localMeta.handle,1,&metaCopy);
            vkCmdCopyBuffer(cb,weights.handle,localWeights.handle,1,&weightCopy);
            barrier(cb);timestamps_.boundary(cb,1,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            kernel->appendWide(cb,Push{h.points,channels,packed?(pointBase|0x80000000u):pointBase,0,historyLayout_==Layout::native?rows:1u},h.points);
            timestamps_.boundary(cb,2,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT);
            scatter.append(cb);timestamps_.boundary(cb,3,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            reduce(cb);
            if(sparseWitness) {
              barrier(cb);
              vkCmdCopyBuffer(cb,projected.handle,projectedProof->handle,witnessCount,witnessRanges.data());
              gpu_resident::hostRead(cb);
            }
            if(audit) {
              barrier(cb);
              const VkBufferCopy p{0,0,projected.bytes},g{0,0,samples.bytes};
              vkCmdCopyBuffer(cb,projected.handle,projectedProof->handle,1,&p);
              vkCmdCopyBuffer(cb,samples.handle,guidedProof->handle,1,&g);
              gpu_resident::hostRead(cb);
            }
          },"CAF resident projection and reduction");
          const auto afterFence=integration::caf_ring_trial::guided_wire::stageNs();
          timestamps_.reportGraph(h.sequence,firstRow);
          if(beforeSubmit)std::fprintf(stderr,"caf_guided_fence_clock seq=%llu first=%u submit_begin=%llu fence_end=%llu\n",
            (unsigned long long)h.sequence,firstRow,(unsigned long long)beforeSubmit,(unsigned long long)afterFence);
          actual.rowUpload=scatter.rowUploadBytes();actual.statusReadback=8;
          actual.scatterControlAllocation=scatter.controlAllocationBytes();
          return scatter.acceptedAfterFence();
        },provisional,actual.reduction,[&](VkCommandBuffer cb,uint32_t index){
          timestamps_.boundary(cb,index,VK_PIPELINE_STAGE_TRANSFER_BIT);
        });
      require(accepted,"CAF resident projection or bank requires canonical repair");
      if(actual.reduction.metadataAuditBytes)
        std::fprintf(stderr,"caf_guided_metadata_audit seq=%llu first=%u bytes=%llu sha=%s\n",
          (unsigned long long)h.sequence,firstRow,(unsigned long long)actual.reduction.metadataAuditBytes,
          actual.reduction.metadataAuditSha.c_str());
      actual.projectedBytes=outBytes;actual.projectedAllocation=projected.allocationBytes;
      actual.projectionMetadataUpload=metaBytes;actual.projectionWeightUpload=weightBytes;
      actual.projectedReadback=0;actual.guidedUpload=actual.reduction.sampleUpload;
      actual.projectionHeap=projected.heap;actual.guidedHeap=samples.heap;
      actual.sourceEpoch=h.epoch;actual.sequence=h.sequence;actual.sourceGeneration=requestGeneration;
      actual.firstRow=firstRow;actual.rows=guided->geometry.rowCount;actual.points=h.points;
      actual.mask=guided->geometry.bankMask;
      if(sparseWitness) {
        actual.auditProjectedReadback=witnessBytes;
        projectedProof->invalidate(0,witnessBytes);
        integration::caf_ring_trial::precision::sampleWords(h.sequence,firstRow,h.points,projectedProof->mapped,true);
        std::fprintf(stderr,"caf_precision_sample_copy seq=%llu first=%u count=%u bytes=%llu\n",
          (unsigned long long)h.sequence,firstRow,witnessCount,(unsigned long long)witnessBytes);
      }
      if(audit) {
        actual.auditProjectedReadback=projected.bytes;actual.auditGuidedReadback=samples.bytes;
        projectedProof->invalidate(0,projected.bytes);guidedProof->invalidate(0,samples.bytes);
        integration::caf_ring_trial::precision::sampleWords(h.sequence,firstRow,h.points,projectedProof->mapped);
        Sha256 projectedSha;projectedSha.update(projectedProof->mapped,projected.bytes);
        std::fprintf(stderr,"caf_guided_op4_audit seq=%llu first=%u rows=%u points=%u bytes=%llu sha256=%s\n",
          (unsigned long long)h.sequence,firstRow,actual.rows,h.points,
          (unsigned long long)projected.bytes,projectedSha.finish().c_str());
        for(const auto& b:guided->dispatch.banks) {
          const auto& bank=guided->geometry.banks[b.slot];
          const uint64_t bytes=uint64_t(bank.sampleCount)*16;
          const auto* p=static_cast<const uint8_t*>(guidedProof->mapped)+uint64_t(bank.sampleBase)*16;
          Sha256 sampleSha;sampleSha.update(p,bytes);
          std::fprintf(stderr,"caf_guided_sample_audit seq=%llu first=%u rows=%u depth=%u bytes=%llu sha256=%s\n",
            (unsigned long long)h.sequence,firstRow,actual.rows,bank.depth,
            (unsigned long long)bytes,sampleSha.finish().c_str());
        }
      }
      actual.sourceVerificationBytes=sourceChecked_-verifiedReported_;
      *guidedResults=std::move(provisional);*guidedReceipt=actual;
      if(realOnly){++realTiles_;realPoints_+=h.points;}
      ++precisionTiles_[unsigned(arithmetic)];precisionPoints_[unsigned(arithmetic)]+=h.points;
      // Every overwrite, fence, status, result expansion and public assignment has succeeded.
      scratchLoan.finish(firstRow+actual.rows<rows);
      verifiedReported_=sourceChecked_;++guidedSubmitted_;++guidedFormats_[packed];guidedFormatPoints_[packed]+=h.points;return;
    }
    Buffer out(ctx_,outBytes,host,prefer);
    const std::array<Buffer*,3> hostBuffers{&meta,&weights,&out};
    std::array<std::unique_ptr<Buffer>,3> staged{};
    uint32_t stagedMask=0;
    for(uint32_t role=0;role<hostBuffers.size();++role){
      const uint32_t flag=1u<<role;
      if(!(requestedStages_&flag))continue;
      // Each Buffer applies the device and heap allocation ledger before use.
      // Partial admission keeps previously admitted roles and the mapped fallback.
      try{
        auto device=std::make_unique<Buffer>(ctx_,hostBuffers[role]->bytes,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if(device->heap==hostBuffers[role]->heap)continue;
        staged[role]=std::move(device);stagedMask|=flag;
      }catch(const std::exception& error){
        std::fprintf(stderr,"caf_ring_role_refused seq=%llu role=%u reason=%s\n",
            (unsigned long long)h.sequence,role,error.what());
      }
    }
    std::vector<Buffer*> bindings{staged[0]?staged[0].get():&meta,
      staged[1]?staged[1].get():&weights,staged[2]?staged[2].get():&out,ring_.get()};bindHistory(bindings);
    if(!projectionKernel_){
      const auto source=integration::caf_ring_trial::shader(false,historyLayout_==Layout::planar64);
      projectionKernel_=std::make_unique<Kernel>(ctx_,source.c_str(),bindings,sizeof(Push));
    }else{
      projectionKernel_->bindBuffers(bindings);
    }
    const auto beforeSubmit=std::chrono::steady_clock::now();
    submit([&](VkCommandBuffer cb){
      timestamps_.begin(cb);gpu_resident::hostWrite(cb);
      const auto copy=[&](const Buffer& src,const Buffer& dst){
        const VkBufferCopy region{0,0,src.bytes};vkCmdCopyBuffer(cb,src.handle,dst.handle,1,&region);
      };
      if(staged[0])copy(meta,*staged[0]);
      if(staged[1])copy(weights,*staged[1]);
      barrier(cb); // includes transfer writes and the producer's sealed history
      timestamps_.boundary(cb,1,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      projectionKernel_->appendWide(cb,Push{h.points,channels,pointBase,0,historyLayout_==Layout::native?rows:1u},h.points);
      timestamps_.boundary(cb,2,VK_PIPELINE_STAGE_TRANSFER_BIT);
      if(staged[2]){barrier(cb);copy(*staged[2],out);}
      gpu_resident::hostRead(cb);timestamps_.boundary(cb,3,0);
    },"CAF producer history tile");
    const auto afterFence=std::chrono::steady_clock::now();
    timestamps_.report(h.sequence,h.points,stagedMask);out.invalidate(0,outBytes);
    const auto* observed=static_cast<const uint8_t*>(out.mapped);
    require(input.peek()==std::char_traits<char>::eof(),"CAF dynamic descriptor trailing bytes");
    uint64_t used,limit,localLimit,localUsed=0;
    const auto memory=memoryProperties(ctx_.candidate.physical);
    {std::lock_guard<std::mutex> lock(allocationsMutex);
      const auto& a=deviceAllocations.at(ctx_.device);
      used=a.budget.deviceUsed();limit=a.budget.deviceLimit();localLimit=a.budget.heapLimit(ring_->heap);
      for(const auto& entry:a.allocations)if(memory.types.at(entry.second.type).heap==ring_->heap)localUsed+=entry.second.bytes;
    }
    require(used<=limit && localUsed<=localLimit,"CAF aggregate allocator ceiling exceeded");
    if(!integration::caf_ring_trial::timingArm())std::fprintf(stderr,"caf_ring_allocation used=%llu limit=%llu local_used=%llu local_limit=%llu mapped_scratch=%llu\n",
       (unsigned long long)used,(unsigned long long)limit,(unsigned long long)localUsed,(unsigned long long)localLimit,
       (unsigned long long)(meta.allocationBytes+weights.allocationBytes+out.allocationBytes));
    if(!integration::caf_ring_trial::timingArm())std::fprintf(stderr,"caf_ring_descriptor_storage seq=%llu points=%u requested=%u staged=%u host_heaps=%u,%u,%u kernel_heaps=%u,%u,%u kernel_flags=%u,%u,%u kernel_alloc=%llu,%llu,%llu copy_bytes=%llu,%llu,%llu source_copy=0\n",
       (unsigned long long)h.sequence,h.points,requestedStages_,stagedMask,meta.heap,weights.heap,out.heap,
       bindings[0]->heap,bindings[1]->heap,bindings[2]->heap,bindings[0]->properties,bindings[1]->properties,bindings[2]->properties,
       (unsigned long long)bindings[0]->allocationBytes,(unsigned long long)bindings[1]->allocationBytes,(unsigned long long)bindings[2]->allocationBytes,
       (unsigned long long)(staged[0]?metaBytes:0),(unsigned long long)(staged[1]?weightBytes:0),(unsigned long long)(staged[2]?outBytes:0));
    emit(observed,size_t(outBytes),sourceChecked_-verifiedReported_);
    const auto afterResponse=std::chrono::steady_clock::now();
    const auto elapsed=[](auto a,auto b){return std::chrono::duration<double,std::milli>(b-a).count();};
    if(!integration::caf_ring_trial::timingArm())std::fprintf(stderr,"caf_ring_producer_stage seq=%llu points=%u meta_heap=%u weight_heap=%u out_heap=%u meta_flags=%u weight_flags=%u out_flags=%u meta_alloc=%llu weight_alloc=%llu out_alloc=%llu format_ms=%.6f submit_fence_ms=%.6f return_ms=%.6f\n",
       (unsigned long long)h.sequence,h.points,meta.heap,weights.heap,out.heap,(unsigned)meta.properties,(unsigned)weights.properties,(unsigned)out.properties,
       (unsigned long long)meta.allocationBytes,(unsigned long long)weights.allocationBytes,(unsigned long long)out.allocationBytes,
       elapsed(requestStarted,beforeSubmit),elapsed(beforeSubmit,afterFence),elapsed(afterFence,afterResponse));
    pointCount_+=h.points;++stageCounts_[stagedMask];
    uint64_t hostScratch=0,localScratch=0;
    for(uint32_t role=0;role<3;++role){
      hostScratch+=hostBuffers[role]->allocationBytes;
      if(staged[role]){localScratch+=staged[role]->allocationBytes;transferBytes_[role]+=staged[role]->bytes;}
      finalRoles_[role]={hostBuffers[role]->heap,bindings[role]->heap,bindings[role]->properties};
    }
    peakHostScratch_=std::max(peakHostScratch_,hostScratch);
    peakLocalScratch_=std::max(peakLocalScratch_,localScratch);peakDeviceUse_=std::max(peakDeviceUse_,used);
    verifiedReported_=sourceChecked_;++submitted_;
    if(!integration::caf_ring_trial::timingArm())std::fprintf(stderr,"caf_ring_current_dispatch producer_epoch=%llu producer_seq=%llu requested_seq=%llu reference_epoch=%llu ages=%u committed_copies=%u ring_bytes=%llu ring_alloc=%llu heap=%u flags=%u d2d_bytes=%llu input_source_bytes=0 metadata_bytes=%llu weight_bytes=%llu result_bytes=%llu emitted_cells=%u\n",
      (unsigned long long)epoch,(unsigned long long)sequence,(unsigned long long)h.sequence,(unsigned long long)h.epoch,h.ageCount,copies_,
      (unsigned long long)retainedBytes(),(unsigned long long)(ring_->allocationBytes+(imaginaryHistory_?imaginaryHistory_->allocationBytes:0)),ring_->heap,ring_->properties,
      (unsigned long long)copied_,(unsigned long long)metaBytes,(unsigned long long)weightBytes,(unsigned long long)outBytes,h.points);
  }
public:
  ~CafRingTileProof(){
    releaseIdleScratch();
    if(reuseScratch_) {
      const auto& h=scratch_.hits();const auto& m=scratch_.misses();
      std::fprintf(stderr,"caf_scratch_roles hits=%llu,%llu,%llu,%llu,%llu,%llu fresh=%llu,%llu,%llu,%llu,%llu,%llu\n",
        (unsigned long long)h[0],(unsigned long long)h[1],(unsigned long long)h[2],
        (unsigned long long)h[3],(unsigned long long)h[4],(unsigned long long)h[5],
        (unsigned long long)m[0],(unsigned long long)m[1],(unsigned long long)m[2],
        (unsigned long long)m[3],(unsigned long long)m[4],(unsigned long long)m[5]);
    }
    reportTotals();
    if(copies_)std::fprintf(stderr,
      "caf_history_storage layout=%s frames=%u retained=%llu native_d2d=%llu transformed_read=%llu transformed_write=%llu audit_readback=%llu\n",
      integration::caf_ring_trial::wide_history::name(historyLayout_),copies_,(unsigned long long)retainedBytes(),
      (unsigned long long)copied_,(unsigned long long)historyRead_,(unsigned long long)historyWrite_,(unsigned long long)historyAudit_);
    if(guidedSubmitted_)std::fprintf(stderr,"caf_guided_real_fir tiles=%u points=%llu original_tiles=%u\n",
        realTiles_,(unsigned long long)realPoints_,guidedSubmitted_-realTiles_);
    if(guidedSubmitted_)std::fprintf(stderr,"caf_guided_precision fp64_tiles=%u fp32_tiles=%u pair32_tiles=%u fp64_points=%llu fp32_points=%llu pair32_points=%llu\n",
     precisionTiles_[0],precisionTiles_[1],precisionTiles_[2],(unsigned long long)precisionPoints_[0],
     (unsigned long long)precisionPoints_[1],(unsigned long long)precisionPoints_[2]);
    if(guidedSubmitted_)std::fprintf(stderr,"caf_guided_point_formats raw_tiles=%u packed_tiles=%u raw_points=%llu packed_points=%llu\n",
      guidedFormats_[0],guidedFormats_[1],(unsigned long long)guidedFormatPoints_[0],
      (unsigned long long)guidedFormatPoints_[1]);
  }
  void releaseIdleScratch() noexcept {
    caf_scratch_clock::Scope timing(profileScratch_,"release_idle",0,0);
    scratch_.clearIdle();
  }
  uint64_t retainedBytes() const {return ring_->bytes+(imaginaryHistory_?imaginaryHistory_->bytes:0);}
  explicit CafRingTileProof(Context& ctx,::blah2::caf_source_hash::Function sourceHash=nullptr)
      :ctx_(ctx),requestedStages_(requestedStages(ctx)),guidedConsumer_(ctx),guidedScatter_(ctx),timestamps_(ctx),sourceHash_(sourceHash){
    namespace prec=integration::caf_ring_trial::precision;
    const auto arithmetic=prec::requested();
    require(arithmetic==prec::Mode::native64?ctx_.cafRingStrictFloat64:ctx_.cafRingPortableFloat32,
            "CAF selected projection arithmetic unavailable on this device");
    boundedBuffers(1,1,1);
    ring_=std::make_unique<Buffer>(ctx_,frameBytes*integration::caf_ring_trial::retainedCafFrames,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    require(!ring_->mapped && (ring_->properties&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),"CAF ring not in device-local memory");
  }
  void observe(uint64_t epoch,uint64_t sequence,Buffer& source,const void* ordinary,size_t bytes){
    releaseIdleScratch();
    require(sequence>=1 && sequence<=20 && source.bytes==frameBytes && ordinary && bytes==frameBytes,
            "CAF producer geometry or transaction differs");
    const auto hashed=integration::caf_ring_trial::checkedSourceHash(ordinary,bytes,sourceHash_);
    sourceDigestCounts_.add(bytes,hashed);sourceChecked_+=bytes+hashed.bytesOfferedToFailedProvider;
    const auto& hash=hashed.digest;const auto slot=index_.destination(epoch,sequence);
    recordHistory(sequence,slot,source,ordinary);
    index_.seal(epoch,sequence,hash);++copies_;

  }
};
