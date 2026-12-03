#pragma once
#include "process/integration/CoherentReduction.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace blah2::integration::resident_guided::compact_paths {
using R = CoherentReduction;
using Packed = std::array<uint32_t, 6>;
inline bool supportedRepresentation() {
  static const bool supported=[]{
    const double one=1.0;
    std::array<uint32_t,2> words{};
    if constexpr(sizeof(one)!=sizeof(words) || !std::numeric_limits<double>::is_iec559)return false;
    std::memcpy(words.data(),&one,sizeof(words));
    return words[0]==0 && words[1]==UINT32_C(0x3ff00000);
  }();
  return supported;
}
struct Group {
  std::vector<uint32_t> rowOffsets;
  std::vector<Packed> paths;
};

inline void reconstruct(const Packed& words, uint32_t row, uint32_t depth, uint32_t columns, R::Path& path) {
  static_assert(std::is_trivially_copyable_v<R::Path>);
  // Preserve the native wire image, including unused ages and ABI padding.
  // The encoder verifies this exact representation for every submitted path.
  std::memset(static_cast<void*>(&path), 0, sizeof(path));
  path.row = row;
  path.first = words[0];
  path.end = words[1];
  std::memcpy(&path.delayMotion, words.data() + 2, 4);
  std::memcpy(&path.dopplerMotion, words.data() + 3, 4);
  std::memcpy(&path.whiteNoiseGain, words.data() + 4, 8);
  for (uint32_t age = 0; age < depth; ++age) {
    path.source[age] = (uint64_t(row) * depth + age) * columns;
    path.phase[age] = {1.0, 0.0};
  }
}

// The immutable input has passed the existing bank validation. Any difference
// in a path or native padding selects the ordinary encoding for the whole bank.
inline bool encode(const R::Request& request, Group& result) {
  const auto all = request.pathValues();
  all.validate();
  if (!supportedRepresentation() || !request.rows || request.rows > 128 || !request.columns ||
      (request.depth != 2 && request.depth != 4 && request.depth != 8) ||
      all.size() > UINT32_MAX || all.empty()) return false;
  Group staged;
  staged.rowOffsets.resize(request.rows + 1);
  staged.paths.reserve(all.size());
  for (uint32_t row = 0; row < request.rows; ++row) {
    staged.rowOffsets[row] = uint32_t(staged.paths.size());
    while (staged.paths.size() < all.size() && all[staged.paths.size()].row == row) {
      const auto& path = all[staged.paths.size()];
      Packed p{path.first, path.end};
      std::memcpy(p.data() + 2, &path.delayMotion, 4);
      std::memcpy(p.data() + 3, &path.dopplerMotion, 4);
      std::memcpy(p.data() + 4, &path.whiteNoiseGain, 8);
      R::Path exact;
      reconstruct(p, row, request.depth, request.columns, exact);
      if (std::memcmp(&exact, &path, sizeof(path)) != 0) return false;
      staged.paths.push_back(p);
    }
  }
  if (staged.paths.size() != all.size()) return false;
  staged.rowOffsets.back() = uint32_t(all.size());
  result = std::move(staged);
  return true;
}

inline bool valid(const Group& group, uint32_t rows) {
  return supportedRepresentation() && rows && rows <= 128 && group.rowOffsets.size() == rows + 1 &&
         !group.paths.empty() && group.paths.size() <= R::maximumBytes / sizeof(R::Path) &&
         group.rowOffsets.front() == 0 && group.rowOffsets.back() == group.paths.size() &&
         std::is_sorted(group.rowOffsets.begin(), group.rowOffsets.end());
}
} // namespace blah2::integration::resident_guided::compact_paths
