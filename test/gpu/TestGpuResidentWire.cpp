#include "GpuResidentWire.h"
#include "TemporalCandidateCell.h"
#include "GpuResidentInput.h"
#include "GpuResidentProof.h"
#include "CpuEvidenceDouble.h"
#include "process/tracker/TrackerDiagnosticsJson.h"
#include "ResidentReplayFixture.h"
#include "../../core/TrackBeforeDetect.private.h"
#include <algorithm>
#include <iostream>
#include <functional>
#include <vector>

using namespace blah2::resident;
namespace {
// ABI20 retains tracker offsets and replaces reserved output with a phasor span.
static_assert(offsetof(TrackerConfig,reservedPolicy)==80&&
 offsetof(TrackerConfig,normalizedInnovationGate)==83&&
 offsetof(TrackerConfig,reservedLimit)==84&&sizeof(TrackerConfig)==88,
 "Resident tracker configuration padding changed");
static_assert(offsetof(OutputViews,causalTrace)==offsetof(OutputViews,selectedComplex)+
 sizeof(Span<const std::complex<double>>),"Resident selected product footprint changed");
unsigned checked=0, rejected=0;
void check(bool ok,const char* label){++checked;if(!ok)throw std::runtime_error(label);}
template<class F>void reject(F f,const char*label,const char*reason=nullptr){bool failed=false;
 try{f();}catch(const std::invalid_argument& error){failed=true;
  if(reason)check(std::string(error.what())==reason,"Wrong refusal reason");}
 check(failed,label);++rejected;}
template<size_t N>ConstBytes bytes(const std::array<uint8_t,N>& a){return {a.data(),a.size()};}
Config config(){
 Config c;c.inputChannels=2;auto&g=c.geometry;g.kind=blah2::GpuWorkKind::radar;
 g.range=12;g.doppler=7;g.delays=3;g.channels=2;g.delayMin=-1;
 g.clutterSamples=64;g.clutterBins=4;g.clutterDelayMin=0;
 c.correlation=9;c.sampleRate=128000;c.middle=0;c.epoch=9;
 c.surveillanceChannels={0,1};c.delayAxis={-1,0,1};
 const double resolution=1.0/(63.0/128000);c.dopplerAxis={-3*resolution,-2*resolution,-resolution,0,resolution,2*resolution,3*resolution};c.spectrumBins=64;
 c.reference.channels={0,1};c.reference.analysisSamples=64;
 c.detector.enabled=true;c.detector.guard=1;c.detector.train=2;
 c.detector.pfa=.001;c.detector.centroidDopplerResolution=2;c.detector.integrationCpis=2;
 c.tracker.enabled=true;c.tracker.capacity=4;c.tracker.m=2;c.tracker.n=3;c.tracker.nDelete=2;
 c.tracker.cpi=63.0/128000;c.tracker.maxAccInit=0;c.tracker.rangeRes=1;c.tracker.lambda=1;
 c.device="4098:27039:1";c.presence=wire::mandatoryPresence(c);
 for(unsigned i=16;i<=24;++i)c.presence|=uint64_t(1)<<i;
 return c;
}
void packetCases(){
 static_assert(moduleAbi==24&&protocol==0x42475218,"Resident ABI/protocol changed without test review");
 validateModuleAbi(24);
 for(unsigned abi:{0u,14u,15u,16u,17u,18u,19u,20u,21u,22u,23u,25u})reject([&]{validateModuleAbi(abi);},"Legacy/unknown module ABI accepted ABI24 configuration","Resident module ABI24 required for stamped capture and final products");
 for(uint32_t depth:{1u,2u,4u,8u}){
  track_before_detect::validateBeamHistory(depth,UINT32_MAX);
  if(depth==2)reject([&]{track_before_detect::validateBeamHistory(depth,0);},"Two-CPI beam history silently disabled");
  else track_before_detect::validateBeamHistory(depth,0);
 }
 Packet p;p.op=Op::restore;p.session={7,8};p.requestId=UINT64_C(0x100000009);
 p.frame={UINT64_C(0x200000005),UINT64_C(0x300000006),UINT64_C(0x400000007)};
 p.epoch=9;p.mappedBytes=4096;p.descriptorCount=29;p.presence=bit(Section::canonical);
 p.tracker={9,UINT64_C(0x500000008),p.frame.logicalId,p.frame.consumedSequence};
 p.phase=Phase::idle;p.restoreTrackerSlot=1;const auto raw=encode(p);const auto q=decode(bytes(raw));
 check(q.requestId==p.requestId&&q.frame.logicalId==p.frame.logicalId&&q.frame.consumedSequence==p.frame.consumedSequence&&q.frame.signalTimestampMs==p.frame.signalTimestampMs&&wire::same(q.tracker,p.tracker),"Packet lost high-word identity");
 check(q.restoreTrackerSlot==1&&raw[132]==1&&raw[133]==0,"Restore slot is not explicit input132");
 auto withDiagnostic=p;withDiagnostic.op=Op::begin;withDiagnostic.restoreTrackerSlot=0;withDiagnostic.presence|=bit(Section::filtered);withDiagnostic.diagnosticPresence=bit(Section::filtered);
 check(decode(bytes(encode(withDiagnostic))).diagnosticPresence==bit(Section::filtered),"Requested diagnostic mask did not round trip");
 auto bad32=[&](size_t at,uint32_t value){auto b=raw;wire::Writer{{b.data(),b.size()}}.u32(at,value);reject([&]{decode(bytes(b));},"Malformed packet accepted");};
 bad32(0,0x42475004);bad32(0,0x4247520c);bad32(0,0x4247520e);bad32(0,0x4247520f);bad32(0,0x42475213);bad32(0,0x42475215);bad32(0,0x42475216);bad32(0,0x42475217);bad32(0,0x42475219);bad32(4,159);bad32(8,0);bad32(8,21);bad32(12,1);
 bad32(80,33);bad32(84,6);bad32(128,8);bad32(132,2);bad32(136,1);bad32(140,513);bad32(144,1);bad32(144,uint32_t(bit(Section::filtered)));bad32(152,1);
 auto b=raw;wire::Writer w{{b.data(),b.size()}};w.u64(16,0);w.u64(24,0);reject([&]{decode(bytes(b));},"Zero nonce accepted");
 b=raw;w.u32(8,uint32_t(Op::begin));reject([&]{decode(bytes(b));},"Non-restore input slot accepted");
 b=raw;w.u64(72,replaySharedLimit+1);reject([&]{decode(bytes(b));},"Oversize mapping accepted");
 reject([&]{decode({raw.data(),159});},"Short packet accepted");
 reject([&]{decode({nullptr,packetBytes});},"Null packet accepted");
 for(const auto op:{Op::resetInput,Op::inputReset}){
  auto reset=p;reset.op=op;reset.restoreTrackerSlot=0;reset.frame={};reset.tracker={};
  const auto decoded=decode(bytes(encode(reset)));
  check(decoded.op==op&&!decoded.frame.logicalId&&wire::same(decoded.tracker,{}),
   "Input reset operation did not round trip");
 }
}
void trackerDiagnosticsCases(){
 const auto c=config();const auto layout=makeLayout(c,4096);
 std::vector<uint8_t> storage(layout.bytes);Mapping map{storage.data(),storage.size(),layout};
 Packet packet;packet.phase=Phase::prepared;packet.frame={1,2,3000};packet.session={7,8};packet.epoch=c.epoch;
 CpuEvidenceDouble fixture{c,map};fixture.prepared(packet);
 auto raw=map.bytes(Section::preparedEvidence);wire::Writer writer{raw};
 TrackerFrameDiagnostics expected;expected.noOp=true;uint64_t value=UINT64_C(0x100000000);
 for(const auto& field:trackerDiagnosticFields)expected.*field.member=++value;
 wire::writeTrackerDiagnostics(writer,evidence::prepared::trackerDiagnostics,expected);
 writer.u32(evidence::prepared::trackerPreparedStatus+64*4,71);
 writer.u32(evidence::prepared::trackerPreparedStatus+65*4,73);
 const auto proof=preparedProof({raw.data,raw.size});
 check(proof.trackerStatus[64]==71&&proof.trackerStatus[65]==73&&proof.gpuTimeMask==16383,
  "Prepared tracker status overlapped diagnostics or timings");
 const auto publication=annotateTrackerFrameDiagnostics("{\"timestamp\":3000,\"n\":0}",proof.trackerDiagnostics);
 rapidjson::Document json;json.Parse(publication.c_str());check(!json.HasParseError(),"Tracker publication invalid JSON");
 check(json["trackerDiagnostics"]["no_op"].GetBool(),"Prepared no-op flag lost in publication");
 for(const auto& field:trackerDiagnosticFields)
  check(json["trackerDiagnostics"][field.name].GetUint64()==expected.*field.member,
   "Prepared tracker counter lost precision or omitted from publication");
 writer.u32(evidence::prepared::trackerDiagnostics,0);
 reject([&]{preparedProof({raw.data,raw.size});},"Absent diagnostics accepted as all-zero measurements");
 writer.u32(evidence::prepared::trackerDiagnostics,1);writer.u32(evidence::prepared::trackerDiagnostics+4,2);
 reject([&]{preparedProof({raw.data,raw.size});},"Malformed no-op flag accepted");
}
void temporalProofCases(){
 for(uint32_t maximum:{4u,8u}){
  auto c=config();c.detector.integrationCpis=maximum;c.tracker.n=maximum+1;
  c.tracker.nDelete=maximum-1;
  c.fusion={FusionMode::coherentRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,6};
  c.presence|=wire::mandatoryPresence(c);validateConfig(c);
  const auto layout=makeLayout(c,4096);std::vector<uint8_t> storage(layout.bytes);
  Mapping map{storage.data(),storage.size(),layout};CpuEvidenceDouble fixture{c,map};fixture.device();
  Packet packet;packet.phase=Phase::prepared;packet.session={7,8};packet.epoch=c.epoch;
  packet.presence=c.presence;packet.mappedBytes=layout.bytes;
  for(uint32_t available:{1u,maximum,1u}){
   ++packet.frame.logicalId;++packet.frame.consumedSequence;packet.frame.signalTimestampMs+=1000;
   packet.tracker={c.epoch,17,packet.frame.logicalId,packet.frame.consumedSequence};
   fixture.ready(packet);fixture.prepared(packet);
   wire::Writer writer{map.bytes(Section::preparedEvidence)};
   writer.u32(evidence::prepared::postprocessStatus+28*4,available==maximum);
   validateEvidence(c,packet,map.read(Section::readyEvidence),map.read(Section::preparedEvidence),map.read(Section::device));
   wire::Writer readyWriter{map.bytes(Section::readyEvidence)};
   const auto setRefEnergy=[&](float v){uint32_t bits=0;std::memcpy(&bits,&v,sizeof(bits));
    readyWriter.u32(evidence::ready::residentStatus+8*4,bits);};
   setRefEnergy(1234.5f);
   validateEvidence(c,packet,map.read(Section::readyEvidence),map.read(Section::preparedEvidence),map.read(Section::device));
   setRefEnergy(std::numeric_limits<float>::infinity());
   validateEvidence(c,packet,map.read(Section::readyEvidence),map.read(Section::preparedEvidence),map.read(Section::device));
   setRefEnergy(-1.0f);
   reject([&]{validateEvidence(c,packet,map.read(Section::readyEvidence),map.read(Section::preparedEvidence),map.read(Section::device));},
    "Resident Ready proof accepted negative reference energy");
   setRefEnergy(std::numeric_limits<float>::quiet_NaN());
   reject([&]{validateEvidence(c,packet,map.read(Section::readyEvidence),map.read(Section::preparedEvidence),map.read(Section::device));},
    "Resident Ready proof accepted NaN reference energy");
   setRefEnergy(0.0f);
   readyWriter.u32(evidence::ready::residentStatus+9*4,1u);
   reject([&]{validateEvidence(c,packet,map.read(Section::readyEvidence),map.read(Section::preparedEvidence),map.read(Section::device));},
    "Resident Ready proof accepted later pre-clutter energy");
   readyWriter.u32(evidence::ready::residentStatus+9*4,0u);
   writer.u32(evidence::prepared::postprocessStatus+4*4,21*(track_before_detect::detectorPassCount(maximum)-1));
   reject([&]{validateEvidence(c,packet,map.read(Section::readyEvidence),map.read(Section::preparedEvidence),map.read(Section::device));},
    "Resident proof accepted omitted current-CPI detector work");
  }
 }
}
void configCases(){
 const auto c=config();validateConfig(c);const auto canonical=encodeConfig(c);
 std::array<uint8_t,12>d{};std::array<uint8_t,56>f{};
 for(size_t i=0;i<c.delayAxis.size();++i)wire::Writer{{d.data(),d.size()}}.u32(i*4,uint32_t(c.delayAxis[i]));
 for(size_t i=0;i<c.dopplerAxis.size();++i)wire::Writer{{f.data(),f.size()}}.f64(i*8,c.dopplerAxis[i]);
 const auto decoded=decodeConfig(bytes(canonical),bytes(d),bytes(f));
 check(encodeConfig(decoded)==canonical&&decoded.delayAxis==c.delayAxis&&decoded.dopplerAxis==c.dopplerAxis,"Config/axes did not preserve canonical values");
 auto coherent=c;coherent.fusion={FusionMode::coherentRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,6};
 coherent.detector.integrationMotionBins=1;coherent.detector.integrationBeamTolerance=1;
 reject([&]{validateConfig(coherent);},"Unsupported two-CPI beam gate silently ignored");
 coherent.detector.integrationCpis=4;coherent.tracker.n=5;coherent.tracker.nDelete=4;
 const auto coherentBytes=encodeConfig(coherent);
 const auto coherentDecoded=decodeConfig(bytes(coherentBytes),bytes(d),bytes(f));
 check(encodeConfig(coherentDecoded)==coherentBytes&&
  coherentDecoded.fusion.mode==FusionMode::coherentRegularPolygon&&
  coherentDecoded.fusion.beams==12&&coherentDecoded.fusion.frequencyHz==539000000&&
  coherentDecoded.fusion.directPathAzimuthRad==-.75&&coherentDecoded.fusion.directPathNullDb==6&&
  coherentDecoded.detector.integrationMotionBins==1&&coherentDecoded.detector.integrationBeamTolerance==1,
  "Coherent resident fusion configuration did not round trip");
 check(wire::configHash(coherent)!=wire::configHash(c),
  "Coherent resident fusion is not bound to config identity");
 auto measuredFusion=coherent;
 for(uint32_t beam=0;beam<measuredFusion.fusion.beams;++beam)
  for(uint32_t channel=0;channel<measuredFusion.geometry.channels;++channel)
   measuredFusion.fusion.manifoldResponses.push_back(
    std::polar(1.0f,float(.11*beam-.23*channel)));
 measuredFusion.fusion.directResponse={{1,.25f},{.5f,-.75f}};
 const auto measuredFusionBytes=encodeConfig(measuredFusion);
 const auto measuredFusionDecoded=decodeConfig(bytes(measuredFusionBytes),bytes(d),bytes(f));
 check(encodeConfig(measuredFusionDecoded)==measuredFusionBytes&&
  measuredFusionDecoded.fusion.manifoldResponses==measuredFusion.fusion.manifoldResponses&&
  measuredFusionDecoded.fusion.directResponse==measuredFusion.fusion.directResponse&&
  wire::configHash(measuredFusion)!=wire::configHash(coherent),
  "Measured surveillance manifold did not round trip or bind config identity");
 auto changedAnchor=measuredFusion;changedAnchor.fusion.directResponse[0]+=
  std::complex<float>(.125f,-.25f);
 check(wire::configHash(changedAnchor)!=wire::configHash(measuredFusion),
  "Measured surveillance direct anchor did not bind config identity");
 auto tbd=coherent;tbd.detector.integrationCpis=8;
 tbd.tracker.n=9;tbd.tracker.nDelete=7;
 tbd.detector.integrationMotionBins=track_before_detect::encodeMotionBins(1,4);
 const auto tbdBytes=encodeConfig(tbd);
 const auto tbdDecoded=decodeConfig(bytes(tbdBytes),bytes(d),bytes(f));
 check(encodeConfig(tbdDecoded)==tbdBytes&&tbdDecoded.detector.integrationCpis==8&&
  tbdDecoded.detector.integrationMotionBins==track_before_detect::encodeMotionBins(1,4),
  "Track-before-detect configuration did not round trip");
 auto expandedTbd=tbd;
 expandedTbd.detector.integrationMotionBins=track_before_detect::encodeMotionBins(2,16);
 validateConfig(expandedTbd);
 const auto expandedTbdBytes=encodeConfig(expandedTbd);
 const auto expandedTbdDecoded=decodeConfig(bytes(expandedTbdBytes),bytes(d),bytes(f));
 check(encodeConfig(expandedTbdDecoded)==expandedTbdBytes&&
  expandedTbdDecoded.detector.integrationMotionBins==track_before_detect::encodeMotionBins(2,16),
  "Expanded track-before-detect motion bounds did not round trip");
 check(wire::configHash(tbd)!=wire::configHash(coherent),
  "Track-before-detect is not bound to config identity");
 auto fractional=tbd;
 fractional.detector.integrationMotionBins=track_before_detect::encodeMotionBins(1,4,true);
 const auto fractionalBytes=encodeConfig(fractional);
 check(encodeConfig(decodeConfig(bytes(fractionalBytes),bytes(d),bytes(f)))==fractionalBytes&&
   wire::configHash(fractional)!=wire::configHash(tbd),
   "Fractional delay mode did not round trip or bind identity");
 for(uint32_t unknown:{0x20000000u,0x00002000u,0x00000004u}){
  auto bad=fractional;bad.detector.integrationMotionBins|=unknown;
  reject([&]{validateConfig(bad);},"Unknown fractional motion bits admitted");
 }
 {auto bad=fractional;bad.detector.integrationCpis=2;
  reject([&]{validateConfig(bad);},"Fractional delay without TBD admitted");}
 auto bearing=tbd;bearing.bearing={true,BearingMethod::covarianceMvdr,
  BearingReferenceAnchor::fixedSite,60,3,1,3,.01,{1,0}};
 const auto bearingBytes=encodeConfig(bearing);
 const auto bearingDecoded=decodeConfig(bytes(bearingBytes),bytes(d),bytes(f));
 check(encodeConfig(bearingDecoded)==bearingBytes&&bearingDecoded.bearing.enabled&&
  bearingDecoded.bearing.method==BearingMethod::covarianceMvdr&&
  bearingDecoded.bearing.referenceAnchor==BearingReferenceAnchor::fixedSite&&
  bearingDecoded.bearing.scanBeams==60&&
  bearingDecoded.bearing.channelMapping==std::vector<uint32_t>({1,0}),
  "Adaptive bearing configuration did not round trip");
 check(wire::configHash(bearing)!=wire::configHash(tbd),
  "Bearing method/mapping is not bound to config identity");
 for(uint32_t depth:{4u,8u}){
  auto boundary=tbd;boundary.detector.integrationCpis=depth;
  boundary.fusion.beams=31;validateConfig(boundary);
  check(decodeConfig(bytes(encodeConfig(boundary)),bytes(d),bytes(f)).fusion.beams==31,
    "Default refinement boundary was silently clamped");
  boundary.fusion.beams=32;
  reject([&]{validateConfig(boundary);},"Default128-beam refinement admitted");
  boundary=bearing;boundary.detector.integrationCpis=depth;
  boundary.fusion.beams=127;boundary.bearing.scanBeams=127;validateConfig(boundary);
  check(decodeConfig(bytes(encodeConfig(boundary)),bytes(d),bytes(f)).bearing.scanBeams==127,
    "Explicit127-beam refinement was silently clamped");
  boundary.fusion.beams=128;boundary.bearing.scanBeams=128;
  reject([&]{validateConfig(boundary);},"Explicit128-beam refinement admitted");
 }
 for(uint32_t depth:{1u,2u}){
  auto ordinary=coherent;ordinary.detector.integrationCpis=depth;
  ordinary.detector.integrationMotionBins=0;ordinary.detector.integrationBeamTolerance=UINT32_MAX;
  ordinary.fusion.beams=360;validateConfig(ordinary);
  ordinary.bearing=bearing.bearing;
  reject([&]{validateConfig(ordinary);},"Bearing output without4/8-CPI candidate maps admitted");
 }
 // Temporal admission belongs to the wire boundary even when detection is off.
 // The preceding round trips cover coherent1/8-CPI and motion(2,16) acceptance.
 const char* temporalReason="Production replay temporal/TBD contract is invalid";
 for(bool enabled:{false,true}){
  auto invalid=c;invalid.detector.enabled=enabled;invalid.tracker={};
  invalid.detector.integrationCpis=1;invalid.detector.integrationMotionBins=1;
  reject([&]{validateConfig(invalid);},"Single-CPI motion accepted at wire boundary",temporalReason);
  invalid.detector.integrationCpis=4;invalid.detector.integrationMotionBins=0;
  invalid.presence=wire::mandatoryPresence(invalid);
  if(enabled)validateConfig(invalid);
  else reject([&]{validateConfig(invalid);},"Disabled noncoherent4-CPI detector accepted",temporalReason);
 }
 for(uint32_t depth:{2u,4u,8u}){
  auto detectorOnly=c;detectorOnly.tracker={};detectorOnly.detector.integrationCpis=depth;
  detectorOnly.reference.centreHz=101100000;
  detectorOnly.detector.integrationMotionBins=depth==2?1:track_before_detect::encodeMotionBins(2,4,true);
  detectorOnly.presence=wire::mandatoryPresence(detectorOnly);validateConfig(detectorOnly);
  const auto encoded=encodeConfig(detectorOnly);
  const auto decoded=decodeConfig(bytes(encoded),bytes(d),bytes(f));
  check(encodeConfig(decoded)==encoded&&!decoded.tracker.enabled&&decoded.temporalCarrierHz()==101100000,
   "Noncoherent detector-only temporal carrier/ABI round trip differs");
  if(depth>2){
   auto bad=detectorOnly;bad.reference.centreHz=0;
   reject([&]{validateConfig(bad);},"Fractional noncoherent detector omitted its carrier");
   bad=detectorOnly;bad.tracker=c.tracker;bad.presence=wire::mandatoryPresence(bad);
   reject([&]{validateConfig(bad);},"Unqualified noncoherent resident tracker admitted",temporalReason);
  }
 }
 auto measured=bearing;for(uint32_t beam=0;beam<60;++beam)for(uint32_t channel=0;channel<2;++channel)
  measured.bearing.manifoldResponses.push_back(std::polar(1.0f,float(.1*beam+.2*channel)));
 const auto measuredBytes=encodeConfig(measured);const auto measuredDecoded=decodeConfig(bytes(measuredBytes),bytes(d),bytes(f));
 check(encodeConfig(measuredDecoded)==measuredBytes&&measuredDecoded.bearing.manifoldResponses==measured.bearing.manifoldResponses&&
  wire::configHash(measured)!=wire::configHash(bearing),"Measured bearing manifold did not round trip or bind config identity");
 check(decoded.detector.integrationCpis==2,"Multi-CPI detector configuration did not round trip");
 auto adaptive=c;adaptive.tracker.initiationMode=TrackerInitiationMode::adaptiveGate;
 const auto adaptiveBytes=encodeConfig(adaptive);
 const auto adaptiveDecoded=decodeConfig(bytes(adaptiveBytes),bytes(d),bytes(f));
 check(adaptiveDecoded.tracker.initiationMode==TrackerInitiationMode::adaptiveGate&&
  encodeConfig(adaptiveDecoded)==adaptiveBytes,"Adaptive tracker initiation did not round trip");
 check(wire::configHash(adaptive)!=wire::configHash(c),
  "Adaptive tracker initiation is not bound to config identity");
 auto conservative=adaptive;conservative.tracker.minInitiationSnrDb=7;
 const auto conservativeBytes=encodeConfig(conservative);
 const auto conservativeDecoded=decodeConfig(bytes(conservativeBytes),bytes(d),bytes(f));
 check(conservativeDecoded.tracker.minInitiationSnrDb==7&&
  encodeConfig(conservativeDecoded)==conservativeBytes&&
  wire::configHash(conservative)!=wire::configHash(adaptive),
 "Tracker initiation SNR did not round trip or bind config identity");
 auto exact=tbd;exact.tracker.minInitiationSnrDb=9.1;exact.detector.currentCpiPreferenceSnr=9.1;
 const auto exactBytes=encodeConfig(exact);
 const auto exactDecoded=decodeConfig(bytes(exactBytes),bytes(d),bytes(f));
 check(exactDecoded.tracker.minInitiationSnrDb==9.1&&exactDecoded.detector.currentCpiPreferenceSnr==9.1&&
  encodeConfig(exactDecoded)==exactBytes&&wire::configHash(exact)!=wire::configHash(tbd),
  "Noninteger tracker/merge threshold lost precision or config binding");
 auto mismatch=exact;mismatch.detector.currentCpiPreferenceSnr=9;
 reject([&]{encodeConfig(mismatch);},"Mismatched tracker/merge threshold admitted");
 for(uint32_t badSchema:{7u,9u,10u,12u}){
  auto oldConfig=exactBytes;wire::Writer{{oldConfig.data(),oldConfig.size()}}.u32(0,badSchema);
  reject([&]{decodeConfig(bytes(oldConfig),bytes(d),bytes(f));},"Mismatched config schema admitted");
 }
 auto clutterAware=adaptive;clutterAware.tracker.stationaryClutter=true;
 clutterAware.tracker.stationaryPersistenceCpis=8;clutterAware.tracker.stationaryMaxDopplerHz=15;
 const auto clutterBytes=encodeConfig(clutterAware);
 const auto clutterDecoded=decodeConfig(bytes(clutterBytes),bytes(d),bytes(f));
 check(clutterDecoded.tracker.stationaryClutter&&
  clutterDecoded.tracker.stationaryPersistenceCpis==8&&
  clutterDecoded.tracker.stationaryMaxDopplerHz==15&&
  encodeConfig(clutterDecoded)==clutterBytes,
  "Persistent clutter initiation configuration did not round trip");
 check(wire::configHash(clutterAware)!=wire::configHash(adaptive),
  "Persistent clutter initiation is not bound to config identity");
 auto normalized=tbd;normalized.tracker.normalizedInnovationGate=true;
 const auto normalizedBytes=encodeConfig(normalized);
 const auto normalizedDecoded=decodeConfig(bytes(normalizedBytes),bytes(d),bytes(f));
 check(normalizedDecoded.tracker.normalizedInnovationGate&&
  encodeConfig(normalizedDecoded)==normalizedBytes,
  "Normalized tracker gate did not preserve its configuration encoding");
 const wire::Reader normalizedWire{bytes(normalizedBytes)};
 check(moduleAbi==24&&protocol==0x42475218&&normalizedWire.u32(604)==0&&
  normalizedWire.u32(608)==0&&normalizedWire.u32(612)==4,
  "Default merge policy or supported tracker policy offset changed");
 for(const auto offset:{604u,608u,612u})for(const auto flag:{1u,2u}){
  auto retired=normalizedBytes;wire::Writer{{retired.data(),retired.size()}}.u32(offset,flag);
  reject([&]{decodeConfig(bytes(retired),bytes(d),bytes(f));},
   "Invalid current-CPI threshold or retired guided tracker wire flag accepted");}
 auto impossible=tbd;impossible.tracker.m=4;impossible.tracker.n=6;
 reject([&]{encodeConfig(impossible);},"detector-only disjoint 4-of-6 accepted");
 impossible.tracker.n=25;encodeConfig(impossible);impossible.tracker.nDelete=6;
 reject([&]{encodeConfig(impossible);},"eight-CPI bank admitted an incompatible coast horizon");
 auto whitened=coherent;
 whitened.fusion.mode=FusionMode::noiseWhitenedRegularPolygon;
 const auto whitenedBytes=encodeConfig(whitened);
 const auto whitenedDecoded=decodeConfig(bytes(whitenedBytes),bytes(d),bytes(f));
 check(encodeConfig(whitenedDecoded)==whitenedBytes&&
  whitenedDecoded.fusion.mode==FusionMode::noiseWhitenedRegularPolygon,
  "Noise-whitened resident fusion configuration did not round trip");
 auto selected=whitened;selected.presence|=bit(Section::selectedComplex);
 const auto selectedBytes=encodeConfig(selected);
 check(encodeConfig(decodeConfig(bytes(selectedBytes),bytes(d),bytes(f)))==selectedBytes&&
  wire::configHash(selected)!=wire::configHash(whitened),
  "Selected complex product was not bound to the resident configuration");
 {
  std::array<uint8_t,readyEvidenceBytes> readyBuf{};
  const auto absent=referenceWhiteningProof(bytes(readyBuf));
  check(!absent.present&&!absent.valid,"Zeroed whitening section reported present");
  wire::Writer w{{readyBuf.data(),readyBuf.size()}};
  constexpr size_t at=evidence::ready::whitening;
  w.u32(at,0x57485431);w.u32(at+4,uint32_t(evidence::ready::whiteningBytes));
  w.u32(at+8,5);w.u32(at+12,1);
  const double expected[8]={0.575,1.263,0.5,1.0,2.0,1.0,1.0,1.0};
  for(size_t i=0;i<8;++i)w.f64(at+16+8*i,expected[i]);
  const auto parsed=referenceWhiteningProof(bytes(readyBuf));
  check(parsed.present&&parsed.valid&&parsed.channels==5,"Valid whitening proof failed to decode");
  for(size_t i=0;i<8;++i)check(parsed.scales[i]==expected[i],"Whitening scale mismatch");
  auto badScale=readyBuf;wire::Writer{{badScale.data(),badScale.size()}}.f64(at+16,2.5);
  reject([&]{(void)referenceWhiteningProof(bytes(badScale));},"Out-of-range whitening scale accepted");
  auto badUnused=readyBuf;wire::Writer{{badUnused.data(),badUnused.size()}}.f64(at+16+8*5,0.75);
  reject([&]{(void)referenceWhiteningProof(bytes(badUnused));},"Non-unit unused whitening channel accepted");
  auto badInactive=readyBuf;wire::Writer{{badInactive.data(),badInactive.size()}}.u32(at+12,0);
  reject([&]{(void)referenceWhiteningProof(bytes(badInactive));},"Non-unit inactive whitening scale accepted");
 }
 const auto selectedLayout=makeLayout(selected,4096);
 check(selectedLayout.at(Section::selectedComplex).capacityBytes==21*16&&
  selectedLayout.at(Section::selectedComplex).elementBytes==16,
  "Selected complex product has wrong wire shape");
 auto mutate=[&](const std::function<void(Config&)>&change){auto v=c;change(v);reject([&]{validateConfig(v);},"Invalid config admitted");};
 mutate([](auto&v){v.tracker.reservedPolicy[0]=1;});
 mutate([](auto&v){v.tracker.reservedLimit=1;});
 mutate([](auto&v){v.presence|=bit(Section::selectedComplex);});
 mutate([](auto&v){v.surveillanceChannels={1,0};});mutate([](auto&v){v.delayAxis[1]=1;});
 mutate([](auto&v){v.dopplerAxis[1]=v.dopplerAxis[0];});mutate([](auto&v){v.reference.channels={1,0};});
 mutate([](auto&v){v.dopplerAxis.back()+=.5;}); // Still increasing, but not the true-CPI axis.
 mutate([](auto&v){--v.correlation;});mutate([](auto&v){v.geometry.range=10;});
 mutate([](auto&v){v.geometry.doppler=6;v.dopplerAxis.pop_back();});
 mutate([](auto&v){v.reference.analysisInterval=0;});mutate([](auto&v){v.reference.covarianceSmoothing=1;});
 mutate([](auto&v){v.spectrumBins=63;});mutate([](auto&v){v.tracker.cpi=.5;});
 mutate([](auto&v){v.tracker.capacity=0;});mutate([](auto&v){v.tracker.n=256;});
 mutate([](auto&v){v.tracker.initiationMode=TrackerInitiationMode(2);});
 mutate([](auto&v){v.tracker.stationaryClutter=true;v.tracker.stationaryPersistenceCpis=0;v.tracker.stationaryMaxDopplerHz=15;});
 mutate([](auto&v){v.tracker.stationaryClutter=true;v.tracker.stationaryPersistenceCpis=1;v.tracker.stationaryMaxDopplerHz=15;});
 mutate([](auto&v){v.detector.enabled=false;});mutate([](auto&v){v.sampleRate=128000.5;});
 mutate([](auto&v){v.detector.integrationCpis=3;});
 mutate([](auto&v){v.detector.integrationCpis=6;});
 mutate([](auto&v){v.detector.integrationCpis=8;});
 mutate([](auto&v){v.detector.integrationMotionBins=2;});
 mutate([](auto&v){v.detector.integrationCpis=1;v.detector.integrationMotionBins=1;});
 mutate([](auto&v){v.detector.integrationBeamTolerance=0;});
 mutate([](auto&v){v.presence&=~bit(Section::canonical);});mutate([](auto&v){v.presence|=uint64_t(1)<<63;});
 mutate([](auto&v){v.device=std::string(96,'x');});mutate([](auto&v){v.geometry.kind=blah2::GpuWorkKind::retiredFir;});
 mutate([](auto&v){v.fusion.mode=FusionMode::coherentRegularPolygon;});
 mutate([&](auto&v){v=coherent;v.fusion.manifoldResponses={{1,0}};});
 mutate([&](auto&v){v=coherent;v.fusion.manifoldResponses.assign(24,{1,0});});
 mutate([&](auto&v){v=measuredFusion;v.fusion.directResponse.pop_back();});
 mutate([&](auto&v){v=measuredFusion;v.fusion.directResponse[0]={0,0};});
 mutate([&](auto&v){v=coherent;v.fusion.manifoldResponses.assign(24,{1,0});
  v.fusion.manifoldResponses[0]={0,0};});
 mutate([&](auto&v){v=coherent;v.fusion.manifoldResponses.assign(24,{1,0});
  v.fusion.manifoldResponses[0]={std::numeric_limits<float>::infinity(),0};});
 mutate([](auto&v){v.fusion.manifoldResponses={{1,0}};});
 mutate([&](auto&v){v=bearing;v.bearing.channelMapping={0,0};});
 mutate([&](auto&v){v=bearing;v.bearing.scanBeams=59;});
 mutate([&](auto&v){v=bearing;v.bearing.manifoldResponses={{1,0}};});
 for(size_t at:{size_t(20),size_t(132),size_t(360),size_t(464),size_t(176)}){
  auto b=canonical;b[at]=1;reject([&]{decodeConfig(bytes(b),bytes(d),bytes(f));},"Noncanonical reserved config accepted");
 }
 auto b=canonical;wire::Writer{{b.data(),b.size()}}.u32(232,2);reject([&]{decodeConfig(bytes(b),bytes(d),bytes(f));},"Nonbinary feature accepted");
 b=canonical;wire::Writer{{b.data(),b.size()}}.u32(620,9);reject([&]{decodeConfig(bytes(b),bytes(d),bytes(f));},"Oversize direct-anchor count accepted");
 b=canonical;std::fill(b.begin()+368,b.begin()+464,'x');reject([&]{decodeConfig(bytes(b),bytes(d),bytes(f));},"Unterminated selector accepted");
 reject([&]{decodeConfig(bytes(canonical),{d.data(),8},bytes(f));},"Short delay axis accepted");
 auto changed=c;changed.sampleRate=256000;changed.tracker.cpi=63.0/256000;
 for(auto&axis:changed.dopplerAxis)axis*=2;
 check(wire::configHash(changed)!=wire::configHash(c),"Valid rate/axis change not bound to config hash");
}
void mappingCases(){
 auto c=config();const auto l=makeLayout(c,4096);check(l.count==29&&l.bytes%4096==0&&l.bytes<=sharedLimit,"Layout shape invalid");
 check(trackerHistoryCapacity(c.tracker)==100&&trackerRecordWords(c.tracker)==820&&
  l.at(Section::tracker0).capacityBytes==128+uint64_t(c.tracker.capacity)*3280,
  "Short confirmation window did not use compact tracker history");
 auto longHistory=c;longHistory.tracker.n=255;longHistory.tracker.m=2;
 const auto longLayout=makeLayout(longHistory,4096);
 check(trackerHistoryCapacity(longHistory.tracker)==255&&trackerRecordWords(longHistory.tracker)==2060&&
  longLayout.at(Section::tracker0).capacityBytes==128+uint64_t(c.tracker.capacity)*8240,
  "Maximum confirmation window did not retain the full tracker history");
 check(l.at(Section::readyEvidence).capacityBytes==4096&&l.at(Section::preparedEvidence).capacityBytes==86800&&l.at(Section::controlEvidence).capacityBytes==512,"Evidence maximum capacity missing");
 uint64_t end=1280;for(uint32_t i=0;i<l.count;++i){auto d=l.sections[i];check(!d.capacityBytes||d.offset%64==0,"Misaligned section");check(!d.capacityBytes||d.offset>=end,"Overlapping section");if(d.capacityBytes)end=d.offset+d.capacityBytes;}
 std::vector<uint8_t>data(size_t(l.bytes));Mapping map{data.data(),data.size(),l};const Nonce nonce{7,8};initializeMapping(map,c,nonce);validateMapping(map,c,nonce);
 auto corrupt=[&](size_t offset){const auto old=data[offset];data[offset]^=1;reject([&]{validateMapping(map,c,nonce);},"Tampered mapping accepted");data[offset]=old;};
 for(size_t offset:{size_t(8),size_t(24),size_t(32),size_t(48),size_t(80),size_t(256),size_t(268),size_t(272),size_t(280)})corrupt(offset);
 corrupt(size_t(l.at(Section::config).offset)+124);corrupt(size_t(l.at(Section::delayAxis).offset));corrupt(size_t(l.at(Section::dopplerAxis).offset));
 reject([&]{validateMapping(map,c,{7,9});},"Cross-session mapping accepted");
 reject([&]{auto shortMap=map;--shortMap.size;validateMapping(shortMap,c,nonce);},"Truncated mapping accepted");
 auto noTail=c;noTail.geometry.clutterSamples=63;noTail.spectrumBins=63;noTail.sampleRate=126000;noTail.tracker.cpi=63.0/126000;
 noTail.dopplerAxis={-6000,-4000,-2000,0,2000,4000,6000};
 const auto zero=makeLayout(noTail,4096).at(Section::tail);check(zero.capacityBytes==0&&zero.offset==0,"Empty tail not canonical");
 auto large=[&](uint32_t channels,uint32_t doppler){auto v=c;v.geometry.range=3072;
  v.geometry.doppler=doppler;v.geometry.clutterSamples=2048*doppler;v.geometry.clutterBins=1025;v.correlation=2048;
  v.geometry.delays=1024;v.geometry.delayMin=0;v.geometry.channels=channels;v.inputChannels=channels;
  v.surveillanceChannels.resize(channels);for(uint32_t i=0;i<channels;++i)v.surveillanceChannels[i]=i;
  v.reference.channels=v.surveillanceChannels;v.delayAxis.resize(1024);v.dopplerAxis.resize(doppler);
  for(int i=0;i<1024;++i)v.delayAxis[i]=i;
  for(uint32_t i=0;i<doppler;++i)v.dopplerAxis[i]=(int64_t(i)-int64_t(doppler/2))*2.0;
  v.sampleRate=4096*doppler;v.spectrumBins=1+(v.geometry.clutterSamples-1)/1000;v.tracker.cpi=.5;
  return v;};
 // Wide signed minDelay [-65535, 65535] must be admitted cleanly; outside must still reject.
 {
  for(int32_t ok:{-65535,-1000,1000,65535}){auto wideDelay=c;wideDelay.detector.minDelay=ok;validateConfig(wideDelay);}
  for(int32_t bad:{-65536,65536}){auto wideDelay=c;wideDelay.detector.minDelay=bad;reject([&]{validateConfig(wideDelay);},"minDelay outside [-65535,65535] accepted");}
 }
 auto huge=large(8,8201);validateConfig(huge);
 reject([&]{makeLayout(huge,4096);},"Oversize shared mapping admitted");
 auto replayMiddle=large(4,9125);validateConfig(replayMiddle);
 reject([&]{makeLayout(replayMiddle,4096);},"Ordinary mapping above 4 GiB admitted");
 blah2::resident_replay::test::enable(replayMiddle);
 for(unsigned i=16;i<=24;++i)replayMiddle.presence|=uint64_t(1)<<i;
 validateConfig(replayMiddle);
 const auto middle=makeLayout(replayMiddle,4096);
 check(middle.bytes>sharedLimit&&middle.bytes<=replaySharedLimit,
  "Explicit replay mapping did not occupy the admitted 4 GiB--8 GiB interval");
 auto replayOver=large(4,9337);blah2::resident_replay::test::enable(replayOver);
 for(unsigned i=16;i<=24;++i)replayOver.presence|=uint64_t(1)<<i;
 check(blah2::resident_replay::requiredBytes(replayOver)<=blah2::resident_replay::byteLimit,
  "Replay-over-limit fixture exceeded the independent snapshot byte limit");
 validateConfig(replayOver);
 reject([&]{makeLayout(replayOver,4096);},"Replay mapping above 8 GiB admitted");
 reject([&]{wire::add(UINT64_MAX,1);},"Addition wrapped");reject([&]{wire::mul(UINT64_MAX,2);},"Multiply wrapped");reject([&]{makeLayout(c,0);},"Zero page size accepted");
}
void topologyCases(){
 auto c=config();c.geometry.channels=1;c.reference.mode=ReferenceMode::capturedDedicated;
 c.reference.channels={0};c.surveillanceChannels={1};validateConfig(c);
 const auto l=makeLayout(c,4096);
 check(l.at(Section::canonical).capacityBytes==64*2*16&&
  l.at(Section::filtered).capacityBytes==64*16&&l.at(Section::maps).capacityBytes==21*8,
  "Dedicated layout confused canonical input with surveillance output");
 std::vector<uint8_t> data(l.bytes);Mapping mapping{data.data(),data.size(),l};
 initializeMapping(mapping,c,{7,8});validateMapping(mapping,c,{7,8});
 const auto decoded=decodeConfig(mapping.read(Section::config),mapping.read(Section::delayAxis),mapping.read(Section::dopplerAxis));
 check(decoded.inputChannels==2&&decoded.geometry.channels==1&&
  decoded.reference.mode==ReferenceMode::capturedDedicated&&decoded.reference.channels==c.reference.channels&&
  decoded.surveillanceChannels==c.surveillanceChannels,"Dedicated topology did not round trip");
 auto reversed=c;reversed.reference.channels={1};reversed.surveillanceChannels={0};validateConfig(reversed);
 check(wire::configHash(c)!=wire::configHash(reversed),"Physical channel selection missing from identity");
 auto sparse=c;sparse.inputChannels=4;sparse.reference.channels={2};sparse.geometry.channels=2;sparse.surveillanceChannels={3,0};validateConfig(sparse);
 check(wire::configHash(c)!=wire::configHash(sparse),"Canonical input count missing from identity");
 auto bad=[&](auto mutate){auto value=c;mutate(value);reject([&]{validateConfig(value);},"Malformed dedicated topology accepted");};
 bad([](auto&v){v.inputChannels=0;});bad([](auto&v){v.inputChannels=9;});
 bad([](auto&v){v.surveillanceChannels={0};});bad([](auto&v){v.surveillanceChannels={2};});
 bad([](auto&v){v.geometry.channels=2;v.surveillanceChannels={1,1};});
 bad([](auto&v){v.reference.channels={2};});bad([](auto&v){v.reference.channels={0,0};});
 bad([](auto&v){v.reference.channels={};});bad([](auto&v){v.reference.mode=ReferenceMode(3);});
 bad([](auto&v){v.reference.mode=ReferenceMode::capturedArray;});
 bad([](auto&v){blah2::resident_replay::test::enable(v);});
 for(const auto& field:std::array<std::pair<size_t,uint32_t>,5>{{{0,6},{32,0},{112,3},{168,2},{200,2}}}){
  auto raw=encodeConfig(c);wire::Writer{{raw.data(),raw.size()}}.u32(field.first,field.second);
  reject([&]{decodeConfig(bytes(raw),mapping.read(Section::delayAxis),mapping.read(Section::dopplerAxis));},"Malformed topology wire accepted");
 }
 // Exercise the same copy boundary as Coordinator::begin with distinct input
 // samples. Reference selection must never reorder the canonical capture.
 std::vector<std::vector<std::complex<double>>> capture(2,std::vector<std::complex<double>>(64));
 std::fill(capture[0].begin(),capture[0].end(),std::complex<double>{2,3});
 std::fill(capture[1].begin(),capture[1].end(),std::complex<double>{7,11});
 std::vector<std::complex<double>> output(128);
 const auto samples=[](const auto& values)->const auto&{return values;};
 copyCanonicalInput(c,{output.data(),output.size()},capture,samples);
 check(output[0]==capture[0][0]&&output[64]==capture[1][0],"Coordinator input copy silently remapped capture");
 copyCanonicalInput(reversed,{output.data(),output.size()},capture,samples);
 check(output[0]==capture[0][0]&&output[64]==capture[1][0],"Coordinator input copy followed surveillance order");
 std::vector<std::deque<std::complex<double>>> dequeCapture(2);
 dequeCapture[0].assign(64,{5,13});dequeCapture[1].assign(64,{17,19});
 std::fill(output.begin(),output.end(),std::complex<double>{0,0});
 copyCanonicalInput(c,{output.data(),output.size()},dequeCapture,[](const auto& d){return IqSampleView(d);});
 check(output[0]==dequeCapture[0][0]&&output[64]==dequeCapture[1][0],"Deque-backed IqSampleView copy dropped samples");
 const auto before=output;capture[1].pop_back();
 reject([&]{copyCanonicalInput(c,{output.data(),output.size()},capture,samples);},"Coordinator accepted malformed channel length");
 check(output==before,"Malformed input partially overwrote canonical frame");
 capture.pop_back();
 reject([&]{copyCanonicalInput(c,{output.data(),output.size()},capture,samples);},"Coordinator accepted missing reference input");
 // Borrowed canonical storage uses the same all-channel validation and order,
 // including a non-zero slice offset used by direct and channelized routes.
 auto borrowedStorage=std::make_shared<const std::vector<std::vector<std::complex<double>>>>(
  std::vector<std::vector<std::complex<double>>>(2,
   std::vector<std::complex<double>>(66)));
 auto mutableBorrowed=std::make_shared<std::vector<std::vector<std::complex<double>>>>(*borrowedStorage);
 std::fill((*mutableBorrowed)[0].begin(),(*mutableBorrowed)[0].end(),std::complex<double>{13,17});
 std::fill((*mutableBorrowed)[1].begin(),(*mutableBorrowed)[1].end(),std::complex<double>{19,23});
 borrowedStorage=mutableBorrowed;
 blah2::iq::CoherentSamples coherent;
 blah2::iq::BorrowedSamples::DoubleChannels borrowedViews;
 for(const auto& channel:*borrowedStorage)
  borrowedViews.emplace_back(channel.data(),channel.size());
 coherent.borrowed=blah2::iq::BorrowedSamples{borrowedStorage,std::move(borrowedViews)};
 copyCanonicalSignalInput(c,{output.data(),output.size()},coherent,2);
 check(output[0]==(*borrowedStorage)[0][2]&&output[64]==(*borrowedStorage)[1][2],
  "Borrowed resident input reordered or ignored its slice offset");
 const auto borrowedBefore=output;
 auto shortStorage=std::make_shared<const std::vector<std::vector<std::complex<double>>>>(
  std::vector<std::vector<std::complex<double>>>{
   std::vector<std::complex<double>>(66),std::vector<std::complex<double>>(65)});
 blah2::iq::BorrowedSamples::DoubleChannels shortViews;
 for(const auto& channel:*shortStorage)shortViews.emplace_back(channel.data(),channel.size());
 coherent.borrowed=blah2::iq::BorrowedSamples{shortStorage,std::move(shortViews)};
 reject([&]{copyCanonicalSignalInput(c,{output.data(),output.size()},coherent,2);},
  "Borrowed coordinator accepted malformed later channel");
 check(output==borrowedBefore,"Malformed borrowed input partially overwrote canonical frame");
}
void selectedOutputCases(){
 auto c=config();c.tracker={};c.detector={};
 c.fusion={FusionMode::noiseWhitenedRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,6};
 c.presence=wire::mandatoryPresence(c)|bit(Section::selectedComplex);
 const auto layout=makeLayout(c,4096);std::vector<uint8_t> storage(layout.bytes);
 Mapping map{storage.data(),storage.size(),layout};initializeMapping(map,c,{7,8});
 Packet p;p.epoch=c.epoch;p.mappedBytes=layout.bytes;p.presence=c.presence;
 p.frame={3,5,1000};p.phase=Phase::referenceReady;
 check(!views(map,c,p).selectedComplex.data,"Reference phase exposed selected fusion phasors");
 const auto selected=map.bytes(Section::selectedComplex);wire::Writer values{selected};
 const auto fused=map.bytes(Section::fused);wire::Writer amplitudes{fused};
 for(uint32_t cell=0;cell<21;++cell){
  values.f64(cell*16,-double(cell));values.f64(cell*16+8,double(cell+1));
  amplitudes.f64(cell*16,std::hypot(double(cell),double(cell+1)));amplitudes.f64(cell*16+8,cell%12);
 }
 wire::Writer metrics{map.bytes(Section::metrics)};
 metrics.u32(0,1);metrics.u32(4,128);metrics.u64(8,p.frame.logicalId);metrics.u64(16,p.frame.consumedSequence);
 metrics.u32(80,c.stages());metrics.u32(84,c.stages());metrics.u32(104,1);
 p.phase=Phase::prepared;
 const auto prepared=views(map,c,p);
 check(prepared.selectedComplex.size==21&&prepared.fused.size==21&&
  prepared.selectedComplex.data==reinterpret_cast<const std::complex<double>*>(selected.data),
  "Selected phasor product did not expose its exact immutable prepared view");
 for(uint32_t cell=0;cell<21;++cell)
  check(prepared.selectedComplex.data[cell]==std::complex<double>(-double(cell),double(cell+1))&&
    prepared.fused.data[cell].imag()==cell%12,"Selected phasor or beam identity lost on the wire");
 auto stale=p;++stale.frame.logicalId;
 reject([&]{views(map,c,stale);},"Stale selected phasor product admitted");
 p.phase=Phase::idle;reject([&]{views(map,c,p);},"Idle phase exposed prior selected phasors");
}
void fullSubmissionCoverage(){
 const auto c=config();const auto layout=makeLayout(c,4096);std::vector<uint8_t> storage(layout.bytes);
 Mapping map{storage.data(),storage.size(),layout};Packet packet;
 packet.phase=Phase::prepared;packet.frame={1,2,3000};packet.session={7,8};packet.epoch=c.epoch;
 CpuEvidenceDouble fixture{c,map};fixture.prepared(packet);wire::Writer w{map.bytes(Section::preparedEvidence)};
 constexpr size_t h=evidence::prepared::hostSummary;constexpr uint32_t submissions=210;
 w.u64(h+32,submissions);w.u64(h+40,10000-submissions);w.u32(h+48,submissions);w.u32(h+56,submissions);
 for(uint32_t i=0;i<submissions;++i){
  const size_t record=evidence::prepared::hostIntervals+i*24;
  w.u32(record,0xffff0016u);w.u64(record+8,i);w.u64(record+16,i+1);
  w.u32(evidence::prepared::submitThreads+i*64,i);
 }
 HostTimingSnapshot summary;summary.assign(map.read(Section::preparedEvidence));
 check(submissions>128,"Mature frame ledger did not cross former bound");
 w.u32(evidence::prepared::submitThreads+200*64,submissions);
 reject([&]{summary.assign(map.read(Section::preparedEvidence));},"Corrupt late submission was ignored");
}
void fixedPublicationCases(){
 auto c=config();
 c.geometry.channels=1;c.surveillanceChannels={1};c.reference.mode=ReferenceMode::capturedDedicated;
 c.reference.channels={0};c.detector.integrationCpis=8;c.tracker.n=9;c.tracker.nDelete=7;
 auto& f=c.coherent;f.enabled=true;f.sourceEpoch=UINT64_C(0x100000009);
 f.sourcePlan=UINT64_C(0x100000001);f.sourceLane=3;f.sourceSamplesPerCpi=128;
 f.captureSampleRateHz=256000;f.delaySampleRateHz=128000;f.nominalPfa=c.detector.pfa;
 f.ordinaryPfaFraction=1;f.upstreamSpatialTrials=1;f.familyPfaFraction=.5;
 f.detectionCapacity=12;f.familyCapacity=12288;f.selectedCandidateLimit=4096;
 f.ridge={true,12,3,.25};f.minimumPilotCoherence=.25;f.maximumNis=11;f.cpiHopSeconds=.00025;
 c.presence=wire::mandatoryPresence(c);
 auto array=c;array.geometry.channels=2;array.reference.mode=ReferenceMode::capturedArray;
 array.reference.channels=array.surveillanceChannels={0,1};
 array.fusion={FusionMode::coherentRegularPolygon,12,539000000,.2,0,-1.2566370614359172,-.75,0};
 array.coherent.beamCount=12;array.coherent.positionsM={{{1.25,0,.01}},{{1.38,.17,.01000000000001}}};
 const auto setup=encodeConfig(array);const auto layout=makeLayout(c,4096);std::vector<uint8_t> storage(layout.bytes);
 Mapping map{storage.data(),storage.size(),layout};initializeMapping(map,c,{8,9});
 const auto decodedArray=decodeConfig(bytes(setup),map.read(Section::delayAxis),map.read(Section::dopplerAxis));
 check(decodedArray.coherent.positionsM==array.coherent.positionsM,"Fixed aperture positions lost original FP64 ratios");
 array.coherent.positionsM[1][2]=std::nextafter(array.coherent.positionsM[1][2],1.);
 check(wire::configHash(array)!=wire::configHash(decodedArray),"Adjacent FP64 array coordinate not bound to config");

 auto roundTrip=decodeConfig(map.read(Section::config),map.read(Section::delayAxis),map.read(Section::dopplerAxis));
 check(wire::configHash(c)==wire::configHash(roundTrip)&&roundTrip.coherent.ridge.enabled&&
  roundTrip.coherent.maximumNis==11&&roundTrip.coherent.sourceEpoch==f.sourceEpoch,
  "Fixed policy not bound to resident config");
 check(!(c.presence&(bit(Section::maps)|bit(Section::fused)|bit(Section::display)|bit(Section::flags)))&&
  layout.at(Section::canonicalMeasurements).capacityBytes==canonical_gpu_detections::bytes(c.tracker.capacity),
  "Fixed publication allocated an intermediate map or omitted measurement records");
 Packet p;p.phase=Phase::prepared;p.session={8,9};p.requestId=1;p.epoch=c.epoch;p.mappedBytes=layout.bytes;
 p.presence=c.presence;p.frame={17,UINT64_C(0x100000010),33,{f.sourceEpoch,f.sourcePlan,UINT64_C(0x100000000),
  UINT64_C(0x100000080),f.sourceLane}};p.tracker={c.epoch,1,p.frame.logicalId,p.frame.consumedSequence};
 check(decode(bytes(encode(p))).frame.source==p.frame.source,"Packet lost raw capture interval");
 auto zero=c;zero.coherent.sourceEpoch=0;validateConfig(zero);auto zeroFrame=p.frame;zeroFrame.source.epoch=0;validateSource(zero,zeroFrame);
 reject([&]{validateSource(c,zeroFrame);},"Zero source epoch substituted into a different acquisition");
 auto wrong=p.frame;wrong.source.firstSample++;reject([&]{validateSource(c,wrong);},"Wrong CPI span accepted");
 auto wrongPlan=c;wrongPlan.coherent.nominalPfa*=.5;reject([&]{validateConfig(wrongPlan);},"Miscalibrated fixed PFA accepted");
 auto small=c;small.coherent.familyCapacity--;
 reject([&]{validateConfig(small);},"Undersized fixed-family allocation accepted");
 small=c;small.coherent.minimumPilotCoherence=0;reject([&]{validateConfig(small);},"Zero pilot floor accepted");
 small=c;small.coherent.upstreamSpatialTrials=2;small.coherent.nominalPfa*=2;
 reject([&]{validateConfig(small);},"Spatial trial divisor exceeding array accepted");
 auto ordinary=config();reject([&]{validateSource(ordinary,p.frame);},"Ordinary worker accepted stamped source");
 const auto words=trackerRecordWords(c.tracker);
 wire::Writer bank{map.bytes(Section::tracker0)};bank.u32(0,5);bank.u32(4,words*4);
 bank.u32(8,c.tracker.capacity);bank.u32(12,trackerHistoryCapacity(c.tracker));bank.u32(108,1);
 bank.u64(40,c.epoch);bank.u64(48,p.frame.logicalId);bank.u64(56,p.frame.consumedSequence);
 wire::Writer metrics{map.bytes(Section::metrics)};metrics.u32(0,1);metrics.u32(4,128);
 metrics.u64(8,p.frame.logicalId);metrics.u64(16,p.frame.consumedSequence);
 metrics.u64(64,trackerHeaderWords);metrics.u32(80,c.stages());metrics.u32(84,c.stages());metrics.u32(104,2);
 // One accepted coherent hit and zero ordinary detections or tracks proves
 // the final candidate count is independent of the ordinary CFAR status.
 metrics.u32(88,1);
 const auto coverage=128+sizeof(canonical_gpu_detections::Accounting);
 metrics.u32(coverage,1);metrics.u32(coverage+4,1);metrics.u32(coverage+8,6);
 metrics.u32(coverage+12,uint32_t(canonical_gpu_detections::ExclusionReason::warmup));metrics.u32(coverage+16,1);
 for(const uint32_t i:{0u,1u,2u,3u,4u,5u,10u})metrics.u32(128+4*i,1);
 for(const auto sec:{Section::canonicalDetections,Section::canonicalMeasurements}){
  wire::Writer h{map.bytes(sec)};h.u32(0,1);h.u32(8,1);h.u32(12,f.detectionCapacity);
  h.u64(16,f.sourceEpoch);h.u64(24,p.frame.consumedSequence);h.u64(32,p.frame.logicalId);
  h.u64(40,p.frame.consumedSequence);h.u32(48,2);h.u64(64,p.frame.consumedSequence);h.u64(72,p.frame.consumedSequence-1);
 }
 for(auto section:{Section::spectrum,Section::spectrumDb,Section::frequencies,Section::fullReference,
  Section::referenceCheckpoint,Section::readyEvidence}){
  reject([&]{layout.at(section);},"Intermediate strict output allocated");
  auto leak=c;leak.presence|=bit(section);reject([&]{validateConfig(leak);},"Intermediate strict output admitted");
 }
 CpuEvidenceDouble proof{c,map};proof.device();proof.prepared(p);
 auto prepared=map.bytes(Section::preparedEvidence);wire::Writer finalProof{prepared};
 finalProof.u64(96,evidence::prepared::fixedBlocks);
 std::memset(prepared.data+1088,0,evidence::prepared::trackerPreparedStatus-1088);
 std::memset(prepared.data+evidence::prepared::times,0,evidence::prepared::hostSummary-evidence::prepared::times);
 finalProof.u64(evidence::prepared::fixedIqBytes,uint64_t(c.inputChannels)*c.geometry.clutterSamples*16);
 finalProof.u64(evidence::prepared::trackerPreparedStatus+32,p.tracker.transaction);
 const auto verify=[&]{validateEvidence(c,p,{},map.read(Section::preparedEvidence),map.read(Section::device));};
 verify();finalProof.u64(96,4095);reject(verify,"Legacy stage-readback proof admitted");finalProof.u64(96,evidence::prepared::fixedBlocks);
 finalProof.u32(evidence::prepared::postprocessStatus,1);reject(verify,"Intermediate fixed status leaked through final evidence");
 finalProof.u32(evidence::prepared::postprocessStatus,0);
 finalProof.u32(evidence::prepared::trackerPreparedStatus+19*4,77);reject(verify,"Tracker accepted more final detections than capacity");
 finalProof.u32(evidence::prepared::trackerPreparedStatus+19*4,0);verify();
 auto early=p;early.phase=Phase::referenceReady;reject([&]{views(map,c,early);},"Fixed publication released early outputs");
 auto fixed=views(map,c,p);
 check(fixed.detectionCount==1&&!fixed.cfarCount&&!fixed.maps.data&&fixed.canonicalDetections.size==64&&
  fixed.canonicalMeasurements.size==32&&fixed.fixedAccounting[10]==1&&!fixed.presentationMap.data&&
  !fixed.presentationMap.size,"Incorrect fixed publication view");
 metrics.u32(128+4*7,1);
 reject([&]{views(map,c,p);},"Double-counted family disposition accepted");metrics.u32(128+4*7,0);
 wire::Writer{map.bytes(Section::canonicalMeasurements)}.u64(72,p.frame.consumedSequence-2);
 reject([&]{views(map,c,p);},"Track measurement header admitted unrelated aperture");
 // Power-only full-GPU canonical mode (noncoherent multi-channel, 8-CPI TBD,
 // resident tracker + Doppler ridge, zero coherent family budget).
 auto pc=c;pc.geometry.channels=5;pc.inputChannels=5;
 pc.surveillanceChannels={0,1,2,3,4};
 pc.reference.mode=ReferenceMode::capturedArray;pc.reference.channels={0,1,2,3,4};
 pc.fusion={};pc.fusion.mode=FusionMode::noncoherent;
 pc.coherent.beamCount=0;pc.coherent.positionsM.clear();
 pc.coherent.selectedCandidateLimit=0;pc.coherent.familyCapacity=0;
 pc.coherent.familyPfaFraction=0.0;pc.coherent.refineDopplerPhase=false;
 pc.coherent.upstreamSpatialTrials=1.0;pc.coherent.nominalPfa=pc.detector.pfa;
 pc.coherent.ridge={true,12,3.0,0.25};
 pc.presence=wire::mandatoryPresence(pc);
 validateConfig(pc);
 const auto pl=makeLayout(pc,4096);
 check(pl.at(Section::canonicalDetections).capacityBytes>0&&
  pl.at(Section::canonicalMeasurements).capacityBytes>0,
  "Power-only canonical layout missing final product sections");
 auto badPc=pc;badPc.coherent.familyCapacity=1;
 reject([&]{validateConfig(badPc);},"Power-only canonical admitted non-zero family capacity");
 badPc=pc;badPc.coherent.familyPfaFraction=0.5;
 reject([&]{validateConfig(badPc);},"Power-only canonical admitted non-zero family PFA fraction");
 // Bounded live presentation map wire contract.
 const auto gSmall=presentationGeometry(7,3),gKraken=presentationGeometry(601,511),gAtsc=presentationGeometry(601,1261);
 check(gSmall.stride==1&&gSmall.outRows==7&&gSmall.outCols==3&&gSmall.totalWords==29&&
  gKraken.stride==2&&gKraken.outRows==301&&gKraken.outCols==256&&gKraken.outRows*gKraken.outCols==77056&&
  gAtsc.stride==3&&gAtsc.outRows==201&&gAtsc.outCols==421&&gAtsc.outRows*gAtsc.outCols==84621,
  "Presentation map stride geometry differs from Map::to_json_presentation_km");
 auto live=c;live.coherent.publishPresentationMap=true;live.presence=wire::mandatoryPresence(live);
 check((live.presence&bit(Section::presentationMap))!=0&&!(c.presence&bit(Section::presentationMap)),
  "Presentation map presence flag did not follow publishPresentationMap");
 const auto liveEncoded=encodeConfig(live);
 check((wire::Reader{bytes(liveEncoded)}.u32(configBytes-600+4)&4u)==4u,
  "Presentation map flag not encoded in bit 2 of atscFlags");
 const auto liveDecoded=decodeConfig(bytes(liveEncoded),map.read(Section::delayAxis),map.read(Section::dopplerAxis));
 check(liveDecoded.coherent.publishPresentationMap&&encodeConfig(liveDecoded)==liveEncoded&&
  wire::configHash(live)!=wire::configHash(c),"Presentation map config did not round trip or bind identity");
 auto badFlag=liveEncoded;wire::Writer{{badFlag.data(),badFlag.size()}}.u32(configBytes-600+4,8u);
 reject([&]{decodeConfig(bytes(badFlag),map.read(Section::delayAxis),map.read(Section::dopplerAxis));},
  "Unused upper bit of atscFlags accepted");
 badFlag=liveEncoded;wire::Writer{{badFlag.data(),badFlag.size()}}.u32(configBytes-600+4,64u);
 reject([&]{decodeConfig(bytes(badFlag),map.read(Section::delayAxis),map.read(Section::dopplerAxis));},
  "Unused bit 6 of atscFlags accepted");
 auto ordPres=config();ordPres.coherent.publishPresentationMap=true;
 reject([&]{validateConfig(ordPres);},"Ordinary config admitted publishPresentationMap");
 // Shared-source non-canonical wire contract (deviceSource=true, enabled=false):
 // omits Section::canonical while retaining maps/fused/detections/readyEvidence.
 {
  auto ss=config();ss.geometry.channels=1;ss.surveillanceChannels={1};
  ss.reference.mode=ReferenceMode::capturedDedicated;ss.reference.channels={0};
  ss.tracker={};ss.detector.integrationCpis=8;
  ss.coherent.enabled=false;ss.coherent.deviceSource=true;
  ss.coherent.sourceEpoch=UINT64_MAX;ss.coherent.sourcePlan=0x123456789ULL;
  ss.coherent.sourceSamplesPerCpi=128;ss.coherent.captureSampleRateHz=256000;
  ss.coherent.delaySampleRateHz=uint32_t(ss.sampleRate);ss.coherent.sourceLane=2;
  ss.presence=wire::mandatoryPresence(ss);
  check(!(ss.presence&bit(Section::canonical))&&(ss.presence&bit(Section::maps))&&
   (ss.presence&bit(Section::detections))&&(ss.presence&bit(Section::readyEvidence)),
   "Shared-source non-canonical mandatory presence differs");
  const auto ssEnc=encodeConfig(ss);
  check(wire::Reader{bytes(ssEnc)}.u32(configBytes-600)==2u,
   "Shared-source non-canonical fixedKind marker differs");
  const auto ssLayout=makeLayout(ss,4096);
  std::vector<uint8_t> ssStore(ssLayout.bytes);Mapping ssMap{ssStore.data(),ssStore.size(),ssLayout};
  initializeMapping(ssMap,ss,{11,12});
  const auto ssDec=decodeConfig(bytes(ssEnc),ssMap.read(Section::delayAxis),ssMap.read(Section::dopplerAxis));
  check(!ssDec.coherent.enabled&&ssDec.coherent.deviceSource&&
   ssDec.coherent.sourcePlan==ss.coherent.sourcePlan&&ssDec.coherent.sourceLane==2&&
   ssDec.coherent.sourceSamplesPerCpi==128&&ssDec.coherent.captureSampleRateHz==256000&&
   encodeConfig(ssDec)==ssEnc,"Shared-source non-canonical config did not round trip");
  auto badCanon=ss;badCanon.presence|=bit(Section::canonical);
  reject([&]{validateConfig(badCanon);},"Shared-source non-canonical admitted canonical host section");
  auto badPlan=ss;badPlan.coherent.sourcePlan=0;
  reject([&]{validateConfig(badPlan);},"Shared-source non-canonical admitted zero sourcePlan");
  auto badPres=ss;badPres.coherent.publishPresentationMap=true;
  reject([&]{validateConfig(badPres);},"Shared-source non-canonical admitted presentationMap");
  Frame goodF{1,1,1000,{7,ss.coherent.sourcePlan,0,128,2}};
  validateSource(ss,goodF);
  Frame badF=goodF;badF.source.endSample=129;
  reject([&]{validateSource(ss,badF);},"Shared-source non-canonical admitted wrong interval");
 }
 auto leakPres=c;leakPres.presence|=bit(Section::presentationMap);
 reject([&]{validateConfig(leakPres);},"Offline fixed publication admitted presentationMap section");
 const auto liveLayout=makeLayout(live,4096);
 check(liveLayout.at(Section::presentationMap).capacityBytes==uint64_t(gSmall.totalWords)*4,
  "Presentation map section capacity differs");
 std::vector<uint8_t> liveStorage(liveLayout.bytes);Mapping liveMap{liveStorage.data(),liveStorage.size(),liveLayout};
 initializeMapping(liveMap,live,{8,9});
 Packet lp=p;lp.mappedBytes=liveLayout.bytes;lp.presence=live.presence;
 wire::Writer lbank{liveMap.bytes(Section::tracker0)};lbank.u32(0,5);lbank.u32(4,words*4);
 lbank.u32(8,live.tracker.capacity);lbank.u32(12,trackerHistoryCapacity(live.tracker));lbank.u32(108,1);
 lbank.u64(40,live.epoch);lbank.u64(48,lp.frame.logicalId);lbank.u64(56,lp.frame.consumedSequence);
 wire::Writer lmetrics{liveMap.bytes(Section::metrics)};lmetrics.u32(0,1);lmetrics.u32(4,128);
 lmetrics.u64(8,lp.frame.logicalId);lmetrics.u64(16,lp.frame.consumedSequence);
 lmetrics.u64(64,trackerHeaderWords);lmetrics.u32(80,live.stages());lmetrics.u32(84,live.stages());
 lmetrics.u32(104,2);lmetrics.u32(88,1);
 lmetrics.u32(coverage,1);lmetrics.u32(coverage+4,1);lmetrics.u32(coverage+8,6);
 lmetrics.u32(coverage+12,uint32_t(canonical_gpu_detections::ExclusionReason::warmup));lmetrics.u32(coverage+16,1);
 for(const uint32_t i:{0u,1u,2u,3u,4u,5u,10u})lmetrics.u32(128+4*i,1);
 for(const auto sec:{Section::canonicalDetections,Section::canonicalMeasurements}){
  wire::Writer h{liveMap.bytes(sec)};h.u32(0,1);h.u32(8,1);h.u32(12,live.coherent.detectionCapacity);
  h.u64(16,live.coherent.sourceEpoch);h.u64(24,lp.frame.consumedSequence);h.u64(32,lp.frame.logicalId);
  h.u64(40,lp.frame.consumedSequence);h.u32(48,2);h.u64(64,lp.frame.consumedSequence);h.u64(72,lp.frame.consumedSequence-1);
 }
 wire::Writer pm{liveMap.bytes(Section::presentationMap)};
 pm.u32(0,presentationMapMagic);pm.u32(4,gSmall.outRows);pm.u32(8,gSmall.outCols);pm.u32(12,gSmall.stride);
 pm.f64(16,-42.5);pm.f64(24,18.25);
 for(uint32_t i=0;i<gSmall.outRows*gSmall.outCols;++i)pm.f32(32+4*i,float(i)*0.25f);
 const auto liveViews=views(liveMap,live,lp);
 check(liveViews.presentationMap.data&&liveViews.presentationMap.size==gSmall.totalWords&&
  liveViews.detectionCount==1,"Live fixed publication presentation view missing");
 pm.u32(0,0xdeadbeefu);reject([&]{views(liveMap,live,lp);},"Bad presentation magic accepted");pm.u32(0,presentationMapMagic);
 pm.u32(4,gSmall.outRows+1);reject([&]{views(liveMap,live,lp);},"Bad presentation row count accepted");pm.u32(4,gSmall.outRows);
 pm.f64(16,std::numeric_limits<double>::quiet_NaN());reject([&]{views(liveMap,live,lp);},"NaN presentation noisePower accepted");pm.f64(16,-42.5);
 pm.f32(32,std::numeric_limits<float>::infinity());reject([&]{views(liveMap,live,lp);},"Inf presentation cell accepted");pm.f32(32,0.0f);
}
void outputCases(){
 auto c=config();const auto ordinaryHash=wire::configHash(c);c.presence|=bit(Section::causalTrace);
 check(wire::configHash(c)!=ordinaryHash,"Causal opt-in not bound to config identity");
 const auto l=makeLayout(c,4096);
 check(l.at(Section::causalTrace).capacityBytes==8256,"Causal trace fixed byte bound differs");
 std::vector<uint8_t>data(size_t(l.bytes));Mapping map{data.data(),data.size(),l};initializeMapping(map,c,{7,8});
 Packet p;p.epoch=c.epoch;p.mappedBytes=l.bytes;p.presence=c.presence;p.diagnosticPresence=c.presence&diagnosticMask;p.frame={UINT64_C(0x100000002),17,1000};p.phase=Phase::referenceReady;
 auto ready=views(map,c,p);check(ready.spectrum.size==64&&ready.display.size==0&&ready.trackerCheckpoint.size==0&&!ready.causalTrace.data,"Ready exposed later-phase outputs");
 p.phase=Phase::prepared;p.tracker={c.epoch,3,p.frame.logicalId,p.frame.consumedSequence};wire::Writer m{map.bytes(Section::metrics)};
 const uint32_t recordWords=trackerRecordWords(c.tracker),history=trackerHistoryCapacity(c.tracker);
 m.u32(0,1);m.u32(4,128);m.u64(8,p.frame.logicalId);m.u64(16,p.frame.consumedSequence);m.f64(24,-5);m.f64(32,20);m.u64(40,3);m.u64(48,2);m.u64(56,1);m.u64(64,trackerHeaderWords+recordWords);m.u32(72,1);m.u32(76,0);m.u32(80,c.stages());m.u32(84,c.stages());
 m.u32(96,3);m.u32(100,2);m.u32(104,2);
 wire::Writer flags{map.bytes(Section::flags)};flags.u32(0,7u|8u|(130u<<17));
 wire::Writer bank{map.bytes(Section::tracker1)};bank.zero();bank.u32(0,5);bank.u32(108,1);bank.u32(4,recordWords*4);bank.u32(8,c.tracker.capacity);bank.u32(12,history);bank.u64(16,1);bank.u64(40,c.epoch);bank.u64(48,p.frame.logicalId);bank.u64(56,p.frame.consumedSequence);
 auto prepared=views(map,c,p);check(prepared.detections.size==1&&prepared.detectionCells.size==1&&prepared.cfar.size==3&&prepared.centroid.size==2&&prepared.trackerCheckpoint.size==trackerHeaderWords+recordWords&&prepared.trackerSlot==1,"Prepared prefixes/slot differ");
 check(prepared.causalTrace.data&&prepared.causalTrace.size==2064,"Prepared causal trace fixed view missing");
 check(!prepared.selectedComplex.data&&!prepared.selectedComplex.size,
  "Unrequested selected complex output was populated");
 for(uint32_t i=0;i<l.count;++i)check(l.sections[i].id!=30,
  "Unrequested selected complex section was allocated");
 auto ordinary=c;ordinary.detector.integrationCpis=1;
 const auto ordinaryViews=[&]{m.u32(104,1);try{auto result=views(map,ordinary,p);m.u32(104,2);return result;}catch(...){m.u32(104,2);throw;}};
 for(uint32_t schema:{1u,2u,3u,4u}){bank.u32(0,schema);
  reject([&]{ordinaryViews();},"Legacy checkpoint without exact elapsed interval accepted");
  reject([&]{views(map,c,p);},"Temporal detector accepted legacy checkpoint");}
 bank.u32(0,5);reject([&]{ordinaryViews();},"Disjoint lineage accepted by single-CPI policy");
 bank.u32(108,0);check(ordinaryViews().trackerCheckpoint.size==prepared.trackerCheckpoint.size,
  "Ordinary schema5 rejected by matching policy");
 reject([&]{views(map,c,p);},"Temporal detector accepted ordinary lineage");bank.u32(108,1);
 check(views(map,c,p).trackerCheckpoint.size==prepared.trackerCheckpoint.size,
  "Temporal detector rejected disjoint schema5 history");
 bank.u32(0,6);reject([&]{views(map,c,p);},"Unknown tracker checkpoint schema accepted");bank.u32(0,5);
 auto minimal=p;minimal.diagnosticPresence=0;auto hidden=views(map,c,minimal);check(!hidden.filtered.data&&!hidden.reference.data&&!hidden.cfar.data&&!hidden.centroid.data&&!hidden.levels.data&&hidden.detectionCells.size==1&&hidden.flags.size==21&&hidden.detections.size==1&&hidden.maps.size==prepared.maps.size,"Optional diagnostics leaked or mandatory temporal lineage removed");
 m.u32(104,0);reject([&]{views(map,c,p);},"ABI15 metrics without acknowledged readiness accepted");
 m.u32(104,1);reject([&]{views(map,c,p);},"Warmup frame published a two-CPI candidate");m.u32(104,2);
 flags.u32(0,7u|24u|(130u<<17));reject([&]{views(map,c,p);},"Ambiguous OR-of-banks lineage accepted");
 flags.u32(0,7u|32u|(130u<<17));reject([&]{views(map,c,p);},"Unwarmed originating bank accepted");flags.u32(0,7u|8u|(130u<<17));
 auto merged=c;merged.detector.integrationCpis=4;
 reject([&]{views(map,merged,p);},"Merged candidate omitted its originating-cell offset");
 flags.u32(0,7u|8u|(130u<<17)|(6u<<26));
 const auto sourceView=views(map,merged,p);
 check(sourceView.flags.data[0]==(7u|8u|(130u<<17)|(6u<<26))&&
  blah2::temporal_candidate::sourceCell(sourceView.detectionCells.data[0],sourceView.flags.data[0],7,3,4)==1,
  "ABI16 source-cell offset did not survive wire publication");
 for(uint32_t maximum:{4u,8u})for(uint32_t available:{1u,maximum,1u}){
  merged.detector.integrationCpis=maximum;m.u32(104,available);
  flags.u32(0,7u|128u|(130u<<17)|(6u<<26));
  const auto fresh=views(map,merged,p);
  check(fresh.detectionCount==1&&fresh.availableCpis==available&&fresh.flags.data[0]&128u,
   "Current-CPI resident startup/steady/reset detection was rejected");
  flags.u32(0,7u|136u|(130u<<17)|(6u<<26));
  reject([&]{views(map,merged,p);},"Mixed current/temporal source flags admitted");
 }
 merged.detector.integrationCpis=4;m.u32(104,2);
 flags.u32(0,7u|8u|(130u<<17)|(4u<<26));reject([&]{views(map,merged,p);},"Source-cell offset outside grid accepted");
 flags.u32(0,7u|8u|(130u<<17)|(10u<<26));reject([&]{views(map,merged,p);},"Unknown source-cell offset accepted");
 flags.u32(0,7u|8u|(130u<<17));
 auto missing=c;missing.presence&=~bit(Section::flags);reject([&]{validateConfig(missing);},"Temporal flags treated as optional diagnostics");
 auto bad=[&](size_t at,uint64_t value){const auto before=wire::Reader{map.read(Section::metrics)}.u64(at);m.u64(at,value);reject([&]{views(map,c,p);},"Invalid output metadata accepted");m.u64(at,before);};
 bad(8,p.frame.logicalId-1);bad(16,18);bad(40,25);bad(48,4);bad(56,3);bad(64,33);bad(72,2);bad(88,1);bad(92,6);
 auto wrong=p;wrong.tracker.generation--;reject([&]{views(map,c,wrong);},"Stale prepared token accepted");wrong=p;wrong.phase=Phase::idle;reject([&]{views(map,c,wrong);},"Idle exposed outputs");wrong=p;wrong.presence^=bit(Section::canonical);reject([&]{views(map,c,wrong);},"Output presence substitution accepted");
}
void extensionTrailerCases(){
 // Dedicated 6.144 MHz coherent config for ATSC remod + OFDM + Sparse ECA-CD wire tests.
 auto base=config();
 base.geometry.channels=1;base.inputChannels=2;base.surveillanceChannels={1};
 base.reference.mode=ReferenceMode::capturedDedicated;base.reference.channels={0};
 base.geometry.clutterSamples=7*9;base.correlation=9;base.geometry.doppler=7;
 base.geometry.delays=3;base.geometry.delayMin=-1;base.geometry.range=12;
 base.sampleRate=6144000;base.spectrumBins=1+(base.geometry.clutterSamples-1)/uint32_t(std::min<double>(base.geometry.clutterSamples,std::max(1.0,std::ceil(base.reference.bandwidthHz/(base.sampleRate/base.geometry.clutterSamples)))));
 const double trueCpi=(double(base.correlation)*base.geometry.doppler)/base.sampleRate;
 const double res=1.0/trueCpi;
 base.dopplerAxis={-3*res,-2*res,-res,0,res,2*res,3*res};
 base.detector.integrationCpis=8;base.tracker.n=9;base.tracker.nDelete=7;base.tracker.cpi=trueCpi;
 auto& f=base.coherent;f.enabled=true;f.sourceEpoch=1;f.sourcePlan=2;f.sourceLane=0;
 f.sourceSamplesPerCpi=128;f.captureSampleRateHz=6144000;f.delaySampleRateHz=6144000;
 f.nominalPfa=base.detector.pfa;f.ordinaryPfaFraction=1;f.upstreamSpatialTrials=1;
 f.familyPfaFraction=.5;f.detectionCapacity=12;f.familyCapacity=12288;f.selectedCandidateLimit=4096;
 f.minimumPilotCoherence=.25;f.maximumNis=11;f.cpiHopSeconds=0;
 base.presence=wire::mandatoryPresence(base);
 validateConfig(base);
 std::array<uint8_t,12> d{};std::array<uint8_t,56> dop{};
 for(size_t i=0;i<base.delayAxis.size();++i)wire::Writer{{d.data(),d.size()}}.u32(i*4,uint32_t(base.delayAxis[i]));
 for(size_t i=0;i<base.dopplerAxis.size();++i)wire::Writer{{dop.data(),dop.size()}}.f64(i*8,base.dopplerAxis[i]);
 const size_t extOffset=configBytes-768;

 // 1. ATSC remodulation sync-blanking & whitening flags + reg round-trip.
 auto remod=base;
 remod.reference.atscRemodulation=true;
 remod.reference.atscRemodClutterUseRaw=true;
 remod.reference.atscRemodBlankSyncs=true;
 remod.reference.atscRemodWhiten=true;
 remod.reference.atscRemodWhiteningReg=0.125;
 const auto remodEnc=encodeConfig(remod);
 check((wire::Reader{bytes(remodEnc)}.u32(configBytes-600+4)&(2u|8u|16u|32u))==(2u|8u|16u|32u),
  "ATSC remod blank/whiten bits not encoded in bits 4..5");
 const auto remodDec=decodeConfig(bytes(remodEnc),bytes(d),bytes(dop));
 check(remodDec.reference.atscRemodBlankSyncs&&remodDec.reference.atscRemodWhiten&&
  remodDec.reference.atscRemodWhiteningReg==0.125&&encodeConfig(remodDec)==remodEnc&&
  wire::configHash(remod)!=wire::configHash(base),
  "ATSC remod blank/whiten config did not round trip or bind identity");
 auto badRemod=base;badRemod.reference.atscRemodBlankSyncs=true;
 reject([&]{validateConfig(badRemod);},"ATSC blankSyncs admitted without remodulation");
 badRemod=base;badRemod.reference.atscRemodWhiten=true;
 reject([&]{validateConfig(badRemod);},"ATSC whiten admitted without remodulation");
 badRemod=remod;badRemod.reference.atscRemodWhiteningReg=1e-7;
 reject([&]{validateConfig(badRemod);},"ATSC whiteningReg below 1e-6 admitted");
 badRemod=remod;badRemod.reference.atscRemodWhiteningReg=10.5;
 reject([&]{validateConfig(badRemod);},"ATSC whiteningReg above 10.0 admitted");
 badRemod=remod;badRemod.reference.atscRemodWhiteningReg=std::numeric_limits<double>::quiet_NaN();
 reject([&]{validateConfig(badRemod);},"NaN ATSC whiteningReg admitted");
 {
  auto rawBase=encodeConfig(base);
  wire::Writer{{rawBase.data(),rawBase.size()}}.f64(extOffset,0.05);
  reject([&]{decodeConfig(bytes(rawBase),bytes(d),bytes(dop));},"Nonzero whiteningReg accepted when disabled");
 }

 // 2. Sparse ECA-CD round-trip and validation.
 auto sparse=base;
 sparse.sparseEcaCd.enabled=true;
 sparse.sparseEcaCd.minLag=12;
 sparse.sparseEcaCd.maxLag=350;
 sparse.sparseEcaCd.maxLags=20;
 sparse.sparseEcaCd.dopplerHalfSpanBins=3;
 sparse.sparseEcaCd.diagonalLoading=2.5e-3;
 sparse.sparseEcaCd.minRidgeToMedianRatio=5.5;
 const auto sparseEnc=encodeConfig(sparse);
 const auto sparseDec=decodeConfig(bytes(sparseEnc),bytes(d),bytes(dop));
 check(sparseDec.sparseEcaCd==sparse.sparseEcaCd&&encodeConfig(sparseDec)==sparseEnc&&
  wire::configHash(sparse)!=wire::configHash(base),
  "Sparse ECA-CD config did not round trip or bind identity");
 auto badSparse=sparse;badSparse.sparseEcaCd.explicitLags={12,24};
 reject([&]{validateConfig(badSparse);},"Sparse ECA-CD explicitLags admitted on resident wire");
 badSparse=sparse;badSparse.sparseEcaCd.minLag=400;badSparse.sparseEcaCd.maxLag=10;
 reject([&]{validateConfig(badSparse);},"Sparse ECA-CD inverted lag bounds admitted");
 badSparse=sparse;badSparse.sparseEcaCd.dopplerHalfSpanBins=0;
 reject([&]{validateConfig(badSparse);},"Sparse ECA-CD zero Doppler span admitted");
 auto arrSparse=config();arrSparse.sparseEcaCd.enabled=true;
 reject([&]{validateConfig(arrSparse);},"Sparse ECA-CD admitted on array reference");
 {
  auto corrupt=sparseEnc;wire::Writer{{corrupt.data(),corrupt.size()}}.u32(extOffset+28,1u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero Sparse ECA-CD padding accepted");
  corrupt=encodeConfig(base);wire::Writer{{corrupt.data(),corrupt.size()}}.u32(extOffset+12,9u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero disabled Sparse ECA-CD payload accepted");
 }

 // 3. OFDM reference conditioning round-trip, mutual exclusivity, and validation.
 auto ofdm=base;
 ofdm.reference.ofdmConditioning.enabled=true;
 ofdm.reference.ofdmConditioning.equalizeReferenceForEca=true;
 ofdm.reference.ofdmConditioning.blockFftSize=4096u;
 ofdm.reference.ofdmConditioning.minMultipathDelayBins=8u;
 ofdm.reference.ofdmConditioning.maxMultipathDelayBins=96u;
 ofdm.reference.ofdmConditioning.occupiedBandwidthHz=5400000.0;
 ofdm.reference.ofdmConditioning.reciprocalRegularization=0.04;
 ofdm.reference.ofdmConditioning.maxSpectralBoostDb=1.5;
 ofdm.reference.ofdmConditioning.localMedianBandwidthHz=30000.0;
 ofdm.reference.ofdmConditioning.ecaDeconvRegularization=0.12;
 const auto ofdmEnc=encodeConfig(ofdm);
 const auto ofdmDec=decodeConfig(bytes(ofdmEnc),bytes(d),bytes(dop));
 check(ofdmDec.reference.ofdmConditioning==ofdm.reference.ofdmConditioning&&
  encodeConfig(ofdmDec)==ofdmEnc&&wire::configHash(ofdm)!=wire::configHash(base),
  "OFDM reference conditioning did not round trip or bind identity");
 auto badOfdm=ofdm;badOfdm.reference.atscPilotAided=true;
 reject([&]{validateConfig(badOfdm);},"OFDM + ATSC pilot mutually exclusive violation admitted");
 badOfdm=ofdm;badOfdm.reference.atscRemodulation=true;
 reject([&]{validateConfig(badOfdm);},"OFDM + ATSC remod mutually exclusive violation admitted");
 badOfdm=ofdm;badOfdm.reference.ofdmConditioning.blockFftSize=512u;
 reject([&]{validateConfig(badOfdm);},"OFDM blockFftSize < 1024 admitted");
 badOfdm=ofdm;badOfdm.reference.ofdmConditioning.blockFftSize=32768u;
 reject([&]{validateConfig(badOfdm);},"OFDM blockFftSize > 16384 admitted");
 badOfdm=ofdm;badOfdm.reference.ofdmConditioning.blockFftSize=6000u;
 reject([&]{validateConfig(badOfdm);},"OFDM non-power-of-2 blockFftSize admitted");
 auto arrOfdm=config();arrOfdm.reference.ofdmConditioning.enabled=true;
 reject([&]{validateConfig(arrOfdm);},"OFDM conditioning admitted on array reference");
 {
  auto corrupt=ofdmEnc;wire::Writer{{corrupt.data(),corrupt.size()}}.u32(extOffset+68,1u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero OFDM padding accepted");
  corrupt=ofdmEnc;wire::Writer{{corrupt.data(),corrupt.size()}}.u32(extOffset+112,1u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero OFDM reserved tail accepted");
  corrupt=ofdmEnc;wire::Writer{{corrupt.data(),corrupt.size()}}.u32(extOffset+120,1u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero extension trailer tail accepted");
  corrupt=encodeConfig(base);wire::Writer{{corrupt.data(),corrupt.size()}}.u32(extOffset+56,8192u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero disabled OFDM payload accepted");
 }

 // 4. Combined OFDM + Sparse ECA-CD + Sliding ECA round-trip.
 auto combo=ofdm;
 combo.sparseEcaCd=sparse.sparseEcaCd;
 combo.slidingEca.enabled=true;
 const auto comboEnc=encodeConfig(combo);
 const auto comboDec=decodeConfig(bytes(comboEnc),bytes(d),bytes(dop));
 check(comboDec.reference.ofdmConditioning==combo.reference.ofdmConditioning&&
  comboDec.sparseEcaCd==combo.sparseEcaCd&&comboDec.slidingEca==combo.slidingEca&&
  encodeConfig(comboDec)==comboEnc,"Combined OFDM + Sparse ECA-CD + Sliding ECA did not round trip");

 // 4b. FM/HD reference conditioning round-trip, mutual exclusivity, padding guards, and combo.
 const size_t fmHdOffset=configBytes-896;
 auto fmHd=base;
 fmHd.reference.fmHdConditioning.enabled=true;
 fmHd.reference.fmHdConditioning.blockFftSize=4096u;
 fmHd.reference.fmHdConditioning.analogPassbandHz=94000.0;
 fmHd.reference.fmHdConditioning.analogStopbandHz=103000.0;
 fmHd.reference.fmHdConditioning.softFloorRatio=0.06;
 fmHd.reference.fmHdConditioning.hdEnabled=true;
 fmHd.reference.fmHdConditioning.maxHdBoostDb=5.5;
 fmHd.reference.fmHdConditioning.hdMinSnrDb=7.0;
 fmHd.reference.fmHdConditioning.hdFlatnessMin=0.48;
 fmHd.reference.fmHdConditioning.hdLocalMedianBandwidthHz=12000.0;
 fmHd.reference.fmHdConditioning.hdPeakRegularization=0.04;
 fmHd.reference.fmHdConditioning.remodulateReferenceForEca=true;
 const auto fmHdEnc=encodeConfig(fmHd);
 const auto fmHdDec=decodeConfig(bytes(fmHdEnc),bytes(d),bytes(dop));
 check(fmHdDec.reference.fmHdConditioning==fmHd.reference.fmHdConditioning&&
  encodeConfig(fmHdDec)==fmHdEnc&&wire::configHash(fmHd)!=wire::configHash(base),
  "FM/HD reference conditioning did not round trip or bind identity");
 auto badFmHd=fmHd;badFmHd.reference.atscPilotAided=true;
 reject([&]{validateConfig(badFmHd);},"FM/HD + ATSC pilot mutually exclusive violation admitted");
 badFmHd=fmHd;badFmHd.reference.atscRemodulation=true;
 reject([&]{validateConfig(badFmHd);},"FM/HD + ATSC remod mutually exclusive violation admitted");
 badFmHd=fmHd;badFmHd.reference.ofdmConditioning.enabled=true;
 reject([&]{validateConfig(badFmHd);},"FM/HD + OFDM mutually exclusive violation admitted");
 badFmHd=fmHd;badFmHd.reference.fmHdConditioning.blockFftSize=512u;
 reject([&]{validateConfig(badFmHd);},"FM/HD blockFftSize < 1024 admitted");
 badFmHd=fmHd;badFmHd.reference.fmHdConditioning.blockFftSize=32768u;
 reject([&]{validateConfig(badFmHd);},"FM/HD blockFftSize > 16384 admitted");
 badFmHd=fmHd;badFmHd.reference.fmHdConditioning.maxHdBoostDb=15.0;
 reject([&]{validateConfig(badFmHd);},"FM/HD maxHdBoostDb > 12 admitted");
 auto arrFmHd=config();arrFmHd.reference.fmHdConditioning.enabled=true;
 reject([&]{validateConfig(arrFmHd);},"FM/HD conditioning admitted on array reference");
 {
  auto corrupt=fmHdEnc;wire::Writer{{corrupt.data(),corrupt.size()}}.u32(fmHdOffset+4,4u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Invalid FM/HD flags accepted");
  corrupt=fmHdEnc;wire::Writer{{corrupt.data(),corrupt.size()}}.u32(fmHdOffset+12,1u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero FM/HD padding accepted");
  corrupt=fmHdEnc;wire::Writer{{corrupt.data(),corrupt.size()}}.u32(fmHdOffset+80,1u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero FM/HD reserved tail accepted");
  corrupt=encodeConfig(base);wire::Writer{{corrupt.data(),corrupt.size()}}.u32(fmHdOffset+8,4096u);
  reject([&]{decodeConfig(bytes(corrupt),bytes(d),bytes(dop));},"Nonzero disabled FM/HD payload accepted");
 }
 auto fmCombo=fmHd;
 fmCombo.sparseEcaCd=sparse.sparseEcaCd;
 fmCombo.slidingEca.enabled=true;
 const auto fmComboEnc=encodeConfig(fmCombo);
 const auto fmComboDec=decodeConfig(bytes(fmComboEnc),bytes(d),bytes(dop));
 check(fmComboDec.reference.fmHdConditioning==fmCombo.reference.fmHdConditioning&&
  fmComboDec.sparseEcaCd==fmCombo.sparseEcaCd&&fmComboDec.slidingEca==fmCombo.slidingEca&&
  encodeConfig(fmComboDec)==fmComboEnc,"Combined FM/HD + Sparse ECA-CD + Sliding ECA did not round trip");

 // 5. Non-canonical (!coherent.enabled) ATSC remodulation (+ blankSyncs + whiten + Sparse ECA-CD)
 //    and ATSC pilot-aided validation, config round-trip, and Section::metrics layout/decoding.
 auto ncBase=base;
 ncBase.coherent={};
 ncBase.detector={};
 ncBase.tracker={};
 ncBase.presence=wire::mandatoryPresence(ncBase)|bit(Section::filtered)|bit(Section::fullReference);
 auto ncRemod=ncBase;
 ncRemod.reference.atscRemodulation=true;
 ncRemod.reference.atscRemodBlankSyncs=true;
 ncRemod.reference.atscRemodWhiten=true;
 ncRemod.reference.atscRemodWhiteningReg=0.05;
 ncRemod.sparseEcaCd=sparse.sparseEcaCd;
 validateConfig(ncRemod);
 const auto ncEnc=encodeConfig(ncRemod);
 const auto ncDec=decodeConfig(bytes(ncEnc),bytes(d),bytes(dop));
 check(!ncDec.coherent.enabled&&ncDec.reference.atscRemodulation&&ncDec.reference.atscRemodBlankSyncs&&
  ncDec.reference.atscRemodWhiten&&ncDec.reference.atscRemodWhiteningReg==0.05&&
  ncDec.sparseEcaCd==sparse.sparseEcaCd&&encodeConfig(ncDec)==ncEnc,
  "Non-canonical ATSC remod + Sparse ECA-CD did not round trip");
 auto ncPilot=ncBase;
 ncPilot.reference.atscPilotAided=true;
 validateConfig(ncPilot);
 auto ncArr=config();ncArr.reference.atscRemodulation=true;ncArr.sampleRate=6144000;
 reject([&]{validateConfig(ncArr);},"Non-canonical ATSC remod admitted on array reference");
 const auto ncLayout=makeLayout(ncRemod,4096);
 check(ncLayout.at(Section::metrics).capacityBytes==128+sizeof(blah2::conditioning::AtscPilotReceipt::Words)+32,
  "Non-canonical ATSC Section::metrics capacity differs");
 std::vector<uint8_t> ncStorage(size_t(ncLayout.bytes));
 Mapping ncMap{ncStorage.data(),ncStorage.size(),ncLayout};
 initializeMapping(ncMap,ncRemod,{11,12});
 Packet ncP;ncP.epoch=ncRemod.epoch;ncP.mappedBytes=ncLayout.bytes;ncP.presence=ncRemod.presence;
 ncP.frame={1,1,1000};ncP.phase=Phase::prepared;
 wire::Writer ncM{ncMap.bytes(Section::metrics)};
 ncM.u32(0,1);ncM.u32(4,128);ncM.u64(8,1);ncM.u64(16,1);
 ncM.u32(80,ncRemod.stages());ncM.u32(84,ncRemod.stages());ncM.u32(104,1);
 // Write a valid locked ATSC remodulation receipt at offset 128 and clutter energy right after it.
 blah2::conditioning::AtscPilotReceipt::Words ncAtsc{};
 ncAtsc[0]=1u;ncAtsc[1]=1u;ncAtsc[2]=3u;ncAtsc[3]=0u;ncAtsc[4]=1u;
 ncAtsc[5]=blah2::conditioning::AtscPilotReceipt::kQualifiedRemodReason;
 ncAtsc[6]=1u;ncAtsc[7]=1u;
 auto putD=[&](uint32_t at,double v){std::memcpy(&ncAtsc[at],&v,sizeof(double));};
 putD(8u,12.5);putD(10u,0.25);putD(12u,12.75);putD(14u,0.92);
 putD(16u,22.0);putD(18u,0.069);putD(20u,22.0);
 for(size_t i=0;i<ncAtsc.size();++i)ncM.u32(128+i*4,ncAtsc[i]);
 const size_t ncClutterAt=128+sizeof(ncAtsc);
 ncM.u32(ncClutterAt,1u);ncM.f64(ncClutterAt+8,2.5);ncM.f64(ncClutterAt+16,10.0);ncM.f64(ncClutterAt+24,0.25);
 const auto ncViews=views(ncMap,ncRemod,ncP);
 const auto ncReceipt=blah2::conditioning::AtscPilotReceipt::decode(
  ncViews.atscPilot,ncRemod.geometry.clutterSamples,uint32_t(ncRemod.sampleRate));
 check(ncReceipt.projection.applied&&ncReceipt.projection.reason=="qualified_atsc_full_remodulation"&&
  ncViews.clutterEnergyAvailable&&ncViews.clutterRefMean==2.5&&
  ncViews.clutterPreMean==10.0&&ncViews.clutterPostMean==0.25,
  "Non-canonical ATSC + clutter energy Section::metrics did not round trip");
 ncM.u32(128+5*4,0u);
 reject([&]{views(ncMap,ncRemod,ncP);},"Invalid non-canonical ATSC receipt accepted");

 // 6. Causal GPU-resident auto clutter guard config wire, mutual exclusivity, and Section::metrics 16B trailer.
 auto autoGuard=ncBase;
 autoGuard.reference.atscRemodulation=true;
 autoGuard.reference.atscRemodClutterAuto=true;
 validateConfig(autoGuard);
 const auto autoEnc=encodeConfig(autoGuard);
 check((wire::Reader{bytes(autoEnc)}.u32(configBytes-600+4)&(2u|256u))==(2u|256u),
  "ATSC auto clutter guard bit not encoded in atscFlags bit 8");
 const auto autoDec=decodeConfig(bytes(autoEnc),bytes(d),bytes(dop));
 check(autoDec.reference.atscRemodClutterAuto&&!autoDec.reference.atscRemodClutterUseRaw&&
  encodeConfig(autoDec)==autoEnc&&wire::configHash(autoGuard)!=wire::configHash(ncRemod),
  "ATSC auto clutter guard config did not round trip or bind identity");
 auto badAuto=ncBase;badAuto.reference.atscRemodClutterAuto=true;
 reject([&]{validateConfig(badAuto);},"ATSC auto clutter guard admitted without remodulation");
 badAuto=autoGuard;badAuto.reference.atscRemodClutterUseRaw=true;
 reject([&]{validateConfig(badAuto);},"ATSC auto clutter guard admitted together with static raw clutter");
 auto canAuto=base;canAuto.reference.atscRemodulation=true;canAuto.reference.atscRemodClutterAuto=true;
 validateConfig(canAuto);
 check(decodeConfig(bytes(encodeConfig(canAuto)),bytes(d),bytes(dop)).reference.atscRemodClutterAuto,
  "Canonical ATSC auto clutter guard did not round trip");
 const auto autoLayout=makeLayout(autoGuard,4096);
 check(autoLayout.at(Section::metrics).capacityBytes==128+sizeof(blah2::conditioning::AtscPilotReceipt::Words)+32+16,
  "ATSC auto clutter guard Section::metrics capacity differs");
 std::vector<uint8_t> autoStorage(size_t(autoLayout.bytes));
 Mapping autoMap{autoStorage.data(),autoStorage.size(),autoLayout};
 initializeMapping(autoMap,autoGuard,{21,22});
 Packet autoP;autoP.epoch=autoGuard.epoch;autoP.mappedBytes=autoLayout.bytes;autoP.presence=autoGuard.presence;
 autoP.frame={1,1,1000};autoP.phase=Phase::prepared;
 wire::Writer autoM{autoMap.bytes(Section::metrics)};
 autoM.u32(0,1);autoM.u32(4,128);autoM.u64(8,1);autoM.u64(16,1);
 autoM.u32(80,autoGuard.stages());autoM.u32(84,autoGuard.stages());autoM.u32(104,1);
 ncAtsc[5]=blah2::conditioning::AtscPilotReceipt::kQualifiedRemodReason;
 for(size_t i=0;i<ncAtsc.size();++i)autoM.u32(128+i*4,ncAtsc[i]);
 const size_t autoGuardAt=ncClutterAt+32;
 autoM.u32(ncClutterAt,1u);autoM.f64(ncClutterAt+8,2.5);autoM.f64(ncClutterAt+16,10.0);autoM.f64(ncClutterAt+24,0.25);
 autoM.u32(autoGuardAt,3u);autoM.f64(autoGuardAt+8,-0.75);
 const auto autoViews=views(autoMap,autoGuard,autoP);
 check(autoViews.clutterGuardUsedRaw&&autoViews.clutterGuardDeltaValid&&autoViews.clutterGuardDeltaCcrDb==-0.75,
  "ATSC auto clutter guard Section::metrics did not round trip");
 autoM.u32(autoGuardAt,4u);
 reject([&]{views(autoMap,autoGuard,autoP);},"Invalid clutter guard flags accepted");
 autoM.u32(autoGuardAt,3u);autoM.u32(autoGuardAt+4,1u);
 reject([&]{views(autoMap,autoGuard,autoP);},"Nonzero clutter guard padding accepted");
 autoM.u32(autoGuardAt+4,0u);autoM.f64(autoGuardAt+8,std::numeric_limits<double>::quiet_NaN());
 reject([&]{views(autoMap,autoGuard,autoP);},"NaN clutter guard delta CCR accepted");
 autoM.u32(autoGuardAt,1u);autoM.f64(autoGuardAt+8,-0.5);
 reject([&]{views(autoMap,autoGuard,autoP);},"Nonzero clutter guard delta CCR accepted when invalid");
 autoM.f64(autoGuardAt+8,0.0);
 const auto noDeltaViews=views(autoMap,autoGuard,autoP);
 check(noDeltaViews.clutterGuardUsedRaw&&!noDeltaViews.clutterGuardDeltaValid,
  "ATSC auto clutter guard valid usedRaw without delta failed");

 // 7. FM/HD GPU-resident scalar metrics 32B Section::metrics trailer round-trip and fail-closed validation.
 auto fmWire=ncBase;
 fmWire.reference.fmHdConditioning.enabled=true;
 fmWire.reference.fmHdConditioning.blockFftSize=4096u;
 validateConfig(fmWire);
 const auto fmLayout=makeLayout(fmWire,4096);
 check(fmLayout.at(Section::metrics).capacityBytes==128+32+32,
  "FM/HD Section::metrics capacity differs");
 std::vector<uint8_t> fmStorage(size_t(fmLayout.bytes));
 Mapping fmMap{fmStorage.data(),fmStorage.size(),fmLayout};
 initializeMapping(fmMap,fmWire,{31,32});
 Packet fmP;fmP.epoch=fmWire.epoch;fmP.mappedBytes=fmLayout.bytes;fmP.presence=fmWire.presence;
 fmP.frame={1,1,1000};fmP.phase=Phase::prepared;
 wire::Writer fmM{fmMap.bytes(Section::metrics)};
 fmM.u32(0,1);fmM.u32(4,128);fmM.u64(8,1);fmM.u64(16,1);
 fmM.u32(80,fmWire.stages());fmM.u32(84,fmWire.stages());fmM.u32(104,1);
 const size_t fmClutterAt=128;
 const size_t fmTrailerAt=fmClutterAt+32;
 fmM.u32(fmTrailerAt,7u);fmM.u32(fmTrailerAt+4,0x3Fu);
 fmM.f64(fmTrailerAt+8,0.125);fmM.f64(fmTrailerAt+16,0.0025);fmM.f64(fmTrailerAt+24,18.5);
 const auto fmViews=views(fmMap,fmWire,fmP);
 check(fmViews.fmHdMetricsAvailable&&fmViews.fmHdApplied&&fmViews.fmHdDetailed&&fmViews.fmHdPeakSnrValid&&
  fmViews.fmHdActiveSubbandMask==0x3Fu&&fmViews.fmHdAnalogAmVarBefore==0.125&&
  fmViews.fmHdAnalogAmVarAfter==0.0025&&fmViews.fmHdPeakSnrDb==18.5,
  "FM/HD Section::metrics 32B trailer did not round trip");
 fmM.u32(fmTrailerAt,8u);
 reject([&]{views(fmMap,fmWire,fmP);},"Invalid FM/HD metrics flags accepted");
 fmM.u32(fmTrailerAt,7u);fmM.u32(fmTrailerAt+4,64u);
 reject([&]{views(fmMap,fmWire,fmP);},"Out-of-range FM/HD active subband mask accepted");
 fmM.u32(fmTrailerAt+4,0x3Fu);fmM.f64(fmTrailerAt+8,-0.01);
 reject([&]{views(fmMap,fmWire,fmP);},"Negative FM/HD AM variance accepted");
 fmM.f64(fmTrailerAt+8,0.125);fmM.f64(fmTrailerAt+24,std::numeric_limits<double>::quiet_NaN());
 reject([&]{views(fmMap,fmWire,fmP);},"NaN FM/HD peak SNR accepted");
 fmM.u32(fmTrailerAt,3u);fmM.u32(fmTrailerAt+4,0u);fmM.f64(fmTrailerAt+24,1.0);
 reject([&]{views(fmMap,fmWire,fmP);},"Nonzero FM/HD peak SNR accepted when peak flag unset");
 fmM.u32(fmTrailerAt,7u);fmM.u32(fmTrailerAt+4,0u);fmM.f64(fmTrailerAt+24,12.5);
 reject([&]{views(fmMap,fmWire,fmP);},"FM/HD peak SNR accepted with zero active subband mask");
 fmM.u32(fmTrailerAt,1u);fmM.u32(fmTrailerAt+4,0u);fmM.f64(fmTrailerAt+8,0.0);fmM.f64(fmTrailerAt+16,0.0);fmM.f64(fmTrailerAt+24,0.0);
 reject([&]{views(fmMap,fmWire,fmP);},"FM/HD applied bit accepted without detailed bit");
 fmM.u32(fmTrailerAt,2u);fmM.u32(fmTrailerAt+4,1u);fmM.f64(fmTrailerAt+8,0.0);fmM.f64(fmTrailerAt+16,0.0);fmM.f64(fmTrailerAt+24,0.0);
 reject([&]{views(fmMap,fmWire,fmP);},"FM/HD passthrough accepted with nonzero active subband mask");
 fmM.u32(fmTrailerAt,2u);fmM.u32(fmTrailerAt+4,0u);fmM.f64(fmTrailerAt+8,0.01);fmM.f64(fmTrailerAt+16,0.0);fmM.f64(fmTrailerAt+24,0.0);
 reject([&]{views(fmMap,fmWire,fmP);},"FM/HD passthrough accepted with nonzero AM variance");
 fmM.u32(fmTrailerAt,2u);fmM.u32(fmTrailerAt+4,0u);fmM.f64(fmTrailerAt+8,0.0);fmM.f64(fmTrailerAt+16,0.0);fmM.f64(fmTrailerAt+24,0.0);
 const auto fmPassViews=views(fmMap,fmWire,fmP);
 check(fmPassViews.fmHdMetricsAvailable&&fmPassViews.fmHdDetailed&&!fmPassViews.fmHdApplied&&!fmPassViews.fmHdPeakSnrValid,
  "FM/HD passthrough Section::metrics trailer failed");
 fmM.u32(fmTrailerAt,0u);fmM.u32(fmTrailerAt+4,1u);
 reject([&]{views(fmMap,fmWire,fmP);},"FM/HD absent metrics accepted with nonzero mask");
 fmM.u32(fmTrailerAt+4,0u);fmM.f64(fmTrailerAt+8,0.05);
 reject([&]{views(fmMap,fmWire,fmP);},"FM/HD absent metrics accepted with nonzero payload");
 fmM.f64(fmTrailerAt+8,0.0);
 const auto fmAbsentViews=views(fmMap,fmWire,fmP);
 check(!fmAbsentViews.fmHdMetricsAvailable&&!fmAbsentViews.fmHdDetailed,
  "FM/HD absent Section::metrics trailer failed");
 // Overlapped batch-CAF wire contract: H=10, M=25, delayMin=-4, delayMax=20 -> range=nextSmooth(35)=36.
 auto ov=config();
 ov.geometry.doppler=25;ov.geometry.clutterSamples=250;ov.correlation=10;ov.reference.analysisSamples=250;
 const uint32_t ovDec=uint32_t(std::min<double>(250,std::max(1.0,std::ceil(ov.reference.bandwidthHz/(ov.sampleRate/250.0)))));
 ov.spectrumBins=1+(250-1)/ovDec;
 ov.geometry.delayMin=-4;ov.geometry.delays=25;ov.geometry.range=36;
 ov.delayAxis.resize(25);for(int i=0;i<25;++i)ov.delayAxis[i]=-4+i;
 const double ovCpi=(double(ov.correlation)*ov.geometry.doppler)/ov.sampleRate;
 ov.dopplerAxis.resize(25);
 for(uint32_t i=0;i<25;++i){const int64_t rel=int64_t(i)-12;ov.dopplerAxis[i]=rel<0?-double(-rel)/ovCpi:double(rel)/ovCpi;}
 ov.tracker.cpi=ovCpi;
 validateConfig(ov);
 const auto ovEncoded=encodeConfig(ov);
 const ConstBytes ovDel{reinterpret_cast<const uint8_t*>(ov.delayAxis.data()),ov.delayAxis.size()*sizeof(int32_t)};
 const ConstBytes ovDop{reinterpret_cast<const uint8_t*>(ov.dopplerAxis.data()),ov.dopplerAxis.size()*sizeof(double)};
 const auto ovDecoded=decodeConfig(bytes(ovEncoded),ovDel,ovDop);
 check(ovDecoded.geometry.range==36&&ovDecoded.correlation==10&&ovDecoded.geometry.delays==25,
  "Overlapped batch-CAF resident config did not round trip");
 auto ovBadRange=ov;ovBadRange.geometry.range=32;
 reject([&]{validateConfig(ovBadRange);},"Under-sized overlapped range FFT accepted");
 auto ovBadDelay=ov;ovBadDelay.geometry.delays=255;ovBadDelay.delayAxis.resize(255);
 for(int i=0;i<255;++i)ovBadDelay.delayAxis[i]=-4+i;
 ovBadDelay.geometry.range=270;
 reject([&]{validateConfig(ovBadDelay);},"Delay >= CPI length accepted on overlapped resident config");
}
}
int main()try{packetCases();trackerDiagnosticsCases();temporalProofCases();configCases();mappingCases();topologyCases();selectedOutputCases();outputCases();fixedPublicationCases();fullSubmissionCoverage();extensionTrailerCases();std::cout<<"COMPLETE resident-wire CPU-only checks="<<checked<<" rejected="<<rejected<<" gpu_execution=0\n";return 0;}catch(const std::exception&e){std::cerr<<"FAIL resident-wire: "<<e.what()<<'\n';return 1;}
