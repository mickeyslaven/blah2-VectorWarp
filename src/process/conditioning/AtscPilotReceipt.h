#pragma once
#include "AtscPilotProjector.h"
#include "AtscPilotQuality.h"
#include <array>
#include <cstring>
#include <string_view>

namespace blah2::conditioning {
struct AtscPilotReceipt {
 using Words=std::array<uint32_t,22>;
 static constexpr const char* kReasons[]={
  "not_observed","pilot_unqualified","cfo_refinement_unqualified",
  "cfo_lock_acquiring","cfo_step_unqualified","insufficient_samples","cfo_unqualified","non_finite_input",
  "heldout_suppression_unqualified","removed_power_unqualified","qualified_pilot_projection",
  "insufficient_bandwidth_for_8vsb_remod","insufficient_pilot_samples","zero_input_energy",
  "cfo_estimation_failed","insufficient_symbols","field_sync_not_locked",
  "insufficient_symbols_after_lock","field_sync_lost_after_refinement","field_sync_corr_below_threshold",
  "channel_estimation_failed","cpi_exceeds_max_eq_blocks","mer_below_threshold",
  "remod_correlation_below_threshold","remod_energy_zero","direct_path_gain_invalid",
  "qualified_atsc_full_remodulation","qualified_pilot_projection_hold","qualified_atsc_full_remodulation_hold"
 };
 static constexpr uint32_t kReasonCount=sizeof(kReasons)/sizeof(kReasons[0]);
 static constexpr uint32_t kQualifiedPilotReason=10u;
 static constexpr uint32_t kQualifiedRemodReason=26u;
 static constexpr uint32_t kQualifiedPilotHoldReason=27u;
 static constexpr uint32_t kQualifiedRemodHoldReason=28u;
 static uint32_t encodeReason(std::string_view reason)noexcept{
  for(uint32_t i=1u;i<kReasonCount;++i)
   if(reason==kReasons[i])return i;
  return 1u;
 }
 AtscPilotQuality::Metrics quality{};
 AtscPilotProjector::Metrics projection{};
 void stampQuality(uint64_t first,uint32_t stride,double groupDelay){
  auto& q=quality;
  if(!q.observedSamples||!stride||!std::isfinite(groupDelay)||groupDelay<0||
     q.observedSamples-1>(UINT64_MAX-first)/stride)
   throw std::invalid_argument("ATSC observed acquisition interval invalid");
  q.firstInputSample=first;q.endInputSample=first+(q.observedSamples-1)*stride;
  q.inputSamplesPerOutput=stride;q.groupDelayInputSamples=groupDelay;
 }
 static AtscPilotReceipt decode(const Words& s,uint32_t n,uint32_t rate){
  const bool appliedReason=(s[5]==kQualifiedPilotReason||s[5]==kQualifiedPilotHoldReason||
                            s[5]==kQualifiedRemodReason||s[5]==kQualifiedRemodHoldReason);
  if(s[0]>1||s[1]>s[0]||s[4]>s[7]||s[7]>1||!s[5]||s[5]>=kReasonCount||s[6]!=uint32_t(appliedReason)||
     (s[6]&&(!s[1]||s[3]))||s[3]>=3||(!s[0]&&s[2])||(s[1]&&s[2]<3))
   throw std::invalid_argument("ATSC final conditioning status invalid");
  auto real=[&](uint32_t at){double v;std::memcpy(&v,s.data()+at,sizeof(v));
   if(!std::isfinite(v))throw std::invalid_argument("ATSC final conditioning scalar invalid");
   return v;};
  AtscPilotReceipt out;auto& q=out.quality;auto& p=out.projection;
  q.available=s[7];q.pilotCandidate=s[4];q.cfoHz=real(8);q.coherence=real(14);q.pilotToResidualDb=real(20);
  q.observedSamples=std::min(size_t(n),16*std::max<size_t>(1,rate/4000));
  p.available=(s[5]>=6&&s[5]<=10)||s[5]==kQualifiedPilotHoldReason||s[5]==kQualifiedRemodHoldReason||(s[7]!=0&&s[5]>=11);p.qualified=p.applied=s[6];p.cfoLocked=s[1];p.qualifiedCpis=s[2];p.failedCpis=s[3];
  p.coarseCfoHz=q.cfoHz;p.residualCfoHz=real(10);p.cfoHz=real(12);p.samples=n;p.reason=kReasons[s[5]];
  p.heldoutSuppressionDb=real(16);p.removedPowerFraction=real(18);
  const double minHeldoutDb=(s[5]==kQualifiedPilotHoldReason)?4.0:6.0;
  if(q.coherence<0||q.coherence>1||q.pilotCandidate!=(q.available&&q.coherence>=.7)||
    (p.applied&&(p.heldoutSuppressionDb<minHeldoutDb||p.removedPowerFraction>0.25||
                 !(p.removedPowerFraction>std::numeric_limits<double>::epsilon()))))
   throw std::invalid_argument("ATSC final qualification contradicts measured values");
  return out;
 }
};
}
