#pragma once
#include "AtscPilotProjector.h"
#include "AtscPilotQuality.h"
#include <array>
#include <cstring>

namespace blah2::conditioning {
struct AtscPilotReceipt {
 using Words=std::array<uint32_t,22>;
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
  static constexpr const char* reasons[]={"not_observed","pilot_unqualified","cfo_refinement_unqualified",
   "cfo_lock_acquiring","cfo_step_unqualified","insufficient_samples","cfo_unqualified","non_finite_input",
   "heldout_suppression_unqualified","removed_power_unqualified","qualified_pilot_projection"};
  if(s[0]>1||s[1]>s[0]||s[4]>s[7]||s[7]>1||!s[5]||s[5]>=11||s[6]!=uint32_t(s[5]==10)||
     (s[6]&&(!s[1]||s[3]))||s[3]>=3||(!s[0]&&s[2])||(s[1]&&s[2]<3))
   throw std::invalid_argument("ATSC final conditioning status invalid");
  auto real=[&](uint32_t at){double v;std::memcpy(&v,s.data()+at,sizeof(v));
   if(!std::isfinite(v))throw std::invalid_argument("ATSC final conditioning scalar invalid");
   return v;};
  AtscPilotReceipt out;auto& q=out.quality;auto& p=out.projection;
  q.available=s[7];q.pilotCandidate=s[4];q.cfoHz=real(8);q.coherence=real(14);q.pilotToResidualDb=real(20);
  q.observedSamples=std::min(size_t(n),16*std::max<size_t>(1,rate/4000));
  p.available=s[5]>=6;p.qualified=p.applied=s[6];p.cfoLocked=s[1];p.qualifiedCpis=s[2];p.failedCpis=s[3];
  p.coarseCfoHz=q.cfoHz;p.residualCfoHz=real(10);p.cfoHz=real(12);p.samples=n;p.reason=reasons[s[5]];
  p.heldoutSuppressionDb=real(16);p.removedPowerFraction=real(18);
  if(q.coherence<0||q.coherence>1||q.pilotCandidate!=(q.available&&q.coherence>=.7)||
    (p.applied&&(p.heldoutSuppressionDb<6||p.removedPowerFraction>0.25||
                 !(p.removedPowerFraction>std::numeric_limits<double>::epsilon()))))
   throw std::invalid_argument("ATSC final qualification contradicts measured values");
  return out;
 }
};
}
