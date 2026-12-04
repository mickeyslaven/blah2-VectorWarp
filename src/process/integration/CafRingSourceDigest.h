#pragma once
#include "CafSourceHash.h"
#include "capture/Sha256.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
namespace blah2::integration::caf_ring_trial {
inline bool requestSourceEvp() {
  const char* value = std::getenv("VECTORWARP_CAF_RING_SOURCE_EVP");
  return value && std::strcmp(value,"1")==0;
}
class SourceDigestCounts {
  uint64_t count_=0, provider_=0, bytes_=0, failedBytes_=0;
  const char* role_;
public:
  explicit SourceDigestCounts(const char* role) : role_(role) {}
  void add(std::size_t bytes, const caf_source_hash::Result& r) {
    ++count_; provider_ += r.used==caf_source_hash::Method::evp;
    bytes_ += bytes; failedBytes_ += r.bytesOfferedToFailedProvider;
  }
  ~SourceDigestCounts() {
    const char* receipt=std::getenv("VECTORWARP_CAF_RING_SOURCE_HASH_RECEIPT");
    if(count_ && receipt && std::strcmp(receipt,"1")==0)
      std::fprintf(stderr,"caf_source_hash role=%s frames=%llu evp=%llu bytes=%llu failed_offered=%llu\n",
        role_,(unsigned long long)count_,(unsigned long long)provider_,
        (unsigned long long)bytes_,(unsigned long long)failedBytes_);
  }
};
inline caf_source_hash::Result checkedSourceHash(const void* data, std::size_t bytes,
    caf_source_hash::Function selected) {
  if(selected) return selected(data,bytes,caf_source_hash::Method::evp);
  Sha256 hash;hash.update(data,bytes);
  return {hash.finishBytes(),caf_source_hash::Method::portable,0};
}
}
