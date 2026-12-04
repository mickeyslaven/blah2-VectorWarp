#pragma once
#include "MatchedPeakRank.h"
#include <memory>
namespace blah2::integration {class CoherentPathEvidence;}
namespace blah2::integration::matched_cfar {
// Row geometry is canonical and independent of nomination. Profiles address
// the sealed native aperture; an ascending cell/beam/motion selection on the
// GPU computes translated source and weight offsets only.
struct PlanProfile {
  Profile base;
  int32_t shift=0;
  uint32_t beamStride=0, sourceBaseSlot=0,reserved=0; // one-based pool index; zero means absolute source
};
struct PlanRow {uint32_t first=0,end=0,profiles=0,noiseGain=0;};
struct DescriptorShape {
  uint32_t rows=0,columns=0,depth=0,phases=0;
  uint32_t dx=0,df=0,beams=0,bank=0;
  uint32_t guard=0,training=0,residuals=0,root=0;
  uint32_t alphas=0,axes=0,firstHypothesis=0,sourceSamples=0;
};
struct DescriptorPlan {
  DescriptorShape shape;
  FrameStamp frame;
  std::array<FrameStamp,8> sourceAges{};
  uint32_t nativeWeights=0,weightsPerAge=0;
  bool float32=false;
  double minimumCoherence=0;
  std::array<double,16> offsetsHz{};
  std::vector<PlanRow> rows;
  std::vector<PlanProfile> profiles;
  std::vector<std::complex<double>> pool;
  // Once validated, the full row/motion kernel is shared across frame views.
  // Only this class can create a seal. Source offsets retain fresh bounds
  // checks even when the interpolation tables reuse their verified identity.
  class Geometry {
    friend struct DescriptorPlan;
    DescriptorShape shape_{};
    uint32_t prefix_=0;
    std::array<uint32_t,8> extent_{};
    std::vector<PlanRow> rows_;
    std::vector<PlanProfile> profiles_;
    std::vector<std::complex<double>> constants_;
    Geometry()=default;
  public:
    const auto& rows()const{return rows_;}
    const auto& profiles()const{return profiles_;}
    const auto& constants()const{return constants_;}
  };
private:
  std::shared_ptr<const Geometry> geometry_;
public:
  const auto& geometry()const{return geometry_;}
  size_t poolSize()const{return pool.size()+(geometry_?geometry_->constants_.size():0);}
  uint32_t width() const {return std::min(shape.columns,2*(shape.guard+shape.training)+1);}
  bool valid() const {
    const auto& s=shape;
    if(!frame.valid() || frame.batch || !s.rows || !s.columns || uint64_t(s.rows)*s.columns>CoherentReduction::maximumCells ||
        s.bank>2 || (2u<<s.bank)!=s.depth || (s.phases!=1 && s.phases!=2*s.depth) ||
        s.dx>127 || s.df>127 || s.beams>360 || s.guard>127 || !s.training || s.training>127 || !s.sourceSamples ||
        uint64_t(s.residuals)+s.phases*s.depth>pool.size() || uint64_t(s.root)>=pool.size() ||
        uint64_t(s.alphas)+2*s.training>=pool.size() || uint64_t(s.axes)+s.rows+1>pool.size() ||
        uint64_t(s.firstHypothesis)+uint64_t(std::max(s.beams,1u))*(2*s.dx+1)*(2*s.df+1)*s.phases>UINT32_MAX) return false;
    if(geometry_) {
      if(!rows.empty() || !profiles.empty() || std::memcmp(&s,&geometry_->shape_,sizeof(s)) ||
          pool.size()!=geometry_->prefix_ || pool.size()<s.depth) return false;
      for(uint32_t age=0;age<s.depth;++age) {
        const auto base=pool[age].real();
        if(!std::isfinite(base) || base<0 || base!=std::floor(base) || base>s.sourceSamples ||
            base+geometry_->extent_[age]>s.sourceSamples)return false;
      }
      return true;
    }
    if(rows.size()!=uint64_t(s.rows)*(2*s.dx+1)*(2*s.df+1) ||
        rows.size()*sizeof(PlanRow)+profiles.size()*sizeof(PlanProfile)+pool.size()*16>CoherentReduction::maximumBytes) return false;
    return validTables(nullptr);
  }
private:
  friend class ::blah2::integration::CoherentPathEvidence;
  void sealGeometry(uint32_t prefix) {
    if(geometry_ || prefix<shape.depth || prefix>pool.size() || !valid())
      throw std::invalid_argument("Matched immutable projection geometry invalid");
    auto g=std::shared_ptr<Geometry>(new Geometry());
    if(!validTables(&g->extent_))throw std::invalid_argument("Matched source spans invalid");
    g->shape_=shape;g->prefix_=prefix;g->rows_=std::move(rows);g->profiles_=std::move(profiles);
    g->constants_.assign(pool.begin()+prefix,pool.end());
    // Do not retain the original full-size pool capacity in the frame view.
    std::vector<std::complex<double>>(pool.begin(),pool.begin()+prefix).swap(pool);
    geometry_=std::move(g);
  }
  bool reuseGeometry(const DescriptorPlan& previous) {
    geometry_=previous.geometry_;
    if(geometry_ && valid())return true;
    geometry_.reset();return false;
  }
private:
  bool validTables(std::array<uint32_t,8>* extents)const {
    const auto& s=shape;
    for(const auto& row:rows) {
      if(row.first>row.end || row.end>s.columns) return false;
      if(row.first==row.end) continue;
      if(row.noiseGain>=pool.size() || !(pool[row.noiseGain].real()>0) || !std::isfinite(pool[row.noiseGain].real()) ||
          uint64_t(row.profiles)+s.depth>profiles.size()) return false;
      for(uint32_t age=0;age<s.depth;++age) {
        const auto& t=profiles[row.profiles+age]; const auto& p=t.base;
        const int64_t first=int64_t(p.source)+row.first+t.shift;
        const int64_t end=int64_t(p.source)+row.end+t.shift+uint64_t(p.channels-1)*p.stride+(p.taps?p.taps-1:0);
        if(t.sourceBaseSlot) {
          if(t.sourceBaseSlot!=age+1 || age>=pool.size())return false;
          const auto base=pool[age].real();
          if(!std::isfinite(base) || base<0 || base!=std::floor(base) || base>s.sourceSamples || base+end>s.sourceSamples)return false;
          if(extents && end>=0)(*extents)[age]=std::max((*extents)[age],uint32_t(end));
        } else if(extents)return false;
        if(!p.channels || p.channels>8 || (p.taps && p.taps!=16) || first<0 || end>s.sourceSamples ||
            p.rotation>=pool.size() || (p.correction!=UINT32_MAX && p.correction>=pool.size()) ||
            uint64_t(p.coefficients)+p.taps>pool.size() ||
            (p.weights!=UINT32_MAX && uint64_t(p.weights)+(std::max(1u,s.beams)-1u)*t.beamStride+p.channels>pool.size()) ||
            (p.weights==UINT32_MAX && p.channels!=1)) return false;
      }
    }
    return true;
  }
};
static_assert(sizeof(PlanProfile)==48 && sizeof(PlanRow)==16 && sizeof(DescriptorShape)==64);
} // namespace blah2::integration::matched_cfar
