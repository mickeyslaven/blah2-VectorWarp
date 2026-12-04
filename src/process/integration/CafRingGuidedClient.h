#pragma once
#include "process/integration/CafWideHistory.h"
#include "process/integration/CafRingLocalWire.h"
#include "process/integration/CafRingAddress.h"
#include "process/integration/CafRingGuidedWire.h"
#include "process/integration/CafRingPackedPoints.h"
#include <optional>
namespace blah2::integration::caf_ring_trial {
struct ResidentGuidedReply {
  R::ProjectionResult source;
  guided_wire::Results cells;
  guided_wire::Transfer transfer{};
  uint64_t sourceVerificationBytes=0,sourceResidentBytes=0;
  uint64_t descriptorIpcBytes=0,resultIpcBytes=0;
};
template<class History>
std::optional<ResidentGuidedReply> causalGuidedReduction(const R::ProjectionRequest& r,const History& history,
    uint32_t first,uint32_t end,uint32_t nr,uint32_t nc,uint32_t depth,uint64_t logicalSamples,
    uint32_t tileFirst,uint32_t tileCount,const guided_wire::Requests& requests,uint64_t& parentVerified,
    const PackedPoints* direct=nullptr) {
 parentVerified=0;
#if defined(__linux__)
 const char* dir=std::getenv("VECTORWARP_CAF_RING_REQUEST");
 if(!dir || !*dir || nr!=rows || nc!=columns || r.channels!=channels ||
    (depth!=2 && depth!=4 && depth!=8) || r.sequence<depth || r.sequence>20)return std::nullopt;
 try {
  const auto profiles=r.profileValues();const auto points=r.pointValues();const auto weights=r.weightValues();
  const auto pointCount=direct?direct->words.size():points.size();
  require(!direct || (points.empty() && direct->phases.size()==profiles.size()),"Direct packed phase or point ownership differs");
  require(first<end && end<=rows && pointCount && pointCount<=881132 && profiles.size() && profiles.size()<=9216 &&
          weights.size()>0 && weights.size()<65536, "CAF dynamic request exceeds qualified capacity");
  const auto registered=local::exclusiveOwner();
  require(bool(registered),"CAF canonical child unavailable or producer ambiguous");
  const auto addr=local::address(dir);
  Header h;h.epoch=r.epoch;h.sequence=r.sequence;h.ageCount=depth;h.firstRow=first;h.sourceRows=end-first;h.profiles=uint32_t(profiles.size());
  h.points=uint32_t(pointCount);h.weights=uint32_t(weights.size());
  const uint64_t logicalAge=uint64_t(end-first)*columns*channels;
  for(uint32_t age=0;age<depth;++age){
   const auto& f=*history[age];
   require(f.sequence==r.sequence-age && f.epoch==r.epoch && f.projectionSourceGeneration &&
           f.firstSample==r.firstSamples[age] && f.endSample==r.endSamples[age],"CAF current frame differs");
   uint64_t seal=0;
   if(r.sourceSliceCount){
    require(r.sourceSliceCount==depth && r.sourcePayloadMask==((1u<<depth)-1),"CAF offered partial source");
    const auto& s=r.sourceSlices[age];seal=s.seal;
    require(s.sourceOffset==age*logicalAge && s.samples==logicalAge && s.firstRow==first && s.rows==end-first &&
            s.channels==channels && s.columns==columns && s.sequence==f.sequence && s.epoch==f.epoch &&
            s.generation==f.projectionSourceGeneration && s.firstSample==f.firstSample && s.endSample==f.endSample &&
            seal && seal==f.projectionSourceSeal(end-first),"CAF source slice differs");
   }
   // The canonical ordered product thread owns these immutable frame snapshots.
   // Per-frame hashing is a qualification cost even when no IPC source is sent.
   if(!f.nativeCafAuditDigest){
     if(f.importedCaf && f.importedCaf->matches(f.sequence,f.firstSample,f.endSample,
           registered->pid,registered->nonce,f.spatialMaps)) {
       f.nativeCafAuditDigest=f.importedCaf->digest;
       parentVerified+=f.importedCaf->verificationBytes;
       std::fprintf(stderr,"caf_import_digest_used seq=%llu first=%llu end=%llu charged=%llu\n",
         (unsigned long long)f.sequence,(unsigned long long)f.firstSample,(unsigned long long)f.endSample,
         (unsigned long long)f.importedCaf->verificationBytes);
     } else f.nativeCafAuditDigest=nativeHashUsing(f,[&](const void* data,std::size_t size) {
       const auto hashed=checkedSourceHash(data,size,registered->sourceHash);
       static thread_local SourceDigestCounts counts("parent");counts.add(size,hashed);
       parentVerified+=2*frameBytes+size+hashed.bytesOfferedToFailedProvider;
       return hashed.digest;
     });
   }
   h.history[age]={f.epoch,f.sequence,f.firstSample,f.endSample,f.projectionSourceGeneration,seal,*f.nativeCafAuditDigest};
  }
  require(logicalSamples==depth*logicalAge && (r.sourceValues().empty() || r.sourceValues().size()==logicalSamples),"CAF dynamic source layout differs");

  const auto sourceDone=guided_wire::stageNs();
  guided_wire::Tile tile;tile.epoch=h.epoch;tile.sequence=h.sequence;tile.generation=h.history[0].generation;
  tile.first=tileFirst;tile.rows=tileCount;tile.logicalPoints=h.points;
  std::optional<PackedPoints> packed;
  const char* usePacked=std::getenv("VECTORWARP_CAF_RING_PACKED_POINTS");
  if(!direct && usePacked && !std::strcmp(usePacked,"1") &&
     uint64_t(h.profiles)*16+uint64_t(h.points)*4<uint64_t(h.points)*sizeof(R::ProjectionPoint)) {
    try {packed=PackedPoints::encode(points,h.profiles);}
    catch(const std::bad_alloc&) {} // The current immutable native descriptor remains usable.
  }
  const PackedPoints* packedView=direct?direct:(packed?&*packed:nullptr);
  if(packedView)h.version=2;
  guided_wire::Groups compactGroups;
  const char* compactSetting=std::getenv("VECTORWARP_CAF_RING_COMPACT_PATHS");
  const bool compactRequested=compactSetting && !std::strcmp(compactSetting,"1");
  size_t bytes=guided_wire::prefixBytes(h)+sizeof(tile);
  for(size_t b=0;b<requests.size();++b)if(requests[b]){
    const auto& bank=*requests[b];
    tile.bankMask|=1u<<b;
    const auto w=coherent_gpu::descriptor(bank);
    require(w.paths<=R::maximumBytes/sizeof(R::Path) && w.guidedMotion<=R::maximumCells &&
            w.activeCells<=R::maximumCells,"Resident bank exceeds transport bounds");
    if(compactRequested && (uint64_t(bank.rows)+1)*4+w.paths*sizeof(guided_wire::compact::Packed)<w.paths*sizeof(R::Path)){
      try {guided_wire::compact::encode(bank,compactGroups[b]);}
      catch(const std::bad_alloc&) {} // The untouched native bank remains available.
    }
    const uint64_t more=sizeof(w)+guided_wire::pathBytes(bank,compactGroups[b])+(w.guidedMotion+w.activeCells)*4;
    require(more<=guided_wire::maximum-bytes,"Resident combined request exceeds transport bounds");
    bytes+=size_t(more);
  }
  guided_wire::checkTile(tile);
  const auto encodingDone=guided_wire::stageNs();
  local::Memory request(bytes);size_t at=0;
  auto append=[&](const void* data,size_t n){
    require(n<=bytes-at,"Resident request extent changed");
    if(n)std::memcpy(static_cast<uint8_t*>(request.data())+at,data,n);
    at+=n;
  };
  append(&h,sizeof(h));append(profiles.pointer,profiles.size()*sizeof(R::ProjectionProfile));
  if(packedView) {
    append(packedView->phases.data(),packedView->phases.size()*sizeof(PackedPoints::Phase));
    append(packedView->words.data(),packedView->words.size()*sizeof(uint32_t));
    packed.reset();
  } else append(points.pointer,points.size()*sizeof(R::ProjectionPoint));
  append(weights.pointer,weights.size()*16);
  guided_wire::encode(tile,requests,append,&compactGroups);require(at==bytes,"Resident encoded request length");request.seal();
  const auto wireDone=guided_wire::stageNs();
  local::Fd peerFd(socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0));
  require(connect(peerFd.get(),reinterpret_cast<const sockaddr*>(&addr),sizeof(addr))==0,"CAF producer unavailable");
  local::peer(peerFd.get(),registered->pid);
  local::Packet p;p.kind=guided_wire::requestKind;p.session=local::nonce();p.owner=registered->nonce;p.bytes=bytes;
  const auto beforeSend=guided_wire::stageNs();
  local::send(peerFd.get(),p,request.fd());
  local::Packet reply;auto payload=local::receive(peerFd.get(),reply);
  const auto afterReceive=guided_wire::stageNs();
  require(reply.kind==guided_wire::replyKind && reply.session==p.session && reply.owner==p.owner &&
          !reply.sourceBytes && wide_history::validRetainedBytes(reply.residentBytes,frameBytes*retainedCafFrames) &&
          reply.bytes==guided_wire::resultBytes(requests),"Resident returned packet differs");
  local::Memory data(std::move(payload),reply.bytes);
  guided_wire::Reader reader{static_cast<const uint8_t*>(data.data()),data.size()};
  const auto header=reader.value<guided_wire::Reply>();
  require(guided_wire::same(tile,header.tile) && !header.transfer.projectedReadback &&
          !header.transfer.guidedUpload && header.transfer.statusReadback==8,
          "Resident reply metadata/placement differs");
  ResidentGuidedReply result;
  for(unsigned b=0;b<requests.size();++b)if(requests[b]){
    const auto& bank=*requests[b];reader.values(result.cells[b],bank.outputCellsCount());
    for(const auto& c:result.cells[b])
      require(!c.reserved && coherent_gpu::validCell(c,bank),"Resident reduced cell invalid");
  }
  require(!reader.left,"Trailing resident reduced cells");
  result.source.status=R::Status::completed;
  result.source.sourceAccountingAvailable=1;result.source.sourceReuseBytes=logicalSamples*16;
  result.source.sourceResidentBytes=reply.residentBytes;result.source.sourceVerificationBytes=reply.verifiedBytes;
  result.source.sourceParentVerificationBytes=parentVerified;
  result.transfer=header.transfer;result.sourceVerificationBytes=reply.verifiedBytes;
  result.sourceResidentBytes=reply.residentBytes;result.descriptorIpcBytes=bytes;result.resultIpcBytes=reply.bytes;
  if(sourceDone)std::fprintf(stderr,
    "caf_guided_client_clock seq=%llu first=%u source_done=%llu encoded=%llu sealed=%llu send=%llu received=%llu decoded=%llu\n",
    (unsigned long long)r.sequence,tileFirst,(unsigned long long)sourceDone,(unsigned long long)encodingDone,
    (unsigned long long)wireDone,(unsigned long long)beforeSend,(unsigned long long)afterReceive,
    (unsigned long long)guided_wire::stageNs());
  return result;
 }catch(const std::exception& e){
  std::fprintf(stderr,"caf_ring_guided_fallback seq=%llu reason=%s\n",(unsigned long long)r.sequence,e.what());
 }
#endif
 return std::nullopt;
}
}
