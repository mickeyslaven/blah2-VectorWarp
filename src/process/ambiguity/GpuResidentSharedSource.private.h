// Included by GpuResidentProcess.cpp inside blah2::resident. Raw samples use one
// bounded shared input. SCM_RIGHTS attaches private control/mapping descriptors
// only; Vulkan resources stay in this one process and logical device.
namespace shared_source {
constexpr uint32_t magic=0x56575331;
constexpr size_t header=sharedSourceHeaderBytes;
// The ready message's count is a capability mask. Older workers send zero.
constexpr uint32_t roleBindingCapability=1u;
enum class Command:uint32_t{ready=1,join=2,push=3,reset=4,quit=5,bindRoles=6};
struct Message {
 uint32_t tag=magic; Command command=Command::ready;
 uint64_t sequence=0,first=0,epoch=0;
 uint32_t count=0,lane=0;
};
static_assert(sizeof(Message)==40);
using Fds=std::array<int,2>;
void send(int fd,const Message& m,const Fds* rights=nullptr){
 char control[CMSG_SPACE(2*sizeof(int))]{};
 iovec iov{const_cast<Message*>(&m),sizeof(m)};
 msghdr msg{};msg.msg_iov=&iov;msg.msg_iovlen=1;
 if(rights){msg.msg_control=control;msg.msg_controllen=sizeof(control);
  auto* c=CMSG_FIRSTHDR(&msg);c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;
  c->cmsg_len=CMSG_LEN(sizeof(Fds));std::memcpy(CMSG_DATA(c),rights->data(),sizeof(Fds));}
 ssize_t n;do{n=sendmsg(fd,&msg,MSG_NOSIGNAL);}while(n<0&&errno==EINTR);
 wire::require(n==ssize_t(sizeof(m)),"Shared source control write incomplete");
}
Message receive(int fd,Clock::time_point deadline,Fds* rights=nullptr){
 Message m{};char control[CMSG_SPACE(2*sizeof(int))]{};
 iovec iov{&m,sizeof(m)};msghdr msg{};msg.msg_iov=&iov;msg.msg_iovlen=1;
 msg.msg_control=control;msg.msg_controllen=sizeof(control);
 gpu_receive_deadline::waitReadable(fd,deadline,"Shared source control deadline");
 ssize_t n;do{n=recvmsg(fd,&msg,0);}while(n<0&&errno==EINTR);
 wire::require(n>0,"Shared source worker disconnected");
 Fds received{-1,-1};
 try{
  auto* c=CMSG_FIRSTHDR(&msg);
  if(c){
   wire::require(c->cmsg_level==SOL_SOCKET&&c->cmsg_type==SCM_RIGHTS&&c->cmsg_len==CMSG_LEN(sizeof(Fds)),"Shared source descriptors invalid");
   std::memcpy(received.data(),CMSG_DATA(c),sizeof(received));
   wire::require(rights&&!CMSG_NXTHDR(&msg,c),"Unexpected shared source descriptors");
  }
  wire::require(!(msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC)),"Truncated shared source command");
  while(size_t(n)<sizeof(m)){
   gpu_receive_deadline::waitReadable(fd,deadline,"Shared source incomplete command");
   const ssize_t count=recv(fd,reinterpret_cast<char*>(&m)+n,sizeof(m)-size_t(n),0);
   if(count<0&&errno==EINTR)continue;
   wire::require(count>0,"Short shared source command");n+=count;
  }
  wire::require(m.tag==magic,"Shared source command schema mismatch");
  if(rights)*rights=received;
  return m;
 }catch(...){for(int x:received)if(x>=0)close(x);throw;}
}
size_t rawOffset(const wideband_gpu::Config& c){return sharedSourceRawOffset(c);}
size_t mappingSize(const wideband_gpu::Config& c){return sharedSourceMappingBytes(c);}
void initialize(Bytes bytes,const wideband_gpu::Config& c,const std::string& device){
 wire::require(device.size()<216&&!device.empty()&&c.lanes.size()<=wideband_gpu::maxLanes,"Invalid shared source setup");
 wire::Writer w{bytes};w.u32(0,magic);w.u32(4,c.inputRateHz);w.u32(8,c.channels);
 w.u32(12,c.maxInputSamples);w.u32(16,uint32_t(c.lanes.size()));w.u32(20,uint32_t(device.size()));
 w.copy(24,device.data(),device.size());
 size_t taps=header;
 for(size_t i=0;i<c.lanes.size();++i){
  const auto a=240+24*i;const auto& l=c.lanes[i];w.u64(a,l.frequencyHz);w.u32(a+8,l.decimation);
  w.u32(a+12,uint32_t(l.taps.size()));w.f64(a+16,l.centerOffsetHz);
  for(double t:l.taps){w.f64(taps,t);taps+=8;}
 }
}
wideband_gpu::Config decode(ConstBytes b,std::string& device){
 wire::Reader r{b};wire::require(r.u32(0)==magic,"Shared source setup identity mismatch");
 wideband_gpu::Config c{r.u32(4),r.u32(8),r.u32(12),{}};
 const uint32_t lanes=r.u32(16),length=r.u32(20);
 wire::require(lanes&&lanes<=wideband_gpu::maxLanes&&length&&length<216,"Shared source setup dimensions invalid");
 r.range(24,length);device.assign(reinterpret_cast<const char*>(b.data+24),length);
 wire::require(device.find('\0')==std::string::npos,"Shared source device name invalid");
 r.zeros(24+length,216-length);r.zeros(240+lanes*24,header-(240+lanes*24));
 size_t at=header;
 for(unsigned i=0;i<lanes;++i){const size_t a=240+i*24;const uint32_t n=r.u32(a+12);
  wire::require(n&&n<=wideband_gpu::maxFilterTaps,"Shared source filter extent invalid");
  wideband_gpu::LaneConfig l{r.u64(a),r.u32(a+8),r.f64(a+16),{}};
  r.range(at,n*8);l.taps.reserve(n);for(uint32_t k=0;k<n;++k){l.taps.push_back(r.f64(at));at+=8;}
  c.lanes.push_back(std::move(l));}
 wire::require(mappingSize(c)==b.size,"Shared source raw mapping size mismatch");
 r.zeros(at,rawOffset(c)-at);return c;
}
class CopyPool {
public:
 struct Slice { uint8_t* dst; const uint8_t* src; size_t len; };
 CopyPool(){
  pthread_mutex_init(&mutex_,nullptr);
  pthread_cond_init(&workCv_,nullptr);
  pthread_cond_init(&doneCv_,nullptr);
 }
 CopyPool(const CopyPool&)=delete;
 CopyPool& operator=(const CopyPool&)=delete;
 ~CopyPool(){
  pthread_mutex_lock(&mutex_);
  stop_=true;
  pthread_cond_broadcast(&workCv_);
  pthread_mutex_unlock(&mutex_);
  for(auto& t:threads_)if(t.joinable())t.join();
  pthread_cond_destroy(&doneCv_);
  pthread_cond_destroy(&workCv_);
  pthread_mutex_destroy(&mutex_);
 }
 void run(const Slice* slices,size_t count){
  if(!count)return;
  if(count==1){std::memcpy(slices[0].dst,slices[0].src,slices[0].len);return;}
  const size_t hw=std::max<size_t>(1u,std::thread::hardware_concurrency());
  const size_t want=std::min(count-1,std::min<size_t>(hw>1?hw-1:1,7u));
  if(threads_.size()<want){
   threads_.reserve(want);
   while(threads_.size()<want)threads_.emplace_back(&CopyPool::workerLoop,this,epoch_);
  }
  pthread_mutex_lock(&mutex_);
  slices_=slices;count_=count;
  next_.store(1,std::memory_order_relaxed);
  remaining_=threads_.size();
  ++epoch_;
  pthread_cond_broadcast(&workCv_);
  pthread_mutex_unlock(&mutex_);
  std::memcpy(slices[0].dst,slices[0].src,slices[0].len);
  for(;;){
   const size_t idx=next_.fetch_add(1,std::memory_order_relaxed);
   if(idx>=count)break;
   std::memcpy(slices[idx].dst,slices[idx].src,slices[idx].len);
  }
  pthread_mutex_lock(&mutex_);
  while(remaining_!=0)pthread_cond_wait(&doneCv_,&mutex_);
  pthread_mutex_unlock(&mutex_);
 }
private:
 pthread_mutex_t mutex_{};
 pthread_cond_t workCv_{},doneCv_{};
 std::vector<std::thread> threads_;
 const Slice* slices_=nullptr;
 size_t count_=0,remaining_=0;
 std::atomic<size_t> next_{0};
 uint64_t epoch_=0;
 bool stop_=false;
 void workerLoop(uint64_t seen){
  for(;;){
   pthread_mutex_lock(&mutex_);
   while(!stop_&&epoch_==seen)pthread_cond_wait(&workCv_,&mutex_);
   if(stop_){pthread_mutex_unlock(&mutex_);return;}
   seen=epoch_;const Slice* slices=slices_;const size_t count=count_;
   pthread_mutex_unlock(&mutex_);
   for(;;){
    const size_t idx=next_.fetch_add(1,std::memory_order_relaxed);
    if(idx>=count)break;
    std::memcpy(slices[idx].dst,slices[idx].src,slices[idx].len);
   }
   pthread_mutex_lock(&mutex_);
   if(--remaining_==0)pthread_cond_signal(&doneCv_);
   pthread_mutex_unlock(&mutex_);
  }
 }
};
class Group final:public SharedSource{
 wideband_gpu::Plan plan_;GpuProcessOptions options_;
 std::unique_ptr<gpu_worker_transport::Child> child_;
 CopyPool copyPool_;
 std::mutex opMutex_;
 std::shared_ptr<RawSlotControl> leaseControl_;
 uint8_t* mappingBase_=nullptr;
 size_t joined_=0;uint64_t sequence_=0;
 bool started_=false,rawAckPending_=false,inputStarted_=false,roleBinding_=false;
 std::array<bool,wideband_gpu::maxLanes> bound_{};uint64_t epoch_=0,next_=0;
 void invalidateLease(bool close){
  if(!leaseControl_)return;
  std::lock_guard<std::mutex> lock(leaseControl_->mutex);
  leaseControl_->active=false;
  ++leaseControl_->token;
  leaseControl_->samples=0;
  leaseControl_->channels=0;
  if(close){leaseControl_->closed=true;leaseControl_->base=nullptr;}
 }
 void releaseMappingIfIdle(){
  if(!leaseControl_)return;
  std::lock_guard<std::mutex> lock(leaseControl_->mutex);
  if(!leaseControl_->active){
   leaseControl_->base=nullptr;
   leaseControl_->mappingKeepAlive.reset();
  }
 }
 bool hasActiveLease()const{
  if(!leaseControl_)return false;
  std::lock_guard<std::mutex> lock(leaseControl_->mutex);
  return leaseControl_->active;
 }
 void exchange(Message m,const Fds* fds=nullptr,uint64_t* sendNsOut=nullptr,uint64_t* ackWaitNsOut=nullptr,uint64_t* seqOut=nullptr){
  wire::require(child_&&sequence_<UINT64_MAX,"Shared source session unavailable");
  try{
   m.sequence=++sequence_;
   if(seqOut)*seqOut=m.sequence;
   const bool timed=sendNsOut||ackWaitNsOut;
   const uint64_t tSend0=timed?vw_trace::nowNs():0u;
   send(child_->fd(),m,fds);
   const uint64_t tSend1=timed?vw_trace::nowNs():0u;
   const auto ack=receive(child_->fd(),Clock::now()+std::chrono::milliseconds(
     !inputStarted_&&m.command==Command::reset?options_.startupMs:options_.frameMs));
   const uint64_t tAck1=timed?vw_trace::nowNs():0u;
   if(sendNsOut)*sendNsOut=tSend1-tSend0;
   if(ackWaitNsOut)*ackWaitNsOut=tAck1-tSend1;
   wire::require(std::memcmp(&m,&ack,sizeof(m))==0,"Shared source response differs");
  }catch(...){invalidateLease(true);child_->stop();child_.reset();mappingBase_=nullptr;releaseMappingIfIdle();throw;}
 }
public:
 Group(wideband_gpu::Config config,const std::string& device,GpuProcessOptions options)
  :plan_(std::move(config)),options_(std::move(options)),
   leaseControl_(std::make_shared<RawSlotControl>()){
  options_.argument="--resident-source-v1";
  const auto& c=plan_.config();const auto bytes=mappingSize(c);
  child_=std::make_unique<gpu_worker_transport::Child>(gpu_worker_transport::resident,bytes,options_,
   [&](uint8_t* data,uint64_t size){initialize({data,size_t(size)},c,device);},device);
  const auto hello=receive(child_->fd(),Clock::now()+std::chrono::milliseconds(options_.startupMs));
  wire::require(hello.command==Command::ready&&!hello.sequence,"Shared source initialization failed");
  roleBinding_=(hello.count&roleBindingCapability)!=0;
  mappingBase_=child_->data();
  leaseControl_->mappingKeepAlive=child_->detachMapping();
  leaseControl_->base=reinterpret_cast<std::complex<float>*>(mappingBase_+rawOffset(c));
 }
 ~Group()override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  invalidateLease(true);
  if(child_){
   try{
    Message m;m.command=Command::quit;exchange(m);
    if(child_)child_->stop(true);
   }catch(...){
    if(child_)child_->stop();
   }
   child_.reset();
   mappingBase_=nullptr;
   vw_trace::flush("shared_source_parent");
  }
  releaseMappingIfIdle();
 }
 std::unique_ptr<Session> createLane(const Config& c,const GpuProcessOptions& options)override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  wire::require(!hasActiveLease(),"Shared source raw slot currently reserved");
  wire::require(!started_&&joined_<plan_.config().lanes.size()&&c.coherent.deviceSource&&
   c.coherent.sourceLane==joined_,"Shared source lane configuration/order mismatch");
  auto session=std::make_unique<Process>(c,options,[&](int socket,int memory){
   Message m;m.command=Command::join;m.lane=uint32_t(joined_);
   const Fds fds{socket,memory};exchange(m,&fds);});
  ++joined_;return session;
 }
 bool supportsRoleBinding()const noexcept override{return roleBinding_;}
 void bindLaneInputOrder(size_t lane,const std::vector<uint32_t>& physical)override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  const auto& c=plan_.config();
  wire::require(roleBinding_&&!inputStarted_&&!hasActiveLease()&&joined_==c.lanes.size()&&
   lane<joined_&&!bound_[lane]&&physical.size()==c.channels,"Shared source role binding is outside startup");
  Message m;m.command=Command::bindRoles;m.lane=uint32_t(lane);
  uint32_t seen=0;
  for(uint32_t slot=0;slot<c.channels;++slot){
   const uint32_t ch=physical[slot];
   wire::require(ch<c.channels&&!(seen&(1u<<ch)),"Invalid shared source physical channel order");
   seen|=1u<<ch;
   m.count|=ch<<(4u*slot);
  }
  exchange(m);
  bound_[lane]=true;
 }
 RawSlotLease acquireRawSlot(uint32_t samples,uint32_t channels)override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  const auto& c=plan_.config();
  wire::require(child_&&sequence_<UINT64_MAX,"Shared source session unavailable");
  wire::require(joined_==c.lanes.size(),"Shared source lanes not attached");
  wire::require(!rawAckPending_,"Shared source raw push ACK pending");
  wire::require(channels==c.channels&&samples&&samples<=c.maxInputSamples,
   "Shared source raw slot dimensions invalid");
  std::lock_guard<std::mutex> lock(leaseControl_->mutex);
  wire::require(!leaseControl_->closed,"Shared source session closed");
  wire::require(!leaseControl_->active,"Shared source raw slot already reserved");
  auto* base=reinterpret_cast<std::complex<float>*>(mappingBase_+rawOffset(c));
  leaseControl_->active=true;
  const uint64_t tok=++leaseControl_->token;
  leaseControl_->samples=samples;
  leaseControl_->channels=channels;
  leaseControl_->base=base;
  return makeRawSlotLease(leaseControl_,leaseControl_->mappingKeepAlive,tok,base,samples,channels);
 }
 wideband_gpu::Dispatch commitRawSlot(RawSlotLease&& lease,uint64_t first,uint64_t epoch)override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  const bool traceOn=vw_trace::enabled();
  const uint64_t tStart=traceOn?vw_trace::nowNs():0u;
  wire::require(rawSlotLeaseControl(lease)==leaseControl_,"Shared source raw slot ownership mismatch");
  uint32_t expectedSamples=0,expectedChannels=0;
  std::complex<float>* expectedBase=nullptr;
  {
   std::lock_guard<std::mutex> lock(leaseControl_->mutex);
   wire::require(!leaseControl_->closed&&leaseControl_->active&&
    rawSlotLeaseToken(lease)==leaseControl_->token,
    "Shared source raw slot lease invalid or expired");
   expectedSamples=leaseControl_->samples;
   expectedChannels=leaseControl_->channels;
   expectedBase=leaseControl_->base;
  }
  RawSlotLease consumed(std::move(lease));
  wire::require(consumed.maxSamples==expectedSamples&&consumed.channels==expectedChannels&&
   rawSlotLeaseBase(consumed)==expectedBase,"Shared source raw slot lease metadata mismatch");
  const auto& c=plan_.config();
  wire::require(child_&&joined_==c.lanes.size()&&expectedChannels==c.channels&&
   expectedSamples&&expectedSamples<=c.maxInputSamples&&first<=UINT64_MAX-expectedSamples&&
   (!started_||(first==next_&&epoch==epoch_)),"Shared source raw interval invalid");
  auto output=plan_.prepare(first,expectedSamples);
  Message m;m.command=Command::push;m.first=first;m.epoch=epoch;m.count=expectedSamples;
  rawAckPending_=true;
  struct AckReset{bool& flag;~AckReset(){flag=false;}} ackGuard{rawAckPending_};
  uint64_t sendNs=0,ackWaitNs=0,seq=0;
  if(traceOn)exchange(m,nullptr,&sendNs,&ackWaitNs,&seq);
  else exchange(m);
  if(traceOn){
   const uint64_t tEnd=vw_trace::nowNs();
   vw_trace::recordParentPushRaw(seq,first,expectedSamples,expectedChannels,
    uint64_t(expectedSamples)*8u*uint64_t(expectedChannels),tStart,0u,sendNs,ackWaitNs,tEnd);
  }
  inputStarted_=started_=true;next_=first+expectedSamples;epoch_=epoch;
  consumed.release();
  return output;
 }
 wideband_gpu::Dispatch pushRaw(const wideband_gpu::Backend::InputView& input,uint64_t first,uint64_t epoch)override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  const bool traceOn=vw_trace::enabled();
  const uint64_t tStart=traceOn?vw_trace::nowNs():0u;
  const auto& c=plan_.config();
  wire::require(!hasActiveLease()&&!rawAckPending_,"Shared source raw slot currently reserved");
  wire::require(child_&&joined_==c.lanes.size()&&input.channels.size()==c.channels&&
   input.samples&&input.samples<=c.maxInputSamples&&first<=UINT64_MAX-input.samples&&
   (!started_||(first==next_&&epoch==epoch_)),"Shared source raw interval invalid");
  auto output=plan_.prepare(first,uint32_t(input.samples));
  auto* dst=mappingBase_+rawOffset(c);const size_t bytes=input.samples*8;
  for(const auto* ch:input.channels)wire::require(ch,"Shared source raw channel missing");
  const uint64_t tFill0=traceOn?vw_trace::nowNs():0u;
  if(bytes*input.channels.size()>=(2u<<20)){
   const size_t totalCh=input.channels.size();
   const size_t slicesPerCh=totalCh==1?4u:(totalCh<=2?2u:1u);
   const size_t tasks=totalCh*slicesPerCh;
   std::array<CopyPool::Slice,32> slices{};
   for(size_t t=0;t<tasks;++t){
    const size_t ch=t/slicesPerCh,sl=t%slicesPerCh;
    const size_t off=sl*(bytes/slicesPerCh),len=(sl+1==slicesPerCh)?(bytes-off):(bytes/slicesPerCh);
    slices[t]={dst+ch*bytes+off,reinterpret_cast<const uint8_t*>(input.channels[ch])+off,len};
   }
   copyPool_.run(slices.data(),tasks);
  }else{
   for(const auto* ch:input.channels){std::memcpy(dst,ch,bytes);dst+=bytes;}
  }
  const uint64_t fillNs=traceOn?(vw_trace::nowNs()-tFill0):0u;
  Message m;m.command=Command::push;m.first=first;m.epoch=epoch;m.count=uint32_t(input.samples);
  rawAckPending_=true;
  struct AckReset{bool& flag;~AckReset(){flag=false;}} ackGuard{rawAckPending_};
  uint64_t sendNs=0,ackWaitNs=0,seq=0;
  if(traceOn)exchange(m,nullptr,&sendNs,&ackWaitNs,&seq);
  else exchange(m);
  if(traceOn){
   const uint64_t tEnd=vw_trace::nowNs();
   vw_trace::recordParentPushRaw(seq,first,uint32_t(input.samples),uint32_t(input.channels.size()),
    uint64_t(bytes)*uint64_t(input.channels.size()),tStart,fillNs,sendNs,ackWaitNs,tEnd);
  }
  inputStarted_=started_=true;next_=first+input.samples;epoch_=epoch;return output;
 }
 void reset()override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  wire::require(!hasActiveLease()&&!rawAckPending_,
   "Shared source raw slot lease active; release before reset");
  invalidateLease(false);
  Message m;m.command=Command::reset;exchange(m);plan_.reset();started_=false;
 }
 void shutdown()override{
  std::lock_guard<std::mutex> opLock(opMutex_);
  wire::require(!hasActiveLease()&&!rawAckPending_,
   "Shared source raw slot lease active; release before shutdown");
  invalidateLease(true);
  if(!child_){releaseMappingIfIdle();return;}
  Message m;m.command=Command::quit;exchange(m);child_->stop(true);child_.reset();
  mappingBase_=nullptr;
  releaseMappingIfIdle();
  vw_trace::flush("shared_source_parent");
 }
 uint64_t allocationLimitBytes()const override{return options_.allocationLimitBytes;}
 uint64_t mappingBytes()const override{return mappingSize(plan_.config());}
};
}
std::shared_ptr<SharedSource> createSharedSource(const wideband_gpu::Config& c,const std::string& device,const GpuProcessOptions& o){
 return std::make_shared<shared_source::Group>(c,device,o);
}
int runSharedSourceWorker(const SharedSourceFactory& factory){
 using namespace shared_source;
 if(!factory||!gpu_worker_lifetime::protectWorker())return 2;
 gpu_artifact_binding::workerStart();
 struct Connection{std::thread thread;int cancellation=-1;};
 std::vector<Connection> lanes;std::vector<int> result;
 void* address=MAP_FAILED;size_t bytes=0;std::mutex submission;std::atomic<bool> failed{false};
 std::unique_ptr<SharedSourceBackend> backend;
 const auto cleanup=[&](bool cancel){
  for(auto& l:lanes)if(cancel&&l.cancellation>=0)::shutdown(l.cancellation,SHUT_RDWR);
  for(auto& l:lanes){if(l.thread.joinable())l.thread.join();if(l.cancellation>=0)close(l.cancellation);}
  lanes.clear();
 };
 try{
  struct stat s{};wire::require(!fstat(4,&s)&&s.st_size>=ssize_t(header)&&uint64_t(s.st_size)<=replaySharedLimit,"Shared source raw mapping extent invalid");
#ifndef __APPLE__
  const auto required=F_SEAL_GROW|F_SEAL_SHRINK|F_SEAL_SEAL;const int seals=fcntl(4,F_GET_SEALS);
  wire::require(seals>=0&&(seals&required)==required,"Shared source raw mapping not sealed");
#endif
  bytes=size_t(s.st_size);address=mmap(nullptr,bytes,PROT_READ,MAP_SHARED,4,0);close(4);
  wire::require(address!=MAP_FAILED,"Shared source worker mapping failed");
  const auto* data=static_cast<const uint8_t*>(address);std::string device;
  const auto c=decode({data,bytes},device);wideband_gpu::Plan validate(c);
  backend=factory(c,device);wire::require(bool(backend),"Shared source module rejected configuration");
  auto* binding=dynamic_cast<SharedSourceRoleBinding*>(backend.get());
  Message ready;
  if(binding)ready.count=roleBindingCapability;
  send(3,ready);uint64_t sequence=0,epoch=0,next=0;bool started=false,inputStarted=false;
  std::array<bool,wideband_gpu::maxLanes> bound{};
  result.assign(c.lanes.size(),-1);lanes.reserve(c.lanes.size());
  for(;;){
   const bool traceOn=vw_trace::enabled();
   Fds rights{-1,-1};const auto m=receive(3,Clock::now()+std::chrono::hours(24),&rights);
   const uint64_t tRecv=traceOn?vw_trace::nowNs():0u;
   struct Close {Fds& fds;~Close(){for(int fd:fds)if(fd>=0)close(fd);}} guard{rights};
   wire::require(m.sequence==++sequence,"Shared source command order mismatch");
   uint64_t tLock=0,tUnlock=0,pushRawNs=0;
   bool traceOp=false;
   if(m.command==Command::join){
    const size_t i=lanes.size();
    wire::require(!started&&i<c.lanes.size()&&m.lane==i&&!m.count&&!m.first&&!m.epoch&&rights[0]>=0&&rights[1]>=0,"Shared source lane attachment invalid");
    const int cancel=fcntl(rights[0],F_DUPFD_CLOEXEC,10);wire::require(cancel>=0,"Shared lane cancel handle unavailable");
    lanes.push_back({{},cancel});
    lanes.back().thread=std::thread([&,i,sock=rights[0],mem=rights[1]]{
     result[i]=runLaneWorker([&,i](const Config& cfg,const Mapping& mapping){
      wire::require(cfg.coherent.deviceSource&&cfg.coherent.sourceLane==i&&
       cfg.coherent.captureSampleRateHz==c.inputRateHz&&cfg.inputChannels==c.channels&&
       uint64_t(cfg.sampleRate)*c.lanes[i].decimation==c.inputRateHz&&cfg.reference.centreHz==c.lanes[i].frequencyHz,
       "Shared source lane identity differs from filter plan");
      return backend->createLane(i,cfg,mapping);},sock,mem,&submission,&failed);
    });
    rights={-1,-1};
   }else if(m.command==Command::bindRoles){
    std::unique_lock<std::mutex> lock(submission);
    wire::require(!failed.load(),"Shared source failed before role binding");
    wire::require(rights[0]<0&&!inputStarted&&lanes.size()==c.lanes.size()&&
     m.lane<lanes.size()&&!bound[m.lane]&&!m.first&&!m.epoch&&!(uint64_t(m.count)>>(4u*c.channels)),
     "Invalid shared source role binding");
    wire::require(binding,"Shared source module does not support role binding");
    std::vector<uint32_t> physical;
    for(uint32_t slot=0;slot<c.channels;++slot)physical.push_back((m.count>>(4u*slot))&15u);
    binding->bindLaneInputOrder(m.lane,physical);
    bound[m.lane]=true;
   }else{
    wire::require(rights[0]<0&&!m.lane,"Unexpected shared source lane attachment");
    if(m.command==Command::quit){
     wire::require(!m.first&&!m.epoch&&!m.count,"Malformed shared source shutdown");
     cleanup(false);for(int code:result)wire::require(code==0||code==2,"Shared lane shutdown failed");
     backend->shutdown();
     send(3,m);
     // Destroy module strictly AFTER sending quit ACK so module-side trace
     // flush inside ~SharedSourceModule() never blocks before ACK.
     backend.reset();
     break;
    }
    traceOp=traceOn;
    {
     std::unique_lock<std::mutex> lock(submission);
     if(traceOp)tLock=vw_trace::nowNs();
     wire::require(!failed.load(),"Shared source failed; raw capture is closed");
     if(m.command==Command::reset){
      wire::require(!m.first&&!m.epoch&&!m.count,"Malformed shared source reset");
      backend->reset();started=false;
     }else{
      wire::require(m.command==Command::push&&lanes.size()==c.lanes.size()&&
       m.count&&m.count<=c.maxInputSamples&&m.first<=UINT64_MAX-m.count&&(!started||(m.first==next&&m.epoch==epoch)),
       "Shared source raw command interval differs");
      wideband_gpu::Backend::InputView input;input.samples=m.count;
      const auto* raw=reinterpret_cast<const std::complex<float>*>(data+rawOffset(c));
      for(uint32_t ch=0;ch<c.channels;++ch)input.channels.push_back(raw+uint64_t(ch)*m.count);
      const uint64_t tPush0=traceOp?vw_trace::nowNs():0u;
      backend->pushRaw(input,m.first,m.epoch);
      if(traceOp)pushRawNs=vw_trace::nowNs()-tPush0;
      inputStarted=started=true;next=m.first+m.count;epoch=m.epoch;
     }
     lock.unlock();
     if(traceOp)tUnlock=vw_trace::nowNs();
    }
   }
   const uint64_t tAck0=traceOp?vw_trace::nowNs():0u;
   send(3,m);
   if(traceOp){
    const uint64_t tAck1=vw_trace::nowNs();
    vw_trace::recordWorkerSourceOp(uint32_t(m.command),m.sequence,m.first,m.count,
     tRecv,tLock,tUnlock,pushRawNs,tAck1-tAck0,tAck1);
   }
  }
  munmap(address,bytes);vw_trace::flush("shared_source_worker");return 0;
 }catch(const std::exception& e){
  std::fprintf(stderr,"Shared source worker failed: %s\n",e.what());
  cleanup(true);if(address!=MAP_FAILED)munmap(address,bytes);vw_trace::flush("shared_source_worker_err");return 1;
 }
}
