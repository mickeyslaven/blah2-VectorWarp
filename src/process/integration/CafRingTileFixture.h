#pragma once
#include "capture/Sha256.h"
#include "process/integration/CoherentReduction.h"
#include <array>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace blah2::integration::caf_ring_trial {
using R=CoherentReduction;
using Digest=std::array<uint8_t,32>;
inline constexpr uint32_t rows=601, columns=511, channels=5, ages=8;
inline constexpr uint32_t frameCells=rows*columns, frameValues=frameCells*channels;
inline constexpr size_t frameBytes=size_t(frameValues)*sizeof(std::complex<float>);
struct Age {
  uint64_t epoch, sequence, firstSample, endSample, generation, seal;
  Digest nativeDigest;
};
struct Header {
  std::array<char,8> magic{'V','W','C','A','F','R','0','1'};
  uint32_t version=1, rowCount=rows, columnCount=columns, channelCount=channels;
  uint32_t ageCount=ages, firstRow=0, sourceRows=0, profiles=0, points=0, weights=0;
  uint64_t epoch=0, sequence=0;
  std::array<Age,ages> history{};
};
static_assert(sizeof(Age)==80 && sizeof(Header)==704);
inline void require(bool condition,const char* text) { if (!condition) throw std::runtime_error(text); }
inline Digest digest(const void* data,size_t bytes) { Sha256 h; h.update(data,bytes); return h.finishBytes(); }
template<class Stream,class T> void append(Stream& s,const T* data,size_t count) {
  static_assert(std::is_trivially_copyable<T>::value);
  s.write(reinterpret_cast<const char*>(data),std::streamsize(count*sizeof(T)));
  require(bool(s),"CAF fixture write failed");
}
template<class Frame,class Finish> Digest nativeHashUsing(const Frame& frame,Finish finish) {
  require(frame.spatialMaps.size()==channels,"CAF fixture channels differ");
  std::vector<std::complex<float>> native(frameValues);
  for (uint32_t ch=0;ch<channels;++ch) {
    const auto& map=frame.spatialMaps.at(ch)->data;
    require(map.size()==rows,"CAF fixture axis differs");
    for (uint32_t row=0;row<rows;++row) {
      const auto& source=map.at(row);
      require(source.size()==columns,"CAF fixture width differs");
      const uint32_t raw=(row+rows/2+1)%rows;
      for (uint32_t col=0;col<columns;++col) {
        const auto sample=source[col];
        require(std::isfinite(sample.real()) && std::isfinite(sample.imag()) &&
                std::abs(sample.real())<=std::numeric_limits<float>::max() &&
                std::abs(sample.imag())<=std::numeric_limits<float>::max(),
                "CAF fixture source outside finite native range");
        const std::complex<float> narrow(float(sample.real()),float(sample.imag()));
        const std::complex<double> widened(narrow);
        require(std::memcmp(&widened,&sample,sizeof(sample))==0,"CAF fixture source lacks exact native provenance");
        native[(ch*columns+col)*rows+raw]=narrow;
      }
    }
  }
  return finish(native.data(),frameBytes);
}
template<class Frame> Digest nativeHash(const Frame& frame) {
  return nativeHashUsing(frame,digest);
}
template<class History> void capture(const R::ProjectionRequest& request,const R::ProjectionResult& result,
    const History& history,uint32_t first,uint32_t end,uint32_t nr,uint32_t nc) {
  const char* output=std::getenv("VECTORWARP_CAF_RING_CAPTURE");
  if (!output || !*output || request.sequence!=20 || first!=0 || nr!=rows || nc!=columns) return;
  const auto profiles=request.profileValues(); const auto points=request.pointValues(); const auto weights=request.weightValues();
  require(request.channels==channels && request.sourceSliceCount==ages && request.sourcePayloadMask==255 &&
          result.status==R::Status::completed && result.cells.size()==points.size(),"CAF fixture incomplete canonical projection");
  require(points.size()==881132 && profiles.size()==9216 && weights.size()>0 && weights.size()<65536 && end<=rows,
          "CAF fixture unexpected recorded tile");
  Header header;
  header.epoch=request.epoch; header.sequence=request.sequence; header.sourceRows=end;
  header.profiles=uint32_t(profiles.size()); header.points=uint32_t(points.size()); header.weights=uint32_t(weights.size());
  for(uint32_t age=0;age<ages;++age){
    const auto& s=request.sourceSlices[age]; const auto& f=*history[age];
    require(s.sequence+age==request.sequence && s.epoch==request.epoch && s.firstRow==0 && s.rows==end &&
            s.channels==channels && s.columns==columns && s.seal && s.generation &&
            s.firstSample==f.firstSample && s.endSample==f.endSample && s.seal==f.projectionSourceSeal(end),
            "CAF fixture source stamp differs");
    header.history[age]={s.epoch,s.sequence,s.firstSample,s.endSample,s.generation,s.seal,nativeHash(f)};
  }
  for(const auto& cell:result.cells) require(!cell.repair && !cell.reserved,"CAF fixture needs canonical repair");
  // Publish with an atomic no-clobber hard link only after all bytes are closed.
  const std::filesystem::path final(output);
  const auto temp=final.string()+".partial";
  require(!std::filesystem::exists(final) && !std::filesystem::exists(temp),"CAF fixture name already used");
  std::ofstream stream(temp,std::ios::binary|std::ios::trunc);
  append(stream,&header,1);append(stream,profiles.pointer,profiles.size());append(stream,points.pointer,points.size());
  append(stream,weights.pointer,weights.size());append(stream,result.cells.data(),result.cells.size());
  stream.close();require(bool(stream),"CAF fixture close failed");
  std::filesystem::create_hard_link(temp,final);std::filesystem::remove(temp);
  std::fprintf(stderr,"caf_ring_reference epoch=%llu seq=%llu ages=%u profiles=%u points=%u source_rows=%u source_bytes=%llu emitted_source_bytes=0\n",
      (unsigned long long)header.epoch,(unsigned long long)header.sequence,ages,header.profiles,header.points,end,
      (unsigned long long)(request.sourceValues().size()*16));
}
}
