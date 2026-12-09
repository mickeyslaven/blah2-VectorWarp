#pragma once
#include "GpuResidentBackend.h"
#include "data/CanonicalSignal.h"
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>

namespace blah2::resident {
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
