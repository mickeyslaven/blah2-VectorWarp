#include "GpuResidentWire.h"
#include "GpuResidentSharedSource.h"
#include "GpuResidentBackend.h"
#include "GpuResidentQualification.h"
#include "CpuEvidenceDouble.h"
#include "ResidentReplayFixture.h"
#include "WorkerIsolationFixture.h"
#include "../../core/SharedSourceTrace.private.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

// This target never loads a module. An explicit executable always names this
// CPU double; an accidental production-worker lookup is a test failure.
namespace blah2 {std::string gpuSiblingPath(const char*){throw std::runtime_error("CPU fixture must name its own executable");}}
// Exercise the exact private transport, without exporting a public API or
// introducing clock hooks into the numerical/module contracts.
namespace blah2::resident::transport {
 Packet receive(int,std::chrono::steady_clock::time_point);
 void sendPacket(int,const Packet&);
}
using namespace blah2::resident;
namespace {
unsigned checks=0,cases=0;
void check(bool yes,const char* why){++checks;if(!yes)throw std::runtime_error(why);}
template<class F>void reject(F f,const char* why){bool failed=false;try{f();}catch(const std::exception&){failed=true;}check(failed,why);}
Config configuration(){
 Config c;c.inputChannels=2;auto&g=c.geometry;g.range=12;g.doppler=7;g.delays=3;g.channels=2;g.delayMin=-1;g.clutterSamples=64;g.clutterBins=4;
 c.correlation=9;c.sampleRate=128000;c.epoch=9;c.surveillanceChannels={0,1};c.delayAxis={-1,0,1};
 const double r=1.0/(63.0/128000);c.dopplerAxis={-3*r,-2*r,-r,0,r,2*r,3*r};c.spectrumBins=64;c.reference.channels={0,1};c.reference.analysisSamples=64;
 c.detector.enabled=true;c.detector.guard=1;c.detector.train=2;c.detector.pfa=.001;c.detector.centroidDopplerResolution=2;
 c.tracker.enabled=true;c.tracker.capacity=4;c.tracker.m=2;c.tracker.n=3;c.tracker.nDelete=2;c.tracker.cpi=63.0/128000;c.tracker.rangeRes=1;c.tracker.lambda=1;
 c.device="cpu-test-double";c.presence=wire::mandatoryPresence(c)|bit(Section::filtered);return c;
}
class Double final:public Backend {
 Config c_;Mapping m_;std::string mode_;Token token_{};CpuEvidenceDouble proof_;
public:
 Double(const Config&c,const Mapping&m):c_(c),m_(m),mode_(std::getenv("VECTORWARP_TEST_RESIDENT_MODE")?std::getenv("VECTORWARP_TEST_RESIDENT_MODE"):"normal"),proof_{c_,m_}{}
 void initializeEvidence(const Packet&p)override{
  if (const char* inherited = std::getenv("BLAH2_TEST_INHERITED_FD")) {
   check(fcntl(std::atoi(inherited), F_GETFD) < 0 && errno == EBADF,
     "Resident worker inherited a parent descriptor");
   check(fcntl(4, F_GETFD) < 0 && errno == EBADF,
     "Resident worker retained the shared-memory descriptor");
  }
  if(mode_=="init-error")throw std::runtime_error("injected init error");
  if(mode_=="init-timeout")std::this_thread::sleep_for(std::chrono::seconds(5));
  proof_.device();proof_.control(p,Phase::idle);
  if(mode_=="image-change")wire::Writer{m_.bytes(Section::controlEvidence)}.u32(112,2);
  if(mode_=="image-absent"){
   std::fill_n(m_.bytes(Section::controlEvidence).data+112,16,0);
   std::fill_n(m_.bytes(Section::controlEvidence).data+488,16,0);
  }
  if(mode_=="driver-change")wire::Writer{m_.bytes(Section::device)}.u32(16,2);
  if(mode_=="budget-change"){
   wire::Writer{m_.bytes(Section::device)}.u64(56,(1<<20)+4096);
   wire::Writer{m_.bytes(Section::controlEvidence)}.u64(432,(1<<20)+4096);
  }
 }
 bool prepareReference(const Packet&p)override{
  if(mode_=="reference-error")return false;
  if(mode_=="mask-substitution"){
   auto wrong=p;wrong.op=Op::referenceReady;wrong.phase=Phase::referenceReady;wrong.diagnosticPresence=bit(Section::filtered);const auto raw=encode(wrong);size_t sent=0;
   while(sent<raw.size()){const auto n=send(3,raw.data()+sent,raw.size()-sent,MSG_NOSIGNAL);if(n<=0)_exit(9);sent+=size_t(n);}
   std::this_thread::sleep_for(std::chrono::seconds(5));
  }
  if(c_.coherent.enabled)return true;
  proof_.ready(p);
  if(c_.coherent.deviceSource){
   SourceFrontendReceipt receipt{};
   receipt.channelCount=c_.inputChannels;
   receipt.rateHz=c_.coherent.captureSampleRateHz;
   receipt.epoch=p.frame.source.epoch;
   receipt.firstSample=p.frame.source.firstSample;
   receipt.endSample=p.frame.source.endSample;
   receipt.rawUploadedBytes=uint64_t(p.frame.source.endSample-p.frame.source.firstSample)*c_.inputChannels*8;
   receipt.rawBlockCount=1;
   receipt.sourceLastEnd=p.frame.source.endSample;
   receipt.completedLaneMask=1u<<c_.coherent.sourceLane;
   receipt.decimationOffset=0;
   writeSourceFrontendAt(m_.bytes(Section::readyEvidence),readySourceEvidenceOffset,receipt);
  }
  return true;
 }
 bool finishRadar(const Packet&p)override{
  if(mode_=="radar-exit")_exit(7);
  if(mode_=="frame-timeout")std::this_thread::sleep_for(std::chrono::seconds(5));
  if(c_.tracker.enabled){
   token_={c_.epoch,17,p.frame.logicalId,p.frame.consumedSequence};
  }else{
   token_={};
  }
  auto bytes=m_.bytes(Section::metrics);wire::Writer w{bytes};w.zero();
  w.u32(0,1);w.u32(4,128);w.u64(8,p.frame.logicalId);w.u64(16,p.frame.consumedSequence);
  w.u64(64,c_.tracker.enabled?32u:0u);w.u32(72,c_.tracker.enabled?1u:0u);
  w.u32(80,c_.stages());w.u32(84,c_.stages());
  w.u32(104,1);
  if(c_.tracker.enabled){
   auto bank=m_.bytes(Section::tracker1);wire::Writer t{bank};t.zero();t.u32(0,5);t.u32(108,uint32_t(c_.detector.integrationCpis>1));t.u32(4,trackerRecordWords(c_.tracker)*4);t.u32(8,c_.tracker.capacity);t.u32(12,trackerHistoryCapacity(c_.tracker));t.u64(40,c_.epoch);t.u64(48,p.frame.logicalId);t.u64(56,p.frame.consumedSequence);
  }
  if(c_.coherent.enabled){
   auto bank=m_.bytes(Section::tracker1);wire::Writer t{bank};
   const uint32_t detCount=1,tracksAfter=1;
   const uint32_t recWords=trackerRecordWords(c_.tracker);
   w.u64(64,trackerHeaderWords+recWords);w.u32(88,detCount);
   t.u64(16,tracksAfter);
   const size_t cov=128+sizeof(canonical_gpu_detections::Accounting);
   w.u32(cov,0);w.u32(cov+4,0);w.u32(cov+8,7);
   w.u32(cov+12,uint32_t(canonical_gpu_detections::ExclusionReason::warmup));w.u32(cov+16,0);
   w.u32(128+4*48,detCount);
   for(const auto sec:{Section::canonicalDetections,Section::canonicalMeasurements}){
    wire::Writer h{m_.bytes(sec)};h.zero();h.u32(0,1);h.u32(8,detCount);h.u32(12,c_.coherent.detectionCapacity);
    h.u64(16,p.frame.source.epoch);h.u64(24,p.frame.consumedSequence);h.u64(32,p.frame.logicalId);
    h.u64(40,p.frame.consumedSequence);h.u32(48,1);h.u64(64,p.frame.consumedSequence);
   }
   if(c_.coherent.publishPresentationMap){
    const auto geom=presentationGeometry(c_.geometry.doppler,c_.geometry.delays);
    wire::Writer pm{m_.bytes(Section::presentationMap)};pm.zero();
    pm.u32(0,presentationMapMagic);pm.u32(4,geom.outRows);pm.u32(8,geom.outCols);pm.u32(12,geom.stride);
    pm.f64(16,-35.25);pm.f64(24,14.5);
    for(uint32_t i=0;i<geom.outRows*geom.outCols;++i)pm.f32(32+4*i,float(int(i%9)-4)*0.25f);
   }
   proof_.prepared(p);
   auto prep=m_.bytes(Section::preparedEvidence);wire::Writer pw{prep};
   pw.u64(96,evidence::prepared::fixedBlocks);
   std::memset(prep.data+1088,0,evidence::prepared::trackerPreparedStatus-1088);
   std::memset(prep.data+evidence::prepared::times,0,evidence::prepared::hostSummary-evidence::prepared::times);
   pw.u64(evidence::prepared::fixedIqBytes,uint64_t(c_.inputChannels)*c_.geometry.clutterSamples*16);
   pw.u32(evidence::prepared::trackerPreparedStatus+19*4,detCount);
   pw.u32(evidence::prepared::trackerPreparedStatus+22*4,tracksAfter);
   pw.u32(evidence::prepared::trackerPreparedStatus+23*4,tracksAfter);
   pw.u32(evidence::prepared::trackerPreparedStatus+24*4,trackerHeaderWords+recWords);
   pw.u32(evidence::prepared::trackerPreparedStatus+30*4,tracksAfter);
   pw.u32(evidence::prepared::trackerPreparedStatus+31*4,tracksAfter);
   pw.u32(evidence::prepared::trackerPreparedStatus+33*4,tracksAfter);
   pw.u32(evidence::prepared::trackerPreparedStatus+54*4,tracksAfter);
   pw.u32(evidence::prepared::trackerPreparedStatus+56*4,1);
   pw.u32(evidence::prepared::trackerPreparedStatus+57*4,detCount);
   TrackerFrameDiagnostics td{};td.detections=detCount;td.tracksAfter=tracksAfter;
   td.birthCandidates=detCount;td.initiated=tracksAfter;td.independentCredits=tracksAfter;td.creditedCpis=tracksAfter;
   wire::writeTrackerDiagnostics(pw,evidence::prepared::trackerDiagnostics,td);
   return true;
  }
  proof_.prepared(p);
  // An unused numerical output identifies the exact worker without a new API.
  wire::Writer{m_.bytes(Section::spectrum)}.f64(0,double(getpid()));return true;
 }
 Token preparedToken()const override{return token_;}
 void commit(const Packet&p)override{if(mode_=="commit-exit")_exit(8);if(mode_=="commit-timeout")std::this_thread::sleep_for(std::chrono::seconds(5));proof_.control(p,Phase::committed);}
 void abort(const Packet&p)override{proof_.control(p,Phase::rejected);}
 void restore(const Packet&p)override{check(p.restoreTrackerSlot==0,"Restore did not use input slot");proof_.control(p,Phase::idle);}
 void resetInput(const Packet&p)override{
  if(mode_=="reset-error")throw std::runtime_error("injected input reset error");
  if(mode_=="reset-timeout")std::this_thread::sleep_for(std::chrono::seconds(5));
  proof_.readyCalls=0;token_={};proof_.control(p,Phase::idle);
  if(mode_=="reset-coverage")wire::Writer{m_.bytes(Section::controlEvidence)}.u32(480,1);
  if(mode_=="reset-token"){auto wrong=p;wrong.op=Op::inputReset;wrong.phase=Phase::idle;
   wrong.tracker={c_.epoch,17,1,101};const auto raw=encode(wrong);size_t sent=0;
   while(sent<raw.size()){const auto n=send(3,raw.data()+sent,raw.size()-sent,MSG_NOSIGNAL);if(n<=0)_exit(9);sent+=size_t(n);}}
 }
 void settle(const Packet&p)override{if(mode_=="published-timeout")std::this_thread::sleep_for(std::chrono::seconds(5));proof_.control(p,Phase::settled);}
 void snapshot(const Packet&p)override{namespace rr=blah2::resident_replay;
  auto s=rr::test::fixture(c_,1,p.frame,p.tracker.transaction);
  const auto raw=m_.read(Section::canonical);s.blocks[13].bytes.assign(raw.data,raw.data+raw.size);
  blah2::Sha256 hash;hash.update(raw.data,raw.size);s.identity.rawIqHash=hash.finishBytes();
  const auto device=m_.read(Section::device);blah2::Sha256 deviceHash;deviceHash.update(device.data,device.size);s.identity.deviceHash=deviceHash.finishBytes();
  auto encoded=rr::encode(s,c_);if(mode_=="snapshot-corrupt")encoded.back()^=1;
  const auto out=m_.bytes(Section::replaySnapshot);std::memcpy(out.data,encoded.data(),encoded.size());proof_.control(p,Phase::settled);}
 void shutdown(const Packet&p)override{proof_.control(p,Phase::settled);}
};
void reaped(){
 const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(300);
 for(;;){int status=0;errno=0;const pid_t p=waitpid(-1,&status,WNOHANG);check(p<=0,"Fixture had to reap a leaked worker");if(p==-1&&errno==ECHILD)return;check(std::chrono::steady_clock::now()<deadline,"Worker remained after bounded cleanup");std::this_thread::sleep_for(std::chrono::milliseconds(1));}
}
std::unique_ptr<Session> session(const std::string&exe,const char*mode){setenv("VECTORWARP_TEST_RESIDENT_MODE",mode,1);blah2::GpuProcessOptions o;o.executable=exe;o.startupMs=std::strcmp(mode,"init-timeout")==0?200:2000;o.frameMs=std::strstr(mode,"timeout")?200:2000;return createProcess(configuration(),o);}
OutputViews prepared(Session&s,uint64_t id,uint64_t diagnostics=0){auto input=s.input();std::fill_n(input.data,input.size,std::complex<double>{2,3});s.begin({id,id+100,1000+id},diagnostics);const auto ready=s.receiveReferenceReady();std::array<uint8_t,256> saved{};std::copy_n(ready.referenceCheckpoint.data,saved.size(),saved.data());auto v=s.receivePrepared();check(std::memcmp(saved.data(),v.referenceCheckpoint.data,256)==0,"Prepared mutated acknowledged reference bytes");return v;}
void deadlineCases(const std::string& exe){
 ++cases;
 int pair[2];
#ifdef __APPLE__
 const int type=SOCK_STREAM;
#else
 const int type=SOCK_SEQPACKET;
#endif
 check(socketpair(AF_UNIX,type,0,pair)==0,"Resident deadline fixture socket failed");
 Packet queued;queued.session={7,8};queued.requestId=1;queued.op=Op::framePrepared;queued.phase=Phase::prepared;
 transport::sendPacket(pair[1],queued);
 const auto expired=std::chrono::steady_clock::now()-std::chrono::seconds(1);
 const auto actual=transport::receive(pair[0],expired);
 check(actual.requestId==queued.requestId&&actual.op==queued.op,"Queued resident reply rejected after deadline");
 const auto begin=std::chrono::steady_clock::now();
 reject([&]{transport::receive(pair[0],expired);},"Expired empty resident queue accepted");
 check(std::chrono::steady_clock::now()-begin<std::chrono::milliseconds(100),"Expired resident work received a new wait");
 close(pair[0]);close(pair[1]);

 setenv("VECTORWARP_TEST_RESIDENT_MODE","normal",1);
 blah2::GpuProcessOptions options;options.executable=exe;options.startupMs=2000;options.frameMs=100;
 auto s=createProcess(configuration(),options);auto v=prepared(*s,1);
 // GPU completion is already proven. Delays now represent only host oracle
 // and publication work, not more time granted to an outstanding GPU frame.
 std::this_thread::sleep_for(std::chrono::milliseconds(150));s->commit(v.trackerToken);
 std::this_thread::sleep_for(std::chrono::milliseconds(150));s->published();
 std::array<uint8_t,256> reference{};std::copy_n(v.referenceCheckpoint.data,reference.size(),reference.data());
 std::array<uint32_t,32> tracker{};std::copy_n(v.trackerCheckpoint.data,tracker.size(),tracker.data());
 std::this_thread::sleep_for(std::chrono::milliseconds(150));
 s->restore({reference.data(),reference.size()},{tracker.data(),tracker.size()});
 std::this_thread::sleep_for(std::chrono::milliseconds(150));s->resetInput();
 check(s->phase()==Phase::idle,"Delayed control acknowledgments poisoned the session");
 s.reset();reaped();
 s=createProcess(configuration(),options);v=prepared(*s,1);
 std::this_thread::sleep_for(std::chrono::milliseconds(150));s->abort(v.trackerToken);
 check(s->phase()==Phase::rejected,"Delayed abort inherited the frame deadline");s.reset();reaped();
}
void normal(const std::string&exe){
 ++cases;auto s=session(exe,"normal");auto v=prepared(*s,UINT64_C(0x100000001),bit(Section::filtered));
 {const auto cp=referenceState(v.referenceCheckpoint);check(cp.frames==0&&cp.updates==1,"First Ready source counters changed");}
 reject([&]{s->input();},"Input writable while frame owned");reject([&]{s->published();},"Publication allowed before commit");
 auto wrong=v.trackerToken;++wrong.transaction;reject([&]{s->commit(wrong);},"Wrong transaction accepted");check(s->phase()==Phase::prepared,"Rejected local token changed transaction");
 s->commit(v.trackerToken);check(wire::Reader{v.controlEvidence}.u32(8)==uint32_t(Phase::committed),"Commit not acknowledged");s->published();check(wire::Reader{v.controlEvidence}.u32(8)==uint32_t(Phase::settled),"Publication not settled");
 const std::vector<uint8_t> settledEvidence(v.controlEvidence.data,
  v.controlEvidence.data+v.controlEvidence.size);
 reject([&]{s->begin({UINT64_C(0x100000001),UINT64_C(0x100000001)+100,2000},0);},
  "Settled session admitted reused frame identity");
 reject([&]{s->begin({UINT64_C(0x100000002),UINT64_C(0x100000001)+100,2000},0);},
  "Settled session admitted reused consumed identity");
 reject([&]{s->begin({UINT64_C(0x100000002),UINT64_C(0x100000001)+99,2000},0);},
  "Settled session admitted reversed consumed identity");
 check(s->phase()==Phase::settled&&
  std::equal(settledEvidence.begin(),settledEvidence.end(),v.controlEvidence.data),
  "Rejected settled identity changed published/committed state");
 std::array<uint8_t,256> reference{};std::copy_n(v.referenceCheckpoint.data,reference.size(),reference.data());std::array<uint32_t,32> tracker{};std::copy_n(v.trackerCheckpoint.data,tracker.size(),tracker.data());
 const auto before=tracker;
 reject([&]{s->restore(v.referenceCheckpoint,{tracker.data(),tracker.size()});},"Aliased reference restore accepted");
 reject([&]{s->restore({reference.data(),reference.size()},v.trackerCheckpoint);},"Aliased tracker restore accepted");
 check(std::memcmp(reference.data(),v.referenceCheckpoint.data,256)==0&&std::equal(before.begin(),before.end(),v.trackerCheckpoint.data),"Rejected alias mutated checkpoint destinations");
 check(s->phase()==Phase::settled,"Rejected alias destroyed usable session");s->restore({reference.data(),reference.size()},{tracker.data(),tracker.size()});check(s->phase()==Phase::idle,"Independent restore failed");
 v=prepared(*s,2);{const auto cp=referenceState(v.referenceCheckpoint);check(cp.frames==1&&cp.updates==2,"Second Ready source counters changed");}s->commit(v.trackerToken);s->published();s.reset();reaped();
}
void dedicated(const std::string&exe){
 for(uint32_t reference:{0u,1u}){
  ++cases;auto c=configuration();c.geometry.channels=1;
  c.reference.mode=ReferenceMode::capturedDedicated;c.reference.channels={reference};
  c.surveillanceChannels={1-reference};
  setenv("VECTORWARP_TEST_RESIDENT_MODE","normal",1);
  blah2::GpuProcessOptions options;options.executable=exe;options.startupMs=2000;options.frameMs=2000;
  auto s=createProcess(c,options);
  check(s->input().size==128,"Dedicated session dropped canonical reference input");
  const auto v=prepared(*s,1,bit(Section::filtered));
  const auto cp=referenceState(v.referenceCheckpoint);
  check(cp.channels==2&&!cp.weightCount&&!cp.frames&&!cp.updates&&
   v.maps.size==21&&v.filtered.size==64,"Dedicated process evidence/output topology differs");
  s->commit(v.trackerToken);s->published();s->resetInput();s->stop();reaped();
 }
}
void snapshots(const std::string& exe){for(const char* mode:{"snapshot","snapshot-corrupt"}){
 ++cases;setenv("VECTORWARP_TEST_RESIDENT_MODE",mode,1);auto config=configuration();blah2::resident_replay::test::enable(config);
 blah2::GpuProcessOptions options;options.executable=exe;options.startupMs=2000;options.frameMs=2000;
 auto s=createProcess(config,options);reject([&]{s->snapshot();},"Idle snapshot accepted");
 auto v=prepared(*s,1);reject([&]{s->snapshot();},"Prepared snapshot accepted");
 s->commit(v.trackerToken);reject([&]{s->snapshot();},"Unsettled snapshot accepted");s->published();
 if(std::string(mode)=="snapshot-corrupt"){reject([&]{s->snapshot();},"Malformed worker snapshot accepted");check(s->phase()==Phase::poisoned,"Corrupt snapshot did not poison worker");}
 else{check(!s->snapshot().empty(),"Snapshot empty");reject([&]{s->snapshot();},"Duplicate snapshot accepted");
  check(s->phase()==Phase::settled,"Duplicate snapshot changed settled state");
  for(uint32_t frame=2;frame<=4;++frame){s->resetInput();
   reject([&]{s->snapshot();},"Input reset exposed previous replay snapshot");
   v=prepared(*s,frame);s->commit(v.trackerToken);s->published();
   if(frame<=config.replay.maxFrames)check(!s->snapshot().empty(),"Post-gap snapshot empty");
   else reject([&]{s->snapshot();},"Input reset bypassed replay export frame limit");}}
 s.reset();reaped();}}
void inputResets(const std::string&exe){
 ++cases;auto s=session(exe,"normal");Qualification qualification(8);
 const auto* input=s->input().data;double worker=0;uint64_t event=0;
 s->resetInput();check(qualification.completed()==0,"Idle reset credited qualification");
 for(uint32_t i=1;i<=9;++i){
  qualification.begin();auto v=prepared(*s,i,bit(Section::filtered));
  if(!worker)worker=v.spectrum.data[0].real();
  check(v.spectrum.data[0].real()==worker,"Input reset reconstructed worker");
  const auto cp=referenceState(v.referenceCheckpoint);
  check(cp.frames==0&&cp.updates==1,"Input reset retained learned reference history");
  reject([&]{s->resetInput();},"Input reset accepted while frame owned");
  check(s->phase()==Phase::prepared,"Rejected reset changed frame ownership");
  if(qualification.pending()){
   reject([&]{qualification.requireComplete();},"Missing all oracles accepted");
   qualification.checked(Qualification::reference);qualification.checked(Qualification::filtered);
   reject([&]{qualification.requireNumeric();},"Missing map oracle accepted");
   qualification.checked(Qualification::maps);qualification.requireNumeric();
   reject([&]{qualification.requireComplete();},"Missing product oracle accepted");
   qualification.checked(Qualification::products);
  }
  qualification.requireComplete();s->commit(v.trackerToken);
  reject([&]{s->resetInput();},"Input reset accepted before publication settled");
  check(s->phase()==Phase::committed,"Rejected reset changed committed ownership");
  s->published();qualification.published();
  check(qualification.completed()==std::min(i,8u),"Qualification count changed");
  check(qualification.pending()==(i<8),"Eight-check qualification gate changed");
  s->resetInput();qualification.resetInput();
  check(s->phase()==Phase::idle&&s->input().data==input,"Input reset replaced mapping or failed");
  const auto control=wire::Reader{v.controlEvidence};
  check(control.u64(104)>event&&control.u32(480)==7,"Reset proof missing or rewound");event=control.u64(104);
  check(qualification.completed()==std::min(i,8u),"Input reset erased qualification progress");
  reject([&]{s->begin({i,i+100,0});},"Input reset admitted old frame identity");
  reject([&]{s->begin({i+1,i+100,0});},"Input reset admitted old consumed identity");
  reject([&]{s->commit(v.trackerToken);},"Input reset admitted old transaction");
  reject([&]{s->snapshot();},"Input reset exposed stale snapshot");
 }
 s.reset();reaped();
 // A partially verified CPI is not credit, including after a discontinuity.
 Qualification partial(8);partial.begin();partial.checked(Qualification::reference);
 partial.resetInput();reject([&]{partial.published();},"Gap credited a partial qualification frame");
 check(partial.completed()==0,"Partial oracle increased qualification count");
 for(const auto missing:{Qualification::reference,Qualification::filtered,Qualification::maps,Qualification::products}){
  Qualification gate(8);gate.begin();
  for(const auto stage:{Qualification::reference,Qualification::filtered,Qualification::maps,Qualification::products})
   if(stage!=missing)gate.checked(stage);
  reject([&]{gate.published();},"One missing oracle stage was accepted");
  check(gate.completed()==0,"Missing oracle credited qualification");
 }
 for(const char* mode:{"reset-error","reset-coverage","reset-timeout","reset-token"}){
  ++cases;setenv("VECTORWARP_TEST_RESIDENT_MODE",mode,1);blah2::GpuProcessOptions o;
  o.executable=exe;o.startupMs=2000;o.frameMs=std::strcmp(mode,"reset-timeout")==0?200:2000;
  auto failed=createProcess(configuration(),o);
  reject([&]{failed->resetInput();},"Failed or incomplete input reset accepted");
  check(failed->phase()==Phase::poisoned,"Unknown reset result did not poison worker");
  failed.reset();reaped();
 }
 ++cases;setenv("VECTORWARP_TEST_RESIDENT_MODE","normal",1);
 auto noTracker=configuration();noTracker.tracker={};noTracker.presence=wire::mandatoryPresence(noTracker);
 blah2::GpuProcessOptions options;options.executable=exe;options.startupMs=2000;options.frameMs=2000;
 auto disabled=createProcess(noTracker,options);disabled->resetInput();disabled->resetInput();
 check(disabled->phase()==Phase::idle,"Input reset requires a tracker");disabled.reset();reaped();
}
void startupQualification(const std::string&exe){
 for(const uint32_t depth:{1u,2u,4u,8u}){
  Qualification controls(std::max(8u,depth+1u),depth);
  reject([&]{controls.requireControls();},"Empty private controls admitted capture");
  controls.control(false,true,0,0,0,true,false);
  reject([&]{controls.requireControls();},"Negative-only qualification admitted capture");
  controls.control(true,false,0,0,0,true,false);
  reject([&]{controls.requireControls();},"Immature positive qualified temporal products");
  reject([&]{controls.control(true,true,0,0,0,true,false);},"Vacuous positive products admitted capture");
  controls.control(true,true,1,1,0,true,false);
  reject([&]{controls.requireControls();},"Tentative/associated track qualified before confirmation");
  reject([&]{controls.control(true,true,1,1,0,true,true);},"Unconfirmed track admitted at its deadline");
  reject([&]{controls.control(true,true,1,0,1,true,true);},"Impossible confirmed count was accepted");
  reject([&]{controls.control(false,true,1,0,0,false,false);},"Negative false detection was accepted");
  reject([&]{controls.control(false,true,0,1,0,true,false);},"Negative tentative track was accepted");
  controls.control(true,true,1,1,1,true,true);controls.requireControls();
  for(const uint32_t minimum:{1u,2u,3u,1u+254u/depth}){
   const uint32_t window=tracker_confirmation::confirmationMinimumWindow(minimum,depth);
   const uint32_t due=Qualification::confirmationFrame(depth,minimum);
   const uint32_t count=Qualification::startupCount(8,depth,minimum,window,depth-1);
   check(due==depth*(minimum+1)&&count+depth-1==std::max(8+depth-1,due),
    "Private confirmation budget differs from disjoint source-CPI windows");
   Qualification bounded(count,depth);
   check(bounded.pending(),"Private confirmation skipped numerical qualification");
   check(count+depth-1<=Qualification::maximumStartupFrames,"Private confirmation budget unbounded");
   reject([&]{Qualification::startupCount(8,depth,minimum,window-1,depth-1);},
    "Infeasible M/N became a longer private qualification");
   if(depth>1)reject([&]{Qualification::startupCount(8,depth,minimum,window,depth-2);},
    "Infeasible deletion misses became a private qualification");
  }
 }
 reject([]{Qualification gate(Qualification::maximumStartupFrames-6,8);},
  "Private qualification exceeded its hard frame cap");
 reject([]{Qualification::confirmationFrame(8,33);},"Confirmation deadline exceeded its hard cap");
 reject([]{Qualification::confirmationFrame(3,1);},"Unsupported temporal depth admitted private controls");
 for(const uint32_t depth:{1u,2u,4u,8u}){
  ++cases;Qualification gate(8,depth);uint32_t frames=0,settled=0,resets=0;
  gate.prepareStartup([&](uint32_t frame){
   check(frame==frames++,"Temporal qualification reused a warmup frame");
   gate.checked(Qualification::reference);gate.checked(Qualification::filtered);
   gate.checked(Qualification::maps);
   if(depth>1)reject([&]{gate.checked(Qualification::products);},
    "Shape-only products qualified temporal processing");
   gate.checkedProducts(std::min(frame+1,depth));
  },[&]{++settled;},[&]{++resets;});
  check(frames==8+depth-1&&settled==frames&&resets==1&&gate.completed()==8,
   "Temporal qualification did not require eight mature numerical frames");
  gate.resetInput();check(!gate.pending(),"Capture reset erased numerical cohort qualification");
  Qualification interrupted(8,depth);interrupted.begin();
  interrupted.checked(Qualification::reference);interrupted.checked(Qualification::filtered);
  interrupted.checked(Qualification::maps);interrupted.checkedProducts(1);
  interrupted.resetInput();reject([&]{interrupted.published();},
   "Reset admitted an unchecked temporal product");
 }
 // Real transport/control ownership, synthetic evidence only: no GPU numerical
 // qualification is claimed by this fixture. Main's source contract separately
 // binds each callback to its unchanged full numerical oracle.
 for(const char* mode:{"normal","reset-error"}){
  ++cases;auto s=session(exe,mode);Qualification qualification(8);
  const auto* input=s->input().data;double worker=0;
  uint32_t preparedCount=0,settledCount=0;bool resetAcknowledged=false,admitted=false;
  OutputViews last;
  const auto run=[&]{
   qualification.prepareStartup([&](uint32_t frame){
    check(!admitted&&!resetAcknowledged,"Capture admitted during startup oracle");
    check(frame==preparedCount&&settledCount==frame,"Startup qualification skipped a frame");
    last=prepared(*s,uint64_t(frame)+1,bit(Section::filtered));++preparedCount;
    if(!worker)worker=last.spectrum.data[0].real();
    check(last.spectrum.data[0].real()==worker,"Startup replaced worker");
    const auto cp=referenceState(last.referenceCheckpoint);
    check(cp.frames==frame&&cp.updates==frame+1,"Startup reset history before complete qualification");
    for(const auto stage:{Qualification::reference,Qualification::filtered,Qualification::maps,Qualification::products})
     qualification.checked(stage);
    qualification.requireComplete();s->commit(last.trackerToken);
   },[&]{
    check(!admitted&&s->phase()==Phase::committed,"Startup settled before private commit");
    s->published();++settledCount;
   },[&]{
    check(!admitted&&settledCount==8&&!qualification.pending(),"Startup reset before complete qualification");
    s->resetInput();resetAcknowledged=true;
   });
   admitted=true;
  };
  if(std::strcmp(mode,"normal")==0){
   run();check(admitted&&resetAcknowledged,"Capture admission preceded reset acknowledgment");
   check(qualification.completed()==8&&!qualification.pending(),"Startup reset discarded qualification");
   check(s->phase()==Phase::idle&&s->input().data==input,"Startup reset replaced mapping");
   check(wire::Reader{last.controlEvidence}.u32(480)==7,"Startup reset omitted adaptive stages");
   reject([&]{s->begin({8,108,0});},"Startup reset rewound identity fence");
   reject([&]{s->commit(last.trackerToken);},"Synthetic tracker transaction survived reset");
   const auto identity=s->qualificationIdentity();
   s.reset();reaped(); // A reset cannot rewind IDs; production owns a fresh instance.
   s=session(exe,"normal");
   check(s->qualificationIdentity()==identity,"Fresh matching instance lost qualification identity");
   std::fill_n(s->input().data,s->input().size,std::complex<double>{2,3});
   s->begin({1,1,1000});s->receiveReferenceReady();auto live=s->receivePrepared();
   const auto cp=referenceState(live.referenceCheckpoint);
   check(cp.frames==0&&cp.updates==1,"First admitted CPI inherited synthetic reference history");
   check(cp.logicalFrame==1&&live.trackerToken.generation==1&&live.trackerToken.consumedSequence==1,
    "Private qualification changed production frame-one semantics");
   check(live.spectrum.data[0].real()!=worker,"Production reused private worker state");
   qualification.requireComplete();s->commit(live.trackerToken);s->published();
   check(qualification.completed()==8,"First admitted CPI repeated CPU qualification");
   reject([&]{qualification.prepareStartup([](uint32_t){},[]{},[]{});},
    "Already qualified cohort admitted a second synthetic startup");
  }else{
   reject(run,"Failed startup reset admitted capture");
   check(!admitted&&!resetAcknowledged,"Failed reset returned capture-ready");
   check(s->phase()==Phase::poisoned,"Failed startup reset kept worker usable");
  }
  s.reset();reaped();
 }
 {
  auto baseline=session(exe,"normal");const auto identity=baseline->qualificationIdentity();baseline.reset();reaped();
  auto budget=session(exe,"budget-change");check(budget->qualificationIdentity()==identity,
   "Volatile device budget changed private qualification identity");budget.reset();reaped();
  for(const char* mutation:{"image-change","driver-change"}){
   auto changed=session(exe,mutation);check(changed->qualificationIdentity()!=identity,
    "Changed module/driver retained private qualification identity");changed.reset();reaped();
  }
  reject([&]{session(exe,"image-absent");},"Legacy control without image hash admitted ABI18");reaped();
  setenv("VECTORWARP_TEST_RESIDENT_MODE","normal",1);
  auto config=configuration();++config.reference.analysisInterval;
  blah2::GpuProcessOptions options;options.executable=exe;options.startupMs=2000;options.frameMs=2000;
  auto changed=createProcess(config,options);check(changed->qualificationIdentity()!=identity,
   "Changed config retained private qualification identity");changed.reset();reaped();
 }
 for(const auto missing:{Qualification::reference,Qualification::filtered,Qualification::maps,Qualification::products}){
  ++cases;Qualification gate(8);uint32_t settled=0,resets=0;
  reject([&]{gate.prepareStartup([&](uint32_t){
   for(const auto stage:{Qualification::reference,Qualification::filtered,Qualification::maps,Qualification::products})
    if(stage!=missing)gate.checked(stage);
  },[&]{++settled;},[&]{++resets;});},"Incomplete startup oracle admitted capture");
  check(!settled&&!resets&&!gate.completed(),"Incomplete startup oracle received credit or reset");
 }
 for(bool failSettle:{false,true}){
  ++cases;Qualification gate(8);uint32_t settled=0,resets=0;
  reject([&]{gate.prepareStartup([&](uint32_t frame){
   if(!failSettle&&frame==3)throw std::runtime_error("injected oracle rejection");
   for(const auto stage:{Qualification::reference,Qualification::filtered,Qualification::maps,Qualification::products})
    gate.checked(stage);
  },[&]{if(failSettle&&settled==3)throw std::runtime_error("injected settle rejection");++settled;},
    [&]{++resets;});},"Interrupted startup qualification admitted capture");
  check(gate.completed()==3&&settled==3&&!resets,"Rejected startup transaction received credit");
 }
 {
  ++cases;Qualification single(2,1);
  single.control(false,true,0,0,0,false,false,31);
  single.control(false,true,5,0,0,false,false,31);
  single.control(false,true,31,0,0,false,false,31);
  single.control(false,true,8,8,0,true,false,31,31);
  reject([&]{single.control(false,true,32,0,0,false,false,31);},
   "Single-CPI untracked negative control exceeded statistical false-alarm bound");
  reject([&]{single.control(false,true,1,1,0,false,false,31);},
   "Single-CPI untracked negative control accepted a track");
  reject([&]{single.control(false,true,1,1,0,true,false,31,0);},
   "Tracked single-CPI negative control exceeded tentative track bound");
  reject([&]{single.control(false,true,0,1,0,true,false,31,31);},
   "Tracked single-CPI negative control accepted detectionless track");
  reject([&]{single.control(false,true,1,1,1,true,false,31,31);},
   "Tracked single-CPI negative control accepted confirmed track");
  Qualification multi(2,8);
  reject([&]{multi.control(false,true,1,0,0,false,false,31);},
   "Multi-CPI negative control accepted a false detection");
  reject([&]{multi.control(false,true,1,1,0,true,false,31,31);},
   "Multi-CPI tracked negative control accepted a false detection");
 }
 {
  ++cases;
  std::unique_ptr<Session> cross;
  std::thread spawner([&]{cross=session(exe,"normal");});
  spawner.join();
  const auto v=prepared(*cross,1);
  check(v.spectrum.data[0].real()>0,"Cross-thread resident session failed after spawner exit");
  cross->commit(v.trackerToken);cross->published();cross.reset();reaped();
 }
}
void canonicalPresentationCases(const std::string& exe){
 setenv("VECTORWARP_TEST_RESIDENT_MODE","normal",1);
 blah2::GpuProcessOptions options;options.executable=exe;options.startupMs=2000;options.frameMs=2000;
 for(bool beamBank:{false,true})for(bool publishMap:{false,true}){
  ++cases;
  auto c=configuration();c.detector.integrationCpis=8;c.tracker.n=9;c.tracker.nDelete=7;
  auto& f=c.coherent;f.enabled=true;f.publishPresentationMap=publishMap;f.sourceEpoch=UINT64_MAX;
  f.sourcePlan=901;f.sourceLane=0;f.sourceSamplesPerCpi=64;f.captureSampleRateHz=128000;
  f.delaySampleRateHz=128000;f.nominalPfa=c.detector.pfa;f.ordinaryPfaFraction=1;
  f.upstreamSpatialTrials=1;f.familyPfaFraction=0.5;f.detectionCapacity=21;
  f.familyCapacity=12288;f.selectedCandidateLimit=4096;f.minimumPilotCoherence=0.5;f.maximumNis=11;
  if(beamBank){
   c.fusion={FusionMode::noiseWhitenedRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,6};
   f.beamCount=12;f.positionsM={{{0,0,0}},{{.2,0,0}}};
  }else{
   c.geometry.channels=1;c.surveillanceChannels={1};
   c.reference.mode=ReferenceMode::capturedDedicated;c.reference.channels={0};
  }
  c.presence=wire::mandatoryPresence(c);
  auto s=createProcess(c,options);
  auto in=s->input();std::fill_n(in.data,in.size,std::complex<double>{1.0,-0.5});
  s->begin({1,1,1000,{7,f.sourcePlan,0,f.sourceSamplesPerCpi,f.sourceLane}});
  const auto v=s->receivePrepared();
  check(v.detectionCount==1&&v.canonicalDetections.size==64&&v.canonicalMeasurements.size==64&&
   v.trackerCheckpoint.size>trackerHeaderWords,"Canonical IPC lost detections or tracks");
  if(publishMap){
   const auto geom=presentationGeometry(c.geometry.doppler,c.geometry.delays);
   check(v.presentationMap.data&&v.presentationMap.size==geom.totalWords&&
    geom.outRows*geom.outCols<=presentationDefaultMaxCells,"Live canonical IPC omitted bounded presentation map");
   wire::Reader ph{{reinterpret_cast<const uint8_t*>(v.presentationMap.data),v.presentationMap.size*4}};
   check(ph.u32(0)==presentationMapMagic&&ph.u32(4)==geom.outRows&&ph.u32(8)==geom.outCols&&
    ph.u32(12)==geom.stride&&std::isfinite(ph.f64(16))&&std::isfinite(ph.f64(24)),
    "Live canonical presentation map header/metrics invalid");
   for(uint32_t i=presentationHeaderWords;i<geom.totalWords;++i){
    float cell=0;std::memcpy(&cell,v.presentationMap.data+i,4);
    check(std::isfinite(cell),"Live canonical presentation map cell nonfinite");
   }
  }else{
   check(!v.presentationMap.data&&!v.presentationMap.size,"Offline canonical IPC leaked presentation map");
  }
  s->commit(v.trackerToken);s->published();s.reset();reaped();
 }
}
void failure(const std::string&exe,const char*mode){
 ++cases;const auto start=std::chrono::steady_clock::now();bool failed=false;std::unique_ptr<Session>s;
 try{s=session(exe,mode);auto v=prepared(*s,1);s->commit(v.trackerToken);s->published();}catch(const std::exception&){failed=true;}
 check(failed,"Injected worker failure was accepted");if(s){check(s->phase()==Phase::poisoned,"Unknown worker result did not poison session");reject([&]{s->input();},"Input allowed after unknown worker result");}s.reset();reaped();
 check(std::chrono::steady_clock::now()-start<std::chrono::seconds(3),"Injected failure exceeded bound");
}
}
namespace {
class SharedDouble:public SharedSourceBackend {
protected:
 std::string mode;uint32_t joined=0;bool active=false,bound=false;
public:
 explicit SharedDouble(std::string device):mode(std::move(device)){}
 std::unique_ptr<Backend> createLane(size_t lane,const Config& c,const Mapping& m)override{
  check(lane==joined++&&c.coherent.deviceSource&&!(c.presence&bit(Section::canonical)),"Group materialized canonical lane IQ");
  return std::make_unique<Double>(c,m);
 }
 void pushRaw(const blah2::wideband_gpu::Backend::InputView& input,uint64_t,uint64_t epoch)override{
  if(mode=="disconnect")_exit(7);
  if(mode=="timeout")std::this_thread::sleep_for(std::chrono::seconds(4));
  check(mode!="bound-test-double"||bound,"First raw input arrived without selected roles");
  check(joined==2&&epoch!=UINT64_MAX&&input.samples==128&&input.channels.size()==2,"Raw capture witness metadata differs");
  for(unsigned ch=0;ch<2;++ch)for(size_t i=0;i<input.samples;++i)
   check(input.channels[ch][i]==std::complex<float>(float(ch+1),float(i)),"Raw capture shared input differs");
  active=true;
 }
 void reset()override{active=false;}
 void shutdown()override{check(joined==2&&active,"Group released without processing both attached lanes");}
};
class BindingDouble final:public SharedDouble,public SharedSourceRoleBinding {
public:
 using SharedDouble::SharedDouble;
 void bindLaneInputOrder(size_t lane,const std::vector<uint32_t>& physical)override{
  check(!active&&joined==2&&lane==1&&physical==std::vector<uint32_t>{1,0},
   "Shared role binding differs from selected physical channels");
  bound=true;
 }
};
Config groupedConfig(const blah2::wideband_gpu::Config& source,size_t lane){
 auto c=configuration();c.geometry.channels=1;c.surveillanceChannels={1};
 c.reference.mode=ReferenceMode::capturedDedicated;c.reference.channels={0};
 c.reference.centreHz=source.lanes.at(lane).frequencyHz;c.detector.integrationCpis=8;c.tracker.n=9;c.tracker.nDelete=7;
 auto& f=c.coherent;f.enabled=f.deviceSource=true;f.sourceEpoch=0;f.sourcePlan=100+lane;
 f.sourceLane=uint32_t(lane);f.sourceSamplesPerCpi=128;f.captureSampleRateHz=256000;f.delaySampleRateHz=128000;
 f.nominalPfa=c.detector.pfa;f.ordinaryPfaFraction=1;f.upstreamSpatialTrials=1;f.familyPfaFraction=.5;
 f.detectionCapacity=12;f.familyCapacity=12288;f.selectedCandidateLimit=4096;f.ridge={true,12,3,.25};
 f.minimumPilotCoherence=.25;f.maximumNis=11;f.cpiHopSeconds=.00025;c.presence=wire::mandatoryPresence(c);return c;
}
void sharedRawLeaseChecks(const std::string& exe){
 ++cases;
 blah2::wideband_gpu::Config capture{256000,2,128,{{500000,2,0,{.25,.5,.25}},{520000,2,20000,{.25,.5,.25}}}};
 blah2::GpuProcessOptions o;o.executable=exe;o.startupMs=2000;o.frameMs=500;o.offlineFixedPublication=true;
 std::vector<std::complex<float>> a(128),b(128);
 for(size_t i=0;i<a.size();++i){a[i]={1,float(i)};b[i]={2,float(i)};}
 blah2::wideband_gpu::Backend::InputView raw{{a.data(),b.data()},128};
 auto c0=groupedConfig(capture,0),c1=groupedConfig(capture,1);

 auto src=createSharedSource(capture,"bound-test-double",o);
 check(src->supportsRoleBinding(),"Worker failed to advertise role binding");
 // Reject reservation before all lanes are attached.
 reject([&]{(void)src->acquireRawSlot(128,2);},"Raw slot acquired before lane attachment");
 auto l=src->createLane(c0,o);auto r=src->createLane(c1,o);
 reject([&]{src->bindLaneInputOrder(1,{0,0});},"Duplicate physical role accepted");
 src->reset();
 src->bindLaneInputOrder(1,{1,0});
 reject([&]{src->bindLaneInputOrder(1,{1,0});},"Duplicate binding accepted");

 // Reject invalid dimensions cleanly.
 reject([&]{(void)src->acquireRawSlot(0,2);},"Zero-sample raw slot accepted");
 reject([&]{(void)src->acquireRawSlot(129,2);},"Oversized raw slot accepted");
 reject([&]{(void)src->acquireRawSlot(128,0);},"Zero-channel raw slot accepted");
 reject([&]{(void)src->acquireRawSlot(128,1);},"Mismatched channel-count raw slot accepted");
 reject([&]{(void)src->acquireRawSlot(128,3);},"Excess channel-count raw slot accepted");

 // RAII abort-without-commit recycling + disjoint plane spacing check.
 {
  auto sub=src->acquireRawSlot(64,2);
  check(sub.active()&&sub.maxSamples==64&&sub.channels==2,"Sub-max raw slot metadata differs");
  auto* p0=sub.channel(0);auto* p1=sub.channel(1);
  check(p0&&p1&&p1-p0==64,"Sub-max raw slot planes are not disjoint with exact stride");
  reject([&]{(void)sub.channel(2);},"Out-of-range raw slot channel accepted");
  reject([&]{src->bindLaneInputOrder(0,{1,0});},"Role binding accepted with an active raw lease");
  // Double reservation rejected without invalidating active lease.
  reject([&]{(void)src->acquireRawSlot(64,2);},"Double raw slot reservation accepted");
  // pushRaw rejected while active lease is outstanding.
  reject([&]{src->pushRaw(raw,1,0);},"pushRaw accepted while raw slot lease active");
  check(sub.active()&&sub.channel(0)==p0,"Rejected double reservation or pushRaw corrupted active lease");
  std::fill_n(p0,64,std::complex<float>{9.f,-9.f});
  std::fill_n(p1,64,std::complex<float>{-9.f,9.f});
 }
 // Destroying sub without committing must recycle immediately.
 {
  auto movedFrom=src->acquireRawSlot(128,2);
  auto movedTo=std::move(movedFrom);
  check(!movedFrom.active()&&movedTo.active(),"Move construction failed to transfer raw slot lease");
  reject([&]{(void)movedFrom.channel(0);},"Moved-from raw slot lease remained writable");
  movedTo.release();
  check(!movedTo.active(),"Explicit release left raw slot lease active");
  reject([&]{(void)movedTo.channel(0);},"Released raw slot lease remained writable");
 }

 // Bit-for-bit Dispatch & payload equivalence: acquireRawSlot + commitRawSlot vs pushRaw.
 auto refSrc=createSharedSource(capture,"cpu-test-double",o);
 auto rl=refSrc->createLane(c0,o);auto rr=refSrc->createLane(c1,o);
 check(!refSrc->supportsRoleBinding(),"Legacy worker advertised role binding");
 reject([&]{refSrc->bindLaneInputOrder(1,{1,0});},"Legacy worker received unsupported binding");
 const auto refD0=refSrc->pushRaw(raw,1,0);
 const auto refD1=refSrc->pushRaw(raw,129,0);
 {
  auto lease0=src->acquireRawSlot(128,2);
  std::copy_n(a.data(),128,lease0.channel(0));
  std::copy_n(b.data(),128,lease0.channel(1));
  // Cross-source ownership mismatch must be rejected without corrupting either source.
  reject([&]{refSrc->commitRawSlot(std::move(lease0),257,0);},"Cross-source raw slot commit accepted");
  check(lease0.active(),"Cross-source rejection corrupted source lease");
  const auto d0=src->commitRawSlot(std::move(lease0),1,0);
  check(!lease0.active(),"Committed raw slot lease remained active");
  check(d0.lanes.size()==refD0.lanes.size()&&d0.resetHistory==refD0.resetHistory,
   "Leased commit dispatch shape differs from pushRaw");
  for(size_t i=0;i<d0.lanes.size();++i){
   check(d0.lanes[i].firstRemainder==refD0.lanes[i].firstRemainder&&
    d0.lanes[i].outputSamples==refD0.lanes[i].outputSamples&&
    d0.lanes[i].decimation==refD0.lanes[i].decimation,
    "Leased commit lane dispatch differs from pushRaw");
  }
 }
 // Reject tampered metadata and verify reservation is recycled cleanly.
 {
  auto tampered=src->acquireRawSlot(128,2);
  tampered.maxSamples=64;
  reject([&]{src->commitRawSlot(std::move(tampered),129,0);},"Tampered raw slot maxSamples accepted");
 }
 // Reject discontinuous first/epoch on commitRawSlot and verify clean recycle.
 {
  auto gap=src->acquireRawSlot(128,2);
  std::copy_n(a.data(),128,gap.channel(0));
  std::copy_n(b.data(),128,gap.channel(1));
  reject([&]{src->commitRawSlot(std::move(gap),132,0);},"Discontinuous leased first sample accepted");
 }
 {
  auto badEpoch=src->acquireRawSlot(128,2);
  std::copy_n(a.data(),128,badEpoch.channel(0));
  std::copy_n(b.data(),128,badEpoch.channel(1));
  reject([&]{src->commitRawSlot(std::move(badEpoch),129,1);},"Discontinuous leased epoch accepted");
 }
 // Valid commit succeeds immediately after rejected commits, matching pushRaw exactly.
 {
  auto lease1=src->acquireRawSlot(128,2);
  std::copy_n(a.data(),128,lease1.channel(0));
  std::copy_n(b.data(),128,lease1.channel(1));
  const auto d1=src->commitRawSlot(std::move(lease1),129,0);
  check(d1.lanes.size()==refD1.lanes.size()&&d1.resetHistory==refD1.resetHistory&&
   d1.lanes[0].firstRemainder==refD1.lanes[0].firstRemainder&&
   d1.lanes[0].outputSamples==refD1.lanes[0].outputSamples&&
   d1.lanes[1].outputSamples==refD1.lanes[1].outputSamples,
   "Second leased commit dispatch differs from pushRaw");
 }
 // Interleaving pushRaw after committed lease works seamlessly.
 src->pushRaw(raw,257,0);
 reject([&]{src->bindLaneInputOrder(0,{1,0});},"Role binding after first input accepted");

 // F5 caller serialization contract: reset() and shutdown() MUST fail closed
 // while any RawSlotLease is active (including when another thread is actively
 // writing into lease.channel()), and succeed cleanly once released.
 {
  auto activeLease=src->acquireRawSlot(128,2);
  auto* ch0=activeLease.channel(0);
  auto* ch1=activeLease.channel(1);
  std::atomic<bool> writerStarted{false},stopWriter{false};
  std::thread writer([&]{
   writerStarted.store(true,std::memory_order_release);
   uint32_t iter=0;
   while(!stopWriter.load(std::memory_order_acquire)){
    for(size_t i=0;i<128;++i){
     ch0[i]={float(iter&15u),float(i)};
     ch1[i]={float((iter+1u)&15u),float(i)};
    }
    ++iter;
   }
  });
  while(!writerStarted.load(std::memory_order_acquire))std::this_thread::yield();
  reject([&]{src->reset();},"reset() succeeded while RawSlotLease was active");
  reject([&]{src->shutdown();},"shutdown() succeeded while RawSlotLease was active");
  check(activeLease.active(),"Rejected reset/shutdown corrupted active RawSlotLease");
  stopWriter.store(true,std::memory_order_release);
  writer.join();
  activeLease.release();
  l->resetInput();r->resetInput();src->reset();
  reject([&]{src->bindLaneInputOrder(0,{1,0});},"Reset reopened startup binding after input");
  auto fresh=src->acquireRawSlot(128,2);
  std::copy_n(a.data(),128,fresh.channel(0));
  std::copy_n(b.data(),128,fresh.channel(1));
  src->commitRawSlot(std::move(fresh),901,0);
 }

 // Abnormal Group destruction while a RawSlotLease AND an escaped channel()
 // pointer outlive SharedSource: ~Group() must not deadlock, must invalidate
 // future channel()/commitRawSlot(), AND must keep the underlying mmap alive
 // until the last RawSlotLease releases (zero UAF / SIGSEGV).
 SharedSource::RawSlotLease outlivingLease;
 std::complex<float>* escapedCh0=nullptr;
 {
  outlivingLease=src->acquireRawSlot(128,2);
  escapedCh0=outlivingLease.channel(0);
  escapedCh0[0]={42.0f,-7.0f};
  escapedCh0[127]={13.0f,9.0f};
  reject([&]{src->shutdown();},"shutdown() succeeded while outliving RawSlotLease was active");
  l.reset();r.reset();
  src.reset(); // Abnormal destruction with live lease on same thread (no deadlock!)
 }
 check(!outlivingLease.active(),"Abnormal Group destruction left outliving RawSlotLease active");
 reject([&]{(void)outlivingLease.channel(0);},"Invalidated outliving RawSlotLease allowed new channel()");
 // Escaped pointer remains safely mapped and readable/writable until release()!
 check(escapedCh0[0]==std::complex<float>(42.0f,-7.0f)&&escapedCh0[127]==std::complex<float>(13.0f,9.0f),
  "Outliving RawSlotLease mapping lost contents after abnormal Group destruction");
 escapedCh0[64]={99.0f,1.0f};
 check(escapedCh0[64]==std::complex<float>(99.0f,1.0f),
  "Outliving RawSlotLease mapping not writable prior to release");
 outlivingLease.release();

 // Clean shutdown after releasing lease rejects post-shutdown acquireRawSlot.
 {
  auto cleanSrc=createSharedSource(capture,"cpu-test-double",o);
  auto cl=cleanSrc->createLane(c0,o);auto cr=cleanSrc->createLane(c1,o);
  auto l0=cleanSrc->acquireRawSlot(128,2);
  std::copy_n(a.data(),128,l0.channel(0));
  std::copy_n(b.data(),128,l0.channel(1));
  cleanSrc->commitRawSlot(std::move(l0),1,0);
  cl.reset();cr.reset();cleanSrc->shutdown();
  reject([&]{(void)cleanSrc->acquireRawSlot(128,2);},"Post-shutdown raw slot acquisition accepted");
  cleanSrc.reset();
 }
 rl.reset();rr.reset();refSrc->shutdown();refSrc.reset();
 reaped();
}

void tracePipeChildHelper(const char* mode){
 // Child runs with VW_TRACE_SHARED_SOURCE=1 and stderr redirected to an undrained pipe.
 // Must NEVER hang on either an initially empty pipe with >1 MiB trace payload OR a pre-filled full pipe.
 const auto t0=std::chrono::steady_clock::now();
 for(uint32_t i=0;i<6000u;++i){
  blah2::vw_trace::recordAtscHostPhase("pipe_stress_phase_long_name_for_1mib_payload",
   3072000u,(i&1u)!=0u,uint64_t(i)*1000u,uint64_t(i)*1000u+500u,uint64_t(i)*64u);
 }
 blah2::vw_trace::flush(mode);
 const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(
  std::chrono::steady_clock::now()-t0).count();
 const uint64_t skipped=blah2::vw_trace::registry().skippedOnPipeCount();
 if(ms>1000||skipped==0)_exit(3);
 // Signal ACK byte on fd 3 (parent verifies ACK arrives without draining stderr pipe).
 const char ack='A';
 if(::write(3,&ack,1)!=1)_exit(4);
 _exit(0);
}

void tracePipeSafetyChecks(const std::string& exe){
 ++cases;
 // 1. Test BOTH initially writable EMPTY pipe (>1 MiB trace payload) AND pre-filled FULL pipe.
 for(bool prefill:{false,true}){
  int errPipe[2]{-1,-1},ackPipe[2]{-1,-1};
  check(::pipe(errPipe)==0&&::pipe(ackPipe)==0,"pipe creation failed");
  if(prefill){
   const int fl=::fcntl(errPipe[1],F_GETFL,0);
   ::fcntl(errPipe[1],F_SETFL,fl|O_NONBLOCK);
   std::array<char,4096> fill{};fill.fill('L');
   for(size_t sz:{size_t(4096),size_t(256),size_t(1)}){
    while(::write(errPipe[1],fill.data(),sz)>0){}
   }
   ::fcntl(errPipe[1],F_SETFL,fl);
  }
  const pid_t pid=::fork();
  check(pid>=0,"fork failed for trace pipe test");
  if(pid==0){
   ::close(errPipe[0]);::close(ackPipe[0]);
   ::dup2(errPipe[1],STDERR_FILENO);::close(errPipe[1]);
   ::dup2(ackPipe[1],3);::close(ackPipe[1]);
   setenv("VW_TRACE_SHARED_SOURCE","1",1);
   unsetenv("VW_TRACE_FILE");
   const char* arg=prefill?"--trace-pipe-full":"--trace-pipe-empty";
   char* argv[]={const_cast<char*>(exe.c_str()),const_cast<char*>(arg),nullptr};
   ::execv(exe.c_str(),argv);
   _exit(99);
  }
  ::close(errPipe[1]);::close(ackPipe[1]);
  // Wait for ACK WITHOUT draining errPipe[0] — proves zero blocking on both empty-1MiB & full pipes!
  pollfd pfd{ackPipe[0],POLLIN,0};
  const int pr=::poll(&pfd,1,2000);
  char ack=0;
  const ssize_t got=(pr>0)?::read(ackPipe[0],&ack,1):0;
  // Now drain errPipe[0] and reap child. On the empty pipe, assert ZERO bytes written!
  const int rfl=::fcntl(errPipe[0],F_GETFL,0);
  ::fcntl(errPipe[0],F_SETFL,rfl|O_NONBLOCK);
  std::array<char,4096> drain{};
  size_t drainedBytes=0;
  for(ssize_t r=0;(r=::read(errPipe[0],drain.data(),drain.size()))>0;)drainedBytes+=size_t(r);
  ::close(errPipe[0]);::close(ackPipe[0]);
  int status=0;
  check(::waitpid(pid,&status,0)==pid,"waitpid failed for trace pipe child");
  if(!prefill)check(drainedBytes==0,"VW_TRACE wrote bytes to untrusted pipe without VW_TRACE_FILE");
  check(pr>0&&got==1&&ack=='A'&&WIFEXITED(status)&&WEXITSTATUS(status)==0,
   prefill?"VW_TRACE hung or failed on pre-filled full pipe":"VW_TRACE hung or failed on initially empty 1MiB pipe");
 }

 // 2. Test VW_TRACE_FILE regular file capture with full SharedSource worker shutdown!
 {
  const std::string tracePath="/tmp/vw_t4_trace_unit_"+std::to_string(long(getpid()))+".trace";
  std::remove(tracePath.c_str());
  setenv("VW_TRACE_SHARED_SOURCE","1",1);
  setenv("VW_TRACE_FILE",tracePath.c_str(),1);
  blah2::wideband_gpu::Config capture{256000,2,128,{{500000,2,0,{.25,.5,.25}},{520000,2,20000,{.25,.5,.25}}}};
  blah2::GpuProcessOptions o;o.executable=exe;o.startupMs=2000;o.frameMs=500;o.offlineFixedPublication=true;
  std::vector<std::complex<float>> a(128),b(128);
  for(size_t i=0;i<a.size();++i){a[i]={1,float(i)};b[i]={2,float(i)};}
  blah2::wideband_gpu::Backend::InputView raw{{a.data(),b.data()},128};
  auto c0=groupedConfig(capture,0),c1=groupedConfig(capture,1);
  auto src=createSharedSource(capture,"cpu-test-double",o);
  auto l=src->createLane(c0,o);auto r=src->createLane(c1,o);
  src->pushRaw(raw,0,0);
  l.reset();r.reset();src->shutdown();src.reset();
  unsetenv("VW_TRACE_FILE");
  unsetenv("VW_TRACE_SHARED_SOURCE");
  reaped();
  std::ifstream in(tracePath);
  const std::string content((std::istreambuf_iterator<char>(in)),std::istreambuf_iterator<char>());
  std::remove(tracePath.c_str());
  check(content.find("kind=worker_source")!=std::string::npos&&
        content.find("dropped=0")!=std::string::npos,
   "VW_TRACE_FILE missed worker_source records or dropped records");
 }
}
void sharedChecks(const std::string& exe){
 blah2::wideband_gpu::Config capture{256000,2,128,{{500000,2,0,{.25,.5,.25}},{520000,2,20000,{.25,.5,.25}}}};
 blah2::GpuProcessOptions o;o.executable=exe;o.startupMs=2000;o.frameMs=500;o.offlineFixedPublication=true;
 std::vector<std::complex<float>> a(128),b(128);for(size_t i=0;i<a.size();++i){a[i]={1,float(i)};b[i]={2,float(i)};}
 blah2::wideband_gpu::Backend::InputView raw{{a.data(),b.data()},128};
 auto c0=groupedConfig(capture,0),c1=groupedConfig(capture,1);
 {
  auto liveOpt=o;liveOpt.offlineFixedPublication=false;
  auto lc0=c0,lc1=c1;lc0.coherent.sourceEpoch=UINT64_MAX;lc1.coherent.sourceEpoch=UINT64_MAX;
  auto live=createSharedSource(capture,"cpu-test-double",liveOpt);
  auto ll=live->createLane(lc0,liveOpt);auto lr=live->createLane(lc1,liveOpt);
  live->pushRaw(raw,0,1);
  reject([&]{live->pushRaw(raw,128,2);},"Live unreset epoch jump admitted");
  ll->resetInput();lr->resetInput();live->reset();
  live->pushRaw(raw,0,2);
  ll.reset();lr.reset();live->shutdown();
 }
 reject([&]{createSharedSource(capture,"fp64-unavailable",o);},"Unavailable device accepted");
 auto wrongRate=c0;wrongRate.coherent.captureSampleRateHz/=2;
 {auto bad=createSharedSource(capture,"cpu-test-double",o);
  reject([&]{bad->createLane(wrongRate,o);},"Mismatched raw rate admitted");}
 auto normal=createSharedSource(capture,"cpu-test-double",o);
 reject([&]{normal->pushRaw(raw,1,0);},"Group accepted raw input before attachment");
 reject([&]{normal->createLane(c1,o);},"Out-of-order lane attached");
 auto loud=c0;loud.presence|=bit(Section::maps);
 reject([&]{normal->createLane(loud,o);},"Dense maps accepted in shared frontend");
 auto l=normal->createLane(c0,o);auto r=normal->createLane(c1,o);
 reject([&]{l->input();},"Grouped session returned a per-lane host payload");
 reject([&]{normal->createLane(c0,o);},"Duplicate group member accepted");
 auto d=normal->pushRaw(raw,1,0);check(d.lanes.size()==2&&d.lanes[0].firstRemainder==1&&d.lanes[1].outputSamples==64,"Decimated range lost source phase");
 reject([&]{normal->pushRaw(raw,132,0);},"Unreset source gap admitted");
 reject([&]{normal->pushRaw(raw,129,1);},"Unreset capture epoch admitted");
 normal->pushRaw(raw,129,0);
 l->resetInput();r->resetInput();normal->reset();normal->pushRaw(raw,901,0);
 l.reset();r.reset();normal->shutdown();normal.reset();reaped();
 {
  // Regression: a shared-source worker spawned on a consumer thread (such as
  // during AutomaticInputRoles rebinding) must shut down cleanly before its
  // spawning thread exits, while Linux PR_SET_PDEATHSIG remains active.
  std::exception_ptr workerError;
  std::thread consumer([&]{
   try{
    auto rebound=createSharedSource(capture,"cpu-test-double",o);
    auto rl=rebound->createLane(c0,o);auto rr=rebound->createLane(c1,o);
    rebound->pushRaw(raw,0,0);
    rl.reset();rr.reset();rebound->shutdown();rebound.reset();
   }catch(...){workerError=std::current_exception();}
  });
  consumer.join();
  if(workerError)std::rethrow_exception(workerError);
  reaped();
 }
 {
  // Shared-source non-canonical (host tracker / MCC) mode: deviceSource=true,
  // coherent.enabled=false, maps+detections present, canonical host IQ absent.
  auto nc=[&](size_t lane){
   auto c=configuration();c.geometry.channels=1;c.surveillanceChannels={1};
   c.reference.mode=ReferenceMode::capturedDedicated;c.reference.channels={0};
   c.reference.centreHz=capture.lanes.at(lane).frequencyHz;
   c.detector.integrationCpis=8;c.tracker={};
   auto& f=c.coherent;f.enabled=false;f.deviceSource=true;f.sourceEpoch=UINT64_MAX;
   f.sourcePlan=200+lane;f.sourceLane=uint32_t(lane);f.sourceSamplesPerCpi=128;
   f.captureSampleRateHz=256000;f.delaySampleRateHz=128000;
   c.presence=wire::mandatoryPresence(c);return c;
  };
  auto ncOpt=o;ncOpt.offlineFixedPublication=false;
  auto nc0=nc(0),nc1=nc(1);
  auto grp=createSharedSource(capture,"cpu-test-double",ncOpt);
  auto nl=grp->createLane(nc0,ncOpt);auto nr=grp->createLane(nc1,ncOpt);
  reject([&]{nl->input();},"Non-canonical shared-source session exposed host IQ input");
  grp->pushRaw(raw,0,1);
  Frame f0{1,1,1000,{1,nc0.coherent.sourcePlan,0,128,0}};
  nl->begin(f0,0);
  auto rdy=nl->receiveReferenceReady();
  check(rdy.readyEvidence.size==evidence::ready::bytes,"Non-canonical shared-source readyEvidence missing");
  auto prep=nl->receivePrepared();
  check(prep.maps.size==21&&prep.fused.size==21,"Non-canonical shared-source maps/fused missing");
  nl->commit(prep.trackerToken);nl->published();
  nl.reset();nr.reset();grp->shutdown();grp.reset();reaped();
 }
 setenv("VECTORWARP_TEST_RESIDENT_MODE","reference-error",1);
 auto failed=createSharedSource(capture,"cpu-test-double",o);l=failed->createLane(c0,o);r=failed->createLane(c1,o);
 failed->pushRaw(raw,0,0);
 l->begin({1,1,0,{0,c0.coherent.sourcePlan,0,128,0}});
 reject([&]{l->receivePrepared();},"Sibling source failure was published");
 reject([&]{failed->pushRaw(raw,128,0);},"Failed group accepted later source");
 l.reset();r.reset();failed.reset();
 unsetenv("VECTORWARP_TEST_RESIDENT_MODE");
 for(const char* fault:{"disconnect","timeout"}){
  auto bounded=o;bounded.frameMs=150;auto interrupted=createSharedSource(capture,fault,bounded);
  auto a=interrupted->createLane(c0,o),b=interrupted->createLane(c1,o);
  const auto start=std::chrono::steady_clock::now();
  reject([&]{interrupted->pushRaw(raw,0,0);},"Disconnected/late worker accepted raw source");
  reject([&]{interrupted->pushRaw(raw,128,0);},"Poisoned raw source resumed");
  check(std::chrono::steady_clock::now()-start<std::chrono::seconds(2),"Shared worker fault exceeded bound");
 }
 sharedRawLeaseChecks(exe);
 std::cout<<"COMPLETE grouped raw transport, raw slot lease, two lane attachments, epoch zero, reset, source refusal and sticky lane failure; gpu_execution=0\n";
}
}
int main(int argc,char**argv)try{
 if(argc==2&&std::strcmp(argv[1],"--trace-pipe-empty")==0){tracePipeChildHelper("pipe_empty_1mb");return 0;}
 if(argc==2&&std::strcmp(argv[1],"--trace-pipe-full")==0){tracePipeChildHelper("pipe_full");return 0;}
 if(argc==2&&std::strcmp(argv[1],"--resident-source-v1")==0)return runSharedSourceWorker(
  [](const auto&,const auto& device)->std::unique_ptr<SharedSourceBackend>{
   if(device=="fp64-unavailable")throw std::runtime_error("FP64 unavailable");
   if(device=="bound-test-double")return std::make_unique<BindingDouble>(device);
   return std::make_unique<SharedDouble>(device);
  });
 if(argc==2&&std::strcmp(argv[1],"--shared-source-only")==0){sharedChecks(argv[0]);return 0;}
 if(argc==2&&std::strcmp(argv[1],"--shared-raw-lease-only")==0){sharedRawLeaseChecks(argv[0]);std::cout<<"COMPLETE shared-raw-lease CPU-only cases="<<cases<<" checks="<<checks<<" gpu_execution=0\n";return 0;}
 if(argc==2&&std::strcmp(argv[1],"--temporal-v1")==0){
  class TemporalDouble final:public blah2::temporal_gpu::Backend {
   uint32_t count_,depth_,available_=0;
  public:
   explicit TemporalDouble(const blah2::temporal_gpu::Config& c):count_(uint32_t(c.delayAxis.size()*c.dopplerAxis.size())),depth_(c.detector.integrationCpis){
    check(c.detector.currentCpiPreferenceSnr==9.1,"Temporal map transport lost exact merge threshold");}
   void reset()override{available_=0;}
   void process(const std::complex<double>* input,blah2::temporal_gpu::Output& output)override{
    if(input[0].real()<0)throw std::runtime_error("injected temporal rejection");
    output.metrics.available=available_=std::min(available_+1,depth_);output.metrics.count=0;
    for(uint32_t i=0;i<count_;++i)output.display[i]=input[i].real();
   }
  };
  return blah2::temporal_gpu::runWorker([](const auto& c){return std::make_unique<TemporalDouble>(c);});
 }
 if(argc==2&&std::strcmp(argv[1],"--resident-v5")==0)return runWorker([](const Config&c,const Mapping&m){return std::make_unique<Double>(c,m);});
 setenv("BLAH2_REPLAY_GPU_QUALIFICATION","untrusted-inherited-recipe",1);
 check(argc==1,"Unexpected CPU process fixture argument");const std::string exe=argv[0];
 {
  blah2::temporal_gpu::Config config;config.sampleRate=6144000;config.device="cpu-test-double";
  config.detector.enabled=true;config.detector.guard=2;config.detector.train=6;config.detector.pfa=1e-6;
  config.detector.centroidDopplerResolution=2;config.detector.integrationCpis=8;
  config.detector.currentCpiPreferenceSnr=9.1;
  static_assert(blah2::temporal_gpu::moduleAbi==2&&blah2::temporal_gpu::protocol==0x42545002);
  for(int i=0;i<1261;++i)config.delayAxis.push_back(i-31);
  config.dopplerAxis={-2,0,2};
  blah2::GpuProcessOptions options;options.executable=exe;options.startupMs=2000;options.frameMs=150;
  auto temporal=blah2::temporal_gpu::createProcess(config,options);
  std::fill_n(temporal->input(),config.delayAxis.size()*config.dopplerAxis.size(),std::complex<double>{7,0});
  for(uint64_t i=1;i<=9;++i){const auto& out=temporal->process(i);
   check(out.metrics.available==std::min(uint64_t(8),i)&&out.display[1260]==7,"Temporal map transport/warmup differs");}
  temporal->reset();check(temporal->process(10).metrics.available==1,"Temporal reset retained history");
  reject([&]{temporal->process(10);},"Temporal duplicate sequence admitted");
  temporal->input()[0]={-1,0};reject([&]{temporal->process(11);},"Temporal numeric rejection accepted");
  reject([&]{temporal->input();},"Failed temporal worker retained input");temporal.reset();reaped();
 }
 worker_isolation_fixture::verify([&](bool absent){
  blah2::GpuProcessOptions options;options.executable=absent?exe+".absent":exe;
  options.startupMs=2000;options.frameMs=150;
  auto worker=createProcess(configuration(),options);
 });
 normal(exe);deadlineCases(exe);dedicated(exe);snapshots(exe);inputResets(exe);startupQualification(exe);canonicalPresentationCases(exe);sharedRawLeaseChecks(exe);tracePipeSafetyChecks(exe);
 for(const char*mode:{"init-error","init-timeout","reference-error","radar-exit","frame-timeout","commit-exit","commit-timeout","published-timeout","mask-substitution"})failure(exe,mode);
 unsetenv("VECTORWARP_TEST_RESIDENT_MODE");std::cout<<"COMPLETE resident-process CPU-only cases="<<cases<<" checks="<<checks<<" gpu_execution=0\n";return 0;
}catch(const std::exception&e){std::cerr<<"FAIL resident-process: "<<e.what()<<'\n';return 1;}
