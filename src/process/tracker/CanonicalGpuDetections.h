#pragma once
// Private resident handoff for final detector products. All words are uint32,
// doubles and uint64 values have their low word first. A single validated
// endpoint window supplies the exact sample sequences shared by every family.
#include <array>
#include <cstdint>
namespace canonical_gpu_detections {
inline constexpr uint32_t schema=1, headerWords=32, recordWords=32;
enum Header : uint32_t { version, error, count, capacity, epoch=4, newest=6,
  generation=8, consumed=10, available=12, sequences=16 };
enum Record : uint32_t { delay=0, doppler=2, snr=4, cell=6, spatial=7,
  primary=8, reinforcement=12, familyWords=6 };
enum class ExclusionReason : uint32_t {none,warmup,pilotQuality,conditioningReset};
struct ProducerReceipt {
 uint32_t eligibleMask=0,rankedMask=0,excludedMask=0;
 ExclusionReason exclusionReason=ExclusionReason::none;
 uint32_t selectionCapacity=0;
 bool valid(uint32_t available) const {
  const uint32_t ready=(available>=2?1u:0u)|(available>=4?2u:0u)|(available>=8?4u:0u);
  if(!available||available>8||selectionCapacity>4096||((eligibleMask==0)!=(selectionCapacity==0))||rankedMask!=eligibleMask||(eligibleMask&~ready)||
     (eligibleMask&excludedMask)||(eligibleMask|excludedMask)!=7u)return false;
  switch(exclusionReason){
  case ExclusionReason::none:return !excludedMask;
  case ExclusionReason::warmup:return excludedMask&&eligibleMask==ready;
  case ExclusionReason::pilotQuality:return excludedMask&&!eligibleMask;
  case ExclusionReason::conditioningReset:return excludedMask!=0;
  }
  return false;
 }
};
inline constexpr uint32_t accountingBankWords=16,accountingWords=49;
using Accounting=std::array<uint32_t,accountingWords>;
inline bool validAccounting(const Accounting& receipt,const ProducerReceipt& coverage,uint32_t available,uint32_t detections,bool refineDopplerPhase){
 if(!coverage.valid(available))return false;
 uint64_t published=receipt[48];
 for(uint32_t bank=0;bank<3;++bank){
  const auto* p=receipt.data()+bank*accountingBankWords;
  const uint32_t phases=refineDopplerPhase?(4u<<bank):1u;
  if(p[0]>coverage.selectionCapacity||uint64_t(p[0])*phases!=p[1]||uint64_t(p[5])+p[6]!=p[0]||uint64_t(p[7])+p[8]+p[9]+p[10]!=p[5]||
     uint64_t(p[2])+p[11]!=p[1]||uint64_t(p[4])+p[12]!=p[3]||
     p[3]>p[2]||p[5]>p[4]||p[0]>p[1]||p[13]||p[14]||p[15])return false;
  if(!(coverage.eligibleMask&(1u<<bank))&&(p[0]||p[1]))return false;
  published+=p[10];
 }
 return published==detections;
}
constexpr uint64_t bytes(uint32_t records) {
  return (headerWords+uint64_t(recordWords)*records)*sizeof(uint32_t);
}
// Additional transactional storage beyond the ordinary Stage admission. The
// ridge table rejects saturation before committing the current endpoint.
constexpr uint32_t ridgeCapacity(uint32_t cells,bool enabled) {
  return enabled?(cells<65535u?cells:65535u):0u;
}
constexpr uint64_t trackerStateBytes(uint32_t trackCapacity,uint32_t cells,bool ridge) {
  const uint64_t endpoint=headerWords+uint64_t(recordWords)*trackCapacity;
  return 4u*(8u+2u*endpoint+2u*(1u+5u*uint64_t(ridgeCapacity(cells,ridge))));
}
constexpr uint32_t lineage(uint32_t bank,uint32_t depth,int8_t dx=0,int8_t dy=0) {
  return bank|(depth<<8u)|(uint32_t(uint8_t(dx))<<16u)|(uint32_t(uint8_t(dy))<<24u);
}
}
