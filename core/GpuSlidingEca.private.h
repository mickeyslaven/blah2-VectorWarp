#pragma once
// Included in the resident Vulkan module namespace.
// 100% DEVICE_LOCAL GPU-resident Sliding ECA (Colone et al. 2016, Eqs. 18-19)
// running directly on the channelized lane ring buffer before Wiener-Hopf clutter.

#include "process/clutter/SlidingEca.h"

#include <array>
#include <cstring>

namespace gpu_sliding_eca {

inline std::string ringHelperGlsl() {
  return R"glsl(
vec2 readRing(uint ch, int rel, uint head, uint capacity, int minRel, int maxRel) {
  if (rel < minRel || rel >= maxRel) return vec2(0.0);
  int idx = int(head) + rel;
  int cap = int(capacity);
  while (idx < 0) idx += cap;
  while (idx >= cap) idx -= cap;
  uvec2 bits = samples[ch * capacity + uint(idx)];
  return vec2(uintBitsToFloat(bits.x), uintBitsToFloat(bits.y));
}
vec4 cff_mul_conj_f32(vec2 a, vec2 b) {
  vec2 re = ff_add(ff_two_prod(a.x, b.x), ff_two_prod(a.y, b.y));
  vec2 im = ff_sub(ff_two_prod(a.x, b.y), ff_two_prod(a.y, b.x));
  return vec4(re, im);
}
uint triIndex(uint n, uint r, uint c) {
  return r * n - ((r * (r - 1u)) >> 1u) + (c - r);
}
void triUnpack(uint n, uint idx, out uint r, out uint c) {
  uint row = 0u;
  uint rem = idx;
  while (rem >= (n - row)) {
    rem -= (n - row);
    row += 1u;
  }
  r = row;
  c = row + rem;
}
)glsl";
}

inline std::string statsSource(uint32_t numTaps, bool sparse = false) {
  const std::string header =
    "#version 450\n"
    "#define ECA_TAPS " + std::to_string(numTaps) + "u\n" +
    "#define ECA_TRI " + std::to_string((numTaps * (numTaps + 1u)) / 2u) + "u\n" +
    "#define ECA_SPARSE " + std::string(sparse ? "1" : "0") + "\n" +
    "layout(local_size_x=128) in;\n" +
    std::string(float_float::glsl) + R"glsl(
layout(binding=0) readonly buffer Ring { uvec2 samples[]; };
layout(binding=1) writeonly buffer HalfGram { vec4 halfGram[]; };
layout(binding=2) writeonly buffer HalfCross { vec4 halfCross[]; };
layout(push_constant) uniform P {
  uint window;
  uint capacity;
  uint head;
  uint halfStep;
  uint totalHalves;
  uint leftHalves;
  uint leftAvail;
  uint rightAvail;
  uint refCh;
  uint survPack;
  uint survCount;
  int minLag;
  ivec4 lags[4];
} p;
int lagAt(uint k) {
  ivec4 v = p.lags[k >> 2u];
  uint lane = k & 3u;
  if (lane == 0u) return v.x;
  if (lane == 1u) return v.y;
  if (lane == 2u) return v.z;
  return v.w;
}
)glsl" + ringHelperGlsl() + R"glsl(
#if !ECA_SPARSE
shared vec4 shAcc[4][128];
#else
shared vec4 shAcc[2][128];
shared vec2 shR[32u * ECA_TAPS];
#endif

void reduce1(uint lid, vec4 v0) {
  shAcc[0][lid] = v0;
  memoryBarrierShared();
  barrier();
  for (uint stride = 64u; stride > 0u; stride >>= 1u) {
    if (lid < stride) {
      shAcc[0][lid] = cff_add(shAcc[0][lid], shAcc[0][lid + stride]);
    }
    memoryBarrierShared();
    barrier();
  }
}

void reduce2(uint lid, vec4 v0, vec4 v1) {
  shAcc[0][lid] = v0;
  shAcc[1][lid] = v1;
  memoryBarrierShared();
  barrier();
  for (uint stride = 64u; stride > 0u; stride >>= 1u) {
    if (lid < stride) {
      shAcc[0][lid] = cff_add(shAcc[0][lid], shAcc[0][lid + stride]);
      shAcc[1][lid] = cff_add(shAcc[1][lid], shAcc[1][lid + stride]);
    }
    memoryBarrierShared();
    barrier();
  }
}

#if !ECA_SPARSE
void reduce4(uint lid, vec4 v0, vec4 v1, vec4 v2, vec4 v3) {
  shAcc[0][lid] = v0;
  shAcc[1][lid] = v1;
  shAcc[2][lid] = v2;
  shAcc[3][lid] = v3;
  memoryBarrierShared();
  barrier();
  for (uint stride = 64u; stride > 0u; stride >>= 1u) {
    if (lid < stride) {
      shAcc[0][lid] = cff_add(shAcc[0][lid], shAcc[0][lid + stride]);
      shAcc[1][lid] = cff_add(shAcc[1][lid], shAcc[1][lid + stride]);
      shAcc[2][lid] = cff_add(shAcc[2][lid], shAcc[2][lid + stride]);
      shAcc[3][lid] = cff_add(shAcc[3][lid], shAcc[3][lid + stride]);
    }
    memoryBarrierShared();
    barrier();
  }
}
#endif

void main() {
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint totalWgs = p.totalHalves * p.survCount;
  if (wg >= totalWgs) return;
  uint survIdx = wg / p.totalHalves;
  uint h = wg - survIdx * p.totalHalves;
  uint survCh = (p.survPack >> (4u * survIdx)) & 0xfu;
  uint lid = gl_LocalInvocationID.x;

  int minRel = -int(p.leftAvail);
  int maxRel = int(p.window + p.rightAvail);
  int a = (int(h) - int(p.leftHalves)) * int(p.halfStep);
  int b = min(a + int(p.halfStep), maxRel);

  bool doGram = (survIdx == 0u);
#if !ECA_SPARSE
  vec4 row0[ECA_TAPS];
  vec4 crossAcc[ECA_TAPS];
  for (uint k = 0u; k < ECA_TAPS; ++k) {
    row0[k] = cff_zero();
    crossAcc[k] = cff_zero();
  }

  for (int n = a + int(lid); n < b; n += 128) {
    vec2 r0 = readRing(p.refCh, n - p.minLag, p.head, p.capacity, minRel, maxRel);
    vec2 s = readRing(survCh, n, p.head, p.capacity, minRel, maxRel);
    for (uint k = 0u; k < ECA_TAPS; ++k) {
      vec2 rk = readRing(p.refCh, n - (p.minLag + int(k)), p.head, p.capacity, minRel, maxRel);
      if (doGram) {
        row0[k] = cff_add_sloppy(row0[k], cff_mul_conj_f32(r0, rk));
      }
      crossAcc[k] = cff_add_sloppy(crossAcc[k], cff_mul_conj_f32(rk, s));
    }
  }

  uint crossBase = (survIdx * p.totalHalves + h) * ECA_TAPS;
  if (doGram) {
    uint k = 0u;
    for (; k + 1u < ECA_TAPS; k += 2u) {
      reduce4(lid, crossAcc[k], row0[k], crossAcc[k + 1u], row0[k + 1u]);
      if (lid == 0u) {
        halfCross[crossBase + k] = shAcc[0][0];
        row0[k] = shAcc[1][0];
        halfCross[crossBase + k + 1u] = shAcc[2][0];
        row0[k + 1u] = shAcc[3][0];
      }
    }
    if (k < ECA_TAPS) {
      reduce2(lid, crossAcc[k], row0[k]);
      if (lid == 0u) {
        halfCross[crossBase + k] = shAcc[0][0];
        row0[k] = shAcc[1][0];
      }
    }
  } else {
    uint k = 0u;
    for (; k + 3u < ECA_TAPS; k += 4u) {
      reduce4(lid, crossAcc[k], crossAcc[k + 1u], crossAcc[k + 2u], crossAcc[k + 3u]);
      if (lid == 0u) {
        halfCross[crossBase + k] = shAcc[0][0];
        halfCross[crossBase + k + 1u] = shAcc[1][0];
        halfCross[crossBase + k + 2u] = shAcc[2][0];
        halfCross[crossBase + k + 3u] = shAcc[3][0];
      }
    }
    if (k + 1u < ECA_TAPS) {
      reduce2(lid, crossAcc[k], crossAcc[k + 1u]);
      if (lid == 0u) {
        halfCross[crossBase + k] = shAcc[0][0];
        halfCross[crossBase + k + 1u] = shAcc[1][0];
      }
      k += 2u;
    }
    if (k < ECA_TAPS) {
      reduce1(lid, crossAcc[k]);
      if (lid == 0u) {
        halfCross[crossBase + k] = shAcc[0][0];
      }
    }
  }

  if (doGram && lid == 0u) {
    uint gBase = h * ECA_TRI;
    for (uint q = 0u; q < ECA_TAPS; ++q) {
      vec4 val = row0[q];
      halfGram[gBase + triIndex(ECA_TAPS, 0u, q)] = val;
      for (uint row = 0u; row + 1u < ECA_TAPS && q + row + 1u < ECA_TAPS; ++row) {
        int lp = p.minLag + int(row);
        int lq = p.minLag + int(q + row);
        vec2 ra_p = readRing(p.refCh, a - 1 - lp, p.head, p.capacity, minRel, maxRel);
        vec2 ra_q = readRing(p.refCh, a - 1 - lq, p.head, p.capacity, minRel, maxRel);
        vec2 rb_p = readRing(p.refCh, b - 1 - lp, p.head, p.capacity, minRel, maxRel);
        vec2 rb_q = readRing(p.refCh, b - 1 - lq, p.head, p.capacity, minRel, maxRel);
        vec4 enter = cff_mul_conj_f32(ra_p, ra_q);
        vec4 leave = cff_mul_conj_f32(rb_p, rb_q);
        val = cff_add(val, cff_sub(enter, leave));
        halfGram[gBase + triIndex(ECA_TAPS, row + 1u, q + row + 1u)] = val;
      }
    }
  }
#else
  vec4 crossAcc[ECA_TAPS];
  for (uint k = 0u; k < ECA_TAPS; ++k) {
    crossAcc[k] = cff_zero();
  }

  for (int n = a + int(lid); n < b; n += 128) {
    vec2 s = readRing(survCh, n, p.head, p.capacity, minRel, maxRel);
    for (uint k = 0u; k < ECA_TAPS; ++k) {
      vec2 rk = readRing(p.refCh, n - lagAt(k), p.head, p.capacity, minRel, maxRel);
      crossAcc[k] = cff_add_sloppy(crossAcc[k], cff_mul_conj_f32(rk, s));
    }
  }

  uint crossBase = (survIdx * p.totalHalves + h) * ECA_TAPS;
  uint k = 0u;
  for (; k + 1u < ECA_TAPS; k += 2u) {
    reduce2(lid, crossAcc[k], crossAcc[k + 1u]);
    if (lid == 0u) {
      halfCross[crossBase + k] = shAcc[0][0];
      halfCross[crossBase + k + 1u] = shAcc[1][0];
    }
  }
  if (k < ECA_TAPS) {
    reduce1(lid, crossAcc[k]);
    if (lid == 0u) {
      halfCross[crossBase + k] = shAcc[0][0];
    }
  }

  if (doGram) {
    uint r0 = 0u, c0 = 0u;
    uint r1 = 0u, c1 = 0u;
    if (lid < ECA_TRI) triUnpack(ECA_TAPS, lid, r0, c0);
    if (lid + 128u < ECA_TRI) triUnpack(ECA_TAPS, lid + 128u, r1, c1);
    vec4 acc0 = cff_zero();
    vec4 acc1 = cff_zero();

    for (int base = a; base < b; base += 32) {
      int cnt = min(32, b - base);
      uint totalLoads = uint(cnt) * ECA_TAPS;
      for (uint t = lid; t < totalLoads; t += 128u) {
        uint sOff = t / ECA_TAPS;
        uint k = t - sOff * ECA_TAPS;
        shR[t] = readRing(p.refCh, base + int(sOff) - lagAt(k), p.head, p.capacity, minRel, maxRel);
      }
      memoryBarrierShared();
      barrier();
      if (lid < ECA_TRI) {
        for (int sOff = 0; sOff < cnt; ++sOff) {
          uint rowBase = uint(sOff) * ECA_TAPS;
          acc0 = cff_add_sloppy(acc0, cff_mul_conj_f32(shR[rowBase + r0], shR[rowBase + c0]));
        }
      }
      if (lid + 128u < ECA_TRI) {
        for (int sOff = 0; sOff < cnt; ++sOff) {
          uint rowBase = uint(sOff) * ECA_TAPS;
          acc1 = cff_add_sloppy(acc1, cff_mul_conj_f32(shR[rowBase + r1], shR[rowBase + c1]));
        }
      }
      memoryBarrierShared();
      barrier();
    }

    uint gBase = h * ECA_TRI;
    if (lid < ECA_TRI) halfGram[gBase + lid] = acc0;
    if (lid + 128u < ECA_TRI) halfGram[gBase + lid + 128u] = acc1;
  }
#endif
}
)glsl";
  return header;
}

inline std::string solveSource(uint32_t numTaps) {
  const std::string header =
    "#version 450\n"
    "#define ECA_TAPS " + std::to_string(numTaps) + "u\n" +
    "#define ECA_TRI " + std::to_string((numTaps * (numTaps + 1u)) / 2u) + "u\n" +
    "layout(local_size_x=128) in;\n" +
    std::string(float_float::glsl) + R"glsl(
layout(binding=0) readonly buffer HalfGram { vec4 halfGram[]; };
layout(binding=1) readonly buffer HalfCross { vec4 halfCross[]; };
layout(binding=2) writeonly buffer Coeffs { vec2 coeffs[]; };
layout(push_constant) uniform P {
  uint fragmentCount;
  uint totalHalves;
  uint leftHalves;
  uint fittedHalves;
  uint survCount;
  float diagonalLoading;
} p;

uint triIndex(uint n, uint r, uint c) {
  return r * n - ((r * (r - 1u)) >> 1u) + (c - r);
}

void main() {
  uint gid = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u;
  uint total = p.fragmentCount * p.survCount;
  if (gid >= total) return;
  uint survIdx = gid / p.fragmentCount;
  uint f = gid - survIdx * p.fragmentCount;

  uint effWin = min(p.fittedHalves, p.totalHalves);
  uint halfWin = p.fittedHalves >> 1u;
  int center = int(p.leftHalves) + int(2u * f + 1u);
  int begin = center - int(halfWin);
  int maxBegin = int(p.totalHalves) - int(effWin);
  begin = clamp(begin, 0, maxBegin);
  uint uBegin = uint(begin);
  uint uEnd = uBegin + effWin;

  vec4 normal[ECA_TRI];
  vec4 rhs[ECA_TAPS];
  for (uint i = 0u; i < ECA_TRI; ++i) normal[i] = cff_zero();
  for (uint k = 0u; k < ECA_TAPS; ++k) rhs[k] = cff_zero();

  for (uint h = uBegin; h < uEnd; ++h) {
    uint gBase = h * ECA_TRI;
    for (uint i = 0u; i < ECA_TRI; ++i) {
      normal[i] = cff_add(normal[i], halfGram[gBase + i]);
    }
    uint bBase = (survIdx * p.totalHalves + h) * ECA_TAPS;
    for (uint k = 0u; k < ECA_TAPS; ++k) {
      rhs[k] = cff_add(rhs[k], halfCross[bBase + k]);
    }
  }

  vec2 trace = vec2(0.0);
  for (uint k = 0u; k < ECA_TAPS; ++k) {
    uint dIdx = triIndex(ECA_TAPS, k, k);
    normal[dIdx].zw = vec2(0.0);
    trace = ff_add(trace, normal[dIdx].xy);
  }

  vec4 w[ECA_TAPS];
  for (uint k = 0u; k < ECA_TAPS; ++k) w[k] = cff_zero();

  if (ff_finite(trace) && trace.x > 0.0) {
    vec2 loading = ff_mul(ff_from_f32(p.diagonalLoading), ff_div(trace, ff_from_u32(ECA_TAPS)));
    for (uint k = 0u; k < ECA_TAPS; ++k) {
      uint dIdx = triIndex(ECA_TAPS, k, k);
      normal[dIdx].xy = ff_add(normal[dIdx].xy, loading);
    }

    vec4 L[ECA_TAPS][ECA_TAPS];
    vec2 diag[ECA_TAPS];
    bool ok = true;
    for (uint i = 0u; i < ECA_TAPS && ok; ++i) {
      for (uint j = 0u; j < i; ++j) {
        vec4 aij = cff_conj(normal[triIndex(ECA_TAPS, j, i)]);
        for (uint m = 0u; m < j; ++m) {
          aij = cff_sub(aij, cff_mul(L[i][m], cff_conj(L[j][m])));
        }
        L[i][j] = cff_div_real(aij, diag[j]);
      }
      vec2 d = normal[triIndex(ECA_TAPS, i, i)].xy;
      for (uint m = 0u; m < i; ++m) {
        d = ff_sub(d, cff_norm2(L[i][m]));
      }
      if (!ff_finite(d) || !(d.x > 1e-30)) {
        ok = false;
      } else {
        diag[i] = ff_sqrt(d);
        L[i][i] = vec4(diag[i], 0.0, 0.0);
      }
    }

    if (ok) {
      vec4 y[ECA_TAPS];
      for (uint i = 0u; i < ECA_TAPS; ++i) {
        vec4 s = rhs[i];
        for (uint m = 0u; m < i; ++m) {
          s = cff_sub(s, cff_mul(L[i][m], y[m]));
        }
        y[i] = cff_div_real(s, diag[i]);
      }
      for (int i = int(ECA_TAPS) - 1; i >= 0; --i) {
        uint ui = uint(i);
        vec4 s = y[ui];
        for (uint m = ui + 1u; m < ECA_TAPS; ++m) {
          s = cff_sub(s, cff_mul(cff_conj(L[m][ui]), w[m]));
        }
        vec4 val = cff_div_real(s, diag[ui]);
        if (!cff_finite(val)) {
          ok = false;
          break;
        }
        w[ui] = val;
      }
      if (!ok) {
        for (uint k = 0u; k < ECA_TAPS; ++k) w[k] = cff_zero();
      }
    }
  }

  uint outBase = (survIdx * p.fragmentCount + f) * ECA_TAPS;
  for (uint k = 0u; k < ECA_TAPS; ++k) {
    coeffs[outBase + k] = vec2(w[k].x, w[k].z);
  }
}
)glsl";
  return header;
}

inline std::string promoteSubtractSource(uint32_t numTaps, bool sparse = false) {
  const std::string header =
    "#version 450\n"
    "#define ECA_TAPS " + std::to_string(numTaps) + "u\n" +
    "#define ECA_SPARSE " + std::string(sparse ? "1" : "0") + "\n" +
    "layout(local_size_x=128) in;\n" + R"glsl(
layout(binding=0) readonly buffer Ring { uvec2 samples[]; };
layout(binding=1) readonly buffer Coeffs { vec2 coeffs[]; };
layout(binding=2) writeonly buffer Cpi { uvec4 outputIq[]; };
layout(push_constant) uniform P {
  uint count;
  uint window;
  uint capacity;
  uint head;
  uint stepSamples;
  uint fragmentCount;
  uint refCh;
  uint survPack;
  uint survCount;
  uint leftAvail;
  uint rightAvail;
  int minLag;
  ivec4 lags[4];
} p;

int lagAt(uint k) {
  ivec4 v = p.lags[k >> 2u];
  uint lane = k & 3u;
  if (lane == 0u) return v.x;
  if (lane == 1u) return v.y;
  if (lane == 2u) return v.z;
  return v.w;
}

uvec2 f64_bits_from_f32_bits(uint u) {
  uint sign = u & 0x80000000u, ex = (u >> 23u) & 0xffu, mx = u & 0x007fffffu;
  if (ex == 0u) {
    if (mx == 0u) return uvec2(0u, sign);
    int msb = findMSB(mx);
    uint exp64 = uint(874 + msb), norm = (mx << uint(23 - msb)) & 0x007fffffu;
    return uvec2(norm << 29u, sign | (exp64 << 20u) | (norm >> 3u));
  }
  if (ex == 0xffu) return uvec2(mx << 29u, sign | 0x7ff00000u | (mx >> 3u));
  return uvec2(mx << 29u, sign | ((ex + 896u) << 20u) | (mx >> 3u));
}

vec2 readRefRing(int rel, int minRel, int maxRel) {
  if (rel < minRel || rel >= maxRel) return vec2(0.0);
  int idx = int(p.head) + rel;
  int cap = int(p.capacity);
  while (idx < 0) idx += cap;
  while (idx >= cap) idx -= cap;
  uvec2 bits = samples[p.refCh * p.capacity + uint(idx)];
  return vec2(uintBitsToFloat(bits.x), uintBitsToFloat(bits.y));
}

void main() {
  uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u;
  if (i >= p.count) return;
  uint ch = i / p.window;
  uint laneSample = i - ch * p.window;
  uint at = p.head + laneSample;
  if (at >= p.capacity) at -= p.capacity;
  uvec2 bits = samples[ch * p.capacity + at];

  int survIdx = -1;
  for (uint s = 0u; s < p.survCount; ++s) {
    if (((p.survPack >> (4u * s)) & 0xfu) == ch) {
      survIdx = int(s);
      break;
    }
  }
  if (survIdx < 0) {
    outputIq[i] = uvec4(f64_bits_from_f32_bits(bits.x), f64_bits_from_f32_bits(bits.y));
    return;
  }

  uint f = min(laneSample / p.stepSamples, p.fragmentCount - 1u);
  uint cBase = (uint(survIdx) * p.fragmentCount + f) * ECA_TAPS;
  int minRel = -int(p.leftAvail);
  int maxRel = int(p.window + p.rightAvail);
  vec2 pred = vec2(0.0);
  for (uint k = 0u; k < ECA_TAPS; ++k) {
#if !ECA_SPARSE
    int lag = p.minLag + int(k);
#else
    int lag = lagAt(k);
#endif
    vec2 rv = readRefRing(int(laneSample) - lag, minRel, maxRel);
    vec2 w = coeffs[cBase + k];
    pred += vec2(rv.x * w.x - rv.y * w.y, rv.x * w.y + rv.y * w.x);
  }
  vec2 sVal = vec2(uintBitsToFloat(bits.x), uintBitsToFloat(bits.y));
  vec2 clean = sVal - pred;
  outputIq[i] = uvec4(
    f64_bits_from_f32_bits(floatBitsToUint(clean.x)),
    f64_bits_from_f32_bits(floatBitsToUint(clean.y)));
}
)glsl";
  return header;
}

struct StatsPush {
  uint32_t window, capacity, head, halfStep;
  uint32_t totalHalves, leftHalves, leftAvail, rightAvail;
  uint32_t refCh, survPack, survCount;
  int32_t minLag;
  int32_t lags[clutter::SlidingEcaConfig::kMaxTaps];
};
static_assert(sizeof(StatsPush) == 112, "StatsPush must match GLSL push_constant layout (112 bytes)");
struct SolvePush {
  uint32_t fragmentCount, totalHalves, leftHalves, fittedHalves, survCount;
  float diagonalLoading;
};
struct PromotePush {
  uint32_t count, window, capacity, head;
  uint32_t stepSamples, fragmentCount, refCh, survPack, survCount, leftAvail, rightAvail;
  int32_t minLag;
  int32_t lags[clutter::SlidingEcaConfig::kMaxTaps];
};
static_assert(sizeof(PromotePush) == 112, "PromotePush must match GLSL push_constant layout (112 bytes)");

class Stage {
  Context& context_;
  clutter::SlidingEcaConfig config_;
  clutter::SlidingEcaGeometry geom_;
  uint32_t refChannel_ = 0;
  uint32_t survPack_ = 0;
  uint32_t survCount_ = 0;
  uint32_t maxTotalHalves_ = 0;
  std::array<int32_t, clutter::SlidingEcaConfig::kMaxTaps> lags_{};
  Buffer* ring_ = nullptr;
  std::unique_ptr<Buffer> halfGram_;
  std::unique_ptr<Buffer> halfCross_;
  std::unique_ptr<Buffer> coeffs_;
  std::unique_ptr<Kernel> statsKernel_;
  std::unique_ptr<Kernel> solveKernel_;
  std::unique_ptr<Kernel> promoteKernel_;
  Buffer* boundDest_ = nullptr;

  void syncLagArray() {
    lags_.fill(0);
    for (uint32_t k = 0; k < geom_.numTaps; ++k)
      lags_[k] = geom_.activeLags[k];
  }

  void allocateStageResources() {
    const uint32_t triSize = (geom_.numTaps * (geom_.numTaps + 1u)) / 2u;
    maxTotalHalves_ = geom_.cpiHalves + 2u * geom_.marginHalves;
    constexpr auto dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    halfGram_ = std::make_unique<Buffer>(context_, uint64_t(maxTotalHalves_) * triSize * 16u, dev);
    halfCross_ = std::make_unique<Buffer>(context_, uint64_t(survCount_) * maxTotalHalves_ * geom_.numTaps * 16u, dev);
    coeffs_ = std::make_unique<Buffer>(context_, uint64_t(survCount_) * geom_.fragmentCount * geom_.numTaps * 8u, dev);
    halfGram_->requireDeviceLocal("sliding ECA half-step Gram");
    halfCross_->requireDeviceLocal("sliding ECA half-step cross");
    coeffs_->requireDeviceLocal("sliding ECA fragment coefficients");
    const bool sparse = !geom_.isContiguous;
    statsKernel_ = std::make_unique<Kernel>(context_, statsSource(geom_.numTaps, sparse).c_str(),
      std::vector<Buffer*>{ring_, halfGram_.get(), halfCross_.get()}, sizeof(StatsPush));
    solveKernel_ = std::make_unique<Kernel>(context_, solveSource(geom_.numTaps).c_str(),
      std::vector<Buffer*>{halfGram_.get(), halfCross_.get(), coeffs_.get()}, sizeof(SolvePush));
    promoteKernel_.reset();
    boundDest_ = nullptr;
  }

public:
  Stage(Context& context, const clutter::SlidingEcaConfig& config,
        uint32_t sampleRateHz, uint32_t cpiSamples,
        uint32_t refChannel, const std::vector<uint32_t>& survChannels,
        Buffer& ring)
    : context_(context),
      config_(config),
      geom_(clutter::SlidingEcaGeometry::resolve(config, sampleRateHz, cpiSamples)),
      refChannel_(refChannel),
      survCount_(uint32_t(survChannels.size())),
      ring_(&ring) {
    if (!survCount_ || survCount_ > 7u)
      throw std::invalid_argument("GPU Sliding ECA requires 1 to 7 surveillance channels");
    for (uint32_t i = 0; i < survCount_; ++i)
      survPack_ |= (survChannels[i] & 0xfu) << (4u * i);
    syncLagArray();
    allocateStageResources();
  }

  const clutter::SlidingEcaConfig& config() const { return config_; }
  const clutter::SlidingEcaGeometry& geometry() const { return geom_; }

  void setSparseLags(const std::vector<int32_t>& lags) {
    clutter::SlidingEcaConfig updated = config_;
    updated.setSparseLags(lags);
    clutter::SlidingEcaGeometry resolved = clutter::SlidingEcaGeometry::resolve(
      updated, geom_.sampleRateHz, geom_.cpiSamples);
    const bool needRebuild = (resolved.numTaps != geom_.numTaps) ||
      (resolved.isContiguous != geom_.isContiguous) ||
      (resolved.marginHalves != geom_.marginHalves);
    config_ = std::move(updated);
    geom_ = std::move(resolved);
    syncLagArray();
    if (needRebuild) allocateStageResources();
  }

  void preparePromote(Buffer& dest, uint32_t channels) {
    if (dest.bytes != uint64_t(channels) * geom_.cpiSamples * 16ull)
      throw std::logic_error("GPU Sliding ECA destination size mismatch");
    if (!promoteKernel_) {
      promoteKernel_ = std::make_unique<Kernel>(context_,
        promoteSubtractSource(geom_.numTaps, !geom_.isContiguous).c_str(),
        std::vector<Buffer*>{ring_, coeffs_.get(), &dest}, sizeof(PromotePush));
      boundDest_ = &dest;
    } else if (boundDest_ != &dest) {
      throw std::logic_error("GPU Sliding ECA destination buffer changed");
    }
  }

  void record(VkCommandBuffer cb, Buffer& ring, Buffer& dest,
              uint32_t channels, uint32_t capacity, uint32_t head,
              uint32_t leftAvailRaw, uint32_t rightAvailRaw) {
    if (&ring != ring_)
      throw std::logic_error("GPU Sliding ECA ring buffer changed");
    preparePromote(dest, channels);

    const uint32_t leftAvail = std::min(leftAvailRaw, geom_.contextSamples);
    const uint32_t rightAvail = std::min(rightAvailRaw, geom_.contextSamples);
    const uint32_t leftHalves = std::min(geom_.marginHalves, leftAvail / geom_.halfStepSamples);
    const uint32_t rightHalves = std::min(geom_.marginHalves, rightAvail / geom_.halfStepSamples);
    const uint32_t totalHalves = leftHalves + geom_.cpiHalves + rightHalves;

    StatsPush sp{};
    sp.window = geom_.cpiSamples;
    sp.capacity = capacity;
    sp.head = head;
    sp.halfStep = geom_.halfStepSamples;
    sp.totalHalves = totalHalves;
    sp.leftHalves = leftHalves;
    sp.leftAvail = leftAvail;
    sp.rightAvail = rightAvail;
    sp.refCh = refChannel_;
    sp.survPack = survPack_;
    sp.survCount = survCount_;
    sp.minLag = geom_.minLag;
    std::memcpy(sp.lags, lags_.data(), sizeof(sp.lags));
    statsKernel_->appendWide(cb, sp, totalHalves * survCount_ * 128u);
    computeBarrier(cb);

    const SolvePush slp{
      geom_.fragmentCount, totalHalves, leftHalves, geom_.fittedHalves,
      survCount_, float(config_.diagonalLoading)};
    solveKernel_->appendWide(cb, slp, geom_.fragmentCount * survCount_);
    computeBarrier(cb);

    const uint32_t totalOut = channels * geom_.cpiSamples;
    PromotePush pp{};
    pp.count = totalOut;
    pp.window = geom_.cpiSamples;
    pp.capacity = capacity;
    pp.head = head;
    pp.stepSamples = geom_.stepSamples;
    pp.fragmentCount = geom_.fragmentCount;
    pp.refCh = refChannel_;
    pp.survPack = survPack_;
    pp.survCount = survCount_;
    pp.leftAvail = leftAvail;
    pp.rightAvail = rightAvail;
    pp.minLag = geom_.minLag;
    std::memcpy(pp.lags, lags_.data(), sizeof(pp.lags));
    promoteKernel_->appendWide(cb, pp, totalOut);
    computeBarrier(cb);
  }
};

} // namespace gpu_sliding_eca
