#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace blah2::caf_source_hash {
using Digest = std::array<uint8_t, 32>;
enum class Method { portable, evp };
struct Result {
  Digest digest;
  Method used;
  std::size_t bytesOfferedToFailedProvider;
};
using Function = Result (*)(const void*, std::size_t, Method);
bool evpAvailable() noexcept;
Result compute(const void* immutableBytes, std::size_t size, Method requested);
}
