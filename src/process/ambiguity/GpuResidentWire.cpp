#include "GpuResidentWire.h"
#include "process/tracker/CanonicalGpuDetections.h"
#include "TemporalCandidateCell.h"
#include "../../../core/TrackBeforeDetect.private.h"
#include "../../../core/GpuTrackerAdmission.private.h"
#include "capture/Sha256.h"
#include "GpuMemory.h"
#include <algorithm>
#include <cmath>
#include <climits>
namespace blah2::resident {
using namespace wire;
static_assert(sizeof(double)==8&&sizeof(float)==4&&std::numeric_limits<double>::is_iec559&&std::numeric_limits<float>::is_iec559,"Resident requires IEEE754");
static_assert(sizeof(std::complex<double>)==16&&sizeof(std::complex<float>)==8&&sizeof(DetectionRecord)==32,"Resident complex/record representation differs");
uint64_t wire::mandatoryPresence(const Config& c){uint64_t m=0;
for(unsigned i=1;i<=12;++i)m|=uint64_t(1)<<i;
for(unsigned i=25;i<=29;++i)m|=uint64_t(1)<<i;
if(c.tracker.enabled)m|=bit(Section::tracker0)|bit(Section::tracker1);
if(c.detector.enabled)m|=bit(Section::detections);
if(c.detector.enabled&&c.detector.integrationCpis>1)m|=bit(Section::flags)|bit(Section::detectionCells);
if(c.replay.maxBytes)m|=bit(Section::replaySnapshot);
if(c.coherent.deviceSource)m&=~bit(Section::canonical);
if(c.omitDisplay)m&=~bit(Section::display);
if(c.coherent.enabled){
 m&=~(bit(Section::maps)|bit(Section::fused)|bit(Section::display)|bit(Section::detections)|
   bit(Section::flags)|bit(Section::detectionCells)|bit(Section::spectrum)|bit(Section::spectrumDb)|
   bit(Section::frequencies)|bit(Section::referenceCheckpoint)|bit(Section::readyEvidence));
 m|=bit(Section::canonicalDetections)|bit(Section::canonicalMeasurements);
 if(c.coherent.publishPresentationMap)m|=bit(Section::presentationMap);
}
return m;}
void validateConfig(const Config& c){
 uint32_t endian=1;
 require(*reinterpret_cast<uint8_t*>(&endian)==1,"Resident typed views require little-endian host");
 const auto& g=c.geometry;
 require(g.kind==GpuWorkKind::radar&&!g.firSamples&&!g.firTaps&&!g.firFft&&!g.firPercent,"Resident is radar only");
 require(g.range&&g.range<=65535&&g.doppler&&g.doppler<=65535&&g.delays&&g.delays<=65535&&g.channels&&g.channels<=8,"Resident geometry unsupported");
 require(c.inputChannels&&c.inputChannels<=8&&g.channels<=c.inputChannels,"Resident input channel count invalid");
 require(g.clutterSamples&&g.clutterSamples<=INT32_MAX&&g.clutterBins&&g.clutterBins<=2048&&g.clutterBins<=g.clutterSamples,"Resident clutter geometry unsupported");
 const int64_t delayMax=int64_t(g.delayMin)+g.delays-1;
 const uint64_t negLag=g.delayMin<0?uint64_t(-int64_t(g.delayMin)):0, posLag=delayMax>0?uint64_t(delayMax):0;
 const uint64_t live=mul(c.correlation,g.doppler);
 const bool overlapped=g.delayMin<=-int64_t(c.correlation)||delayMax>=int64_t(c.correlation);
 const uint64_t minFft=wire::add(c.correlation,overlapped?wire::add(negLag,posLag):std::max(negLag,posLag));
 require(c.correlation&&c.correlation<=g.range&&live<=g.clutterSamples&&negLag<live&&posLag<live&&minFft<=g.range,"Resident correlation/delay bounds differ");
 require((g.doppler&1u)&&c.correlation==g.clutterSamples/g.doppler,"Resident correlation must use the original complete blocks");
 uint32_t expectedRange=gpu_memory::nextSmooth(wire::add(minFft,1));
 // Preserve the existing explicit legacy range override; otherwise the first
 // resident route admits the original rounded 2/3/5 FFT geometry only.
 if(c.sampleRate==2000000&&g.clutterSamples==1000000&&g.doppler==301&&c.correlation==3322&&g.delayMin==-10&&g.delays==411)expectedRange=4096;
 require(g.range==expectedRange,"Resident nondefault range FFT is unsupported");
 require(mul(g.clutterSamples,c.inputChannels)<=UINT32_MAX/2&&mul(mul(g.range,g.doppler),g.channels)<=UINT32_MAX/2&&mul(mul(g.delays,g.doppler),g.channels)<=UINT32_MAX/2,"Resident shader index overflow");
 require(std::isfinite(c.sampleRate)&&c.sampleRate>0&&c.sampleRate<=UINT32_MAX&&c.sampleRate==std::floor(c.sampleRate)&&c.middle==0,"Resident rate/middle unsupported");
 require(c.surveillanceChannels.size()==g.channels&&c.delayAxis.size()==g.delays&&c.dopplerAxis.size()==g.doppler,"Resident axis/channel dimensions differ");
 std::array<bool,8> used{};
 for(auto channel:c.surveillanceChannels){require(channel<c.inputChannels&&!used[channel],"Resident surveillance channel mapping invalid");used[channel]=true;}
 for(uint32_t i=0;i<g.delays;++i)require(int64_t(c.delayAxis[i])==int64_t(g.delayMin)+i,"Resident delay axis differs");
 const double trueCpi=(double(c.correlation)*g.doppler)/c.sampleRate,resolution=1.0/trueCpi;
 for(uint32_t i=0;i<g.doppler;++i){const int64_t relative=int64_t(i)-g.doppler/2;
 const double expected=relative<0?c.middle-double(-relative)*resolution:c.middle+double(relative)*resolution;
 require(std::isfinite(c.dopplerAxis[i])&&std::memcmp(&expected,&c.dopplerAxis[i],8)==0,"Resident Doppler axis differs from original true CPI");}
 const auto& r=c.reference;
 require(!r.atscPilotAided||(r.mode==ReferenceMode::capturedDedicated&&
  c.sampleRate>4.5e6*684.0/286.0/2.0&&c.sampleRate==std::floor(c.sampleRate)),
  "Resident ATSC projector requires a dedicated reference");
 require(!r.atscRemodulation||(r.mode==ReferenceMode::capturedDedicated&&
  c.sampleRate>=6000000.0&&c.sampleRate==std::floor(c.sampleRate)),
  "Resident ATSC full remodulation requires a dedicated reference at >= 6.0 MHz");
 require(!(r.atscPilotAided&&r.atscRemodulation),
  "Resident ATSC pilot projection and full remodulation are mutually exclusive");
 require(!r.atscRemodClutterUseRaw||r.atscRemodulation,
  "Resident raw-clutter remod split requires ATSC remodulation");
 require(!r.atscRemodClutterAuto||r.atscRemodulation,
  "Resident auto-clutter guard requires ATSC remodulation");
 require(!(r.atscRemodClutterAuto&&r.atscRemodClutterUseRaw),
  "Resident auto-clutter guard and raw-clutter split are mutually exclusive");
 require(!r.atscRemodBlankSyncs||r.atscRemodulation,
  "Resident ATSC sync blanking requires ATSC remodulation");
 require(!r.atscRemodWhiten||r.atscRemodulation,
  "Resident ATSC whitening requires ATSC remodulation");
 require(!r.atscRemodWhiten||(std::isfinite(r.atscRemodWhiteningReg)&&
  r.atscRemodWhiteningReg>=1e-4&&r.atscRemodWhiteningReg<=1.0),
  "Resident ATSC whitening regularization must be finite in [1e-4, 1.0]");
 if(r.ofdmConditioning.enabled){
  const auto& o=r.ofdmConditioning;
  require(!r.atscPilotAided&&!r.atscRemodulation,
   "Resident OFDM reference conditioning is mutually exclusive with ATSC conditioning");
  require(r.mode==ReferenceMode::capturedDedicated,
   "Resident OFDM reference conditioning requires a dedicated reference channel");
  require(o.blockFftSize>=1024u&&o.blockFftSize<=16384u&&(o.blockFftSize&(o.blockFftSize-1u))==0u,
   "Resident OFDM blockFftSize must be a power of 2 in [1024, 16384]");
  require(std::isfinite(o.occupiedBandwidthHz)&&o.occupiedBandwidthHz>0.0&&
   std::isfinite(o.reciprocalRegularization)&&o.reciprocalRegularization>=0.0&&
   std::isfinite(o.ecaDeconvRegularization)&&o.ecaDeconvRegularization>=0.0&&
   std::isfinite(o.maxSpectralBoostDb)&&o.maxSpectralBoostDb>=0.0&&o.maxSpectralBoostDb<=20.0&&
   std::isfinite(o.localMedianBandwidthHz)&&o.localMedianBandwidthHz>0.0,
   "Resident OFDM reference conditioning parameters invalid");
 }
 if(r.fmHdConditioning.enabled){
  const auto& fm=r.fmHdConditioning;
  require(!r.atscPilotAided&&!r.atscRemodulation&&!r.ofdmConditioning.enabled,
   "Resident FM/HD reference conditioning is mutually exclusive with ATSC and OFDM conditioning");
  require(r.mode==ReferenceMode::capturedDedicated,
   "Resident FM/HD reference conditioning requires a dedicated reference channel");
  require(fm.blockFftSize>=1024u&&fm.blockFftSize<=16384u&&(fm.blockFftSize&(fm.blockFftSize-1u))==0u,
   "Resident FM/HD blockFftSize must be a power of 2 in [1024, 16384]");
  require(std::isfinite(fm.analogPassbandHz)&&fm.analogPassbandHz>0.0&&
   std::isfinite(fm.analogStopbandHz)&&fm.analogStopbandHz>fm.analogPassbandHz&&
   std::isfinite(fm.softFloorRatio)&&fm.softFloorRatio>=0.001&&fm.softFloorRatio<=0.5&&
   std::isfinite(fm.maxHdBoostDb)&&fm.maxHdBoostDb>=0.0&&fm.maxHdBoostDb<=12.0&&
   std::isfinite(fm.hdMinSnrDb)&&fm.hdMinSnrDb>=0.0&&fm.hdMinSnrDb<=40.0&&
   std::isfinite(fm.hdFlatnessMin)&&fm.hdFlatnessMin>=0.0&&fm.hdFlatnessMin<=1.0&&
   std::isfinite(fm.hdLocalMedianBandwidthHz)&&fm.hdLocalMedianBandwidthHz>0.0&&
   std::isfinite(fm.hdPeakRegularization)&&fm.hdPeakRegularization>=0.0,
   "Resident FM/HD reference conditioning parameters invalid");
 }
 require((r.mode==ReferenceMode::capturedArray&&r.channels.size()>=2)||
  (r.mode==ReferenceMode::capturedDedicated&&r.channels.size()==1),"Resident reference mode/count invalid");
 require(r.channels.size()<=c.inputChannels&&r.analysisSamples>=64&&r.analysisInterval&&r.powerIterations,"Resident reference configuration invalid");
 for(size_t i=0;i<r.channels.size();++i)require(r.channels[i]<c.inputChannels&&(!i||r.channels[i]>r.channels[i-1]),"Resident reference channel order invalid");
 if(r.mode==ReferenceMode::capturedArray){
  require(c.inputChannels==g.channels,"Resident array input/surveillance dimensions differ");
  for(uint32_t i=0;i<g.channels;++i)require(c.surveillanceChannels[i]==i,"Resident array requires identity surveillance");
 }else require(!used[r.channels[0]],"Resident dedicated reference overlaps surveillance");
 require(std::isfinite(r.covarianceSmoothing)&&r.covarianceSmoothing>=0&&r.covarianceSmoothing<1&&std::isfinite(r.diagonalLoading)&&r.diagonalLoading>=0&&std::isfinite(r.bandwidthHz)&&r.bandwidthHz>0&&std::isfinite(r.centreHz),"Resident reference numbers invalid");
 const auto& f=c.fusion;
 require(f.mode==FusionMode::noncoherent||f.mode==FusionMode::coherentRegularPolygon||
  f.mode==FusionMode::noiseWhitenedRegularPolygon,
  "Resident fusion mode invalid");
 if(f.mode!=FusionMode::noncoherent)
  require(f.beams>=4&&f.beams<=360&&std::isfinite(f.frequencyHz)&&f.frequencyHz>0&&
   std::isfinite(f.radiusM)&&f.radiusM>0&&std::isfinite(f.element0Rad)&&
   std::isfinite(f.elementStepRad)&&f.elementStepRad!=0&&
   std::isfinite(f.directPathAzimuthRad)&&std::isfinite(f.directPathNullDb)&&
   f.directPathNullDb>=0&&f.directPathNullDb<=40&&r.channels==c.surveillanceChannels,
   "Resident coherent fusion configuration invalid");
 else require(!f.beams&&f.frequencyHz==0&&f.radiusM==0&&f.element0Rad==0&&
  f.elementStepRad==0&&f.directPathAzimuthRad==0&&f.directPathNullDb==0&&
  f.manifoldResponses.empty()&&f.directResponse.empty(),
  "Resident noncoherent fusion configuration invalid");
 require(f.manifoldResponses.empty()||
  f.manifoldResponses.size()==uint64_t(f.beams)*g.channels,
  "Resident surveillance manifold dimensions invalid");
 require(f.manifoldResponses.empty()?f.directResponse.empty():f.directResponse.size()==g.channels,
  "Resident surveillance direct-anchor dimensions invalid");
 for(const auto& value:f.manifoldResponses)
  require(std::isfinite(value.real())&&std::isfinite(value.imag())&&
   std::norm(value)>1e-12f,"Resident surveillance manifold response invalid");
 for(const auto& value:f.directResponse)
  require(std::isfinite(value.real())&&std::isfinite(value.imag())&&
   std::norm(value)>1e-12f,"Resident surveillance direct-anchor response invalid");
 const auto& d=c.detector;
 const auto motion=track_before_detect::decodeMotionBins(d.integrationMotionBins);
 require((d.integrationCpis==1||d.integrationCpis==2||d.integrationCpis==4||d.integrationCpis==8)&&
  motion.delay<=2&&motion.doppler<=(d.integrationCpis>2?16u:1u)&&
  (d.integrationCpis!=1||(!motion.delay&&!motion.doppler))&&
  (d.integrationCpis<=2||(d.enabled&&(f.mode!=FusionMode::noncoherent||!c.tracker.enabled||
    c.coherent.enabled))),
  "Production replay temporal/TBD contract is invalid");
 if(motion.fractionalDelay){
  require(d.enabled&&d.integrationCpis>2,
    "Fractional delay requires enabled track-before-detect");
  track_before_detect::validateDelayDrift(track_before_detect::delayDriftPerHz(
    g.clutterSamples,c.temporalCarrierHz()),c.dopplerAxis);
 }
 const auto& b=c.bearing;
 if(f.mode!=FusionMode::noncoherent)
  track_before_detect::validateRefinementGrid(d.integrationCpis,f.beams,b.enabled?b.scanBeams:0);
 require(b.method==BearingMethod::coherentBeamBank||b.method==BearingMethod::covarianceMvdr,
  "Resident bearing method invalid");
 require(b.referenceAnchor==BearingReferenceAnchor::liveEigenbeam||
  b.referenceAnchor==BearingReferenceAnchor::fixedSite||
  b.referenceAnchor==BearingReferenceAnchor::fixedSiteProjected,"Resident bearing reference anchor invalid");
 // Capture provenance is checked by the host before opening native replay;
 // the existing wire layout carries only the bounded DSP experiment contract.
 if(b.referenceAnchor==BearingReferenceAnchor::fixedSiteProjected)
  require(b.enabled&&b.method==BearingMethod::covarianceMvdr&&g.channels==5&&
   r.channels==std::vector<uint32_t>({0,1,2,3,4})&&
   f.mode==FusionMode::coherentRegularPolygon&&f.directPathNullDb==0&&
   b.manifoldResponses.empty(),"Projected bearing experiment requires five-channel ideal covariance replay");
 if(b.enabled){
  require(f.mode!=FusionMode::noncoherent&&d.enabled&&c.tracker.enabled&&
   d.integrationCpis>2&&b.scanBeams&&
   b.candidatePeaks==3&&b.guardRadius<=3&&b.trainingRadius>b.guardRadius&&
   b.trainingRadius<=6&&std::isfinite(b.diagonalLoading)&&
   b.diagonalLoading>0&&b.diagonalLoading<=1&&
   b.channelMapping.size()==g.channels,"Resident bearing configuration invalid");
  std::vector<bool> used(g.channels,false);
  for(auto channel:b.channelMapping){require(channel<g.channels&&!used[channel],
    "Resident bearing channel mapping invalid");used[channel]=true;}
  require(b.manifoldResponses.empty()||b.manifoldResponses.size()==uint64_t(b.scanBeams)*g.channels,
    "Resident bearing manifold dimensions invalid");
  for(const auto& value:b.manifoldResponses)require(std::isfinite(value.real())&&std::isfinite(value.imag())&&std::norm(value)>1e-12f,
    "Resident bearing manifold response invalid");
 }else require(!b.scanBeams&&b.candidatePeaks==3&&b.guardRadius==1&&
  b.trainingRadius==3&&b.diagonalLoading==.01&&b.channelMapping.empty()&&b.manifoldResponses.empty(),
  "Disabled resident bearing has configuration");
 require(uint64_t(f.manifoldResponses.size())+uint64_t(b.manifoldResponses.size())+
   uint64_t(f.directResponse.size())<=
  (configBytes-648-896)/sizeof(std::complex<float>),
  "Resident measured manifolds exceed config capacity");
 if(c.slidingEca.enabled){
  c.slidingEca.validate();
  require(r.mode==ReferenceMode::capturedDedicated,
   "Resident Sliding ECA requires a dedicated reference channel");
 }
 if(c.sparseEcaCd.enabled){
  require(c.sparseEcaCd.explicitLags.empty(),
   "Resident Sparse ECA-CD does not support explicit lag lists");
  c.sparseEcaCd.validate();
  require(r.mode==ReferenceMode::capturedDedicated,
   "Resident Sparse ECA-CD requires a dedicated reference channel");
 }
 const double spectrumResolution=c.sampleRate/g.clutterSamples;
 const uint32_t decimation=uint32_t(std::min<double>(g.clutterSamples,std::max(1.0,std::ceil(r.bandwidthHz/spectrumResolution))));
 require(c.spectrumBins==1+(g.clutterSamples-1)/decimation,"Resident spectrum shape differs");
 require(!c.tracker.enabled||d.enabled,"Resident tracker requires detection");
 if(d.enabled)require(std::isfinite(d.pfa)&&d.pfa>0&&d.pfa<1&&d.guard>=0&&d.guard<=127&&d.train>0&&d.train<=127&&d.minDelay>=-65535&&d.minDelay<=65535&&std::isfinite(d.minDoppler)&&d.minDoppler>=0&&d.centroidDelay<=UINT16_MAX&&d.centroidDoppler<=UINT16_MAX&&std::isfinite(d.centroidDopplerResolution)&&d.centroidDopplerResolution>0&&
  (d.integrationBeamTolerance==UINT32_MAX||(f.mode!=FusionMode::noncoherent&&d.integrationBeamTolerance<=f.beams/2)),"Resident detector bounds invalid");
 const auto& t=c.tracker;
 track_before_detect::validateCurrentPreference(d.currentCpiPreferenceSnr);
 require(t.reservedPolicy==std::array<uint8_t,3>{}&&!t.reservedLimit,
  "Resident reserved tracker configuration must be zero");
 track_before_detect::validateBeamHistory(d.integrationCpis,d.integrationBeamTolerance);
 if(t.enabled){const uint32_t recordWords=trackerRecordWords(t);
 if(d.currentCpiPreferenceSnr)require(d.currentCpiPreferenceSnr==
  std::max(tracker_weak_birth::strongBirthSnr(),t.minInitiationSnrDb),
  "Resident current-CPI preference differs from tracker birth threshold");
 tracker_confirmation::validate(t.m,t.n,t.nDelete,d.integrationCpis);
 require(t.capacity&&t.capacity<=(UINT32_MAX-trackerHeaderWords)/recordWords&&t.capacity<=(UINT32_MAX-127)/128&&t.m&&t.m<=t.n&&t.n<=255&&(t.initiationMode==TrackerInitiationMode::hypothesisBank||t.initiationMode==TrackerInitiationMode::adaptiveGate)&&std::isfinite(t.cpi)&&t.cpi>0&&std::isfinite(t.maxAccInit)&&t.maxAccInit>=0&&std::isfinite(t.rangeRes)&&t.rangeRes>0&&std::isfinite(t.lambda)&&t.lambda>0&&std::isfinite(t.minInitiationSnrDb)&&t.minInitiationSnrDb>=-100&&t.minInitiationSnrDb<=100&&std::isfinite(t.stationaryMaxDopplerHz)&&t.stationaryMaxDopplerHz>=0&&(t.stationaryClutter?(t.stationaryPersistenceCpis>=2&&t.stationaryPersistenceCpis<=65535):(!t.stationaryPersistenceCpis&&t.stationaryMaxDopplerHz==0)),"Resident tracker configuration invalid");
 double actual=(double(c.correlation)*g.doppler)/c.sampleRate;
 require(std::memcmp(&actual,&t.cpi,8)==0,"Resident tracker CPI must be actual CPI");
}
 else require(!t.capacity&&!t.m&&!t.n&&!t.nDelete&&t.initiationMode==TrackerInitiationMode::hypothesisBank&&t.cpi==0&&t.maxAccInit==0&&t.rangeRes==0&&t.lambda==0&&t.minInitiationSnrDb==-100&&!t.stationaryClutter&&!t.stationaryPersistenceCpis&&t.stationaryMaxDopplerHz==0&&!t.normalizedInnovationGate,"Disabled resident tracker has configuration");
 require(!c.device.empty()&&c.device.size()<96&&c.device.find('\0')==std::string::npos,"Resident device selector invalid");
 resident_replay::validateExportConfig(c);
 const uint64_t mandatory=wire::mandatoryPresence(c),known=(uint64_t(1)<<36)-2;
 const auto& fixed=c.coherent;
 require(!fixed.publishPresentationMap||fixed.enabled,"Presentation map requires fixed publication");
 if(fixed.enabled){
  const auto cm=track_before_detect::decodeMotionBins(d.integrationMotionBins);
  require(c.presence==mandatory&&t.enabled&&d.enabled&&d.integrationCpis==8&&!c.replay.maxBytes&&
   fixed.sourcePlan&&fixed.sourceSamplesPerCpi&&fixed.captureSampleRateHz&&
   fixed.delaySampleRateHz==c.sampleRate&&fixed.beamCount==f.beams&&
   fixed.positionsM.size()==(f.beams?g.channels:0u)&&std::all_of(fixed.positionsM.begin(),fixed.positionsM.end(),
     [](const auto& pos){return std::isfinite(pos[0])&&std::isfinite(pos[1])&&std::isfinite(pos[2]);})&&
   fixed.delayMotionBins==cm.delay&&fixed.dopplerMotionBins==cm.doppler&&
   ((fixed.selectedCandidateLimit==4096&&fixed.familyCapacity==3u*fixed.selectedCandidateLimit&&fixed.familyPfaFraction==.5)||
    (fixed.selectedCandidateLimit==0&&fixed.familyCapacity==0&&fixed.familyPfaFraction==0))&&
   fixed.detectionCapacity&&fixed.detectionCapacity<=uint64_t(g.doppler)*g.delays&&
   (fixed.phaseDirection==1||fixed.phaseDirection==-1)&&
   fixed.minimumDelay==d.minDelay&&fixed.minimumAbsDopplerHz==d.minDoppler&&
   std::isfinite(fixed.cpiHopSeconds)&&fixed.cpiHopSeconds>=0&&std::isfinite(fixed.delayDriftPerHz)&&
   std::isfinite(fixed.heterodyneCenterHz)&&std::abs(fixed.heterodyneCenterHz)<=.5*fixed.delaySampleRateHz&&
   std::isfinite(fixed.minimumPilotCoherence)&&fixed.minimumPilotCoherence>0&&fixed.minimumPilotCoherence<=1&&
   fixed.nominalPfa>0&&fixed.nominalPfa<1&&fixed.ordinaryPfaFraction==1&&
   fixed.upstreamSpatialTrials>=1&&fixed.upstreamSpatialTrials<=std::max(1u,fixed.beamCount)&&
   d.pfa*fixed.upstreamSpatialTrials==fixed.nominalPfa&&std::isfinite(fixed.maximumNis)&&fixed.maximumNis>0&&
   (!fixed.ridge.enabled||(fixed.ridge.persistenceCpis>=2&&std::isfinite(fixed.ridge.toleranceHz)&&
     fixed.ridge.toleranceHz>0&&std::isfinite(fixed.ridge.minimumDelaySeparationKm)&&fixed.ridge.minimumDelaySeparationKm>=0)),
   "Invalid fixed-publication policy, effective PFA, allocation or capture binding");
 }else{
  require(!(c.presence&(bit(Section::canonicalDetections)|bit(Section::canonicalMeasurements)|bit(Section::presentationMap))),
   "Ordinary resident plan allocated canonical publication");
  if(fixed.deviceSource){
   require(!c.replay.maxBytes&&!(c.presence&bit(Section::canonical))&&
    fixed.sourcePlan&&fixed.sourceSamplesPerCpi&&fixed.captureSampleRateHz&&
    fixed.delaySampleRateHz==c.sampleRate&&fixed.sourceLane<16u&&
    std::isfinite(fixed.cpiHopSeconds)&&fixed.cpiHopSeconds>=0&&
    fixed.positionsM.empty()&&!fixed.beamCount&&!fixed.selectedCandidateLimit&&
    !fixed.detectionCapacity&&!fixed.familyCapacity&&!fixed.refineDopplerPhase&&
    !fixed.interpolateDelay&&!fixed.sourceDomainEnabled&&!fixed.ridge.enabled,
    "Invalid shared-source non-canonical capture binding");
  }
 }
 require((c.presence&mandatory)==mandatory&&!(c.presence&~known),"Resident required/presence bits invalid");
 require(f.mode!=FusionMode::noncoherent||!(c.presence&bit(Section::selectedComplex)),
  "Resident selected complex output requires coherent fusion");
 require(t.enabled||!(c.presence&(bit(Section::tracker0)|bit(Section::tracker1))),"Disabled tracker checkpoint supplied");
 require(t.enabled||!(c.presence&bit(Section::causalTrace)),"Disabled tracker causal trace supplied");
 const uint64_t detectorOnly=bit(Section::detections)|bit(Section::unflooredSnr)|bit(Section::cfar)|bit(Section::centroid)|bit(Section::flags)|bit(Section::detectionCells);
 require(d.enabled||!(c.presence&detectorOnly),"Disabled detector output supplied");
 require(bool(c.presence&bit(Section::replaySnapshot))==bool(c.replay.maxBytes),"Resident replay allocation differs from enablement");
 if(c.omitDisplay||c.realOnlyFused){
  require(!c.coherent.enabled&&c.coherent.deviceSource&&c.geometry.channels==1&&
   c.fusion.mode==FusionMode::noncoherent&&!c.replay.maxBytes&&!c.tracker.enabled,
   "Resident compact output requires 1-surveillance SharedSource non-canonical noncoherent route");
 }
 require(!c.omitDisplay||(c.detector.enabled&&!(c.presence&bit(Section::display))),
  "Resident omitted display requires enabled detector and absent display section");
 require(!c.realOnlyFused||!(c.presence&bit(Section::selectedComplex)),
  "Resident real-only fused output forbids selected complex section");
}
const Descriptor& Layout::at(Section id)const{for(uint32_t i=0;i<count;++i)if(sections[i].id==uint32_t(id))return sections[i];
throw std::invalid_argument("Absent resident section");}
Bytes Mapping::bytes(Section id)const{const auto& s=layout.at(id);
require(size==layout.bytes&&s.offset<=size&&s.capacityBytes<=size-s.offset,"Resident mapped section out of range");
return {s.capacityBytes?data+s.offset:nullptr,size_t(s.capacityBytes)};}
Layout makeLayout(const Config& c,uint64_t pageBytes){validateConfig(c);
require(pageBytes&&pageBytes<=sharedLimit,"Resident page size invalid");
Layout l;
uint64_t at=1280;
const auto&g=c.geometry;
const uint64_t m=mul(g.doppler,g.delays),n=g.clutterSamples,k=c.spectrumBins,s=g.channels,t=c.tracker.capacity,tail=n-mul(c.correlation,g.doppler);
 const uint64_t trackerRecordBytes=uint64_t(trackerRecordWords(c.tracker))*4;
 auto put=[&](Section id,uint32_t type,uint32_t width,uint64_t bytes,uint32_t access){if(!(c.presence&bit(id)))return;
 require(l.count<32,"Resident descriptor count overflow");
 uint64_t offset=bytes?align(at,64):0;
 if(bytes)at=add(offset,bytes);
 l.sections[l.count++]={uint32_t(id),type,width,access,offset,bytes};};
 put(Section::config,1,1,configBytes,3);
 put(Section::delayAxis,3,4,mul(g.delays,4),3);
 put(Section::dopplerAxis,5,8,mul(g.doppler,8),3);
 put(Section::canonical,6,16,mul(mul(n,c.inputChannels),16),1);
 put(Section::maps,4,8,mul(mul(m,s),8),2);
 put(Section::fused,c.realOnlyFused?5:6,c.realOnlyFused?8:16,mul(m,c.realOnlyFused?8:16),2);
 put(Section::display,5,8,mul(m,8),2);
 put(Section::metrics,1,1,128+(c.coherent.enabled?sizeof(canonical_gpu_detections::Accounting)+20:0)+(c.reference.hasAtscConditioning()?sizeof(conditioning::AtscPilotReceipt::Words):0)+32+(c.reference.atscRemodClutterAuto?16:0)+(c.reference.fmHdConditioning.enabled?32:0),2);
 put(Section::spectrum,6,16,mul(k,16),2);
 put(Section::spectrumDb,5,8,mul(k,8),2);
 put(Section::frequencies,5,8,mul(k,8),3);
 put(Section::referenceCheckpoint,1,1,256,4);
 put(Section::tracker0,2,4,add(128,mul(t,trackerRecordBytes)),4);
 put(Section::tracker1,2,4,add(128,mul(t,trackerRecordBytes)),4);
 put(Section::detections,7,32,mul(m,32),2);
 put(Section::filtered,6,16,mul(mul(n,s),16),2);
 put(Section::tail,6,16,mul(mul(tail,s),16),2);
 put(Section::fullReference,6,16,mul(n,16),2);
 put(Section::levels,5,8,mul(m,8),2);
 put(Section::unflooredSnr,5,8,mul(m,8),2);
 put(Section::cfar,7,32,mul(m,32),2);
 put(Section::centroid,7,32,mul(m,32),2);
 put(Section::flags,2,4,mul(m,4),2);
 put(Section::detectionCells,2,4,mul(m,4),2);
 put(Section::readyEvidence,1,1,readyEvidenceBytes,2);
 put(Section::reason,1,1,512,2);
 put(Section::device,1,1,deviceEvidenceBytes,2);
 put(Section::preparedEvidence,1,1,preparedEvidenceBytes,2);
 put(Section::controlEvidence,1,1,controlEvidenceBytes,2);
 put(Section::selectedComplex,6,16,mul(m,16),2);
 put(Section::replaySnapshot,1,1,c.replay.maxBytes?resident_replay::requiredBytes(c):0,2);
 put(Section::causalTrace,2,4,causal_trace::bytes,2);
 put(Section::canonicalDetections,2,4,canonical_gpu_detections::bytes(c.coherent.detectionCapacity),2);
 put(Section::canonicalMeasurements,2,4,canonical_gpu_detections::bytes(c.tracker.capacity),2);
 put(Section::presentationMap,2,4,(c.presence&bit(Section::presentationMap))?uint64_t(presentationGeometry(g.doppler,g.delays).totalWords)*4:0,2);
 l.bytes=align(at,pageBytes);
 const uint64_t mappingLimit=c.replay.maxBytes?replaySharedLimit:sharedLimit;
 require(l.bytes<=mappingLimit&&l.bytes<=SIZE_MAX&&l.bytes<=INT64_MAX,"Resident shared-memory budget exceeded");
 return l;}
std::array<uint8_t,packetBytes> encode(const Packet& p){std::array<uint8_t,packetBytes>b{};
Writer w{{b.data(),b.size()}};
w.u32(0,protocol);
w.u32(4,packetBytes);
w.u32(8,uint32_t(p.op));
w.u64(16,p.session[0]);
w.u64(24,p.session[1]);
w.u64(32,p.requestId);
w.u64(40,p.frame.logicalId);
w.u64(48,p.epoch);
w.u64(56,p.frame.consumedSequence);
w.u64(64,p.frame.signalTimestampMs);
w.u64(72,p.mappedBytes);
w.u32(80,p.descriptorCount);
w.u32(84,uint32_t(p.status));
w.u64(88,p.presence);
w.u64(96,p.tracker.transaction);
w.u64(104,p.tracker.generation);
w.u64(112,p.tracker.consumedSequence);
w.u64(120,p.tracker.epoch);
w.u32(128,uint32_t(p.phase));
w.u32(132,p.restoreTrackerSlot);
w.u32(136,p.errorCode);
w.u32(140,p.reasonLength);
w.u64(144,p.diagnosticPresence);
const auto& s=p.frame.source;w.u64(160,s.epoch);w.u64(168,s.plan);w.u64(176,s.firstSample);
w.u64(184,s.endSample);w.u32(192,s.lane);
return b;}
Packet decode(ConstBytes b){require(b.size==packetBytes,"Resident packet size mismatch");
Reader r{b};
require(r.u32(0)==protocol&&r.u32(4)==packetBytes,"Resident protocol mismatch");
r.zeros(12,4);
r.zeros(152,8);
Packet p;
p.op=Op(r.u32(8));
require(uint32_t(p.op)>=1&&uint32_t(p.op)<=20,"Resident unknown operation");
p.session={r.u64(16),r.u64(24)};
require(p.session[0]||p.session[1],"Resident zero session");
p.requestId=r.u64(32);
p.frame={r.u64(40),r.u64(56),r.u64(64),{r.u64(160),r.u64(168),r.u64(176),r.u64(184),r.u32(192)}};
r.zeros(196,4);
p.epoch=r.u64(48);
p.mappedBytes=r.u64(72);
p.descriptorCount=r.u32(80);
p.status=Status(r.u32(84));
p.presence=r.u64(88);
p.tracker={r.u64(120),r.u64(96),r.u64(104),r.u64(112)};
p.phase=Phase(r.u32(128));
p.restoreTrackerSlot=r.u32(132);
p.errorCode=r.u32(136);
p.reasonLength=r.u32(140);
p.diagnosticPresence=r.u64(144);
require(!(p.diagnosticPresence&~diagnosticMask)&&!(p.diagnosticPresence&~p.presence),"Resident diagnostic mask invalid");
require(uint32_t(p.status)<=5&&uint32_t(p.phase)<=7&&p.reasonLength<=512&&p.descriptorCount<=32&&p.mappedBytes<=replaySharedLimit,"Resident packet bounds invalid");
require((p.op==Op::restore?p.restoreTrackerSlot<=1:p.restoreTrackerSlot==0),"Resident restore selector invalid");
require(p.status!=Status::success||(!p.errorCode&&!p.reasonLength),"Resident success carries error");
return p;}
std::array<uint8_t,configBytes> encodeConfig(const Config& c){validateConfig(c);
std::array<uint8_t,configBytes>b{};
Writer w{{b.data(),b.size()}};
const auto&g=c.geometry;
const auto&r=c.reference;
const auto&d=c.detector;
const auto&t=c.tracker;
 w.u32(0,11);
 w.u32(4,configBytes);
 w.u64(8,c.epoch);
 w.u32(16,c.stages());
 w.u32(20,uint32_t(c.fusion.mode));
 w.u64(24,g.clutterSamples);
 w.u64(32,c.inputChannels);
 w.u64(40,g.channels);
 w.u64(48,g.range);
 w.u64(56,g.doppler);
 w.u64(64,g.delays);
 w.u64(72,c.correlation);
 w.u32(80,uint32_t(g.delayMin));
 w.u32(84,uint32_t(g.clutterDelayMin));
 w.u64(88,g.clutterBins);
 w.f64(96,c.sampleRate);
 w.f64(104,c.middle);
 w.u32(112,uint32_t(r.mode));
 w.u32(116,uint32_t(r.channels.size()));
 w.u32(120,r.analysisSamples);
 w.u32(124,r.analysisInterval);
 w.u32(128,r.powerIterations);
 w.u32(132,c.fusion.beams);
 w.f64(136,r.covarianceSmoothing);
 w.f64(144,r.diagonalLoading);
 w.f64(152,r.bandwidthHz);
 w.f64(160,r.centreHz);
 for(size_t i=0;i<r.channels.size();++i)w.u32(168+4*i,r.channels[i]);
 for(size_t i=0;i<c.surveillanceChannels.size();++i)w.u32(200+4*i,c.surveillanceChannels[i]);
 w.u32(232,d.enabled);
 w.u32(236,uint32_t(d.guard));
 w.u32(240,uint32_t(d.train));
 w.u32(244,uint32_t(d.minDelay));
 w.f64(248,d.pfa);
 w.f64(256,d.minDoppler);
 w.f64(264,d.centroidDopplerResolution);
 w.u32(272,d.centroidDelay);
 w.u32(276,d.centroidDoppler);
 w.u32(280,d.interpolateDelay);
 w.u32(284,d.interpolateDoppler);
 w.u32(288,t.enabled);
 w.u32(292,t.capacity);
 w.u32(296,t.m);
 w.u32(300,t.n);
 w.u32(304,t.nDelete);
 w.u32(308,uint32_t(t.initiationMode));
 w.f64(312,t.cpi);
 w.f64(320,t.maxAccInit);
 w.f64(328,t.rangeRes);
 w.f64(336,t.lambda);
 w.u32(584,t.stationaryClutter);
 w.u32(588,t.stationaryPersistenceCpis);
 w.f64(592,t.stationaryMaxDopplerHz);
 w.f64(604,d.currentCpiPreferenceSnr);
 // Policy bits 0..1 remain reserved zero.
 w.u32(612,t.normalizedInnovationGate?4u:0u);
 w.u64(344,c.spectrumBins);
 w.u64(352,c.presence);
 w.f64(360,c.fusion.frequencyHz);
 w.copy(368,c.device.data(),c.device.size());
 w.f64(464,c.fusion.radiusM);
 w.f64(472,c.fusion.element0Rad);
 w.f64(480,c.fusion.elementStepRad);
 w.f64(488,c.fusion.directPathAzimuthRad);
 w.u32(496,d.integrationCpis);
 w.u32(500,d.integrationMotionBins);
 w.u32(504,d.integrationBeamTolerance);
 w.u32(508,uint32_t(std::llround(c.fusion.directPathNullDb*1000.0)));
 w.u32(512,c.bearing.enabled);
 w.u32(516,uint32_t(c.bearing.method));
 w.u32(520,c.bearing.scanBeams);
 w.u32(524,c.bearing.candidatePeaks);
 w.u32(528,c.bearing.guardRadius);
 w.u32(532,c.bearing.trainingRadius);
 w.f64(536,c.bearing.diagonalLoading);
 w.u32(544,uint32_t(c.bearing.channelMapping.size()));
 for(size_t i=0;i<c.bearing.channelMapping.size();++i)w.u32(548+4*i,c.bearing.channelMapping[i]);
 w.u32(580,uint32_t(c.bearing.manifoldResponses.size()));
 w.u32(600,uint32_t(c.bearing.referenceAnchor));
 w.u32(616,uint32_t(c.fusion.manifoldResponses.size()));
 w.u32(620,uint32_t(c.fusion.directResponse.size()));
 w.u64(624,c.replay.maxBytes);
 w.u32(632,c.replay.maxFrames);
 w.f64(640,t.minInitiationSnrDb);
 size_t at=648;
 for(const auto value:c.fusion.manifoldResponses){w.f32(at,value.real());w.f32(at+4,value.imag());at+=8;}
 for(const auto value:c.bearing.manifoldResponses){w.f32(at,value.real());w.f32(at+4,value.imag());at+=8;}
 for(const auto value:c.fusion.directResponse){w.f32(at,value.real());w.f32(at+4,value.imag());at+=8;}
 const size_t fmHdOffset=configBytes-896;
 const size_t extOffset=configBytes-768;
 require(at<=fmHdOffset,"Resident FM/HD trailer overlaps measured manifolds");
 if(r.fmHdConditioning.enabled){
  const auto& fm=r.fmHdConditioning;
  const uint32_t fmFlags=(fm.hdEnabled?1u:0u)|(fm.remodulateReferenceForEca?2u:0u);
  w.u32(fmHdOffset,1u);
  w.u32(fmHdOffset+4,fmFlags);
  w.u32(fmHdOffset+8,fm.blockFftSize);
  w.u32(fmHdOffset+12,0u);
  w.f64(fmHdOffset+16,fm.analogPassbandHz);
  w.f64(fmHdOffset+24,fm.analogStopbandHz);
  w.f64(fmHdOffset+32,fm.softFloorRatio);
  w.f64(fmHdOffset+40,fm.maxHdBoostDb);
  w.f64(fmHdOffset+48,fm.hdMinSnrDb);
  w.f64(fmHdOffset+56,fm.hdFlatnessMin);
  w.f64(fmHdOffset+64,fm.hdLocalMedianBandwidthHz);
  w.f64(fmHdOffset+72,fm.hdPeakRegularization);
 }
 if(r.atscRemodWhiten){
  w.f64(extOffset,r.atscRemodWhiteningReg);
 }
 if(c.sparseEcaCd.enabled){
  const auto& sc=c.sparseEcaCd;
  w.u32(extOffset+8,1u);
  w.u32(extOffset+12,uint32_t(sc.minLag));
  w.u32(extOffset+16,uint32_t(sc.maxLag));
  w.u32(extOffset+20,sc.maxLags);
  w.u32(extOffset+24,sc.dopplerHalfSpanBins);
  w.u32(extOffset+28,0u);
  w.f64(extOffset+32,sc.diagonalLoading);
  w.f64(extOffset+40,sc.minRidgeToMedianRatio);
 }
 if(r.ofdmConditioning.enabled){
  const auto& o=r.ofdmConditioning;
  w.u32(extOffset+48,1u);
  w.u32(extOffset+52,o.equalizeReferenceForEca?1u:0u);
  w.u32(extOffset+56,o.blockFftSize);
  w.u32(extOffset+60,o.minMultipathDelayBins);
  w.u32(extOffset+64,o.maxMultipathDelayBins);
  w.u32(extOffset+68,0u);
  w.f64(extOffset+72,o.occupiedBandwidthHz);
  w.f64(extOffset+80,o.reciprocalRegularization);
  w.f64(extOffset+88,o.maxSpectralBoostDb);
  w.f64(extOffset+96,o.localMedianBandwidthHz);
  w.f64(extOffset+104,o.ecaDeconvRegularization);
 }
 if(c.slidingEca.enabled){
  const size_t ecaAt=configBytes-640;
  require(at<=ecaAt,"Resident Sliding ECA overlaps measured manifolds");
  w.u32(ecaAt,1u);
  w.u32(ecaAt+4,uint32_t(c.slidingEca.minLag));
  w.u32(ecaAt+8,uint32_t(c.slidingEca.maxLag));
  w.u32(ecaAt+12,0u);
  w.f64(ecaAt+16,c.slidingEca.windowMs);
  w.f64(ecaAt+24,c.slidingEca.stepMs);
  w.f64(ecaAt+32,c.slidingEca.diagonalLoading);
 }
 {
  size_t x=configBytes-600;
  const uint32_t atscFlags=(r.atscPilotAided?1u:0u)|(r.atscRemodulation?2u:0u)|
    (c.coherent.enabled&&c.coherent.publishPresentationMap?4u:0u)|
    (r.atscRemodClutterUseRaw?8u:0u)|
    (r.atscRemodBlankSyncs?16u:0u)|
    (r.atscRemodWhiten?32u:0u)|
    (c.omitDisplay?64u:0u)|
    (c.realOnlyFused?128u:0u)|
    (r.atscRemodClutterAuto?256u:0u);
  const uint32_t fixedKind=c.coherent.enabled?1u:(c.coherent.deviceSource?2u:0u);
  w.u32(x,fixedKind);w.u32(x+4,atscFlags);
 }
 if(c.coherent.enabled){
  const auto& f=c.coherent;size_t x=configBytes-600+8;
  w.u64(x,f.sourceEpoch);x+=8;
  w.u64(x,f.sourcePlan);x+=8;
  w.u64(x,f.sourceSamplesPerCpi);x+=8;
  w.u64(x,f.localDftPhaseOriginTwiceSamples);x+=8;
  w.u32(x,f.sourceLane);x+=4;
  w.u32(x,f.captureSampleRateHz);x+=4;
  w.u32(x,f.delaySampleRateHz);x+=4;
  w.u32(x,f.delayMotionBins);x+=4;
  w.u32(x,f.dopplerMotionBins);x+=4;
  w.u32(x,f.beamCount);x+=4;
  w.u32(x,f.selectedCandidateLimit);x+=4;
  w.u32(x,f.detectionCapacity);x+=4;
  w.u32(x,f.familyCapacity);x+=4;
  w.u32(x,f.phaseDirection);x+=4;
  w.u32(x,f.minimumDelay);x+=4;
  w.u32(x,f.refineDopplerPhase);x+=4;
  w.u32(x,f.interpolateDelay);x+=4;
  w.u32(x,f.sourceDomainEnabled);x+=4;
  w.u32(x,f.ridge.enabled);x+=4;
  w.u32(x,f.ridge.persistenceCpis);x+=4;
  w.f64(x,f.minimumAbsDopplerHz);x+=8;
  w.f64(x,f.cpiHopSeconds);x+=8;
  w.f64(x,f.delayDriftPerHz);x+=8;
  w.f64(x,f.heterodyneCenterHz);x+=8;
  w.f64(x,f.minimumPilotCoherence);x+=8;
  w.f64(x,f.nominalPfa);x+=8;
  w.f64(x,f.ordinaryPfaFraction);x+=8;
  w.f64(x,f.upstreamSpatialTrials);x+=8;
  w.f64(x,f.familyPfaFraction);x+=8;
  w.f64(x,f.maximumNis);x+=8;
  w.f64(x,f.ridge.toleranceHz);x+=8;
  w.f64(x,f.ridge.minimumDelaySeparationKm);x+=8;
  w.u32(x,uint32_t(f.positionsM.size()));w.u32(x+4,f.deviceSource);x+=8;
  for(const auto& pos:f.positionsM)for(double axis:pos){w.f64(x,axis);x+=8;}
 }else if(c.coherent.deviceSource){
  const auto& f=c.coherent;size_t x=configBytes-600+8;
  w.u64(x,f.sourceEpoch);x+=8;
  w.u64(x,f.sourcePlan);x+=8;
  w.u64(x,f.sourceSamplesPerCpi);x+=8;
  w.u32(x,f.sourceLane);x+=4;
  w.u32(x,f.captureSampleRateHz);x+=4;
  w.u32(x,f.delaySampleRateHz);x+=4;
  w.u32(x,1u);x+=4;
  w.f64(x,f.cpiHopSeconds);x+=8;
 }
 if(c.replay.maxBytes){
  require(at<=configBytes-600,"Resident replay identity exceeds config capacity");
  at=configBytes-152; // Fixed reserved trailer; manifold padding stays zero.
  w.f64(at,c.replay.frequencyHz);w.f64(at+8,c.replay.configuredPfa);
  w.copy(at+16,c.replay.sourceHash.data(),32);w.copy(at+48,c.replay.rfHash.data(),32);
  w.u32(at+80,uint32_t(c.replay.actualGainDb.size()));
  for(size_t i=0;i<c.replay.actualGainDb.size();++i)w.f64(at+88+8*i,c.replay.actualGainDb[i]);
 }
 return b;}
Config decodeConfig(ConstBytes b,ConstBytes delays,ConstBytes doppler){require(b.size==configBytes,"Resident config size differs");
Reader r{b};
require(r.u32(0)==11&&r.u32(4)==configBytes,"Resident config schema differs");
Config c;
c.reference.mode=ReferenceMode(r.u32(112));
c.epoch=r.u64(8);
c.fusion.mode=FusionMode(r.u32(20));
c.fusion.beams=r.u32(132);
c.fusion.frequencyHz=r.f64(360);
c.fusion.radiusM=r.f64(464);
c.fusion.element0Rad=r.f64(472);
c.fusion.elementStepRad=r.f64(480);
c.fusion.directPathAzimuthRad=r.f64(488);
c.fusion.directPathNullDb=double(r.u32(508))/1000.0;
const uint32_t fusionManifoldCount=r.u32(616);
require(fusionManifoldCount<=360*8,"Resident surveillance manifold count invalid");
const uint32_t fusionDirectCount=r.u32(620);
require(fusionDirectCount<=8,"Resident surveillance direct-anchor count invalid");
auto& bearing=c.bearing;
bearing.enabled=r.u32(512)!=0;
require(r.u32(512)<=1,"Resident bearing boolean invalid");
bearing.method=BearingMethod(r.u32(516));
 bearing.referenceAnchor=BearingReferenceAnchor(r.u32(600));
bearing.scanBeams=r.u32(520);
bearing.candidatePeaks=r.u32(524);
bearing.guardRadius=r.u32(528);
bearing.trainingRadius=r.u32(532);
bearing.diagonalLoading=r.f64(536);
const uint32_t bearingChannels=r.u32(544);
require(bearingChannels<=8,"Resident bearing mapping count invalid");
for(uint32_t i=0;i<bearingChannels;++i)bearing.channelMapping.push_back(r.u32(548+4*i));
r.zeros(548+4*bearingChannels,4*(8-bearingChannels));
const uint32_t manifoldCount=r.u32(580);require(manifoldCount<=127*8,"Resident bearing manifold count invalid");
 c.replay.maxBytes=r.u64(624);c.replay.maxFrames=r.u32(632);
require(uint64_t(fusionManifoldCount)+manifoldCount+fusionDirectCount<=(configBytes-648-896)/8,
 "Resident measured manifold counts exceed config capacity");
size_t at=648;c.fusion.manifoldResponses.reserve(fusionManifoldCount);
for(uint32_t i=0;i<fusionManifoldCount;++i){c.fusion.manifoldResponses.emplace_back(r.f32(at),r.f32(at+4));at+=8;}
bearing.manifoldResponses.reserve(manifoldCount);
for(uint32_t i=0;i<manifoldCount;++i){bearing.manifoldResponses.emplace_back(r.f32(at),r.f32(at+4));at+=8;}
c.fusion.directResponse.reserve(fusionDirectCount);
for(uint32_t i=0;i<fusionDirectCount;++i){c.fusion.directResponse.emplace_back(r.f32(at),r.f32(at+4));at+=8;}
 const size_t fmHdOffset=configBytes-896;
 const size_t extOffset=configBytes-768;
 const size_t ecaOffset=configBytes-640;
 const size_t fixedOffset=configBytes-600;
 require(at<=fmHdOffset,"Manifold overlaps FM/HD trailer, extension trailer, Sliding ECA or fixed publication plan");
 r.zeros(at,fmHdOffset-at);at=fmHdOffset;
 const uint32_t fmHdEnabled=r.u32(at);
 require(fmHdEnabled<=1u,"Resident FM/HD conditioning boolean invalid");
 if(fmHdEnabled){
  auto& fm=c.reference.fmHdConditioning;
  fm.enabled=true;
  const uint32_t fmFlags=r.u32(at+4);
  require((fmFlags&~3u)==0u,"Resident FM/HD flags invalid");
  fm.hdEnabled=(fmFlags&1u)!=0u;
  fm.remodulateReferenceForEca=(fmFlags&2u)!=0u;
  fm.blockFftSize=r.u32(at+8);
  r.zeros(at+12,4);
  fm.analogPassbandHz=r.f64(at+16);
  fm.analogStopbandHz=r.f64(at+24);
  fm.softFloorRatio=r.f64(at+32);
  fm.maxHdBoostDb=r.f64(at+40);
  fm.hdMinSnrDb=r.f64(at+48);
  fm.hdFlatnessMin=r.f64(at+56);
  fm.hdLocalMedianBandwidthHz=r.f64(at+64);
  fm.hdPeakRegularization=r.f64(at+72);
  r.zeros(at+80,48);
 }else{
  r.zeros(at,128);
 }
 at=extOffset;
 const uint32_t fixedKind=r.u32(fixedOffset),atscFlags=r.u32(fixedOffset+4);
 const uint32_t allowedFlags=(fixedKind==1u?63u:(fixedKind==2u?(59u|64u|128u):59u))|256u;
 require((atscFlags&~allowedFlags)==0u&&(fixedKind==1u||(atscFlags&4u)==0u),"Resident ATSC projection flag invalid");
 c.reference.atscPilotAided=(atscFlags&1u)!=0u;
 c.reference.atscRemodulation=(atscFlags&2u)!=0u;
 c.reference.atscRemodClutterUseRaw=(atscFlags&8u)!=0u;
 c.reference.atscRemodBlankSyncs=(atscFlags&16u)!=0u;
 c.reference.atscRemodWhiten=(atscFlags&32u)!=0u;
 c.omitDisplay=(atscFlags&64u)!=0u;
 c.realOnlyFused=(atscFlags&128u)!=0u;
 c.reference.atscRemodClutterAuto=(atscFlags&256u)!=0u;
 if(c.reference.atscRemodWhiten){
  c.reference.atscRemodWhiteningReg=r.f64(at);
 }else{
  r.zeros(at,8);
 }
 const uint32_t sparseEnabled=r.u32(at+8);
 require(sparseEnabled<=1u,"Resident Sparse ECA-CD boolean invalid");
 if(sparseEnabled){
  c.sparseEcaCd.enabled=true;
  c.sparseEcaCd.minLag=r.i32(at+12);
  c.sparseEcaCd.maxLag=r.i32(at+16);
  c.sparseEcaCd.maxLags=r.u32(at+20);
  c.sparseEcaCd.dopplerHalfSpanBins=r.u32(at+24);
  r.zeros(at+28,4);
  c.sparseEcaCd.diagonalLoading=r.f64(at+32);
  c.sparseEcaCd.minRidgeToMedianRatio=r.f64(at+40);
 }else{
  r.zeros(at+8,40);
 }
 const uint32_t ofdmEnabled=r.u32(at+48);
 require(ofdmEnabled<=1u,"Resident OFDM conditioning boolean invalid");
 if(ofdmEnabled){
  auto& o=c.reference.ofdmConditioning;
  o.enabled=true;
  const uint32_t eqEca=r.u32(at+52);
  require(eqEca<=1u,"Resident OFDM equalizeReferenceForEca boolean invalid");
  o.equalizeReferenceForEca=eqEca!=0u;
  o.blockFftSize=r.u32(at+56);
  o.minMultipathDelayBins=r.u32(at+60);
  o.maxMultipathDelayBins=r.u32(at+64);
  r.zeros(at+68,4);
  o.occupiedBandwidthHz=r.f64(at+72);
  o.reciprocalRegularization=r.f64(at+80);
  o.maxSpectralBoostDb=r.f64(at+88);
  o.localMedianBandwidthHz=r.f64(at+96);
  o.ecaDeconvRegularization=r.f64(at+104);
  r.zeros(at+112,8);
 }else{
  r.zeros(at+48,72);
 }
 r.zeros(at+120,8);
 at=ecaOffset;
 const uint32_t ecaEnabled=r.u32(at);
 require(ecaEnabled<=1u,"Resident Sliding ECA boolean invalid");
 if(ecaEnabled){
  c.slidingEca.enabled=true;
  c.slidingEca.minLag=r.i32(at+4);
  c.slidingEca.maxLag=r.i32(at+8);
  r.zeros(at+12,4);
  c.slidingEca.windowMs=r.f64(at+16);
  c.slidingEca.stepMs=r.f64(at+24);
  c.slidingEca.diagonalLoading=r.f64(at+32);
 }else{
  r.zeros(at,40);
 }
 at=fixedOffset;
 if(fixedKind==1u){
  auto& f=c.coherent;f.enabled=true;
  f.publishPresentationMap=(atscFlags&4u)!=0u;size_t x=at+8;
  f.sourceEpoch=r.u64(x);x+=8;
  f.sourcePlan=r.u64(x);x+=8;
  f.sourceSamplesPerCpi=r.u64(x);x+=8;
  f.localDftPhaseOriginTwiceSamples=r.u64(x);x+=8;
  f.sourceLane=r.u32(x);x+=4;
  f.captureSampleRateHz=r.u32(x);x+=4;
  f.delaySampleRateHz=r.u32(x);x+=4;
  f.delayMotionBins=r.u32(x);x+=4;
  f.dopplerMotionBins=r.u32(x);x+=4;
  f.beamCount=r.u32(x);x+=4;
  f.selectedCandidateLimit=r.u32(x);x+=4;
  f.detectionCapacity=r.u32(x);x+=4;
  f.familyCapacity=r.u32(x);x+=4;
  f.phaseDirection=r.i32(x);x+=4;
  f.minimumDelay=r.i32(x);x+=4;
  f.refineDopplerPhase=r.u32(x);x+=4;
  f.interpolateDelay=r.u32(x);x+=4;
  f.sourceDomainEnabled=r.u32(x);x+=4;
  f.ridge.enabled=r.u32(x);x+=4;
  f.ridge.persistenceCpis=r.u32(x);x+=4;
  f.minimumAbsDopplerHz=r.f64(x);x+=8;
  f.cpiHopSeconds=r.f64(x);x+=8;
  f.delayDriftPerHz=r.f64(x);x+=8;
  f.heterodyneCenterHz=r.f64(x);x+=8;
  f.minimumPilotCoherence=r.f64(x);x+=8;
  f.nominalPfa=r.f64(x);x+=8;
  f.ordinaryPfaFraction=r.f64(x);x+=8;
  f.upstreamSpatialTrials=r.f64(x);x+=8;
  f.familyPfaFraction=r.f64(x);x+=8;
  f.maximumNis=r.f64(x);x+=8;
  f.ridge.toleranceHz=r.f64(x);x+=8;
  f.ridge.minimumDelaySeparationKm=r.f64(x);x+=8;
  const uint32_t count=r.u32(x);require(r.u32(x+4)<=1,"Invalid resident device source");f.deviceSource=r.u32(x+4);x+=8;
  require(count<=8,"Fixed source array exceeds channel count");
  for(uint32_t i=0;i<count;++i){std::array<double,3> pos{};
   for(auto& axis:pos){axis=r.f64(x);x+=8;}f.positionsM.push_back(pos);}
  r.zeros(x,at+448-x);
 }else if(fixedKind==2u){
  auto& f=c.coherent;f.enabled=false;f.deviceSource=true;
  size_t x=at+8;
  f.sourceEpoch=r.u64(x);x+=8;
  f.sourcePlan=r.u64(x);x+=8;
  f.sourceSamplesPerCpi=r.u64(x);x+=8;
  f.sourceLane=r.u32(x);x+=4;
  f.captureSampleRateHz=r.u32(x);x+=4;
  f.delaySampleRateHz=r.u32(x);x+=4;
  require(r.u32(x)==1u,"Invalid shared-source non-canonical marker");x+=4;
  f.cpiHopSeconds=r.f64(x);x+=8;
  r.zeros(x,at+448-x);
 }else{
  require(fixedKind==0u,"Unknown fixed publication plan");
  r.zeros(at+8,440);
 }
 at+=448;
if(c.replay.maxBytes){
 r.zeros(at,configBytes-152-at);at=configBytes-152;
 c.replay.frequencyHz=r.f64(at);c.replay.configuredPfa=r.f64(at+8);
 r.range(at+16,64);std::memcpy(c.replay.sourceHash.data(),b.data+at+16,32);
 std::memcpy(c.replay.rfHash.data(),b.data+at+48,32);
 const auto gains=r.u32(at+80);require(gains<=8,"Resident replay gain count invalid");r.zeros(at+84,4);
 for(uint32_t i=0;i<gains;++i)c.replay.actualGainDb.push_back(r.f64(at+88+8*i));
 r.zeros(at+88+8*gains,8*(8-gains));at+=152;
}
r.zeros(at,configBytes-at);
auto&g=c.geometry;
g.clutterSamples=narrow(r.u64(24));
c.inputChannels=narrow(r.u64(32));
g.channels=narrow(r.u64(40));
require(c.inputChannels&&c.inputChannels<=8&&g.channels&&g.channels<=c.inputChannels,"Resident capture/surveillance dimensions invalid");
g.range=narrow(r.u64(48));
g.doppler=narrow(r.u64(56));
g.delays=narrow(r.u64(64));
c.correlation=narrow(r.u64(72));
g.delayMin=r.i32(80);
g.clutterDelayMin=r.i32(84);
g.clutterBins=narrow(r.u64(88));
c.sampleRate=r.f64(96);
c.middle=r.f64(104);
auto&ref=c.reference;
const uint32_t count=r.u32(116);
require(count&&count<=c.inputChannels,"Resident reference count invalid");
for(uint32_t i=0;i<count;++i)ref.channels.push_back(r.u32(168+4*i));
r.zeros(168+4*count,4*(8-count));
for(uint32_t i=0;i<g.channels;++i)c.surveillanceChannels.push_back(r.u32(200+4*i));
r.zeros(200+4*g.channels,4*(8-g.channels));
ref.analysisSamples=r.u32(120);
ref.analysisInterval=r.u32(124);
ref.powerIterations=r.u32(128);
ref.covarianceSmoothing=r.f64(136);
ref.diagonalLoading=r.f64(144);
ref.bandwidthHz=r.f64(152);
ref.centreHz=r.f64(160);
 auto boolean=[&](size_t at){uint32_t v=r.u32(at);
 require(v<=1,"Resident boolean invalid");
 return v!=0;};
 auto&d=c.detector;
 d.enabled=boolean(232);
 d.guard=r.i32(236);
 d.train=r.i32(240);
 d.minDelay=r.i32(244);
 d.pfa=r.f64(248);
 d.minDoppler=r.f64(256);
 d.centroidDopplerResolution=r.f64(264);
 d.centroidDelay=r.u32(272);
 d.centroidDoppler=r.u32(276);
 d.interpolateDelay=boolean(280);
 d.interpolateDoppler=boolean(284);
 d.integrationCpis=r.u32(496);
 d.integrationMotionBins=r.u32(500);
 d.integrationBeamTolerance=r.u32(504);
 auto&t=c.tracker;
 t.enabled=boolean(288);
 t.capacity=r.u32(292);
 t.m=r.u32(296);
 t.n=r.u32(300);
 t.nDelete=r.u32(304);
 t.initiationMode=TrackerInitiationMode(r.u32(308));
 t.cpi=r.f64(312);
 t.maxAccInit=r.f64(320);
 t.rangeRes=r.f64(328);
 t.lambda=r.f64(336);
 r.zeros(636,4);t.minInitiationSnrDb=r.f64(640);
 t.stationaryClutter=boolean(584);
 t.stationaryPersistenceCpis=r.u32(588);
 t.stationaryMaxDopplerHz=r.f64(592);
 d.currentCpiPreferenceSnr=r.f64(604);
 const uint32_t trackerPolicy=r.u32(612);
 require(!(trackerPolicy&~4u),"Resident tracker policy flags invalid");
 t.normalizedInnovationGate=(trackerPolicy&4u)!=0;
 c.spectrumBins=narrow(r.u64(344));
 c.presence=r.u64(352);
 size_t length=0;
 while(length<96&&b.data[368+length])++length;
 require(length<96,"Resident selector unterminated");
 r.zeros(368+length,96-length);
 c.device.assign(reinterpret_cast<const char*>(b.data+368),length);
 require(g.delays<=65535&&g.doppler<=65535&&delays.size==uint64_t(g.delays)*4&&doppler.size==uint64_t(g.doppler)*8,"Resident axis wire sizes differ");
 Reader dr{delays},fr{doppler};
 for(uint32_t i=0;i<g.delays;++i)c.delayAxis.push_back(dr.i32(size_t(i)*4));
 for(uint32_t i=0;i<g.doppler;++i)c.dopplerAxis.push_back(fr.f64(size_t(i)*8));
 validateConfig(c);
 require(r.u32(16)==c.stages(),"Resident stage mask differs");
 const auto canonical=encodeConfig(c);
 require(std::memcmp(canonical.data(),b.data,configBytes)==0,"Resident config is not canonical");
 return c;}
Hash wire::configHash(const Config& c){const auto config=encodeConfig(c);
blah2::Sha256 hash;
hash.update(config.data(),config.size());
uint8_t scalar[8]{};
Writer w{{scalar,8}};
for(auto v:c.delayAxis){w.u32(0,uint32_t(v));
hash.update(scalar,4);}for(auto v:c.dopplerAxis){w.f64(0,v);
hash.update(scalar,8);}return hash.finishBytes();}
namespace {
std::array<uint8_t,1280> mappingHeader(const Mapping& map,const Config& c,Nonce nonce){std::array<uint8_t,1280> b{};
Writer w{{b.data(),b.size()}};
w.u32(0,1);
w.u32(4,256);
w.u64(8,map.layout.bytes);
w.u32(16,map.layout.count);
w.u64(24,c.epoch);
w.u64(32,nonce[0]);
w.u64(40,nonce[1]);
const auto hash=wire::configHash(c);
w.copy(48,hash.data(),hash.size());
for(uint32_t i=0;i<map.layout.count;++i){const auto& s=map.layout.sections[i];
size_t at=256+32*i;
w.u32(at,s.id);
w.u32(at+4,s.type);
w.u32(at+8,s.elementBytes);
w.u32(at+12,s.access);
w.u64(at+16,s.offset);
w.u64(at+24,s.capacityBytes);}return b;}
}
void initializeMapping(Mapping map,const Config& c,Nonce nonce){require(map.data&&map.size==map.layout.bytes&&map.size>=1280,"Resident mapping initialization shape invalid");
const auto header=mappingHeader(map,c,nonce);
std::memset(map.data,0,map.size);
std::memcpy(map.data,header.data(),header.size());
const auto cb=encodeConfig(c);
Writer{map.bytes(Section::config)}.copy(0,cb.data(),cb.size());
Writer d{map.bytes(Section::delayAxis)},f{map.bytes(Section::dopplerAxis)};
for(size_t i=0;i<c.delayAxis.size();++i)d.u32(4*i,uint32_t(c.delayAxis[i]));
for(size_t i=0;i<c.dopplerAxis.size();++i)f.f64(8*i,c.dopplerAxis[i]);}
void validateMapping(Mapping map,const Config& c,Nonce nonce){require(map.data&&map.size==map.layout.bytes&&map.size>=1280,"Resident mapping validation shape invalid");
const auto expected=mappingHeader(map,c,nonce);
require(std::memcmp(expected.data(),map.data,1280)==0,"Resident header/descriptor/identity mismatch");
const auto config=encodeConfig(c);
const auto cb=map.read(Section::config);
require(cb.size==config.size()&&std::memcmp(config.data(),cb.data,cb.size)==0,"Resident config changed");
Reader d{map.read(Section::delayAxis)},f{map.read(Section::dopplerAxis)};
for(size_t i=0;i<c.delayAxis.size();++i)require(d.i32(4*i)==c.delayAxis[i],"Resident delay axis changed");
for(size_t i=0;i<c.dopplerAxis.size();++i){double value=f.f64(8*i);
require(std::memcmp(&value,&c.dopplerAxis[i],8)==0,"Resident Doppler axis changed");}}
namespace {
template<class T>Span<const T> sectionView(Mapping map,uint64_t presence,Section s){if(!(presence&bit(s)))return {};
auto bytes=map.read(s);
require(bytes.size%sizeof(T)==0,"Resident element width mismatch");
return {reinterpret_cast<const T*>(bytes.data),bytes.size/sizeof(T)};}
}
OutputViews views(Mapping map,const Config& c,const Packet& p){require(p.epoch==c.epoch&&p.mappedBytes==map.layout.bytes&&p.presence==c.presence,"Resident output envelope differs");
const uint64_t visible=outputPresence(c.presence,p.diagnosticPresence);
OutputViews v;
v.doppler={c.dopplerAxis.data(),c.dopplerAxis.size()};
if(!c.coherent.enabled){v.referenceCheckpoint=map.read(Section::referenceCheckpoint);
 v.readyEvidence=map.read(Section::readyEvidence);}
else require(p.phase!=Phase::referenceReady,"Fixed publication has no intermediate output");
v.deviceEvidence=map.read(Section::device);
v.controlEvidence=map.read(Section::controlEvidence);
v.spectrum=sectionView<std::complex<double>>(map,visible,Section::spectrum);
v.spectrumDb=sectionView<double>(map,visible,Section::spectrumDb);
v.frequencies=sectionView<double>(map,visible,Section::frequencies);
v.reference=sectionView<std::complex<double>>(map,visible,Section::fullReference);
 if(p.phase==Phase::referenceReady)return v;
 require(p.phase==Phase::prepared||p.phase==Phase::committed,"Resident outputs unavailable in this phase");
 Reader r{map.read(Section::metrics)};
 require(r.u32(0)==1&&r.u32(4)==128&&r.u64(8)==p.frame.logicalId&&r.u64(16)==p.frame.consumedSequence,"Resident metrics identity mismatch");
 const uint32_t finalCount=c.coherent.enabled?r.u32(88):0;
 r.zeros(c.coherent.enabled?92:88,c.coherent.enabled?4:8);
 const uint32_t cfarDiagnosticCount=r.u32(96),centroidDiagnosticCount=r.u32(100);
 v.availableCpis=r.u32(104);
 require(r.u32(108)<=1,"Resident detector observation flag invalid");
 v.detectorObserved=r.u32(108)!=0;v.evaluatedCells=r.u64(112);r.zeros(120,8);
 require(v.availableCpis>=1&&v.availableCpis<=c.detector.integrationCpis,"Resident temporal history readiness invalid");
 require(r.u32(80)==c.stages()&&r.u32(84)==c.stages(),"Resident completed computational mask differs");
 v.noise=r.f64(24);
 v.maxPower=r.f64(32);
 require(std::isfinite(v.noise)&&std::isfinite(v.maxPower),"Resident nonfinite metrics");
 v.cfarCount=r.u64(40);
 v.centroidCount=r.u64(48);
 v.detectionCount=r.u64(56);
 const uint64_t m=uint64_t(c.geometry.doppler)*c.geometry.delays;
 const uint32_t detectorPasses=c.detector.integrationCpis>2?track_before_detect::detectorPassCount(c.detector.integrationCpis):1;
 require(v.detectorObserved?(c.detector.enabled&&v.evaluatedCells<=m*detectorPasses&&
   v.cfarCount<=v.evaluatedCells):v.evaluatedCells==0,"Resident observed CFAR population invalid");
 require(v.cfarCount<=m*detectorPasses&&v.centroidCount<=v.cfarCount&&v.detectionCount<=v.centroidCount&&v.detectionCount<=m&&
  cfarDiagnosticCount<=m&&cfarDiagnosticCount<=v.cfarCount&&centroidDiagnosticCount<=cfarDiagnosticCount&&centroidDiagnosticCount<=v.centroidCount,
  "Resident detection counts invalid");
 require(c.detector.integrationCpis!=2||v.availableCpis>=2||!v.detectionCount,"Resident warmup produced detections");
 if(!c.detector.enabled)require(!v.cfarCount&&!v.centroidCount&&!v.detectionCount,"Disabled detector produced records");
 v.maps=sectionView<std::complex<float>>(map,visible,Section::maps);
 if(c.realOnlyFused){v.fused={};v.fusedReal=sectionView<double>(map,visible,Section::fused);}
 else{v.fused=sectionView<std::complex<double>>(map,visible,Section::fused);v.fusedReal={};}
 v.selectedComplex=sectionView<std::complex<double>>(map,visible,Section::selectedComplex);
 v.display=sectionView<double>(map,visible,Section::display);
 v.filtered=sectionView<std::complex<double>>(map,visible,Section::filtered);
 v.tail=sectionView<std::complex<double>>(map,visible,Section::tail);
 v.levels=sectionView<double>(map,visible,Section::levels);
 v.unflooredSnr=sectionView<double>(map,visible,Section::unflooredSnr);
 v.detections=sectionView<DetectionRecord>(map,visible,Section::detections);
 v.cfar=sectionView<DetectionRecord>(map,visible,Section::cfar);
 v.centroid=sectionView<DetectionRecord>(map,visible,Section::centroid);
 v.flags=sectionView<uint32_t>(map,visible,Section::flags);
 v.detectionCells=sectionView<uint32_t>(map,visible,Section::detectionCells);
 if(v.detections.data)v.detections.size=size_t(v.detectionCount);
 if(v.cfar.data)v.cfar.size=cfarDiagnosticCount;
 if(v.centroid.data)v.centroid.size=centroidDiagnosticCount;
 if(v.detectionCells.data)v.detectionCells.size=size_t(v.detectionCount);
 if(!c.coherent.enabled&&c.detector.enabled&&c.detector.integrationCpis>1){
  require(v.flags.size==m&&v.detectionCells.size==v.detectionCount,"Resident temporal candidate lineage missing");
  for(size_t i=0;i<v.detectionCells.size;++i){const uint32_t cell=v.detectionCells.data[i];
   require(cell<m,"Resident temporal candidate cell invalid");const uint32_t flags=v.flags.data[cell],bank=(flags>>3)&31;
   require((flags&4)&&bank&&!(bank&(bank-1)),"Resident temporal originating bank ambiguous");
   (void)temporal_candidate::sourceCell(cell,flags,c.geometry.doppler,c.geometry.delays,c.detector.integrationCpis);
   const uint32_t depth=(bank&16)?1:(bank&8)?8:(bank&4)?4:2;
   const int delay=int((flags>>17)&7)-2,doppler=int((flags>>20)&63)-16;
   const auto motion=track_before_detect::decodeMotionBins(c.detector.integrationMotionBins);
   require(depth<=v.availableCpis&&depth<=c.detector.integrationCpis&&
    (depth!=1||c.detector.integrationCpis>2)&&
    std::abs(delay)<=int(motion.delay)&&std::abs(doppler)<=int(motion.doppler)&&
    ((bank!=1u&&bank!=16u)||(!delay&&!doppler)),"Resident temporal support invalid");
  }}
 v.preparedEvidence=map.read(Section::preparedEvidence);
 v.trackerSlot=r.u32(72);
 v.trackerNoOp=r.u32(76)!=0;
 require(r.u32(76)<=1&&v.trackerSlot<=1,"Resident tracker flags invalid");
 if(c.tracker.enabled){v.trackerToken=p.tracker;
 v.trackerCheckpoint=sectionView<uint32_t>(map,visible,v.trackerSlot?Section::tracker1:Section::tracker0);
 v.causalTrace=sectionView<uint32_t>(map,visible,Section::causalTrace);
 const uint64_t words=r.u64(64);
 const uint64_t recordWords=trackerRecordWords(c.tracker),history=trackerHistoryCapacity(c.tracker);
 require(words>=trackerHeaderWords&&words<=v.trackerCheckpoint.size&&(words-trackerHeaderWords)%recordWords==0,"Resident checkpoint used length invalid");
 v.trackerCheckpoint.size=size_t(words);
 const auto* bank=v.trackerCheckpoint.data;
 Reader br{{reinterpret_cast<const uint8_t*>(bank),size_t(words*4)}};
 const uint32_t schema=br.u32(0);
 require(schema==5&&br.u32(108)==uint32_t(c.detector.integrationCpis>1)&&br.u32(4)==recordWords*4&&br.u32(8)==c.tracker.capacity&&br.u32(12)==history&&br.u64(16)<=c.tracker.capacity&&words==trackerHeaderWords+recordWords*br.u64(16)&&br.u64(40)==c.epoch,"Resident tracker checkpoint envelope differs");
 if(!v.trackerNoOp)require(br.u64(48)==p.frame.logicalId&&br.u64(56)==p.frame.consumedSequence,"Resident tracker checkpoint frame differs");
 require(p.tracker.epoch==c.epoch&&p.tracker.generation==p.frame.logicalId&&p.tracker.consumedSequence==p.frame.consumedSequence&&p.tracker.transaction,"Resident prepared token invalid");}else require(!r.u64(64)&&!v.trackerSlot&&!v.trackerNoOp&&same(p.tracker,{}),"Disabled tracker produced checkpoint/token");
 if(c.coherent.enabled){
  validateSource(c,p.frame);
  const auto published=[&](Section section,uint32_t capacity,uint64_t expected){
   auto records=sectionView<uint32_t>(map,visible,section);
   require(records.size==canonical_gpu_detections::bytes(capacity)/4,"Fixed publication capacity mismatch");
   Reader h{{reinterpret_cast<const uint8_t*>(records.data),records.size*4}};
   require(h.u32(0)==canonical_gpu_detections::schema&&!h.u32(4)&&h.u32(8)==finalCount&&h.u32(12)==c.coherent.detectionCapacity&&
    expected<=capacity&&h.u64(16)==p.frame.source.epoch&&h.u64(24)==p.frame.consumedSequence&&
    h.u64(32)==p.frame.logicalId&&h.u64(40)==p.frame.consumedSequence&&h.u32(48)==v.availableCpis&&
    h.u64(64)==p.frame.consumedSequence,"Fixed publication source/count mismatch");
   for(uint32_t i=0;i<8;++i){const auto sequence=h.u64(64+8*i);
    require(i<v.availableCpis?(sequence&&p.frame.consumedSequence-sequence==i):!sequence,
      "Fixed publication support sequence mismatch");}
   records.size=canonical_gpu_detections::bytes(uint32_t(expected))/4;return records;
  };
  v.canonicalDetections=published(Section::canonicalDetections,c.coherent.detectionCapacity,finalCount);
  v.canonicalMeasurements=published(Section::canonicalMeasurements,c.tracker.capacity,
    Reader{{reinterpret_cast<const uint8_t*>(v.trackerCheckpoint.data),v.trackerCheckpoint.size*4}}.u64(16));
  for(size_t i=0;i<v.fixedAccounting.size();++i)v.fixedAccounting[i]=r.u32(128+i*4);
  const size_t at=128+sizeof(v.fixedAccounting);
  v.fixedCoverage={r.u32(at),r.u32(at+4),r.u32(at+8),canonical_gpu_detections::ExclusionReason(r.u32(at+12)),r.u32(at+16)};
  require(canonical_gpu_detections::validAccounting(v.fixedAccounting,v.fixedCoverage,v.availableCpis,finalCount,c.coherent.refineDopplerPhase),
    "Fixed publication disposition counts differ from published records");
  v.detectionCount=finalCount;
  if(c.coherent.publishPresentationMap){
   const auto geom=presentationGeometry(c.geometry.doppler,c.geometry.delays);
   auto pres=sectionView<uint32_t>(map,visible,Section::presentationMap);
   require(pres.data&&pres.size==geom.totalWords,"Presentation map capacity mismatch");
   Reader ph{{reinterpret_cast<const uint8_t*>(pres.data),pres.size*4}};
   require(ph.u32(0)==presentationMapMagic&&ph.u32(4)==geom.outRows&&ph.u32(8)==geom.outCols&&
    ph.u32(12)==geom.stride&&std::isfinite(ph.f64(16))&&std::isfinite(ph.f64(24)),
    "Presentation map header invalid");
   for(uint32_t i=presentationHeaderWords;i<geom.totalWords;++i)
    require((pres.data[i]&0x7f800000u)!=0x7f800000u,"Presentation map cell nonfinite");
   v.presentationMap=pres;
  }
 }
 const size_t atscAt=128+(c.coherent.enabled?sizeof(v.fixedAccounting)+20:0);
 if(c.reference.hasAtscConditioning()){
  for(size_t i=0;i<v.atscPilot.size();++i)v.atscPilot[i]=r.u32(atscAt+i*4);
  conditioning::AtscPilotReceipt::decode(v.atscPilot,c.geometry.clutterSamples,uint32_t(c.sampleRate));
 }
 const size_t clutterAt=atscAt+(c.reference.hasAtscConditioning()?sizeof(v.atscPilot):0);
 const uint32_t clutterValid=r.u32(clutterAt);
 require(clutterValid<=1,"Resident clutter energy flag invalid");
 r.zeros(clutterAt+4,4);
 if(clutterValid==1){
  v.clutterRefMean=r.f64(clutterAt+8);
  v.clutterPreMean=r.f64(clutterAt+16);
  v.clutterPostMean=r.f64(clutterAt+24);
  require(std::isfinite(v.clutterRefMean)&&v.clutterRefMean>=0&&
    std::isfinite(v.clutterPreMean)&&v.clutterPreMean>0&&
    std::isfinite(v.clutterPostMean)&&v.clutterPostMean>=0,"Resident clutter energy invalid");
  v.clutterEnergyAvailable=true;
 }else{
  r.zeros(clutterAt+8,24);
 }
 if(c.reference.atscRemodClutterAuto){
  const size_t guardAt=clutterAt+32;
  const uint32_t guardFlags=r.u32(guardAt);
  require(guardFlags<=3u,"Resident clutter guard flags invalid");
  r.zeros(guardAt+4,4);
  v.clutterGuardUsedRaw=(guardFlags&1u)!=0u;
  if(guardFlags&2u){
   v.clutterGuardDeltaCcrDb=r.f64(guardAt+8);
   require(std::isfinite(v.clutterGuardDeltaCcrDb),"Resident clutter guard delta CCR invalid");
   v.clutterGuardDeltaValid=true;
  }else{
   r.zeros(guardAt+8,8);
  }
 }
 if(c.reference.fmHdConditioning.enabled){
  const size_t fmHdAt=clutterAt+32+(c.reference.atscRemodClutterAuto?16:0);
  const uint32_t fmFlags=r.u32(fmHdAt);
  require(fmFlags<=7u,"Resident FM/HD metrics flags invalid");
  const uint32_t fmMask=r.u32(fmHdAt+4);
  require(fmMask<=63u,"Resident FM/HD active subband mask invalid");
  if(fmFlags&2u){
   v.fmHdMetricsAvailable=true;
   v.fmHdDetailed=true;
   v.fmHdApplied=(fmFlags&1u)!=0u;
   v.fmHdPeakSnrValid=(fmFlags&4u)!=0u;
   v.fmHdActiveSubbandMask=static_cast<uint8_t>(fmMask);
   v.fmHdAnalogAmVarBefore=r.f64(fmHdAt+8);
   v.fmHdAnalogAmVarAfter=r.f64(fmHdAt+16);
   v.fmHdPeakSnrDb=r.f64(fmHdAt+24);
   require(std::isfinite(v.fmHdAnalogAmVarBefore)&&v.fmHdAnalogAmVarBefore>=0.0&&
     std::isfinite(v.fmHdAnalogAmVarAfter)&&v.fmHdAnalogAmVarAfter>=0.0&&
     std::isfinite(v.fmHdPeakSnrDb),"Resident FM/HD metrics values invalid");
   if(v.fmHdPeakSnrValid)require(v.fmHdActiveSubbandMask!=0u,"Resident FM/HD peak SNR requires active subband");
   if(!v.fmHdPeakSnrValid)require(v.fmHdPeakSnrDb==0.0,"Resident FM/HD peak SNR must be zero when absent");
   if(!v.fmHdApplied)require(v.fmHdActiveSubbandMask==0u&&!v.fmHdPeakSnrValid&&
     v.fmHdAnalogAmVarBefore==0.0&&v.fmHdAnalogAmVarAfter==0.0,"Resident FM/HD passthrough payload must be zero");
  }else{
   require(fmFlags==0u&&fmMask==0u,"Resident absent FM/HD metrics flags must be zero");
   r.zeros(fmHdAt+8,24);
  }
 }
 return v;}
}
