#pragma once

#include "process/ambiguity/GpuWidebandChannelizer.h"
#include <algorithm>
#include <string>

namespace blah2::wideband_gpu
{
// Internal overlap-save gather geometry, shared by the Vulkan module and its
// CPU/exact-shader regression tests. No public worker/module ABI is changed.
struct GatherRange
{
  uint32_t firstOutput = 0;
  uint32_t outputSamples = 0; // Per channel; dispatch outputSamples * channels.
};

inline GatherRange gatherRange(const LaneDispatch& lane, uint32_t firstBlock,
  uint32_t activeBlocks, uint32_t hop)
{
  if (!lane.decimation || !hop)
    throw std::invalid_argument("Wideband gather geometry is empty");
  // Output k owns input r + k*d. In [lo, hi), its exact output interval is
  // [ceil((lo-r)/d), ceil((hi-r)/d)), clamped to [0, outputSamples].
  // Widen before multiplying/adding: the last padded block can exceed UINT32.
  const auto lowerBound = [&](uint64_t input) {
    const uint64_t output = input <= lane.firstRemainder ? 0 :
      1 + (input - lane.firstRemainder - 1) / lane.decimation;
    return uint32_t(std::min<uint64_t>(output, lane.outputSamples));
  };
  const uint32_t first = lowerBound(uint64_t(firstBlock) * hop);
  const uint32_t end = lowerBound((uint64_t(firstBlock) + activeBlocks) * hop);
  return {first, end - first};
}

// Prepared once per lane and batch. Z selects the channel, so a sample
// needs only one quotient to skip the discarded prefix of each FFT block.
// Logical input slot -> physical RF channel, one nibble per slot. A
// single mapping is used by both inverse FFT output implementations.
static_assert(maxChannels <= 8);
constexpr uint32_t identityChannelOrder = 0x76543210u;

struct GatherPush
{
  uint32_t samples, sourceBase, sourceStride, first, step, hop, discarded;
  uint32_t destinationBase, destinationStride, ringCapacity, circularPrevious;
  uint32_t channelOrder = identityChannelOrder;
};
static_assert(sizeof(GatherPush) == 48, "Internal gather push layout changed");

inline GatherPush prepareGather(const LaneDispatch& lane, uint32_t laneIndex,
  uint32_t channels, uint32_t fft, uint32_t overlap, uint32_t blocks,
  uint32_t firstBlock, uint32_t activeBlocks, bool folded,
  uint32_t ringCapacity = 0, uint32_t ringHead = 0)
{
  const auto d = lane.decimation;
  if (!d || !channels || !blocks || lane.firstRemainder >= d || overlap >= fft || activeBlocks > blocks ||
      (folded && (fft % d || overlap % d)) ||
      (ringCapacity && (lane.outputSamples > ringCapacity || ringHead >= ringCapacity)))
    throw std::invalid_argument("Invalid wideband gather geometry");
  const uint32_t hop = fft - overlap;
  const auto range = gatherRange(lane, firstBlock, activeBlocks, hop);
  if (!range.outputSamples) return {};
  const uint32_t scale = folded ? d : 1u;
  const uint32_t discarded = overlap / scale;
  const uint32_t stride = blocks * (fft / scale);
  // In folded mode the block starts on a decimation boundary. The fold
  // advances a zero-remainder lane by d samples, so select one bin earlier.
  // With no overlap that bin wraps WITHIN its inverse FFT, never to a prior block.
  const bool previous = folded && !lane.firstRemainder;
  const uint32_t trim = discarded - uint32_t(previous && discarded);
  const uint32_t first = folded ? 0u : uint32_t(uint64_t(lane.firstRemainder) +
    uint64_t(range.firstOutput) * d - uint64_t(firstBlock) * hop);
  const uint32_t base = ringCapacity ?
    uint32_t((uint64_t(ringHead) + range.firstOutput) % ringCapacity) :
    lane.outputOffset + range.firstOutput;
  return {range.outputSamples, laneIndex * channels * stride + trim, stride,
    first, folded ? 1u : d, hop / scale, discarded, base,
    ringCapacity ? ringCapacity : lane.outputSamples, ringCapacity, uint32_t(previous && !discarded)};
}

// Stockham leaves hi/lo components in its final ping-pong buffer. Narrow
// only the retained samples, using the same component sums as the old pass.
inline std::string gatherShaderSource(bool narrow = false)
{
  return std::string("#version 450\nlayout(local_size_x=128) in;\n") +
    (narrow ? "layout(binding=0) readonly buffer Work{vec4 work[];};\n" :
              "layout(binding=0) readonly buffer Work{vec2 work[];};\n") +
    R"glsl(layout(binding=1) writeonly buffer Output{vec2 outputData[];};
layout(push_constant) uniform P{
 uint samples,sourceBase,sourceStride,first,step,hop,discarded;
 uint destinationBase,destinationStride,ringCapacity,circularPrevious,channelOrder;
}p;
void main(){
 uint i=gl_GlobalInvocationID.x+gl_GlobalInvocationID.y*gl_NumWorkGroups.x*128u;
 if(i>=p.samples)return;
 uint channel=gl_GlobalInvocationID.z;
 uint pos=p.first+i*p.step;
 uint block=pos/p.hop;
 uint physical=(p.channelOrder>>(4u*channel))&15u;
 uint source=p.sourceBase+physical*p.sourceStride+pos+block*p.discarded;
 if(p.circularPrevious!=0u)source=(pos==block*p.hop)?source+p.hop-1u:source-1u;
 uint dst=p.destinationBase+i;
 if(p.ringCapacity!=0u && dst>=p.ringCapacity)dst-=p.ringCapacity;
 dst+=channel*p.destinationStride;
)glsl" + (narrow ?
    " vec4 v=work[source];outputData[dst]=vec2(v.x+v.y,v.z+v.w);\n}" :
    " outputData[dst]=work[source];\n}");
}
} // namespace blah2::wideband_gpu
