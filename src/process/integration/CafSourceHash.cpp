#include "CafSourceHash.h"
#include "capture/Sha256.h"
#include <stdexcept>
#if defined(VECTORWARP_CAF_SOURCE_OPENSSL)
#include <openssl/evp.h>
#endif

namespace blah2::caf_source_hash {
namespace {
#if defined(VECTORWARP_CAF_SOURCE_OPENSSL)
bool evp(const void* input, std::size_t bytes, Digest& output) noexcept {
  const auto* algorithm = EVP_sha256();
  unsigned size = 0;
  return algorithm && EVP_Digest(input, bytes, output.data(), &size, algorithm, nullptr) == 1 &&
    size == output.size();
}
#endif
}

bool evpAvailable() noexcept {
#if defined(VECTORWARP_CAF_SOURCE_OPENSSL)
  static const bool ready = [] {
    constexpr Digest expected = {
      0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
      0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    Digest actual{};
    return evp("abc", 3, actual) && actual == expected;
  }();
  return ready;
#else
  return false;
#endif
}

Result compute(const void* immutableBytes, std::size_t size, Method requested) {
  if (size > UINT64_MAX / 8) throw std::overflow_error("SHA-256 input length overflow");
  if (size && !immutableBytes) throw std::invalid_argument("Missing CAF source bytes");
  const void* input = size ? immutableBytes : static_cast<const void*>("");
  Result result{{}, Method::portable, 0};
#if defined(VECTORWARP_CAF_SOURCE_OPENSSL)
  if (requested == Method::evp && evpAvailable()) {
    if (evp(input, size, result.digest)) {
      result.used = Method::evp;
      return result;
    }
    result.bytesOfferedToFailedProvider = size;
  }
#else
  (void)requested;
#endif
  Sha256 fallback;
  fallback.update(input, size);
  result.digest = fallback.finishBytes();
  return result;
}
}
