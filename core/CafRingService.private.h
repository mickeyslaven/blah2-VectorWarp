#pragma once
#if defined(__linux__)
namespace caf_local=integration::caf_ring_trial::local;
class CafRingService {
 struct ReadMapping : std::streambuf {
  ReadMapping(void* address,size_t bytes){auto* x=static_cast<char*>(address);setg(x,x,x+bytes);}
 };
 std::string path_;
 std::array<uint64_t,2> completedPathSlices_{},completedPaths_{};
 caf_local::Fd listener_;
 struct Transaction {
   explicit Transaction(int fd) : peer(fd), acceptedNs(integration::caf_ring_trial::queueTraceNs()) {}
   caf_local::Fd peer;
   uint64_t acceptedNs;
   caf_local::Packet request{};
   std::optional<caf_local::Memory> data;
 };
 std::optional<Transaction> pending_;
 uint32_t early_=0, settled_=0, parkedFuture_=0, yieldedControl_=0, abandoned_=0;

 static bool disconnected(int peer) {
   pollfd p{peer,0,0};
   int status;
   do { status=poll(&p,1,0); } while(status<0 && errno==EINTR);
   return status>0 && (p.revents & (POLLHUP|POLLERR|POLLNVAL));
 }
 static bool controlReady(int control) {
   pollfd p{control,POLLIN,0};
   int status;
   do { status=poll(&p,1,0); } while(status<0 && errno==EINTR);
   return status<0 || p.revents;
 }

 // Ordinary control owns ties. This also prevents a connected peer that has
 // not sent its packet from keeping an ordinary transaction waiting.
 static bool workReady(int control,int fd) {
   pollfd fds[2]{{control,POLLIN,0},{fd,POLLIN,0}};
   int status;
   do { status=poll(fds,2,-1); } while(status<0 && errno==EINTR);
   return status>0 && !fds[0].revents && bool(fds[1].revents);
 }

 static void receive(Transaction& tx,const caf_local::Nonce& owner) {
   caf_local::peer(tx.peer.get(),getppid());
   auto fd=caf_local::receive(tx.peer.get(),tx.request);
   const auto& req=tx.request;
   caf_local::check((req.kind==1 || req.kind==integration::caf_ring_trial::guided_wire::requestKind) && req.owner==owner && (req.session[0]||req.session[1]) &&
       !req.sourceBytes && !req.verifiedBytes && !req.residentBytes,"CAF local request header differs");
   tx.data.emplace(std::move(fd),req.bytes);
 }
 static bool future(Transaction& tx,uint64_t committed) {
   using Input=integration::caf_ring_trial::Header;
   caf_local::check(tx.data && tx.data->size()>=sizeof(Input),"CAF sealed descriptor header truncated");
   Input h{};
   // The sealed mapping constructor verified exact length and all four seals.
   std::memcpy(&h,tx.data->data(),sizeof(h));
   const Input canonical{};
   caf_local::check(h.magic==canonical.magic && (h.version==canonical.version ||
       (h.version==2 && tx.request.kind==integration::caf_ring_trial::guided_wire::requestKind)) && h.sequence,
                    "CAF sealed descriptor header invalid");
   return h.sequence>committed;
 }

 void dispatch(Transaction& transaction,CafRingTileProof& ring,uint64_t epoch,uint64_t sequence,
               const caf_local::Nonce& owner,bool prepared,uint64_t serviceNs) {
    const auto& req=transaction.request;
    ReadMapping buffer(transaction.data->data(),transaction.data->size());std::istream input(&buffer);
    const auto projectNs=integration::caf_ring_trial::queueTraceNs();
    uint64_t sendBeginNs=0;
    if(req.kind==integration::caf_ring_trial::guided_wire::requestKind) {
      namespace gw=integration::caf_ring_trial::guided_wire;
      const auto* data=static_cast<const uint8_t*>(transaction.data->data());
      gw::Reader stream{data,transaction.data->size()};
      const auto base=stream.value<integration::caf_ring_trial::Header>();
      const uint64_t prefix=gw::prefixBytes(base);
      caf_local::check(prefix<=transaction.data->size(),"Resident op4 prefix exceeds descriptor");
      const auto decodeStart=gw::stageNs();
      const auto desc=gw::decode(data+prefix,transaction.data->size()-prefix,base);
      const auto decodeEnd=gw::stageNs();
      const auto banks=desc.view();const integration::resident_guided::Transaction guided(banks,&desc.groups);
      const auto metadataDone=gw::stageNs();
      ReadMapping prefixBuffer(transaction.data->data(),size_t(prefix));std::istream projection(&prefixBuffer);
      gw::Results cells;CafRingTileProof::GuidedReceipt receipt;
      const auto& t=desc.tile;
      ring.projectGuided(epoch,sequence,projection,size_t(prefix),t.epoch,t.sequence,t.generation,
                         t.first,guided,cells,receipt);
      caf_local::check(receipt.mask==t.bankMask && receipt.points==t.logicalPoints &&
                       receipt.rows==t.rows,"Resident completion geometry differs");
      for(size_t b=0;b<banks.size();++b)if(banks[b]){
        const unsigned format=desc.groups[b].paths.empty()?0:1;
        ++completedPathSlices_[format];
        completedPaths_[format]+=banks[b]->pathValues().size();
      }
      const auto responseStart=gw::stageNs();
      const size_t bytes=gw::resultBytes(banks);
      caf_local::Memory response(bytes);
      gw::Reply header{t,{}};
      auto& v=header.transfer;v.reductionMetadataUpload=receipt.reduction.metadataUpload;
      v.projectionMetadataUpload=receipt.projectionMetadataUpload;v.projectionWeightUpload=receipt.projectionWeightUpload;
      v.rowUpload=receipt.rowUpload;v.statusReadback=receipt.statusReadback;v.compactReadback=receipt.reduction.compactReadback;
      v.projectedReadback=receipt.projectedReadback;v.guidedUpload=receipt.guidedUpload;
      v.auditProjectedReadback=receipt.auditProjectedReadback;v.auditGuidedReadback=receipt.auditGuidedReadback;
      v.projectedAllocation=receipt.projectedAllocation;v.sampleAllocation=receipt.reduction.sampleAllocation;
      v.controlAllocation=receipt.scatterControlAllocation;v.projectedHeap=receipt.projectionHeap;v.guidedHeap=receipt.guidedHeap;
      auto* dst=static_cast<uint8_t*>(response.data());std::memcpy(dst,&header,sizeof(header));size_t at=sizeof(header);
      for(unsigned b=0;b<banks.size();++b)if(banks[b]){
        caf_local::check(cells[b].size()==banks[b]->outputCellsCount(),"Resident returned bank length differs");
        const auto n=cells[b].size()*sizeof(integration::CoherentReduction::Cell);
        caf_local::check(n<=bytes-at,"Resident returned bank exceeds reply");
        std::memcpy(dst+at,cells[b].data(),n);at+=n;
      }
      caf_local::check(at==bytes,"Resident returned payload extent differs");response.seal();
      caf_local::Packet reply;reply.session=req.session;reply.owner=owner;reply.kind=gw::replyKind;
      reply.bytes=bytes;reply.verifiedBytes=receipt.sourceVerificationBytes;reply.residentBytes=ring.retainedBytes();
      const auto responseDone=gw::stageNs();
      sendBeginNs=integration::caf_ring_trial::queueTraceNs();caf_local::send(transaction.peer.get(),reply,response.fd());
      if(decodeStart)std::fprintf(stderr,
        "caf_guided_service_clock seq=%llu first=%u decode_start=%llu decoded=%llu prepared=%llu returned=%llu sealed=%llu\n",
        (unsigned long long)t.sequence,t.first,(unsigned long long)decodeStart,(unsigned long long)decodeEnd,
        (unsigned long long)metadataDone,(unsigned long long)responseStart,(unsigned long long)responseDone);
    } else ring.project(epoch,sequence,input,transaction.data->size(),[&](const uint8_t* words,size_t bytes,uint64_t inspected){
      caf_local::Memory response(bytes);std::memcpy(response.data(),words,bytes);response.seal();
      caf_local::Packet reply;reply.session=req.session;reply.owner=owner;reply.kind=2;reply.bytes=bytes;reply.verifiedBytes=inspected;reply.residentBytes=ring.retainedBytes();
      sendBeginNs=integration::caf_ring_trial::queueTraceNs();
      caf_local::send(transaction.peer.get(),reply,response.fd());
      if(!integration::caf_ring_trial::timingArm())std::fprintf(stderr,"caf_ring_current_reply nonce=%016llx%016llx descriptor_bytes=%llu result_bytes=%llu source_bytes=0\n",
          (unsigned long long)req.session[0],(unsigned long long)req.session[1],(unsigned long long)req.bytes,(unsigned long long)bytes);
    });
    if (serviceNs) std::fprintf(stderr,
        "caf_queue_worker pid=%ld seq=%llu nonce=%016llx%016llx service_start=%llu prepared=%u accepted=%llu project=%llu send_begin=%llu\n",
        long(getpid()),(unsigned long long)sequence,(unsigned long long)req.session[0],(unsigned long long)req.session[1],
        (unsigned long long)serviceNs,unsigned(prepared),(unsigned long long)transaction.acceptedNs,(unsigned long long)projectNs,
        (unsigned long long)sendBeginNs);
    if(prepared)++early_; else ++settled_;
 }
public:
 explicit CafRingService(const std::string& dir)
     :path_(dir+"/resident.sock"),listener_(socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0)){
  auto a=caf_local::address(dir);
  caf_local::check(bind(listener_.get(),reinterpret_cast<const sockaddr*>(&a),sizeof(a))==0,"CAF local endpoint already owned");
  if(listen(listener_.get(),1)!=0){unlink(path_.c_str());throw std::runtime_error("CAF endpoint listen failed");}
 }
 ~CafRingService(){
   if(completedPathSlices_[0]||completedPathSlices_[1])
     std::fprintf(stderr,"caf_guided_path_formats raw_slices=%llu compressed_slices=%llu raw_paths=%llu compressed_paths=%llu\n",
       (unsigned long long)completedPathSlices_[0],(unsigned long long)completedPathSlices_[1],
       (unsigned long long)completedPaths_[0],(unsigned long long)completedPaths_[1]);
   if(integration::caf_ring_trial::servePreparedHistory())
     std::fprintf(stderr,"caf_prepared_service early=%u settled=%u parked_future=%u yielded_control=%u abandoned=%u\n",
                  early_,settled_,parkedFuture_,yieldedControl_,abandoned_);
   unlink(path_.c_str());
 }
 void service(int control,CafRingTileProof& ring,uint64_t epoch,uint64_t sequence,
              const caf_local::Nonce& owner,bool prepared) {
   // Drop optional retained scratch before every return to ordinary control.
   struct ControlReturn {
     CafRingTileProof& owner;
     ~ControlReturn(){owner.releaseIdleScratch();}
   } onReturn{ring};
   const auto serviceNs=integration::caf_ring_trial::queueTraceNs();
   const bool opt=integration::caf_ring_trial::servePreparedHistory();
   while(true) {
     if(!pending_) {
       if(!workReady(control,listener_.get()))return;
       const int fd=accept4(listener_.get(),nullptr,nullptr,SOCK_CLOEXEC|SOCK_NONBLOCK);
       if(fd<0) { if(errno==EAGAIN || errno==EINTR)continue; return; }
       pending_.emplace(fd);
     }
     try {
       auto& tx=*pending_;
       if(!tx.data) {
         if(opt && !workReady(control,tx.peer.get())) { ++yieldedControl_;return; }
         receive(tx,owner);
       }
       if(opt && disconnected(tx.peer.get())) {
         ++abandoned_;pending_.reset();
         if(prepared)return;
         continue;
       }
       if(prepared && future(tx,sequence)) { ++parkedFuture_;return; }
       if(opt && controlReady(control)) { ++yieldedControl_;return; }
       // The ordinary backend has finished all submitted radar GPU work before
       // framePrepared. Only the earlier sealed ring is addressed. project()
       // validates every age digest and row extent again before submission.
       dispatch(tx,ring,epoch,sequence,owner,prepared,serviceNs);
     } catch(const CafRingSubmissionFailure&) { throw; }
     catch(const std::exception& e) {
       ring.releaseIdleScratch();
       std::fprintf(stderr,"caf_ring_request_refused seq=%llu reason=%s\n",(unsigned long long)sequence,e.what());
     }
     pending_.reset();
     // Bound added latency to one tile before the worker reads ordinary control.
     if(prepared)return;
   }
 }
};
#endif
