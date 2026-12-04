#pragma once
#include "process/integration/CafWideHistory.h"
#include "process/integration/CafRingLocalWire.h"
#include "process/integration/CafRingTileFixture.h"
#include "process/integration/CafRingAddress.h"
#include "process/integration/CafImportedDigest.h"
#include <optional>
namespace blah2::integration::caf_ring_trial {
template<class History>
std::optional<R::ProjectionResult> causalProjection(const R::ProjectionRequest& r,const History& history,
    uint32_t first,uint32_t end,uint32_t nr,uint32_t nc,uint32_t depth,uint64_t logicalSamples,uint64_t& parentVerified){
 parentVerified=0;
#if defined(__linux__)
 const char* dir=std::getenv("VECTORWARP_CAF_RING_REQUEST");
 if(!dir || !*dir || nr!=rows || nc!=columns || r.channels!=channels ||
    (depth!=2 && depth!=4 && depth!=8) || r.sequence<depth || r.sequence>20) return std::nullopt;
 try {
  const auto started=std::chrono::steady_clock::now();
  const auto profiles=r.profileValues();const auto points=r.pointValues();const auto weights=r.weightValues();
  require(first<end && end<=rows && points.size() && points.size()<=881132 && profiles.size() && profiles.size()<=9216 &&
          weights.size()>0 && weights.size()<65536, "CAF dynamic request exceeds qualified capacity");
  const auto registered=local::exclusiveOwner();
  require(bool(registered),"CAF canonical child unavailable or producer ambiguous");
  const auto addr=local::address(dir);
  Header h;h.epoch=r.epoch;h.sequence=r.sequence;h.ageCount=depth;h.firstRow=first;h.sourceRows=end-first;h.profiles=uint32_t(profiles.size());
  h.points=uint32_t(points.size());h.weights=uint32_t(weights.size());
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
     f.nativeCafAuditDigest=nativeHashUsing(f,[&](const void* data,std::size_t size) {
       const auto hashed=checkedSourceHash(data,size,registered->sourceHash);
       static thread_local SourceDigestCounts counts("parent");counts.add(size,hashed);
       parentVerified+=2*frameBytes+size+hashed.bytesOfferedToFailedProvider;
       return hashed.digest;
     });
   }
   h.history[age]={f.epoch,f.sequence,f.firstSample,f.endSample,f.projectionSourceGeneration,seal,*f.nativeCafAuditDigest};
  }
  require(logicalSamples==depth*logicalAge && (r.sourceValues().empty() || r.sourceValues().size()==logicalSamples),"CAF dynamic source layout differs");
  const uint64_t bytes=sizeof(h)+profiles.size()*sizeof(R::ProjectionProfile)+points.size()*sizeof(R::ProjectionPoint)+weights.size()*16;
  local::Memory request(bytes);
  auto* dst=static_cast<uint8_t*>(request.data());
  auto append=[&](const void* data,size_t n){std::memcpy(dst,data,n);dst+=n;};
  append(&h,sizeof(h));append(profiles.pointer,profiles.size()*sizeof(R::ProjectionProfile));
  append(points.pointer,points.size()*sizeof(R::ProjectionPoint));append(weights.pointer,weights.size()*16);request.seal();
  const auto requestReadyNs=queueTraceNs();
  const auto sealed=std::chrono::steady_clock::now();
  local::Fd peerFd(socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0));
  const int connected=connect(peerFd.get(),reinterpret_cast<const sockaddr*>(&addr),sizeof(addr));
  // A busy producer is eligible for the normal exact fallback.
  require(connected==0,"CAF producer unavailable");
  local::peer(peerFd.get(),registered->pid);
  local::Packet p;p.kind=1;p.session=local::nonce();p.owner=registered->nonce;p.bytes=bytes;
  const auto sendBeginNs=queueTraceNs();
  local::send(peerFd.get(),p,request.fd());
  const auto sentNs=queueTraceNs();local::Packet reply;auto payload=local::receive(peerFd.get(),reply);
  const auto receivedNs=queueTraceNs();
  require(reply.session==p.session && reply.owner==p.owner && reply.kind==2 && reply.sourceBytes==0 && wide_history::validRetainedBytes(reply.residentBytes,frameBytes*retainedCafFrames) && reply.bytes==points.size()*sizeof(R::ProjectionCell),
          "CAF causal response does not match current request");
  local::Memory data(std::move(payload),reply.bytes);
  const auto returned=std::chrono::steady_clock::now();
  const auto* src=static_cast<const R::ProjectionCell*>(data.data());R::ProjectionResult result;
  result.cells.resize(points.size());
  std::memcpy(result.cells.data(),src,reply.bytes);
  for(const auto& cell:result.cells)require(!cell.reserved && cell.repair<=1 && (cell.repair || (std::isfinite(cell.value.real()) && std::isfinite(cell.value.imag()))),"CAF causal response repair flags invalid");
  result.status=R::Status::completed;result.sourceAccountingAvailable=1;
  result.sourceReuseBytes=logicalSamples*16;
  result.sourceResidentBytes=reply.residentBytes;
  result.sourceParentVerificationBytes=parentVerified; // Read FP64 maps, then hash the packed native bytes.
  result.sourceVerificationBytes=reply.verifiedBytes; // Same eight ordinary readbacks were digested in the producer.
  if(!timingArm())std::fprintf(stderr,"caf_ring_substituted epoch=%llu seq=%llu nonce=%016llx%016llx points=%u source_row=%u source_rows=%u depth=%u route=producer requested_source=%llu source_ipc=0 source_upload=0 descriptor_ipc=%llu result_ipc=%llu parent_verify=%llu worker_verify=%llu\n",
        (unsigned long long)r.epoch,(unsigned long long)r.sequence,(unsigned long long)p.session[0],(unsigned long long)p.session[1],
        h.points,h.firstRow,h.sourceRows,h.ageCount,(unsigned long long)result.sourceReuseBytes,(unsigned long long)bytes,(unsigned long long)reply.bytes,(unsigned long long)result.sourceParentVerificationBytes,(unsigned long long)result.sourceVerificationBytes);
  const auto done=std::chrono::steady_clock::now();
  if (requestReadyNs) std::fprintf(stderr,
      "caf_queue_parent seq=%llu nonce=%016llx%016llx ready=%llu send_begin=%llu sent=%llu received=%llu\n",
      (unsigned long long)h.sequence,(unsigned long long)p.session[0],(unsigned long long)p.session[1],
      (unsigned long long)requestReadyNs,(unsigned long long)sendBeginNs,(unsigned long long)sentNs,(unsigned long long)receivedNs);
  const auto elapsed=[](auto a,auto b){return std::chrono::duration<double,std::milli>(b-a).count();};
  if(!timingArm())std::fprintf(stderr,"caf_ring_parent_stage seq=%llu points=%u descriptor_hash_seal_ms=%.6f send_reply_ms=%.6f read_validate_ms=%.6f\n",
       (unsigned long long)h.sequence,h.points,elapsed(started,sealed),elapsed(sealed,returned),elapsed(returned,done));
  return result;
 }catch(const std::exception& e){
  std::fprintf(stderr,"caf_ring_fallback seq=%llu reason=%s\n",(unsigned long long)r.sequence,e.what());
 }
#else
 (void)r;(void)history;(void)first;(void)end;(void)nr;(void)nc;(void)depth;(void)logicalSamples;
#endif
 return std::nullopt;
}

inline std::optional<imported::Capture> maybeCaptureImportedDigest(
    uint64_t captureEpoch, uint64_t sequence, uint64_t first, uint64_t end,
    uint32_t shapeChannels, uint32_t shapeDoppler, uint32_t shapeDelays,
    const std::complex<float>* rawMaps, size_t rawSize,
    const std::vector<imported::ChannelMap*>& channelMaps) {
#if defined(__linux__)
  const char* option = std::getenv("VECTORWARP_CAF_IMPORT_DIGEST");
  if (!option || std::strcmp(option, "1") != 0 || shapeChannels != channels ||
      shapeDoppler != rows || shapeDelays != columns || rawSize != frameValues ||
      channelMaps.size() != channels) return std::nullopt;
  const auto owner = local::exclusiveOwner();
  if (!owner) return std::nullopt;
  const auto clock = std::chrono::steady_clock::now();
  imported::Work inspected;
  std::optional<imported::Capture> captured;
  try {
    imported::Maps maps{};
    for (size_t i = 0; i < maps.size(); ++i) maps[i] = channelMaps[i];
    imported::Stamp stamp{captureEpoch, sequence, first, end, owner->pid, owner->nonce};
    captured = imported::Capture::take(stamp, rawMaps, rawSize, maps,
      [&](const void* data, size_t bytes) {
        const auto result = checkedSourceHash(data, bytes, owner->sourceHash);
        static thread_local SourceDigestCounts count("import");
        count.add(bytes, result);
        return result;
      }, &inspected);
  } catch (const std::bad_alloc&) { captured.reset(); }
  const double us = std::chrono::duration<double, std::micro>(
    std::chrono::steady_clock::now() - clock).count();
  std::fprintf(stderr,
    "caf_import_digest_capture seq=%llu captured=%u scanned=%llu snapshot_bytes=%llu hashed=%llu retry=%llu us=%.3f\n",
    (unsigned long long)sequence, unsigned(bool(captured)), (unsigned long long)inspected.wordBytes,
    (unsigned long long)inspected.snapshotBytes, (unsigned long long)inspected.hashedBytes,
    (unsigned long long)inspected.retryBytes, us);
  return captured;
#else
  (void)captureEpoch; (void)sequence; (void)first; (void)end;
  (void)shapeChannels; (void)shapeDoppler; (void)shapeDelays;
  (void)rawMaps; (void)rawSize; (void)channelMaps;
  return std::nullopt;
#endif
}
}
