// Explicit adjacent resident ABI. Earlier cohorts are rejected at admission.
#include "GpuResidentWire.h"
#include "GpuResidentBackend.h"
#include "GpuResidentSharedSource.h"
#include "capture/Sha256.h"
#include "GpuResidentEvidenceLayout.h"
#include "process/integration/CafRingTileFixture.h"
#include "process/integration/CafRingShader.h"
#include "process/integration/CafRingAddress.h"
#include "process/integration/CafRingLocalWire.h"
#include "process/integration/CafRingGuidedWire.h"
#include "process/integration/ResidentGuidedDispatch.h"
#include "process/integration/GuidedPathUpload.h"
#include "process/integration/GuidedPathExpansionShader.h"
#include "process/integration/PortableReductionKernel.h"
#include "process/integration/PortableCoherenceGrid.h"
#include "process/integration/CoherentPathEvidence.h"
#include "process/fusion/CoherentBeamBank.h"
#include "process/detection/CfarDetector1D.h"
#include "process/detection/CoherentCfarUnion.h"
#include <dlfcn.h>
#include <fstream>
#include "../../../core/VulkanBackend.private.cpp"
#include "../../../core/GpuWidebandStage.private.h"
extern "C" blah2::resident::Backend* blah2_gpu_create_resident(unsigned,const blah2::resident::Config*,const blah2::resident::Mapping*);
namespace blah2 { namespace {
namespace rw=resident::wire;
namespace re=resident::evidence;
using resident::Section;
using resident::Packet;
using resident::Bytes;
using resident::ConstBytes;
static resident::Hash moduleImageHash(){
 Dl_info info{};
 if(!dladdr(reinterpret_cast<void*>(&blah2_gpu_create_resident),&info)||!info.dli_fname)throw std::runtime_error("Resident module image identity unavailable");
 std::ifstream file(info.dli_fname,std::ios::binary);
 if(!file)throw std::runtime_error("Resident module image cannot be read");
 ::blah2::Sha256 sha;
 std::array<char,65536> buffer{};
 uint64_t bytes=0;
 while(file){file.read(buffer.data(),buffer.size());
 const auto n=file.gcount();
 if(n<0||uint64_t(n)>(256ULL<<20)-bytes)throw std::runtime_error("Resident module image exceeds identity bound");
 bytes+=uint64_t(n);
 sha.update(buffer.data(),size_t(n));}if(!file.eof()||!bytes)throw std::runtime_error("Resident module image identity read failed");
 return sha.finishBytes();
}
PostprocessConfig detectorConfig(const resident::DetectorConfig& d){
 PostprocessConfig p;p.enabled=true;p.detection=d.enabled;
 p.pfa=d.pfa;p.minDoppler=d.minDoppler;p.centroidDopplerResolution=d.centroidDopplerResolution;
 p.currentCpiPreferenceSnr=d.currentCpiPreferenceSnr;
 p.guard=d.guard;p.train=d.train;p.minDelay=d.minDelay;
 p.centroidDelay=uint16_t(d.centroidDelay);p.centroidDoppler=uint16_t(d.centroidDoppler);
 p.interpolateDelay=d.interpolateDelay;p.interpolateDoppler=d.interpolateDoppler;
 p.integrationCpis=d.integrationCpis;const auto motion=track_before_detect::decodeMotionBins(d.integrationMotionBins);
 p.integrationDelayMotionBins=motion.delay;p.integrationDopplerMotionBins=motion.doppler;
 p.integrationBeamTolerance=d.integrationBeamTolerance;return p;
}
static ResidentFrameConfig privateConfig(const resident::Config& c){
 ResidentFrameConfig v;
 v.geometry=c.geometry;
 v.inputChannels=c.inputChannels;
 v.surveillanceChannels=c.surveillanceChannels;
 v.correlation=c.correlation;
 v.sampleRate=c.sampleRate;
 v.middle=c.middle;
 v.replayMaxBytes=c.replay.maxBytes;
 v.selectedComplex=(c.presence&resident::bit(Section::selectedComplex))!=0||
  (c.coherent.enabled&&c.fusion.mode!=resident::FusionMode::noncoherent);
 v.realOnlyFused=c.realOnlyFused;
 v.publishPresentationMap=c.coherent.enabled&&c.coherent.publishPresentationMap;
 v.fusion={uint32_t(c.fusion.mode),c.fusion.beams,c.fusion.frequencyHz,
  c.fusion.radiusM,c.fusion.element0Rad,c.fusion.elementStepRad,
  c.fusion.directPathAzimuthRad,c.fusion.directPathNullDb,
  c.fusion.manifoldResponses,c.fusion.directResponse};
 v.stages=c.stages();
 const auto& r=c.reference;
 v.reference={ReferenceMode(uint32_t(r.mode)),r.channels,r.analysisSamples,r.analysisInterval,r.powerIterations,r.covarianceSmoothing,r.diagonalLoading,r.bandwidthHz,r.centreHz,c.epoch};
 v.reference.atscPilotAided=r.atscPilotAided;
 v.reference.atscRemodulation=r.atscRemodulation;
 v.reference.atscRemodClutterUseRaw=r.atscRemodClutterUseRaw;
 v.reference.atscRemodClutterAuto=r.atscRemodClutterAuto;
 v.reference.atscRemodClutterProbePhaseOffset=
  conditioning::AtscClutterReferenceGuard::steadyPhaseOffsetForLane(c.coherent.sourceLane);
 v.reference.atscRemodBlankSyncs=r.atscRemodBlankSyncs;
 v.reference.atscRemodWhiten=r.atscRemodWhiten;
 v.reference.atscRemodWhiteningReg=r.atscRemodWhiteningReg;
 v.reference.ofdmConditioning.enabled=r.ofdmConditioning.enabled;
 v.reference.ofdmConditioning.occupiedBandwidthHz=r.ofdmConditioning.occupiedBandwidthHz;
 v.reference.ofdmConditioning.blockFftSize=r.ofdmConditioning.blockFftSize;
 v.reference.ofdmConditioning.reciprocalRegularization=r.ofdmConditioning.reciprocalRegularization;
 v.reference.ofdmConditioning.equalizeReferenceForEca=r.ofdmConditioning.equalizeReferenceForEca;
 v.reference.ofdmConditioning.ecaDeconvRegularization=r.ofdmConditioning.ecaDeconvRegularization;
 v.reference.ofdmConditioning.minMultipathDelayBins=r.ofdmConditioning.minMultipathDelayBins;
 v.reference.ofdmConditioning.maxMultipathDelayBins=r.ofdmConditioning.maxMultipathDelayBins;
 v.reference.ofdmConditioning.maxSpectralBoostDb=r.ofdmConditioning.maxSpectralBoostDb;
 v.reference.ofdmConditioning.localMedianBandwidthHz=r.ofdmConditioning.localMedianBandwidthHz;
 v.reference.fmHdConditioning.enabled=r.fmHdConditioning.enabled;
 v.reference.fmHdConditioning.blockFftSize=r.fmHdConditioning.blockFftSize;
 v.reference.fmHdConditioning.analogPassbandHz=r.fmHdConditioning.analogPassbandHz;
 v.reference.fmHdConditioning.analogStopbandHz=r.fmHdConditioning.analogStopbandHz;
 v.reference.fmHdConditioning.softFloorRatio=r.fmHdConditioning.softFloorRatio;
 v.reference.fmHdConditioning.hdEnabled=r.fmHdConditioning.hdEnabled;
 v.reference.fmHdConditioning.maxHdBoostDb=r.fmHdConditioning.maxHdBoostDb;
 v.reference.fmHdConditioning.hdMinSnrDb=r.fmHdConditioning.hdMinSnrDb;
 v.reference.fmHdConditioning.hdFlatnessMin=r.fmHdConditioning.hdFlatnessMin;
 v.reference.fmHdConditioning.hdLocalMedianBandwidthHz=r.fmHdConditioning.hdLocalMedianBandwidthHz;
 v.reference.fmHdConditioning.hdPeakRegularization=r.fmHdConditioning.hdPeakRegularization;
 v.reference.fmHdConditioning.remodulateReferenceForEca=r.fmHdConditioning.remodulateReferenceForEca;
 v.sparseEcaCd.enabled=c.sparseEcaCd.enabled;
 v.sparseEcaCd.minLag=c.sparseEcaCd.minLag;
 v.sparseEcaCd.maxLag=c.sparseEcaCd.maxLag;
 v.sparseEcaCd.maxLags=c.sparseEcaCd.maxLags;
 v.sparseEcaCd.dopplerHalfSpanBins=c.sparseEcaCd.dopplerHalfSpanBins;
 v.sparseEcaCd.diagonalLoading=c.sparseEcaCd.diagonalLoading;
 v.sparseEcaCd.minRidgeToMedianRatio=c.sparseEcaCd.minRidgeToMedianRatio;
 v.sparseEcaCd.explicitLags=c.sparseEcaCd.explicitLags;
 v.reference.pilotAnchor=r.mode==resident::ReferenceMode::capturedArray
   ? c.surveillanceChannels.front():r.channels.front();
 const auto& d=c.detector;
 auto& p=v.postprocess;
 p=detectorConfig(d);
 p.replaySnapshot=bool(c.replay.maxBytes);
 p.omitFinalDisplay=c.omitDisplay;
 const auto motion=track_before_detect::decodeMotionBins(d.integrationMotionBins);
 if(motion.fractionalDelay)p.integrationDelayDriftPerHz=
  track_before_detect::delayDriftPerHz(c.geometry.clutterSamples,c.temporalCarrierHz());
 p.beamCount=c.fusion.mode==resident::FusionMode::noncoherent?0:c.fusion.beams;
 if(c.bearing.enabled){p.bearingMethod=uint32_t(c.bearing.method);
  p.bearingReferenceAnchor=uint32_t(c.bearing.referenceAnchor);p.bearingScanBeams=c.bearing.scanBeams;
  p.bearingCandidatePeaks=c.bearing.candidatePeaks;p.bearingGuardRadius=c.bearing.guardRadius;
  p.bearingTrainingRadius=c.bearing.trainingRadius;p.bearingDiagonalLoading=float(c.bearing.diagonalLoading);
  p.bearingChannelMapping=c.bearing.channelMapping;p.bearingManifoldResponses=c.bearing.manifoldResponses;}
 if(p.beamCount){
  const double pi=std::acos(-1.0),elements=double(c.surveillanceChannels.size());
  const double aperture=2*c.fusion.radiusM*std::sin(pi*std::floor(elements/2)/elements);
  const double halfWidth=std::min(90.0,.443*(299792458.0/c.fusion.frequencyHz)/aperture*180.0/pi);
  const double fineStep=360.0/double(p.bearingScanBeams?p.bearingScanBeams:p.beamCount*4u);
  p.bearingExclusionBins=std::max(1u,uint32_t(std::floor(halfWidth/fineStep)));
 }
 p.delayAxis=c.delayAxis;
 p.dopplerAxis=c.dopplerAxis;
 p.epoch=c.epoch;
 const auto&t=c.tracker;
 v.tracker={t.enabled,t.capacity,t.m,t.n,t.nDelete,
  t.initiationMode==resident::TrackerInitiationMode::adaptiveGate,
  t.cpi,t.maxAccInit,t.rangeRes,t.lambda,t.minInitiationSnrDb,t.stationaryClutter,
  t.stationaryPersistenceCpis,t.stationaryMaxDopplerHz,
  t.normalizedInnovationGate,c.epoch,
  bool(c.presence&resident::bit(resident::Section::causalTrace))};
 return v;
}
#include "../../../core/ProducerGuidedScatterShader.h"
#include "../../../core/ProducerGuidedScatter.private.h"
#include "../../../core/ResidentGuidedConsumer.private.h"
#include "../../../core/CafRingTileProof.private.h"
#include "../../../core/CafRingService.private.h"
#include "../../../core/ResidentNativeGuidedShader.h"
#include "../../../core/ResidentNativeGuided.private.h"
#include "../../../core/ResidentCoherentRoute.private.h"
#include "../../../core/ResidentWidebandIngress.private.h"
struct SharedInputSession {
 std::shared_ptr<Context> context;
 const wideband_gpu::Config acquisition;
 std::vector<std::optional<resident::Config>> lanes;
 std::vector<bool> detached;
 std::vector<std::vector<uint32_t>> inputOrder;
 std::vector<ResidentFramePipeline*> lanePipelines;
 std::vector<size_t> laneTrackerWords;
 std::unique_ptr<ResidentWidebandIngress> ingress;
 std::shared_ptr<SharedLanePool> sharedPool;
 std::shared_ptr<SharedCoherentScratch> sharedCoherent;
 AllocationExit released{};
 bool warmed=false;
 SharedInputSession(std::shared_ptr<Context> c,wideband_gpu::Config f)
  :context(std::move(c)),acquisition(std::move(f)),lanes(acquisition.lanes.size()),detached(lanes.size()),
   inputOrder(lanes.size()),lanePipelines(lanes.size(),nullptr),laneTrackerWords(lanes.size(),0),
   sharedPool(std::make_shared<SharedLanePool>()),sharedCoherent(std::make_shared<SharedCoherentScratch>()){
  sharedPool->minTransientScratchBytes=wideband_stage::VulkanWideband::rawStorageBytes(acquisition,*context);
  context->releaseEvidence=&released;
 }
 ~SharedInputSession(){if(context)context->releaseEvidence=nullptr;}
 void warmUp(){
  if(warmed||!ingress||ingress->liveInputStarted()||lanes.empty())return;
  uint64_t commonEpoch=UINT64_MAX;
  uint64_t maxSpan=0;
  for(size_t i=0;i<lanes.size();++i){
   if(!lanes[i]||detached[i]||!lanePipelines[i])return;
   const uint64_t ep=lanes[i]->coherent.sourceEpoch;
   if(i==0)commonEpoch=ep;
   else if(ep!=commonEpoch)return;
   maxSpan=std::max(maxSpan,lanes[i]->coherent.sourceSamplesPerCpi);
  }
  if(!maxSpan||!acquisition.channels||!acquisition.maxInputSamples)return;
  const uint64_t warmupEpoch=(commonEpoch!=UINT64_MAX)?commonEpoch:0ULL;
  const auto started=std::chrono::steady_clock::now();
  const uint32_t warmupFrames=(context->candidate.properties.deviceType==VK_PHYSICAL_DEVICE_TYPE_CPU)?1u:2u;
  const uint32_t chCount=acquisition.channels;
  const uint32_t chunkCap=std::min<uint32_t>(acquisition.maxInputSamples,1048576u);
  std::vector<std::vector<std::complex<float>>> rawBufs(chCount,std::vector<std::complex<float>>(chunkCap));
  std::vector<const std::complex<float>*> rawPtrs(chCount);
  uint32_t rng=0x5657574du;
  auto nextFloat=[&]() -> float {
   rng^=rng<<13; rng^=rng>>17; rng^=rng<<5;
   return (float(rng&0xffffu)/32768.0f)-1.0f;
  };
  for(uint32_t k=0;k<chunkCap;++k){
   const std::complex<float> ref(0.5f*nextFloat(),0.5f*nextFloat());
   rawBufs[0][k]=ref;
   for(uint32_t ch=1;ch<chCount;++ch)
    rawBufs[ch][k]=0.35f*ref+std::complex<float>(0.1f*nextFloat(),0.1f*nextFloat());
  }
  for(uint32_t ch=0;ch<chCount;++ch)rawPtrs[ch]=rawBufs[ch].data();
  // Hoist non-canonical host readback scratch outside the warmup frame loop.
  size_t maxSpec=0,maxMaps=0,maxFusedReal=0,maxFused=0,maxSel=0,maxDisp=0,maxDet=0,maxTrk=0;
  for(size_t i=0;i<lanes.size();++i){
   const auto& cfg=*lanes[i];
   if(cfg.coherent.enabled)continue;
   const auto& pipe=*lanePipelines[i];
   const auto& g=cfg.geometry;
   const size_t cells=size_t(g.doppler)*g.delays;
   maxSpec=std::max(maxSpec,size_t(cfg.spectrumBins));
   maxMaps=std::max(maxMaps,cells*g.channels);
   if(cfg.realOnlyFused)maxFusedReal=std::max(maxFusedReal,cells);
   else maxFused=std::max(maxFused,cells);
   if(pipe.config_.selectedComplex)maxSel=std::max(maxSel,cells);
   if(pipe.work_->postprocessStage&&!cfg.omitDisplay)maxDisp=std::max(maxDisp,cells);
   if(pipe.work_->postprocessStage&&cfg.detector.enabled)maxDet=std::max(maxDet,cells);
   if(pipe.tracker_)maxTrk=std::max(maxTrk,laneTrackerWords[i]);
  }
  std::vector<std::complex<double>> spec(maxSpec);
  std::vector<double> specDb(maxSpec);
  std::vector<std::complex<float>> maps(maxMaps);
  std::vector<double> fusedReal(maxFusedReal);
  std::vector<std::complex<double>> fused(maxFused);
  std::vector<std::complex<double>> selectedComplex(maxSel);
  std::vector<double> display(maxDisp);
  std::vector<PostprocessDetection> detections(maxDet);
  std::vector<uint32_t> trackerBank(maxTrk);
  std::vector<bool> skipLane(lanes.size(),false);
  uint64_t pushed=0;
  auto cleanup=[&](bool markClean){
   for(size_t i=0;i<lanes.size();++i){
    if(auto* pipe=lanePipelines[i]){
     if(pipe->poisoned_)continue;
     if(pipe->tracker_&&pipe->tracker_->pending())pipe->tracker_->abort(pipe->tracker_->preparedToken());
     pipe->abortClutterGuard();
     pipe->reset();
     pipe->resetInput();
     pipe->generation_=0;
     pipe->work_->clutter->setGeneration(0);
    }
   }
   if(!ingress->poisoned())ingress->reset();
   context->diagnostics.reset();
   if(markClean)warmed=true;
  };
  try{
   for(uint32_t frame=0;frame<warmupFrames;++frame){
    const uint64_t targetEnd=uint64_t(frame+1u)*maxSpan;
    while(pushed<targetEnd){
     const uint32_t n=uint32_t(std::min<uint64_t>(chunkCap,targetEnd-pushed));
     wideband_gpu::Backend::InputView view{rawPtrs,n};
     ingress->pushWarmupRaw(view,pushed,warmupEpoch);
     pushed+=n;
    }
    for(size_t i=0;i<lanes.size();++i){
     if(skipLane[i])continue;
     const auto& cfg=*lanes[i];
     auto& pipe=*lanePipelines[i];
     const uint64_t span=cfg.coherent.sourceSamplesPerCpi;
     const uint64_t dec=std::max<uint64_t>(1u,ingress->config().lanes[i].decimation);
     const uint64_t endSample=pushed-(pushed%dec);
     if(endSample<span)continue;
     const uint64_t firstSample=endSample-span;
     const integration::matched_cfar::FrameStamp stamp{
      warmupEpoch,uint64_t(frame+1u),firstSample,endSample,
      uint64_t(frame+1u),cfg.coherent.sourcePlan,uint32_t(i),1u,0u};
     pipe.generation_=frame;
     pipe.work_->clutter->setGeneration(frame);
     if(cfg.coherent.enabled){
      if(!ingress->prepareLane(i,pipe,stamp)){
       if(!pipe.poisoned_){pipe.resetInput();pipe.generation_=0;pipe.work_->clutter->setGeneration(0);}
       skipLane[i]=true;
       continue;
      }
      ResidentFramePipeline::CanonicalEndpoint ep{};
      ep.stamp=stamp;
      ep.available=frame+1u;
      for(uint32_t k=0;k<=frame&&k<8u;++k)ep.newestFirst[k]=uint64_t(frame+1u-k);
      ep.trackerTimestamp=1000u+uint64_t(frame)*500u;
      ep.consumedSequence=uint64_t(frame+1u);
      ResidentFramePipeline::CanonicalProducts products;
      if(pipe.finishCanonicalRadar(ep,products)){
       if(pipe.tracker_&&pipe.tracker_->pending())pipe.commitTracker(products.tracker.token);
      }else{
       if(!pipe.poisoned_){pipe.resetInput();pipe.generation_=0;pipe.work_->clutter->setGeneration(0);}
       skipLane[i]=true;
      }
     }else{
      ReferenceCheckpoint refCp{};
      ReferenceOutputs refOut{&refCp,spec.data(),cfg.spectrumBins,specDb.data(),cfg.spectrumBins,nullptr,0};
      if(!ingress->prepareNonCanonicalLane(i,pipe,stamp,refOut))continue;
      const auto& g=cfg.geometry;
      const size_t cells=size_t(g.doppler)*g.delays;
      PostprocessMetrics pm{};
      TrackerResult trkRes{};
      ResidentFrameOutputs out{};
      out.maps=maps.data();out.mapCount=cells*g.channels;
      if(cfg.realOnlyFused){out.fusedReal=fusedReal.data();out.fusedRealCount=cells;}
      else{out.fused=fused.data();out.fusedCount=cells;}
      if(pipe.config_.selectedComplex){out.selectedComplex=selectedComplex.data();out.selectedComplexCount=cells;}
      if(pipe.work_->postprocessStage){
       out.postprocess.metrics=&pm;
       if(!cfg.omitDisplay){out.postprocess.display=display.data();out.postprocess.displayCount=cells;}
       if(cfg.detector.enabled){out.postprocess.detections=detections.data();out.postprocess.detectionCapacity=cells;}
      }
      if(pipe.tracker_){
       out.tracker={trackerBank.data(),laneTrackerWords[i],&trkRes};
       out.trackerTimestamp=1000u+uint64_t(frame)*500u;
       out.consumedInputSequence=uint64_t(frame+1u);
      }
      if(pipe.finishResidentRadar(out)){
       if(pipe.tracker_&&pipe.tracker_->pending())pipe.commitTracker(trkRes.token);
      }
      pipe.abortClutterGuard();
     }
    }
   }
  }catch(const ClutterRejected&){
  }catch(const std::domain_error&){
  }catch(...){
   cleanup(false);
   throw;
  }
  if(ingress->poisoned()){
   cleanup(false);
   throw std::logic_error("Shared-source GPU warmup poisoned wideband ingress");
  }
  for(size_t i=0;i<lanes.size();++i){
   if(lanePipelines[i]&&lanePipelines[i]->poisoned_){
    cleanup(false);
    throw std::logic_error("Shared-source GPU warmup poisoned a lane pipeline");
   }
  }
  cleanup(true);
  const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
  std::fprintf(stderr,"[Startup] shared-source GPU warmup complete lanes=%zu frames=%u elapsed_ms=%.1f publish=0\n",
   lanes.size(),warmupFrames,ms);
 }
 ResidentWidebandIngress& initialize(){
  if(!context)throw std::logic_error("Shared source has closed");
  if(!ingress){
   std::vector<resident::Config> radar;radar.reserve(lanes.size());
   for(size_t i=0;i<lanes.size();++i){
    if(!lanes[i]||detached[i])throw std::logic_error("Shared source needs every configured radar lane");
    radar.push_back(*lanes[i]);
   }
   auto sharedRaw=sharedPool->minTransientScratchBytes?sharedPool->getTransientScratch(*context,sharedPool->minTransientScratchBytes):std::shared_ptr<Buffer>{};
   ingress=std::make_unique<ResidentWidebandIngress>(context,acquisition,radar,std::move(sharedRaw));
   for(size_t i=0;i<inputOrder.size();++i)
    if(!inputOrder[i].empty())ingress->bindLaneInputOrder(i,inputOrder[i]);
   for(size_t i=0;i<lanePipelines.size();++i)
    if(lanePipelines[i])ingress->prepareLaneOutput(i,lanePipelines[i]->work_->radarInput());
   warmUp();
  }
  return *ingress;
 }
};
class ResidentModule final:public resident::Backend,public integration::caf_ring_trial::CausalService {
 const resident::Config config_;
 const resident::Mapping map_;
 const ResidentFrameConfig private_;
 resident::Hash imageHash_{},configHash_{};
 AllocationExit exit_{};
 std::shared_ptr<SharedInputSession> source_;
 std::unique_ptr<ResidentFramePipeline> pipeline_;
 // Destroy optional GPU allocations before their owning pipeline/context.
 std::unique_ptr<CafRingTileProof> cafRing_;
 bool cafRingRefused_=false;
 std::array<uint64_t,8> sourceSequences_{};
 uint32_t sourceCount_=0;
 resident::Frame lastSource_{};
 uint64_t sourceHop_=0;
 static integration::matched_cfar::FrameStamp sourceStamp(const resident::Frame& f){
  return {f.source.epoch,f.consumedSequence,f.source.firstSample,f.source.endSample,
    f.logicalId,f.source.plan,f.source.lane,1,0};
 }
 void checkSource(const resident::Frame& f)const{
  resident::validateSource(config_,f);
  if(!sourceCount_)return;
  rw::require(f.logicalId>lastSource_.logicalId&&f.consumedSequence>lastSource_.consumedSequence&&
    f.consumedSequence-lastSource_.consumedSequence==1&&f.source.epoch==lastSource_.source.epoch&&
    f.source.firstSample>lastSource_.source.firstSample,
    "Fixed publication capture continuity changed");
  const auto hop=f.source.firstSample-lastSource_.source.firstSample;
  rw::require(!sourceHop_||sourceHop_==hop,"Fixed publication capture hop changed");
  if(!sourceHop_&&config_.coherent.cpiHopSeconds>0){
   const double expected=config_.coherent.cpiHopSeconds*config_.coherent.captureSampleRateHz;
   rw::require(expected>=1&&expected<double(INT64_MAX)&&std::abs(expected-std::round(expected))<=1e-9&&
     uint64_t(std::llround(expected))==hop,"Fixed publication capture hop differs from interval plan");
  }
 }
 void acceptSource(const resident::Frame& f){
  if(sourceCount_)sourceHop_=f.source.firstSample-lastSource_.source.firstSample;
  std::move_backward(sourceSequences_.begin(),sourceSequences_.end()-1,sourceSequences_.end());
  sourceSequences_[0]=f.consumedSequence;sourceCount_=std::min(8u,sourceCount_+1);lastSource_=f;
 }
 void writeWords(Section section,const std::vector<uint32_t>& words){
  auto dest=map_.bytes(section);
  rw::require(words.size()<=dest.size/sizeof(uint32_t),"Canonical result exceeds allocated prefix");
  std::memcpy(dest.data,words.data(),words.size()*sizeof(uint32_t));
 }
#if defined(__linux__)
 std::unique_ptr<CafRingService> cafService_;
 uint64_t cafCommitted_=0;
 caf_local::Nonce cafOwner_{};
#endif
 void serveUntilControlReadable(int fd)override{
#if defined(__linux__)
   if(cafRing_ && cafService_)cafService_->service(fd,*cafRing_,config_.epoch,cafCommitted_,cafOwner_,prepared_);
#else
   (void)fd;
#endif
 }
 void observeCafRing(const Packet& p){
#if defined(__linux__)
   const char* dir=std::getenv("VECTORWARP_CAF_RING_REQUEST");
   if(!dir || !*dir || cafRingRefused_ || p.frame.consumedSequence<1 || p.frame.consumedSequence>20 ||
      config_.geometry.channels!=5 || config_.geometry.doppler!=601 || config_.geometry.delays!=511) return;
   try {
     if(!cafRing_) {
       ::blah2::caf_source_hash::Function sourceHash=nullptr;
#ifdef VECTORWARP_BIND_CAF_SOURCE_EVP
       if(integration::caf_ring_trial::requestSourceEvp())sourceHash=&::blah2::caf_source_hash::compute;
#endif
       cafRing_=std::make_unique<CafRingTileProof>(pipeline_->context_,sourceHash);
     }
     const auto ordinary=map_.read(Section::maps);
     cafRing_->observe(config_.epoch,p.frame.consumedSequence,*pipeline_->doppler_,ordinary.data,ordinary.size);
     cafCommitted_=p.frame.consumedSequence;cafOwner_=p.session;
     if(!cafService_)cafService_=std::make_unique<CafRingService>(dir);
   } catch(const CafRingSubmissionFailure&){throw;}
   catch(const std::exception& e){
     cafRingRefused_=true;cafService_.reset();cafRing_.reset();
     std::fprintf(stderr,"caf_ring_refused seq=%llu reason=%s\n",(unsigned long long)p.frame.consumedSequence,e.what());
   }
#else
   (void)p;
#endif
 }
 ReferenceCheckpoint reference_{};
 PostprocessMetrics metrics_{};
 TrackerResult trackerResult_{};
 uint64_t outputPresence_=0;
 uint32_t committedSlot_=0,preparedSlot_=1;
 uint64_t event_=0;
 uint64_t snapshotGeneration_=0;
 uint32_t snapshotCount_=0;
 bool committed_=false,ready_=false,prepared_=false;
 resident::Token token_{};
 static Bytes sub(Bytes b,size_t offset,size_t size){rw::require(offset<=b.size&&size<=b.size-offset,"Resident evidence slice overflow");
 return {b.data+offset,size};}
 template<class T>T* pointer(Section section){if(!(outputPresence_&resident::bit(section)))return nullptr;
 return reinterpret_cast<T*>(map_.bytes(section).data);}
 template<class T>size_t count(Section section){if(!(outputPresence_&resident::bit(section)))return 0;
 return map_.bytes(section).size/sizeof(T);}
 template<class T,size_t N>static void words(rw::Writer& w,size_t at,const std::array<T,N>& s){for(size_t i=0;i<N;++i)w.u32(at+4*i,uint32_t(s[i]));}
 static void times(rw::Writer& w,size_t at,const gpu_native::Timestamps& t,uint32_t first,uint32_t n){for(uint32_t i=0;i<n;++i)w.f64(at+8*i,t.observed(first+i));}
 void allocation(Bytes output){rw::Writer w{output};
 w.zero();
 const auto& context=pipeline_->context_;
 const auto properties=memoryProperties(context.candidate.physical);
 rw::require(properties.heaps.size()<=16&&properties.types.size()<=32,"Resident physical memory table overflow");
  std::lock_guard<std::mutex> lock(allocationsMutex);
  const auto& state=deviceAllocations.at(context.device);
  std::array<uint64_t,16> used{};
  for(const auto& a:state.allocations){rw::require(a.second.type<properties.types.size(),"Resident allocation type unknown");
  const auto heap=properties.types[a.second.type].heap;
  rw::require(heap<properties.heaps.size(),"Resident allocation heap unknown");
  used[heap]=rw::add(used[heap],a.second.bytes);}
  const auto& b=state.budget;
  rw::require(b.used()<=b.peak()&&b.peak()<=b.limit(),"Resident allocator global invariant");
  w.u32(0,1);
  w.u32(4,832);
  w.u32(8,1);
  w.u32(12,uint32_t(properties.heaps.size()));
  w.u32(16,uint32_t(properties.types.size()));
  w.u64(24,b.limit());
  w.u64(32,b.used());
  w.u64(40,b.peak());
  w.u64(48,state.allocations.size());
  uint64_t sum=0;
  for(size_t i=0;i<properties.heaps.size();++i){const auto& h=properties.heaps[i];
  const auto limit=b.heapLimit(uint32_t(i));
  rw::require(used[i]<=limit,"Resident heap budget invariant");
  sum=rw::add(sum,used[i]);
  size_t a=64+32*i;
  w.u64(a,h.bytes);
  w.u64(a+8,limit);
  w.u64(a+16,used[i]);
  w.u32(a+24,h.device);}
  rw::require(sum==b.used(),"Resident heap/global accounting differs");
  for(size_t i=0;i<properties.types.size();++i){w.u32(576+8*i,properties.types[i].flags);
  w.u32(580+8*i,properties.types[i].heap);}
 }
 void device(){auto bytes=map_.bytes(Section::device);
 rw::Writer w{bytes};
 w.zero();
 const auto& c=pipeline_->context_;
 const auto& p=c.candidate.properties;
 const auto& l=p.limits;
 const auto memory=memoryProperties(c.candidate.physical);
 rw::require(c.candidate.info.id.size()<96&&std::strlen(p.deviceName)<256,"Resident identity string overflow");
  const uint32_t values[]={1,512,p.vendorID,p.deviceID,p.driverVersion,p.apiVersion,uint32_t(p.deviceType),c.candidate.queue,c.timestampValidBits};
  for(size_t i=0;i<9;++i)w.u32(4*i,values[i]);
  uint32_t period;
  std::memcpy(&period,&l.timestampPeriod,4);
  w.u32(36,period);
  w.u32(40,(c.supportedFeatures.shaderFloat64?1u:0u)|(c.supportedFeatures.shaderInt64?2u:0u));
  w.u32(44,1);
  w.u32(48,uint32_t(memory.heaps.size()));
  w.u32(52,uint32_t(memory.types.size()));
  {std::lock_guard<std::mutex> lock(allocationsMutex);
   w.u64(56,deviceAllocations.at(c.device).budget.deviceLimit());}
  w.u64(64,l.maxStorageBufferRange);
  w.u32(72,l.maxComputeSharedMemorySize);
  w.u32(76,l.maxComputeWorkGroupInvocations);
  for(uint32_t i=0;i<3;++i){w.u32(80+4*i,l.maxComputeWorkGroupSize[i]);
  w.u32(92+4*i,l.maxComputeWorkGroupCount[i]);}w.u32(104,l.maxPerStageDescriptorStorageBuffers);
  w.u32(108,l.maxDescriptorSetStorageBuffers);
  w.u64(112,l.nonCoherentAtomSize);
  w.u64(120,c.candidate.info.memoryBytes);
  w.copy(128,c.identity.deviceUUID,16);
  w.copy(144,c.identity.driverUUID,16);
  w.copy(160,c.candidate.info.id.data(),c.candidate.info.id.size());
  w.copy(256,p.deviceName,std::strlen(p.deviceName));
 }
 void header(Bytes bytes,const Packet& p,resident::Phase phase,uint32_t computed,uint64_t blocks){rw::Writer w{bytes};
 w.zero();
 w.u32(0,1);
 w.u32(4,uint32_t(bytes.size));
 w.u32(8,uint32_t(phase));
 w.u64(16,p.session[0]);
 w.u64(24,p.session[1]);
 w.u64(32,p.requestId);
 w.u64(40,p.frame.logicalId);
 w.u64(48,p.epoch);
 w.u64(56,p.frame.consumedSequence);
 w.u64(64,p.frame.signalTimestampMs);
 w.u64(72,pipeline_->work_->clutter->generation_);
 w.u64(80,pipeline_->generation_);
 w.u32(88,config_.stages());
 w.u32(92,computed);
 w.u64(96,blocks);
 w.u64(104,outputPresence_);
 w.u32(112,phase==resident::Phase::prepared?pipeline_->work_->clutter->completedBatches_:0);
 w.u32(116,pipeline_->batchCapacity());
 w.copy(128,configHash_.data(),32);
 w.copy(160,imageHash_.data(),32);
 w.copy(192,re::schemaHash,32);
 w.copy(224,pipeline_->context_.identity.deviceUUID,16);
 w.copy(240,pipeline_->context_.identity.driverUUID,16);}
 uint64_t proofMask()const{uint64_t mask=(uint64_t(1)<<31)-1;
 if(!config_.detector.enabled)mask&=~(((uint64_t(1)<<4)-1)<<14);
 if(!config_.tracker.enabled)mask&=~(((uint64_t(1)<<5)-1)<<18);
 return mask;}
 void cpu(Bytes bytes){rw::Writer w{bytes};
 w.zero();
 const uint64_t required=proofMask();
 w.u64(0,required);
 w.u64(8,(uint64_t(1)<<6)|(uint64_t(1)<<7)|(uint64_t(1)<<26)|(uint64_t(1)<<28)|(uint64_t(1)<<29));
 w.u64(16,required);
  // These are sealed call-graph/deleted-method proofs, not fake runtime counters.
  w.u64(24,0);
 }
 void referenceCheckpoint(const Packet& p){rw::Writer w{map_.bytes(Section::referenceCheckpoint)};
 w.zero();
 w.u32(0,1);
 w.u32(4,256);
 w.u64(8,config_.epoch);
 w.u64(16,p.frame.logicalId);
 w.u64(24,reference_.samples);
 w.u64(32,reference_.channels);
 w.u64(40,reference_.frames);
 w.u64(48,reference_.updates);
 w.u64(56,reference_.weightCount);
 for(size_t i=0;i<8;++i){w.f64(64+16*i,reference_.weights[i].real());
 w.f64(72+16*i,reference_.weights[i].imag());}w.f64(192,reference_.coherentFraction);
 w.f64(200,reference_.coherentGainDb);
 w.f64(208,reference_.scale);}
 void readyEvidence(const Packet& p){auto bytes=map_.bytes(Section::readyEvidence);
 header(bytes,p,resident::Phase::referenceReady,48,127);
 allocation(sub(bytes,re::ready::allocation,832));
 cpu(sub(bytes,re::ready::cpuProof,288));
 rw::Writer w{bytes};
 const auto& stage=*pipeline_->work_->referenceStage;
 words(w,re::ready::referenceStatus,stage.evidenceStatus());
 words(w,re::ready::residentStatus,pipeline_->readyEvidence_);
 w.u64(re::ready::times,15);
 times(w,re::ready::times+16,stage.evidenceTimes(),0,3);
 w.f64(re::ready::times+40,pipeline_->work_->timestamps->observed(0));
 const auto shape=gpu_reference::validate(private_.reference,config_.geometry.clutterSamples,config_.inputChannels,config_.sampleRate,gpu_native::workBytes(config_.geometry.clutterBins));
 const uint32_t v[]={config_.geometry.clutterSamples,config_.inputChannels,uint32_t(config_.reference.channels.size()),uint32_t(config_.reference.mode),config_.reference.analysisSamples,config_.reference.analysisInterval,config_.reference.powerIterations,shape.bins,shape.decimation,shape.folded?1u:0u,shape.transform,shape.stride,shape.observations,shape.chunks,config_.correlation,config_.geometry.doppler};
 for(size_t i=0;i<16;++i)w.u32(re::ready::shape+4*i,v[i]);
 const auto anchor=stage.anchorEvidence();
 if(anchor.computed) {
   constexpr auto i=re::ready::anchor;
   w.u32(i,0x504c5431);w.u32(i+4,64);w.u64(i+8,p.frame.logicalId);w.u64(i+16,p.frame.consumedSequence);
   w.u32(i+24,anchor.anchorChannel);w.u32(i+28,(anchor.pilot?1u:0u)|(anchor.gauge?2u:0u));
   if(anchor.pilot){w.f64(i+32,anchor.pilot->real());w.f64(i+40,anchor.pilot->imag());}
   if(anchor.gauge){w.f64(i+48,anchor.gauge->real());w.f64(i+56,anchor.gauge->imag());}
 }
 if(config_.fusion.mode==resident::FusionMode::noiseWhitenedRegularPolygon) {
   constexpr auto i=re::ready::whitening;
   const uint32_t channels=config_.geometry.channels;
   const bool valid=reference_.covarianceValid;
   const auto scales=blah2::resident_fusion::whiteningScales(
     reference_.covariance.data(),reference_.weights.data(),channels,
     private_.reference.diagonalLoading,valid);
   w.u32(i,0x57485431);w.u32(i+4,uint32_t(re::ready::whiteningBytes));
   w.u32(i+8,channels);w.u32(i+12,valid?1u:0u);
   for(size_t c=0;c<8;++c)w.f64(i+16+8*c,scales[c]);
 }
 }
 void hostEvidence(Bytes bytes){rw::Writer w{bytes};
 pipeline_->hostTiming_.exportData([&](uint64_t generation,uint64_t begin,uint64_t end,const auto& entries,uint32_t n,const auto& submissions,uint32_t ns,const auto& contexts,uint32_t nc,bool configured){
  const size_t at=re::prepared::hostSummary;uint64_t covered=0;for(uint32_t i=0;i<n;++i)if(entries[i].parent==UINT32_MAX)covered=rw::add(covered,entries[i].end-entries[i].begin);rw::require(covered<=end-begin,"Resident host envelope inconsistent");w.u32(at,1);w.u32(at+4,128);w.u64(at+8,generation);w.u64(at+16,begin);w.u64(at+24,end);w.u64(at+32,covered);w.u64(at+40,end-begin-covered);w.u32(at+48,n);w.u32(at+52,2048);w.u32(at+56,ns);w.u32(at+60,re::prepared::submitCapacity);w.u32(at+64,nc);w.u32(at+68,1);w.u32(at+72,5);w.u32(at+76,configured?(nc&&contexts[0].supported?1:2):0);w.f64(at+80,pipeline_->evidenceHostResultMs_);
  for(uint32_t i=0;i<n;++i){const auto& e=entries[i];uint16_t label=0;for(uint16_t j=1;j<26;++j)if(std::strcmp(e.label,re::labels[j])==0){label=j;break;}rw::require((label&&e.parent<2048)||(label&&e.parent==UINT32_MAX),"Resident host evidence dictionary/parent invalid");const size_t a=re::prepared::hostIntervals+24*i;w.u32(a,uint32_t(label)|(uint32_t(e.parent==UINT32_MAX?65535:e.parent)<<16));w.u32(a+4,e.tag);w.u64(a+8,e.begin-begin);w.u64(a+16,e.end-begin);}
  for(uint32_t i=0;i<ns;++i){const auto& x=submissions[i];const auto& d=x.delta;const size_t a=re::prepared::submitThreads+64*i;w.u32(a,x.interval|(uint32_t(gpu_host::ThreadSample::supported())<<16)|(uint32_t(d.valid)<<24));const uint64_t values[]={d.cpu,d.user,d.system,d.minorFaults,d.majorFaults,d.voluntary,d.involuntary};for(size_t j=0;j<7;++j)w.u64(a+8+8*j,values[j]);}
  if(nc){const auto& x=contexts[0];const size_t a=re::prepared::submitContext;w.u32(a,x.interval);w.u32(a+4,x.supported);w.u32(a+8,uint32_t(x.schedulerEnabled));w.u32(a+12,uint32_t(x.schedulerFlagError));auto snapshot=[&](size_t o,const auto& s){w.u64(o,s.beginNs);w.u64(o+8,s.endNs);for(size_t i=0;i<3;++i)w.u64(o+16+8*i,s.scheduler[i]);for(size_t i=0;i<2;++i)w.u64(o+40+8*i,s.process[i]);for(size_t i=0;i<6;++i)w.u64(o+56+8*i,s.cgroup[i]);w.u32(o+104,uint32_t(s.schedulerError));w.u32(o+108,uint32_t(s.processError));w.u32(o+112,uint32_t(s.cgroupError));};snapshot(a+16,x.before);snapshot(a+136,x.after);}
 });}
 void preparedEvidence(const Packet& p){auto bytes=map_.bytes(Section::preparedEvidence);
 if(config_.coherent.enabled){
  header(bytes,p,resident::Phase::prepared,config_.stages(),re::prepared::fixedBlocks);
  allocation(sub(bytes,re::prepared::allocation,832));
  rw::Writer w{bytes};
  w.u64(re::prepared::fixedIqBytes,pipeline_->capturedCount_*16);
  rw::require(!pipeline_->context_.strictSignalInterval,"Strict source receipt escaped before the final tracking fence");
  words(w,re::prepared::trackerPreparedStatus,pipeline_->tracker_->evidencePrepared());
  rw::writeTrackerDiagnostics(w,re::prepared::trackerDiagnostics,trackerResult_.diagnostics);
  hostEvidence(bytes);return;
 }
 header(bytes,p,resident::Phase::prepared,config_.stages(),((uint64_t(1)<<12)-1)&~(config_.tracker.enabled?0ULL:(1ULL<<6)));
 allocation(sub(bytes,re::prepared::allocation,832));
 cpu(sub(bytes,re::prepared::cpuProof,288));
 rw::Writer w{bytes};
 const auto& c=*pipeline_->work_->clutter;
 size_t a=re::prepared::nativeReference;
 w.u64(a,c.generation_);
 const uint32_t shape[]={c.samples_,c.bins_,c.native_->fft(),c.native_->hop(),c.native_->blocks(),c.channels_};
 for(size_t i=0;i<6;++i)w.u32(a+8+4*i,shape[i]);
 words(w,a+32,c.referenceEvidence_);
 times(w,a+96,*c.timestamps_,0,3);
 words(w,re::prepared::residentFinalStatus,pipeline_->finalEvidence_);
 words(w,re::prepared::postprocessStatus,pipeline_->work_->postprocessStage->evidenceStatus());
 if(config_.tracker.enabled){words(w,re::prepared::trackerPreparedStatus,pipeline_->tracker_->evidencePrepared());
  rw::writeTrackerDiagnostics(w,re::prepared::trackerDiagnostics,trackerResult_.diagnostics);}
  uint64_t mask=3|(uint64_t(1)<<2)|(config_.omitDisplay?0ULL:(uint64_t(1)<<7));
  if(config_.detector.enabled)mask|=uint64_t(15)<<3;
  if(config_.tracker.enabled)mask|=uint64_t(63)<<8;
  w.u64(re::prepared::times,mask);
  times(w,re::prepared::times+16,*pipeline_->work_->timestamps,3,2);
  const auto& post=pipeline_->work_->postprocessStage->evidenceTimes();
  w.f64(re::prepared::times+32,post.observed(0));
  if(!config_.omitDisplay)w.f64(re::prepared::times+72,post.observed(5));
  if(config_.detector.enabled)times(w,re::prepared::times+40,post,1,4);
  if(config_.tracker.enabled)times(w,re::prepared::times+80,pipeline_->tracker_->evidenceTimes(),0,6);
  for(uint32_t i=0;i<c.completedBatches_;++i){const auto& b=c.batchEvidence_[i];
  const auto& r=pipeline_->batchEvidence_[i];
  a=re::prepared::nativeBatches+256*i;
  w.u64(a,c.generation_);
  w.u32(a+8,b.first);
  w.u32(a+12,b.active);
  w.u32(a+16,c.channels_);
  words(w,a+24,b.status);
  words(w,a+88,r.status);
  for(size_t j=0;j<9;++j)w.f64(a+152+8*j,b.times[j]);
  w.f64(a+224,r.packMs);
  w.f64(a+232,r.subtractMs);
  w.f64(a+240,b.hostMs);}hostEvidence(bytes);
  if(rw::Reader{{bytes.data,bytes.size}}.u32(re::prepared::hostSummary+64))w.u64(96,rw::Reader{{bytes.data,bytes.size}}.u64(96)|(1ULL<<12));
 }
 void control(const Packet& p,resident::Phase phase,uint64_t valid=0,uint32_t capture=0,bool idempotent=false){rw::Writer w{map_.bytes(Section::controlEvidence)};
 w.zero();
 rw::require(event_!=UINT64_MAX,"Resident control evidence sequence exhausted");
 w.u32(0,1);
 w.u32(4,512);
 w.u32(8,uint32_t(phase));
 w.u64(16,p.session[0]);
 w.u64(24,p.session[1]);
 const uint64_t fields[]={p.requestId,p.frame.logicalId,p.epoch,p.frame.consumedSequence,p.tracker.transaction,p.tracker.generation,p.tracker.consumedSequence,p.tracker.epoch};
 for(size_t i=0;i<8;++i)w.u64(32+8*i,fields[i]);
 w.u64(96,valid|32);
 w.u64(104,++event_);
 // Initialization/reset ACK binds the loaded image without consuming IQ.
 w.copy(112,imageHash_.data(),16);
 w.copy(488,imageHash_.data()+16,16);
 if((valid&1)&&pipeline_->tracker_){const auto& status=pipeline_->tracker_->evidenceControl();
  // ABI18 uses the former reserved tail for status words 64/65; all 66
  // words survive without overwriting the timing block at byte 384.
  rw::require(status.size()==66,"Resident tracker control proof shape differs");
  for(size_t i=0;i<status.size();++i)w.u32(i<64?128+4*i:448+4*(i-64),status[i]);}
 if(pipeline_&&pipeline_->tracker_){const auto&t=pipeline_->tracker_->evidenceTimes();
 if(valid&2)w.f64(384,t.observed(6));
 if(valid&4)w.f64(392,t.observed(5));
 if(valid&8)w.f64(400,t.observed(7));
 if(valid&16)w.f64(408,pipeline_->tracker_->evidenceHostCommitMs());}
  AllocationExit state=exit_;
  if(pipeline_){std::lock_guard<std::mutex>lock(allocationsMutex);
  const auto& a=deviceAllocations.at(pipeline_->context_.device);
  state={true,a.budget.deviceUsed(),a.budget.devicePeak(),a.budget.deviceLimit(),
   a.allocations.size()};}rw::require(state.valid&&state.used<=state.peak&&state.peak<=state.limit,"Resident control allocator evidence invalid");
  w.u64(416,state.used);
  w.u64(424,state.peak);
  w.u64(432,state.limit);
  w.u64(440,state.live);
  w.u32(456,2);
  w.u32(460,idempotent);
  w.u32(464,trackerResult_.noOp);
  w.u32(468,committedSlot_);
  w.u32(472,phase==resident::Phase::committed?config_.stages():0);
  w.u32(476,capture);
  if(p.op==resident::Op::resetInput)w.u32(480,3u|(config_.tracker.enabled?4u:0u));
 }
public:
 ResidentModule(std::shared_ptr<Instance> instance,Candidate device,const resident::Config& c,const resident::Mapping& m,std::shared_ptr<SharedInputSession> source={}):config_(c),map_(m),private_(privateConfig(c)),imageHash_(moduleImageHash()),configHash_(rw::configHash(c)),source_(std::move(source)),pipeline_(std::make_unique<ResidentFramePipeline>(std::move(instance),std::move(device),private_,
  c.coherent.enabled?makeResidentCoherentRoute(c,source_?source_->sharedCoherent:nullptr):nullptr,source_?source_->context:nullptr,source_?source_->sharedPool:nullptr)){
 if(config_.coherent.deviceSource!=bool(source_))throw std::invalid_argument("Resident source transport differs from configured capture route");
 if(!source_)pipeline_->context_.releaseEvidence=&exit_;
 else{
  source_->lanePipelines.at(config_.coherent.sourceLane)=pipeline_.get();
  source_->laneTrackerWords.at(config_.coherent.sourceLane)=count<uint32_t>(Section::tracker0);
 }
 outputPresence_=resident::outputPresence(config_.presence,0);
 if(const char* path=std::getenv("BLAH2_GPU_SUBMIT_CONTEXT_CGROUP")){if(!*path)throw std::invalid_argument("Empty resident context probe path");
 pipeline_->configureSubmitContextProbe(path);}}
 void initializeEvidence(const Packet& p)override{device();
 if(!config_.coherent.enabled){const auto& f=pipeline_->spectrumFrequencies();
 rw::require(f.size()==config_.spectrumBins,"Resident frequency count changed");
 std::memcpy(pointer<double>(Section::frequencies),f.data(),f.size()*8);
 reference_=pipeline_->exportReferenceCheckpoint();
 referenceCheckpoint(p);}
 if(config_.tracker.enabled&&!config_.coherent.enabled)pipeline_->copyTrackerCommitted({pointer<uint32_t>(Section::tracker0),count<uint32_t>(Section::tracker0),
  &trackerResult_});
 control(p,resident::Phase::idle,config_.tracker.enabled&&!config_.coherent.enabled?2:0,config_.tracker.enabled&&!config_.coherent.enabled?1:0);}
 bool prepareReference(const Packet& p)override{rw::require(!ready_&&!prepared_,"Resident module already owns a frame");
 outputPresence_=resident::outputPresence(config_.presence,p.diagnosticPresence);
 if(!config_.coherent.enabled)pipeline_->work_->postprocessStage->observeDetector(
  config_.detector.enabled&&bool(p.diagnosticPresence&resident::bit(Section::fullReference)));
 pipeline_->generation_=p.frame.logicalId-1;
 pipeline_->work_->clutter->generation_=p.frame.logicalId-1;
 committed_=false;
 token_={};
 trackerResult_={};
 if(source_){
  checkSource(p.frame);
  if(config_.coherent.enabled){
   ready_=source_->initialize().prepareLane(config_.coherent.sourceLane,*pipeline_,sourceStamp(p.frame));
   return ready_;
  }
  const bool wantFullReference=(p.diagnosticPresence&resident::bit(Section::fullReference))!=0;
  ReferenceOutputs out{&reference_,pointer<std::complex<double>>(Section::spectrum),config_.spectrumBins,pointer<double>(Section::spectrumDb),config_.spectrumBins,
   wantFullReference?pointer<std::complex<double>>(Section::fullReference):nullptr,
   wantFullReference?count<std::complex<double>>(Section::fullReference):0};
  if(!source_->initialize().prepareNonCanonicalLane(config_.coherent.sourceLane,*pipeline_,sourceStamp(p.frame),out))return false;
  referenceCheckpoint(p);
  readyEvidence(p);
  {
   const auto& front=*source_->ingress;
   resident::SourceFrontendReceipt proof{};
   proof.channelCount=front.config().channels;proof.rateHz=front.config().inputRateHz;
   proof.epoch=p.frame.source.epoch;proof.firstSample=p.frame.source.firstSample;proof.endSample=p.frame.source.endSample;
   proof.rawUploadedBytes=front.rawUploadedBytes();proof.rawBlockCount=front.rawBlockCount();
   proof.sourceLastEnd=front.sourceLastEnd();proof.completedLaneMask=front.completedLaneMask();
   proof.decimationOffset=front.decimationOffset(config_.coherent.sourceLane,proof.firstSample);
   resident::writeSourceFrontendAt(map_.bytes(Section::readyEvidence),resident::readySourceEvidenceOffset,proof);
  }
  ready_=true;
  return true;
 }
 const auto* samples=pointer<std::complex<double>>(Section::canonical);
 const auto sampleCount=count<std::complex<double>>(Section::canonical);
 if(config_.coherent.enabled){
  checkSource(p.frame);
  ready_=pipeline_->prepareCanonicalCaptured(samples,sampleCount,sourceStamp(p.frame));
  return ready_;
 }
 const bool wantFullReference=(p.diagnosticPresence&resident::bit(Section::fullReference))!=0;
 ReferenceOutputs out{&reference_,pointer<std::complex<double>>(Section::spectrum),config_.spectrumBins,pointer<double>(Section::spectrumDb),config_.spectrumBins,
  wantFullReference?pointer<std::complex<double>>(Section::fullReference):nullptr,
  wantFullReference?count<std::complex<double>>(Section::fullReference):0};
 if(!pipeline_->prepareCaptured(samples,sampleCount,out))return false;
 referenceCheckpoint(p);
 readyEvidence(p);
 ready_=true;
 return true;}
 bool finishRadar(const Packet& p)override{rw::require(ready_&&!prepared_,"Resident module radar phase invalid");
 ResidentFrameOutputs out;
 out.traceSequence=p.frame.consumedSequence;out.traceLane=p.frame.source.lane;
 out.traceFirst=p.frame.source.firstSample;out.traceEpoch=p.frame.source.epoch;
 const auto requested=[&](Section section){return (p.diagnosticPresence&resident::bit(section))!=0;};
 out.maps=pointer<std::complex<float>>(Section::maps);
 out.mapCount=count<std::complex<float>>(Section::maps);
 if(config_.realOnlyFused){
  out.fused=nullptr;
  out.fusedCount=0;
  out.fusedReal=pointer<double>(Section::fused);
  out.fusedRealCount=count<double>(Section::fused);
 }else{
  out.fused=pointer<std::complex<double>>(Section::fused);
  out.fusedCount=count<std::complex<double>>(Section::fused);
  out.fusedReal=nullptr;
  out.fusedRealCount=0;
 }
 out.selectedComplex=pointer<std::complex<double>>(Section::selectedComplex);
 out.selectedComplexCount=count<std::complex<double>>(Section::selectedComplex);
 out.filtered=requested(Section::filtered)?pointer<std::complex<double>>(Section::filtered):nullptr;
 out.filteredCount=out.filtered?count<std::complex<double>>(Section::filtered):0;
 out.tail=requested(Section::tail)?pointer<std::complex<double>>(Section::tail):nullptr;
 out.tailCount=out.tail?count<std::complex<double>>(Section::tail):0;
 auto& o=out.postprocess;
 o.metrics=&metrics_;
 if(config_.omitDisplay){
  o.display=nullptr;
  o.displayCount=0;
 }else{
  o.display=pointer<double>(Section::display);
  o.displayCount=count<double>(Section::display);
 }
 o.detections=pointer<PostprocessDetection>(Section::detections);
 o.detectionCapacity=count<PostprocessDetection>(Section::detections);
 o.levels=requested(Section::levels)?pointer<double>(Section::levels):nullptr;
 o.levelCount=o.levels?count<double>(Section::levels):0;
 o.unflooredSnr=requested(Section::unflooredSnr)?pointer<double>(Section::unflooredSnr):nullptr;
 o.unflooredSnrCount=o.unflooredSnr?count<double>(Section::unflooredSnr):0;
 o.cfar=requested(Section::cfar)?pointer<PostprocessDetection>(Section::cfar):nullptr;
 o.cfarCapacity=o.cfar?count<PostprocessDetection>(Section::cfar):0;
 o.centroid=requested(Section::centroid)?pointer<PostprocessDetection>(Section::centroid):nullptr;
 o.centroidCapacity=o.centroid?count<PostprocessDetection>(Section::centroid):0;
 o.decisionFlags=pointer<uint32_t>(Section::flags);
 o.decisionFlagCount=count<uint32_t>(Section::flags);
 o.detectionCells=pointer<uint32_t>(Section::detectionCells);
 o.detectionCellCapacity=count<uint32_t>(Section::detectionCells);
  if(config_.tracker.enabled){preparedSlot_=1-committedSlot_;
  const auto slot=preparedSlot_?Section::tracker1:Section::tracker0;
  out.tracker={pointer<uint32_t>(slot),count<uint32_t>(slot),
  &trackerResult_};
  out.trackerTimestamp=p.frame.signalTimestampMs;
  out.consumedInputSequence=p.frame.consumedSequence;}
  uint32_t finalDetectionCount=0;
  canonical_gpu_detections::Accounting accounting{};
  canonical_gpu_detections::ProducerReceipt coverage{};conditioning::AtscPilotReceipt::Words atscPilot{};
  ResidentFrameOutputs::ClutterEnergy clutterEnergy{};
  out.clutterEnergy=&clutterEnergy;
  ResidentFrameOutputs::ClutterGuard clutterGuard{};
  out.clutterGuard=&clutterGuard;
  ResidentFrameOutputs::FmHdMetrics fmHdMetrics{};
  out.fmHdMetrics=&fmHdMetrics;
  if(config_.coherent.enabled){
   acceptSource(p.frame);
   ResidentFramePipeline::CanonicalEndpoint endpoint{sourceStamp(p.frame),sourceSequences_,sourceCount_,
     p.frame.signalTimestampMs,p.frame.consumedSequence};
   ResidentFramePipeline::CanonicalProducts products;
   if(!pipeline_->finishCanonicalRadar(endpoint,products))return false;
   atscPilot=products.atscPilot;coverage=products.coverage;accounting=products.accounting;trackerResult_=products.tracker;
   clutterEnergy=products.clutterEnergy;
   clutterGuard=products.clutterGuard;
   fmHdMetrics=products.fmHdMetrics;
   writeWords(preparedSlot_?Section::tracker1:Section::tracker0,products.checkpoint);
   writeWords(Section::canonicalDetections,products.detections);
   writeWords(Section::canonicalMeasurements,products.measurements);
   if(config_.coherent.publishPresentationMap)
    writeWords(Section::presentationMap,products.presentationMap);
   finalDetectionCount=products.detections.at(canonical_gpu_detections::count);
   metrics_={};metrics_.availableCpis=sourceCount_;
  }else{
   if(source_)acceptSource(p.frame);
   if(config_.reference.hasAtscConditioning())out.atscPilot=&atscPilot;
   if(!pipeline_->finishResidentRadar(out))return false;
  }
  if(config_.presence&resident::bit(Section::causalTrace)){
   pipeline_->tracker_->copyCausalTrace(pointer<uint32_t>(Section::causalTrace),count<uint32_t>(Section::causalTrace));
  }
   token_={trackerResult_.token.epoch,trackerResult_.token.transaction,trackerResult_.token.generation,trackerResult_.token.consumedSequence};
   rw::Writer w{map_.bytes(Section::metrics)};
   w.zero();
   w.u32(0,1);
   w.u32(4,128);
   w.u64(8,p.frame.logicalId);
   w.u64(16,p.frame.consumedSequence);
   w.f64(24,metrics_.noisePower);
   w.f64(32,metrics_.maxPower);
   w.u64(40,metrics_.cfarCount);
   w.u64(48,metrics_.centroidCount);
   w.u64(56,metrics_.detectionCount);
   w.u64(64,trackerResult_.checkpointWords);
   w.u32(72,config_.tracker.enabled?preparedSlot_:0);
   w.u32(76,trackerResult_.noOp);
   w.u32(80,config_.stages());
   w.u32(84,config_.stages());
   if(config_.coherent.enabled){w.u32(88,finalDetectionCount);
    for(size_t i=0;i<accounting.size();++i)w.u32(128+i*4,accounting[i]);
    const size_t at=128+sizeof(accounting);
    w.u32(at,coverage.eligibleMask);w.u32(at+4,coverage.rankedMask);w.u32(at+8,coverage.excludedMask);
    w.u32(at+12,uint32_t(coverage.exclusionReason));w.u32(at+16,coverage.selectionCapacity);}
   const size_t atscAt=128+(config_.coherent.enabled?sizeof(accounting)+20:0);
   if(config_.reference.hasAtscConditioning())for(size_t i=0;i<atscPilot.size();++i)w.u32(atscAt+i*4,atscPilot[i]);
   w.u32(96,metrics_.cfarDiagnosticCount);
   w.u32(100,metrics_.centroidDiagnosticCount);
   w.u32(104,metrics_.availableCpis);
   w.u32(108,metrics_.detectorObserved?1u:0u);
   w.u64(112,metrics_.evaluatedCells);
   const size_t clutterAt=atscAt+(config_.reference.hasAtscConditioning()?sizeof(atscPilot):0);
   if(clutterEnergy.available){
    w.u32(clutterAt,1);
    w.f64(clutterAt+8,clutterEnergy.refMean);
    w.f64(clutterAt+16,clutterEnergy.preMean);
    w.f64(clutterAt+24,clutterEnergy.postMean);
   }
   if(config_.reference.atscRemodClutterAuto){
    const size_t guardAt=clutterAt+32;
    const uint32_t guardFlags=(clutterGuard.usedRaw?1u:0u)|(clutterGuard.deltaValid?2u:0u);
    w.u32(guardAt,guardFlags);
    if(clutterGuard.deltaValid)w.f64(guardAt+8,clutterGuard.deltaCcrDb);
   }
   if(config_.reference.fmHdConditioning.enabled&&fmHdMetrics.available&&fmHdMetrics.detailed){
    const size_t fmHdAt=clutterAt+32+(config_.reference.atscRemodClutterAuto?16:0);
    const uint32_t fmFlags=(fmHdMetrics.applied?1u:0u)|2u|(fmHdMetrics.hdPeakSnrValid?4u:0u);
    w.u32(fmHdAt,fmFlags);
    w.u32(fmHdAt+4,fmHdMetrics.activeSubbandMask);
    w.f64(fmHdAt+8,fmHdMetrics.analogAmVarBefore);
    w.f64(fmHdAt+16,fmHdMetrics.analogAmVarAfter);
    w.f64(fmHdAt+24,fmHdMetrics.hdPeakSnrValid?fmHdMetrics.hdPeakSnrDb:0.0);
   }
   preparedEvidence(p);
   if(source_&&config_.coherent.enabled){
    const auto& front=*source_->ingress;
    resident::SourceFrontendReceipt proof{};
    proof.channelCount=front.config().channels;proof.rateHz=front.config().inputRateHz;
    proof.epoch=p.frame.source.epoch;proof.firstSample=p.frame.source.firstSample;proof.endSample=p.frame.source.endSample;
    proof.rawUploadedBytes=front.rawUploadedBytes();proof.rawBlockCount=front.rawBlockCount();
    proof.sourceLastEnd=front.sourceLastEnd();proof.completedLaneMask=front.completedLaneMask();
    proof.decimationOffset=front.decimationOffset(config_.coherent.sourceLane,proof.firstSample);
    resident::writeSourceFrontend(map_.bytes(Section::preparedEvidence),proof);
   }
   prepared_=true;
   return true;
 }
 resident::Status rejectionStatus()const override{const uint32_t err=config_.tracker.enabled?pipeline_->tracker_->evidencePrepared()[0]:0u;return (err==307u||err==327u||err==405u)?resident::Status::capacity:resident::Status::numeric;}
 resident::Token preparedToken()const override{return token_;}
 void commit(const Packet& p)override{rw::require(prepared_&&rw::same(p.tracker,token_),"Resident module commit mismatch");
 const bool duplicate=committed_;
 if(config_.tracker.enabled)pipeline_->commitTracker({token_.epoch,token_.transaction,token_.generation,token_.consumedSequence});
 if(!duplicate)pipeline_->commitClutterGuard();
 committed_=true;
 if(config_.tracker.enabled)committedSlot_=preparedSlot_;
 control(p,resident::Phase::committed,config_.tracker.enabled&&!duplicate?25:0,duplicate?2:(config_.tracker.enabled?1:0),duplicate);}
 void abort(const Packet& p)override{rw::require(prepared_&&!committed_&&rw::same(p.tracker,token_),"Resident module abort mismatch");
 if(config_.tracker.enabled)pipeline_->abortTracker({token_.epoch,token_.transaction,token_.generation,token_.consumedSequence});
 pipeline_->abortClutterGuard();
 prepared_=ready_=false;
 trackerResult_={};rw::Writer{map_.bytes(Section::preparedEvidence)}.zero();
 control(p,resident::Phase::rejected);}
 void settle(const Packet& p)override{rw::require(prepared_&&committed_&&rw::same(p.tracker,token_),"Resident module settlement mismatch");
 if(!config_.coherent.enabled)observeCafRing(p);
 control(p,resident::Phase::settled);
 prepared_=ready_=false;}
 void snapshot(const Packet& p)override{
  rw::require(!ready_&&!prepared_&&committed_&&config_.replay.maxBytes&&
   snapshotCount_<config_.replay.maxFrames&&snapshotGeneration_!=pipeline_->generation_&&
   p.frame.logicalId==pipeline_->generation_&&rw::same(p.tracker,token_),
   "Resident replay snapshot requires a new settled frame within its bound");
  namespace rr=resident_replay;
  rr::ResidentReplaySnapshot s;
  for(uint32_t i=1;i<=20;++i)s.blocks.push_back({rr::BlockKind(i),{}});
  auto bytes=[&](rr::BlockKind kind)->std::vector<uint8_t>&{return s.blocks.at(uint32_t(kind)-1).bytes;};
  for(auto& b:pipeline_->exportReplayBlocks())bytes(b.kind)=std::move(b.bytes);
  // prepareReference already retained the acknowledged committed checkpoint;
  // no reference readback/invalidation is needed at this settled boundary.
  referenceCheckpoint(p);
  const auto cp=map_.read(Section::referenceCheckpoint);
  bytes(rr::BlockKind::referenceCheckpoint).assign(cp.data,cp.data+cp.size);
  auto& covariance=bytes(rr::BlockKind::covariance);covariance.resize(1024);
  rw::Writer cw{{covariance.data(),covariance.size()}};
  for(size_t i=0;i<64;++i){cw.f64(i*16,reference_.covariance[i].real());cw.f64(i*16+8,reference_.covariance[i].imag());}
  s.covarianceValid=reference_.covarianceValid;
  auto& detections=bytes(rr::BlockKind::detections);
  detections.resize(size_t(config_.geometry.doppler)*config_.geometry.delays*32,0);
  rw::require(metrics_.detectionCount<=detections.size()/32,"Replay detection count overflow");
  std::memcpy(detections.data(),map_.read(Section::detections).data,metrics_.detectionCount*32);
  if(config_.tracker.enabled){auto& tracker=bytes(rr::BlockKind::trackerCheckpoint);
   const auto source=map_.read(committedSlot_?Section::tracker1:Section::tracker0);tracker.resize(source.size,0);
   rw::require(trackerResult_.checkpointWords<=source.size/4,"Replay tracker checkpoint overflow");
   std::memcpy(tracker.data(),source.data,trackerResult_.checkpointWords*4);}
  const auto config=resident::encodeConfig(config_);
  bytes(rr::BlockKind::configuration).assign(config.begin(),config.end());
  ::blah2::Sha256 rawHash;const auto& raw=bytes(rr::BlockKind::rawIq);rawHash.update(raw.data(),raw.size());
  s.identity={config_.epoch,p.frame.logicalId,pipeline_->generation_,p.frame.consumedSequence,
   p.frame.signalTimestampMs,token_.transaction,configHash_,imageHash_,rawHash.finishBytes()};
  const auto device=map_.read(Section::device);::blah2::Sha256 deviceHash;
  deviceHash.update(device.data,device.size);s.identity.deviceHash=deviceHash.finishBytes();
  // Validate the complete temporary object before publishing a single byte.
  const auto encoded=rr::encode(s,config_);const auto output=map_.bytes(Section::replaySnapshot);
  rw::require(output.size==encoded.size(),"Replay snapshot section shape differs");
  std::memcpy(output.data,encoded.data(),encoded.size());
  ++snapshotCount_;snapshotGeneration_=pipeline_->generation_;
  control(p,resident::Phase::settled);
 }
 void resetInput(const Packet& p)override{rw::require(!ready_&&!prepared_,"Resident module input reset while pending");
#if defined(__linux__)
  cafService_.reset();cafCommitted_=0;
#endif
  cafRing_.reset();cafRingRefused_=false;
  pipeline_->resetInput();sourceSequences_={};sourceCount_=0;lastSource_={};sourceHop_=0;
  if(!config_.coherent.enabled){reference_=pipeline_->exportReferenceCheckpoint();
  rw::require(!reference_.frames&&!reference_.updates&&!reference_.covarianceValid,
   "Resident reference input reset not acknowledged");
  referenceCheckpoint(p);}
  metrics_={};trackerResult_={};token_={};committed_=false;
  committedSlot_=0;preparedSlot_=1;outputPresence_=resident::outputPresence(config_.presence,0);
  if(config_.tracker.enabled&&!config_.coherent.enabled){pipeline_->copyTrackerCommitted({pointer<uint32_t>(Section::tracker0),count<uint32_t>(Section::tracker0),
  &trackerResult_});
   rw::require(trackerResult_.checkpointWords==resident::trackerHeaderWords&&
    !rw::Reader{map_.read(Section::tracker0)}.u64(16),"Resident tracker input reset not acknowledged");}
  control(p,resident::Phase::idle,64|(config_.tracker.enabled&&!config_.coherent.enabled?2:0),config_.tracker.enabled&&!config_.coherent.enabled?1:0);
 }
 void restore(const Packet& p)override{rw::require(!ready_&&!prepared_,"Resident module restore while pending");
 rw::require(!config_.coherent.enabled,"Restore lacks canonical CAF and ridge history");
 rw::Reader r{map_.read(Section::referenceCheckpoint)};
 rw::require(r.u32(0)==1&&r.u32(4)==256&&r.u64(8)==config_.epoch&&r.u64(24)==config_.geometry.clutterSamples&&r.u64(32)==config_.inputChannels&&r.u64(56)<=8,"Resident reference checkpoint envelope mismatch");
 r.zeros(216,40);
 ReferenceCheckpoint cp;
 cp.config=private_.reference;
 cp.samples=config_.geometry.clutterSamples;
 cp.channels=config_.inputChannels;
 cp.sampleRate=config_.sampleRate;
 cp.frames=r.u64(40);
 cp.updates=r.u64(48);
 cp.weightCount=uint32_t(r.u64(56));
 for(size_t i=0;i<8;++i)cp.weights[i]={r.f64(64+16*i),r.f64(72+16*i)};
 cp.coherentFraction=r.f64(192);
 cp.coherentGainDb=r.f64(200);
 cp.scale=r.f64(208);
 pipeline_->restoreReferenceCheckpoint(cp);
 reference_=cp;
  if(config_.tracker.enabled){const auto slot=p.restoreTrackerSlot?Section::tracker1:Section::tracker0;
  rw::Reader t{map_.read(slot)};
  const uint64_t tracks=t.u64(16),words=rw::add(resident::trackerHeaderWords,
   rw::mul(tracks,resident::trackerRecordWords(config_.tracker)));
  rw::require(tracks<=config_.tracker.capacity&&words<=count<uint32_t>(slot)&&t.u64(48)==p.tracker.generation,"Resident tracker restore packet differs");
  pipeline_->restoreTracker(private_.tracker,pointer<uint32_t>(slot),size_t(words));
  committedSlot_=p.restoreTrackerSlot;}
 #if defined(__linux__)
 // A parked request and its retained history are from the pre-restore timeline.
 if(integration::caf_ring_trial::servePreparedHistory()) {
   cafService_.reset(); cafCommitted_=0; cafRing_.reset(); cafRingRefused_=false;
 }
#endif
 control(p,resident::Phase::idle,config_.tracker.enabled?13:0,config_.tracker.enabled?1:0);
  committed_=false;
  token_={};
 }
 void shutdown(const Packet& p)override{rw::require(!ready_&&!prepared_,"Resident module shutdown while pending");
 const bool quarantined=source_
   ?(source_->context&&source_->context->quarantine.isTimedOut())
   :(pipeline_&&pipeline_->context_.quarantine.isTimedOut());
#if defined(__linux__)
 cafService_.reset();
#endif
 cafRing_.reset();
 if(source_)source_->lanePipelines.at(config_.coherent.sourceLane)=nullptr;
 pipeline_.reset();
 if(source_){
  source_->detached.at(config_.coherent.sourceLane)=true;
  if(!quarantined&&source_->context&&source_->context->device){
   std::lock_guard<std::mutex> lock(allocationsMutex);
   const auto it=deviceAllocations.find(source_->context->device);
   if(it!=deviceAllocations.end()){
    const auto& a=it->second;
    exit_={true,a.budget.deviceUsed(),a.budget.devicePeak(),a.budget.deviceLimit(),a.allocations.size()};
   }
  }
 }else if(!quarantined) rw::require(exit_.valid&&!exit_.used&&!exit_.live,"Resident module cleanup incomplete");
 control(p,resident::Phase::settled);}
 ~ResidentModule()override{
  if(source_&&!source_->detached.at(config_.coherent.sourceLane)){
#if defined(__linux__)
   cafService_.reset();
#endif
   cafRing_.reset();
   source_->lanePipelines.at(config_.coherent.sourceLane)=nullptr;
   pipeline_.reset();
   source_->detached.at(config_.coherent.sourceLane)=true;
  }
 }
};
class SharedSourceModule final:public resident::SharedSourceBackend,
 public resident::SharedSourceRoleBinding {
 std::shared_ptr<SharedInputSession> source_;
public:
 static void deductSharedMapping(VkDevice device,uint64_t bytes,const char* role){
  if(!device||!bytes)return;
  std::lock_guard<std::mutex> lock(allocationsMutex);
  auto it=deviceAllocations.find(device);
  if(it!=deviceAllocations.end()&&!it->second.budget.tightenLimit(bytes))
   throw std::runtime_error(std::string("Shared resident allocation ceiling exceeded by ")+role);
 }
 SharedSourceModule(std::shared_ptr<Context> context,const wideband_gpu::Config& config)
  :source_(std::make_shared<SharedInputSession>(std::move(context),config)){
  if(source_->context)deductSharedMapping(source_->context->device,resident::sharedSourceMappingBytes(config),"raw shared mapping");
 }
 std::unique_ptr<resident::Backend> createLane(size_t index,const resident::Config& config,const resident::Mapping& map)override{
  resident::validateConfig(config);
  if(!source_->context||source_->ingress||index>=source_->lanes.size()||source_->lanes[index]||
     !config.coherent.deviceSource||config.coherent.sourceLane!=index||
     config.device!=source_->context->candidate.info.id)
   throw std::invalid_argument("Shared resident radar configuration differs from source device or lane");
  deductSharedMapping(source_->context->device,map.size,"lane shared mapping");
  auto lane=std::make_unique<ResidentModule>(source_->context->instance,source_->context->candidate,config,map,source_);
  source_->lanes[index]=config;return lane;
 }
 void bindLaneInputOrder(size_t index,const std::vector<uint32_t>& physical)override{
  if(!source_->context||index>=source_->lanes.size()||!source_->lanes[index]||
     source_->detached[index]||!source_->inputOrder[index].empty()||
     physical.size()!=source_->acquisition.channels)
   throw std::invalid_argument("Shared resident input order cannot be changed");
  uint32_t seen=0;
  for(const auto ch:physical){
   if(ch>=physical.size()||(seen&(1u<<ch)))
    throw std::invalid_argument("Shared resident input order is not a channel permutation");
   seen|=1u<<ch;
  }
  if(source_->ingress)source_->ingress->bindLaneInputOrder(index,physical);
  source_->inputOrder[index]=physical;
 }
 void pushRaw(const wideband_gpu::Backend::InputView& samples,uint64_t first,uint64_t epoch)override{
  source_->initialize().pushRaw(samples,first,epoch);
 }
 void reset()override{source_->initialize().reset();}
 void shutdown()override{
  if(!source_->context)throw std::logic_error("Shared source is already closed");
  for(size_t index=0;index<source_->lanes.size();++index)if(source_->lanes[index]&&!source_->detached[index])
   throw std::logic_error("Shared source still has an active radar lane");
  const bool quarantined=source_->context->quarantine.isTimedOut();
  source_->ingress.reset();source_->sharedCoherent.reset();source_->sharedPool.reset();source_->context.reset();
  const auto& exit=source_->released;
  if(!quarantined)
   rw::require(exit.valid&&!exit.used&&!exit.live,"Shared resident source cleanup incomplete");
 }
 ~SharedSourceModule() override {
  ::blah2::vw_trace::flush("shared_source_module");
 }
};

} }
extern "C" blah2::resident::Backend* blah2_gpu_create_resident(unsigned abi,const blah2::resident::Config* config,const blah2::resident::Mapping* map){
 blah2::resident::validateModuleAbi(abi);
 if(!config||!map){throw std::runtime_error("Resident module configuration/mapping absent");}
 blah2::resident::validateConfig(*config);
 if(config->coherent.deviceSource)throw std::invalid_argument("Device source lane requires the shared ingress factory");
 auto instance=std::make_shared<blah2::Instance>();
 for(auto candidate:blah2::enumerate(*instance))if(candidate.info.id==config->device)return new blah2::ResidentModule(instance,std::move(candidate),*config,*map);
 throw std::runtime_error("Requested resident GPU is unavailable; no CPU fallback");
}

extern "C" blah2::resident::SharedSourceBackend* blah2_gpu_create_shared_source(uint32_t abi,
    const blah2::wideband_gpu::Config* config,const char* device){
 blah2::resident::validateModuleAbi(abi);
 if(!config||!device||!*device)throw std::invalid_argument("Shared source requires a physical device and wideband plan");
 blah2::wideband_gpu::Plan validate(*config);
 if(!validate.runtimeSelectable())throw std::invalid_argument(validate.runtimeBlockReason());
 auto instance=std::make_shared<blah2::Instance>();
 for(auto candidate:blah2::enumerate(*instance))if(candidate.info.id==device){
  auto context=std::make_shared<blah2::Context>(instance,candidate,blah2::Context::Arithmetic::fp32,true);
  return new blah2::SharedSourceModule(std::move(context),*config);
 }
 throw std::runtime_error("Shared resident source device unavailable");
}

namespace blah2 { namespace {
PostprocessConfig temporalConfig(const temporal_gpu::Config& c){
 auto p=detectorConfig(c.detector);p.integrationDelayDriftPerHz=c.delayDriftPerHz;
 p.delayAxis=c.delayAxis;p.dopplerAxis=c.dopplerAxis;p.epoch=1;p.amplitudeOutput=true;return p;
}
class TemporalModule final:public temporal_gpu::Backend {
 Context context_;
 const size_t cells_;
 gpu_postprocess::MapStage stage_;
public:
 TemporalModule(std::shared_ptr<Instance> instance,Candidate candidate,const temporal_gpu::Config& config)
  :context_(std::move(instance),std::move(candidate)),cells_(config.delayAxis.size()*config.dopplerAxis.size()),
   stage_(context_,temporalConfig(config),config.sampleRate){}
 void reset()override{stage_.reset();}
 void process(const std::complex<double>* input,temporal_gpu::Output& out)override{
  using Clock=std::chrono::steady_clock;
  const auto start=Clock::now();stage_.upload(input);const auto uploaded=Clock::now();
  stage_.execute();const auto executed=Clock::now();PostprocessMetrics metrics;
  static_assert(sizeof(temporal_gpu::Record)==sizeof(PostprocessDetection));
  PostprocessOutputs output;output.metrics=&metrics;output.display=out.display;output.displayCount=cells_;
  output.detections=reinterpret_cast<PostprocessDetection*>(out.records);output.detectionCapacity=cells_;
  output.decisionFlags=out.flags;output.decisionFlagCount=cells_;
  output.detectionCells=out.cells;output.detectionCellCapacity=cells_;stage_.readback(output);
  const auto readback=Clock::now();const auto ms=[](auto a,auto b){return std::chrono::duration<double,std::milli>(a-b).count();};
  out.metrics={metrics.availableCpis,metrics.detectionCount,metrics.cfarCount,metrics.evaluatedCells,
   metrics.noisePower,metrics.maxPower,ms(uploaded,start),ms(executed,uploaded),ms(readback,executed),{}};
  for(uint32_t i=0;i<6;++i)out.metrics.gpuMs[i]=stage_.milliseconds(i);
 }
};
} }
extern "C" blah2::temporal_gpu::Backend* blah2_gpu_create_temporal(unsigned abi,const blah2::temporal_gpu::Config* config){
 if(abi!=blah2::temporal_gpu::moduleAbi||!config)throw std::runtime_error("Temporal module ABI2 required");
 blah2::temporal_gpu::validate(*config);auto instance=std::make_shared<blah2::Instance>();
 for(auto candidate:blah2::enumerate(*instance))if(candidate.info.id==config->device)
  return new blah2::TemporalModule(instance,std::move(candidate),*config);
 throw std::runtime_error("Requested temporal GPU unavailable");
}
