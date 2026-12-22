#pragma once
#include "GpuResidentWire.h"
#include "GpuWidebandChannelizer.h"
#include <complex>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unistd.h>

namespace blah2::resident {
constexpr size_t sharedSourceHeaderBytes=640;
inline size_t sharedSourceRawOffset(const wideband_gpu::Config& c){
 size_t taps=0;for(const auto& l:c.lanes)taps=wire::add(taps,l.taps.size());
 return size_t(wire::align(wire::add(sharedSourceHeaderBytes,wire::mul(taps,8)),64));
}
inline size_t sharedSourceMappingBytes(const wideband_gpu::Config& c){
 const long page=sysconf(_SC_PAGESIZE);wire::require(page>0,"Shared source page size invalid");
 const auto n=wire::align(wire::add(sharedSourceRawOffset(c),wire::mul(wire::mul(c.channels,c.maxInputSamples),8)),uint64_t(page));
 wire::require(n<=replaySharedLimit,"Shared raw capture exceeds transport capacity");return size_t(n);
}
inline bool sharedInputLeaseEnabled() noexcept {
 return ::blah2::shippingOptEnabled("VW_OPT_SHARED_LEASE", true);
}
struct SourceFrontendReceipt {
 uint32_t channelCount=0,rateHz=0;
 uint64_t epoch=0,firstSample=0,endSample=0,rawUploadedBytes=0,rawBlockCount=0,sourceLastEnd=0,
          intermediateD2HBytes=0,intermediateH2DBytes=0;
 uint32_t completedLaneMask=0,decimationOffset=0;
};
constexpr size_t sourceEvidenceOffset=1424,readySourceEvidenceOffset=1728,sourceEvidenceSize=88;
inline void writeSourceFrontendAt(Bytes frame,size_t offset,const SourceFrontendReceipt& r){
 wire::Writer w{frame};const size_t a=offset;
 w.u32(a,1);w.u32(a+4,r.channelCount);w.u32(a+8,r.rateHz);
 w.u64(a+16,r.epoch);w.u64(a+24,r.firstSample);w.u64(a+32,r.endSample);
 w.u64(a+40,r.rawUploadedBytes);w.u64(a+48,r.rawBlockCount);w.u64(a+56,r.sourceLastEnd);
 w.u64(a+64,r.intermediateD2HBytes);w.u64(a+72,r.intermediateH2DBytes);
 w.u32(a+80,r.completedLaneMask);w.u32(a+84,r.decimationOffset);
}
inline SourceFrontendReceipt readSourceFrontendAt(ConstBytes frame,size_t offset){
 wire::Reader r{frame};const size_t a=offset;
 wire::require(r.u32(a)==1&&!r.u32(a+12),"Shared capture receipt schema mismatch");
 return {r.u32(a+4),r.u32(a+8),r.u64(a+16),r.u64(a+24),r.u64(a+32),
   r.u64(a+40),r.u64(a+48),r.u64(a+56),r.u64(a+64),r.u64(a+72),r.u32(a+80),r.u32(a+84)};
}
inline void writeSourceFrontend(Bytes frame,const SourceFrontendReceipt& r){
 writeSourceFrontendAt(frame,sourceEvidenceOffset,r);
}
inline SourceFrontendReceipt readSourceFrontend(ConstBytes frame){
 return readSourceFrontendAt(frame,sourceEvidenceOffset);
}
class SharedSourceBackend {
public:
 virtual ~SharedSourceBackend()=default;
 virtual std::unique_ptr<Backend> createLane(size_t lane,const Config&,const Mapping&)=0;
 virtual void pushRaw(const wideband_gpu::Backend::InputView&,uint64_t first,uint64_t epoch)=0;
 virtual void reset()=0;
 virtual void shutdown()=0;
};
using CreateSharedSource=SharedSourceBackend*(*)(unsigned,const wideband_gpu::Config*,const char*);
using SharedSourceFactory=std::function<std::unique_ptr<SharedSourceBackend>(const wideband_gpu::Config&,const std::string&)>;
// Optional capability, separate from the installed SharedSourceBackend ABI.
class SharedSourceRoleBinding {
public:
 virtual ~SharedSourceRoleBinding()=default;
 virtual void bindLaneInputOrder(size_t lane,const std::vector<uint32_t>& physical)=0;
};
class SharedSource {
public:
 // Exclusive writable view over the shared-source raw IPC mapping.
 // Caller serialization contract: callers MUST finish writing and commit or
 // release every active RawSlotLease (and join any writer threads) BEFORE
 // calling SharedSource::reset() or SharedSource::shutdown(). Both reset() and
 // shutdown() fail closed if any lease is still active. If SharedSource is
 // destroyed during abnormal unwind while a lease outlives it, mappingKeepAlive
 // defers munmap until the last RawSlotLease is released (zero use-after-unmap).
 struct RawSlotLease {
  uint32_t maxSamples=0;
  uint32_t channels=0;

  RawSlotLease()=default;
  RawSlotLease(const RawSlotLease&)=delete;
  RawSlotLease& operator=(const RawSlotLease&)=delete;
  RawSlotLease(RawSlotLease&& other) noexcept
   : maxSamples(other.maxSamples),
     channels(other.channels),
     control_(std::move(other.control_)),
     mappingOwner_(std::move(other.mappingOwner_)),
     token_(other.token_),
     base_(other.base_) {
   other.maxSamples=0;
   other.channels=0;
   other.token_=0;
   other.base_=nullptr;
  }
  RawSlotLease& operator=(RawSlotLease&& other) noexcept {
   if(this!=&other){
    release();
    maxSamples=other.maxSamples;
    channels=other.channels;
    control_=std::move(other.control_);
    mappingOwner_=std::move(other.mappingOwner_);
    token_=other.token_;
    base_=other.base_;
    other.maxSamples=0;
    other.channels=0;
    other.token_=0;
    other.base_=nullptr;
   }
   return *this;
  }
  ~RawSlotLease(){release();}

  explicit operator bool() const noexcept { return active(); }
  bool active() const noexcept {
   if(!control_||!base_)return false;
   std::lock_guard<std::mutex> lock(control_->mutex);
   return !control_->closed&&control_->active&&control_->token==token_&&
    control_->samples==maxSamples&&control_->channels==channels&&
    control_->base==base_;
  }
  void release() noexcept {
   if(control_){
    std::lock_guard<std::mutex> lock(control_->mutex);
    if(control_->active&&control_->token==token_){
     control_->active=false;
     ++control_->token;
     control_->samples=0;
     control_->channels=0;
    }
   }
   control_.reset();
   mappingOwner_.reset();
   token_=0;
   base_=nullptr;
   maxSamples=0;
   channels=0;
  }
  std::complex<float>* channel(uint32_t ch) {
   wire::require(control_&&base_&&ch<channels,"Shared source raw slot lease invalid or channel out of range");
   std::lock_guard<std::mutex> lock(control_->mutex);
   wire::require(!control_->closed&&control_->active&&control_->token==token_&&
    control_->samples==maxSamples&&control_->channels==channels&&
    control_->base==base_,"Shared source raw slot lease expired or invalidated");
   return base_+uint64_t(ch)*maxSamples;
  }
  const std::complex<float>* channel(uint32_t ch) const {
   wire::require(control_&&base_&&ch<channels,"Shared source raw slot lease invalid or channel out of range");
   std::lock_guard<std::mutex> lock(control_->mutex);
   wire::require(!control_->closed&&control_->active&&control_->token==token_&&
    control_->samples==maxSamples&&control_->channels==channels&&
    control_->base==base_,"Shared source raw slot lease expired or invalidated");
   return base_+uint64_t(ch)*maxSamples;
  }

 private:
  friend class SharedSource;
  struct Control {
   std::mutex mutex;
   bool active=false;
   bool closed=false;
   uint64_t token=0;
   uint32_t samples=0;
   uint32_t channels=0;
   std::complex<float>* base=nullptr;
   std::shared_ptr<void> mappingKeepAlive;
  };
  RawSlotLease(std::shared_ptr<Control> control,std::shared_ptr<void> mappingOwner,uint64_t token,
               std::complex<float>* base,uint32_t samples,uint32_t chCount) noexcept
   : maxSamples(samples),
     channels(chCount),
     control_(std::move(control)),
     mappingOwner_(std::move(mappingOwner)),
     token_(token),
     base_(base) {}
  std::shared_ptr<Control> control_;
  std::shared_ptr<void> mappingOwner_;
  uint64_t token_=0;
  std::complex<float>* base_=nullptr;
 };

 virtual ~SharedSource()=default;
 virtual std::unique_ptr<Session> createLane(const Config&,const GpuProcessOptions&)=0;
 virtual bool supportsRoleBinding()const noexcept=0;
 virtual void bindLaneInputOrder(size_t lane,const std::vector<uint32_t>& physical)=0;
 virtual wideband_gpu::Dispatch pushRaw(const wideband_gpu::Backend::InputView&,uint64_t first,uint64_t epoch)=0;
 virtual RawSlotLease acquireRawSlot(uint32_t samples,uint32_t channels)=0;
 virtual wideband_gpu::Dispatch commitRawSlot(RawSlotLease&& lease,uint64_t first,uint64_t epoch)=0;
 virtual void reset()=0;
 virtual void shutdown()=0;
 virtual uint64_t allocationLimitBytes()const{return 0;}
 virtual uint64_t mappingBytes()const{return 0;}

protected:
 using RawSlotControl=RawSlotLease::Control;
 static RawSlotLease makeRawSlotLease(std::shared_ptr<RawSlotControl> control,std::shared_ptr<void> mappingOwner,
                                      uint64_t token,std::complex<float>* base,uint32_t samples,uint32_t channels) noexcept {
  return RawSlotLease(std::move(control),std::move(mappingOwner),token,base,samples,channels);
 }
 static const std::shared_ptr<RawSlotControl>& rawSlotLeaseControl(const RawSlotLease& lease) noexcept {
  return lease.control_;
 }
 static uint64_t rawSlotLeaseToken(const RawSlotLease& lease) noexcept {
  return lease.token_;
 }
 static std::complex<float>* rawSlotLeaseBase(const RawSlotLease& lease) noexcept {
  return lease.base_;
 }
};
std::shared_ptr<SharedSource> createSharedSource(const wideband_gpu::Config&,const std::string&,const GpuProcessOptions&);
int runSharedSourceWorker(const SharedSourceFactory&);
}
