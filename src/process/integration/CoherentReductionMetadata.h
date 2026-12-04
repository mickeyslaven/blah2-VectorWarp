#pragma once
#include "process/integration/CoherentReduction.h"
#include "process/integration/CoherentReductionShader.h"
#include <cstring>
#include <limits>

// Shared metadata arithmetic of the original Vulkan reduction. The caller
// allocates zero-initialized, bounded storage and validates the active view.
namespace blah2::integration::coherent_gpu::metadata {
using Reduction=CoherentReduction;
inline void put(uint32_t* words, size_t at, double value) {
  std::memcpy(words + at, &value, sizeof(value));
}
inline bool unitRotation(std::complex<double> value) {
  // The FP32 error envelope assumes unit rotations. The request contract
  // also admits arbitrary finite coefficients; those retain full FP64.
  return std::abs(std::norm(value) - 1.0) <= 8 * std::numeric_limits<double>::epsilon();
}
inline uint32_t canonicalTransformDirection(const Reduction::Request& request) {
  if (request.phaseTrials != 2 * request.depth) return 0;
  // Recognize the canonical owner's exact coefficients once per request,
  // never per cell/path. A changed coefficient, even by one ULP, retains
  // direct FP64 evaluation. Signed zero does not change the transform.
  static const auto banks = [] {
    std::array<decltype(Reduction::Request::residualPhase), 3> result{};
    for (uint32_t bank = 0; bank < result.size(); ++bank) {
      const uint32_t depth = 2u << bank;
      for (uint32_t trial = 0; trial < 2 * depth; ++trial) {
        const int index = !trial ? 0 : trial <= depth ? int(trial) - int(depth) - 1 : int(trial) - int(depth);
        for (uint32_t age = 0; age < depth; ++age)
          result[bank][trial][age] = std::polar(1., 2 * std::acos(-1.) * double(index) * age / double(2 * depth));
      }
    }
    return result;
  }();
  const auto& expected = banks[request.depth == 2 ? 0 : request.depth == 4 ? 1 : 2];
  bool positive = true, negative = true;
  for (uint32_t trial = 0; trial < request.phaseTrials; ++trial)
    for (uint32_t age = 0; age < request.depth; ++age) {
      positive &= request.residualPhase[trial][age] == expected[trial][age];
      negative &= request.residualPhase[trial][age] == std::conj(expected[trial][age]);
    }
  return positive ? 1u : negative ? 2u : 0u;
}

inline void pack(uint32_t* words, const Reduction::Request& request, Reduction::View<uint32_t> active,
                 uint32_t pathBase, uint32_t beamBase, uint32_t guideBase, uint32_t activeBase,
                 uint32_t direction, bool mixedPrecision, bool indexedGuides) {
  const auto paths=request.pathValues();
  const auto beams=request.beamValues();
  const auto guide=request.guideValues();
  bool screened = mixedPrecision;
  bool indexedGuide = indexedGuides && !guide.empty();
  words[555] = direction;
  put(words, 0, request.minimumCoherence); put(words, 2, request.rootDepth);
  words[548] = request.beamCount; words[549] = uint32_t(beamBase);
  if (!beams.empty()) std::memcpy(words + beamBase, beams.data(), beams.size() * 4);
  words[552] = uint32_t(guideBase); words[553] = guide.empty() ? 0u : 1u;
  if (!guide.empty()) std::memcpy(words + guideBase, guide.data(), guide.size() * 4);
  words[550] = uint32_t(activeBase); words[551] = active.empty() ? 0u : 1u;
  if (!active.empty()) std::memcpy(words + activeBase, active.data(), active.size() * 4);
  for (uint32_t trial = 0; trial < request.phaseTrials; ++trial) {
    put(words, 4 + 2 * trial, request.offsetsHz[trial]);
    for (uint32_t age = 0; age < request.depth; ++age) {
      const uint32_t at = 36 + 4 * (trial * 8 + age);
      put(words, at, request.residualPhase[trial][age].real());
      put(words, at + 2, request.residualPhase[trial][age].imag());
      if (request.phaseTrials > 1 && !unitRotation(request.residualPhase[trial][age])) screened = false;
    }
  }
  uint32_t pathIndex = 0;
  for (uint32_t row = 0; row <= request.rows; ++row) {
    while (pathIndex < paths.size() && paths[pathIndex].row < row) ++pathIndex;
    words[shaderHeaderWords + row] = pathIndex;
  }
  for (uint32_t i = 0; i < paths.size(); ++i) {
    const auto& path = paths[i]; const uint32_t at = pathBase + i * shaderPathWords;
    // Wider integer motions retain the existing low-byte comparison.
    // Canonical byte motions also preserve signed sort order for lookup.
    indexedGuide &= path.delayMotion >= -128 && path.delayMotion <= 127 &&
      path.dopplerMotion >= -128 && path.dopplerMotion <= 127;
    words[at] = path.first; words[at + 1] = path.end;
    words[at + 2] = uint32_t(path.delayMotion); words[at + 3] = uint32_t(path.dopplerMotion);
    put(words, at + 4, path.whiteNoiseGain);
    for (uint32_t age = 0; age < request.depth; ++age) {
      words[at + 6 + age] = uint32_t(path.shift[age]); words[at + 14 + age] = uint32_t(path.source[age]);
      put(words, at + 22 + 4 * age, path.phase[age].real());
      put(words, at + 24 + 4 * age, path.phase[age].imag());
      if (!unitRotation(path.phase[age])) screened = false;
    }
  }
  if (indexedGuide) words[553] = 2u;
  words[554] = screened ? 1u : 0u;
}
} // namespace blah2::integration::coherent_gpu::metadata
