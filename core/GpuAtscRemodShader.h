#pragma once
#include "FloatFloatShader.h"
#include <string>

// Self-contained GLSL 450 compute shaders for true full ATSC 1.0 8-VSB
// demodulation, multipath equalization (Complex Turbo IB-DFE + GPU tile-parallel
// 12-way 4-state soft-decision Viterbi), and clean 8-VSB RRC remodulation.
//
// Wide-GPU portable: uses ONLY FP32 + float-float (`ff_*`) phase/grid arithmetic
// with ZERO `GL_ARB_gpu_shader_fp64` (`shaderFloat64`), <= 128-thread workgroups,
// <= 9.5 KB shared memory, and <= 64-byte push constants.
namespace blah2::gpu_atsc_remod {

inline const std::string kCommonHeader = std::string("#version 450\n") + float_float::glsl + R"glsl(
const float K_TWO_PI = 6.28318530717958647692;
const float K_PILOT_AMP = 1.25;
const float K_PILOT_BASEBAND_AMP = 1.7677669529663689; // 1.25 * sqrt(2)

vec2 cmul(vec2 a, vec2 b) { return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }
vec2 cmul_conj(vec2 a, vec2 b) { return vec2(a.x * b.x + a.y * b.y, a.y * b.x - a.x * b.y); }

// High-precision oscillator exp(j * 2*pi * cycles) from float-float cycles (~48-bit phase).
vec2 ff_polar_cycles(vec2 cyc) {
  float k = floor(cyc.x + 0.5);
  float frac = (cyc.x - k) + cyc.y;
  float ang = frac * K_TWO_PI;
  return vec2(cos(ang), sin(ang));
}

// Multiply by (+j)^(n & 3)
vec2 mul_pos_j(vec2 v, uint n) {
  uint m = n & 3u;
  if (m == 0u) return v;
  if (m == 1u) return vec2(-v.y, v.x);
  if (m == 2u) return vec2(-v.x, -v.y);
  return vec2(v.y, -v.x);
}

// Multiply by (-j)^(n & 3)
vec2 mul_neg_j(vec2 v, uint n) {
  uint m = n & 3u;
  if (m == 0u) return v;
  if (m == 1u) return vec2(v.y, -v.x);
  if (m == 2u) return vec2(-v.x, -v.y);
  return vec2(-v.y, v.x);
}

float hard_slice_8vsb(float y) {
  if (y < -6.0) return -7.0;
  if (y < -4.0) return -5.0;
  if (y < -2.0) return -3.0;
  if (y <  0.0) return -1.0;
  if (y <  2.0) return  1.0;
  if (y <  4.0) return  3.0;
  if (y <  6.0) return  5.0;
  return 7.0;
}
)glsl";

// ----------------------------------------------------------------------------
// 1. Unpack FP64 raw -> FP32 + RMS energy reduction + decimated pilot stream
//    + fail-closed raw pass-through copy.
// Bindings:
//   0: raw         (uvec4[], FP64 complex input)
//   1: rawF32      (vec2[],  FP32 complex cache)
//   2: partials    (uvec4[], per-WG ff energy + bad flag)
//   3: pilotDecim  (vec2[],  decimated pilot stream)
//   4: clutterOut  (uvec4[], FP64 clutter output for fail-closed copy)
//   5: ambigOut    (uvec4[], FP64 ambiguity output for fail-closed copy)
// ----------------------------------------------------------------------------
inline const std::string kUnpackPilotShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer RawIn { uvec4 raw[]; };
layout(binding = 1) buffer RawF32 { vec2 rawF32[]; };
layout(binding = 2) buffer Partials { uvec4 partials[]; };
layout(binding = 3) writeonly buffer PilotOut { vec2 pilotDecim[]; };
layout(binding = 4) writeonly buffer ClutterOut { uvec4 clutterOut[]; };
layout(binding = 5) writeonly buffer AmbigOut { uvec4 ambigOut[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;      // 0=unpack+rms, 1=pilotDecim, 2=failClosedCopy
  uint nSamples;
  uint decim;
  uint freqLo;
  uint freqHi;
  uint srcOffset;
  uint copyFlags; // bit0=writeClutter, bit1=writeAmbig
} p;

shared vec2 shPow[128];
shared uint shBad[128];

void main() {
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint lid = gl_LocalInvocationID.x;
  uint gid = wg * 128u + lid;

  if (p.mode == 0u) {
    vec2 pw = vec2(0.0);
    uint bad = 0u;
    if (gid < p.nSamples) {
      uvec4 b = raw[p.srcOffset + gid];
      if (!f64_bits_finite(b.xy) || !f64_bits_finite(b.zw)) {
        bad = 1u;
        rawF32[gid] = vec2(0.0);
      } else {
        vec2 v = vec2(f32_from_f64_bits(b.xy), f32_from_f64_bits(b.zw));
        if (any(isnan(v)) || any(isinf(v))) {
          bad = 1u;
          rawF32[gid] = vec2(0.0);
        } else {
          rawF32[gid] = v;
          pw = ff_norm2_f32(v);
        }
      }
    }
    shPow[lid] = pw;
    shBad[lid] = bad;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shPow[lid] = ff_add_sloppy(shPow[lid], shPow[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      partials[wg] = uvec4(floatBitsToUint(shPow[0].x), floatBitsToUint(shPow[0].y), shBad[0], 0u);
    }
    return;
  }

  if (p.mode == 1u) {
    if (gid >= p.count) return;
    vec2 freqFF = ff_from_f64_bits(uvec2(p.freqLo, p.freqHi));
    uint base = gid * p.decim;
    uint endIdx = min(base + p.decim, p.nSamples);
    vec2 rot = ff_polar_cycles(ff_mul(ff_from_u32(base), freqFF));
    vec2 stepRot = ff_polar_cycles(freqFF);
    vec2 acc = vec2(0.0);
    for (uint idx = base; idx < endIdx; ++idx) {
      acc += cmul(rawF32[idx], rot);
      rot = cmul(rot, stepRot);
    }
    pilotDecim[gid] = acc / float(max(1u, endIdx - base));
    return;
  }

  if (p.mode == 2u) {
    if (gid >= p.nSamples) return;
    uvec4 b = raw[p.srcOffset + gid];
    if ((p.copyFlags & 1u) != 0u) clutterOut[gid] = b;
    if ((p.copyFlags & 2u) != 0u) ambigOut[gid] = b;
    return;
  }

  if (p.mode == 3u) {
    // 1-WG final reduction of p.count RMS partials into partials[0].
    vec2 pw = vec2(0.0);
    uint bad = 0u;
    for (uint i = lid; i < p.count; i += 128u) {
      uvec4 v = partials[i];
      pw = ff_add_sloppy(pw, vec2(uintBitsToFloat(v.x), uintBitsToFloat(v.y)));
      bad |= v.z;
    }
    shPow[lid] = pw;
    shBad[lid] = bad;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shPow[lid] = ff_add_sloppy(shPow[lid], shPow[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      partials[0] = uvec4(floatBitsToUint(shPow[0].x), floatBitsToUint(shPow[0].y), shBad[0], 0u);
    }
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 2. Coalesced Four-Step Shared-Memory Batched Radix-2 FFT (8192 & 16384)
//    N = R * C where R = 128, C in {64, 128}.
//    TILE = 4 columns/rows per workgroup -> 5.1 KB shared memory (2x higher
//    SM/CU occupancy on NVIDIA Ada & AMD Polaris vs TILE=8), hoisted stage
//    loop (7 barriers total for 4 columns).
//    Dispatch Pass 1: vkCmdDispatch(C / 4, batchCount, 1)
//    Dispatch Pass 2: vkCmdDispatch(R / 4, batchCount, 1)
// ----------------------------------------------------------------------------
inline const std::string kFftFourStep1Shader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer BufA { vec2 bufA[]; };
layout(binding = 1) writeonly buffer BufB { vec2 bufB[]; };
layout(push_constant) uniform Push {
  uint R;
  uint C;
  uint log2R;
  uint log2C;
  float dir;
  float scale;
  uint batchOffset;
  uint unused;
} p;

shared vec2 sh[128][5];
shared vec2 tw128[64];

uint bitrev7(uint x) {
  return ((x & 1u) << 6u) | ((x & 2u) << 4u) | ((x & 4u) << 2u) | (x & 8u) |
         ((x & 16u) >> 2u) | ((x & 32u) >> 4u) | ((x & 64u) >> 6u);
}

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint c0 = gl_WorkGroupID.x * 4u;
  uint batch = gl_WorkGroupID.y + p.batchOffset;
  uint N = p.R * p.C;
  uint base = batch * N;

  if (lid < 64u) {
    float a = p.dir * (6.2831853071795864769 / 128.0) * float(lid);
    tw128[lid] = vec2(cos(a), sin(a));
  }

  // Coalesced load of 128 x 4 tile (r = 0..127, dc = 0..3) with DIT bit-reversal in r.
  for (uint t = 0u; t < 4u; ++t) {
    uint idx = t * 128u + lid;
    uint r = idx >> 2u;
    uint dc = idx & 3u;
    sh[bitrev7(r)][dc] = bufA[base + (r << p.log2C) + c0 + dc];
  }
  memoryBarrierShared();
  barrier();

  // In-place 128-point radix-2 DIT FFT on all 4 columns (7 barriers TOTAL!).
  uint colLocal = lid >> 6u; // 0 or 1
  uint bIdx = lid & 63u;     // 0..63
  for (uint st = 0u; st < 7u; ++st) {
    uint halfLen = 1u << st;
    uint j = bIdx & (halfLen - 1u);
    uint grp = bIdx >> st;
    uint i0 = (grp << (st + 1u)) + j;
    uint i1 = i0 + halfLen;
    vec2 w = tw128[j << (6u - st)];
    for (uint pair = 0u; pair < 2u; ++pair) {
      uint dc = pair * 2u + colLocal;
      vec2 u = sh[i0][dc];
      vec2 v = cmul(sh[i1][dc], w);
      sh[i0][dc] = u + v;
      sh[i1][dc] = u - v;
    }
    memoryBarrierShared();
    barrier();
  }

  // Apply four-step twiddle W_N^(dir * k1 * c) on-chip (zero extra barrier) and coalesced store.
  float twStep = p.dir * (6.2831853071795864769 / float(N));
  for (uint t = 0u; t < 4u; ++t) {
    uint idx = t * 128u + lid;
    uint k1 = idx >> 2u;
    uint dc = idx & 3u;
    uint c = c0 + dc;
    float ang = twStep * float(k1 * c);
    bufB[base + (k1 << p.log2C) + c] = cmul(sh[k1][dc], vec2(cos(ang), sin(ang)));
  }
}
)glsl";

inline const std::string kFftFourStep2Shader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) writeonly buffer BufA { vec2 bufA[]; };
layout(binding = 1) readonly buffer BufB { vec2 bufB[]; };
layout(push_constant) uniform Push {
  uint R;
  uint C;
  uint log2R;
  uint log2C;
  float dir;
  float scale;
  uint batchOffset;
  uint unused;
} p;

shared vec2 sh[128][5];
shared vec2 tw64[64];

uint bitrev7(uint x) {
  return ((x & 1u) << 6u) | ((x & 2u) << 4u) | ((x & 4u) << 2u) | (x & 8u) |
         ((x & 16u) >> 2u) | ((x & 32u) >> 4u) | ((x & 64u) >> 6u);
}

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint k1Base = gl_WorkGroupID.x * 4u;
  uint batch = gl_WorkGroupID.y + p.batchOffset;
  uint N = p.R * p.C;
  uint base = batch * N;

  if (lid < (p.C >> 1u)) {
    float a = p.dir * (6.2831853071795864769 / float(p.C)) * float(lid);
    tw64[lid] = vec2(cos(a), sin(a));
  }

  // Coalesced load of 4 rows (dk = 0..3, c = 0..C-1) from bufB with bit-reversal in c.
  uint totalElems = p.C * 4u;
  uint cMask = p.C - 1u;
  uint shiftBit = (p.log2C == 6u) ? 1u : 0u;
  for (uint idx = lid; idx < totalElems; idx += 128u) {
    uint dk = idx >> p.log2C;
    uint c = idx & cMask;
    uint br = bitrev7(c) >> shiftBit;
    sh[br][dk] = bufB[base + ((k1Base + dk) << p.log2C) + c];
  }
  memoryBarrierShared();
  barrier();

  if (p.C == 128u) {
    uint rowLocal = lid >> 6u;
    uint bIdx = lid & 63u;
    for (uint st = 0u; st < 7u; ++st) {
      uint halfLen = 1u << st;
      uint j = bIdx & (halfLen - 1u);
      uint grp = bIdx >> st;
      uint i0 = (grp << (st + 1u)) + j;
      uint i1 = i0 + halfLen;
      vec2 w = tw64[j << (6u - st)];
      for (uint pair = 0u; pair < 2u; ++pair) {
        uint dk = pair * 2u + rowLocal;
        vec2 u = sh[i0][dk];
        vec2 v = cmul(sh[i1][dk], w);
        sh[i0][dk] = u + v;
        sh[i1][dk] = u - v;
      }
      memoryBarrierShared();
      barrier();
    }
  } else {
    // C == 64: 32 butterflies x all 4 rows simultaneously in 6 barriers TOTAL!
    uint dk = lid >> 5u;   // 0..3
    uint bIdx = lid & 31u; // 0..31
    for (uint st = 0u; st < 6u; ++st) {
      uint halfLen = 1u << st;
      uint j = bIdx & (halfLen - 1u);
      uint grp = bIdx >> st;
      uint i0 = (grp << (st + 1u)) + j;
      uint i1 = i0 + halfLen;
      vec2 w = tw64[j << (5u - st)];
      vec2 u = sh[i0][dk];
      vec2 v = cmul(sh[i1][dk], w);
      sh[i0][dk] = u + v;
      sh[i1][dk] = u - v;
      memoryBarrierShared();
      barrier();
    }
  }

  // Coalesced store to bufA[k2 * R + (k1Base + dk)] scaled by p.scale.
  for (uint idx = lid; idx < totalElems; idx += 128u) {
    uint k2 = idx >> 2u;
    uint dk = idx & 3u;
    bufA[base + (k2 << p.log2R) + k1Base + dk] = sh[k2][dk] * p.scale;
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 3. RRC Matched Filter + 2x Upsample Overlap-Save Helpers
//    mode 0: pack 8K blocks of rawF32 * invRms * exp(-j 2pi cfo n / fs) -> fftA
//    mode 1: multiply fftA(8K) * hRrc8k -> zero-pad into fftB(16K)
//    mode 2: extract valid 15360 samples from fftB(16K) -> r2x
// ----------------------------------------------------------------------------
inline const std::string kRrcUpsampleShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer RawF32 { vec2 rawF32[]; };
layout(binding = 1) buffer FftA { vec2 fftA[]; };
layout(binding = 2) buffer FftB { vec2 fftB[]; };
layout(binding = 3) writeonly buffer R2xOut { vec2 r2x[]; };
layout(binding = 4) readonly buffer HRrc8k { float hRrc8k[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint nSamples;
  uint firstBlock;
  uint cfoLo;
  uint cfoHi;
  float invRms;
  uint numBlocks;
} p;

void main() {
  uint gid = (gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x) * 128u + gl_LocalInvocationID.x;
  if (gid >= p.count) return;

  if (p.mode == 0u) {
    uint b = gid >> 13u;      // / 8192
    uint j = gid & 8191u;     // % 8192
    int outSamplePos = int((p.firstBlock + b) * 7680u);
    int idx = outSamplePos - 256 + int(j);
    if (idx >= 0 && idx < int(p.nSamples)) {
      vec2 cfoFF = ff_from_f64_bits(uvec2(p.cfoLo, p.cfoHi));
      vec2 rot = ff_polar_cycles(ff_mul(ff_from_i32(idx), cfoFF));
      fftA[gid] = cmul(rawF32[uint(idx)] * p.invRms, rot);
    } else {
      fftA[gid] = vec2(0.0);
    }
    return;
  }

  if (p.mode == 1u) {
    uint b = gid >> 14u;      // / 16384
    uint k = gid & 16383u;    // % 16384
    uint base8 = b * 8192u;
    vec2 val = vec2(0.0);
    if (k < 4096u) {
      val = fftA[base8 + k] * hRrc8k[k];
    } else if (k == 4096u || k == 12288u) {
      val = 0.5 * fftA[base8 + 4096u] * hRrc8k[4096u];
    } else if (k > 12288u) {
      uint k8 = k - 8192u;
      val = fftA[base8 + k8] * hRrc8k[k8];
    }
    fftB[gid] = val;
    return;
  }

  if (p.mode == 2u) {
    uint b = gid / 15360u;
    uint j = gid - b * 15360u;
    uint outIdx = (p.firstBlock + b) * 15360u + j;
    if (outIdx < 2u * p.nSamples) {
      r2x[outIdx] = fftB[b * 16384u + 512u + j];
    }
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 4. 20-Tap Kaiser-Sinc Fractional Resampler + Window Extractor + LO De-Rotator
//    mode 0: linear grid resample src -> dst (with optional (+j)^n and ff_polar_cycles)
//    mode 1: narrow Field Sync window resample src -> dst (multiple windows at winStarts[])
//    mode 2: in-place piecewise-linear LO phase de-rotation of dst using knots[]
//    mode 3: extract Field Sync slices from src -> dst (for host Ridge LS CIR solve)
// ----------------------------------------------------------------------------
inline const std::string kKaiserResampleShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer SrcBuf { vec2 src[]; };
layout(binding = 1) buffer DstBuf { vec2 dst[]; };
layout(binding = 2) readonly buffer KaiserLut { float kaiserLut[]; }; // 257 * 20 floats
layout(binding = 3) readonly buffer ParamsBuf { uint udata[]; };      // flexible ff params & knots
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint srcLen;
  uint outLen;
  uint flags;     // bit0=applyPosJ, bit1=applyRot
  uint paramA;    // winLen / numKnots / sliceLen
  uint paramB;    // numWins / prePad
  uint unused;
} p;

vec2 sample_kaiser20(vec2 posFF) {
  vec2 idxFF = ff_floor(posFF);
  int idx = int(idxFF.x);
  float frac = clamp(ff_sub(posFF, idxFF).x, 0.0, 0.9999999);
  float phaseF = frac * 256.0;
  uint p0 = uint(clamp(int(phaseF), 0, 255));
  float alpha = phaseF - float(p0);
  uint base0 = p0 * 20u;
  uint base1 = (p0 + 1u) * 20u;
  int start = idx - 9;
  vec2 acc = vec2(0.0);
  if (start >= 0 && start + 20 <= int(p.srcLen)) {
    uint uStart = uint(start);
    for (uint t = 0u; t < 20u; ++t) {
      float w = mix(kaiserLut[base0 + t], kaiserLut[base1 + t], alpha);
      acc += w * src[uStart + t];
    }
  } else {
    for (int t = 0; t < 20; ++t) {
      int s = start + t;
      if (s >= 0 && s < int(p.srcLen)) {
        float w = mix(kaiserLut[base0 + uint(t)], kaiserLut[base1 + uint(t)], alpha);
        acc += w * src[uint(s)];
      }
    }
  }
  return acc;
}

void main() {
  uint gid = (gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x) * 128u + gl_LocalInvocationID.x;
  if (gid >= p.count) return;

  if (p.mode == 0u) {
    // udata[0..7]: startPos(f64), step(f64), rot0(f64), rotStep(f64)
    vec2 startFF = ff_from_f64_bits(uvec2(udata[0], udata[1]));
    vec2 stepFF  = ff_from_f64_bits(uvec2(udata[2], udata[3]));
    vec2 posFF = ff_add(startFF, ff_mul(ff_from_u32(gid), stepFF));
    vec2 v = sample_kaiser20(posFF);
    if ((p.flags & 2u) != 0u) {
      vec2 rot0FF = ff_from_f64_bits(uvec2(udata[4], udata[5]));
      vec2 rotStepFF = ff_from_f64_bits(uvec2(udata[6], udata[7]));
      vec2 cyc = ff_add(rot0FF, ff_mul(ff_from_u32(gid), rotStepFF));
      v = cmul(v, ff_polar_cycles(cyc));
    }
    if ((p.flags & 1u) != 0u) {
      v = mul_pos_j(v, gid);
    }
    dst[gid] = v;
    return;
  }

  if (p.mode == 1u) {
    // Narrow Field Sync window extraction: udata[0..3] = startPos(f64), step(f64), udata[8 + w] = winStart[w]
    uint winLen = p.paramA;
    uint w = gid / winLen;
    uint j = gid - w * winLen;
    if (w >= p.paramB) return;
    uint symN = udata[8u + w] + j;
    vec2 startFF = ff_from_f64_bits(uvec2(udata[0], udata[1]));
    vec2 stepFF  = ff_from_f64_bits(uvec2(udata[2], udata[3]));
    vec2 posFF = ff_add(startFF, ff_mul(ff_from_u32(symN), stepFF));
    vec2 v = sample_kaiser20(posFF);
    if ((p.flags & 1u) != 0u) v = mul_pos_j(v, symN);
    dst[gid] = v;
    return;
  }

  if (p.mode == 2u) {
    // Piecewise-linear LO phase de-rotation of dst[gid].
    // udata[0] = numKnots (M <= 64); udata[16 + 2*k] = symPos_f32, udata[16 + 2*k + 1] = phaseRel_f32
    uint M = p.paramA;
    if (M < 2u) return;
    float nf = float(gid);
    float pos0 = uintBitsToFloat(udata[16u]);
    float ph0  = uintBitsToFloat(udata[17u]);
    float pos1 = uintBitsToFloat(udata[18u]);
    float ph1  = uintBitsToFloat(udata[19u]);
    float posL = uintBitsToFloat(udata[16u + 2u * (M - 1u)]);
    float phL  = uintBitsToFloat(udata[16u + 2u * (M - 1u) + 1u]);
    float posLm1 = uintBitsToFloat(udata[16u + 2u * (M - 2u)]);
    float phLm1  = uintBitsToFloat(udata[16u + 2u * (M - 2u) + 1u]);
    float phiRel = 0.0;
    if (nf <= pos0) {
      float slope = (pos1 > pos0) ? ((ph1 - ph0) / (pos1 - pos0)) : 0.0;
      phiRel = (nf - pos0) * slope;
    } else if (nf >= posL) {
      float slope = (posL > posLm1) ? ((phL - phLm1) / (posL - posLm1)) : 0.0;
      phiRel = (phL - ph0) + (nf - posL) * slope;
    } else {
      uint lo = 0u;
      uint hi = M - 1u;
      while (lo + 1u < hi) {
        uint mid = (lo + hi) >> 1u;
        if (uintBitsToFloat(udata[16u + 2u * mid]) <= nf) lo = mid; else hi = mid;
      }
      float t0 = uintBitsToFloat(udata[16u + 2u * lo]);
      float p0v = uintBitsToFloat(udata[16u + 2u * lo + 1u]);
      float t1 = uintBitsToFloat(udata[16u + 2u * hi]);
      float p1v = uintBitsToFloat(udata[16u + 2u * hi + 1u]);
      float w = (t1 > t0) ? clamp((nf - t0) / (t1 - t0), 0.0, 1.0) : 0.0;
      phiRel = mix(p0v, p1v, w) - ph0;
    }
    vec2 rot = vec2(cos(-phiRel), sin(-phiRel));
    dst[gid] = cmul(dst[gid], rot);
    return;
  }

  if (p.mode == 3u) {
    // Extract slices of length paramA starting at udata[8 + w] - paramB from src -> dst
    uint sliceLen = p.paramA;
    uint w = gid / sliceLen;
    uint j = gid - w * sliceLen;
    if (w >= p.paramB) return;
    int idx = int(udata[8u + w]) - int(p.flags) + int(j);
    dst[gid] = (idx >= 0 && idx < int(p.srcLen)) ? src[uint(idx)] : vec2(0.0);
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 5. GPU PN511 Overlap-Save FFT Cross-Correlation + Per-Block Peak Finder
//    mode 0: reduce mean of zAcq[0..meanCount-1] into peakOut[0] (1 WG)
//    mode 1: pack 16K overlap-save blocks of (zAcq - zMean) into fftA
//    mode 2: multiply fftA by conj(FFT(PN511))
//    mode 3: find max |corr[idx]| per 2048-symbol tile into peakOut[]
// ----------------------------------------------------------------------------
inline const std::string kPn511CorrShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer ZAcq { vec2 zAcq[]; };
layout(binding = 1) buffer FftA { vec2 fftA[]; };
layout(binding = 2) readonly buffer Pn511Fft { vec2 pn511Fft[]; };
layout(binding = 3) buffer PeakOut { vec4 peakOut[]; }; // (re, im, mag2, idxAsFloatBits)
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint acqLen;
  uint firstBlock;
  float meanRe;
  float meanIm;
  uint totalBlocks;
  uint unused;
} p;

shared vec2 shSum[128];
shared float shBestMag[128];
shared uint shBestIdx[128];
shared vec2 shBestVal[128];

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 128u + lid;

  if (p.mode == 0u) {
    uint limit = min(p.acqLen, 131072u);
    vec2 acc = vec2(0.0);
    for (uint i = lid; i < limit; i += 128u) acc += zAcq[i];
    shSum[lid] = acc;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shSum[lid] += shSum[lid + s];
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      vec2 meanV = shSum[0] / float(max(1u, limit));
      peakOut[511] = vec4(meanV, 0.0, 0.0);
    }
    return;
  }

  if (p.mode == 1u) {
    if (gid >= p.count) return;
    uint b = gid >> 14u;
    uint j = gid & 16383u;
    uint outPos = (p.firstBlock + b) * 15360u;
    // Overlap-save for forward cross-correlation sum_{m=0..510} z[n+m]*conj(pn[m]):
    // pack z[outPos + j] for j in 0..16383 -> valid lags are j in 0..15359!
    uint idx = outPos + j;
    vec2 meanV = peakOut[511].xy;
    fftA[gid] = (idx < p.acqLen) ? (zAcq[idx] - meanV) : vec2(0.0);
    return;
  }

  if (p.mode == 2u) {
    if (gid >= p.count) return;
    uint k = gid & 16383u;
    fftA[gid] = cmul(fftA[gid], pn511Fft[k]);
    return;
  }

  if (p.mode == 3u) {
    // One WG per 15360-valid-symbol block finds top peak in that block (split into 8 sub-tiles of 1920?
    // Even simpler: 1 WG per 1920-symbol sub-tile, 8 sub-tiles per 15360 block -> ~144 peaks total!).
    uint subTile = wg;
    uint b = subTile >> 3u;
    uint sub = subTile & 7u;
    if (b >= p.totalBlocks) return;
    uint validStart = sub * 1920u;
    uint validEnd = validStart + 1920u;
    uint globalBlockBase = (p.firstBlock + b) * 15360u;
    float bestM = -1.0;
    uint bestI = 0u;
    vec2 bestV = vec2(0.0);
    for (uint j = validStart + lid; j < validEnd; j += 128u) {
      uint symPos = globalBlockBase + j;
      if (symPos + 704u <= p.acqLen) {
        vec2 c = fftA[b * 16384u + j];
        float m2 = dot(c, c);
        if (m2 > bestM) {
          bestM = m2;
          bestI = symPos;
          bestV = c;
        }
      }
    }
    shBestMag[lid] = bestM;
    shBestIdx[lid] = bestI;
    shBestVal[lid] = bestV;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s && shBestMag[lid + s] > shBestMag[lid]) {
        shBestMag[lid] = shBestMag[lid + s];
        shBestIdx[lid] = shBestIdx[lid + s];
        shBestVal[lid] = shBestVal[lid + s];
      }
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      peakOut[(p.firstBlock * 8u) + subTile] =
          vec4(shBestVal[0].x, shBestVal[0].y, shBestMag[0], uintBitsToFloat(shBestIdx[0]));
    }
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 6. Batched 16K Overlap-Save Complex Turbo IB-DFE + CIR FFT + Remod RRC FFT
//    Bindings:
//      0: zBuf      (vec2[], received symbol stream)
//      1: aClean    (float[], Viterbi/RS symbols without pilot)
//      2: yEq       (float[], equalized soft symbols without pilot)
//      3: fftA      (vec2[], chunk FFT buffer A)
//      4: fftB      (vec2[], chunk FFT buffer B)
//      5: hBank     (vec2[], F x 16384 per-Field-Sync H(f))
//      6: tables    (vec4[], [0..16383]: (hVsb, mRc, 2*hRrc16k, inBand))
//      7: auxBuf    (vec4[], cirUpload / blockMu / remodCorrPartials / uTxOut)
//    Modes:
//      0: pack F time-domain CIRs from auxBuf -> fftA (for 16K FFT -> hBank)
//      1: copy fftA -> hBank
//      2: pack Z overlap-save blocks -> fftA
//      3: compute per-block mu (1 WG per block) -> auxBuf[b].x
//      4: Pass 0 frequency-domain MMSE: fftA = (F / mu) * Z
//      5: pack (aClean + 1.25) overlap-save blocks -> fftB (ready for FFT into fftB/fftA)
//      6: Pass >= 1 IB-DFE frequency-domain: fftA = fNorm * Z - (fNorm*H - 1)*(X*hVsb)
//      7: extract yEq[outPos + j] = fftA[b*16384 + 512 + j].x - 1.25
//      8: remodCorr freq multiply: fftA = X * hVsb * H (then IFFT -> mode 9 reduces <z, zm>)
//      9: remodCorr reduction per block (1 WG per block -> auxBuf[b] = (dotRe, dotIm, pZ, pM))
//     10: Stage 7 RRC remod pack: fftA = aClean[idx] * (-j)^idx (NO pilot!)
//     11: Stage 7 RRC freq multiply: fftA *= (2.0 * hRrc16k)
//     12: Stage 7 extract uTx -> auxBuf/uTx (we bind uTx at binding 0 via a separate descriptor or reuse zBuf?
//         Even cleaner: write uTx into hBank? No, dedicated uTx binding at 8? Max 8 bindings is safe on all GPUs;
//         we reuse binding 0 as writable or keep a tiny 3-binding remodRrcShader!).
// ----------------------------------------------------------------------------
inline const std::string kIbdfeShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer ZBuf { vec2 zBuf[]; };
layout(binding = 1) readonly buffer AClean { float aClean[]; };
layout(binding = 2) writeonly buffer YEq { float yEq[]; };
layout(binding = 3) buffer FftA { vec2 fftA[]; };
layout(binding = 4) buffer FftB { vec2 fftB[]; };
layout(binding = 5) buffer HBank { vec2 hBank[]; };
layout(binding = 6) readonly buffer Tables { vec4 tables[]; }; // x=hVsb, y=mRc, z=2*hRrc16k, w=inBand
layout(binding = 7) buffer AuxBuf { vec4 aux[]; };            // [0..63]: blockMeta/mu; [64..]: cir/partials
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;
  uint firstBlock;
  float gamma;
  float oneMinusRho2;
  float sumMRc;
  uint paramA; // numFields / lPre / numBlocks
  uint paramB; // lPost
  uint unused0;
  uint unused1;
  uint unused2;
} p;

shared float shF[128];
shared vec4 shV[128];

// Interpolate H(f) between the two bracketing Field Sync CIRs for global block `gb`.
// aux[gb] = vec4(idx0_as_float, idx1_as_float, weight_w, invMu) for gb in [0..511].
vec2 interpH(uint gb, uint k) {
  vec4 meta = aux[gb];
  uint idx0 = uint(meta.x);
  uint idx1 = uint(meta.y);
  float w = meta.z;
  vec2 h0 = hBank[idx0 * 16384u + k];
  if (idx0 == idx1) return h0;
  vec2 h1 = hBank[idx1 * 16384u + k];
  return mix(h0, h1, w);
}

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 128u + lid;

  if (p.mode == 0u) {
    // Pack F CIRs from aux[1024 + (firstBlock + f) * L + l] (stored in .xy) into fftA[f * 16384 + bin].
    if (gid >= p.count) return;
    uint f = p.firstBlock + (gid >> 14u);
    uint k = gid & 16383u;
    uint lPre = p.paramA;
    uint lPost = p.paramB;
    uint L = lPre + lPost + 1u;
    vec2 v = vec2(0.0);
    if (k <= lPost) {
      v = aux[1024u + f * L + lPre + k].xy;
    } else if (k >= 16384u - lPre) {
      uint l = lPre - (16384u - k);
      v = aux[1024u + f * L + l].xy;
    }
    fftA[gid] = v;
    return;
  }

  if (p.mode == 1u) {
    if (gid >= p.count) return;
    hBank[gid] = fftA[gid];
    return;
  }

  if (p.mode == 2u) {
    // Pack Z overlap-save blocks (step=15360, overlap=512) into fftA.
    if (gid >= p.count) return;
    uint b = gid >> 14u;
    uint j = gid & 16383u;
    int inStart = int((p.firstBlock + b) * 15360u) - 512;
    int idx = inStart + int(j);
    fftA[gid] = (idx >= 0 && idx < int(p.numSyms)) ? zBuf[uint(idx)] : vec2(0.0);
    return;
  }

  if (p.mode == 3u) {
    // Compute unbiased normalization mu for global block gb = firstBlock + wg (1 WG per block).
    uint b = wg;
    if (b >= p.paramA) return;
    uint gb = p.firstBlock + b;
    float acc = 0.0;
    for (uint k = lid; k < 16384u; k += 128u) {
      vec4 tbl = tables[k];
      if (tbl.w > 0.5) {
        vec2 H = interpH(gb, k);
        float h2 = dot(H, H);
        float denom = p.oneMinusRho2 * h2 + p.gamma;
        acc += (h2 / denom) * tbl.y;
      }
    }
    shF[lid] = acc;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shF[lid] += shF[lid + s];
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      float mu = max(shF[0] / max(p.sumMRc, 1e-12), 1e-12);
      shF[0] = 1.0 / mu;
    }
    if (p.paramB != 0u) {
      // Static-CIR broadcast: write 1/mu to all eqBlocks [0 .. paramB-1] in parallel!
      memoryBarrierShared();
      barrier();
      float invMu = shF[0];
      for (uint g = lid; g < p.paramB; g += 128u) aux[g].w = invMu;
    } else if (lid == 0u) {
      aux[gb].w = shF[0];
    }
    return;
  }

  if (p.mode == 5u) {
    // Pack (aClean + 1.25) overlap-save blocks into fftA (for DA-CIR & remodCorr).
    if (gid >= p.count) return;
    uint b = gid >> 14u;
    uint j = gid & 16383u;
    int inStart = int((p.firstBlock + b) * 15360u) - 512;
    int idx = inStart + int(j);
    fftA[gid] = (idx >= 0 && idx < int(p.numSyms)) ? vec2(aClean[uint(idx)] + K_PILOT_AMP, 0.0) : vec2(0.0);
    return;
  }

  if (p.mode == 7u) {
    // Extract real-pair yEq from fftB[pr*16384 + 512 + j].x/y - 1.25 (paramA = nb).
    if (gid >= p.count) return;
    uint pr = gid / 15360u;
    uint j = gid - pr * 15360u;
    vec2 v = fftB[pr * 16384u + 512u + j];
    uint b0 = 2u * pr;
    uint out0 = (p.firstBlock + b0) * 15360u + j;
    if (out0 < p.numSyms) {
      yEq[out0] = v.x - K_PILOT_AMP;
    }
    uint b1 = b0 + 1u;
    if (b1 < p.paramA) {
      uint out1 = (p.firstBlock + b1) * 15360u + j;
      if (out1 < p.numSyms) {
        yEq[out1] = v.y - K_PILOT_AMP;
      }
    }
    return;
  }

  if (p.mode == 8u) {
    // Remod model fit: fftA = X * hVsb * H
    if (gid >= p.count) return;
    uint b = gid >> 14u;
    uint gb = p.firstBlock + b;
    uint k = gid & 16383u;
    vec2 H = interpH(gb, k);
    fftA[gid] = cmul(fftA[gid] * tables[k].x, H);
    return;
  }

  if (p.mode == 9u) {
    // Reduce <z, zm>, ||z||^2, ||zm||^2 per block (1 WG per block -> aux[512 + globalBlock])
    uint b = wg;
    if (b >= p.paramA) return;
    uint gb = p.firstBlock + b;
    uint outPos = gb * 15360u;
    uint validCount = (outPos < p.numSyms) ? min(15360u, p.numSyms - outPos) : 0u;
    uint jBegin = (outPos == 0u) ? 256u : 0u;
    uint jEnd = (outPos + validCount == p.numSyms && validCount > 256u) ? (validCount - 256u) : validCount;
    vec4 acc = vec4(0.0);
    for (uint j = jBegin + lid; j < jEnd; j += 128u) {
      vec2 zr = zBuf[outPos + j];
      vec2 zm = fftA[b * 16384u + 512u + j];
      acc.xy += cmul_conj(zr, zm);
      acc.z += dot(zr, zr);
      acc.w += dot(zm, zm);
    }
    shV[lid] = acc;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shV[lid] += shV[lid + s];
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) aux[512u + gb] = shV[0];
    return;
  }

  if (p.mode == 10u) {
    // Stage 7 RRC remod real-pair pack into fftB (nbPairs blocks, paramA = nb; no pilot!).
    // Frequency shift (-j)^n is applied analytically in mode 11 via exact +4096 bin rotation.
    if (gid >= p.count) return;
    uint pr = gid >> 14u;
    uint j = gid & 16383u;
    uint b0 = 2u * pr;
    int idx0 = int((p.firstBlock + b0) * 15360u) - 512 + int(j);
    float a0 = (idx0 >= 0 && idx0 < int(p.numSyms)) ? aClean[uint(idx0)] : 0.0;
    float a1 = 0.0;
    uint b1 = b0 + 1u;
    if (b1 < p.paramA) {
      int idx1 = int((p.firstBlock + b1) * 15360u) - 512 + int(j);
      if (idx1 >= 0 && idx1 < int(p.numSyms)) a1 = aClean[uint(idx1)];
    }
    fftB[gid] = vec2(a0, a1);
    return;
  }

  if (p.mode == 11u) {
    // Stage 7 RRC real-pair unpack from fftB + exact +4096 (-j)^n shift + multiply 2*hRrc16k -> fftA.
    if (gid >= p.count) return;
    uint pr = gid >> 14u;
    uint k = gid & 16383u;
    uint kShift = (k + 4096u) & 16383u;
    uint kShiftNeg = (16384u - kShift) & 16383u;
    vec2 fp = fftB[pr * 16384u + kShift];
    vec2 fm = fftB[pr * 16384u + kShiftNeg];
    float g = tables[k].z;
    uint b0 = 2u * pr;
    fftA[b0 * 16384u + k] = (0.5 * vec2(fp.x + fm.x, fp.y - fm.y)) * g;
    uint b1 = b0 + 1u;
    if (b1 < p.paramA) {
      fftA[b1 * 16384u + k] = (0.5 * vec2(fp.y + fm.y, fm.x - fp.x)) * g;
    }
    return;
  }

  if (p.mode == 12u) {
    // DA-CIR xVsb filter: multiply fftA by hVsb
    if (gid >= p.count) return;
    uint k = gid & 16383u;
    fftA[gid] *= tables[k].x;
    return;
  }

  if (p.mode == 13u) {
    // Pass >= 1 real-pair pack of (aClean + 1.25) into fftA (nbPairs blocks, paramA = nb).
    if (gid >= p.count) return;
    uint pr = gid >> 14u;
    uint j = gid & 16383u;
    uint b0 = 2u * pr;
    int idx0 = int((p.firstBlock + b0) * 15360u) - 512 + int(j);
    float a0 = (idx0 >= 0 && idx0 < int(p.numSyms)) ? (aClean[uint(idx0)] + K_PILOT_AMP) : 0.0;
    float a1 = 0.0;
    uint b1 = b0 + 1u;
    if (b1 < p.paramA) {
      int idx1 = int((p.firstBlock + b1) * 15360u) - 512 + int(j);
      if (idx1 >= 0 && idx1 < int(p.numSyms)) a1 = aClean[uint(idx1)] + K_PILOT_AMP;
    }
    fftA[gid] = vec2(a0, a1);
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 6b. Real-Pair IB-DFE Frequency Equalizer + Persistent Z(f) Cache Shader
//     (6 bindings <= 8 limit on all GPUs!)
//     mode 0: Pass 0 MMSE + save Z(f) into zSpec + Hermitian-pair pack -> fftB
//     mode 1: Pass >= 1 IB-DFE reading cached zSpec + real-pair unpack X from fftA
//             + Hermitian-pair pack -> fftB
// ----------------------------------------------------------------------------
inline const std::string kIbdfeEqShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer FftA { vec2 fftA[]; };
layout(binding = 1) writeonly buffer FftB { vec2 fftB[]; };
layout(binding = 2) buffer ZSpec { vec2 zSpec[]; };
layout(binding = 3) readonly buffer HBank { vec2 hBank[]; };
layout(binding = 4) readonly buffer Tables { vec4 tables[]; }; // x=hVsb, y=mRc, z=2*hRrc16k, w=inBand
layout(binding = 5) readonly buffer AuxBuf { vec4 aux[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;
  uint firstBlock;
  float gamma;
  float oneMinusRho2;
  float sumMRc;
  uint paramA; // nb (valid blocks in chunk)
  uint paramB; // saveZSpec (1 on Pass 0 when totalPasses > 1)
  uint unused0;
  uint unused1;
  uint unused2;
} p;

vec2 interpH(uint gb, uint k) {
  vec4 meta = aux[gb];
  uint idx0 = uint(meta.x);
  uint idx1 = uint(meta.y);
  float w = meta.z;
  vec2 h0 = hBank[idx0 * 16384u + k];
  if (idx0 == idx1) return h0;
  vec2 h1 = hBank[idx1 * 16384u + k];
  return mix(h0, h1, w);
}

vec2 evalPass0(uint b, uint gb, uint kk) {
  vec4 tbl = tables[kk];
  if (tbl.w < 0.5) return vec2(0.0);
  vec2 H = interpH(gb, kk);
  float h2 = dot(H, H);
  float denom = p.oneMinusRho2 * h2 + p.gamma;
  vec2 fNorm = vec2(H.x, -H.y) * (aux[gb].w / denom);
  return cmul(fNorm, fftA[b * 16384u + kk]);
}

vec2 evalPass1(uint gb, uint kk, vec2 xVal) {
  vec4 tbl = tables[kk];
  if (tbl.w < 0.5) return vec2(0.0);
  vec2 H = interpH(gb, kk);
  float h2 = dot(H, H);
  float denom = p.oneMinusRho2 * h2 + p.gamma;
  vec2 fNorm = vec2(H.x, -H.y) * (aux[gb].w / denom);
  vec2 bVal = cmul(fNorm, H) - vec2(1.0, 0.0);
  vec2 xTil = xVal * tbl.x;
  vec2 zVal = zSpec[gb * 16384u + kk];
  return cmul(fNorm, zVal) - cmul(bVal, xTil);
}

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 128u + lid;
  if (gid >= p.count) return;

  uint pr = gid >> 14u;
  uint k = gid & 16383u;
  uint kNeg = (16384u - k) & 16383u;
  uint b0 = 2u * pr;
  uint b1 = b0 + 1u;
  uint gb0 = p.firstBlock + b0;
  uint gb1 = p.firstBlock + b1;
  bool has1 = (b1 < p.paramA);

  if (p.mode == 0u) {
    // Save Z(f) for Pass >= 1 so Z is NEVER re-FFT'd!
    if (p.paramB != 0u) {
      zSpec[gb0 * 16384u + k] = fftA[b0 * 16384u + k];
      if (has1) zSpec[gb1 * 16384u + k] = fftA[b1 * 16384u + k];
    }
    vec2 e0p = evalPass0(b0, gb0, k);
    vec2 e0m = evalPass0(b0, gb0, kNeg);
    vec2 r0 = 0.5 * vec2(e0p.x + e0m.x, e0p.y - e0m.y);
    vec2 r1 = vec2(0.0);
    if (has1) {
      vec2 e1p = evalPass0(b1, gb1, k);
      vec2 e1m = evalPass0(b1, gb1, kNeg);
      r1 = 0.5 * vec2(e1p.x + e1m.x, e1p.y - e1m.y);
    }
    fftB[gid] = vec2(r0.x - r1.y, r0.y + r1.x);
    return;
  }

  // Pass >= 1: unpack real-pair X0, X1 from fftA and read cached Z(f) from zSpec.
  vec2 fp = fftA[pr * 16384u + k];
  vec2 fm = fftA[pr * 16384u + kNeg];
  vec2 x0p = 0.5 * vec2(fp.x + fm.x, fp.y - fm.y);
  vec2 x0m = vec2(x0p.x, -x0p.y);
  vec2 e0p = evalPass1(gb0, k, x0p);
  vec2 e0m = evalPass1(gb0, kNeg, x0m);
  vec2 r0 = 0.5 * vec2(e0p.x + e0m.x, e0p.y - e0m.y);
  vec2 r1 = vec2(0.0);
  if (has1) {
    vec2 x1p = 0.5 * vec2(fp.y + fm.y, fm.x - fp.x);
    vec2 x1m = vec2(x1p.x, -x1p.y);
    vec2 e1p = evalPass1(gb1, k, x1p);
    vec2 e1m = evalPass1(gb1, kNeg, x1m);
    r1 = 0.5 * vec2(e1p.x + e1m.x, e1p.y - e1m.y);
  }
  fftB[gid] = vec2(r0.x - r1.y, r0.y + r1.x);
}
)glsl";

// ----------------------------------------------------------------------------
// 7. Data-Aided CIR Correlation + Stage 7 uTx Extract Shader
//    mode 0: filter xDa (4 x 16K blocks) -> already done by fftA*hVsb; extract xVsb into uTxBuf
//    mode 1: direct 241-lag Hermitian correlation rzx[-lPre..+lPost] and rxx[0..L-1] (1 WG per lag!)
//    mode 2: extract valid 15360 samples from fftA into uTxBuf (Stage 7 RRC remodulation output)
// ----------------------------------------------------------------------------
inline const std::string kDaCirAndUtxShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer ZBuf { vec2 zBuf[]; };
layout(binding = 1) readonly buffer FftA { vec2 fftA[]; };
layout(binding = 2) buffer UTxBuf { vec2 uTx[]; };
layout(binding = 3) writeonly buffer CorrOut { vec4 corrOut[]; }; // xy=rzx[c], zw=rxx[c]
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;
  uint firstBlock;
  uint winStart;
  uint winLen;
  uint lPre;
  uint L;
} p;

shared vec4 shC[128];

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 128u + lid;

  if (p.mode == 0u) {
    // Extract 15360 valid samples per block from fftA -> uTx (used for both xVsb DA-CIR and Stage 7 uTx!)
    if (gid >= p.count) return;
    uint b = gid / 15360u;
    uint j = gid - b * 15360u;
    uint outIdx = (p.firstBlock + b) * 15360u + j;
    if (outIdx < p.numSyms) {
      uTx[outIdx] = fftA[b * 16384u + 512u + j];
    }
    return;
  }

  if (p.mode == 1u) {
    // One WG per tap c in [0 .. L-1]:
    // lag_zx = int(c) - int(lPre), lag_xx = int(c) (since rxx[-k] = conj(rxx[k])!)
    uint c = wg;
    if (c >= p.L) return;
    int lagZx = int(c) - int(p.lPre);
    int lagXx = int(c);
    uint nStart = p.lPre + 256u;
    uint nEnd = (p.winLen > p.L + 256u) ? (p.winLen - p.L) : 0u;
    vec4 acc = vec4(0.0);
    for (uint n = nStart + lid; n < nEnd; n += 128u) {
      vec2 zn = zBuf[p.winStart + n];
      vec2 xn = uTx[n];
      vec2 xZx = uTx[uint(int(n) - lagZx)];
      vec2 xXx = uTx[uint(int(n) - lagXx)];
      acc.xy += cmul_conj(zn, xZx);
      acc.zw += cmul_conj(xn, xXx);
    }
    shC[lid] = acc;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shC[lid] += shC[lid + s];
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) corrOut[p.firstBlock * p.L + c] = shC[0];
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 8. GPU Tile-Parallel 12-Way 4-State Soft-Decision Viterbi + Sync Insert + MER
//    Closed-form A/53 (seg % 3) * 4 indexing: ZERO demux pass, ZERO atomics!
//    mode 0 (kTiledViterbiShader): local_size_x = 64, TILE=64, GUARD=16, LEN=96,
//      2-bit/state (8-bit/step) packed 4 steps per uint into shared uint shTb[24][64]
//      (6.0 KB on-chip SRAM -> high SM occupancy, ZERO thread stack spill, 25% less guard!).
//    mode 1 (kSyncInsertMerShader): local_size_x = 128, inserts exact Segment/Field Sync
//      symbols into aClean and reduces MSE & hard-slice mismatch.
// ----------------------------------------------------------------------------
inline const std::string kTiledViterbiShader = kCommonHeader + R"glsl(
layout(local_size_x = 64) in;
layout(binding = 0) readonly buffer YEq { float yEq[]; };
layout(binding = 1) buffer AClean { float aClean[]; };
layout(binding = 2) writeonly buffer Z3Packed { uint z3Packed[]; };
layout(binding = 3) readonly buffer KnownSync { float knownSync[]; };
layout(binding = 4) writeonly buffer MerPartials { vec4 merPartials[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;
  int fs0;
  int mMin;
  uint tilesPerBranch;
  uint fs0Odd;
  uint writeZ3;
} p;

shared uint shTb[24][64];

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 64u + lid;
  if (gid >= p.count) return;

  // Coalesced mapping: 12 adjacent threads cover branches e=0..11 of the same tile,
  // reading consecutive symbols from yEq and writing consecutive symbols to aClean!
  uint tile = gid / 12u;
  uint e = gid - tile * 12u;
  if (tile >= p.tilesPerBranch) return;

  const int TILE = 64;
  const int GUARD = 16;
  const int LEN = 96; // GUARD + TILE + GUARD

  int mCoreStart = p.mMin + int(tile) * TILE;
  int mStart = mCoreStart - GUARD;

  // Compute exact A/53 symbol index ONCE at mStart, then step incrementally (0 divisions in inner loop!).
  int fieldNum = (mStart >= 0) ? (mStart / 21528) : -(((-mStart - 1) / 21528) + 1);
  int inFieldM = mStart - fieldNum * 21528;
  uint dataSeg = uint(inFieldM / 69);
  uint q = uint(inFieldM - int(dataSeg) * 69);
  uint s0 = (e + 12u - (dataSeg % 3u) * 4u) % 12u;
  int fieldBase = p.fs0 + fieldNum * 260416;
  int symIdx = fieldBase + int(dataSeg + 1u) * 832 + 4 + int(s0 + 12u * q);

  int coreSymIdx = 0;
  int coreFieldBase = 0;
  uint coreDataSeg = 0u, coreQ = 0u, coreS0 = 0u;

  float pm0 = 0.0, pm1 = 0.0, pm2 = 0.0, pm3 = 0.0;
  uint tbWord = 0u;

  for (int step = 0; step < LEN; ++step) {
    if (step == GUARD + TILE - 1) {
      coreSymIdx = symIdx; coreFieldBase = fieldBase;
      coreDataSeg = dataSeg; coreQ = q; coreS0 = s0;
    }
    float bm0 = 0.0, bm1 = 0.0, bm2 = 0.0, bm3 = 0.0;
    uint z2_0 = 0u, z2_1 = 0u, z2_2 = 0u, z2_3 = 0u; // bit1 = z2 << 1
    if (symIdx >= 0 && symIdx < int(p.numSyms)) {
      float y = yEq[uint(symIdx)];
      // Thresholded coset branch metrics: exact midpoint cutoffs (-3, -1, +1, +3) halve ALU!
      float c0 = (y <= -3.0) ? -7.0 : 1.0; z2_0 = (y <= -3.0) ? 0u : 2u; float d0 = y - c0; bm0 = d0 * d0;
      float c1 = (y <= -1.0) ? -5.0 : 3.0; z2_1 = (y <= -1.0) ? 0u : 2u; float d1 = y - c1; bm1 = d1 * d1;
      float c2 = (y <=  1.0) ? -3.0 : 5.0; z2_2 = (y <=  1.0) ? 0u : 2u; float d2 = y - c2; bm2 = d2 * d2;
      float c3 = (y <=  3.0) ? -1.0 : 7.0; z2_3 = (y <=  3.0) ? 0u : 2u; float d3 = y - c3; bm3 = d3 * d3;
    }

    // Unrolled 4-state A/53 Fig 5.5 ACS packing 2 bits/state (bit0=branch, bit1=z2):
    float c0a = pm0 + bm0, c0b = pm2 + bm2;
    float npm0 = (c0a <= c0b) ? c0a : c0b;
    uint p0 = (c0a <= c0b) ? z2_0 : (1u | z2_2);

    float c1a = pm0 + bm2, c1b = pm2 + bm0;
    float npm1 = (c1a <= c1b) ? c1a : c1b;
    uint p1 = (c1a <= c1b) ? z2_2 : (1u | z2_0);

    float c2a = pm1 + bm1, c2b = pm3 + bm3;
    float npm2 = (c2a <= c2b) ? c2a : c2b;
    uint p2 = (c2a <= c2b) ? z2_1 : (1u | z2_3);

    float c3a = pm1 + bm3, c3b = pm3 + bm1;
    float npm3 = (c3a <= c3b) ? c3a : c3b;
    uint p3 = (c3a <= c3b) ? z2_3 : (1u | z2_1);

    float minPm = min(min(npm0, npm1), min(npm2, npm3));
    pm0 = npm0 - minPm; pm1 = npm1 - minPm; pm2 = npm2 - minPm; pm3 = npm3 - minPm;

    uint byteVal = p0 | (p1 << 2u) | (p2 << 4u) | (p3 << 6u);
    uint sub = uint(step) & 3u;
    if (sub == 0u) tbWord = byteVal; else tbWord |= (byteVal << (sub * 8u));
    if (sub == 3u) shTb[uint(step) >> 2u][lid] = tbWord;

    // Step m -> m + 1 incrementally (0 divisions!).
    if (q < 68u) {
      ++q;
      symIdx += 12;
    } else {
      q = 0u;
      ++dataSeg;
      if (dataSeg < 312u) {
        s0 = (s0 >= 4u) ? (s0 - 4u) : (s0 + 8u);
        symIdx = fieldBase + int(dataSeg + 1u) * 832 + 4 + int(s0);
      } else {
        dataSeg = 0u;
        fieldBase += 260416;
        s0 = e;
        symIdx = fieldBase + 836 + int(s0);
      }
    }
  }

  uint curSt = 0u;
  float bestPm = pm0;
  if (pm1 < bestPm) { bestPm = pm1; curSt = 1u; }
  if (pm2 < bestPm) { bestPm = pm2; curSt = 2u; }
  if (pm3 < bestPm) { curSt = 3u; }

  uint outBase = (e * p.tilesPerBranch + tile) * 8u;
  uint curW = 0u;
  for (int step = LEN - 1; step >= 0; --step) {
    uint sub = uint(step) & 3u;
    if (sub == 3u) tbWord = shTb[uint(step) >> 2u][lid];
    uint byteVal = (tbWord >> (sub * 8u)) & 255u;
    uint info = (byteVal >> (curSt * 2u)) & 3u;
    uint bit0 = info & 1u;
    uint bit1 = (info >> 1u) & 1u;
    uint prevSt = ((curSt & 2u) >> 1u) | (bit0 << 1u);
    uint z10 = prevSt ^ ((curSt & 1u) << 1u);
    uint z3 = (bit1 << 2u) | z10;
    if (step >= GUARD && step < GUARD + TILE) {
      uint j = uint(step - GUARD);
      if (coreSymIdx >= 0 && coreSymIdx < int(p.numSyms)) {
        aClean[uint(coreSymIdx)] = 2.0 * float(z3) - 7.0;
      }
      if (p.writeZ3 != 0u) {
        uint nib = j & 7u;
        curW |= (z3 << (nib * 4u));
        if (nib == 0u) {
          z3Packed[outBase + (j >> 3u)] = curW;
          curW = 0u;
        }
      }
      // Step coreSymIdx backward (m -> m - 1, 0 divisions!).
      if (coreQ > 0u) {
        --coreQ;
        coreSymIdx -= 12;
      } else {
        coreQ = 68u;
        if (coreDataSeg > 0u) {
          --coreDataSeg;
          coreS0 = (coreS0 < 8u) ? (coreS0 + 4u) : (coreS0 - 8u);
          coreSymIdx = coreFieldBase + int(coreDataSeg + 1u) * 832 + 4 + int(coreS0 + 816u);
        } else {
          coreDataSeg = 311u;
          coreFieldBase -= 260416;
          coreS0 = (e < 8u) ? (e + 4u) : (e - 8u);
          coreSymIdx = coreFieldBase + 259588 + int(coreS0 + 816u);
        }
      }
    }
    curSt = prevSt;
  }
}
)glsl";

inline const std::string kSyncInsertMerShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer YEq { float yEq[]; };
layout(binding = 1) buffer AClean { float aClean[]; };
layout(binding = 2) buffer Z3Packed { uint z3Packed[]; };
layout(binding = 3) readonly buffer KnownSync { float knownSync[]; };
layout(binding = 4) buffer MerPartials { vec4 merPartials[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;
  int fs0;
  int mMin;
  uint tilesPerBranch;
  uint fs0Odd;
  uint writeZ3;
} p;

const float SEG_SYNC[4] = float[4](5.0, -5.0, -5.0, 5.0);
shared float shMse[128];
shared uint shMis[128];
shared uint shCnt[128];

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 128u + lid;

  if (p.mode == 3u) {
    // Batched RS symbol patch scatter: z3Packed[2*gid] = symIdx, z3Packed[2*gid+1] = floatBits(level).
    if (gid < p.count) {
      uint sIdx = z3Packed[2u * gid + 0u];
      if (sIdx < p.numSyms) {
        aClean[sIdx] = uintBitsToFloat(z3Packed[2u * gid + 1u]);
      }
    }
    return;
  }

  if (p.mode == 2u) {
    // 1-WG final reduction of p.count MER partials into merPartials[0].
    vec2 mseAcc = vec2(0.0);
    vec2 misAcc = vec2(0.0);
    for (uint i = lid; i < p.count; i += 128u) {
      vec4 v = merPartials[i];
      mseAcc = ff_add_sloppy(mseAcc, vec2(v.x, 0.0));
      misAcc = ff_add_sloppy(misAcc, vec2(v.y, 0.0));
    }
    shMse[lid] = mseAcc.x;
    shMis[lid] = floatBitsToUint(mseAcc.y);
    shCnt[lid] = floatBitsToUint(misAcc.x);
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        vec2 m0 = vec2(shMse[lid], uintBitsToFloat(shMis[lid]));
        vec2 m1 = vec2(shMse[lid + s], uintBitsToFloat(shMis[lid + s]));
        vec2 ms = ff_add_sloppy(m0, m1);
        shMse[lid] = ms.x;
        shMis[lid] = floatBitsToUint(ms.y);
        shCnt[lid] = floatBitsToUint(uintBitsToFloat(shCnt[lid]) + uintBitsToFloat(shCnt[lid + s]));
      }
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      merPartials[0] = vec4(shMse[0], uintBitsToFloat(shMis[0]), uintBitsToFloat(shCnt[0]), 0.0);
    }
    return;
  }

  float err2 = 0.0;
  uint mis = 0u;
  uint cnt = 0u;
  if (gid < p.numSyms) {
    int rel = int(gid) - p.fs0;
    int fieldNum = (rel >= 0) ? (rel / 260416) : -(((-rel - 1) / 260416) + 1);
    uint inField = uint(rel - fieldNum * 260416);
    uint segInField = inField / 832u;
    uint symInSeg = inField - segInField * 832u;

    float cleanSym = aClean[gid];
    float y = yEq[gid];
    if (segInField == 0u) {
      bool odd = (((fieldNum & 1) != 0) ? (p.fs0Odd == 0u) : (p.fs0Odd != 0u));
      if (symInSeg < 704u) {
        cleanSym = knownSync[(odd ? 704u : 0u) + symInSeg];
      } else {
        cleanSym = hard_slice_8vsb(y);
      }
      aClean[gid] = cleanSym;
    } else if (symInSeg < 4u) {
      cleanSym = SEG_SYNC[symInSeg];
      aClean[gid] = cleanSym;
    }
    float d = y - cleanSym;
    err2 = d * d;
    mis = (hard_slice_8vsb(y) != cleanSym) ? 1u : 0u;
    cnt = 1u;
  }
  shMse[lid] = err2;
  shMis[lid] = mis;
  shCnt[lid] = cnt;
  memoryBarrierShared();
  barrier();
  for (uint s = 64u; s > 0u; s >>= 1u) {
    if (lid < s) {
      shMse[lid] += shMse[lid + s];
      shMis[lid] += shMis[lid + s];
      shCnt[lid] += shCnt[lid + s];
    }
    memoryBarrierShared();
    barrier();
  }
  if (lid == 0u) {
    merPartials[wg] = vec4(shMse[0], float(shMis[0]), float(shCnt[0]), 0.0);
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 9. Stage 7 Fine Delay Polish + 5ms Block LO Phase Alignment + Dual FP64 Output
//    Bindings:
//      0: rawF32        (vec2[], original FP32 input)
//      1: xUnitNoPilot  (vec2[], clean pilot-free unit remodulated baseband)
//      2: blockBuf      (vec4[], mode 0/1 outputs & mode 2 block knots)
//      3: clutterOut    (uvec4[], FP64 clutter output WITH clean pilot)
//      4: ambigOut      (uvec4[], FP64 ambiguity output WITHOUT pilot)
// ----------------------------------------------------------------------------
inline const std::string kRemodAlignFinalizeShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer RawF32 { vec2 rawF32[]; };
layout(binding = 1) readonly buffer XNoPilot { vec2 xNoPilot[]; };
layout(binding = 2) buffer BlockBuf { vec4 blockBuf[]; };
layout(binding = 3) writeonly buffer ClutterOut { uvec4 clutterOut[]; };
layout(binding = 4) writeonly buffer AmbigOut { uvec4 ambigOut[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;      // 0=delayPolish3Lag, 1=block5msReduce, 2=dualFp64Finalize
  uint nSamples;
  uint paramA;    // evalStart / usableStart / numBlocks
  uint paramB;    // evalLen / usableLen / suppressPilot
  uint paramC;    // numBlocks
  float scalarA;  // invInputRms / directMag
  float scalarB;  // pilotStartCycles (for mode 2)
  uint pFreqLo;   // pilotFreqCycles f64 lo (for mode 2)
  uint pFreqHi;   // pilotFreqCycles f64 hi (for mode 2)
  float startSlope;
  float endSlope;
} p;

shared vec2 shLagM[128];
shared vec2 shLag0[128];
shared vec2 shLagP[128];
shared vec4 shBlk[128];

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 128u + lid;

  if (p.mode == 0u) {
    // Evaluate lags -1, 0, +1 over [evalStart .. evalStart + evalLen) in 1 WG!
    vec2 cm = vec2(0.0), c0 = vec2(0.0), cp = vec2(0.0);
    for (uint k = lid; k < p.paramB; k += 128u) {
      uint idx = p.paramA + k;
      vec2 r = rawF32[idx] * p.scalarA;
      cm += cmul_conj(r, xNoPilot[idx + 1u]);
      c0 += cmul_conj(r, xNoPilot[idx]);
      cp += cmul_conj(r, xNoPilot[idx - 1u]);
    }
    shLagM[lid] = cm;
    shLag0[lid] = c0;
    shLagP[lid] = cp;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shLagM[lid] += shLagM[lid + s];
        shLag0[lid] += shLag0[lid + s];
        shLagP[lid] += shLagP[lid + s];
      }
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      blockBuf[0] = vec4(shLagM[0], shLag0[0]);
      blockBuf[1] = vec4(shLagP[0], 0.0, 0.0);
    }
    return;
  }

  if (p.mode == 1u) {
    // 1 WG per 5ms block b in [0 .. numBlocks-1]
    uint b = wg;
    uint numBlocks = p.paramC;
    if (b >= numBlocks) return;
    uint qBlk = p.paramB / numBlocks;
    uint rBlk = p.paramB - qBlk * numBlocks;
    uint bStart = p.paramA + qBlk * b + (rBlk * b) / numBlocks;
    uint bEnd   = p.paramA + qBlk * (b + 1u) + (rBlk * (b + 1u)) / numBlocks;
    vec4 acc = vec4(0.0);
    for (uint k = bStart + lid; k < bEnd; k += 128u) {
      vec2 r = rawF32[k] * p.scalarA;
      vec2 x = xNoPilot[k];
      acc.xy += cmul_conj(r, x);
      acc.z += dot(x, x);
      acc.w += dot(r, r);
    }
    shBlk[lid] = acc;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shBlk[lid] += shBlk[lid + s];
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) blockBuf[b] = shBlk[0];
    return;
  }

  if (p.mode == 2u) {
    // Final dual FP64 output synthesis!
    // blockBuf[b] = vec4(blockCenter, blockPhase, 0, 0) for b in [0 .. numBlocks-1].
    if (gid >= p.nSamples) return;
    uint numBlocks = p.paramA;
    float kf = float(gid);
    float phi = blockBuf[0].y;
    if (numBlocks >= 2u) {
      float c0 = blockBuf[0].x, ph0 = blockBuf[0].y;
      float cL = blockBuf[numBlocks - 1u].x, phL = blockBuf[numBlocks - 1u].y;
      if (kf <= c0) {
        phi = ph0 + (kf - c0) * p.startSlope;
      } else if (kf >= cL) {
        phi = phL + (kf - cL) * p.endSlope;
      } else {
        uint lo = 0u, hi = numBlocks - 1u;
        while (lo + 1u < hi) {
          uint mid = (lo + hi) >> 1u;
          if (blockBuf[mid].x <= kf) lo = mid; else hi = mid;
        }
        float a0 = blockBuf[lo].x, p0v = blockBuf[lo].y;
        float a1 = blockBuf[hi].x, p1v = blockBuf[hi].y;
        float w = (a1 > a0) ? clamp((kf - a0) / (a1 - a0), 0.0, 1.0) : 0.0;
        phi = mix(p0v, p1v, w);
      }
    }
    vec2 gainK = p.scalarA * vec2(cos(phi), sin(phi));
    vec2 xNP = xNoPilot[gid];
    // Exact integer-split phase (gid = q*4096 + r) -> immune to float-float contraction!
    // blockBuf[numBlocks] = vec4(cyc4096Hi, cyc4096Lo, cyc1Hi, cyc1Lo)
    vec4 pf = blockBuf[numBlocks];
    uint qBlk = gid >> 12u;
    uint rBlk = gid & 4095u;
    vec2 pCyc = ff_add(ff_mul_f32(pf.xy, float(qBlk)), ff_mul_f32(pf.zw, float(rBlk)));
    pCyc = ff_add_f32(pCyc, p.scalarB);
    vec2 pilotOsc = K_PILOT_BASEBAND_AMP * ff_polar_cycles(pCyc);
    vec2 clutt = cmul(xNP + pilotOsc, gainK);
    vec2 ambig = (p.paramB != 0u) ? cmul(xNP, gainK) : clutt;
    clutterOut[gid] = uvec4(f64_bits_from_f32(clutt.x), f64_bits_from_f32(clutt.y));
    ambigOut[gid]   = uvec4(f64_bits_from_f32(ambig.x), f64_bits_from_f32(ambig.y));
  }
}
)glsl";

} // namespace blah2::gpu_atsc_remod
