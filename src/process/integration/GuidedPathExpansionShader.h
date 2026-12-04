#pragma once
// An invocation writes one canonical 54-word path before the unchanged
// reduction shader reads it. The host checked both binding extents.
namespace blah2::integration::resident_guided::compact_paths {
inline constexpr char shader[] = R"glsl(
#version 450
layout(local_size_x=128) in;
layout(std430,binding=0) readonly buffer CompactInput { uint words[]; } inputData;
layout(std430,binding=1) writeonly buffer Expanded { uint words[]; } expanded;
layout(push_constant) uniform Push {
  uint count; uint rows; uint columns; uint depth; uint base; uint sourceBase;
} p;
void main() {
  uint i = gl_GlobalInvocationID.x;
  if (i >= p.count) return;
  uint lower = 0u, upper = p.rows;
  while (lower + 1u < upper) {
    uint row = (lower + upper) / 2u;
    if (inputData.words[p.sourceBase + row] <= i) lower = row;
    else upper = row;
  }
  uint src = p.sourceBase + p.rows + 1u + 6u * i;
  uint dst = p.base + 54u * i;
  for (uint j=0u; j<6u; ++j) expanded.words[dst+j] = inputData.words[src+j];
  for (uint age=0u; age<8u; ++age) {
    expanded.words[dst+6u+age] = 0u;
    expanded.words[dst+14u+age] = age<p.depth ? (lower*p.depth+age)*p.columns : 0u;
    expanded.words[dst+22u+4u*age] = 0u;
    expanded.words[dst+23u+4u*age] = age<p.depth ? 0x3ff00000u : 0u;
    expanded.words[dst+24u+4u*age] = 0u;
    expanded.words[dst+25u+4u*age] = 0u;
  }
}
)glsl";
} // namespace blah2::integration::resident_guided::compact_paths
