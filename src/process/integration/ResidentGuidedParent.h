#pragma once
#include "process/integration/ResidentGuidedLayout.h"
#include "process/integration/CoherentReductionWire.h"
#include "process/integration/CafRingDirectPoints.h"
#include <type_traits>
#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace blah2::integration::resident_guided {
class Refused : public std::runtime_error {
 public: using std::runtime_error::runtime_error;
};
inline void expect(bool ok,const char* what){if(!ok)throw Refused(what);}

// Row-owned paths and active cell IDs come from the canonical row builder.
// Tile coordinates are rebased once and all projection destinations independently
// checked against the original row emitter before any request leaves the parent.
class ParentTile {
  std::array<R::Request,3> banks_;
public:
  std::array<const R::Request*,3> requests{};
  Layout geometry;
  ParentTile(const ParentTile&)=delete;
  ParentTile& operator=(const ParentTile&)=delete;
  template<class Packed,class Destinations>
  ParentTile(const std::array<R::Request,3>& full,const Packed& packed,const std::array<bool,3>& enabled,
             uint32_t first,uint32_t end,const Destinations& emitted) {
    expect(first<end && end-first<=128,"Resident tile row range");
    for(unsigned b=0;b<3;++b)if(enabled[b]) {
      const auto& r=full[b];auto& cut=banks_[b];
      expect(r.depth==(2u<<b)&&end<=r.rows&&r.columns&&r.rows<=R::maximumCells/r.columns&&
             packed[b].size()>=end&&r.guideValues().size()==uint64_t(r.rows)*r.columns&&
             !r.beamCount&&r.beamValues().empty(),"Resident parent geometry or owner");
      const uint32_t firstCell=first*r.columns,cells=(end-first)*r.columns;
      const uint64_t sourceFirst=uint64_t(firstCell)*r.depth;
      cut.rows=end-first;cut.columns=r.columns;cut.depth=r.depth;cut.phaseTrials=r.phaseTrials;
      cut.abi=r.abi;cut.minimumCoherence=r.minimumCoherence;cut.rootDepth=r.rootDepth;
      cut.offsetsHz=r.offsetsHz;cut.residualPhase=r.residualPhase;
      cut.borrowedGuidedMotion={r.guideValues().data()+firstCell,cells};
      for(unsigned row=first;row<end;++row) {
        const auto& part=packed[b][row];
        expect(part.active.size()<=r.columns,"Resident row active capacity");
        if(!std::is_sorted(part.active.begin(),part.active.end()) ||
           std::adjacent_find(part.active.begin(),part.active.end())!=part.active.end())
          throw Refused("Resident row active entries are not strictly ascending");
        for(auto cell:part.active) {
          expect(cell/r.columns==row,"Resident row active destination");
          cut.activeCells.push_back(cell-firstCell);
        }
        for(const auto& path:part.paths) {
          expect(path.row==row,"Resident row path identity");
          cut.paths.push_back(path);auto& local=cut.paths.back();
          local.row-=first;
          for(unsigned a=0;a<r.depth;++a){
            expect(local.source[a]==(uint64_t(row)*r.depth+a)*r.columns,"Resident row path source");
            local.source[a]-=sourceFirst;
          }
        }
      }
      if(cut.activeCells.empty()){
        expect(cut.paths.empty(),"Resident empty support with paths");
        continue;
      }
      if(cut.activeCells.size()==cells)cut.activeCells.clear();
      requests[b]=&cut;
    }
    try{geometry=plan(requests);}
    catch(const std::invalid_argument& e){throw Refused(e.what());}
    catch(const std::length_error& e){throw Refused(e.what());}
    if constexpr (std::is_same<Destinations,caf_ring_trial::direct_points::Tile>::value) {
      emitted.verify(geometry,requests);
    } else {
    expect(geometry.logicalPoints==emitted.size(),"Resident projection destination count");
    for(const auto& row:geometry.rows) {
      const auto& b=geometry.banks[row.bank];const auto& r=*requests[row.bank];const auto ids=r.activeValues();
      const uint64_t globalBase=uint64_t(first)*r.columns*r.depth;
      for(uint32_t j=0;j<row.count;++j) {
        const unsigned k=row.activeFirst+j;const unsigned col=(b.dense?k:ids[k])%r.columns;
        for(unsigned a=0;a<r.depth;++a) {
          const auto& actual=emitted[row.firstPoint+j*r.depth+a];
          const uint64_t want=globalBase+row.sampleFirst-b.sampleBase+uint64_t(a)*r.columns+col;
          expect(actual.bank==row.bank&&actual.sample==want,"Resident original emitted destination mismatch");
        }
      }
    }
    }
  }
};

class ParentResults {
  std::array<std::vector<R::Cell>,3> results_;
  std::array<uint64_t,3> limits_{};
public:
  ParentResults(uint64_t cells,const std::array<bool,3>& enabled) {
    const size_t count=std::count(enabled.begin(),enabled.end(),true);
    expect(count&&cells<=R::maximumBytes/(count*sizeof(R::Cell)),"Resident provisional output capacity");
    for(unsigned b=0;b<3;++b)if(enabled[b]){results_[b].reserve(cells);limits_[b]=cells;}
  }
  void append(const ParentTile& tile,const std::array<std::vector<R::Cell>,3>& returned) {
    // Caller discards this entire object on any error. Check all bank records
    // before extending the known prefix; accepted vectors already have capacity.
    for(unsigned b=0;b<3;++b) {
      auto* r=tile.requests[b];const auto& rows=returned[b];
      expect(rows.size()==(r?r->outputCellsCount():0)&&rows.size()<=limits_[b]-results_[b].size(),
             "Resident returned bank extent");
      if(r)for(const auto& c:rows)
        expect(!c.reserved&&coherent_gpu::validCell(c,*r),"Resident bank needs canonical output recovery");
    }
    for(unsigned b=0;b<3;++b)results_[b].insert(results_[b].end(),returned[b].begin(),returned[b].end());
  }
  R::View<R::Cell> get(unsigned b,const R::Request& full)const {
    const auto& rows=results_.at(b);
    expect(rows.size()==full.outputCellsCount(),"Resident bank completeness");
    return {rows.data(),rows.size()};
  }
};
} // namespace blah2::integration::resident_guided
