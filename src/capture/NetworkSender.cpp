// Acquisition-only executable. Reuse the installed receiver factory and UHD sample clock.
#include "Capture.h"
#include "NetworkFrame.h"
#include <csignal>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>
#include <unistd.h>

volatile sig_atomic_t STOP_SIGNAL=0;
namespace {
using namespace blah2::network;
using Clock=std::chrono::steady_clock;
constexpr size_t chunk=block*4;

class Publisher {
  Context context;
  Socket push{context,ZMQ_PUSH};
  std::vector<unsigned char> packet;
public:
  Frame header;
  Publisher(const Address& destination,uint32_t rate,uint32_t frequency) {
    check(destination.mode=="vwiq" && rate && frequency,"Use a vwiq destination and nonzero rate and frequency");
    std::random_device rng;
    header.stream=(uint64_t(rng())<<32) | rng() | 1;
    header.rate=rate; header.frequency=frequency;
    std::memcpy(header.station,destination.station.data(),destination.station.size());
    push.option(ZMQ_IMMEDIATE,1);
    push.option(ZMQ_LINGER,1000);
    push.option(ZMQ_SNDHWM,8);
    push.option(ZMQ_SNDTIMEO,250);
    check(zmq_connect(push.value,destination.endpoint.c_str())==0,"Network IQ connection failed");
    zmq_pollitem_t ready{push.value,0,ZMQ_POLLOUT,0};
    check(zmq_poll(&ready,1,5000)>0,"Start the Network IQ receiver or tunnel first");
  }
  void send(const IQ* a,const IQ* b,size_t count) {
    check(count && count<=chunk && header.first<=UINT64_MAX-count,"Invalid sender interval");
    header.count=uint32_t(count);
    packet.resize(sizeof(Frame)+count*pairBytes);
    std::memcpy(packet.data(),&header,sizeof(header));
    auto* samples=packet.data()+sizeof(header);
    std::memcpy(samples,a,8*count); std::memcpy(samples+8*count,b,8*count);
    check(zmq_send(push.value,packet.data(),packet.size(),0)==int(packet.size()),
      "Network IQ backpressure or disconnect. Check link capacity before restarting.");
    header.first+=count;
  }
};

void sendRecording(Publisher& out,ryml::NodeRef replay) {
  std::string file;
  replay["file"] >> file;
  blah2::ReplayOptions options;
  options.receiver="Usrp"; options.channels=2;
  options.frequency=out.header.frequency;options.sampleRate=out.header.rate;
  if (replay.has_child("format")) replay["format"] >> options.format;
  if (replay.has_child("legacy_block_samples")) replay["legacy_block_samples"] >> options.legacyBlockSamples;
  if (replay.has_child("provenance")) replay["provenance"] >> options.provenanceMode;
  if (replay.has_child("recording_sha256")) replay["recording_sha256"] >> options.expectedRecordingSha256;
  if (replay.has_child("acquisition_sha256")) replay["acquisition_sha256"] >> options.expectedAcquisitionSha256;
  blah2::RecordingReader input(file,options);
  blah2::IqBlock channels;
  bool repeat=false;
  if (replay.has_child("loop")) replay["loop"] >> repeat;
  do {
    const auto start=Clock::now();
    while(!STOP_SIGNAL && input.read(channels)) {
      for(size_t pos=0;!STOP_SIGNAL && pos<channels[0].size();pos+=chunk) {
        const size_t n=std::min(chunk,channels[0].size()-pos);
        out.send(channels[0].data()+pos,channels[1].data()+pos,n);
        std::this_thread::sleep_until(start+std::chrono::duration<double>(double(out.header.first)/out.header.rate));
      }
    }
    if(!repeat || STOP_SIGNAL) break;
    ++out.header.epoch; out.header.first=0; input.rewind();
  } while(true);
}

void sendLive(Publisher& out,ryml::NodeRef device) {
  std::string type;
  device["type"] >> type;
  check(type=="Usrp","Live Network IQ sending currently requires a two-channel USRP");
  Capture capture(type,out.header.rate,out.header.frequency,"");
  auto radio=capture.factory_source(type,device);
  // About a quarter second of storage, bounded independently of receiver latency.
  auto cap=std::clamp<uint32_t>(out.header.rate/4,chunk*4,8*1024*1024);
  IqData a(cap),b(cap);
  a.enable_float_capture(chunk,4); b.enable_float_capture(chunk,4);
  radio->start();
  std::exception_ptr failure;
  std::atomic<bool> done{false};
  std::thread input([&]{
    try {radio->process(&a,&b);} catch(...){ failure=std::current_exception(); }
    done=true;
  });
  std::exception_ptr transport;
  try {
    std::vector<IQ> x(chunk),y(chunk);
    while(!STOP_SIGNAL && !done) {
      FloatCaptureBlockBatch left,right;
      {
        std::lock_guard<IqData> l(a),r(b);
        const size_t queued=a.get_length();
        check(queued==b.get_length(),"Unpaired acquisition buffers");
        if (queued>=chunk) {
          const auto position=radio->sample_time_position();
          check(position.available && position.nextSample>=queued &&
            position.sampleRate==out.header.rate,"Hardware sample clock unavailable");
          out.header.flags=1;
          out.header.first=position.nextSample-queued;
          out.header.epoch=position.epoch;
          out.header.epochTick=position.deviceTimeEpochTick;
          left=a.take_float_blocks();right=b.take_float_blocks();
        }
      }
      if(left.empty()) {std::this_thread::sleep_for(std::chrono::microseconds(150));continue;}
      check(left.size()==right.size(),"Unpaired acquisition batches");
      while(!left.empty() && !STOP_SIGNAL) {
        const size_t n=std::min(chunk,left.size());
        left.take_into(n,x.data()); right.take_into(n,y.data());
        out.send(x.data(),y.data(),n);
      }
    }
  } catch(...){transport=std::current_exception();}
  try {radio->stop();} catch(...){if(!transport) transport=std::current_exception();}
  input.join();
  if(transport)std::rethrow_exception(transport);
  if(failure)std::rethrow_exception(failure);
  check(STOP_SIGNAL,"USRP capture stopped unexpectedly");
}
}

int main(int argc,char** argv) {
  try {
    check(argc==3,"Usage: blah2-iq-send config.yml vwiq://127.0.0.1:5555/station");
    std::signal(SIGINT,[](int){STOP_SIGNAL=1;});
    std::signal(SIGTERM,[](int){STOP_SIGNAL=1;});
    std::ifstream file(argv[1]);
    check(bool(file),"Cannot read the sender configuration");
    std::string text((std::istreambuf_iterator<char>(file)),{});
    auto tree=ryml::parse_in_arena(ryml::to_csubstr(text));
    auto cfg=tree["capture"];
    check(cfg.has_child("fs") && cfg.has_child("fc") && cfg.has_child("replay") &&
      cfg["replay"].has_child("state") && cfg.has_child("device"),"Supply a complete VectorWarp capture configuration");
    uint32_t rate=0,frequency=0; bool replay=false;
    cfg["fs"] >> rate; cfg["fc"] >> frequency; cfg["replay"]["state"] >> replay;
    Publisher out(Address(argv[2]),rate,frequency);
    if(replay)sendRecording(out,cfg["replay"]);
    else sendLive(out,cfg["device"]);
    std::cout<<"End sample: "<<out.header.first<<" per channel\n";
    return 0;
  } catch(const std::exception& ex) {
    std::cerr<<ex.what()<<'\n';
    return 1;
  }
}
