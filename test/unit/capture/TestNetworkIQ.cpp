// Exercise the packaged receiver via its loader and a real loopback PUSH socket.
#include "capture/NetworkFrame.h"
#include "capture/ReceiverLoader.h"
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace blah2::network;
using namespace std::chrono_literals;
using Bytes = std::vector<unsigned char>;

int pickFreePort() {
  int fd=::socket(AF_INET,SOCK_STREAM,0);
  check(fd>=0,"Cannot allocate probe socket");
  sockaddr_in addr{};
  addr.sin_family=AF_INET;
  addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  addr.sin_port=0;
  socklen_t len=sizeof(addr);
  bool ok=::bind(fd,reinterpret_cast<sockaddr*>(&addr),len)==0 &&
    ::getsockname(fd,reinterpret_cast<sockaddr*>(&addr),&len)==0;
  ::close(fd);
  check(ok,"Cannot reserve ephemeral loopback port");
  return ntohs(addr.sin_port);
}

template<class Condition> void waitFor(Condition ready, const char* error, int maxWaitMs=3000) {
  const int steps=std::max(1,maxWaitMs/10);
  for (int n=0; n<steps; ++n) {
    if (ready()) return;
    std::this_thread::sleep_for(10ms);
  }
  throw std::runtime_error(error);
}

void exercise(const std::string& mode, int port, int pacing=0) {
  const std::string uri=mode+"://127.0.0.1:"+std::to_string(port)+(mode=="vwiq"?"/test":"");
  Address address(uri);
  bool recording=false;
  Blah2ReceiverConfig config;
  config.frequency=551000000;
  config.sampleRate=pacing?100000:mode=="vwiq"?2000000:819200;
  config.address=uri.c_str();
  config.recordingPath="";
  config.saveIq=&recording;
  auto rx=blah2::load_receiver("NetworkIQ",config);
  IqData a(2*maxPairs), b(2*maxPairs);
  a.enable_float_capture(block,4);
  b.enable_float_capture(block,4);
  std::exception_ptr failure;
  rx->start();
  std::thread input([&]{
    try { rx->process(&a,&b); }
    catch (...) { failure=std::current_exception(); }
  });
  try {
    Context context;
    Socket tx(context,ZMQ_PUSH), events(context,ZMQ_PAIR);
    constexpr auto monitor="inproc://test-network-iq";
    check(zmq_socket_monitor(tx.value,monitor,ZMQ_EVENT_DISCONNECTED|ZMQ_EVENT_HANDSHAKE_SUCCEEDED)==0 &&
          zmq_connect(events.value,monitor)==0,"PUSH monitor failed");
    auto expectEvent=[&](uint16_t expected) {
      const auto deadline=std::chrono::steady_clock::now()+2500ms;
      auto readPart=[&](void* dst,size_t size) {
        for (;;) {
          const auto left=std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline-std::chrono::steady_clock::now()).count();
          check(left>0,"PUSH event timed out");
          events.option(ZMQ_RCVTIMEO,static_cast<int>(left));
          int n=zmq_recv(events.value,dst,size,0);
          if (n>=0 || errno!=EINTR) return n;
        }
      };
      for (;;) {
        uint16_t event=0;
        check(readPart(&event,sizeof(event))>=2 && readPart(nullptr,0)>=0,"PUSH monitor read failed");
        if (event==expected) return;
        // A connection attempt can close before its handshake completes.
        check(event==ZMQ_EVENT_DISCONNECTED,"Unexpected PUSH handshake");
      }
    };
    tx.option(ZMQ_IMMEDIATE,1);
    tx.option(ZMQ_SNDTIMEO,2500);
    check(zmq_connect(tx.value,address.endpoint.c_str())==0,"PUSH connection failed");
    expectEvent(ZMQ_EVENT_HANDSHAKE_SUCCEEDED);
    auto send=[&](const Bytes& bytes) {
      check(zmq_send(tx.value,bytes.data(),bytes.size(),0)==int(bytes.size()),"PUSH timeout");
    };
    if (pacing) {
      // At the minimum supported rate a single legal vector batch can span
      // an entire measurement window. Pace before (+) or after (-) sending.
      const uint32_t large=16*block, small=13*block;
      const auto tick=[&](uint32_t n) {
        std::this_thread::sleep_for(std::chrono::microseconds(10*n));
      };
      for (unsigned i=0; i<7; ++i) {
        const uint32_t n=i%2?small:large;
        if (i) tick(pacing>0?n:(i%2?large:small));
        send(Bytes(n*pairBytes));
        if (i<2) {
          const auto skipped=std::to_string(i?large+small:large);
          waitFor([&]{return blah2::receiver_health(rx).find("\"warmupPairs\":\""+skipped+"\"")!=std::string::npos;},
            "Variable-size raw warmup did not drain");
        } else {
          waitFor([&]{std::lock_guard<IqData> x(a),y(b);
            return a.get_length()==n && b.get_length()==n;
          },"Variable-size raw input failed to qualify or stay live");
          std::lock_guard<IqData> x(a),y(b);
          a.clear(); b.clear();
        }
      }
      rx->stop(); input.join();
      if (failure) std::rethrow_exception(failure);
      return;
    }
    constexpr size_t count=2*block;
    const size_t stride=mode=="pairs"?1:mode=="gnuradio"?block:count;
    const size_t offset=mode=="vwiq"?sizeof(Frame):0;
    auto packet=[&](uint64_t first, float tag) {
      Bytes bytes(offset+count*pairBytes);
      Frame frame;
      frame.rate=config.sampleRate; frame.frequency=config.frequency;
      frame.stream=1; frame.epoch=7; frame.first=first; frame.count=count; frame.flags=1;
      std::memcpy(frame.station,"test",4);
      if (offset) std::memcpy(bytes.data(),&frame,sizeof(frame));
      for (size_t i=0;i<count;++i) {
        IQ samples[2]={{tag,float(i)},{-tag,-float(i)}};
        const size_t index=2*(i/stride)*stride+i%stride;
        for (size_t c=0;c<2;++c)
          std::memcpy(bytes.data()+offset+(index+c*stride)*sizeof(IQ),&samples[c],sizeof(IQ));
      }
      return bytes;
    };
    auto verify=[&](float tag) {
      waitFor([&]{std::lock_guard<IqData> x(a),y(b);
        return a.get_length()==count && b.get_length()==count;
      },"Wrong channel length");
      std::lock_guard<IqData> x(a),y(b);
      auto left=a.take_all_float(), right=b.take_all_float();
      for(size_t i=0;i<count;++i)
        check(left.at(i)==IQ(tag,float(i)) && right.at(i)==IQ(-tag,-float(i)),"Wrong sample or channel");
    };
    uint64_t skipped=0;
    auto startStream=[&](float tag) {
      const auto bytes=packet(0,tag);
      if (offset) { send(bytes); return; }
      // Wait for each packet to drain, including over an actual reconnect.
      // No provisional samples may reach the FIFO or the sample clock.
      auto push=[&](const Bytes& part) {
        send(part);
        const auto deadline=std::chrono::steady_clock::now()+2500ms;
        const auto expected="\"warmupPairs\":\""+std::to_string(skipped+count)+"\"";
        while (!rx->sample_time_position().available) {
          if (blah2::receiver_health(rx).find(expected)!=std::string::npos) {
            skipped+=count;
            std::lock_guard<IqData> x(a),y(b);
            check(!a.get_length() && !b.get_length(),"Warmup leaked into the CPI buffers");
            return false;
          }
          if (std::chrono::steady_clock::now()>=deadline)
            throw std::runtime_error(mode+" input drain timed out at stream "+std::to_string(tag)+
              ", expected "+expected+", got "+blah2::receiver_health(rx));
          std::this_thread::sleep_for(1ms);
        }
        return true;
      };
      const auto cold=packet(0,-9);
      for (int i=0;i<6;++i) check(!push(cold),"Startup burst was accepted");
      if (tag==1) {
        // Force one complete half-rate window and then an interruption.
        const auto until=std::chrono::steady_clock::now()+650ms;
        do {
          std::this_thread::sleep_for(20ms);
          check(!push(cold),"Wrong-rate source was accepted");
        } while (std::chrono::steady_clock::now()<until);
        check(blah2::receiver_health(rx).find("Incoming IQ rate unstable")!=std::string::npos,
          "Missing wrong-rate explanation");
        std::this_thread::sleep_for(160ms);
      }
      const auto begin=std::chrono::steady_clock::now();
      auto at=begin;
      while (!push(bytes)) {
        check(std::chrono::steady_clock::now()-begin<5s,"Paced stream never qualified");
        at+=10ms;
        std::this_thread::sleep_until(at);
      }
      check(std::chrono::steady_clock::now()-begin>=950ms,"Skipped stable-rate qualification");
      check(rx->sample_time_position().nextSample==count,"Raw sample clock includes discarded samples");
      const auto health=blah2::receiver_health(rx);
      check(health.find("\"warmingUp\":false")!=std::string::npos &&
        health.find("\"warmupPairs\":\""+std::to_string(skipped)+"\"")!=std::string::npos,
        "Incorrect warmup accounting");
    };
    startStream(1);
    verify(1);
    const auto epoch=rx->processing_epoch();
    if (offset) {
      // During a consumer rebind, the producer must wait for the final
      // paired capacity before deciding whether the next block can fit.
      std::lock_guard<IqData> x(a),y(b);
      a.set_capacity_unlocked(block);
      b.set_capacity_unlocked(block);
      send(packet(count,2));
      std::this_thread::sleep_for(50ms);
      a.set_capacity_unlocked(32768);
      b.set_capacity_unlocked(32768);
    } else send(packet(count,2));
    waitFor([&]{return rx->sample_time_position().nextSample==2*count;},"Missing second block");
    if (offset) {
      send(packet(2*count+64,3));
      waitFor([&]{return rx->processing_epoch()>epoch;},"Missing gap reset");
      verify(3);
      check(blah2::receiver_health(rx).find("\"knownMissingPairs\":\"64\"")!=std::string::npos,"Gap count");
      check(blah2::receiver_health(rx).find("\"discardedPairs\":\"8192\"")!=std::string::npos,"FIFO discard count");
      check(rx->sample_time_position().nextSample==3*count+64,"Missing source position");
    } else {
      // A long pause on a still-connected socket starts a new epoch. Even a
      // persistently slow input must report its rate rather than hang at zero.
      const auto slow=packet(0,-7);
      for (int i=0;i<6;++i) {
        std::this_thread::sleep_for(150ms);
        send(slow);
        skipped+=count;
        waitFor([&]{return blah2::receiver_health(rx).find("\"warmupPairs\":\""+
          std::to_string(skipped)+"\"")!=std::string::npos;},"Missing pause or slow-stream reset");
      }
      check(rx->processing_epoch()>epoch && !rx->sample_time_position().available,
        "Raw dropout kept a stale epoch");
      check(blah2::receiver_health(rx).find("Incoming IQ rate unstable")!=std::string::npos,
        "Slow source did not report a mismatch");
      startStream(3);
      verify(3);
    }
    check(blah2::receiver_health(rx).find("\"reconnects\":0,")!=std::string::npos,
      "An in-band gap is not a socket reconnect");
    const auto next=rx->processing_epoch();
    auto bad=packet(3*count+64,4);
    if (offset) bad[offsetof(Frame,station)]='x';
    else if (stride==1) bad.pop_back();
    else {
      const float nan=std::numeric_limits<float>::quiet_NaN();
      std::memcpy(bad.data(),&nan,sizeof(nan));
    }
    send(bad);
    waitFor([&]{return rx->processing_epoch()>next;},"Malformed frame accepted");
    check(blah2::receiver_health(rx).find("\"invalidMessages\":1")!=std::string::npos,"No error counter");
    check(!rx->sample_time_position().available,"Stale source position");
    // Rejection precedes socket teardown. Wait for the real peer disconnect
    // and automatic reconnect so no warmup packet goes to the retiring pipe.
    expectEvent(ZMQ_EVENT_DISCONNECTED);
    expectEvent(ZMQ_EVENT_HANDSHAKE_SUCCEEDED);
    startStream(5);
    verify(5);
    check(blah2::receiver_health(rx).find("\"reconnects\":1,")!=std::string::npos,"No recovery status");
    if (offset) {
      {
        std::lock_guard<IqData> x(a),y(b);
        b.set_capacity_unlocked(block);
      }
      const auto beforeFull=rx->processing_epoch();
      send(packet(count,6));
      waitFor([&]{return rx->processing_epoch()>beforeFull;},"Overfull input accepted");
      check(!rx->sample_time_position().available &&
        blah2::receiver_health(rx).find("IQ queue overflow")!=std::string::npos,"Missing overflow status");
    }
    rx->stop(); input.join();
    check(!rx->sample_time_position().available &&
      blah2::receiver_health(rx).find("\"receiving\":false")!=std::string::npos,"Stopped receiver remains active");
    if (failure) std::rethrow_exception(failure);
    std::cout<<mode<<" sample order, discontinuity and recovery passed\n";
  } catch (...) {
    rx->stop();
    if (input.joinable()) input.join();
    if (failure) std::rethrow_exception(failure);
    throw;
  }
}
void exerciseEdgeCases() {
  // 1) Invalid URI and sample-rate bounds fail closed.
  for (const char* badUri : {"gnuradio://0.0.0.0:5555", "gnuradio://127.0.0.1:80",
      "gnuradio://127.0.0.1:5555/extra", "vwiq://127.0.0.1:5555",
      "vwiq://127.0.0.1:5555/UPPER", "udp://127.0.0.1:5555"}) {
    bool rejected=false;
    try { Address ignored(badUri); (void)ignored; }
    catch (const std::runtime_error&) { rejected=true; }
    check(rejected, "Invalid NetworkIQ URI was accepted");
  }
  for (uint32_t badRate : {99999u, 61440001u}) {
    bool recording=false;
    const std::string uri="gnuradio://127.0.0.1:"+std::to_string(pickFreePort());
    Blah2ReceiverConfig cfg;
    cfg.frequency=551000000; cfg.sampleRate=badRate; cfg.address=uri.c_str();
    cfg.recordingPath=""; cfg.saveIq=&recording;
    bool rejected=false;
    try { auto ignored=blah2::load_receiver("NetworkIQ",cfg); (void)ignored; }
    catch (const std::runtime_error&) { rejected=true; }
    check(rejected, "Out-of-bounds NetworkIQ sample rate was accepted");
  }

  // 2) Multi-sender conflict on a single gnuradio:// port is rejected.
  {
    const int port=pickFreePort();
    const std::string uri="gnuradio://127.0.0.1:"+std::to_string(port);
    Address address(uri);
    bool recording=false;
    Blah2ReceiverConfig cfg;
    cfg.frequency=551000000; cfg.sampleRate=819200; cfg.address=uri.c_str();
    cfg.recordingPath=""; cfg.saveIq=&recording;
    auto rx=blah2::load_receiver("NetworkIQ",cfg);
    IqData a(2*maxPairs), b(2*maxPairs);
    rx->start();
    std::exception_ptr failure;
    std::thread input([&]{ try { rx->process(&a,&b); } catch (...) { failure=std::current_exception(); } });
    try {
      Context ctx;
      Socket s1(ctx,ZMQ_PUSH), s2(ctx,ZMQ_PUSH);
      s1.option(ZMQ_IMMEDIATE,1); s2.option(ZMQ_IMMEDIATE,1);
      check(zmq_connect(s1.value,address.endpoint.c_str())==0,"First sender connect failed");
      std::this_thread::sleep_for(120ms);
      check(zmq_connect(s2.value,address.endpoint.c_str())==0,"Second sender connect failed");
      waitFor([&]{ return blah2::receiver_health(rx).find("Use only one sender per port")!=std::string::npos; },
        "Duplicate sender conflict was not detected");
      rx->stop(); input.join();
      if (failure) std::rethrow_exception(failure);
    } catch (...) {
      rx->stop();
      if (input.joinable()) input.join();
      throw;
    }
  }

  // 3) 2-second idle timeout on connected vwiq:// resets cleanly.
  {
    const int port=pickFreePort();
    const std::string uri="vwiq://127.0.0.1:"+std::to_string(port)+"/idle";
    Address address(uri);
    bool recording=false;
    Blah2ReceiverConfig cfg;
    cfg.frequency=551000000; cfg.sampleRate=2000000; cfg.address=uri.c_str();
    cfg.recordingPath=""; cfg.saveIq=&recording;
    auto rx=blah2::load_receiver("NetworkIQ",cfg);
    IqData a(2*maxPairs), b(2*maxPairs);
    rx->start();
    std::exception_ptr failure;
    std::thread input([&]{ try { rx->process(&a,&b); } catch (...) { failure=std::current_exception(); } });
    try {
      Context ctx;
      Socket tx(ctx,ZMQ_PUSH);
      tx.option(ZMQ_IMMEDIATE,1); tx.option(ZMQ_SNDTIMEO,2500);
      check(zmq_connect(tx.value,address.endpoint.c_str())==0,"Idle timeout connect failed");
      Bytes pkt(sizeof(Frame)+block*pairBytes,0);
      Frame frame;
      frame.rate=cfg.sampleRate; frame.frequency=cfg.frequency;
      frame.stream=9; frame.epoch=1; frame.first=0; frame.count=block; frame.flags=1;
      std::memcpy(frame.station,"idle",4);
      std::memcpy(pkt.data(),&frame,sizeof(frame));
      check(zmq_send(tx.value,pkt.data(),pkt.size(),0)==int(pkt.size()),"Idle timeout send failed");
      waitFor([&]{ return rx->sample_time_position().available; },"Initial vwiq frame was not admitted");
      waitFor([&]{ return !rx->sample_time_position().available &&
        blah2::receiver_health(rx).find("No IQ for two seconds")!=std::string::npos; },
        "2-second idle timeout did not reset receiver", 6000);
      rx->stop(); input.join();
      if (failure) std::rethrow_exception(failure);
    } catch (...) {
      rx->stop();
      if (input.joinable()) input.join();
      throw;
    }
  }
  std::cout<<"NetworkIQ URI, rate-bounds, multi-sender and 2s idle-timeout checks passed\n";
}
}

int main() {
  try {
    for (auto mode:{"gnuradio","pairs","vwiq"}) exercise(mode,pickFreePort());
    for (int pace:{-1,1}) exercise("gnuradio",pickFreePort(),pace);
    exerciseEdgeCases();
    return 0;
  } catch(const std::exception& error) {
    std::cerr<<error.what()<<'\n';
    return 1;
  }
}
