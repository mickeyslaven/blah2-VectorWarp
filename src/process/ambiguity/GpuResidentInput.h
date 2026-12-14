#pragma once
#include "GpuResidentBackend.h"
#include "data/CanonicalSignal.h"
#include "data/PhaseSnapshot.h"
#include <memory>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <thread>

namespace blah2::resident {

struct FusedImportTiming {
  uint64_t expandNs = 0u;
  uint64_t metricsNs = 0u;
  bool tiled = false;
};

inline bool hostImportTiledEnabled() noexcept {
  const char* v = std::getenv("VW_OPT_HOST_IMPORT_TILED");
  return v && v[0] == '1' && v[1] == '\0';
}

inline uint64_t importNowNs() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

// The prepared views expire with the transaction. Produce an owning snapshot
// in final row order. Never cross the FFT shift boundary within a group of adjacent bins.
template<class Rows, class MapType>
Rows importPhaseRows(const MapType& model, Span<const std::complex<float>> input,
                     bool tiled = false) {
 const auto rows=model.rows(), cols=model.cols();
 if(!rows || !cols || !input.data || input.size!=uint64_t(rows)*cols)
  throw std::invalid_argument("Resident phase map geometry differs");
 Rows data(rows);
 for(auto& row:data)row.reserve(cols);
 const uint32_t shift=(rows/2+1)%rows;
 if(tiled){
  constexpr uint32_t kRowTile=16u;
  constexpr uint32_t kColTile=64u;
  for(uint32_t r=0;r<rows;){
   const uint32_t src=uint32_t((uint64_t(r)+shift)%rows);
   const uint32_t n=std::min({kRowTile,rows-r,rows-src});
   auto* block=data.data()+r;
   for(uint32_t c0=0;c0<cols;c0+=kColTile){
    const uint32_t c1=std::min(cols,c0+kColTile);
    for(uint32_t c=c0;c<c1;++c){
     const auto* bins=input.data+size_t(c)*rows+src;
     for(uint32_t k=0;k<n;++k)block[k].emplace_back(bins[k]);
    }
   }
   r+=n;
  }
  return data;
 }
 for(uint32_t r=0;r<rows;){
  const uint32_t src=uint32_t((uint64_t(r)+shift)%rows);
  const uint32_t n=std::min({4u,rows-r,rows-src});
  // A fixed trip count lets the compiler unroll full groups. Only the
  // tails at the shift boundary and the end of the map need scalar rows.
  if(n==4){
   auto* block=data.data()+r;
   for(uint32_t c=0;c<cols;++c){
    const auto* bins=input.data+size_t(c)*rows+src;
    for(unsigned k=0;k<4;++k)block[k].emplace_back(bins[k]);
   }
  }else for(uint32_t k=0;k<n;++k){
   auto& row=data[r+k];
   for(uint32_t c=0;c<cols;++c)row.emplace_back(input.data[size_t(c)*rows+src+k]);
  }
  r+=n;
 }
 return data;
}

template<class MapType>
std::unique_ptr<MapType> importPhaseMap(const MapType& model, Span<const std::complex<float>> input,
                                        bool tiled = false) {
 return std::make_unique<MapType>(model,importPhaseRows<typename MapType::Rows>(model,input,tiled));
}

inline std::shared_ptr<const PhaseSnapshot> importCompactPhaseMap(
 const Map<std::complex<double>>& model, Span<const std::complex<float>> input,
 bool tiled = false) {
 return std::make_shared<const PhaseSnapshot>(model,importPhaseRows<PhaseSnapshot::Rows>(model,input,tiled));
}

namespace detail {
// Random-access transform iterators so std::vector(first, last) allocates
// exact row capacity once and constructs elements in-place without a prior
// zero-initialization pass or per-element capacity checks.
struct FusedComplexIter {
 using iterator_category=std::random_access_iterator_tag;
 using value_type=std::complex<double>;
 using difference_type=std::ptrdiff_t;
 using pointer=const value_type*;
 using reference=value_type;
 const std::complex<double>* ptr;
 value_type operator*() const noexcept { return {ptr->real(), 0.0}; }
 value_type operator[](difference_type n) const noexcept { return {ptr[n].real(), 0.0}; }
 FusedComplexIter& operator++() noexcept { ++ptr; return *this; }
 FusedComplexIter operator++(int) noexcept { auto t=*this; ++ptr; return t; }
 FusedComplexIter& operator--() noexcept { --ptr; return *this; }
 FusedComplexIter operator--(int) noexcept { auto t=*this; --ptr; return t; }
 FusedComplexIter& operator+=(difference_type n) noexcept { ptr+=n; return *this; }
 FusedComplexIter& operator-=(difference_type n) noexcept { ptr-=n; return *this; }
 FusedComplexIter operator+(difference_type n) const noexcept { return {ptr+n}; }
 FusedComplexIter operator-(difference_type n) const noexcept { return {ptr-n}; }
 friend FusedComplexIter operator+(difference_type n, FusedComplexIter it) noexcept { return {it.ptr+n}; }
 difference_type operator-(const FusedComplexIter& o) const noexcept { return ptr-o.ptr; }
 bool operator==(const FusedComplexIter& o) const noexcept { return ptr==o.ptr; }
 bool operator!=(const FusedComplexIter& o) const noexcept { return ptr!=o.ptr; }
 bool operator<(const FusedComplexIter& o) const noexcept { return ptr<o.ptr; }
 bool operator<=(const FusedComplexIter& o) const noexcept { return ptr<=o.ptr; }
 bool operator>(const FusedComplexIter& o) const noexcept { return ptr>o.ptr; }
 bool operator>=(const FusedComplexIter& o) const noexcept { return ptr>=o.ptr; }
};
struct FusedRealIter {
 using iterator_category=std::random_access_iterator_tag;
 using value_type=std::complex<double>;
 using difference_type=std::ptrdiff_t;
 using pointer=const value_type*;
 using reference=value_type;
 const double* ptr;
 value_type operator*() const noexcept { return {*ptr, 0.0}; }
 value_type operator[](difference_type n) const noexcept { return {ptr[n], 0.0}; }
 FusedRealIter& operator++() noexcept { ++ptr; return *this; }
 FusedRealIter operator++(int) noexcept { auto t=*this; ++ptr; return t; }
 FusedRealIter& operator--() noexcept { --ptr; return *this; }
 FusedRealIter operator--(int) noexcept { auto t=*this; --ptr; return t; }
 FusedRealIter& operator+=(difference_type n) noexcept { ptr+=n; return *this; }
 FusedRealIter& operator-=(difference_type n) noexcept { ptr-=n; return *this; }
 FusedRealIter operator+(difference_type n) const noexcept { return {ptr+n}; }
 FusedRealIter operator-(difference_type n) const noexcept { return {ptr-n}; }
 friend FusedRealIter operator+(difference_type n, FusedRealIter it) noexcept { return {it.ptr+n}; }
 difference_type operator-(const FusedRealIter& o) const noexcept { return ptr-o.ptr; }
 bool operator==(const FusedRealIter& o) const noexcept { return ptr==o.ptr; }
 bool operator!=(const FusedRealIter& o) const noexcept { return ptr!=o.ptr; }
 bool operator<(const FusedRealIter& o) const noexcept { return ptr<o.ptr; }
 bool operator<=(const FusedRealIter& o) const noexcept { return ptr<=o.ptr; }
 bool operator>(const FusedRealIter& o) const noexcept { return ptr>o.ptr; }
 bool operator>=(const FusedRealIter& o) const noexcept { return ptr>=o.ptr; }
};
}

template<class MapType>
std::shared_ptr<MapType> importFusedMap(const MapType& model, Span<const std::complex<double>> input,
 bool* metricsComputed = nullptr, FusedImportTiming* timing = nullptr, bool tiled = false) {
 if(metricsComputed)*metricsComputed=false;
 if(timing){*timing={};timing->tiled=tiled;}
 if(!input.data || input.size!=uint64_t(model.rows())*model.cols())
  throw std::runtime_error("Resident fused product geometry differs");
 const auto rows=model.rows(), cols=model.cols();
 typename MapType::Rows data;
 data.reserve(rows);
 typename MapType::MetricAccumulator metrics;
 bool allFinite=true;
 const auto* src=input.data;
 if(tiled && metricsComputed){
  const uint64_t t0=timing?importNowNs():0u;
  for(uint32_t r=0;r<rows;++r){
   data.emplace_back();
   auto& row=data.back();
   row.reserve(cols);
   if(allFinite){
    for(uint32_t c=0;c<cols;++c){
     const double realVal=src[c].real();
     row.emplace_back(realVal, 0.0);
     if(std::isfinite(realVal))metrics.add({realVal,0.0});
     else{
      allFinite=false;
      for(++c;c<cols;++c)row.emplace_back(src[c].real(), 0.0);
      break;
     }
    }
   }else{
    for(uint32_t c=0;c<cols;++c)row.emplace_back(src[c].real(), 0.0);
   }
   src+=cols;
  }
  auto result=std::make_shared<MapType>(model,std::move(data));
  if(allFinite){
   metrics.apply(*result);
   *metricsComputed=true;
  }
  if(timing){
   const uint64_t t1=importNowNs();
   timing->expandNs=(t1>=t0)?(t1-t0):0u;
  }
  return result;
 }
 for(uint32_t r=0;r<rows;++r){
  // Imaginary words contain beam IDs, never measured phase.
  const uint64_t te0=timing?importNowNs():0u;
  data.emplace_back(detail::FusedComplexIter{src}, detail::FusedComplexIter{src+cols});
  const uint64_t te1=timing?importNowNs():0u;
  if(timing && te1>=te0)timing->expandNs+=(te1-te0);
  if(metricsComputed && allFinite){
   for(uint32_t c=0;c<cols;++c){
    const double realVal=src[c].real();
    if(std::isfinite(realVal))metrics.add({realVal,0.0});
    else { allFinite=false; break; }
   }
   const uint64_t tm1=timing?importNowNs():0u;
   if(timing && tm1>=te1)timing->metricsNs+=(tm1-te1);
  }
  src+=cols;
 }
 const uint64_t tf0=timing?importNowNs():0u;
 auto result=std::make_shared<MapType>(model,std::move(data));
 const uint64_t tf1=timing?importNowNs():0u;
 if(timing && tf1>=tf0)timing->expandNs+=(tf1-tf0);
 if(metricsComputed && allFinite){
  metrics.apply(*result);
  *metricsComputed=true;
  const uint64_t tf2=timing?importNowNs():0u;
  if(timing && tf2>=tf1)timing->metricsNs+=(tf2-tf1);
 }
 return result;
}

template<class MapType>
std::shared_ptr<MapType> importFusedRealMap(const MapType& model, Span<const double> input,
 bool* metricsComputed = nullptr, FusedImportTiming* timing = nullptr, bool tiled = false) {
 if(metricsComputed)*metricsComputed=false;
 if(timing){*timing={};timing->tiled=tiled;}
 if(!input.data || input.size!=uint64_t(model.rows())*model.cols())
  throw std::runtime_error("Resident real-only fused product geometry differs");
 const auto rows=model.rows(), cols=model.cols();
 typename MapType::Rows data;
 data.reserve(rows);
 typename MapType::MetricAccumulator metrics;
 bool allFinite=true;
 const auto* src=input.data;
 if(tiled && metricsComputed){
  const uint64_t t0=timing?importNowNs():0u;
  for(uint32_t r=0;r<rows;++r){
   data.emplace_back();
   auto& row=data.back();
   row.reserve(cols);
   if(allFinite){
    for(uint32_t c=0;c<cols;++c){
     const double realVal=src[c];
     row.emplace_back(realVal, 0.0);
     if(std::isfinite(realVal))metrics.add({realVal,0.0});
     else{
      allFinite=false;
      for(++c;c<cols;++c)row.emplace_back(src[c], 0.0);
      break;
     }
    }
   }else{
    for(uint32_t c=0;c<cols;++c)row.emplace_back(src[c], 0.0);
   }
   src+=cols;
  }
  auto result=std::make_shared<MapType>(model,std::move(data));
  if(allFinite){
   metrics.apply(*result);
   *metricsComputed=true;
  }
  if(timing){
   const uint64_t t1=importNowNs();
   timing->expandNs=(t1>=t0)?(t1-t0):0u;
  }
  return result;
 }
 for(uint32_t r=0;r<rows;++r){
  const uint64_t te0=timing?importNowNs():0u;
  data.emplace_back(detail::FusedRealIter{src}, detail::FusedRealIter{src+cols});
  const uint64_t te1=timing?importNowNs():0u;
  if(timing && te1>=te0)timing->expandNs+=(te1-te0);
  if(metricsComputed && allFinite){
   for(uint32_t c=0;c<cols;++c){
    const double realVal=src[c];
    if(std::isfinite(realVal))metrics.add({realVal,0.0});
    else { allFinite=false; break; }
   }
   const uint64_t tm1=timing?importNowNs():0u;
   if(timing && tm1>=te1)timing->metricsNs+=(tm1-te1);
  }
  src+=cols;
 }
 const uint64_t tf0=timing?importNowNs():0u;
 auto result=std::make_shared<MapType>(model,std::move(data));
 const uint64_t tf1=timing?importNowNs():0u;
 if(timing && tf1>=tf0)timing->expandNs+=(tf1-tf0);
 if(metricsComputed && allFinite){
  metrics.apply(*result);
  *metricsComputed=true;
  const uint64_t tf2=timing?importNowNs():0u;
  if(timing && tf2>=tf1)timing->metricsNs+=(tf2-tf1);
 }
 return result;
}

// Shared by Coordinator and CPU boundary tests. Validate the complete capture
// before copying; preserve canonical capture order, including the reference.
namespace detail {
inline bool finiteRange(const std::complex<double>* data, size_t n) noexcept {
  for (size_t i = 0; i < n; ++i) {
    if (!std::isfinite(data[i].real()) || !std::isfinite(data[i].imag()))
      return false;
  }
  return true;
}
template<class V>
auto copySamplesAndCheck(const V& v,std::complex<double>* dst,size_t n,int)->decltype(v.data(),bool()){
 if(!n)return true;
 if(v.data()){
  constexpr size_t kTile=4096;
  const auto* src=v.data();
  for(size_t off=0;off<n;off+=kTile){
   const size_t count=std::min(kTile,n-off);
   std::memcpy(dst+off,src+off,count*sizeof(std::complex<double>));
   if(!finiteRange(dst+off,count))return false;
  }
  return true;
 }
 for(const auto& s:v){
  if(!std::isfinite(s.real())||!std::isfinite(s.imag()))return false;
  *dst++=s;
 }
 return true;
}
template<class V>
bool copySamplesAndCheck(const V& v,std::complex<double>* dst,size_t n,long){
 (void)n;
 for(const auto& s:v){
  if(!std::isfinite(s.real())||!std::isfinite(s.imag()))return false;
  *dst++=s;
 }
 return true;
}
}
template<class Capture,class Samples>
void copyCanonicalInput(const Config& config,Span<std::complex<double>> output,
 const Capture& capture,Samples samples){
 const size_t n=config.geometry.clutterSamples;
 if(capture.size()!=config.inputChannels||!output.data||
    output.size!=n*config.inputChannels)
  throw std::invalid_argument("Resident capture/canonical input dimensions differ");
 for(const auto& channel:capture)if(samples(channel).size()!=n)
  throw std::invalid_argument("Resident captured CPI size differs");
 std::atomic<bool> allFinite{true};
 const auto copyOne=[&](size_t ch){
  const auto& values=samples(capture[ch]);
  auto* dst=output.data+ch*n;
  if(!detail::copySamplesAndCheck(values,dst,n,0))
   allFinite.store(false,std::memory_order_relaxed);
 };
 if(capture.size()>1 && n>=65536){
  std::vector<std::thread> workers;
  workers.reserve(capture.size()-1);
  for(size_t ch=1;ch<capture.size();++ch)workers.emplace_back([&,ch]{copyOne(ch);});
  copyOne(0);
  for(auto& w:workers)w.join();
 }else{
  for(size_t ch=0;ch<capture.size();++ch)copyOne(ch);
 }
 if(!allFinite.load(std::memory_order_relaxed))
  throw blah2::RecoverableCpiFault("Non-finite IQ sample in resident CPI input");
}
inline void copyCanonicalSignalInput(const Config& config,
 Span<std::complex<double>> output,const iq::CoherentSamples& capture,
 size_t first){
 const size_t n=config.geometry.clutterSamples;
 if(capture.channelCount()!=config.inputChannels||!output.data||
    output.size!=n*config.inputChannels)
  throw std::invalid_argument("Resident capture/canonical input dimensions differ");
 // Validate the entire immutable CPI before changing the worker mapping. A
 // malformed later channel must never leave a partially replaced frame.
 for(size_t channel=0;channel<capture.channelCount();++channel)
  capture.visitChannel(channel,[&](const auto& values){
   if(first>values.size()||n>values.size()-first)
    throw std::invalid_argument("Resident captured CPI size differs");
  });
 std::atomic<bool> allFinite{true};
 const auto copyAndCheck=[&](size_t ch){
  constexpr size_t kTile=4096;
  auto* dst=output.data+ch*n;
  for(size_t off=0;off<n;off+=kTile){
   const size_t count=std::min(kTile,n-off);
   capture.copyChannelTo(ch,dst+off,count,first+off);
   if(!detail::finiteRange(dst+off,count)){
    allFinite.store(false,std::memory_order_relaxed);
    return;
   }
  }
 };
 if(capture.channelCount()>1 && n>=65536){
  std::vector<std::thread> workers;
  workers.reserve(capture.channelCount()-1);
  for(size_t ch=1;ch<capture.channelCount();++ch)
   workers.emplace_back([&,ch]{copyAndCheck(ch);});
  copyAndCheck(0);
  for(auto& w:workers)w.join();
 }else{
  for(size_t channel=0;channel<capture.channelCount();++channel)
   copyAndCheck(channel);
 }
 if(!allFinite.load(std::memory_order_relaxed))
  throw blah2::RecoverableCpiFault("Non-finite IQ sample in resident CPI input");
}
// Qualification stage boundary, never a detector/tracker result. Fused.imag
// is a zero-based beam annotation, not a complex amplitude component.
template<class Map>
void copyProductOracleInput(const Config& config,Span<const std::complex<double>> fused,
 Map& output,std::vector<uint32_t>& beams){
 const auto& g=config.geometry;const uint64_t cells=uint64_t(g.doppler)*g.delays;
 const bool coherent=config.fusion.mode!=FusionMode::noncoherent;
 if(!cells||!fused.data||fused.size!=cells||output.get_nRows()!=g.doppler||
    output.get_nCols()!=g.delays||config.delayAxis.size()!=g.delays||config.dopplerAxis.size()!=g.doppler)
  throw std::invalid_argument("Resident product oracle input shape differs");
 for(size_t i=0;i<fused.size;++i){const auto value=fused.data[i];
  if(!std::isfinite(value.real())||value.real()<0||!std::isfinite(value.imag())||
     (coherent?(value.imag()<0||value.imag()>=config.fusion.beams||std::floor(value.imag())!=value.imag()):value.imag()!=0))
   throw std::invalid_argument("Resident product oracle amplitude/beam invalid");
 }
 output.delay.assign(config.delayAxis.begin(),config.delayAxis.end());
 output.doppler.assign(config.dopplerAxis.begin(),config.dopplerAxis.end());
 beams.clear();if(coherent)beams.resize(cells);
 for(size_t i=0;i<fused.size;++i){const auto value=fused.data[i];
  output.data[i/g.delays][i%g.delays]={value.real(),0};
  if(coherent)beams[i]=uint32_t(value.imag())+1u;
 }
}
}
