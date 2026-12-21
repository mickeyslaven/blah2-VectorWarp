#include "NetworkFrame.h"
#include "Source.h"
#include "ReceiverModule.h"
#include <chrono>
#include <cmath>
#include <sstream>

namespace {
using namespace blah2::network;
using Clock = std::chrono::steady_clock;
class NetworkIQ final : public Source {
  const Address address;
  std::atomic<bool> stopping{false};
  mutable std::mutex state;
  Frame last;
  bool receiving=false, warmingUp=false;
  unsigned matchingPaces=0, previousPaces=0;
  uint32_t previousCount=0, firstCount=0;
  bool newConnection=false, interrupted=false;
  uint64_t warmupPairs=0;
  uint64_t total=0, gaps=0, invalid=0, next=0;
  size_t backlog=0;
  uint64_t missing=0, discarded=0;
  std::string reason="Waiting for a single sender";
  Clock::time_point arrival, rateStart;
  uint64_t windowSamples=0, measuredRate=0, reconnects=0;
  blah2::IqBlock samples{2};

  // Called only by the input thread. Change the generation under both FIFO
  // locks so an in-flight CPI cannot be committed across an input boundary.
  void reset(IqData& a,IqData& b,const char* why,uint64_t lost=0,uint64_t rejected=0) {
    bool split;
    {
      std::lock_guard<IqData> x(a),y(b);
      std::lock_guard<std::mutex> guard(state);
      reason=why;
      split=receiving;
      missing+=lost;
      discarded+=rejected;
      if (split) {
        discarded+=a.get_length();
        a.clear(); b.clear();
        advance_processing_epoch();
        ++gaps;
      }
      receiving=warmingUp=interrupted=false;
      previousPaces=matchingPaces=previousCount=firstCount=0;
      last=Frame{};
      next=backlog=measuredRate=windowSamples=0;
    }
    if (split) recording_epoch_discontinuity(why,false);
  }
  void decode(const unsigned char* data,size_t bytes,Frame& frame) {
    if (address.mode=="vwiq") {
      check(bytes>=sizeof(Frame),"Truncated VWIQ header");
      std::memcpy(&frame,data,sizeof(frame));
      frame.validate(address,bytes,fs,fc);
      data+=sizeof(frame);
    } else {
      check(bytes && bytes<=maxPairs*pairBytes && bytes%pairBytes==0 &&
        (address.mode=="pairs" || bytes%(pairBytes*block)==0),"Check GNU Radio vector length and disable tags");
      frame.count=bytes/pairBytes;
    }
    const size_t stride=address.mode=="gnuradio"?block:address.mode=="pairs"?1:frame.count;
    for (size_t c=0;c<2;++c) {
      auto& out=samples[c];out.resize(frame.count);
      for (size_t pos=0;pos<frame.count;pos+=stride)
        std::memcpy(out.data()+pos,data+(pos*2+c*stride)*sizeof(IQ),stride*sizeof(IQ));
      for (auto z:out)
        check(std::isfinite(z.real()) && std::isfinite(z.imag()),"Nonfinite IQ samples");
    }
  }
  // state is locked. Start timing at a packet boundary so the first
  // packet's unknown time on the wire cannot inflate the estimate.
  bool measure(uint32_t count,double interval) {
    windowSamples+=count;
    const auto seconds=std::chrono::duration<double>(arrival-rateStart).count();
    if (seconds<interval) return false;
    measuredRate=std::llround(windowSamples/seconds);
    if (firstCount) {
      // A paced sender may wait before sending a block or after it. For
      // variable blocks those conventions differ by the two boundary sizes.
      const uint64_t after=std::llround((windowSamples-count+firstCount)/seconds);
      const auto error=[&](uint64_t rate){return std::abs(double(rate)-fs);};
      matchingPaces=(error(measuredRate)<=fs*0.05?1u:0u) | (error(after)<=fs*0.05?2u:0u);
      if (error(after)<error(measuredRate)) measuredRate=after;
      firstCount=count;
    }
    rateStart=arrival;
    windowSamples=0;
    return true;
  }
  // Drain raw input before publishing positions, recording or writing either
  // FIFO. Rate stability cannot attest to hardware continuity upstream.
  bool admitRaw(IqData& a,IqData& b,uint32_t count) {
    std::unique_lock<std::mutex> guard(state);
    const auto now=Clock::now();
    // A sender can pace either side of a packet. Account for both sizes.
    const bool pause=(warmingUp || receiving) &&
      std::chrono::duration<double>(now-arrival).count()>0.1+2.0*std::max(previousCount,count)/fs;
    arrival=now;
    if (receiving) {
      if (!pause && (!measure(count,2.0) || (matchingPaces & previousPaces))) {
        previousCount=count;
        return true;
      }
      guard.unlock();
      reset(a,b,pause?"Raw IQ arrival gap":"Raw IQ rate changed");
      guard.lock();
    }
    previousCount=count;
    if (!warmingUp) {
      warmingUp=true;
      firstCount=count;
      rateStart=now;
      reason="Checking incoming IQ rate";
    } else {
      // Keep measuring even after a long gap so slow senders get a rate warning.
      interrupted|=pause;
      if (measure(count,0.5)) {
        if (interrupted) matchingPaces=0;
        // Both windows must agree on at least one pacing convention.
        if (previousPaces & matchingPaces) {
          previousPaces &= matchingPaces;
          return true;
        }
        previousPaces=matchingPaces;
        reason=matchingPaces ? "Checking incoming IQ rate" :
          "Incoming IQ rate unstable or different from configured rate";
        interrupted=false;
      }
    }
    warmupPairs+=count;
    return false;
  }
  bool ingest(IqData& a,IqData& b,Frame frame) {
    const bool framed=address.mode=="vwiq";
    if (!framed && !admitRaw(a,b,frame.count)) return true;
    if (!framed) frame.first=next;
    if (receiving && (frame.stream!=last.stream || frame.epoch!=last.epoch ||
        frame.flags!=last.flags || frame.epochTick!=last.epochTick || frame.first!=next)) {
      const bool stale=frame.stream!=last.stream || frame.epoch<last.epoch ||
        (frame.epoch==last.epoch && frame.first<next);
      const uint64_t lost=frame.stream==last.stream && frame.epoch==last.epoch && frame.first>next ?
        frame.first-next : 0;
      reset(a,b,"Source changed or samples were lost",lost,stale?frame.count:0);
      if (stale) return false;
    }
    bool full=false;
    SampleTimePosition first{true,processing_epoch(),frame.first,frame.flags?frame.epochTick:-1,fs,
      "relative","network","",""};
    {
      std::lock_guard<IqData> x(a),y(b);
      // The consumer can resize both FIFOs during role reassignment.
      // Evaluate current capacity and occupancy in the same critical section.
      const auto queued=a.get_length();
      full=queued!=b.get_length() || uint64_t(queued)+frame.count>std::min(a.get_n(),b.get_n());
      if (!full) {
        a.push_back_batch(samples[0].data(),frame.count);
        b.push_back_batch(samples[1].data(),frame.count);
        std::lock_guard<std::mutex> guard(state);
        if (framed) arrival=Clock::now();
        if (!receiving) {
          if (newConnection && total) ++reconnects;
          newConnection=false;
          warmingUp=false;
          rateStart=arrival;
        } else if (framed) measure(frame.count,2.0);
        receiving=true; last=frame; next=frame.first+frame.count;
        total+=frame.count; backlog=queued+frame.count;
        reason.clear();
      }
    }
    if (full) { reset(a,b,"IQ queue overflow, reduce the sample rate",0,frame.count); return false; }
    if (recording_wants_samples()) record_block(samples,first);
    return true;
  }
public:
  explicit NetworkIQ(const Blah2ReceiverConfig& config):
    Source("NetworkIQ",config.frequency,config.sampleRate,config.recordingPath,config.saveIq),
    address(config.address?config.address:"") {
    check(fs>=100000 && fs<=61440000 && fc,"Specify Network IQ frequency and sample rate");
  }
  void start() override {}
  void stop() override {stopping=true;}
  SampleTimePosition sample_time_position() const override {
    std::lock_guard<std::mutex> guard(state);
    if (!receiving || stopping) return {};
    return {true,processing_epoch(),next,last.flags?last.epochTick:-1,fs,"relative","network","",""};
  }
  std::string recording_gain_provenance() const override {return "unavailable";}
  std::string recording_provenance_json() const override {
    std::lock_guard<std::mutex> guard(state);
    const bool active=receiving && !stopping;
    std::ostringstream out;
    out<<"{\"receiver\":\"NetworkIQ\",\"format\":\""<<address.mode<<"\",\"station\":\""<<address.station
       <<"\",\"receiving\":"<<(active?"true":"false")<<",\"samples\":"<<total<<",\"discontinuities\":"<<gaps
       <<",\"warmingUp\":"<<(warmingUp && !stopping?"true":"false")<<",\"warmupPairs\":\""<<warmupPairs<<"\""
       <<",\"invalidMessages\":"<<invalid<<",\"queuedAtAppend\":"<<backlog
       <<",\"knownMissingPairs\":\""<<missing<<"\",\"discardedPairs\":\""<<discarded<<"\""
       <<",\"reconnects\":"<<reconnects<<",\"bufferedMsAtAppend\":"<<(backlog*1000/fs)
       <<",\"measuredRateHz\":"<<measuredRate<<",\"configuredRateHz\":"<<fs
       <<",\"stream\":\""<<last.stream<<"\",\"sourceEpoch\":\""<<last.epoch
       <<"\",\"sourceEpochTick\":\""<<last.epochTick<<"\",\"timing\":\""
       <<(active && last.flags?"source-relative":"unverified")<<"\",\"reason\":\""<<(stopping?"Receiver stopped":reason)<<"\"}";
    return out.str();
  }
  void process(IqData* a,IqData* b) override {
    check(a && b && a!=b,"Network IQ needs two distinct channels");
    std::vector<unsigned char> data(sizeof(Frame)+maxPairs*pairBytes);
    unsigned generation=0;
    while (!stopping) {
      // zmq_close is asynchronous. Terminate this generation's context before
      // rebinding so its old listener cannot still own the same TCP port.
      Context ctx;
      Socket pull(ctx,ZMQ_PULL),events(ctx,ZMQ_PAIR);
      pull.option(ZMQ_RCVHWM,8);
      pull.option(ZMQ_MAXMSGSIZE,int64_t(data.size()));
      const auto monitor="inproc://network-iq-"+std::to_string(++generation);
      check(zmq_socket_monitor(pull.value,monitor.c_str(),ZMQ_EVENT_ACCEPTED|ZMQ_EVENT_DISCONNECTED)==0 &&
        zmq_connect(events.value,monitor.c_str())==0,"Cannot monitor Network IQ");
      check(zmq_bind(pull.value,address.endpoint.c_str())==0,"Network IQ port busy, select a different loopback port");
      bool connected=false;
      // Drain queued monitor events again after decoding. PUSH/PULL cannot
      // identify senders in raw IQ, so retire the entire socket on conflicts.
      const auto singleSender=[&]() {
        for (;;) {
          uint16_t event=0;
          const int length=zmq_recv(events.value,&event,sizeof(event),ZMQ_DONTWAIT);
          if (length<0 && errno==EINTR) continue;
          if (length<0 && errno==EAGAIN) return true;
          check(length>=2 && zmq_recv(events.value,nullptr,0,0)>=0,"Network IQ monitor failed");
          if (event==ZMQ_EVENT_DISCONNECTED || connected) {
            reset(*a,*b,event==ZMQ_EVENT_DISCONNECTED?"Sender disconnected":"Use only one sender per port");
            return false;
          }
          connected=newConnection=true;
        }
      };
      while (!stopping) {
        zmq_pollitem_t sockets[]={{events.value,0,ZMQ_POLLIN,0},{pull.value,0,ZMQ_POLLIN,0}};
        int result=zmq_poll(sockets,2,100);
        if (result<0 && errno==EINTR) continue;
        check(result>=0,"Network IQ poll failed");
        if ((sockets[0].revents & ZMQ_POLLIN) && !singleSender()) break;
        if ((receiving || warmingUp) && Clock::now()-arrival>std::chrono::seconds(2)) {
          reset(*a,*b,"No IQ for two seconds"); break;
        }
        if (!connected || !(sockets[1].revents & ZMQ_POLLIN)) continue;
        int n=zmq_recv(pull.value,data.data(),data.size(),ZMQ_DONTWAIT);
        if (n<0 && (errno==EAGAIN || errno==EINTR)) continue;
        int more=0;size_t length=sizeof(more);
        Frame frame;
        try {
          check(n>0 && size_t(n)<=data.size() && !zmq_getsockopt(pull.value,ZMQ_RCVMORE,&more,&length) && !more,
            "Expected a single bounded IQ message");
          decode(data.data(),size_t(n),frame);
        } catch(const std::runtime_error& e) {
          {std::lock_guard<std::mutex> guard(state);++invalid;}
          reset(*a,*b,e.what());break;
        }
        if (stopping || !singleSender() || !ingest(*a,*b,frame)) break;
      }
    }
  }
};
}

Source* make_network_iq(const Blah2ReceiverConfig& config) {return new NetworkIQ(config);}

extern "C" __attribute__((visibility("default")))
const char* blah2_networkiq_health_json_v1(const Source* source) noexcept {
  if (!source) return nullptr;
  try {
    thread_local std::string health;
    health=source->recording_provenance_json();
    return health.c_str();
  } catch (...) {return nullptr;}
}
extern "C" __attribute__((visibility("default")))
const char* blah2_networkiq_startup_receipt_json_v1(const Source* source) noexcept {
  return blah2_networkiq_health_json_v1(source);
}
