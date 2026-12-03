#pragma once
#include "GpuResidentWire.h"
#include "GpuWidebandChannelizer.h"
#include <mutex>

namespace blah2::resident {
struct SourceFrontendReceipt {
 uint32_t channelCount=0,rateHz=0;
 uint64_t epoch=0,firstSample=0,endSample=0,rawUploadedBytes=0,rawBlockCount=0,sourceLastEnd=0,
          intermediateD2HBytes=0,intermediateH2DBytes=0;
 uint32_t completedLaneMask=0,decimationOffset=0;
};
constexpr size_t sourceEvidenceOffset=1424,sourceEvidenceSize=88;
inline void writeSourceFrontend(Bytes frame,const SourceFrontendReceipt& r){
 wire::Writer w{frame};const size_t a=sourceEvidenceOffset;
 w.u32(a,1);w.u32(a+4,r.channelCount);w.u32(a+8,r.rateHz);
 w.u64(a+16,r.epoch);w.u64(a+24,r.firstSample);w.u64(a+32,r.endSample);
 w.u64(a+40,r.rawUploadedBytes);w.u64(a+48,r.rawBlockCount);w.u64(a+56,r.sourceLastEnd);
 w.u64(a+64,r.intermediateD2HBytes);w.u64(a+72,r.intermediateH2DBytes);
 w.u32(a+80,r.completedLaneMask);w.u32(a+84,r.decimationOffset);
}
inline SourceFrontendReceipt readSourceFrontend(ConstBytes frame){
 wire::Reader r{frame};const size_t a=sourceEvidenceOffset;
 wire::require(r.u32(a)==1&&!r.u32(a+12),"Shared capture receipt schema mismatch");
 return {r.u32(a+4),r.u32(a+8),r.u64(a+16),r.u64(a+24),r.u64(a+32),
   r.u64(a+40),r.u64(a+48),r.u64(a+56),r.u64(a+64),r.u64(a+72),r.u32(a+80),r.u32(a+84)};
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
class SharedSource {
public:
 virtual ~SharedSource()=default;
 virtual std::unique_ptr<Session> createLane(const Config&,const GpuProcessOptions&)=0;
 virtual wideband_gpu::Dispatch pushRaw(const wideband_gpu::Backend::InputView&,uint64_t first,uint64_t epoch)=0;
 virtual void reset()=0;
 virtual void shutdown()=0;
};
std::shared_ptr<SharedSource> createSharedSource(const wideband_gpu::Config&,const std::string&,const GpuProcessOptions&);
int runSharedSourceWorker(const SharedSourceFactory&);
}
