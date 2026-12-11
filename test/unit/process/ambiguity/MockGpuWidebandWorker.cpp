#include "process/ambiguity/GpuWidebandProcess.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/mount.h>
#elif defined(__linux__)
#include <sys/vfs.h>
#endif
#include <thread>
#include <unistd.h>
#include <sys/socket.h>

namespace {
constexpr uint32_t magic=0x42574703;
struct Header{uint32_t tag=magic,inputRate=0,channels=0,maxInput=0,lanes=0,traceFrames=0,outputSlots=1,reserved=0;uint64_t bytes=0;char device[96]{};};
struct LaneWire{uint64_t frequency=0;uint32_t decimation=0,taps=0;double center=0;};
struct Frame{uint32_t tag=magic,op=1,samples=0,reserved=0;uint64_t sequence=0,first=0;};
struct Reply{uint32_t tag=magic,status=0,lanes=0,reserved=0;uint64_t sequence=0,gpuActivityNs=0;uint32_t samples[blah2::wideband_gpu::maxLanes]{};uint64_t first[blah2::wideband_gpu::maxLanes]{};uint8_t has[blah2::wideband_gpu::maxLanes]{};char reason[256]{};char device[256]{};};
uint64_t nowMonotonicNs(){return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());}
void logMockWake(){if(const char* path=std::getenv("VW_MOCK_WIDEBAND_WAKE_LOG");path&&*path){if(FILE* out=std::fopen(path,"a")){std::fputs("WAKE\n",out);std::fclose(out);}}}
void readAll(void* data,size_t bytes){auto*p=static_cast<char*>(data);while(bytes){auto n=read(3,p,bytes);if(n<=0)_exit(9);p+=n;bytes-=size_t(n);}}
int incoherentProgressWorker(){
  Header h;readAll(&h,sizeof(h));
  std::vector<uint32_t> decimation;
  for(uint32_t i=0;i<h.lanes;++i){
    LaneWire w;readAll(&w,sizeof(w));decimation.push_back(w.decimation);
    std::vector<double> taps(w.taps);readAll(taps.data(),taps.size()*sizeof(double));
  }
  auto* mapped=static_cast<unsigned char*>(mmap(nullptr,h.bytes,PROT_READ|PROT_WRITE,MAP_SHARED,4,0));
  if(mapped==MAP_FAILED)_exit(15);
  // Deliberately hold WorkerProgress writeSeq odd (1) and sequence mismatched
  // (999999) for the entire session so all 64 parent snapshot reads fail.
  if(h.bytes>=4096){
    auto* words=reinterpret_cast<uint64_t*>(mapped+(h.bytes-4096));
    words[0]=1ULL; // odd writeSeq => guaranteed incoherent snapshot
    words[1]=999999ULL; // mismatched sequence
  }
  Reply ready;ready.lanes=h.lanes;std::strcpy(ready.device,"mock-incoherent");
  send(3,&ready,sizeof(ready),MSG_NOSIGNAL);
  auto* shared=reinterpret_cast<std::complex<float>*>(mapped);
  const uint64_t inputEl=uint64_t(h.channels)*h.maxInput;
  for(;;){
    Frame frame;
    if(read(3,&frame,sizeof(frame))!=ssize_t(sizeof(frame)))break;
    if(frame.op==2)break;
    if(frame.op==4){
      logMockWake();
      Reply r;r.sequence=frame.sequence;r.lanes=h.lanes;r.gpuActivityNs=nowMonotonicNs();
      send(3,&r,sizeof(r),MSG_NOSIGNAL);
      continue;
    }
    Reply response;response.sequence=frame.sequence;response.lanes=h.lanes;
    uint64_t totalOut=0;
    uint64_t outOffset=0;
    for(uint32_t lane=0;lane<h.lanes;++lane){
      const uint32_t remainder=uint32_t(frame.first%decimation[lane]),first=remainder?decimation[lane]-remainder:0;
      const uint32_t count=first<frame.samples?1+(frame.samples-1-first)/decimation[lane]:0;
      response.samples[lane]=count;response.has[lane]=count!=0;
      response.first[lane]=count?frame.first+first:0;
      totalOut+=count;
      for(uint32_t ch=0;ch<h.channels;++ch){
        for(uint32_t s=0;s<count;++s)
          shared[inputEl+outOffset+ch*count+s]=shared[uint64_t(ch)*h.maxInput+first+s*decimation[lane]];
      }
      outOffset+=uint64_t(count)*h.channels;
    }
    response.gpuActivityNs=(frame.samples>0&&totalOut>0)?nowMonotonicNs():0ULL;
    send(3,&response,sizeof(response),MSG_NOSIGNAL);
  }
  munmap(mapped,h.bytes);
  return 0;
}
int customWorker(const std::string& mode){Header h;readAll(&h,sizeof(h));std::vector<uint32_t> decimation;for(uint32_t i=0;i<h.lanes;++i){LaneWire w;readAll(&w,sizeof(w));decimation.push_back(w.decimation);std::vector<double> taps(w.taps);readAll(taps.data(),taps.size()*sizeof(double));}Reply ready;ready.lanes=h.lanes;std::strcpy(ready.device,"mock-custom");send(3,&ready,sizeof(ready),0);Frame frame;readAll(&frame,sizeof(frame));Reply response;response.sequence=frame.sequence;response.lanes=h.lanes;for(uint32_t lane=0;lane<h.lanes;++lane){const uint32_t remainder=uint32_t(frame.first%decimation[lane]),first=remainder?decimation[lane]-remainder:0;response.samples[lane]=first<frame.samples?1+(frame.samples-1-first)/decimation[lane]:0;response.has[lane]=response.samples[lane]!=0;response.first[lane]=response.has[lane]?frame.first+first:0;}if(mode=="partial"){send(3,&response,sizeof(response)/2,0);std::this_thread::sleep_for(std::chrono::milliseconds(250));return 0;}if(mode=="partial-closed"){send(3,&response,sizeof(response)/2,0);return 0;}if(mode=="closed"){return 0;}if(mode=="error-reply"){response.status=1;std::strcpy(response.reason,"Mock wideband backend failed");send(3,&response,sizeof(response),0);return 0;}if(mode=="malformed-count")++response.samples[0];else if(mode=="malformed-first")++response.first[0];else if(mode=="malformed-has")response.has[0]=2;else if(mode=="malformed-total")response.samples[0]=UINT32_MAX;send(3,&response,sizeof(response),0);return 0;}
}

class Mock final:public blah2::wideband_gpu::Backend,
  public blah2::wideband_gpu::StageProgressBackend,
  public blah2::wideband_gpu::WakeableBackend
{
  blah2::wideband_gpu::Config config_;
  blah2::wideband_gpu::ProgressHook progressHook_=nullptr;
  void* progressContext_=nullptr;
public:
  explicit Mock(blah2::wideband_gpu::Config c):config_(std::move(c)){}
  std::string deviceName()const override{return "mock-wideband";}
  void reset()override{}
  void setProgressHook(blah2::wideband_gpu::ProgressHook hook,void* ctx)noexcept override{
    progressHook_=hook;progressContext_=ctx;
  }
  void wake()override{
    if(const char* path=std::getenv("VW_MOCK_WIDEBAND_WAKE_LOG");path&&*path){
      if(FILE* out=std::fopen(path,"a")){std::fputs("WAKE\n",out);std::fclose(out);}
    }
    if(progressHook_)progressHook_(progressContext_,uint32_t(blah2::wideband_gpu::WorkerStep::gpu_fence_done),0,0);
  }
  std::vector<blah2::wideband_gpu::LaneOutput> process(
    const std::vector<std::vector<std::complex<float>>>& input,uint64_t first)override{
    const char* mode=std::getenv("VW_MOCK_WIDEBAND_FAILURE");
    if(mode&&std::string(mode)=="hang")std::this_thread::sleep_for(std::chrono::milliseconds(250));
    if(mode&&std::string(mode)=="crash")_exit(7);
    std::vector<blah2::wideband_gpu::LaneOutput> result;
    size_t totalOut=0;
    for(const auto& lane:config_.lanes){blah2::wideband_gpu::LaneOutput out;out.frequencyHz=lane.frequencyHz;out.inputSamplesPerOutput=lane.decimation;out.channels.resize(input.size());for(size_t sample=0;sample<input.front().size();++sample)if((first+sample)%lane.decimation==0){if(!out.hasFirstInputSample){out.hasFirstInputSample=true;out.firstInputSample=first+sample;}for(size_t channel=0;channel<input.size();++channel)out.channels[channel].push_back(input[channel][sample]);}totalOut+=out.channels.empty()?0:out.channels.front().size();result.push_back(std::move(out));}
    if(progressHook_&&!input.empty()&&!input.front().empty()&&totalOut>0)
      progressHook_(progressContext_,uint32_t(blah2::wideband_gpu::WorkerStep::gpu_fence_done),totalOut,0);
    return result;
  }
};

// Regression double for the optional module capability. Its owned-output entry
// points fail, proving the isolated worker actually consumes the borrowed view.
class BorrowedMock final:public blah2::wideband_gpu::Backend,
  public blah2::wideband_gpu::BorrowedOutputBackend
{
  blah2::wideband_gpu::Plan plan_;
  std::vector<std::complex<float>> values_;
  unsigned calls_=0;
public:
  explicit BorrowedMock(const blah2::wideband_gpu::Config& c):plan_(c){}
  std::string deviceName()const override{return "mock-wideband-borrowed";}
  void reset()override{plan_.reset();values_.clear();}
  std::vector<blah2::wideband_gpu::LaneOutput> process(
    const std::vector<std::vector<std::complex<float>>>&,uint64_t)override{
    throw std::runtime_error("Borrowed worker used owned output");
  }
  std::vector<blah2::wideband_gpu::LaneOutput> processView(
    const InputView&,uint64_t)override{
    throw std::runtime_error("Borrowed worker used owned output view");
  }
  blah2::wideband_gpu::BorrowedOutput processBorrowed(
    const InputView& input,uint64_t first)override{
    const char* raw=std::getenv("VW_MOCK_WIDEBAND_FAILURE");
    const std::string mode=raw?raw:"";
    ++calls_;
    if(calls_==2&&mode=="borrowed-second-crash")_exit(7);
    if(calls_==2&&mode=="borrowed-second-hang")
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    auto dispatch=plan_.prepare(first,input.samples);
    values_.resize(dispatch.outputElements);
    for(const auto& lane:dispatch.lanes)
      for(size_t channel=0;channel<input.channels.size();++channel)
        for(size_t sample=0;sample<lane.outputSamples;++sample)
          values_[lane.outputOffset+channel*lane.outputSamples+sample]=
            input.channels[channel][lane.firstRemainder+sample*lane.decimation];
    blah2::wideband_gpu::BorrowedOutput result{std::move(dispatch),
      values_.empty()?nullptr:values_.data()};
    if(mode=="borrowed-null")result.data=nullptr;
    else if(mode=="borrowed-total")result.dispatch.outputElements=UINT32_MAX;
    else if(mode=="borrowed-first")++result.dispatch.firstInputSample;
    else if(mode=="borrowed-input")++result.dispatch.inputSamples;
    else if(mode=="borrowed-lanes")result.dispatch.lanes.pop_back();
    else if(mode=="borrowed-offset")++result.dispatch.lanes[0].outputOffset;
    else if(mode=="borrowed-count")++result.dispatch.lanes[0].outputSamples;
    else if(mode=="borrowed-remainder")++result.dispatch.lanes[0].firstRemainder;
    else if(mode=="borrowed-decimation")++result.dispatch.lanes[0].decimation;
    else if(calls_==2&&mode=="borrowed-second-malformed")++result.dispatch.outputElements;
    return result;
  }
};
int main(){
  if(const char* inherited=std::getenv("VW_MOCK_WIDEBAND_INHERITED_FD")){
    errno=0;
    if(fcntl(std::atoi(inherited),F_GETFD)!=-1||errno!=EBADF)return 10;
    if(fcntl(3,F_GETFD)<0||fcntl(4,F_GETFD)<0)return 11;
  }
  if(std::getenv("VW_MOCK_WIDEBAND_CLOSED_STD"))
    for(int fd=0;fd<3;++fd){errno=0;if(fcntl(fd,F_GETFD)!=-1||errno!=EBADF)return 12;}
  const bool checkBacking=std::getenv("VW_MOCK_WIDEBAND_CHECK_BACKING")!=nullptr;
  if(checkBacking){
    struct stat st{};
    if(fstat(4,&st))return 16;
#ifdef __APPLE__
    struct statfs sfs{};
    char path[PATH_MAX]{};
    // Anonymous POSIX shm objects have no vnode, no filesystem path, st_dev==0,
    // and are not regular disk files (unlike unlinked /tmp APFS mkstemp files).
    if(st.st_dev!=0||S_ISREG(st.st_mode)||fstatfs(4,&sfs)==0||fcntl(4,F_GETPATH,path)==0)
      return 17;
#elif defined(__linux__)
    struct statfs sfs{};
    if(fstatfs(4,&sfs)||static_cast<unsigned long>(sfs.f_type)!=0x01021994UL)
      return 17;
#endif
  }
  const char* raw=std::getenv("VW_MOCK_WIDEBAND_FAILURE");const std::string mode=raw?raw:"";if(mode=="incoherent-progress")return incoherentProgressWorker();if(mode=="startup-hang")std::this_thread::sleep_for(std::chrono::milliseconds(250));if(mode=="startup-crash")_exit(8);if(mode=="partial"||mode=="partial-closed"||mode=="closed"||mode=="error-reply"||mode.rfind("malformed-",0)==0)return customWorker(mode);
  if(mode=="legacy-reply"){
    Header header;readAll(&header,sizeof(header));
    for(uint32_t i=0;i<header.lanes;++i){
      LaneWire lane;readAll(&lane,sizeof(lane));
      std::vector<double> taps(lane.taps);readAll(taps.data(),taps.size()*sizeof(double));
    }
    Reply reply;reply.tag=0x42574702;
    return send(3,&reply,sizeof(reply),MSG_NOSIGNAL)==ssize_t(sizeof(reply))?0:14;
  }
  if(mode=="startup-no-read"){
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    return 13;
  }
  return blah2::wideband_gpu::runWorker([checkBacking](const auto& c,const auto&)
    ->std::unique_ptr<blah2::wideband_gpu::Backend>{
#ifdef __APPLE__
    if(checkBacking&&(fcntl(4,F_GETFD)>=0||errno!=EBADF))
      throw std::runtime_error("Wideband GPU worker retained descriptor 4 after mapping");
#else
    (void)checkBacking;
#endif
    if(std::getenv("VW_MOCK_WIDEBAND_BORROWED"))return std::make_unique<BorrowedMock>(c);
    return std::make_unique<Mock>(c);
  });
}
