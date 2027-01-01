#pragma once
// Fully GPU-resident US FM & NRSC-5 HD Radio (IBOC) reference conditioner.
// Zero GPU->CPU readbacks, zero extra queue submits per CPI, zero shaderFloat64.
// Exact mathematical parity with src/process/conditioning/FmHdReferenceConditioner.h:
//   - Scale-normalized input (float_float RMS) eliminates FP32 underflow on weak IQ
//   - Direct soft-limiter fast path when !hdEnabled && fs <= 220 kHz
//   - Complementary zero-phase crossover H_a(f) + H_hd(f) == 1.0
//   - Hann-windowed 50%-overlap Welch PSD + dual guard noise floor (p10/p15)
//   - 6-subband independent NRSC-5 MP1/MP2/MP3 detection (SNR + spectral flatness)
//   - Wiener-weighted gain-capped HD equalization + strictly sub-band-clamped
//     local-median peak attenuation + >= 4 kHz Hann gain smoothing
//   - Shared forward FFT overlap-save split + soft constant-envelope limiting +
//     mandatory zero-phase H_a re-filtering + exact RMS restoration
//   - Fail-closed passthrough on zero/non-finite energy.

class FmHdReferenceStage {
public:
  static constexpr uint32_t kScalarWords = 40u;

  struct ScalarMetrics {
    bool applied = false;
    bool detailed = false;
    bool hdPeakSnrValid = false;
    uint8_t activeSubbandMask = 0u;
    double analogAmVarBefore = 0.0;
    double analogAmVarAfter = 0.0;
    double hdPeakSnrDb = 0.0;
  };

  struct EnergyPush {
    uint32_t count;
    uint32_t mode;
    uint32_t samples;
    uint32_t srcOffset;
    uint32_t groups;
    uint32_t softFloorBits;
    uint32_t flags; // bit 0 = useHd, bit 1 = isEca
    uint32_t pad;
  };

  struct OlaPush {
    uint32_t count;
    uint32_t mode;
    uint32_t samples;
    uint32_t fftSize;
    uint32_t hop;
    uint32_t margin;
    uint32_t firstBlock;
    uint32_t blockCount;
    uint32_t srcOffset;
    uint32_t filterSelect; // 0 = H_a, 1 = W_hd, 2 = H_hd (ECA)
    uint32_t scaleBits;
    uint32_t flags; // bit 0 = addToOut
  };

  struct DesignPush {
    uint32_t count;
    uint32_t mode;
    uint32_t fftSize;
    uint32_t analogBins;
    uint32_t gapBins;
    uint32_t hiBins;
    uint32_t smoothBins;
    uint32_t maxBoostBits;
    uint32_t minSnrDbBits;
    uint32_t minFlatBits;
    uint32_t peakRegBits;
    uint32_t medRatioBits; // hdLocalMedianBandwidthHz / dfHz
  };

  static std::string energyShaderSource() {
    return std::string("#version 450\n") + float_float::glsl + R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Raw { uvec4 raw[]; };
layout(binding=1) buffer NormU { vec2 normU[]; };
layout(binding=2) buffer AnalogF32 { vec2 analogF32[]; };
layout(binding=3) buffer HdF32 { vec2 hdF32[]; };
layout(binding=4) buffer OutBuf { uvec4 outBuf[]; };
layout(binding=5) buffer Partials { uvec4 part[]; };
layout(binding=6) buffer Scalars { uint sc[]; };
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint samples;
  uint srcOffset;
  uint groups;
  uint softFloorBits;
  uint flags;
  uint pad;
} p;
shared vec2 shE[128];
shared uint shBad[128];
shared vec2 shStatB1[128];
shared vec2 shStatB2[128];
shared vec2 shStatA1[128];
shared vec2 shStatA2[128];
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
void writeFf(uint slot, vec2 v) {
  uvec2 b = f64_bits_from_ff(v);
  sc[slot] = b.x;
  sc[slot + 1u] = b.y;
}
vec2 readFf(uint slot) {
  return ff_from_f64_bits(uvec2(sc[slot], sc[slot + 1u]));
}
void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  if (p.mode == 0u) {
    // Mode 0: Input raw FP64 energy + finiteness partial reduction.
    vec2 sum = vec2(0.0);
    uint bad = 0u;
    uint stride = p.groups * 128u;
    for (uint n = wg * 128u + lid; n < p.samples; n += stride) {
      uvec4 b = raw[p.srcOffset + n];
      if (!f64_bits_finite(b.xy) || !f64_bits_finite(b.zw)) {
        bad = 1u;
      } else {
        vec2 rx = ff_from_f64_bits(b.xy);
        vec2 ry = ff_from_f64_bits(b.zw);
        sum = ff_add_sloppy(sum, ff_add_sloppy(ff_mul(rx, rx), ff_mul(ry, ry)));
      }
    }
    shE[lid] = sum;
    shBad[lid] = bad;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shE[lid] = ff_add_sloppy(shE[lid], shE[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u && wg < p.groups) {
      part[wg] = uvec4(f64_bits_from_ff(shE[0]), shBad[0], 0u);
    }
    return;
  }
  if (p.mode == 1u) {
    // Mode 1: Finalize input energy -> sc[0..1] = inputRms (ff), sc[2..3] = invInputRms (ff), sc[4] = inputValid.
    if (wg != 0u) return;
    vec2 sum = vec2(0.0);
    uint bad = 0u;
    for (uint g = lid; g < p.groups; g += 128u) {
      uvec4 v = part[g];
      sum = ff_add(sum, ff_from_f64_bits(v.xy));
      bad |= v.z;
    }
    shE[lid] = sum;
    shBad[lid] = bad;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shE[lid] = ff_add(shE[lid], shE[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec2 meanP = ff_div(shE[0], ff_from_u32(p.samples));
      vec2 rms = ff_sqrt(meanP);
      bool ok = (shBad[0] == 0u) && ff_finite(rms) && (rms.x > 0.0);
      writeFf(0u, ok ? rms : vec2(0.0));
      writeFf(2u, ok ? ff_div(vec2(1.0, 0.0), rms) : vec2(0.0));
      sc[4] = ok ? 1u : 0u;
    }
    return;
  }
  if (p.mode == 2u) {
    // Mode 2: Scale-normalize raw FP64 -> normU FP32 (RMS == 1.0).
    uint i = indexOf();
    if (i >= p.samples) return;
    if (sc[4] == 0u) {
      normU[i] = vec2(0.0);
      return;
    }
    vec2 invRms = readFf(2u);
    uvec4 b = raw[p.srcOffset + i];
    vec2 rx = ff_mul(ff_from_f64_bits(b.xy), invRms);
    vec2 ry = ff_mul(ff_from_f64_bits(b.zw), invRms);
    normU[i] = vec2(rx.x, ry.x);
    return;
  }
  if (p.mode == 3u) {
    // Mode 3: Analog RMS partial reduction over analogF32.
    vec2 sum = vec2(0.0);
    uint bad = 0u;
    uint stride = p.groups * 128u;
    for (uint n = wg * 128u + lid; n < p.samples; n += stride) {
      vec2 v = analogF32[n];
      if (any(isnan(v)) || any(isinf(v))) {
        bad = 1u;
      } else {
        sum = ff_add_sloppy(sum, ff_norm2_f32(v));
      }
    }
    shE[lid] = sum;
    shBad[lid] = bad;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shE[lid] = ff_add_sloppy(shE[lid], shE[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u && wg < p.groups) {
      part[wg] = uvec4(f64_bits_from_ff(shE[0]), shBad[0], 0u);
    }
    return;
  }
  if (p.mode == 4u) {
    // Mode 4: Finalize analog RMS -> sc[5] = rmsA (f32 bits), sc[6] = analogValid.
    if (wg != 0u) return;
    vec2 sum = vec2(0.0);
    uint bad = 0u;
    for (uint g = lid; g < p.groups; g += 128u) {
      uvec4 v = part[g];
      sum = ff_add(sum, ff_from_f64_bits(v.xy));
      bad |= v.z;
    }
    shE[lid] = sum;
    shBad[lid] = bad;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shE[lid] = ff_add(shE[lid], shE[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec2 meanP = ff_div(shE[0], ff_from_u32(p.samples));
      vec2 rms = ff_sqrt(meanP);
      bool ok = (sc[4] != 0u) && (shBad[0] == 0u) && ff_finite(rms) && (rms.x > 0.0);
      sc[5] = floatBitsToUint(ok ? rms.x : 0.0);
      sc[6] = ok ? 1u : 0u;
    }
    return;
  }
  if (p.mode == 5u) {
    // Mode 5: In-place soft constant-envelope limiter on analogF32 (or normU -> analogF32 when bypass).
    uint i = indexOf();
    if (i >= p.samples) return;
    bool bypass = (p.flags & 4u) != 0u;
    float rmsA = bypass ? 1.0 : uintBitsToFloat(sc[5]);
    bool ok = bypass ? (sc[4] != 0u) : (sc[6] != 0u);
    if (!ok || !(rmsA > 0.0)) {
      analogF32[i] = vec2(0.0);
      return;
    }
    vec2 v = bypass ? normU[i] : analogF32[i];
    float eps = uintBitsToFloat(p.softFloorBits) * rmsA;
    float denom = sqrt(dot(v, v) + eps * eps);
    analogF32[i] = v * (rmsA / denom);
    return;
  }
  if (p.mode == 6u) {
    // Mode 6: Output energy partial reduction.
    // Source is analogF32 + (useHd ? hdF32 : 0) when bypass==0, or analogF32 alone when bypass==1.
    // Note: when !bypass, analogF32 holds yFmLp (re-filtered limited analog core).
    vec2 sum = vec2(0.0);
    uint bad = 0u;
    bool useHd = ((p.flags & 1u) != 0u) && ((p.flags & 2u) != 0u || sc[15] != 0u);
    uint stride = p.groups * 128u;
    for (uint n = wg * 128u + lid; n < p.samples; n += stride) {
      vec2 v = analogF32[n];
      if (useHd) v += hdF32[n];
      if (any(isnan(v)) || any(isinf(v))) {
        bad = 1u;
      } else {
        sum = ff_add_sloppy(sum, ff_norm2_f32(v));
      }
    }
    shE[lid] = sum;
    shBad[lid] = bad;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shE[lid] = ff_add_sloppy(shE[lid], shE[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u && wg < p.groups) {
      part[wg] = uvec4(f64_bits_from_ff(shE[0]), shBad[0], 0u);
    }
    return;
  }
  if (p.mode == 7u) {
    // Mode 7: Finalize output energy -> sc[8..9] = finalScale (ff), sc[10] = outValid.
    if (wg != 0u) return;
    vec2 sum = vec2(0.0);
    uint bad = 0u;
    for (uint g = lid; g < p.groups; g += 128u) {
      uvec4 v = part[g];
      sum = ff_add(sum, ff_from_f64_bits(v.xy));
      bad |= v.z;
    }
    shE[lid] = sum;
    shBad[lid] = bad;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shE[lid] = ff_add(shE[lid], shE[lid + s]);
        shBad[lid] |= shBad[lid + s];
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      bool bypass = (p.flags & 4u) != 0u;
      bool isEca = (p.flags & 2u) != 0u;
      bool prevOk = bypass ? (sc[4] != 0u) : (sc[4] != 0u && sc[6] != 0u);
      if (isEca) prevOk = prevOk && (sc[39] != 0u);
      vec2 meanP = ff_div(shE[0], ff_from_u32(p.samples));
      vec2 rmsOut = ff_sqrt(meanP);
      bool ok = prevOk && (shBad[0] == 0u) && ff_finite(rmsOut) && (rmsOut.x > 0.0);
      vec2 scale = ok ? ff_div(readFf(0u), rmsOut) : vec2(0.0);
      ok = ok && ff_finite(scale) && (scale.x > 0.0);
      writeFf(8u, ok ? scale : vec2(0.0));
      sc[10] = ok ? 1u : 0u;
      if (!isEca) sc[39] = ok ? 1u : 0u;
    }
    return;
  }
  if (p.mode == 8u) {
    // Mode 8: Final scaled FP64 write (or fail-closed raw passthrough).
    uint i = indexOf();
    if (i >= p.samples) return;
    if (sc[10] == 0u) {
      outBuf[i] = raw[p.srcOffset + i];
      return;
    }
    bool useHd = ((p.flags & 1u) != 0u) && ((p.flags & 2u) != 0u || sc[15] != 0u);
    vec2 v = analogF32[i];
    if (useHd) v += hdF32[i];
    vec2 scale = readFf(8u);
    vec2 ox = ff_mul_f32(scale, v.x);
    vec2 oy = ff_mul_f32(scale, v.y);
    outBuf[i] = uvec4(f64_bits_from_ff(ox), f64_bits_from_ff(oy));
    return;
  }
  if (p.mode == 9u) {
    // Mode 9: Centered analog envelope variance partial reduction (before/after soft-limiter).
    // Uses Var(X) = E[(X - rmsA)^2] - (E[X - rmsA])^2 in float-float to avoid FP32 cancellation.
    bool bypass = (p.flags & 4u) != 0u;
    float rmsA = bypass ? 1.0 : uintBitsToFloat(sc[5]);
    bool ok = bypass ? (sc[4] != 0u) : (sc[6] != 0u);
    vec2 sB1 = vec2(0.0), sB2 = vec2(0.0), sA1 = vec2(0.0), sA2 = vec2(0.0);
    if (ok && rmsA > 0.0) {
      float eps = uintBitsToFloat(p.softFloorBits) * rmsA;
      float eps2 = eps * eps;
      uint stride = p.groups * 128u;
      for (uint n = wg * 128u + lid; n < p.samples; n += stride) {
        vec2 v = bypass ? normU[n] : analogF32[n];
        float p2 = dot(v, v);
        float magB = sqrt(p2);
        float dB = magB - rmsA;
        float magA = magB * (rmsA / sqrt(p2 + eps2));
        float dA = magA - rmsA;
        vec2 dBff = vec2(dB, 0.0);
        vec2 dAff = vec2(dA, 0.0);
        sB1 = ff_add_sloppy(sB1, dBff);
        sB2 = ff_add_sloppy(sB2, ff_mul(dBff, dBff));
        sA1 = ff_add_sloppy(sA1, dAff);
        sA2 = ff_add_sloppy(sA2, ff_mul(dAff, dAff));
      }
    }
    shStatB1[lid] = sB1;
    shStatB2[lid] = sB2;
    shStatA1[lid] = sA1;
    shStatA2[lid] = sA2;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shStatB1[lid] = ff_add_sloppy(shStatB1[lid], shStatB1[lid + s]);
        shStatB2[lid] = ff_add_sloppy(shStatB2[lid], shStatB2[lid + s]);
        shStatA1[lid] = ff_add_sloppy(shStatA1[lid], shStatA1[lid + s]);
        shStatA2[lid] = ff_add_sloppy(shStatA2[lid], shStatA2[lid + s]);
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u && wg < p.groups) {
      part[2u * wg] = uvec4(f64_bits_from_ff(shStatB1[0]), f64_bits_from_ff(shStatB2[0]));
      part[2u * wg + 1u] = uvec4(f64_bits_from_ff(shStatA1[0]), f64_bits_from_ff(shStatA2[0]));
    }
    return;
  }
  if (p.mode == 10u) {
    // Mode 10: Finalize centered analog envelope variance -> sc[30]=varBefore, sc[31]=varAfter, sc[38]=valid.
    if (wg != 0u) return;
    vec2 sB1 = vec2(0.0), sB2 = vec2(0.0), sA1 = vec2(0.0), sA2 = vec2(0.0);
    for (uint g = lid; g < p.groups; g += 128u) {
      uvec4 v0 = part[2u * g];
      uvec4 v1 = part[2u * g + 1u];
      sB1 = ff_add(sB1, ff_from_f64_bits(v0.xy));
      sB2 = ff_add(sB2, ff_from_f64_bits(v0.zw));
      sA1 = ff_add(sA1, ff_from_f64_bits(v1.xy));
      sA2 = ff_add(sA2, ff_from_f64_bits(v1.zw));
    }
    shStatB1[lid] = sB1;
    shStatB2[lid] = sB2;
    shStatA1[lid] = sA1;
    shStatA2[lid] = sA2;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shStatB1[lid] = ff_add(shStatB1[lid], shStatB1[lid + s]);
        shStatB2[lid] = ff_add(shStatB2[lid], shStatB2[lid + s]);
        shStatA1[lid] = ff_add(shStatA1[lid], shStatA1[lid + s]);
        shStatA2[lid] = ff_add(shStatA2[lid], shStatA2[lid + s]);
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      bool bypass = (p.flags & 4u) != 0u;
      bool ok = bypass ? (sc[4] != 0u) : (sc[6] != 0u);
      vec2 nFf = ff_from_u32(p.samples);
      vec2 mB = ff_div(shStatB1[0], nFf);
      vec2 mB2 = ff_mul(mB, mB);
      vec2 vB = ff_add(ff_div(shStatB2[0], nFf), -mB2);
      vec2 mA = ff_div(shStatA1[0], nFf);
      vec2 mA2 = ff_mul(mA, mA);
      vec2 vA = ff_add(ff_div(shStatA2[0], nFf), -mA2);
      bool finiteOk = ok && ff_finite(vB) && ff_finite(vA);
      sc[30] = floatBitsToUint(finiteOk ? max(0.0, vB.x) : 0.0);
      sc[31] = floatBitsToUint(finiteOk ? max(0.0, vA.x) : 0.0);
      sc[38] = finiteOk ? 1u : 0u;
    }
  }
}
)glsl";
  }

  static std::string olaShaderSource() {
    return R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer SrcF32 { vec2 srcF32[]; };
layout(binding=1) buffer Chunk { vec2 chunk[]; };
layout(binding=2) buffer ChunkCopy { vec2 chunkCopy[]; };
layout(binding=3) readonly buffer Hann { float hann[]; };
layout(binding=4) buffer Psd { float psd[]; };
layout(binding=5) readonly buffer Filters { float filt[]; };
layout(binding=6) buffer DstF32 { vec2 dstF32[]; };
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint samples;
  uint fftSize;
  uint hop;
  uint margin;
  uint firstBlock;
  uint blockCount;
  uint srcOffset;
  uint filterSelect;
  uint scaleBits;
  uint flags;
} p;
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
void main() {
  uint i = indexOf();
  if (i >= p.count) return;
  if (p.mode == 0u) {
    // Pack Hann-windowed blocks from normU for Welch PSD.
    uint b = i / p.fftSize;
    uint m = i - b * p.fftSize;
    if (b < p.blockCount) {
      uint idx = (p.firstBlock + b) * p.hop + m;
      chunk[i] = (idx < p.samples) ? (srcF32[idx] * hann[m]) : vec2(0.0);
    } else {
      chunk[i] = vec2(0.0);
    }
    return;
  }
  if (p.mode == 1u) {
    // Accumulate Welch PSD across blockCount blocks.
    uint k = i;
    float s = 0.0;
    for (uint b = 0u; b < p.blockCount; ++b) {
      vec2 v = chunk[b * p.fftSize + k];
      s += v.x * v.x + v.y * v.y;
    }
    psd[k] += s * uintBitsToFloat(p.scaleBits);
    return;
  }
  if (p.mode == 2u) {
    // Pack centered 50% overlap-save tiles from srcF32 into chunk.
    uint b = i / p.fftSize;
    uint m = i - b * p.fftSize;
    if (b < p.blockCount) {
      int idx = int((p.firstBlock + b) * p.hop) - int(p.margin) + int(m);
      chunk[i] = (idx >= 0 && idx < int(p.samples)) ? srcF32[uint(idx)] : vec2(0.0);
    } else {
      chunk[i] = vec2(0.0);
    }
    return;
  }
  if (p.mode == 3u) {
    // Save shared forward-FFT spectrum from chunk into chunkCopy.
    chunkCopy[i] = chunk[i];
    return;
  }
  if (p.mode == 4u) {
    // Multiply spectrum (from chunk or chunkCopy) by real zero-phase filter * invL.
    uint k = i & (p.fftSize - 1u);
    float w = filt[p.filterSelect * p.fftSize + k] * uintBitsToFloat(p.scaleBits);
    vec2 x = ((p.flags & 1u) != 0u) ? chunkCopy[i] : chunk[i];
    chunk[i] = x * w;
    return;
  }
  if (p.mode == 5u) {
    // Extract alias-free middle hop samples [margin .. margin + hop) into dstF32.
    uint b = i / p.hop;
    uint m = i - b * p.hop;
    uint outIdx = (p.firstBlock + b) * p.hop + m;
    if (outIdx < p.samples) {
      dstF32[outIdx] = chunk[b * p.fftSize + p.margin + m];
    }
  }
}
)glsl";
  }

  static std::string designShaderSource() {
    return R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Psd { float psd[]; };
layout(binding=1) readonly buffer Masks { uint masks[]; };
layout(binding=2) readonly buffer SubMeta { uint subMeta[]; };
layout(binding=3) buffer Filters { float filt[]; };
layout(binding=4) buffer WorkF32 { float work[]; };
layout(binding=5) buffer Scalars { uint sc[]; };
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint fftSize;
  uint analogBins;
  uint gapBins;
  uint hiBins;
  uint smoothBins;
  uint maxBoostBits;
  uint minSnrDbBits;
  uint minFlatBits;
  uint peakRegBits;
  uint medRatioBits;
} p;
shared float shSum[128];
shared float shLog[128];
shared uint shCount[128];
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
uint posFloatOrderBits(float v) {
  if (isnan(v) || v <= 0.0) return 0u;
  if (isinf(v)) return 0x7f7fffffu;
  return floatBitsToUint(v);
}
void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  uint halfL = p.fftSize >> 1u;
  uint maskL = p.fftSize - 1u;
  if (p.mode == 0u) {
    // Mode 0: Analog mean PSD -> sc[12], noise floor N_0 -> sc[13] (exact p10 gap / p15 hi).
    if (wg != 0u) return;
    float aSum = 0.0;
    for (uint k = lid; k < p.fftSize; k += 128u) {
      if ((masks[k] & 1u) != 0u) aSum += psd[k];
    }
    shSum[lid] = aSum;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shSum[lid] += shSum[lid + s];
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      float meanA = (p.analogBins > 0u) ? (shSum[0] / float(p.analogBins)) : 1.0;
      sc[12] = floatBitsToUint((!isnan(meanA) && !isinf(meanA) && meanA > 0.0) ? meanA : 1.0);
    }
    barrier();

    float n0 = 1e30;
    bool hasN0 = false;
    if (p.gapBins >= 8u) {
      uint target = uint(floor(0.10 * float(p.gapBins - 1u)));
      uint lo = 0u, hi = 0x7f7fffffu;
      for (uint iter = 0u; iter < 31u; ++iter) {
        uint mid = lo + ((hi - lo) >> 1u);
        uint localLe = 0u;
        for (uint k = lid; k < p.fftSize; k += 128u) {
          if ((masks[k] & 2u) != 0u && posFloatOrderBits(psd[k]) <= mid) ++localLe;
        }
        shCount[lid] = localLe;
        memoryBarrierShared(); barrier();
        for (uint s = 64u; s > 0u; s >>= 1u) {
          if (lid < s) shCount[lid] += shCount[lid + s];
          memoryBarrierShared(); barrier();
        }
        if (shCount[0] > target) hi = mid;
        else lo = mid + 1u;
        barrier();
      }
      n0 = min(n0, uintBitsToFloat(lo));
      hasN0 = true;
    }
    if (p.hiBins >= 8u) {
      uint target = uint(floor(0.15 * float(p.hiBins - 1u)));
      uint lo = 0u, hi = 0x7f7fffffu;
      for (uint iter = 0u; iter < 31u; ++iter) {
        uint mid = lo + ((hi - lo) >> 1u);
        uint localLe = 0u;
        for (uint k = lid; k < p.fftSize; k += 128u) {
          if ((masks[k] & 4u) != 0u && posFloatOrderBits(psd[k]) <= mid) ++localLe;
        }
        shCount[lid] = localLe;
        memoryBarrierShared(); barrier();
        for (uint s = 64u; s > 0u; s >>= 1u) {
          if (lid < s) shCount[lid] += shCount[lid + s];
          memoryBarrierShared(); barrier();
        }
        if (shCount[0] > target) hi = mid;
        else lo = mid + 1u;
        barrier();
      }
      n0 = min(n0, uintBitsToFloat(lo));
      hasN0 = true;
    }
    if (lid == 0u) {
      if (!hasN0 || isnan(n0) || isinf(n0)) n0 = 1e-12;
      sc[13] = floatBitsToUint(max(n0, 1e-12));
      sc[14] = 0u; // activeSubbandMask
      sc[15] = 0u; // hdAnyActive
    }
    return;
  }
  if (p.mode == 1u) {
    // Mode 1: Evaluate all 6 NRSC-5 sub-bands (wg = 0..5) -> sc[16..21]=gain, sc[24..29]=meanP, sc[14]=mask, sc[15]=any.
    uint sb = wg;
    if (sb >= 6u) return;
    uint sLo = subMeta[sb * 4u + 0u];
    uint sHi = subMeta[sb * 4u + 1u];
    uint cnt = subMeta[sb * 4u + 2u];
    float sumP = 0.0;
    float sumLog = 0.0;
    if (cnt >= 16u) {
      for (uint s = sLo + lid; s <= sHi; s += 128u) {
        uint k = (s + halfL) & maskL;
        float pk = max(psd[k], 0.0);
        sumP += pk;
        sumLog += log(max(pk, 1e-12));
      }
    }
    shSum[lid] = sumP;
    shLog[lid] = sumLog;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) {
        shSum[lid] += shSum[lid + s];
        shLog[lid] += shLog[lid + s];
      }
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      float gainOut = 0.0;
      float meanP = 0.0;
      float snrOut = -100.0;
      if (cnt >= 16u) {
        meanP = shSum[0] / float(cnt);
        float n0 = max(uintBitsToFloat(sc[13]), 1e-12);
        float sigP = max(meanP - n0, 0.0);
        float snrDb = 10.0 * log(max(sigP / n0, 1e-12)) / log(10.0);
        snrOut = snrDb;
        float flatness = exp(shLog[0] / float(cnt)) / max(meanP, 1e-12);
        if (snrDb >= uintBitsToFloat(p.minSnrDbBits) && flatness >= uintBitsToFloat(p.minFlatBits)) {
          float meanA = max(uintBitsToFloat(sc[12]), 1e-12);
          float wiener = sigP / max(meanP, 1e-12);
          float gRaw = sqrt(meanA / max(meanP, 1e-12)) * wiener;
          gainOut = clamp(gRaw, 1.0, uintBitsToFloat(p.maxBoostBits));
          atomicOr(sc[14], 1u << sb);
          atomicOr(sc[15], 1u);
        }
      }
      sc[16u + sb] = floatBitsToUint(gainOut);
      sc[24u + sb] = floatBitsToUint(meanP);
      sc[32u + sb] = floatBitsToUint(snrOut);
    }
    return;
  }
  if (p.mode == 2u) {
    // Mode 2: Populate gRawShift (work[0..L-1]) and strictly sub-band-clamped W_peak (work[L..2L-1]).
    uint s = indexOf();
    if (s >= p.fftSize) return;
    uint k = (s + halfL) & maskL;
    uint activeMask = sc[14];
    float gVal = 0.0;
    float wPeakVal = 1.0;
    for (uint sb = 0u; sb < 6u; ++sb) {
      if ((activeMask & (1u << sb)) == 0u) continue;
      uint sLo = subMeta[sb * 4u + 0u];
      uint sHi = subMeta[sb * 4u + 1u];
      if (s >= sLo && s <= sHi) {
        gVal = uintBitsToFloat(sc[16u + sb]);
        uint sbLen = sHi - sLo + 1u;
        uint maxWin = max(7u, sbLen >> 1u);
        uint medWin = clamp(uint(round(uintBitsToFloat(p.medRatioBits))), 7u, maxWin);
        if ((medWin & 1u) == 0u) ++medWin;
        uint halfWin = medWin >> 1u;
        uint lo = 0u, hi = 0x7f7fffffu;
        for (uint iter = 0u; iter < 31u; ++iter) {
          uint mid = lo + ((hi - lo) >> 1u);
          uint countLe = 0u;
          for (uint w = 0u; w < medWin; ++w) {
            int idx = clamp(int(s) + int(w) - int(halfWin), int(sLo), int(sHi));
            float val = psd[(uint(idx) + halfL) & maskL];
            if (posFloatOrderBits(val) <= mid) ++countLe;
          }
          if (countLe > halfWin) hi = mid;
          else lo = mid + 1u;
        }
        float pm = uintBitsToFloat(lo);
        float pVal = psd[k];
        float meanP = max(uintBitsToFloat(sc[24u + sb]), 1e-30);
        float lam = uintBitsToFloat(p.peakRegBits);
        float eps = 1e-12 * meanP;
        wPeakVal = clamp(((1.0 + lam) * pm + eps) / (pVal + lam * pm + eps), 0.0, 1.0);
        break;
      }
    }
    work[s] = gVal;
    work[p.fftSize + k] = wPeakVal;
    return;
  }
  if (p.mode == 3u) {
    // Mode 3: Hann-smooth gRawShift and assemble W_hd[k] = H_hd[k] * G_smooth[k] * W_peak[k] in filt[L + k].
    uint s = indexOf();
    if (s >= p.fftSize) return;
    uint k = (s + halfL) & maskL;
    if (sc[15] == 0u) {
      filt[p.fftSize + k] = 0.0;
      return;
    }
    int sHalf = int(p.smoothBins >> 1u);
    float acc = 0.0;
    float wSum = 0.0;
    float denom = float(p.smoothBins + 1u);
    for (uint j = 0u; j < p.smoothBins; ++j) {
      float kv = 0.5 * (1.0 - cos(6.2831853071795864769 * float(j + 1u) / denom));
      int idx = clamp(int(s) + int(j) - sHalf, 0, int(p.fftSize) - 1);
      acc += kv * work[uint(idx)];
      wSum += kv;
    }
    float gSmooth = (wSum > 0.0) ? (acc / wSum) : 0.0;
    float hHd = filt[2u * p.fftSize + k];
    float wPeak = work[p.fftSize + k];
    filt[p.fftSize + k] = hHd * gSmooth * wPeak;
  }
}
)glsl";
  }

  static std::vector<std::pair<std::string, std::string>> shaderSources() {
    return {
      {"fmhd_energy", energyShaderSource()},
      {"fmhd_ola", olaShaderSource()},
      {"fmhd_design", designShaderSource()},
    };
  }

  FmHdReferenceStage(Context& context, Buffer& raw, uint32_t samples, uint32_t sampleRateHz,
                     const FmHdReferenceConfig& cfg, uint32_t srcOffset = 0u,
                     std::shared_ptr<Buffer> sharedAmbiguityOut = {},
                     Buffer* externalAmbiguityOut = nullptr)
      : config_(cfg), raw_(&raw), samples_(samples), srcOffset_(srcOffset) {
    if (!samples || !sampleRateHz)
      throw std::invalid_argument("FM/HD GPU reference stage requires positive samples and sampleRateHz");
    const uint32_t L = cfg.blockFftSize;
    if (L < 1024u || L > 16384u || (L & (L - 1u)) != 0u)
      throw std::invalid_argument("FM/HD GPU reference blockFftSize must be power of 2 in [1024, 16384]");
    if (!std::isfinite(cfg.analogPassbandHz) || cfg.analogPassbandHz <= 0.0 ||
        !std::isfinite(cfg.analogStopbandHz) || cfg.analogStopbandHz <= cfg.analogPassbandHz ||
        !std::isfinite(cfg.softFloorRatio) || cfg.softFloorRatio < 0.001 || cfg.softFloorRatio > 0.5 ||
        !std::isfinite(cfg.maxHdBoostDb) || cfg.maxHdBoostDb < 0.0 || cfg.maxHdBoostDb > 12.0 ||
        !std::isfinite(cfg.hdMinSnrDb) || cfg.hdMinSnrDb < 0.0 || cfg.hdMinSnrDb > 40.0 ||
        !std::isfinite(cfg.hdFlatnessMin) || cfg.hdFlatnessMin < 0.0 || cfg.hdFlatnessMin > 1.0 ||
        !std::isfinite(cfg.hdLocalMedianBandwidthHz) || cfg.hdLocalMedianBandwidthHz <= 0.0 ||
        !std::isfinite(cfg.hdPeakRegularization) || cfg.hdPeakRegularization < 0.0)
      throw std::invalid_argument("FM/HD GPU reference configuration parameters invalid");
    if (raw.bytes < (uint64_t(srcOffset) + uint64_t(samples)) * 16ull || &raw.context != &context)
      throw std::invalid_argument("FM/HD GPU reference input buffer invalid");
    if (!cfg.remodulateReferenceForEca && srcOffset != 0u)
      throw std::invalid_argument("FM/HD GPU passthrough clutter reference requires zero srcOffset");

    const double fs = double(sampleRateHz);
    bypassSplit_ = (!cfg.hdEnabled && fs <= 220000.0);
    const double fStop = std::min(cfg.analogStopbandHz, 0.48 * fs);
    const double fPass = std::min(cfg.analogPassbandHz, std::max(1000.0, fStop - 5000.0));
    hdPossible_ = !bypassSplit_ && cfg.hdEnabled && (fs >= 400000.0) && (fs > 2.0 * fStop);

    fftSize_ = L;
    hop_ = L / 2u;
    margin_ = L / 4u;
    psdBlocks_ = (samples >= L) ? (1u + (samples - L) / hop_) : 1u;
    olaTiles_ = (samples + hop_ - 1u) / hop_;
    chunkBlocks_ = std::max<uint32_t>(1u, std::min<uint32_t>(32u, std::max(psdBlocks_, olaTiles_)));
    energyGroups_ = std::max<uint32_t>(1u, std::min<uint32_t>(256u, (samples + 127u) / 128u));

    const auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const uint64_t outBytes = uint64_t(samples) * 16ull;
    if (externalAmbiguityOut && externalAmbiguityOut->bytes >= outBytes &&
        &externalAmbiguityOut->context == &context) {
      ambiguityOut_ = externalAmbiguityOut;
    } else if (sharedAmbiguityOut && sharedAmbiguityOut->bytes >= outBytes &&
               &sharedAmbiguityOut->context == &context) {
      ambigOwned_ = std::move(sharedAmbiguityOut);
      ambiguityOut_ = ambigOwned_.get();
    } else {
      ambigOwned_ = std::make_shared<Buffer>(context, outBytes, local);
      ambiguityOut_ = ambigOwned_.get();
    }

    if (cfg.remodulateReferenceForEca) {
      clutterOwned_ = std::make_unique<Buffer>(context, outBytes, local);
      clutterOut_ = clutterOwned_.get();
    } else {
      clutterOut_ = raw_;
    }

    normUBuf_ = std::make_unique<Buffer>(context, uint64_t(samples) * 8ull, local);
    analogF32Buf_ = std::make_unique<Buffer>(context, uint64_t(samples) * 8ull, local);
    hdF32Buf_ = std::make_unique<Buffer>(context, hdPossible_ ? uint64_t(samples) * 8ull : 16ull, local);
    ecaHdF32Buf_ = std::make_unique<Buffer>(
      context, (cfg.remodulateReferenceForEca && !bypassSplit_) ? uint64_t(samples) * 8ull : 16ull, local);
    scalarsBuf_ = std::make_unique<Buffer>(context, uint64_t(kScalarWords) * 4ull, local);
    energyPartials_ = std::make_unique<Buffer>(context, uint64_t(energyGroups_) * 32ull, local);

    const std::string eSrc = energyShaderSource();
    energyCafK_ = std::make_unique<Kernel>(
      context, eSrc.c_str(),
      std::vector<Buffer*>{raw_, normUBuf_.get(), analogF32Buf_.get(), hdF32Buf_.get(),
                           ambiguityOut_, energyPartials_.get(), scalarsBuf_.get()},
      sizeof(EnergyPush));

    if (cfg.remodulateReferenceForEca) {
      energyEcaK_ = std::make_unique<Kernel>(
        context, eSrc.c_str(),
        std::vector<Buffer*>{raw_, normUBuf_.get(), analogF32Buf_.get(), ecaHdF32Buf_.get(),
                             clutterOut_, energyPartials_.get(), scalarsBuf_.get()},
        sizeof(EnergyPush));
    }

    if (!bypassSplit_) {
      constexpr double kPi = 3.141592653589793238462643383279502884;
      const double dfHz = fs / double(L);
      const double transWidth = std::max(1.0, fStop - fPass);
      const uint32_t halfL = L / 2u;

      std::vector<float> filtersHost(3u * L, 0.0f); // [0..L)=H_a, [L..2L)=W_hd, [2L..3L)=H_hd
      std::vector<float> hannHost(L, 0.0f);
      std::vector<uint32_t> masksHost(L, 0u); // bit0=analog, bit1=gap, bit2=hi
      double hannPowSum = 0.0;
      for (uint32_t m = 0u; m < L; ++m) {
        const double w = 0.5 * (1.0 - std::cos(2.0 * kPi * double(m) / double(L)));
        hannHost[m] = float(w);
        hannPowSum += w * w;
      }
      psdNorm_ = float(1.0 / (double(psdBlocks_) * std::max(hannPowSum, 1e-30)));

      const double hiMaxHz = std::min(0.47 * fs, 240000.0);
      const bool useHiGuard = (fs >= 420000.0) && (hiMaxHz > 201000.0);
      analogBins_ = 0u;
      gapBins_ = 0u;
      hiBins_ = 0u;

      auto signedFreq = [&](uint32_t k) {
        const double sb = (k < halfL) ? double(k) : (double(k) - double(L));
        return sb * dfHz;
      };

      for (uint32_t k = 0u; k < L; ++k) {
        const double fAbs = std::abs(signedFreq(k));
        double ha = 0.0;
        if (fAbs <= fPass) ha = 1.0;
        else if (fAbs >= fStop) ha = 0.0;
        else ha = 0.5 * (1.0 + std::cos(kPi * (fAbs - fPass) / transWidth));
        filtersHost[k] = float(ha);
        filtersHost[L + k] = 0.0f;
        filtersHost[2u * L + k] = float(1.0 - ha);

        uint32_t mBits = 0u;
        if (fAbs <= fPass) { mBits |= 1u; ++analogBins_; }
        if (fAbs >= 100000.0 && fAbs <= 128000.0) { mBits |= 2u; ++gapBins_; }
        if (useHiGuard && fAbs >= 201000.0 && fAbs <= hiMaxHz) { mBits |= 4u; ++hiBins_; }
        masksHost[k] = mBits;
      }

      const double fEdgeMax = 0.47 * fs;
      const double fPx2Max = std::min(115189.0, fEdgeMax);
      const double fPx1Max = std::min(129000.0, fEdgeMax);
      const double fHdMax = std::min(198402.0, fEdgeMax);
      const std::array<std::pair<double, double>, 6> subFreqs{{
        {-fPx2Max, -101744.0},
        {-fPx1Max, -115553.0},
        {-fHdMax, -129361.0},
        {101744.0, fPx2Max},
        {115553.0, fPx1Max},
        {129361.0, fHdMax}
      }};
      std::array<uint32_t, 24> subMetaHost{};
      for (uint32_t sb = 0u; sb < 6u; ++sb) {
        uint32_t sLo = L, sHi = 0u, cnt = 0u;
        if (subFreqs[sb].second > subFreqs[sb].first) {
          for (uint32_t s = 0u; s < L; ++s) {
            const uint32_t k = (s + halfL) % L;
            const double fk = signedFreq(k);
            if (fk >= subFreqs[sb].first && fk <= subFreqs[sb].second) {
              if (s < sLo) sLo = s;
              if (s > sHi) sHi = s;
              ++cnt;
            }
          }
        }
        subMetaHost[sb * 4u + 0u] = sLo;
        subMetaHost[sb * 4u + 1u] = sHi;
        subMetaHost[sb * 4u + 2u] = cnt;
        subMetaHost[sb * 4u + 3u] = 0u;
      }

      smoothBins_ = uint32_t(std::llround(4000.0 / dfHz));
      smoothBins_ = std::clamp<uint32_t>(smoothBins_, 3u, std::max<uint32_t>(3u, L / 16u));
      if ((smoothBins_ & 1u) == 0u) ++smoothBins_;
      medRatio_ = float(cfg.hdLocalMedianBandwidthHz / dfHz);

      const uint64_t chunkBytes = uint64_t(chunkBlocks_) * L * 8ull;
      chunkBuf_ = std::make_unique<Buffer>(context, chunkBytes, local);
      chunkCopyBuf_ = std::make_unique<Buffer>(
        context, (hdPossible_ || cfg.remodulateReferenceForEca) ? chunkBytes : 16ull, local);
      hannBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 4ull, local);
      psdBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 4ull, local);
      filtersBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 12ull, local);
      masksBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 4ull, local);
      subMetaBuf_ = std::make_unique<Buffer>(context, 24ull * 4ull, local);
      workF32Buf_ = std::make_unique<Buffer>(context, uint64_t(L) * 8ull, local);

      const bool lut = ClutterPipeline::twiddleLut(context.candidate.properties.vendorID);
      chunkPlan_ = std::make_unique<Plan>(context, *chunkBuf_, L, chunkBlocks_, lut);

      const std::string oSrc = olaShaderSource();
      olaSplitAnalogK_ = std::make_unique<Kernel>(
        context, oSrc.c_str(),
        std::vector<Buffer*>{normUBuf_.get(), chunkBuf_.get(), chunkCopyBuf_.get(),
                             hannBuf_.get(), psdBuf_.get(), filtersBuf_.get(), analogF32Buf_.get()},
        sizeof(OlaPush));
      olaRefilterK_ = std::make_unique<Kernel>(
        context, oSrc.c_str(),
        std::vector<Buffer*>{analogF32Buf_.get(), chunkBuf_.get(), chunkCopyBuf_.get(),
                             hannBuf_.get(), psdBuf_.get(), filtersBuf_.get(), normUBuf_.get()},
        sizeof(OlaPush));
      if (hdPossible_) {
        olaHdK_ = std::make_unique<Kernel>(
          context, oSrc.c_str(),
          std::vector<Buffer*>{normUBuf_.get(), chunkBuf_.get(), chunkCopyBuf_.get(),
                               hannBuf_.get(), psdBuf_.get(), filtersBuf_.get(), hdF32Buf_.get()},
          sizeof(OlaPush));
        const std::string dSrc = designShaderSource();
        designK_ = std::make_unique<Kernel>(
          context, dSrc.c_str(),
          std::vector<Buffer*>{psdBuf_.get(), masksBuf_.get(), subMetaBuf_.get(),
                               filtersBuf_.get(), workF32Buf_.get(), scalarsBuf_.get()},
          sizeof(DesignPush));
      }
      if (cfg.remodulateReferenceForEca) {
        olaEcaHdK_ = std::make_unique<Kernel>(
          context, oSrc.c_str(),
          std::vector<Buffer*>{normUBuf_.get(), chunkBuf_.get(), chunkCopyBuf_.get(),
                               hannBuf_.get(), psdBuf_.get(), filtersBuf_.get(), ecaHdF32Buf_.get()},
          sizeof(OlaPush));
      }

      // Upload immutable filter/window/mask tables once at construction (staging for > 65536 B).
      auto uploadTable = [&](Buffer& dst, const void* data, uint64_t bytes) {
        constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        constexpr auto coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        CommandOwner init(context);
        init.allocate();
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(init.command, &bi), "FM/HD table upload");
        std::unique_ptr<Buffer> stage;
        if (bytes <= 65536ull) {
          vkCmdUpdateBuffer(init.command, dst.handle, 0, bytes, data);
        } else {
          stage = std::make_unique<Buffer>(context, bytes, host, coh);
          std::memcpy(stage->mapped, data, size_t(bytes));
          stage->flush(0, bytes);
          VkBufferCopy cp{0, 0, bytes};
          vkCmdCopyBuffer(init.command, stage->handle, dst.handle, 1, &cp);
        }
        barrier(init.command);
        check(vkEndCommandBuffer(init.command), "FM/HD table upload");
        submitAndWait(context, init.command, "FM/HD table upload");
      };
      uploadTable(*filtersBuf_, filtersHost.data(), uint64_t(filtersHost.size()) * 4ull);
      uploadTable(*hannBuf_, hannHost.data(), uint64_t(hannHost.size()) * 4ull);
      uploadTable(*masksBuf_, masksHost.data(), uint64_t(masksHost.size()) * 4ull);
      uploadTable(*subMetaBuf_, subMetaHost.data(), uint64_t(subMetaHost.size()) * 4ull);
    }
  }

  Buffer& clutterOutputBuffer() { return *clutterOut_; }
  Buffer& ambiguityOutputBuffer() { return *ambiguityOut_; }
  Buffer& scalarsBuffer() { return *scalarsBuf_; }

  static ScalarMetrics decodeScalars(const uint32_t* words, size_t count) {
    ScalarMetrics out{};
    if (!words || count < kScalarWords) return out;
    out.detailed = true;
    out.applied = (words[39] != 0u);
    if (!out.applied) return out;
    out.activeSubbandMask = static_cast<uint8_t>(words[14] & 0x3Fu);
    if (words[38] != 0u) {
      float varB = 0.0f, varA = 0.0f;
      std::memcpy(&varB, words + 30, sizeof(float));
      std::memcpy(&varA, words + 31, sizeof(float));
      if (std::isfinite(varB) && varB >= 0.0f) out.analogAmVarBefore = double(varB);
      if (std::isfinite(varA) && varA >= 0.0f) out.analogAmVarAfter = double(varA);
    }
    double peakSnr = -100.0;
    bool anySnr = false;
    for (uint32_t sb = 0u; sb < 6u; ++sb) {
      if ((out.activeSubbandMask & (1u << sb)) == 0u) continue;
      float snr = 0.0f;
      std::memcpy(&snr, words + 32u + sb, sizeof(float));
      if (std::isfinite(snr)) {
        peakSnr = anySnr ? std::max(peakSnr, double(snr)) : double(snr);
        anySnr = true;
      }
    }
    out.hdPeakSnrValid = anySnr;
    out.hdPeakSnrDb = anySnr ? peakSnr : 0.0;
    return out;
  }

  void append(VkCommandBuffer cb) {
    vkCmdFillBuffer(cb, scalarsBuf_->handle, 0, scalarsBuf_->bytes, 0);
    if (psdBuf_) vkCmdFillBuffer(cb, psdBuf_->handle, 0, psdBuf_->bytes, 0);
    barrier(cb);

    const uint32_t softBits = f32Bits(float(config_.softFloorRatio));

    // 1. Input FP64 energy + finiteness check & scale-normalization to normU (RMS == 1.0).
    energyCafK_->appendWide(cb, EnergyPush{energyGroups_ * 128u, 0u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, energyGroups_ * 128u);
    computeBarrier(cb);
    energyCafK_->appendWide(cb, EnergyPush{128u, 1u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, 128u);
    computeBarrier(cb);
    energyCafK_->appendWide(cb, EnergyPush{samples_, 2u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, samples_);
    computeBarrier(cb);

    if (bypassSplit_) {
      // Direct soft-limiter fast path (!hdEnabled && fs <= 220 kHz).
      energyCafK_->appendWide(cb, EnergyPush{energyGroups_ * 128u, 9u, samples_, srcOffset_, energyGroups_, softBits, 4u, 0u}, energyGroups_ * 128u);
      computeBarrier(cb);
      energyCafK_->appendWide(cb, EnergyPush{128u, 10u, samples_, srcOffset_, energyGroups_, softBits, 4u, 0u}, 128u);
      computeBarrier(cb);
      energyCafK_->appendWide(cb, EnergyPush{samples_, 5u, samples_, srcOffset_, energyGroups_, softBits, 4u, 0u}, samples_);
      computeBarrier(cb);
      appendFinalScale(cb, *energyCafK_, 4u);
      if (config_.remodulateReferenceForEca) {
        appendFinalScale(cb, *energyEcaK_, 6u); // bit2=bypass, bit1=isEca (preserves CAF sc[39])
      }
      return;
    }

    const uint32_t invLBits = f32Bits(1.0f / float(fftSize_));

    // 2. Optional Hann-windowed Welch PSD + 6-subband HD filter design.
    if (hdPossible_) {
      const uint32_t psdNormBits = f32Bits(psdNorm_);
      for (uint32_t b0 = 0u; b0 < psdBlocks_; b0 += chunkBlocks_) {
        const uint32_t cnt = std::min(chunkBlocks_, psdBlocks_ - b0);
        const uint32_t packCount = chunkBlocks_ * fftSize_;
        olaSplitAnalogK_->appendWide(cb, OlaPush{packCount, 0u, samples_, fftSize_, hop_, margin_, b0, cnt, srcOffset_, 0u, 0u, 0u}, packCount);
        computeBarrier(cb);
        chunkPlan_->append(cb, -1);
        computeBarrier(cb);
        olaSplitAnalogK_->appendWide(cb, OlaPush{fftSize_, 1u, samples_, fftSize_, hop_, margin_, b0, cnt, srcOffset_, 0u, psdNormBits, 0u}, fftSize_);
        computeBarrier(cb);
      }

      const uint32_t maxBoostBits = f32Bits(float(std::pow(10.0, config_.maxHdBoostDb / 20.0)));
      const uint32_t minSnrBits = f32Bits(float(config_.hdMinSnrDb));
      const uint32_t minFlatBits = f32Bits(float(config_.hdFlatnessMin));
      const uint32_t peakRegBits = f32Bits(float(std::max(1e-6, config_.hdPeakRegularization)));
      const uint32_t medRatioBits = f32Bits(medRatio_);
      auto makeDesign = [&](uint32_t count, uint32_t mode) {
        return DesignPush{count, mode, fftSize_, analogBins_, gapBins_, hiBins_, smoothBins_,
                          maxBoostBits, minSnrBits, minFlatBits, peakRegBits, medRatioBits};
      };
      designK_->appendWide(cb, makeDesign(128u, 0u), 128u);
      computeBarrier(cb);
      designK_->appendWide(cb, makeDesign(6u * 128u, 1u), 6u * 128u);
      computeBarrier(cb);
      designK_->appendWide(cb, makeDesign(fftSize_, 2u), fftSize_);
      computeBarrier(cb);
      designK_->appendWide(cb, makeDesign(fftSize_, 3u), fftSize_);
      computeBarrier(cb);
    }

    // 3. Pass 1: Shared forward FFT overlap-save split of normU into analogF32 (+ hdF32 + ecaHdF32).
    const bool needCopy = hdPossible_ || config_.remodulateReferenceForEca;
    for (uint32_t t0 = 0u; t0 < olaTiles_; t0 += chunkBlocks_) {
      const uint32_t cnt = std::min(chunkBlocks_, olaTiles_ - t0);
      const uint32_t packCount = chunkBlocks_ * fftSize_;
      const uint32_t activeBins = cnt * fftSize_;
      const uint32_t extCount = cnt * hop_;

      olaSplitAnalogK_->appendWide(cb, OlaPush{packCount, 2u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 0u, 0u, 0u}, packCount);
      computeBarrier(cb);
      chunkPlan_->append(cb, -1);
      computeBarrier(cb);

      if (needCopy) {
        olaSplitAnalogK_->appendWide(cb, OlaPush{activeBins, 3u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 0u, 0u, 0u}, activeBins);
        computeBarrier(cb);
      }

      // Analog branch: U * H_a -> IFFT -> analogF32
      olaSplitAnalogK_->appendWide(cb, OlaPush{activeBins, 4u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 0u, invLBits, 0u}, activeBins);
      computeBarrier(cb);
      chunkPlan_->append(cb, 1);
      computeBarrier(cb);
      olaSplitAnalogK_->appendWide(cb, OlaPush{extCount, 5u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 0u, 0u, 0u}, extCount);
      computeBarrier(cb);

      // CAF HD branch: U_copy * W_hd -> IFFT -> hdF32
      if (hdPossible_) {
        olaHdK_->appendWide(cb, OlaPush{activeBins, 4u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 1u, invLBits, 1u}, activeBins);
        computeBarrier(cb);
        chunkPlan_->append(cb, 1);
        computeBarrier(cb);
        olaHdK_->appendWide(cb, OlaPush{extCount, 5u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 1u, 0u, 0u}, extCount);
        computeBarrier(cb);
      }

      // Optional ECA unboosted linear HD branch: U_copy * H_hd -> IFFT -> ecaHdF32
      if (config_.remodulateReferenceForEca) {
        olaEcaHdK_->appendWide(cb, OlaPush{activeBins, 4u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 2u, invLBits, 1u}, activeBins);
        computeBarrier(cb);
        chunkPlan_->append(cb, 1);
        computeBarrier(cb);
        olaEcaHdK_->appendWide(cb, OlaPush{extCount, 5u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 2u, 0u, 0u}, extCount);
        computeBarrier(cb);
      }
    }

    // 4. Compute analog RMS, envelope variance before/after limiter, and in-place soft limiter on analogF32.
    energyCafK_->appendWide(cb, EnergyPush{energyGroups_ * 128u, 3u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, energyGroups_ * 128u);
    computeBarrier(cb);
    energyCafK_->appendWide(cb, EnergyPush{128u, 4u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, 128u);
    computeBarrier(cb);
    energyCafK_->appendWide(cb, EnergyPush{energyGroups_ * 128u, 9u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, energyGroups_ * 128u);
    computeBarrier(cb);
    energyCafK_->appendWide(cb, EnergyPush{128u, 10u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, 128u);
    computeBarrier(cb);
    energyCafK_->appendWide(cb, EnergyPush{samples_, 5u, samples_, srcOffset_, energyGroups_, softBits, 0u, 0u}, samples_);
    computeBarrier(cb);

    // 5. Pass 2: Mandatory zero-phase re-filtering of limited analog core by H_a.
    //    Write re-filtered yFmLp into normUBuf_ first? No! analogF32 is read in chunks [t0..t0+cnt),
    //    so writing tile t0 back into analogF32 would overwrite the margin read by tile t0+cnt!
    //    Use normUBuf_ as the clean destination for yFmLp, then copy? Wait: normUBuf_ is NO LONGER
    //    NEEDED after Pass 1! We can write yFmLp straight into normUBuf_? Wait: energyCafK_ reads
    //    analogF32 in modes 6 and 8! So let's write Pass 2 into normUBuf_ via olaRefilterToNormK_
    //    OR simply copy normU -> analogF32? Even cleaner: swap src/dst so Pass 2 writes yFmLp
    //    into normUBuf_, and copy normUBuf_ -> analogF32 in 1 fast linear kernel (or bind normU
    //    in energy modes 6/8!). Let's check: normUBuf_ has exact size samples * 8 bytes!
    //    In fact, if olaRefilterK_ reads analogF32 and writes normUBuf_, and we have a 5-line
    //    copy or read normUBuf_ in modes 6/8 when !bypass, ZERO extra memory AND zero hazard!
    //    Wait — let's check our shader bindings above:
    //    - In energyShaderSource modes 6 & 8: currently reads analogF32!
    //    - Let's do: olaRefilterK_ reads analogF32 -> writes normUBuf_ (alias-free!), then
    //      olaCopyNormToAnalog_? No, even simpler: normU is ALREADY bound at binding 1 of energyCafK_!
    //      Wait: in bypass mode, mode 5 writes analogF32. If we copy normUBuf_ -> analogF32 via
    //      vkCmdCopyBuffer (zero shader, full memory bandwidth!), it's 1 line of Vulkan!
    for (uint32_t t0 = 0u; t0 < olaTiles_; t0 += chunkBlocks_) {
      const uint32_t cnt = std::min(chunkBlocks_, olaTiles_ - t0);
      const uint32_t packCount = chunkBlocks_ * fftSize_;
      const uint32_t activeBins = cnt * fftSize_;
      const uint32_t extCount = cnt * hop_;

      olaRefilterK_->appendWide(cb, OlaPush{packCount, 2u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 0u, 0u, 0u}, packCount);
      computeBarrier(cb);
      chunkPlan_->append(cb, -1);
      computeBarrier(cb);
      olaRefilterK_->appendWide(cb, OlaPush{activeBins, 4u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 0u, invLBits, 0u}, activeBins);
      computeBarrier(cb);
      chunkPlan_->append(cb, 1);
      computeBarrier(cb);
      olaRefilterK_->appendWide(cb, OlaPush{extCount, 5u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, 0u, 0u, 0u}, extCount);
      computeBarrier(cb);
    }
    // Transfer alias-free yFmLp from normUBuf_ into analogF32Buf_.
    barrier(cb);
    VkBufferCopy yCopy{0, 0, uint64_t(samples_) * 8ull};
    vkCmdCopyBuffer(cb, normUBuf_->handle, analogF32Buf_->handle, 1, &yCopy);
    barrier(cb);

    // 6. Final recombine + exact RMS restoration for cafRefOut (and optional ecaRefOut).
    appendFinalScale(cb, *energyCafK_, hdPossible_ ? 1u : 0u);
    if (config_.remodulateReferenceForEca) {
      appendFinalScale(cb, *energyEcaK_, 3u); // bit0=useHd, bit1=isEca (always add unboosted H_hd)
    }
  }

private:
  static uint32_t f32Bits(float v) {
    uint32_t u = 0u;
    std::memcpy(&u, &v, sizeof(u));
    return u;
  }

  void appendFinalScale(VkCommandBuffer cb, Kernel& energyK, uint32_t flags) {
    const uint32_t softBits = f32Bits(float(config_.softFloorRatio));
    energyK.appendWide(cb, EnergyPush{energyGroups_ * 128u, 6u, samples_, srcOffset_, energyGroups_, softBits, flags, 0u}, energyGroups_ * 128u);
    computeBarrier(cb);
    energyK.appendWide(cb, EnergyPush{128u, 7u, samples_, srcOffset_, energyGroups_, softBits, flags, 0u}, 128u);
    computeBarrier(cb);
    energyK.appendWide(cb, EnergyPush{samples_, 8u, samples_, srcOffset_, energyGroups_, softBits, flags, 0u}, samples_);
    computeBarrier(cb);
  }

  FmHdReferenceConfig config_{};
  Buffer* raw_ = nullptr;
  uint32_t samples_ = 0u;
  uint32_t srcOffset_ = 0u;
  bool bypassSplit_ = false;
  bool hdPossible_ = false;
  uint32_t fftSize_ = 0u;
  uint32_t hop_ = 0u;
  uint32_t margin_ = 0u;
  uint32_t psdBlocks_ = 0u;
  uint32_t olaTiles_ = 0u;
  uint32_t chunkBlocks_ = 0u;
  uint32_t energyGroups_ = 0u;
  uint32_t analogBins_ = 0u;
  uint32_t gapBins_ = 0u;
  uint32_t hiBins_ = 0u;
  uint32_t smoothBins_ = 0u;
  float psdNorm_ = 1.0f;
  float medRatio_ = 1.0f;

  std::shared_ptr<Buffer> ambigOwned_;
  std::unique_ptr<Buffer> clutterOwned_;
  Buffer* ambiguityOut_ = nullptr;
  Buffer* clutterOut_ = nullptr;

  std::unique_ptr<Buffer> normUBuf_, analogF32Buf_, hdF32Buf_, ecaHdF32Buf_;
  std::unique_ptr<Buffer> chunkBuf_, chunkCopyBuf_, hannBuf_, psdBuf_, filtersBuf_, masksBuf_, subMetaBuf_, workF32Buf_;
  std::unique_ptr<Buffer> scalarsBuf_, energyPartials_;
  std::unique_ptr<Plan> chunkPlan_;
  std::unique_ptr<Kernel> energyCafK_, energyEcaK_, olaSplitAnalogK_, olaRefilterK_, olaHdK_, olaEcaHdK_, designK_;
};
