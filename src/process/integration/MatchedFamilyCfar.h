#pragma once
#include "CoherentReduction.h"
#include <cstring>
#include <type_traits>

namespace blah2::integration::matched_cfar {
// Optional operation on the existing coherent worker. All offsets are element
// indices in immutable arrays. The phase result index is family-major and
// follows the canonical hypothesis order regardless of GPU scheduling.
constexpr uint32_t operation = 7;
constexpr uint64_t capability = UINT64_C(1) << 33;
constexpr uint32_t maximumFamilies = 64, residentMaximumFamilies = 512, maximumBytes = 8u << 20;
struct FrameStamp {
  uint64_t epoch=0, sequence=0, firstSample=0, endSample=0, sourceGeneration=0, plan=0;
  uint32_t lane=0, version=1;
  uint64_t batch=0;
  bool valid() const { return version==1 && sequence && sourceGeneration && plan && endSample>firstSample; }
};
static_assert(sizeof(FrameStamp)==64 && offsetof(FrameStamp,batch)==56);
struct Band { uint32_t first = 0, end = 0, profiles = 0, reserved = 0; };
struct Family {
  uint32_t depth = 0, phases = 0, width = 0, center = 0;
  uint32_t guard = 0, residuals = 0, root = 0, alphas = 0;
  uint32_t scratch = 0, output = 0, training = 0, axes = 0;
  std::array<Band, 3> bands{}; // horizontal, above, below
  uint32_t cell = 0, firstLo = 0, firstHi = 0, bank = 0;
  uint32_t lineage = 0, beam = 0, reserved0 = 0, reserved1 = 0;
};
struct Profile {
  uint32_t source = 0, stride = 0, taps = 0, coefficients = 0;
  uint32_t weights = UINT32_MAX, rotation = 0, correction = UINT32_MAX, channels = 1;
};
struct Phase {
  std::array<std::complex<double>, 5> cross{}; // CUT, left, right, above, below
  double power = 0, sum = 0, threshold = 0, ratio = 0;
  uint32_t count = 0, evaluated = 0, accepted = 0, error = 0;
  double delay = 0, doppler = 0, snr = 0;
  uint32_t retained = 0, reserved = 0;
};
static_assert(sizeof(Family) == 128 && sizeof(Profile) == 32 && sizeof(Phase) == 160 &&
  offsetof(Phase, power) == 80 && offsetof(Phase, count) == 112 &&
  std::is_trivially_copyable<Phase>::value);
// Compact pre-reduced per-family summary emitted by the fused fast-FP32 matched
// CFAR shader when full 160-byte Phase diagnostic readback is not requested.
constexpr uint32_t compactSummaryFlag = 0x80000000u;
struct CompactFamily {
  uint32_t evaluated = 0, accepted = 0, retained = 0, bestPhase = UINT32_MAX;
  uint32_t error = 0, reserved = 0;
  double ratio = 0, delay = 0, doppler = 0, snr = 0;
  uint32_t pad0 = 0, pad1 = 0;
};
static_assert(sizeof(CompactFamily) == 64 && offsetof(CompactFamily, ratio) == 24 &&
  offsetof(CompactFamily, delay) == 32 && offsetof(CompactFamily, doppler) == 40 &&
  offsetof(CompactFamily, snr) == 48 && std::is_trivially_copyable<CompactFamily>::value);
struct Counts {
  uint32_t families = 0, profiles = 0, pool = 0, scratch = 0, outputs = 0, sourceSamples = 0;
  uint64_t inputBytes() const {
    return uint64_t(families) * sizeof(Family) + uint64_t(profiles) * sizeof(Profile) +
      uint64_t(pool) * sizeof(std::complex<double>);
  }
  uint64_t bytes() const {
    return inputBytes() + uint64_t(scratch) * sizeof(std::complex<double>) + uint64_t(outputs) * sizeof(Phase);
  }
  bool valid() const { return families && families <= maximumFamilies && outputs &&
    outputs <= families * 16 && pool && bytes() <= maximumBytes; }
};
struct View {
  Counts counts;
  const Family* families;
  const Profile* profiles;
  const std::complex<double>* pool;
  FrameStamp frame{};
  bool valid() const {
    if (!counts.valid() || !families || (!profiles && counts.profiles) || !pool) return false;
    uint32_t scratch = 0, output = 0;
    const auto fits = [&](uint32_t base, uint64_t size) { return uint64_t(base) + size <= counts.pool; };
    for (uint32_t i = 0; i < counts.families; ++i) {
      const auto& f = families[i];
      if (f.reserved0 || f.reserved1 || f.bank > 2 || (2u << f.bank) != f.depth || (f.depth != 2 && f.depth != 4 && f.depth != 8) || (f.phases != 1 && f.phases != 2 * f.depth) ||
          !f.width || f.width > 509 || f.center >= f.width || f.guard > 127 || !f.training || f.training > 127 ||
          f.center > f.guard + f.training || f.width - 1 - f.center > f.guard + f.training ||
          f.scratch != scratch || f.output != output || !fits(f.axes, 2) ||
          !fits(f.residuals, f.depth * f.phases) || !fits(f.root, 1) || !fits(f.alphas, 2 * f.training + 1)) return false;
      if ((f.lineage&0xffffu)!=((5u+f.bank)|(f.depth<<8u)) || !std::isfinite(pool[f.axes].real()) ||
          !std::isfinite(pool[f.axes].imag()) || !std::isfinite(pool[f.axes+1].real()) ||
          !std::isfinite(pool[f.axes+1].imag()) || pool[f.root].real()!=std::sqrt(double(f.depth))) return false;
      for(uint32_t n=1;n<=2*f.training;++n)
        if(!std::isfinite(pool[f.alphas+n].real()) || pool[f.alphas+n].real()<0) return false;
      scratch += (f.width + 2) * f.phases; output += f.phases;
      for (unsigned j = 0; j < 3; ++j) {
        const auto& band = f.bands[j];
        if (band.first > band.end || band.end > (j ? 1u : f.width) || band.reserved) return false;
        if (band.first == band.end) continue;
        if (uint64_t(band.profiles) + f.depth > counts.profiles) return false;
        for (unsigned age = 0; age < f.depth; ++age) {
          const auto& p = profiles[band.profiles + age];
          if (!p.channels || p.channels > 8 || (p.taps && p.taps != 16) ||
              p.stride < band.end - band.first + (p.taps ? p.taps - 1 : 0) ||
              uint64_t(p.source) + uint64_t(p.channels - 1) * p.stride + band.end - band.first + (p.taps ? p.taps - 1 : 0) >
                (counts.sourceSamples ? counts.sourceSamples : counts.pool) || !fits(p.coefficients, p.taps) ||
              !fits(p.rotation, 1) || (p.weights == UINT32_MAX ? p.channels != 1 : !fits(p.weights, p.channels)) ||
              (p.correction != UINT32_MAX && !fits(p.correction, 1))) return false;
        }
      }
    }
    return scratch == counts.scratch && output == counts.outputs;
  }
  bool validResults(const Phase* values) const {
    if (!values) return false;
    for (uint32_t i = 0; i < counts.families; ++i) {
      const auto& f = families[i]; const auto& band = f.bands[0];
      const bool cutValid = f.center >= band.first && f.center < band.end;
      uint32_t count = 0;
      for (uint32_t col = band.first; col < band.end; ++col)
        count += std::abs(int(col) - int(f.center)) > int(f.guard);
      for (uint32_t phase = 0; phase < f.phases; ++phase) {
        const auto& p = values[f.output + phase];
        if (p.error || p.reserved || p.retained > p.accepted || (p.retained && (!std::isfinite(p.delay) || !std::isfinite(p.doppler) || !std::isfinite(p.snr))) || p.count != (cutValid ? count : 0) || p.evaluated != uint32_t(cutValid && count) ||
            p.accepted != uint32_t(p.evaluated && p.power > p.threshold) ||
            !std::isfinite(p.power) || !std::isfinite(p.sum) || !std::isfinite(p.threshold) ||
            !std::isfinite(p.ratio) || p.sum < 0 || p.power < 0 || p.threshold < 0 || p.ratio < 0) return false;
        for (const auto value : p.cross) if (!std::isfinite(std::norm(value))) return false;
        if (std::abs(p.power - std::norm(p.cross[0])) > 1e-12 * std::max(1.0, std::norm(p.cross[0]))) return false;
      }
    }
    return true;
  }
};
struct Batch {
  std::vector<Family> families;
  std::vector<Profile> profiles;
  std::vector<std::complex<double>> pool;
  uint32_t scratch = 0, outputs = 0, sourceSamples = 0;
  FrameStamp frame{};
  View view() const {
    return {{uint32_t(families.size()), uint32_t(profiles.size()), uint32_t(pool.size()), scratch, outputs, sourceSamples},
      families.data(), profiles.data(), pool.data(),frame};
  }
};
class Backend {
public:
  virtual ~Backend() = default;
  virtual bool matchedFamilyAvailable() const noexcept = 0;
  virtual bool evaluateMatchedFamily(const View&, std::vector<Phase>&) = 0;
};
} // namespace blah2::integration::matched_cfar
