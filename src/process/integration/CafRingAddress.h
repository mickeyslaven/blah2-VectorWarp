#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace blah2::integration::caf_ring_trial {
struct ProducerGeneration {
  uint64_t epoch=0, sequence=0, generation=0;
  std::array<uint8_t,32> digest{};
};
inline constexpr uint32_t retainedCafFrames=9;
class RingIndex {
  std::array<ProducerGeneration,retainedCafFrames> slots_{};
  uint64_t latest_=0,epoch_=0,serial_=0;
public:
  void reset() {slots_={};latest_=0;epoch_=0;}
  uint32_t destination(uint64_t epoch,uint64_t sequence) const {
    if (!epoch || !sequence) throw std::runtime_error("CAF ring source lacks committed identity");
    return uint32_t((sequence-1)%slots_.size());
  }
  // Called only on this producer's serial command thread, after its copy fence.
  void seal(uint64_t epoch,uint64_t sequence,const std::array<uint8_t,32>& hash) {
    if (!epoch || !sequence || serial_==std::numeric_limits<uint64_t>::max())
      throw std::runtime_error("CAF ring generation unavailable");
    if (latest_ && (epoch!=epoch_ || sequence<=latest_ || sequence-latest_!=1)) reset();
    slots_[destination(epoch,sequence)]={epoch,sequence,++serial_,hash};epoch_=epoch;latest_=sequence;
  }
  uint32_t resolve(uint64_t epoch,uint64_t sequence,const std::array<uint8_t,32>& hash) const {
    const uint32_t slot=destination(epoch,sequence);const auto& s=slots_[slot];
    if (!s.generation || s.epoch!=epoch || s.sequence!=sequence || s.digest!=hash)
      throw std::runtime_error("CAF ring source unavailable or generation differs");
    return slot;
  }
};
inline uint64_t nativeIndex(uint32_t slot,uint32_t channel,uint32_t row,uint32_t col,
                            uint32_t channels,uint32_t rows,uint32_t columns) {
  if (slot>=retainedCafFrames || channel>=channels || row>=rows || col>=columns)
    throw std::invalid_argument("CAF address outside retained frame");
  return (((uint64_t(slot)*channels+channel)*columns+col)*rows+(uint64_t(row)+rows/2+1)%rows);
}
}
