#pragma once
// Shared wire contract for the optional Network IQ receiver and acquisition sender.
#include <zmq.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <complex>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

namespace blah2::network {
using IQ = std::complex<float>;
constexpr size_t block = 4096;
constexpr size_t pairBytes = 16;
constexpr size_t maxPairs = 65536;
static_assert(sizeof(IQ) == 8 && std::numeric_limits<float>::is_iec559);
inline void check(bool ok, const char* error) { if (!ok) throw std::runtime_error(error); }

struct Address {
  std::string mode, endpoint, station;
  explicit Address(const std::string& uri) {
    const uint32_t endian = 1;
    check(*reinterpret_cast<const unsigned char*>(&endian) == 1, "Network IQ requires little endian float32");
    const auto sep = uri.find("://");
    mode = uri.substr(0, sep);
    check(sep != std::string::npos && (mode=="gnuradio" || mode=="pairs" || mode=="vwiq"),
      "Select gnuradio, pairs or vwiq as the Network IQ format");
    const auto start = sep + 3;
    const auto path = uri.find('/', start);
    const auto host = uri.substr(start, path-start);
    check(host.compare(0,10,"127.0.0.1:")==0, "Use 127.0.0.1 and a local forwarded port");
    const auto port = host.substr(10);
    check(!port.empty() && port.size()<=5 && port.find_first_not_of("0123456789")==std::string::npos &&
          port[0]!='0' && std::stoul(port)>=1024 && std::stoul(port)<=65535, "Choose a port from 1024 to 65535");
    endpoint = "tcp://" + host;
    if (mode == "vwiq") {
      if (path!=std::string::npos) station=uri.substr(path+1);
      check(!station.empty() && station.size()<=31 &&
        station.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-")==std::string::npos,
        "Use a station ID of 1 to 31 lowercase letters, digits, underscores or hyphens");
    } else check(path==std::string::npos, "GNU Radio streams take a host and port only");
  }
};

// VWIQ1 contains two planar, unconditioned complex float32 channels in physical order.
// Flags bit 0 denotes hardware sample continuity. Device ticks never imply UTC.
struct Frame {
  char magic[8] = {'V','W','I','Q','1',0,0,0};
  uint32_t rate=0, frequency=0, count=0, flags=0;
  uint64_t stream=0, epoch=0, first=0;
  int64_t epochTick=0;
  char station[32]{};
  void validate(const Address& address, size_t bytes, uint32_t fs, uint32_t fc) const {
    Frame expected;
    std::memcpy(expected.station,address.station.data(),address.station.size());
    check(!std::memcmp(magic,expected.magic,8) && !std::memcmp(station,expected.station,32) &&
          stream && rate==fs && frequency==fc && count && count<=maxPairs && flags<=1 &&
          first<=UINT64_MAX-count && bytes==sizeof(Frame)+count*pairBytes,
          "VWIQ stream identity, rate, frequency or length mismatch");
  }
};
static_assert(sizeof(Frame)==88 && offsetof(Frame,station)==56);
struct Context {
  void* value = zmq_ctx_new();
  Context() { check(value,"Cannot create ZeroMQ context"); }
  Context(const Context&)=delete;
  ~Context() { zmq_ctx_term(value); }
};
struct Socket {
  void* value;
  Socket(Context& context,int type):value(zmq_socket(context.value,type)){
    check(value,"Cannot create ZeroMQ socket");
    int linger=0;
    zmq_setsockopt(value,ZMQ_LINGER,&linger,sizeof(linger));
  }
  Socket(const Socket&)=delete;
  ~Socket(){ zmq_close(value); }
  template<class T> void option(int key,T val) {
    check(zmq_setsockopt(value,key,&val,sizeof(val))==0,"Cannot configure Network IQ socket");
  }
};
}
