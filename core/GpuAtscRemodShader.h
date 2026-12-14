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
  uint paramA;    // mode0 outOffset / winLen / numKnots / sliceLen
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
    // udata[0..7]: preconverted float-float pairs startFF(hi,lo), stepFF(hi,lo),
    //              rot0FF(hi,lo), rotStepFF(hi,lo).
    // p.paramA = outOffset (0 for full synthesis; previewStart / suffixStart for partial ranges).
    uint outIdx = p.paramA + gid;
    if (outIdx >= p.outLen) return;
    vec2 startFF = vec2(uintBitsToFloat(udata[0]), uintBitsToFloat(udata[1]));
    vec2 stepFF  = vec2(uintBitsToFloat(udata[2]), uintBitsToFloat(udata[3]));
    vec2 posFF = ff_add(startFF, ff_mul_u32(stepFF, outIdx));
    vec2 v = sample_kaiser20(posFF);
    if ((p.flags & 2u) != 0u) {
      vec2 rot0FF = vec2(uintBitsToFloat(udata[4]), uintBitsToFloat(udata[5]));
      vec2 rotStepFF = vec2(uintBitsToFloat(udata[6]), uintBitsToFloat(udata[7]));
      vec2 cyc = ff_add(rot0FF, ff_mul_u32(rotStepFF, outIdx));
      v = cmul(v, ff_polar_cycles(cyc));
    }
    if ((p.flags & 1u) != 0u) {
      v = mul_pos_j(v, outIdx);
    }
    dst[outIdx] = v;
    return;
  }

  if (p.mode == 1u) {
    // Narrow Field Sync window extraction:
    // udata[0..3] = preconverted startFF(hi,lo), stepFF(hi,lo), udata[8 + w] = winStart[w]
    uint winLen = p.paramA;
    uint w = gid / winLen;
    uint j = gid - w * winLen;
    if (w >= p.paramB) return;
    uint symN = udata[8u + w] + j;
    vec2 startFF = vec2(uintBitsToFloat(udata[0]), uintBitsToFloat(udata[1]));
    vec2 stepFF  = vec2(uintBitsToFloat(udata[2]), uintBitsToFloat(udata[3]));
    vec2 posFF = ff_add(startFF, ff_mul_u32(stepFF, symN));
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
  uint searchSpan;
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
    uint bestI = 0xffffffffu;
    vec2 bestV = vec2(0.0);
    for (uint j = validStart + lid; j < validEnd; j += 128u) {
      uint symPos = globalBlockBase + j;
      if (symPos >= 4u && (symPos - 4u) < p.searchSpan) {
        vec2 c = fftA[b * 16384u + j];
        float m2 = dot(c, c);
        if (m2 > bestM || (m2 == bestM && symPos < bestI)) {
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
      if (lid < s &&
          (shBestMag[lid + s] > shBestMag[lid] ||
           (shBestMag[lid + s] == shBestMag[lid] && shBestIdx[lid + s] < shBestIdx[lid]))) {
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
// 6b. Real-Pair IB-DFE Frequency Equalizer + Persistent Z(f) / Shared Forward
//     Cache Shader (6 bindings <= 8 limit on all GPUs!)
//     mode 0: Pass 0 MMSE + save Z(f) into zSpec + Hermitian-pair pack -> fftB
//     mode 1: Pass >= 1 IB-DFE reading cached zSpec + real-pair unpack X from fftA
//             + Hermitian-pair pack -> fftB
//     mode 2: Shared post-RS model-fit: save paired FFT(a0+i*a1) from fftB -> zSpec,
//             unpack X0/X1 + exact finite-mask pilot spectrum, multiply hVsb*H -> fftA
//     mode 3: Stage 7 unblanked RRC real-pair unpack from cached zSpec + exact +4096
//             (-j)^n shift + multiply 2*hRrc16k -> fftA
// ----------------------------------------------------------------------------
inline const std::string kIbdfeEqShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) buffer FftA { vec2 fftA[]; };
layout(binding = 1) buffer FftB { vec2 fftB[]; };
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
  uint paramB; // mode 0: saveZSpec; mode 2: savePairedSpec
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

// Exact quadrant-reduced sin(pi * u / 16384) so sin(pi) is never evaluated near 0.
float sinPiOver16384(uint u) {
  uint m = u & 32767u;
  bool neg = (m >= 16384u);
  uint r = neg ? (m - 16384u) : m;
  if (r > 8192u) r = 16384u - r;
  float v = sin(float(r) * 0.00019174759848570515);
  return neg ? -v : v;
}

// Exact 16384-pt DFT of K_PILOT_AMP * 1_{[L, R)} for block gb (inStart = gb*15360 - 512).
// Full interior blocks collapse to DC-only; partial edge blocks use exact integer-reduced
// Dirichlet kernel matching FFT(aClean + 1.25 * mask) to FP32 machine precision.
vec2 pilotMaskSpectrum(uint gb, uint k, uint numSyms) {
  int inStart = int(gb * 15360u) - 512;
  int L = max(0, -inStart);
  int R = clamp(int(numSyms) - inStart, 0, 16384);
  int M = max(0, R - L);
  if (M <= 0) return vec2(0.0);
  if (M == 16384) return (k == 0u) ? vec2(K_PILOT_AMP * 16384.0, 0.0) : vec2(0.0);
  if (k == 0u) return vec2(K_PILOT_AMP * float(M), 0.0);
  uint uM = (k * uint(M)) & 32767u;
  uint uP = (k * uint(L + R - 1)) & 32767u;
  float amp = K_PILOT_AMP * (sinPiOver16384(uM) / sinPiOver16384(k));
  return vec2(amp * sinPiOver16384(uP + 8192u), -amp * sinPiOver16384(uP));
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

  if (p.mode == 2u) {
    // Shared post-RS model-fit: save paired FFT(a0 + i*a1) from fftB -> zSpec,
    // unpack X0/X1 via conjugate symmetry, add exact finite-mask pilot spectrum,
    // and multiply by hVsb * H -> fftA.
    uint gPair = (p.firstBlock >> 1u) + pr;
    vec2 fp = fftB[pr * 16384u + k];
    vec2 fm = fftB[pr * 16384u + kNeg];
    if (p.paramB != 0u) {
      zSpec[gPair * 16384u + k] = fp;
    }
    float hVsb = tables[k].x;
    vec2 x0 = 0.5 * vec2(fp.x + fm.x, fp.y - fm.y) + pilotMaskSpectrum(gb0, k, p.numSyms);
    fftA[b0 * 16384u + k] = cmul(x0 * hVsb, interpH(gb0, k));
    if (has1) {
      vec2 x1 = 0.5 * vec2(fp.y + fm.y, fm.x - fp.x) + pilotMaskSpectrum(gb1, k, p.numSyms);
      fftA[b1 * 16384u + k] = cmul(x1 * hVsb, interpH(gb1, k));
    }
    return;
  }

  if (p.mode == 3u) {
    // Stage 7 unblanked RRC real-pair unpack from cached zSpec + exact +4096 (-j)^n shift
    // + multiply 2*hRrc16k -> fftA (bitwise identical to kIbdfeShader mode 11).
    uint gPair = (p.firstBlock >> 1u) + pr;
    uint kShift = (k + 4096u) & 16383u;
    uint kShiftNeg = (16384u - kShift) & 16383u;
    vec2 fp = zSpec[gPair * 16384u + kShift];
    vec2 fm = zSpec[gPair * 16384u + kShiftNeg];
    float g = tables[k].z;
    fftA[b0 * 16384u + k] = (0.5 * vec2(fp.x + fm.x, fp.y - fm.y)) * g;
    if (has1) {
      fftA[b1 * 16384u + k] = (0.5 * vec2(fp.y + fm.y, fm.x - fp.x)) * g;
    }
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
//    mode 0: extract 15360 valid samples from fftA into uTxBuf (DA-CIR xVsb & Stage 7 uTx)
//    mode 1: direct shared-load Hermitian correlation fallback (lagZx >= 0 shares x[n - lagZx])
//    mode 2: pack masked 16K tiles (z_tile, x_anchor, haloed x_ref) into fftA
//    mode 3: frequency-domain cross-spectrum accumulation (Szx -> fftA[0], Sxx -> fftA[1])
//    mode 4: extract signed-lag rzx[-lPre..+lPost] & rxx[0..L-1] from IFFT(fftA[0..1])
// ----------------------------------------------------------------------------
inline const std::string kDaCirAndUtxShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) readonly buffer ZBuf { vec2 zBuf[]; };
layout(binding = 1) buffer FftA { vec2 fftA[]; };
layout(binding = 2) buffer UTxBuf { vec2 uTx[]; };
layout(binding = 3) writeonly buffer CorrOut { vec4 corrOut[]; }; // xy=rzx[c], zw=rxx[c]
layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;    // mode0: alignedLen/numSyms; mode2: maxCoreLen
  uint firstBlock; // mode0: firstBlock; mode1/4: fIdx; mode2/3: numTiles
  uint winStart;
  uint winLen;
  uint lPre;
  uint L;
} p;

shared vec4 shZx[128];
shared vec4 shXx[128];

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
    // Direct fallback (1 WG per tap c in [0 .. L-1]):
    // lagZx = int(c) - int(lPre), lagXx = floorMod(lagZx, L) so the L - lPre taps
    // with lagZx >= 0 share the exact x[n - lagZx] load (3 loads/sample instead of 4).
    uint c = wg;
    if (c >= p.L) return;
    int lagZx = int(c) - int(p.lPre);
    uint nStart = max(p.lPre + 256u, p.L);
    uint nEnd = (p.winLen > nStart + p.L) ? (p.winLen - p.L) : 0u;
    vec4 accZx = cff_zero();
    vec4 accXx = cff_zero();
    if (lagZx >= 0) {
      uint uLag = uint(lagZx);
      for (uint n = nStart + lid; n < nEnd; n += 128u) {
        vec2 zn = zBuf[p.winStart + n];
        vec2 xn = uTx[n];
        vec2 xLag = uTx[n - uLag];
        vec2 xLagConj = vec2(xLag.x, -xLag.y);
        accZx = cff_madd_f32_f32(accZx, zn, xLagConj);
        accXx = cff_madd_f32_f32(accXx, xn, xLagConj);
      }
    } else {
      uint uLagXx = uint(int(p.L) + lagZx);
      for (uint n = nStart + lid; n < nEnd; n += 128u) {
        vec2 zn = zBuf[p.winStart + n];
        vec2 xn = uTx[n];
        vec2 xZx = uTx[uint(int(n) - lagZx)];
        vec2 xXx = uTx[n - uLagXx];
        accZx = cff_madd_f32_f32(accZx, zn, vec2(xZx.x, -xZx.y));
        accXx = cff_madd_f32_f32(accXx, xn, vec2(xXx.x, -xXx.y));
      }
    }
    shZx[lid] = accZx;
    shXx[lid] = accXx;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shZx[lid] = cff_add(shZx[lid], shZx[lid + s]);
        shXx[lid] = cff_add(shXx[lid], shXx[lid + s]);
      }
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      corrOut[p.firstBlock * p.L + c] = vec4(
          shZx[0].x + shZx[0].y, shZx[0].z + shZx[0].w,
          shXx[0].x + shXx[0].y, shXx[0].z + shXx[0].w);
    }
    return;
  }

  if (p.mode == 2u) {
    // Pack 3 * numTiles 16384-pt masked tiles into fftA:
    //   slot 3*t + 0: masked z_tile[0..coreLen-1]
    //   slot 3*t + 1: masked x_anchor[0..coreLen-1]
    //   slot 3*t + 2: haloed x_ref with rightHalo=lPre at [coreLen..coreLen+lPre-1]
    //                 and leftHalo=L-1 wrapped to [16384-(L-1)..16383].
    if (gid >= p.count) return;
    uint slot = gid >> 14u;
    uint i = gid & 16383u;
    uint t = slot / 3u;
    uint kind = slot - t * 3u;
    uint nStart = max(p.lPre + 256u, p.L);
    uint nEnd = (p.winLen > nStart + p.L) ? (p.winLen - p.L) : 0u;
    uint tileStart = nStart + t * p.numSyms;
    uint tileEnd = min(tileStart + p.numSyms, nEnd);
    uint coreLen = (tileEnd > tileStart) ? (tileEnd - tileStart) : 0u;
    vec2 val = vec2(0.0);
    if (kind == 0u) {
      if (i < coreLen) val = zBuf[p.winStart + tileStart + i];
    } else if (kind == 1u) {
      if (i < coreLen) val = uTx[tileStart + i];
    } else {
      uint leftHalo = p.L - 1u;
      if (i < coreLen + p.lPre) {
        val = uTx[tileStart + i];
      } else if (i >= 16384u - leftHalo) {
        val = uTx[tileStart - (16384u - i)];
      }
    }
    fftA[gid] = val;
    return;
  }

  if (p.mode == 3u) {
    // Accumulate tile cross-spectra Szx[k] and Sxx[k] in complex float-float across numTiles.
    // Thread gid owns bin k = gid exclusively, writing final spectra to slots 0 and 1 of fftA.
    if (gid >= 16384u) return;
    vec4 accZx = cff_zero();
    vec4 accXx = cff_zero();
    for (uint t = 0u; t < p.firstBlock; ++t) {
      uint base = (3u * t) * 16384u + gid;
      vec2 zk = fftA[base];
      vec2 xk = fftA[base + 16384u];
      vec2 rk = fftA[base + 32768u];
      accZx = cff_madd_conj_f32_f32(accZx, zk, rk);
      accXx = cff_madd_conj_f32_f32(accXx, xk, rk);
    }
    fftA[gid] = vec2(accZx.x + accZx.y, accZx.z + accZx.w);
    fftA[16384u + gid] = vec2(accXx.x + accXx.y, accXx.z + accXx.w);
    return;
  }

  if (p.mode == 4u) {
    // Extract rzx[c] at signed lag (c - lPre) mod 16384 and rxx[c] at lag c into corrOut.
    if (gid >= p.L) return;
    int lagZx = int(gid) - int(p.lPre);
    uint idxZx = (lagZx >= 0) ? uint(lagZx) : uint(16384 + lagZx);
    corrOut[p.firstBlock * p.L + gid] = vec4(fftA[idxZx], fftA[16384u + gid]);
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 8. GPU Tile-Parallel 12-Way 4-State Soft-Decision Viterbi + Sync Insert + MER
//    Closed-form A/53 (seg % 3) * 4 indexing: ZERO demux pass, ZERO atomics!
//    mode 0 (kTiledViterbiShader): local_size_x = 64, TILE=64, GUARD=16, LEN=96,
//      2-bit/state (8-bit/step) packed 4 steps per uint into shared uint shTb[24][64]
//      (6.0 KB on-chip SRAM -> high SM occupancy, ZERO thread stack spill, 25% less guard!).
//      Optional VW_OPT_VITERBI_LDS variant (kTiledViterbiLdsShader) stores only steps 16..95
//      in shTb[20][64] (5120 B LDS, 10 -> 12 waves on RADV GFX1151) and stops traceback at
//      step 16 inclusive while preserving all 96 forward steps and trailing guard bit-for-bit.
//      Optional VW_OPT_VITERBI_CERT two-pass certified whole-tile shortcut:
//      Pass 1 (kTiledViterbiCertShader) screens ALL 96 deinterleaved steps (including both
//        16-step guards 0..15 and 80..95) for in-bounds, finite, strict guard margin
//        |y - level| <= 1 - 2^-10 (0.9990234375), and exact trellis legality
//        a[t] == (b[t-1] ^ b[t+1]) on all interior steps t = 1..94.
//        Certified tiles emit their 64 core aClean symbols and 8 packed z3 words directly
//        (zero shTb LDS, zero ACS/traceback); uncertified tiles compact their gid into
//        certData[16..] and record exact 32-wide and 64-wide fallback group counts.
//      Pass 2 (kTiledViterbiFallbackShader / kTiledViterbiFallbackLdsShader) runs the exact
//        original 4-state ACS + traceback via vkCmdDispatchIndirect ONLY on compacted
//        uncertified tiles, overwriting their 64 core symbols and 8 z3 words bit-for-bit.
//    mode 1 (kSyncInsertMerShader): local_size_x = 128, inserts exact Segment/Field Sync
//      symbols into aClean and reduces MSE & hard-slice mismatch.
// ----------------------------------------------------------------------------
inline std::string makeTiledViterbiShader(bool ldsOpt, bool indirectFallback = false) {
  std::string s = kCommonHeader + R"glsl(
layout(local_size_x = 64) in;
layout(binding = 0) readonly buffer YEq { float yEq[]; };
layout(binding = 1) buffer AClean { float aClean[]; };
layout(binding = 2) writeonly buffer Z3Packed { uint z3Packed[]; };
)glsl";
  if (indirectFallback) {
    s += R"glsl(layout(binding = 3) readonly buffer CertData { uint certData[]; };
)glsl";
  } else {
    s += R"glsl(layout(binding = 3) readonly buffer KnownSync { float knownSync[]; };
layout(binding = 4) writeonly buffer MerPartials { vec4 merPartials[]; };
)glsl";
  }
  s += R"glsl(layout(push_constant) uniform Push {
  uint count;
  uint mode;
  uint numSyms;
  int fs0;
  int mMin;
  uint tilesPerBranch;
  uint fs0Odd;
  uint writeZ3;
} p;

)glsl";
  s += ldsOpt ? "shared uint shTb[20][64];\n" : "shared uint shTb[24][64];\n";
  if (indirectFallback) {
    s += R"glsl(
void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint listIdx = wg * 64u + lid;
  uint failCount = certData[0];
  if (listIdx >= failCount) return;
  uint gid = certData[16u + listIdx];
  if (gid >= p.count) return;
)glsl";
  } else {
    s += R"glsl(
void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 64u + lid;
  if (gid >= p.count) return;
)glsl";
  }
  s += R"glsl(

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

)glsl";
  if (ldsOpt) {
    s += R"glsl(    if (step >= GUARD) {
      uint byteVal = p0 | (p1 << 2u) | (p2 << 4u) | (p3 << 6u);
      uint tbIdx = uint(step - GUARD);
      uint sub = tbIdx & 3u;
      if (sub == 0u) tbWord = byteVal; else tbWord |= (byteVal << (sub * 8u));
      if (sub == 3u) shTb[tbIdx >> 2u][lid] = tbWord;
    }
)glsl";
  } else {
    s += R"glsl(    uint byteVal = p0 | (p1 << 2u) | (p2 << 4u) | (p3 << 6u);
    uint sub = uint(step) & 3u;
    if (sub == 0u) tbWord = byteVal; else tbWord |= (byteVal << (sub * 8u));
    if (sub == 3u) shTb[uint(step) >> 2u][lid] = tbWord;
)glsl";
  }
  s += R"glsl(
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
)glsl";
  if (ldsOpt) {
    s += R"glsl(  for (int step = LEN - 1; step >= GUARD; --step) {
    uint tbIdx = uint(step - GUARD);
    uint sub = tbIdx & 3u;
    if (sub == 3u) tbWord = shTb[tbIdx >> 2u][lid];
)glsl";
  } else {
    s += R"glsl(  for (int step = LEN - 1; step >= 0; --step) {
    uint sub = uint(step) & 3u;
    if (sub == 3u) tbWord = shTb[uint(step) >> 2u][lid];
)glsl";
  }
  s += R"glsl(    uint byteVal = (tbWord >> (sub * 8u)) & 255u;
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
  return s;
}

inline const std::string kTiledViterbiShader = makeTiledViterbiShader(false, false);
inline const std::string kTiledViterbiLdsShader = makeTiledViterbiShader(true, false);
inline const std::string kTiledViterbiFallbackShader = makeTiledViterbiShader(false, true);
inline const std::string kTiledViterbiFallbackLdsShader = makeTiledViterbiShader(true, true);

// Pass 1 of VW_OPT_VITERBI_CERT: exact whole-tile 96-step certification + direct emit + compact fallback list.
// certData[] header layout (first 16 uints):
//   [0] = failCount     (total uncertified tile-branches)
//   [1] = reserved
//   [2] = indirectX     ((failCount + 63u) >> 6u)
//   [3] = indirectY     (1u)
//   [4] = indirectZ     (1u)
//   [5] = failGroups64  (64-wide gid groups with >= 1 uncertified tile)
//   [6] = failGroups32  (32-wide gid groups with >= 1 uncertified tile)
//   [16..] = compacted uncertified gid list
inline const std::string kTiledViterbiCertShader = kCommonHeader + R"glsl(
layout(local_size_x = 64) in;
layout(binding = 0) readonly buffer YEq { float yEq[]; };
layout(binding = 1) buffer AClean { float aClean[]; };
layout(binding = 2) writeonly buffer Z3Packed { uint z3Packed[]; };
layout(binding = 3) buffer CertData { uint certData[]; };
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

shared uint shFailCount;
shared uint shFailHalfMask;
shared uint shFailBase;

void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint gid = wg * 64u + lid;

  if (lid == 0u) {
    shFailCount = 0u;
    shFailHalfMask = 0u;
    shFailBase = 0u;
  }
  memoryBarrierShared();
  barrier();

  uint tile = gid / 12u;
  uint e = gid - tile * 12u;
  bool activeThread = (gid < p.count) && (tile < p.tilesPerBranch);
  bool cert = activeThread;

  if (activeThread) {
    const int TILE = 64;
    const int GUARD = 16;
    const int LEN = 96; // GUARD + TILE + GUARD
    const float CERT_GUARD = 0.9990234375; // 1.0 - 2^-10 (exact IEEE-754 binary32)

    int mCoreStart = p.mMin + int(tile) * TILE;
    int mStart = mCoreStart - GUARD;

    // Exact A/53 symbol index ONCE at mStart, then step incrementally (identical to ACS kernel).
    int fieldNum = (mStart >= 0) ? (mStart / 21528) : -(((-mStart - 1) / 21528) + 1);
    int inFieldM = mStart - fieldNum * 21528;
    uint dataSeg = uint(inFieldM / 69);
    uint q = uint(inFieldM - int(dataSeg) * 69);
    uint s0 = (e + 12u - (dataSeg % 3u) * 4u) % 12u;
    int fieldBase = p.fs0 + fieldNum * 260416;
    int symIdx = fieldBase + int(dataSeg + 1u) * 832 + 4 + int(s0 + 12u * q);

    uint outBase = (e * p.tilesPerBranch + tile) * 8u;
    uint curW = 0u;
    uint bPrev2 = 0u, bPrev1 = 0u, aPrev1 = 0u;

    for (int step = 0; step < LEN; ++step) {
      // 1. Reject immediately if ANY of the 96 steps touches edge padding / out-of-bounds.
      if (symIdx < 0 || symIdx >= int(p.numSyms)) {
        cert = false;
        break;
      }

      // 2. Load observation and reject non-finite (bit-checked, fast-math-safe) or out of range.
      float y = yEq[uint(symIdx)];
      if (((floatBitsToUint(y) & 0x7f800000u) == 0x7f800000u) || !(y > -8.0 && y < 8.0)) {
        cert = false;
        break;
      }
      uint h = min(uint(floor((y + 8.0) * 0.5)), 7u);
      float level = 2.0 * float(h) - 7.0;
      if (!(abs(y - level) <= CERT_GUARD)) {
        cert = false;
        break;
      }

      // 3. Exact trellis legality a[t] == (b[t - 1] ^ b[t + 1]) on ALL interior steps t = 1..94.
      uint bCur = h & 1u;
      uint aCur = (h >> 1u) & 1u;
      if (step >= 2 && aPrev1 != (bPrev2 ^ bCur)) {
        cert = false;
        break;
      }
      bPrev2 = bPrev1;
      bPrev1 = bCur;
      aPrev1 = aCur;

      // 4. Emit core 64 symbols [16..79] directly (overwritten by Pass 2 ACS if any later step fails).
      if (step >= GUARD && step < GUARD + TILE) {
        uint j = uint(step - GUARD);
        aClean[uint(symIdx)] = level;
        if (p.writeZ3 != 0u) {
          uint nib = j & 7u;
          if (nib == 0u) curW = h; else curW |= (h << (nib * 4u));
          if (nib == 7u) {
            z3Packed[outBase + (j >> 3u)] = curW;
          }
        }
      }

      // Step m -> m + 1 incrementally (0 divisions, identical to ACS kernel).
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
  }

  uint localSlot = 0u;
  if (activeThread && !cert) {
    localSlot = atomicAdd(shFailCount, 1u);
    atomicOr(shFailHalfMask, (lid < 32u) ? 1u : 2u);
  }
  memoryBarrierShared();
  barrier();

  if (shFailCount > 0u) {
    if (lid == 0u) {
      uint base = atomicAdd(certData[0], shFailCount);
      shFailBase = base;
      uint neededWgs = (base + shFailCount + 63u) >> 6u;
      atomicMax(certData[2], neededWgs);
      atomicAdd(certData[5], 1u);
      uint f32 = (shFailHalfMask & 1u) + ((shFailHalfMask >> 1u) & 1u);
      atomicAdd(certData[6], f32);
    }
    memoryBarrierShared();
    barrier();
    if (activeThread && !cert) {
      certData[16u + shFailBase + localSlot] = gid;
    }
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
shared vec2 shHardMse[128];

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

  if (p.mode == 4u) {
    // ATSC 1.0 Mismatched CAF Reference sync blanking + symmetric adjacent-segment energy balance:
    // Zero-weight Data Segment Syncs (symInSeg < 4) & Data Field Syncs (segInField == 0) in aClean,
    // and boost the 4 data segments immediately before/after Field Sync by +12.5% (1.125) so zeroing
    // the 832-symbol Field Sync removes non-zero-delay Field Sync ghosts without inducing a periodic
    // zero-delay power-notch ghost at +-41.33 Hz / +-82.66 Hz.
    if (gid < p.numSyms) {
      int rel = int(gid) - p.fs0;
      int fieldNum = (rel >= 0) ? (rel / 260416) : -(((-rel - 1) / 260416) + 1);
      uint inField = uint(rel - fieldNum * 260416);
      uint segInField = inField / 832u;
      uint symInSeg = inField - segInField * 832u;
      if (segInField == 0u || symInSeg < 4u) {
        aClean[gid] = 0.0;
      } else if (segInField <= 4u || segInField >= 309u) {
        aClean[gid] *= 1.125;
      }
    }
    return;
  }

  if (p.mode == 2u) {
    // 1-WG final reduction of p.count MER partials into merPartials[0].
    vec2 mseAcc = vec2(0.0);
    vec2 misAcc = vec2(0.0);
    vec2 hardAcc = vec2(0.0);
    for (uint i = lid; i < p.count; i += 128u) {
      vec4 v = merPartials[i];
      mseAcc = ff_add_sloppy(mseAcc, vec2(v.x, 0.0));
      misAcc = ff_add_sloppy(misAcc, vec2(v.y, 0.0));
      hardAcc = ff_add_sloppy(hardAcc, vec2(v.w, 0.0));
    }
    shMse[lid] = mseAcc.x;
    shMis[lid] = floatBitsToUint(mseAcc.y);
    shCnt[lid] = floatBitsToUint(misAcc.x);
    shHardMse[lid] = hardAcc;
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
        shHardMse[lid] = ff_add_sloppy(shHardMse[lid], shHardMse[lid + s]);
      }
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      merPartials[0] = vec4(shMse[0], uintBitsToFloat(shMis[0]), uintBitsToFloat(shCnt[0]),
                            shHardMse[0].x + shHardMse[0].y);
    }
    return;
  }

  float err2 = 0.0;
  float hardErr2 = 0.0;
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
    float hy = hard_slice_8vsb(y);
    if (segInField == 0u) {
      bool odd = (((fieldNum & 1) != 0) ? (p.fs0Odd == 0u) : (p.fs0Odd != 0u));
      if (symInSeg < 704u) {
        cleanSym = knownSync[(odd ? 704u : 0u) + symInSeg];
      } else {
        cleanSym = hy;
      }
      aClean[gid] = cleanSym;
    } else if (symInSeg < 4u) {
      cleanSym = SEG_SYNC[symInSeg];
      aClean[gid] = cleanSym;
    }
    float d = y - cleanSym;
    err2 = d * d;
    float hd = y - hy;
    hardErr2 = hd * hd;
    mis = (hy != cleanSym) ? 1u : 0u;
    cnt = 1u;
  }
  shMse[lid] = err2;
  shMis[lid] = mis;
  shCnt[lid] = cnt;
  shHardMse[lid] = vec2(hardErr2, 0.0);
  memoryBarrierShared();
  barrier();
  for (uint s = 64u; s > 0u; s >>= 1u) {
    if (lid < s) {
      shMse[lid] += shMse[lid + s];
      shMis[lid] += shMis[lid + s];
      shCnt[lid] += shCnt[lid + s];
      shHardMse[lid].x += shHardMse[lid + s].x;
    }
    memoryBarrierShared();
    barrier();
  }
  if (lid == 0u) {
    merPartials[wg] = vec4(shMse[0], float(shMis[0]), float(shCnt[0]), shHardMse[0].x);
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
    // p.paramC flags for mode 2:
    //   bits [1:0] writeMask: 0 or 3 = both clutter & ambig, 1 = clutter only, 2 = ambig only
    //   bit 2 (4u): scale ambig by float-float ambigRmsScale stored in blockBuf[numBlocks + 1u].xy
    uint writeMask = p.paramC & 3u;
    bool doClutter = (writeMask == 0u) || ((writeMask & 1u) != 0u);
    bool doAmbig   = (writeMask == 0u) || ((writeMask & 2u) != 0u);
    bool needPilot = doClutter || (doAmbig && p.paramB == 0u);
    vec2 pilotOsc = vec2(0.0);
    if (needPilot) {
      // Exact integer-split phase (gid = q*4096 + r) -> immune to float-float contraction!
      // blockBuf[numBlocks] = vec4(cyc4096Hi, cyc4096Lo, cyc1Hi, cyc1Lo)
      vec4 pf = blockBuf[numBlocks];
      uint qBlk = gid >> 12u;
      uint rBlk = gid & 4095u;
      vec2 pCyc = ff_add(ff_mul_f32(pf.xy, float(qBlk)), ff_mul_f32(pf.zw, float(rBlk)));
      pCyc = ff_add_f32(pCyc, p.scalarB);
      pilotOsc = K_PILOT_BASEBAND_AMP * ff_polar_cycles(pCyc);
    }
    if (doClutter) {
      vec2 clutt = cmul(xNP + pilotOsc, gainK);
      clutterOut[gid] = uvec4(f64_bits_from_f32(clutt.x), f64_bits_from_f32(clutt.y));
    }
    if (doAmbig) {
      vec2 ambig = (p.paramB != 0u) ? cmul(xNP, gainK) : cmul(xNP + pilotOsc, gainK);
      if ((p.paramC & 4u) != 0u) {
        vec2 scFF = blockBuf[numBlocks + 1u].xy;
        ambigOut[gid] = uvec4(f64_bits_from_ff(ff_mul_f32(scFF, ambig.x)),
                              f64_bits_from_ff(ff_mul_f32(scFF, ambig.y)));
      } else {
        ambigOut[gid] = uvec4(f64_bits_from_f32(ambig.x), f64_bits_from_f32(ambig.y));
      }
    }
  }
}
)glsl";

// ----------------------------------------------------------------------------
// 10. GPU-Resident ATSC 1.0 Mismatched CAF Reference RMS Matching &
//     Regularized In-Band Welch-PSD Spectral Whitening (zero GPU->CPU readback!)
//     Exact mathematical parity with CPU AtscFullRemodulator::whitenAtscAmbiguityWaveform:
//       - 8192-pt 50%-overlap Hann Welch PSD (with 3-bin circular smooth if <16 blocks)
//       - Analytical ATSC RRC passband mask H_rrc(f - cfoHz) & regularized weights
//         W(k) = H_rrc(f - cfoHz) / sqrt(P(k) + reg * meanInBandPow)
//       - 8192-pt Overlap-Save (overlap=512, step=7168) zero-phase spectral filtering
//       - Float-float RMS energy preservation on ambigOut (FP64 uvec4)
//     Bindings (6 <= 8 limit):
//       0: ambigOut     (uvec4[], FP64 ambiguity output)
//       1: fftA         (vec2[],  batched 8K FFT buffer)
//       2: zBuf         (vec2[],  FP32 complex scratch, >= nSamples elements)
//       3: rmsPartials  (uvec4[], per-WG float-float energy reduction partials)
//       4: whitenBuf    (float[], [0..8191]=psd, [8192..16383]=weights, [16384..16399]=stats)
//       5: alignBlocks  (vec4[],  [numBlocks]=pilot phase, [numBlocks+1]=ambigRmsScaleFF)
// ----------------------------------------------------------------------------
inline const std::string kAmbiguityWhitenShader = kCommonHeader + R"glsl(
layout(local_size_x = 128) in;
layout(binding = 0) buffer AmbigOut { uvec4 ambigOut[]; };
layout(binding = 1) buffer FftA { vec2 fftA[]; };
layout(binding = 2) buffer ZBuf { vec2 zBuf[]; };
layout(binding = 3) buffer RmsPartials { uvec4 rmsPartials[]; };
layout(binding = 4) buffer WhitenBuf { float whitenBuf[]; };
layout(binding = 5) buffer AlignBlocks { vec4 alignBlocks[]; };
layout(push_constant) uniform Push {
  uint count;
  uint mode;      // 0=energyWG, 1=energyFinal, 2=welchPack, 3=welchAccum,
                  // 4=computeWeights, 5=osPack, 6=osMul, 7=osExtract, 8=rmsWriteback
  uint nSamples;
  uint paramA;    // firstBlock / numWelchBlocks / numBlocks5ms
  uint paramB;    // nb / energySrc(0=zBuf,1=zBuf+pilot,2=ambigOut*invDirectMag)
  uint paramC;    // maxWgs (mode 0) / statsSlot (mode 1: 0=ePre,1=ePost,2=refPow,3=blkPow)
  float scalarA;  // invDirectMag / sampleRateHz / startCycFrac
  float scalarB;  // centerFreqHz
  float scalarC;  // symbolRateHz
  float scalarD;  // reg
  uint dmLo;      // directMag f64 lo (mode 1 slot 1)
  uint dmHi;      // directMag f64 hi (mode 1 slot 1)
} p;

const float K_PI = 3.14159265358979323846;

shared vec2 shPow[128];
shared uint shU[128];

void main() {
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint lid = gl_LocalInvocationID.x;
  uint gid = wg * 128u + lid;

  if (p.mode == 0u) {
    // Per-WG float-float energy reduction into rmsPartials[wg].
    if (wg >= p.paramC) return;
    vec2 pw = vec2(0.0);
    if (gid < p.nSamples) {
      vec2 v = vec2(0.0);
      if (p.paramB == 2u) {
        uvec4 b = ambigOut[gid];
        v = vec2(f32_from_f64_bits(b.xy), f32_from_f64_bits(b.zw)) * p.scalarA;
      } else {
        v = zBuf[gid];
        if (p.paramB == 1u) {
          vec4 pf = alignBlocks[p.paramA];
          uint qBlk = gid >> 12u;
          uint rBlk = gid & 4095u;
          vec2 pCyc = ff_add(ff_mul_f32(pf.xy, float(qBlk)), ff_mul_f32(pf.zw, float(rBlk)));
          pCyc = ff_add_f32(pCyc, p.scalarA);
          v += K_PILOT_BASEBAND_AMP * ff_polar_cycles(pCyc);
        }
      }
      pw = ff_norm2_f32(v);
    }
    shPow[lid] = pw;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shPow[lid] = ff_add_sloppy(shPow[lid], shPow[lid + s]);
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      rmsPartials[wg] = uvec4(floatBitsToUint(shPow[0].x), floatBitsToUint(shPow[0].y), 0u, 0u);
    }
    return;
  }

  if (p.mode == 1u) {
    // 1-WG final reduction of p.count float-float energy partials -> whitenBuf[16384 + 2*slot].
    vec2 pw = vec2(0.0);
    for (uint i = lid; i < p.count; i += 128u) {
      uvec4 v = rmsPartials[i];
      pw = ff_add_sloppy(pw, vec2(uintBitsToFloat(v.x), uintBitsToFloat(v.y)));
    }
    shPow[lid] = pw;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shPow[lid] = ff_add_sloppy(shPow[lid], shPow[lid + s]);
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      uint base = 16384u + 2u * p.paramC;
      whitenBuf[base + 0u] = shPow[0].x;
      whitenBuf[base + 1u] = shPow[0].y;
      if (p.paramC == 1u) {
        // Compute final whitening RMS scale * directMag in float-float into whitenBuf[16394..16395].
        vec2 ePre = vec2(whitenBuf[16384], whitenBuf[16385]);
        vec2 ePost = shPow[0];
        bool ok = (whitenBuf[16392] > 0.5) && (ePre.x > 0.0) && (ePost.x > 0.0) &&
                  ff_finite(ePre) && ff_finite(ePost);
        if (ok) {
          vec2 rmsScaleFF = ff_sqrt(ff_div(ePre, ePost));
          vec2 dmFF = ff_from_f64_bits(uvec2(p.dmLo, p.dmHi));
          vec2 finFF = ff_mul(rmsScaleFF, dmFF);
          if (!ff_finite(finFF) || !(finFF.x > 0.0)) {
            ok = false;
          } else {
            whitenBuf[16394] = finFF.x;
            whitenBuf[16395] = finFF.y;
          }
        }
        whitenBuf[16392] = ok ? 1.0 : 0.0;
      } else if (p.paramC == 3u) {
        // Compute sync-blanking ambigRmsScale = sqrt(refPow / blkPow) into alignBlocks[numBlocks + 1u].xy.
        vec2 rPow = vec2(whitenBuf[16388], whitenBuf[16389]);
        vec2 bPow = shPow[0];
        vec2 scFF = vec2(1.0, 0.0);
        if (rPow.x > 0.0 && bPow.x > 0.0 && ff_finite(rPow) && ff_finite(bPow)) {
          vec2 cand = ff_sqrt(ff_div(rPow, bPow));
          if (ff_finite(cand) && cand.x > 0.0) scFF = cand;
        }
        whitenBuf[16393] = scFF.x;
        alignBlocks[p.paramA + 1u] = vec4(scFF.x, scFF.y, 0.0, 0.0);
      }
    }
    return;
  }

  if (p.mode == 2u) {
    // Pass A pack: 8192-pt 50%-overlapping Hann-windowed ambigOut * invDirectMag -> fftA.
    if (gid >= p.count) return;
    uint b = gid >> 13u;
    uint j = gid & 8191u;
    if (p.nSamples >= 8192u) {
      uint idx = (p.paramA + b) * 4096u + j;
      float w = max(0.0, 0.5 * (1.0 - cos(K_TWO_PI * float(j) / 8191.0)));
      uvec4 rawBits = ambigOut[idx];
      vec2 v = vec2(f32_from_f64_bits(rawBits.xy), f32_from_f64_bits(rawBits.zw)) * p.scalarA;
      fftA[gid] = v * w;
    } else {
      if (j < p.nSamples) {
        float w = (p.nSamples > 1u)
            ? max(0.0, 0.5 * (1.0 - cos(K_TWO_PI * float(j) / float(p.nSamples - 1u))))
            : 1.0;
        uvec4 rawBits = ambigOut[j];
        vec2 v = vec2(f32_from_f64_bits(rawBits.xy), f32_from_f64_bits(rawBits.zw)) * p.scalarA;
        fftA[gid] = v * w;
      } else {
        fftA[gid] = vec2(0.0);
      }
    }
    return;
  }

  if (p.mode == 3u) {
    // Pass A accum: sum |fftA[b*8192 + k]|^2 across b in [0 .. paramB-1] into whitenBuf[k].
    if (gid >= 8192u) return;
    float acc = (p.paramA == 0u) ? 0.0 : whitenBuf[gid];
    for (uint b = 0u; b < p.paramB; ++b) {
      vec2 v = fftA[b * 8192u + gid];
      acc += dot(v, v);
    }
    whitenBuf[gid] = acc;
    return;
  }

  if (p.mode == 4u) {
    // Pass B (1 WG): normalize Welch PSD, optional 3-bin smooth (numWelchBlocks < 16),
    // compute exact ATSC H_rrc(f - cfoHz) mask & regularized whitening weights W[k].
    float invBlocks = 1.0 / float(max(1u, p.paramA));
    for (uint k = lid; k < 8192u; k += 128u) {
      whitenBuf[k] *= invBlocks;
    }
    memoryBarrierBuffer();
    barrier();

    if (p.paramA < 16u) {
      for (uint k = lid; k < 8192u; k += 128u) {
        uint km = (k + 8191u) & 8191u;
        uint kp = (k + 1u) & 8191u;
        whitenBuf[8192u + k] = 0.25 * whitenBuf[km] + 0.5 * whitenBuf[k] + 0.25 * whitenBuf[kp];
      }
      memoryBarrierBuffer();
      barrier();
      for (uint k = lid; k < 8192u; k += 128u) {
        whitenBuf[k] = whitenBuf[8192u + k];
      }
      memoryBarrierBuffer();
      barrier();
    }

    float fs = p.scalarA;
    float fc = p.scalarB;
    float f0 = 0.25 * p.scalarC;
    float f1 = (1.0 - 0.1152) * f0;
    float f2 = (1.0 + 0.1152) * f0;
    float dfBin = fs / 8192.0;

    vec2 powAcc = vec2(0.0);
    uint binAcc = 0u;
    for (uint k = lid; k < 8192u; k += 128u) {
      float signedBin = (k <= 4096u) ? float(k) : (float(k) - 8192.0);
      float diff = signedBin * dfBin - fc;
      float rem = diff - fs * roundEven(diff / fs);
      float af = abs(rem);
      if (af <= f0) {
        powAcc = ff_add_sloppy(powAcc, vec2(whitenBuf[k], 0.0));
        binAcc += 1u;
      }
    }
    shPow[lid] = powAcc;
    shU[lid] = binAcc;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shPow[lid] = ff_add_sloppy(shPow[lid], shPow[lid + s]);
        shU[lid] += shU[lid + s];
      }
      memoryBarrierShared();
      barrier();
    }

    uint inBandBins = shU[0];
    float meanInBandPow = (inBandBins > 0u) ? (shPow[0].x / float(inBandBins)) : 0.0;
    vec2 ePre = vec2(whitenBuf[16384], whitenBuf[16385]);
    bool ok = (inBandBins > 0u) && (meanInBandPow > 0.0) &&
              !isnan(meanInBandPow) && !isinf(meanInBandPow) &&
              (ePre.x > 0.0) && ff_finite(ePre);
    float regFloor = p.scalarD * meanInBandPow;
    if (lid == 0u) {
      whitenBuf[16392] = ok ? 1.0 : 0.0;
    }

    float invSpan = 1.0 / max(f2 - f1, 1.0);
    for (uint k = lid; k < 8192u; k += 128u) {
      float w = 0.0;
      if (ok) {
        float signedBin = (k <= 4096u) ? float(k) : (float(k) - 8192.0);
        float diff = signedBin * dfBin - fc;
        float rem = diff - fs * roundEven(diff / fs);
        float af = abs(rem);
        float hRc = 0.0;
        if (af <= f1) {
          hRc = 1.0;
        } else if (af < f2) {
          hRc = 0.5 * (1.0 + cos(K_PI * (af - f1) * invSpan));
        }
        if (hRc > 0.0) {
          float hRrc = sqrt(hRc);
          float denom = sqrt(max(whitenBuf[k] + regFloor, 1e-38));
          w = hRrc / denom;
        }
      }
      whitenBuf[8192u + k] = w;
    }
    return;
  }

  if (p.mode == 5u) {
    // Pass C pack: 8192-pt Overlap-Save (overlap=512, step=7168) from ambigOut * invDirectMag -> fftA.
    if (gid >= p.count) return;
    uint b = gid >> 13u;
    uint j = gid & 8191u;
    int inStart = int((p.paramA + b) * 7168u) - 512;
    int idx = inStart + int(j);
    if (idx >= 0 && idx < int(p.nSamples)) {
      uvec4 rawBits = ambigOut[uint(idx)];
      fftA[gid] = vec2(f32_from_f64_bits(rawBits.xy), f32_from_f64_bits(rawBits.zw)) * p.scalarA;
    } else {
      fftA[gid] = vec2(0.0);
    }
    return;
  }

  if (p.mode == 6u) {
    // Pass C freq multiply: fftA[b*8192 + k] *= whitenBuf[8192 + k].
    if (gid >= p.count) return;
    uint k = gid & 8191u;
    fftA[gid] *= whitenBuf[8192u + k];
    return;
  }

  if (p.mode == 7u) {
    // Pass C extract + fused post-whitening energy partial:
    //   Valid 7168 samples/block (56 workgroups of 128) from fftA[b*8192 + 512 + j] -> zBuf,
    //   and emit identical per-WG float-float energy partial into rmsPartials[globalWg]
    //   (same reduction tree, zero-padded last partial, and bounds guard as mode 0).
    uint globalWg = p.paramA * 56u + wg;
    if (wg >= p.paramB * 56u || globalWg >= p.paramC) return;
    uint b = wg / 56u;
    uint j = (wg - b * 56u) * 128u + lid;
    uint outIdx = globalWg * 128u + lid;
    vec2 pw = vec2(0.0);
    if (outIdx < p.nSamples) {
      vec2 v = fftA[b * 8192u + 512u + j];
      zBuf[outIdx] = v;
      pw = ff_norm2_f32(v);
    }
    shPow[lid] = pw;
    memoryBarrierShared();
    barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shPow[lid] = ff_add_sloppy(shPow[lid], shPow[lid + s]);
      memoryBarrierShared();
      barrier();
    }
    if (lid == 0u) {
      rmsPartials[globalWg] = uvec4(floatBitsToUint(shPow[0].x), floatBitsToUint(shPow[0].y), 0u, 0u);
    }
    return;
  }

  if (p.mode == 8u) {
    // Pass D RMS-matched FP64 writeback: zBuf * finalScaleFF -> ambigOut.
    if (gid >= p.nSamples) return;
    if (whitenBuf[16392] < 0.5) return;
    vec2 finFF = vec2(whitenBuf[16394], whitenBuf[16395]);
    vec2 v = zBuf[gid];
    ambigOut[gid] = uvec4(f64_bits_from_ff(ff_mul_f32(finFF, v.x)),
                          f64_bits_from_ff(ff_mul_f32(finFF, v.y)));
  }
}
)glsl";

} // namespace blah2::gpu_atsc_remod
