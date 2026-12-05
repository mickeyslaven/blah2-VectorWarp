#pragma once
#include "MatchedFamilyCfar.h"
namespace blah2::integration::matched_cfar {
constexpr uint32_t rankOperation=11;
constexpr uint64_t rankCapability=UINT64_C(1)<<37;
struct Peak { double ratio=0; uint32_t cell=0, valid=0; };
struct RankShape {
  uint32_t rows=0, columns=0, base=0, words=0, guard=0, training=0, rowLimit=0, keep=0;
  int32_t minDelay=0; uint32_t selected=0;
  double minDoppler=0;
  uint32_t padded() const { uint32_t n=1; while(n<columns && n<8192) n*=2; return n; }
  uint32_t cells() const {return rows*columns;}
  uint64_t recordBytes() const { return uint64_t(rows)*padded()*sizeof(Peak); }
  bool valid() const { return rows && columns && columns<=8192 && uint64_t(rows)*columns<=CoherentReduction::maximumCells &&
    (words==4 || words==5 || words==8 || words==14) && guard<=127 && training && training<=127 && rowLimit && rowLimit<=4096 &&
    keep && keep<=4096 && selected<=keep && std::isfinite(minDoppler) && minDoppler>=0; }
};
static_assert(sizeof(Peak)==16 && sizeof(RankShape)==48);
struct RankRequest {
  RankShape shape{};
  // Native integer delay bins, Doppler in Hz, then count-indexed alpha.
  std::vector<double> axes;
  const uint32_t* maxima=nullptr;
  size_t words=0;
  FrameStamp frame{};
  bool validAxes() const {
    if(!shape.valid() || axes.size()!=uint64_t(shape.columns)+shape.rows+2*shape.training+1 ||
        !std::all_of(axes.begin(),axes.end(),[](double x){return std::isfinite(x);})) return false;
    for(uint32_t c=0;c<shape.columns;++c)
      if(std::trunc(axes[c])!=axes[c] || (c && axes[c]!=axes[c-1]+1.)) return false;
    for(uint32_t r=1;r<shape.rows;++r) if(!(axes[shape.columns+r]>axes[shape.columns+r-1])) return false;
    for(uint32_t n=1;n<=2*shape.training;++n) if(axes[shape.columns+shape.rows+n]<0.) return false;
    return true;
  }
  bool validHost() const {
    return validAxes() && maxima && !shape.base && words==uint64_t(shape.cells())*shape.words;
  }
};
struct Ranked { std::vector<Peak> peaks; uint32_t total=0; };
inline bool validRanked(const RankShape& s,const Ranked& r) {
  if(r.total>s.cells() || r.peaks.size()!=std::min(r.total,s.keep)) return false;
  for(size_t i=0;i<r.peaks.size();++i) {
    const auto& p=r.peaks[i];
    if(p.valid!=1 || p.cell>=s.cells() || !std::isfinite(p.ratio) || p.ratio<0) return false;
    if(i && !(r.peaks[i-1].ratio>p.ratio || (r.peaks[i-1].ratio==p.ratio && r.peaks[i-1].cell<p.cell))) return false;
  }
  return true;
}
class PeakBackend {
public:
  virtual ~PeakBackend()=default;
  virtual bool matchedPeakRankAvailable() const noexcept=0;
  virtual bool rankMatchedPeaks(const RankRequest&,Ranked&)=0;
};
} // namespace blah2::integration::matched_cfar
