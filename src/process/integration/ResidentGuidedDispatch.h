#pragma once
#include "process/integration/CoherentReductionMetadata.h"
#include "process/integration/CoherentReductionWire.h"
#include "process/integration/ResidentGuidedLayout.h"
#include "process/integration/GuidedPathCodec.h"
#include <algorithm>
#include <cstring>

// This object owns packed metadata only. The source binding is a VRAM buffer
// supplied by the producer on this same device and protected through the fence.
namespace blah2::integration::resident_guided {
struct Dispatch {
  struct Bank {
    uint32_t slot;
    coherent_gpu::ReductionPush push;
  };
  std::vector<Bank> banks;
  std::vector<uint32_t> metadata;
  uint64_t outputBytes=0;
};

inline Dispatch prepare(const std::array<const R::Request*,3>& requests, const Layout& geometry) {
  using namespace coherent_gpu;
  Dispatch out;
  struct Offsets { uint32_t path,beam,guide,active; };
  std::array<Offsets,3> offsets{};
  uint64_t words=0;
  for(unsigned b=0;b<3;++b)if(requests[b]) {
    const auto& r=*requests[b];
    const auto& bank=geometry.banks[b];
    const uint32_t path=(shaderHeaderWords+r.rows+2u)&~1u;
    const uint32_t beam=narrow(path+uint64_t(r.pathValues().size())*shaderPathWords);
    const uint32_t guide=narrow(uint64_t(beam)+r.beamValues().size());
    const uint32_t active=narrow(uint64_t(guide)+r.guideValues().size());
    offsets[b]={path,beam,guide,active};
    out.banks.push_back({b,{bank.outputs,r.columns,r.depth,r.phaseTrials,path,narrow(words),bank.sampleBase,
                              narrow(out.outputBytes/4),0}});
    words+=(uint64_t(active)+r.activeValues().size()+1u)&~UINT64_C(1);
    out.outputBytes+=uint64_t(bank.outputs)*sizeof(CompactCell);
  }
  const uint64_t bytes=words*4+uint64_t(geometry.sampleCount)*16+out.outputBytes;
  if(bytes>R::maximumBytes)throw std::length_error("Resident reduction binding capacities exceed original ceiling");
  out.metadata.resize(words);
  for(const auto& bank:out.banks) {
    const auto b=bank.slot;const auto& r=*requests[b];const auto& at=offsets[b];
    // The bounded geometry builder already rejected a sentinel in the active set.
    metadata::pack(out.metadata.data()+bank.push.metadataBase,r,r.activeValues(),at.path,at.beam,at.guide,at.active,
                   metadata::canonicalTransformDirection(r),false,true);
  }
  return out;
}

struct Transaction {
  const std::array<const R::Request*,3> requests;
  const Layout geometry;
  const Dispatch dispatch;
  const std::array<compact_paths::Group,3>* compactGroups=nullptr;
  explicit Transaction(const std::array<const R::Request*,3>& requests,
                       const std::array<compact_paths::Group,3>* groups=nullptr)
    :requests(requests),geometry(plan(requests)),dispatch(prepare(requests,geometry)),compactGroups(groups){}
};

// Caller owns the immutable inputs and submits no canonical bank until every
// returned bank has passed this validation. A repair requires authoritative
// scalar samples and hence declines this resident transaction for normal replay.
inline bool expand(const std::array<const R::Request*,3>& requests,const Dispatch& dispatch,
                   const void* mapped,size_t bytes,std::array<std::vector<R::Cell>,3>& result) {
  if(!mapped || bytes!=dispatch.outputBytes)return false;
  std::array<std::vector<R::Cell>,3> staged;
  for(const auto& bank:dispatch.banks) {
    const auto& r=*requests[bank.slot];
    const auto* source=static_cast<const unsigned char*>(mapped)+uint64_t(bank.push.outputBase)*4;
    auto& rows=staged[bank.slot];rows.reserve(bank.push.count);
    for(uint32_t i=0;i<bank.push.count;++i) {
      coherent_gpu::CompactCell packed;std::memcpy(&packed,source+i*sizeof(packed),sizeof(packed));
      R::Cell cell;
      if(!coherent_gpu::expandCompact(packed,r,cell)||cell.reserved)return false;
      rows.push_back(cell);
    }
  }
  result.swap(staged);
  return true;
}
} // namespace blah2::integration::resident_guided
