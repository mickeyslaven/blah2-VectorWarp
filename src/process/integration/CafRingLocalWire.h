#pragma once
// Optional local experiment for kernels hosted in the existing resident GPU worker.
#include "process/integration/CafRingSourceDigest.h"
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <stdexcept>
#if defined(__linux__)
#include <time.h>
#endif
namespace blah2::integration::caf_ring_trial {
// A common-clock diagnostic for processes in this job's Linux time namespace.
inline uint64_t queueTraceNs() noexcept {
#if defined(__linux__)
  static const bool enabled = [] {
    const char* value = std::getenv("VECTORWARP_CAF_RING_QUEUE_TRACE");
    return value && std::strcmp(value, "1") == 0;
  }();
  if (enabled) {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC, &t) == 0)
      return uint64_t(t.tv_sec) * 1000000000u + uint64_t(t.tv_nsec);
  }
#endif
  return 0;
}
inline bool servePreparedHistory() noexcept {
  static const bool enabled = [] {
    const char* value = std::getenv("VECTORWARP_CAF_RING_SERVE_PREPARED");
    return value && std::strcmp(value, "1") == 0;
  }();
  return enabled;
}
inline bool timingArm(){
  static const bool enabled=[] {const char* s=std::getenv("VECTORWARP_CAF_RING_TIMING_ARM");return s && std::strcmp(s,"1")==0;}();
  return enabled;
}
class HostSourceTotals {
  std::atomic<uint64_t> tiles_{0},requested_{0},materialized_{0};
public:
  void add(uint64_t requested,uint64_t materialized){tiles_.fetch_add(1,std::memory_order_relaxed);requested_.fetch_add(requested,std::memory_order_relaxed);materialized_.fetch_add(materialized,std::memory_order_relaxed);}
  ~HostSourceTotals(){if(tiles_)std::fprintf(stderr,"caf_ring_host_totals tiles=%llu requested=%llu materialized=%llu\n",
    (unsigned long long)tiles_.load(),(unsigned long long)requested_.load(),(unsigned long long)materialized_.load());}
};
inline HostSourceTotals& hostSourceTotals(){static HostSourceTotals totals;return totals;}

#if defined(__GNUC__) || defined(__clang__)
class __attribute__((visibility("default"))) CausalService {
#else
class CausalService {
#endif
public:
  virtual ~CausalService()=default;
  virtual void serveUntilControlReadable(int control)=0;
};
}
#if defined(__linux__)
#include <array>
#include <map>
#include <mutex>
#include <optional>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
namespace blah2::integration::caf_ring_trial::local {
inline void check(bool ok,const char* text){if(!ok)throw std::runtime_error(text);}
class Fd {
 int fd_=-1;
public:
 Fd()=default;
 explicit Fd(int f):fd_(f){check(f>=0,"CAF local descriptor unavailable");}
 ~Fd(){if(fd_>=0)::close(fd_);}
 Fd(const Fd&)=delete; Fd& operator=(const Fd&)=delete;
 Fd(Fd&& other) noexcept:fd_(other.fd_){other.fd_=-1;}
 int get()const{return fd_;}
};
inline constexpr uint64_t magic=0x3151505246414356ULL, maximum=256ULL<<20;
inline constexpr int seals=F_SEAL_WRITE|F_SEAL_GROW|F_SEAL_SHRINK|F_SEAL_SEAL;
using Nonce=std::array<uint64_t,2>;
inline Nonce nonce(){Nonce n{};check(getrandom(n.data(),sizeof(n),0)==sizeof(n) && (n[0]||n[1]),"CAF nonce unavailable");return n;}
struct Owner {pid_t pid;Nonce nonce; caf_source_hash::Function sourceHash;};
struct Owners {
 caf_source_hash::Function sourceHash=nullptr;
 bool allocationFailed=false;
 std::mutex mutex;
 std::map<pid_t,Nonce> children;
};
inline Owners& parentOwners(){static Owners state;return state;}
inline void bindParentSourceHash(caf_source_hash::Function sourceHash) {
 auto& s=parentOwners(); std::lock_guard<std::mutex> lock(s.mutex);s.sourceHash=sourceHash;
}
inline void remember(pid_t pid,const Nonce& token){
 auto& s=parentOwners();std::lock_guard<std::mutex> lock(s.mutex);try{s.children[pid]=token;}catch(const std::bad_alloc&){s.allocationFailed=true;}
}
inline void forget(pid_t pid,const Nonce& token){
 auto& s=parentOwners();std::lock_guard<std::mutex> lock(s.mutex);auto i=s.children.find(pid);
 if(i!=s.children.end() && i->second==token)s.children.erase(i);
}
inline std::optional<Owner> exclusiveOwner(){
 auto& s=parentOwners();std::lock_guard<std::mutex> lock(s.mutex);
 if(s.allocationFailed || s.children.size()!=1)return std::nullopt;
 const auto& sole=*s.children.begin();return Owner{sole.first,sole.second,s.sourceHash};
}
struct Packet {uint64_t tag=magic,kind=0,bytes=0;Nonce session{},owner{};uint64_t sourceBytes=0,verifiedBytes=0,residentBytes=0;};
static_assert(sizeof(Packet)==80);
class Memory {
 Fd fd_;
 void* address_=MAP_FAILED;
 size_t bytes_;
public:
 explicit Memory(size_t bytes):fd_(memfd_create("vw-caf-ring-tile",MFD_CLOEXEC|MFD_ALLOW_SEALING)),bytes_(bytes){
  check(bytes&&bytes<=maximum&&ftruncate(fd_.get(),off_t(bytes))==0,"CAF local input size refused");
  address_=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd_.get(),0);
  check(address_!=MAP_FAILED,"CAF local write mapping refused");
 }
 Memory(Fd fd,size_t bytes):fd_(std::move(fd)),bytes_(bytes){
  struct stat st{};const int actual=fcntl(fd_.get(),F_GET_SEALS);
  check(bytes&&bytes<=maximum&&fstat(fd_.get(),&st)==0&&st.st_size>=0&&uint64_t(st.st_size)==bytes&&
      actual>=0&&(actual&seals)==seals,"CAF local response is not immutable and bounded");
  address_=mmap(nullptr,bytes,PROT_READ,MAP_SHARED,fd_.get(),0);
  check(address_!=MAP_FAILED,"CAF local read mapping refused");
 }
 Memory(const Memory&)=delete;Memory& operator=(const Memory&)=delete;
 ~Memory(){if(address_!=MAP_FAILED)munmap(address_,bytes_);}
 void* data(){return address_;}size_t size()const{return bytes_;}int fd()const{return fd_.get();}
 void seal(){
  check(address_!=MAP_FAILED&&munmap(address_,bytes_)==0,"CAF local unmap failed");address_=MAP_FAILED;
  check(fcntl(fd_.get(),F_ADD_SEALS,seals)==0,"CAF local sealing failed");
 }
};
inline sockaddr_un address(const std::string& dir){
 struct stat st{};
 check(lstat(dir.c_str(),&st)==0 && S_ISDIR(st.st_mode) && st.st_uid==geteuid() && !(st.st_mode&077),
       "CAF private working directory unavailable");
 const auto path=dir+"/resident.sock";sockaddr_un addr{};addr.sun_family=AF_UNIX;
 check(path.size()<sizeof(addr.sun_path),"CAF socket path too long");
 std::memcpy(addr.sun_path,path.c_str(),path.size()+1);return addr;
}
inline void peer(int fd,pid_t expected=0){
 ucred cred{};socklen_t size=sizeof(cred);
 check(getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&size)==0&&size==sizeof(cred)&&cred.uid==geteuid()&&
       cred.pid>0&&(!expected||cred.pid==expected),"CAF local peer differs");
}
inline void wait(int fd,short event,int milliseconds=3000){
 pollfd p{fd,event,0};
 const auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(milliseconds);
 while(true){
  const auto left=std::chrono::duration_cast<std::chrono::milliseconds>(end-std::chrono::steady_clock::now()).count();
  check(left>0,"CAF local peer deadline");
  const int rc=poll(&p,1,int(left));if(rc<0&&errno==EINTR)continue;
  check(rc==1&&(p.revents&event),"CAF local peer unavailable");return;
 }
}
inline void send(int fd,const Packet& p,int memfd){
 iovec io{const_cast<Packet*>(&p),sizeof(p)};
 alignas(cmsghdr) std::array<unsigned char,CMSG_SPACE(sizeof(int))> aux{};
 msghdr msg{};msg.msg_iov=&io;msg.msg_iovlen=1;msg.msg_control=aux.data();msg.msg_controllen=aux.size();
 auto* c=CMSG_FIRSTHDR(&msg);c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;c->cmsg_len=CMSG_LEN(sizeof(int));
 std::memcpy(CMSG_DATA(c),&memfd,sizeof(memfd));wait(fd,POLLOUT);
 check(sendmsg(fd,&msg,MSG_NOSIGNAL|MSG_DONTWAIT)==sizeof(p),"CAF local packet send failed");
}
inline Fd receive(int fd,Packet& p){
 iovec io{&p,sizeof(p)};
 alignas(cmsghdr) std::array<unsigned char,CMSG_SPACE(sizeof(int))> aux{};
 msghdr msg{};msg.msg_iov=&io;msg.msg_iovlen=1;msg.msg_control=aux.data();msg.msg_controllen=aux.size();
 wait(fd,POLLIN);const auto n=recvmsg(fd,&msg,MSG_CMSG_CLOEXEC|MSG_DONTWAIT);
 int selected=-1;bool valid=true;
 for(auto* c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)){
  if(c->cmsg_level!=SOL_SOCKET || c->cmsg_type!=SCM_RIGHTS||c->cmsg_len<CMSG_LEN(sizeof(int))){valid=false;continue;}
  const auto count=(c->cmsg_len-CMSG_LEN(0))/sizeof(int);
  for(size_t i=0;i<count;++i){int f=-1;std::memcpy(&f,CMSG_DATA(c)+i*sizeof(int),sizeof(f));if(selected<0)selected=f;else{::close(f);valid=false;}}
 }
 Fd result(selected);
 check(n==sizeof(p)&&valid&&!(msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC))&&p.tag==magic&&p.bytes>0&&p.bytes<=maximum,
       "CAF local packet malformed");return result;
}
}
#endif
