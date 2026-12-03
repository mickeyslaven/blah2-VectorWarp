#pragma once
#include "data/Map.h"
#include "process/integration/CafRingTileFixture.h"
#include <array>
#include <memory>
#include <optional>

namespace blah2::integration::caf_ring_trial::imported {
using ChannelMap=Map<std::complex<double>>;
using Owner=std::shared_ptr<ChannelMap>;
using Maps=std::array<ChannelMap*,channels>;
using Nonce=std::array<uint64_t,2>;

struct Stamp {
  uint64_t captureEpoch,sequence,first,end;
  int64_t pid;
  Nonce nonce;
};
struct Proof {
  Stamp stamp{};
  Digest digest{};
  uint64_t verificationBytes=0;
  std::array<std::weak_ptr<ChannelMap>,channels> owners{};
  bool matches(uint64_t sequence,uint64_t first,uint64_t end,int64_t pid,const Nonce& nonce,
               const std::vector<Owner>& current) const {
    if(sequence!=stamp.sequence || first!=stamp.first || end!=stamp.end || pid!=stamp.pid ||
       nonce!=stamp.nonce || current.size()!=channels)return false;
    for(size_t ch=0;ch<current.size();++ch) {
      const auto held=owners[ch].lock();
      if(!held || held.get()!=current[ch].get() || held.owner_before(current[ch]) ||
         current[ch].owner_before(held))return false;
    }
    return true;
  }
};

struct Work { uint64_t wordBytes=0, snapshotBytes=0, hashedBytes=0, retryBytes=0; };
inline bool eligibleWords(const std::complex<float>* raw,size_t count,Work* work=nullptr) {
#if defined(__FAST_MATH__) || defined(__NO_SIGNED_ZEROS__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__)
  (void)raw;(void)count;(void)work;return false;
#else
  static_assert(sizeof(std::complex<float>)==8 && sizeof(std::complex<double>)==16);
  if(!raw || count!=frameValues || !std::numeric_limits<float>::is_iec559 ||
     !std::numeric_limits<double>::is_iec559)return false;
  // All normal binary32 components widen exactly in binary64. Leave nonfinite
  // and subnormal inputs to the original bit-exact host reconstruction.
  for(size_t i=0;i<count;++i) {
    std::array<uint32_t,2> words;
    std::memcpy(words.data(),raw+i,sizeof(words));
    for(auto word:words) {
      const uint32_t magnitude=word&0x7fffffffu;
      if(magnitude>=0x7f800000u || (magnitude && magnitude<0x00800000u)) {
        if(work)work->wordBytes=(i+1)*sizeof(*raw);
        return false;
      }
    }
  }
  if(work)work->wordBytes=count*sizeof(*raw);
  return true;
#endif
}

struct Capture {
  Proof proof;
  Maps originals{};
  std::vector<Owner> snapshots;
  uint64_t compared=0;

  template<class Hash> static std::optional<Capture> take(const Stamp& stamp,
      const std::complex<float>* raw,size_t count,const Maps& maps,Hash hash,Work* work=nullptr) {
    if(!stamp.sequence || stamp.end<=stamp.first || stamp.pid<=0 ||
       !(stamp.nonce[0]||stamp.nonce[1]) || !eligibleWords(raw,count,work))return std::nullopt;
    Capture capture;
    capture.proof.stamp=stamp;
    capture.originals=maps;
    capture.snapshots.reserve(channels);
    for(size_t ch=0;ch<channels;++ch) {
      const auto* map=maps[ch];
      if(!map || map->rows()!=rows || map->cols()!=columns || map->data.size()!=rows)return std::nullopt;
      for(const auto& row:map->data)if(row.size()!=columns)return std::nullopt;
      auto owner=std::make_shared<ChannelMap>(*map);
      if(work)work->snapshotBytes+=uint64_t(rows)*columns*sizeof(std::complex<double>);
      capture.proof.owners[ch]=owner;
      capture.snapshots.push_back(std::move(owner));
    }
    const auto result=hash(raw,frameBytes);
    if(work){work->hashedBytes=frameBytes;work->retryBytes=result.bytesOfferedToFailedProvider;}
    capture.proof.digest=result.digest;
    capture.proof.verificationBytes=2*frameBytes+result.bytesOfferedToFailedProvider;
    return capture;
  }

  bool sameMaps(const std::vector<ChannelMap*>& current,uint64_t epoch,uint64_t sequence,
                uint64_t first,uint64_t end) {
    if(epoch!=proof.stamp.captureEpoch || sequence!=proof.stamp.sequence || first!=proof.stamp.first ||
       end!=proof.stamp.end || current.size()!=channels || snapshots.size()!=channels)return false;
    for(size_t ch=0;ch<channels;++ch) {
      const auto* map=current[ch];const auto& frozen=*snapshots[ch];
      if(map!=originals[ch] || !map || map->rows()!=frozen.rows() || map->cols()!=frozen.cols() ||
         map->data.size()!=frozen.data.size())return false;
      for(size_t row=0;row<rows;++row) {
        const auto& live=map->data[row];const auto& saved=frozen.data[row];
        if(live.size()!=saved.size())return false;
        const auto bytes=saved.size()*sizeof(saved[0]);
        compared+=2*bytes;
        if(std::memcmp(live.data(),saved.data(),bytes))return false;
      }
    }
    // Keep the ordinary map metadata at the same handoff as the original deep
    // copy, even if an observer refreshed metrics after the resident import.
    for(size_t ch=0;ch<channels;++ch) {
      auto& frozen=*snapshots[ch];const auto& live=*current[ch];
      frozen.delay=live.delay;frozen.doppler=live.doppler;
      std::memcpy(&frozen.noisePower,&live.noisePower,sizeof(double));
      std::memcpy(&frozen.maxPower,&live.maxPower,sizeof(double));
    }
    proof.verificationBytes+=compared;
    return true;
  }
};
}
