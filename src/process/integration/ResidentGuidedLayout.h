#pragma once
#include "process/integration/CoherentReduction.h"
#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace blah2::integration::resident_guided {
using R=CoherentReduction;

// One entry per submitted bank and row. activeFirst is relative to this
// bank's own canonical active-cell array, which is also used by original op1.
// sampleFirst is an index in the cross-bank contiguous dvec2 binding.
struct Row {
  uint32_t bank, firstPoint, activeFirst, count, sampleFirst;
};
struct Bank {
  uint32_t depth=0,sampleBase=0,sampleCount=0,outputs=0;
  bool dense=false;
};
struct Layout {
  std::array<Bank,3> banks{};
  std::vector<Row> rows;
  uint32_t rowCount=0,columns=0,bankMask=0;
  uint32_t logicalPoints=0,sampleCount=0;
};
inline uint32_t narrow(uint64_t n) {
  if(n>UINT32_MAX)throw std::length_error("Resident guided index exceeds device word");
  return uint32_t(n);
}
inline Layout plan(const std::array<const R::Request*,3>& requests) {
  Layout out;
  uint64_t totalSamples=0,wireBytes=0;
  for(size_t i=0;i<requests.size();++i)if(requests[i]){
    const auto& r=*requests[i];
    if(r.depth!=(2u<<i) || r.beamCount || r.rows>128 ||
       (out.rowCount && (out.rowCount!=r.rows||out.columns!=r.columns)))
      throw std::invalid_argument("Resident guided depth or tile geometry differs");
    const uint64_t cells=uint64_t(r.rows)*r.columns;
    if(cells>R::maximumCells||cells>R::maximumBytes/(sizeof(std::complex<double>)*r.depth))
      throw std::length_error("Resident guided sample extent exceeds capacity");
    const auto n=cells*r.depth;
    r.validateResidentMetadata(n);
    if(r.guideValues().size()!=cells)
      throw std::invalid_argument("Resident guided original motion data absent");
    const uint64_t bytes=r.bytesForSamples(n);
    if(bytes>R::maximumBytes-wireBytes)
      throw std::length_error("Resident guided complete batch exceeds capacity");
    wireBytes+=bytes;
    for(const auto& path:r.pathValues())
      for(unsigned age=0;age<r.depth;++age)
        if(path.source[age]!=(uint64_t(path.row)*r.depth+age)*r.columns)
          throw std::invalid_argument("Resident guided path borrows a different row");
    out.rowCount=r.rows;out.columns=r.columns;out.bankMask|=1u<<i;
    out.banks[i]={r.depth,narrow(totalSamples),narrow(n),narrow(r.outputCellsCount()),r.activeValues().empty()};
    totalSamples+=n;
  }
  if(!out.bankMask)throw std::invalid_argument("Empty resident guided tile");
  out.sampleCount=narrow(totalSamples);
  std::array<uint32_t,3> cursor{};
  uint64_t points=0;
  for(uint32_t row=0;row<out.rowCount;++row){
    const auto cellFirst=row*out.columns,cellEnd=cellFirst+out.columns;
    for(uint32_t b=0;b<requests.size();++b)if(requests[b]){
      const auto& bank=out.banks[b]; const auto& r=*requests[b];
      const auto active=r.activeValues();const auto guide=r.guideValues();
      auto first=cursor[b];
      if(bank.dense)cursor[b]=cellEnd;
      else while(cursor[b]<active.size() && active[cursor[b]]<cellEnd)++cursor[b];
      const uint32_t count=cursor[b]-first;
      for(uint32_t j=first;j<cursor[b];++j){
        const uint32_t cell=bank.dense?j:active[j];
        if(cell<cellFirst || (guide[cell]&0x10000u))
          throw std::invalid_argument("Resident projected support differs from guided active cells");
      }
      out.rows.push_back({b,narrow(points),first,count,
                          narrow(bank.sampleBase+uint64_t(row)*bank.depth*out.columns)});
      points+=uint64_t(count)*bank.depth;
    }
  }
  for(unsigned b=0;b<3;++b)if(requests[b]&&cursor[b]!=out.banks[b].outputs)
    throw std::invalid_argument("Resident guided active-cell coverage differs");
  out.logicalPoints=narrow(points);
  return out;
}
} // namespace blah2::integration::resident_guided
