#pragma once
// Native 100% GPU-resident ATSC 3.0 / OFDM Reference Channel Conditioner.
// Included inside namespace blah2::(anon)::gpu_reference from GpuReferenceSpectrum.private.h.
// Zero GPU->CPU readbacks and zero extra queue submits per CPI.
// Exact formula parity with src/process/conditioning/OfdmReferenceConditioner.h:
//   - Pass 1: 50%-overlapping unwindowed block Welch PSD & input RMS energy.
//   - Pass 2: Local-median peak attenuation W_peak(f) <= 1.0 + 6-iteration
//     Gerchberg-Papoulis band-limited causal minimum-phase cepstral multipath
//     equalization over quefrencies [minQ, maxQ] with gain cap <= maxSpectralBoostDb.
//   - Pass 3: Centered 50% overlap-save linear filtering + RMS energy restoration
//     (fail-closed passthrough on zero/non-finite energy).

class OfdmReferenceStage {
public:
  struct EnergyPush {
    uint32_t count, mode, samples, srcOffset, groups, unused0, unused1, unused2;
  };
  struct OlaPush {
    uint32_t count, mode, samples, fftSize, hop, margin, firstBlock, blockCount;
    uint32_t srcOffset, filterSelect, invScaleBits, unused;
  };
  struct DesignPush {
    uint32_t count, mode, fftSize, inBandCount, medWin, halfWin, minQ, maxQ;
    uint32_t hasMpBand, lambdaCafBits, ecaAlphaBits, maxBoostBits;
  };

  static std::string energyShaderSource() {
    return std::string("#version 450\n") + float_float::glsl + R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Raw { uvec4 raw[]; };
layout(binding=1) buffer Out { uvec4 outBuf[]; };
layout(binding=2) buffer Partials { vec4 partials[]; };
layout(binding=3) buffer Scalars { uint sc[]; };
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint samples;
  uint srcOffset;
  uint groups;
  uint unused0;
  uint unused1;
  uint unused2;
} p;
shared vec2 shE[128];
shared uint shBad;
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
void main() {
  uint lid = gl_LocalInvocationID.x;
  uint wg = gl_WorkGroupID.x + gl_WorkGroupID.y * gl_NumWorkGroups.x;
  if (p.mode == 0u) {
    if (wg >= p.groups) return;
    if (lid == 0u) shBad = 0u;
    memoryBarrierShared(); barrier();
    uint stride = p.groups * 128u;
    vec2 acc = vec2(0.0);
    uint localBad = 0u;
    for (uint i = wg * 128u + lid; i < p.samples; i += stride) {
      uvec4 b = raw[p.srcOffset + i];
      if (!f64_bits_finite(b.xy) || !f64_bits_finite(b.zw)) {
        localBad = 1u;
      } else {
        vec2 rx = ff_from_f64_bits(b.xy);
        vec2 ry = ff_from_f64_bits(b.zw);
        acc = ff_add_sloppy(acc, ff_add_sloppy(ff_mul(rx, rx), ff_mul(ry, ry)));
      }
    }
    shE[lid] = acc;
    if (localBad != 0u) atomicOr(shBad, 1u);
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shE[lid] = ff_add_sloppy(shE[lid], shE[lid + s]);
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      partials[wg] = vec4(shE[0].x, shE[0].y, uintBitsToFloat(shBad), 0.0);
    }
    return;
  }
  if (p.mode == 1u) {
    if (wg != 0u) return;
    if (lid == 0u) shBad = 0u;
    memoryBarrierShared(); barrier();
    vec2 acc = vec2(0.0);
    uint localBad = 0u;
    for (uint g = lid; g < p.groups; g += 128u) {
      vec4 v = partials[g];
      acc = ff_add(acc, v.xy);
      if (floatBitsToUint(v.z) != 0u) localBad = 1u;
    }
    shE[lid] = acc;
    if (localBad != 0u) atomicOr(shBad, 1u);
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shE[lid] = ff_add(shE[lid], shE[lid + s]);
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec2 tot = shE[0];
      bool ok = (shBad == 0u) && ff_finite(tot) && (tot.x > 0.0);
      sc[0] = floatBitsToUint(tot.x);
      sc[1] = floatBitsToUint(tot.y);
      sc[2] = ok ? 1u : 0u;
    }
    return;
  }
  if (p.mode == 2u) {
    if (wg >= p.groups) return;
    if (lid == 0u) shBad = 0u;
    memoryBarrierShared(); barrier();
    uint stride = p.groups * 128u;
    vec2 acc = vec2(0.0);
    uint localBad = 0u;
    for (uint i = wg * 128u + lid; i < p.samples; i += stride) {
      uvec4 b = outBuf[i];
      vec2 v = vec2(uintBitsToFloat(b.x), uintBitsToFloat(b.y));
      if (any(isnan(v)) || any(isinf(v))) {
        localBad = 1u;
      } else {
        acc = ff_add_sloppy(acc, ff_norm2_f32(v));
      }
    }
    shE[lid] = acc;
    if (localBad != 0u) atomicOr(shBad, 1u);
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shE[lid] = ff_add_sloppy(shE[lid], shE[lid + s]);
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      partials[wg] = vec4(shE[0].x, shE[0].y, uintBitsToFloat(shBad), 0.0);
    }
    return;
  }
  if (p.mode == 3u) {
    if (wg != 0u) return;
    if (lid == 0u) shBad = 0u;
    memoryBarrierShared(); barrier();
    vec2 acc = vec2(0.0);
    uint localBad = 0u;
    for (uint g = lid; g < p.groups; g += 128u) {
      vec4 v = partials[g];
      acc = ff_add(acc, v.xy);
      if (floatBitsToUint(v.z) != 0u) localBad = 1u;
    }
    shE[lid] = acc;
    if (localBad != 0u) atomicOr(shBad, 1u);
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shE[lid] = ff_add(shE[lid], shE[lid + s]);
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      vec2 outE = shE[0];
      vec2 inE = vec2(uintBitsToFloat(sc[0]), uintBitsToFloat(sc[1]));
      uint inValid = sc[2];
      float meanPsd = uintBitsToFloat(sc[3]);
      bool ok = (inValid != 0u) && (shBad == 0u) &&
        !isnan(meanPsd) && !isinf(meanPsd) && (meanPsd > 0.0) &&
        ff_finite(outE) && (outE.x > 0.0);
      vec2 scaleFf = ok ? ff_sqrt(ff_div(inE, outE)) : vec2(1.0, 0.0);
      if (!ff_finite(scaleFf) || !(scaleFf.x > 0.0)) ok = false;
      sc[6] = floatBitsToUint(outE.x);
      sc[7] = floatBitsToUint(outE.y);
      sc[8] = floatBitsToUint(scaleFf.x);
      sc[9] = ok ? 1u : 0u;
      sc[10] = floatBitsToUint(scaleFf.y);
    }
    return;
  }
  if (p.mode == 4u) {
    uint i = indexOf();
    if (i >= p.samples) return;
    if (sc[9] == 0u) {
      outBuf[i] = raw[p.srcOffset + i];
      return;
    }
    uvec4 b = outBuf[i];
    vec2 v = vec2(uintBitsToFloat(b.x), uintBitsToFloat(b.y));
    vec2 s = vec2(uintBitsToFloat(sc[8]), uintBitsToFloat(sc[10]));
    vec2 rx = ff_mul_f32(s, v.x);
    vec2 ry = ff_mul_f32(s, v.y);
    outBuf[i] = uvec4(f64_bits_from_ff(rx), f64_bits_from_ff(ry));
  }
}
)glsl";
  }

  static std::string olaShaderSource() {
    return std::string("#version 450\n") + float_float::bitsGlsl + R"glsl(
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Raw { uvec4 raw[]; };
layout(binding=1) buffer Chunk { vec2 chunk[]; };
layout(binding=2) buffer Psd { float psd[]; };
layout(binding=3) readonly buffer Filters { vec2 filt[]; };
layout(binding=4) writeonly buffer Out { uvec4 outBuf[]; };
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
  uint invScaleBits;
  uint unused;
} p;
uint indexOf() { return gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 128u; }
vec2 readRawF32(uint idx) {
  uvec4 b = raw[p.srcOffset + idx];
  return vec2(f32_from_f64_bits(b.xy), f32_from_f64_bits(b.zw));
}
void main() {
  uint i = indexOf();
  if (i >= p.count) return;
  if (p.mode == 0u) {
    // Pack unwindowed 50%-overlapping PSD blocks (zero-pad if samples < fftSize).
    uint b = i / p.fftSize;
    uint m = i - b * p.fftSize;
    if (b < p.blockCount) {
      uint idx = (p.firstBlock + b) * p.hop + m;
      chunk[i] = (idx < p.samples) ? readRawF32(idx) : vec2(0.0);
    } else {
      chunk[i] = vec2(0.0);
    }
    return;
  }
  if (p.mode == 1u) {
    // Accumulate |X[b, k]|^2 * (1 / psdBlocks) into psd[k].
    uint k = i;
    float sum = 0.0;
    for (uint b = 0u; b < p.blockCount; ++b) {
      vec2 x = chunk[b * p.fftSize + k];
      float pwr = dot(x, x);
      if (!isnan(pwr) && !isinf(pwr) && pwr > 0.0) sum += pwr;
    }
    float invBlocks = uintBitsToFloat(p.invScaleBits);
    float next = psd[k] + sum * invBlocks;
    psd[k] = (!isnan(next) && !isinf(next) && next > 0.0) ? next : 0.0;
    return;
  }
  if (p.mode == 2u) {
    // Pack centered 50% overlap-save input blocks [outStart - margin .. outStart - margin + fftSize).
    uint b = i / p.fftSize;
    uint m = i - b * p.fftSize;
    if (b < p.blockCount) {
      int outStart = int((p.firstBlock + b) * p.hop);
      int idx = outStart - int(p.margin) + int(m);
      chunk[i] = (idx >= 0 && idx < int(p.samples)) ? readRawF32(uint(idx)) : vec2(0.0);
    } else {
      chunk[i] = vec2(0.0);
    }
    return;
  }
  if (p.mode == 3u) {
    // Multiply block FFT spectrum by filter[k] * (1 / fftSize).
    uint k = i & (p.fftSize - 1u);
    vec2 w = filt[p.filterSelect * p.fftSize + k] * uintBitsToFloat(p.invScaleBits);
    vec2 x = chunk[i];
    chunk[i] = vec2(x.x * w.x - x.y * w.y, x.x * w.y + x.y * w.x);
    return;
  }
  if (p.mode == 4u) {
    // Extract alias-free middle hop samples [margin .. margin + hop) as temp FP32 in outBuf.xy.
    uint b = i / p.hop;
    uint m = i - b * p.hop;
    uint outIdx = (p.firstBlock + b) * p.hop + m;
    if (outIdx < p.samples) {
      vec2 v = chunk[b * p.fftSize + p.margin + m];
      outBuf[outIdx] = uvec4(floatBitsToUint(v.x), floatBitsToUint(v.y), 0u, 0u);
    }
  }
}
)glsl";
  }

  static std::string designShaderSource() {
    return R"glsl(#version 450
layout(local_size_x=128) in;
layout(binding=0) readonly buffer Psd { float psd[]; };
layout(binding=1) buffer MedPsd { float medPsd[]; };
layout(binding=2) buffer AuxF32 { float auxF32[]; };
layout(binding=3) buffer Fft1 { vec2 fft1[]; };
layout(binding=4) buffer Filters { vec2 filt[]; };
layout(binding=5) readonly buffer InBand { uint inBand[]; };
layout(binding=6) buffer Scalars { uint sc[]; };
layout(push_constant) uniform P {
  uint count;
  uint mode;
  uint fftSize;
  uint inBandCount;
  uint medWin;
  uint halfWin;
  uint minQ;
  uint maxQ;
  uint hasMpBand;
  uint lambdaCafBits;
  uint ecaAlphaBits;
  uint maxBoostBits;
} p;
shared float shSum[128];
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
  if (p.mode == 0u) {
    // Mean in-band PSD -> sc[3].
    if (wg != 0u) return;
    float sum = 0.0;
    for (uint k = lid; k < p.fftSize; k += 128u) {
      if (inBand[k] != 0u) sum += psd[k];
    }
    shSum[lid] = sum;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shSum[lid] += shSum[lid + s];
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      float mean = (p.inBandCount > 0u) ? (shSum[0] / float(p.inBandCount)) : 0.0;
      sc[3] = floatBitsToUint((!isnan(mean) && !isinf(mean) && mean > 0.0) ? mean : 0.0);
    }
    return;
  }
  if (p.mode == 1u) {
    // Exact local-median PSD in baseband shifted order + non-amplifying peakAtten[k] <= 1.0.
    uint s = indexOf();
    if (s >= p.fftSize) return;
    uint halfL = p.fftSize >> 1u;
    uint mask = p.fftSize - 1u;
    uint lo = 0u, hi = 0x7f7fffffu;
    for (uint iter = 0u; iter < 31u; ++iter) {
      uint mid = lo + ((hi - lo) >> 1u);
      uint countLe = 0u;
      for (uint w = 0u; w < p.medWin; ++w) {
        int idx = clamp(int(s) + int(w) - int(p.halfWin), 0, int(p.fftSize) - 1);
        float val = psd[(uint(idx) + halfL) & mask];
        if (posFloatOrderBits(val) <= mid) ++countLe;
      }
      if (countLe > p.halfWin) hi = mid;
      else lo = mid + 1u;
    }
    uint k = (s + halfL) & mask;
    float pm = uintBitsToFloat(lo);
    medPsd[k] = pm;
    float meanPsd = uintBitsToFloat(sc[3]);
    float pVal = psd[k];
    float lam = uintBitsToFloat(p.lambdaCafBits);
    float eps = 1e-12 * meanPsd;
    float ratio = (meanPsd > 0.0) ? (((1.0 + lam) * pm + eps) / (pVal + lam * pm + eps)) : 1.0;
    auxF32[k] = clamp(ratio, 0.0, 1.0);
    return;
  }
  if (p.mode == 2u) {
    // Mean in-band localMedPsd -> sc[4].
    if (wg != 0u) return;
    float sum = 0.0;
    for (uint k = lid; k < p.fftSize; k += 128u) {
      if (inBand[k] != 0u) sum += medPsd[k];
    }
    shSum[lid] = sum;
    memoryBarrierShared(); barrier();
    for (uint s = 64u; s > 0u; s >>= 1u) {
      if (lid < s) shSum[lid] += shSum[lid + s];
      memoryBarrierShared(); barrier();
    }
    if (lid == 0u) {
      float mean = (p.inBandCount > 0u) ? (shSum[0] / float(p.inBandCount)) : 0.0;
      sc[4] = floatBitsToUint(max((!isnan(mean) && !isinf(mean)) ? mean : 0.0, 1e-30));
    }
    return;
  }
  if (p.mode == 3u) {
    // Initialize measuredLogMag (auxF32[L + k]) and fft1[k] for Gerchberg-Papoulis iterations.
    uint k = indexOf();
    if (k >= p.fftSize) return;
    float meanMed = max(uintBitsToFloat(sc[4]), 1e-30);
    float psdFloor = 1e-4 * meanMed;
    float lm = (inBand[k] != 0u) ? (0.5 * log((medPsd[k] + psdFloor) / meanMed)) : 0.0;
    auxF32[p.fftSize + k] = lm;
    fft1[k] = vec2(lm, 0.0);
    return;
  }
  if (p.mode == 4u) {
    // Gerchberg-Papoulis cepstrum lifter: keep [0..maxQ] and [L-maxQ..L-1], scale by 1/L.
    uint q = indexOf();
    if (q >= p.fftSize) return;
    bool keep = (q <= p.maxQ) || (q >= p.fftSize - p.maxQ);
    fft1[q] = keep ? (fft1[q] * (1.0 / float(p.fftSize))) : vec2(0.0);
    return;
  }
  if (p.mode == 5u) {
    // Gerchberg-Papoulis passband projection: re-impose measuredLogMag in-band, keep real out-of-band.
    uint k = indexOf();
    if (k >= p.fftSize) return;
    float val = (inBand[k] != 0u) ? auxF32[p.fftSize + k] : fft1[k].x;
    fft1[k] = vec2(val, 0.0);
    return;
  }
  if (p.mode == 6u) {
    // Final causal minimum-phase complex cepstrum on discrete multipath delays [minQ..maxQ], scaled by 2/L.
    uint q = indexOf();
    if (q >= p.fftSize) return;
    bool keep = (q >= p.minQ) && (q <= p.maxQ);
    fft1[q] = keep ? (fft1[q] * (2.0 / float(p.fftSize))) : vec2(0.0);
    return;
  }
  if (p.mode == 7u) {
    // Compute hMp[k] (filt[2*L + k]) and strictly causal W_eca[k] (filt[L + k]) from Z_mp[k] = fft1[k].
    uint k = indexOf();
    if (k >= p.fftSize) return;
    vec2 z = fft1[k];
    float zRe = clamp(z.x, -6.0, 6.0);
    float zIm = z.y;
    float hExp = exp(zRe);
    filt[2u * p.fftSize + k] = vec2(hExp * cos(zIm), hExp * sin(zIm));
    float alpha = uintBitsToFloat(p.ecaAlphaBits);
    float wRe = clamp(-alpha * zRe, -6.0, 6.0);
    float wIm = -alpha * zIm;
    float wExp = exp(wRe);
    filt[p.fftSize + k] = vec2(wExp * cos(wIm), wExp * sin(wIm));
    return;
  }
  if (p.mode == 8u) {
    // Exact in-band median of |hMp[k]| via 31-step IEEE-754 bit-order binary search -> sc[5].
    if (wg != 0u) return;
    uint target = p.inBandCount >> 1u;
    uint lo = 0u, hi = 0x7f7fffffu;
    for (uint iter = 0u; iter < 31u; ++iter) {
      uint mid = lo + ((hi - lo) >> 1u);
      uint localLe = 0u;
      for (uint k = lid; k < p.fftSize; k += 128u) {
        if (inBand[k] != 0u) {
          float mag = length(filt[2u * p.fftSize + k]);
          if (posFloatOrderBits(mag) <= mid) ++localLe;
        }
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
    if (lid == 0u) {
      sc[5] = floatBitsToUint(max(uintBitsToFloat(lo), 1e-12));
    }
    return;
  }
  if (p.mode == 9u) {
    // Final gain-capped W_caf[k] (filt[k]) and fallback W_eca[k] when !hasMpBand.
    uint k = indexOf();
    if (k >= p.fftSize) return;
    float peak = auxF32[k];
    if (p.hasMpBand == 0u) {
      filt[k] = vec2(peak, 0.0);
      filt[p.fftSize + k] = vec2(1.0, 0.0);
      return;
    }
    float invMedH = 1.0 / max(uintBitsToFloat(sc[5]), 1e-12);
    vec2 h = filt[2u * p.fftSize + k] * invMedH;
    float hMag = length(h);
    float lam = uintBitsToFloat(p.lambdaCafBits);
    float maxBoost = uintBitsToFloat(p.maxBoostBits);
    float regGain = hMag / (hMag * hMag + lam);
    float capped = min(maxBoost, regGain);
    vec2 wMp = (hMag > 1e-12) ? (vec2(h.x, -h.y) * (capped / hMag)) : vec2(0.0);
    filt[k] = wMp * peak;
  }
}
)glsl";
  }

  static std::vector<std::pair<std::string, std::string>> shaderSources() {
    return {
      {"ofdm_energy", energyShaderSource()},
      {"ofdm_ola", olaShaderSource()},
      {"ofdm_design", designShaderSource()},
    };
  }

  OfdmReferenceStage(Context& context, Buffer& raw, uint32_t samples, uint32_t sampleRateHz,
                     const OfdmReferenceConfig& cfg, uint32_t srcOffset = 0u,
                     std::shared_ptr<Buffer> sharedAmbiguityOut = {},
                     Buffer* externalAmbiguityOut = nullptr)
      : config_(cfg), raw_(&raw), samples_(samples), srcOffset_(srcOffset) {
    if (!samples || !sampleRateHz)
      throw std::invalid_argument("OFDM GPU reference stage requires positive samples and sampleRateHz");
    const uint32_t L = cfg.blockFftSize;
    if (L < 64u || L > 16384u || (L & (L - 1u)) != 0u)
      throw std::invalid_argument("OFDM GPU reference blockFftSize must be power of 2 in [64, 16384]");
    if (!std::isfinite(cfg.occupiedBandwidthHz) || cfg.occupiedBandwidthHz <= 0.0 ||
        !std::isfinite(cfg.reciprocalRegularization) || cfg.reciprocalRegularization < 0.0 ||
        !std::isfinite(cfg.ecaDeconvRegularization) || cfg.ecaDeconvRegularization < 0.0 ||
        !std::isfinite(cfg.maxSpectralBoostDb) || cfg.maxSpectralBoostDb < 0.0 ||
        !std::isfinite(cfg.localMedianBandwidthHz) || cfg.localMedianBandwidthHz <= 0.0)
      throw std::invalid_argument("OFDM GPU reference configuration parameters invalid");
    if (raw.bytes < (uint64_t(srcOffset) + uint64_t(samples)) * 16ull || &raw.context != &context)
      throw std::invalid_argument("OFDM GPU reference input buffer invalid");
    if (!cfg.equalizeReferenceForEca && srcOffset != 0u)
      throw std::invalid_argument("OFDM GPU passthrough clutter reference requires zero srcOffset");

    fftSize_ = L;
    hop_ = L / 2u;
    margin_ = L / 4u;
    psdBlocks_ = (samples >= L) ? (1u + (samples - L) / hop_) : 1u;
    olaTiles_ = (samples + hop_ - 1u) / hop_;
    chunkBlocks_ = std::max<uint32_t>(1u, std::min<uint32_t>(32u, std::max(psdBlocks_, olaTiles_)));
    energyGroups_ = std::max<uint32_t>(1u, std::min<uint32_t>(256u, (samples + 127u) / 128u));

    // Exact passband mask matching CPU OfdmReferenceConditioner.h.
    const double fs = double(sampleRateHz);
    const double halfBw = 0.5 * std::min(cfg.occupiedBandwidthHz, fs);
    const double dfHz = fs / double(L);
    std::vector<uint32_t> inBandHost(L, 0u);
    inBandCount_ = 0u;
    for (uint32_t k = 0u; k < L; ++k) {
      const double signedBin = (k <= L / 2u) ? double(k) : (double(k) - double(L));
      if (std::abs(signedBin) * dfHz <= halfBw) {
        inBandHost[k] = 1u;
        ++inBandCount_;
      }
    }

    medWin_ = uint32_t(std::llround(cfg.localMedianBandwidthHz / dfHz));
    medWin_ = std::clamp<uint32_t>(medWin_, 11u, std::max<uint32_t>(11u, L / 8u));
    if ((medWin_ & 1u) == 0u) ++medWin_;
    halfWin_ = medWin_ / 2u;

    maxQ_ = std::min<uint32_t>(cfg.maxMultipathDelayBins, (L / 2u) - 1u);
    minQ_ = std::max<uint32_t>(1u, cfg.minMultipathDelayBins);
    hasDiscreteMpBand_ = (inBandCount_ > 0u) && (maxQ_ >= minQ_);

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

    if (cfg.equalizeReferenceForEca) {
      clutterOwned_ = std::make_unique<Buffer>(context, outBytes, local);
      clutterOut_ = clutterOwned_.get();
    } else {
      clutterOut_ = raw_;
    }

    chunkBuf_ = std::make_unique<Buffer>(context, uint64_t(chunkBlocks_) * L * 8ull, local);
    fft1Buf_ = std::make_unique<Buffer>(context, uint64_t(L) * 8ull, local);
    psdBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 4ull, local);
    medPsdBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 4ull, local);
    auxF32Buf_ = std::make_unique<Buffer>(context, uint64_t(L) * 8ull, local);
    filtersBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 24ull, local);
    inBandBuf_ = std::make_unique<Buffer>(context, uint64_t(L) * 4ull, local);
    scalarsBuf_ = std::make_unique<Buffer>(context, 32ull * 4ull, local);
    energyPartials_ = std::make_unique<Buffer>(context, uint64_t(energyGroups_) * 16ull, local);

    const bool lut = ClutterPipeline::twiddleLut(context.candidate.properties.vendorID);
    chunkPlan_ = std::make_unique<Plan>(context, *chunkBuf_, L, chunkBlocks_, lut);
    if (hasDiscreteMpBand_) {
      singlePlan_ = std::make_unique<Plan>(context, *fft1Buf_, L, 1u, lut);
    }

    const std::string eSrc = energyShaderSource();
    const std::string oSrc = olaShaderSource();
    const std::string dSrc = designShaderSource();

    energyCafK_ = std::make_unique<Kernel>(
      context, eSrc.c_str(),
      std::vector<Buffer*>{raw_, ambiguityOut_, energyPartials_.get(), scalarsBuf_.get()},
      sizeof(EnergyPush));
    olaCafK_ = std::make_unique<Kernel>(
      context, oSrc.c_str(),
      std::vector<Buffer*>{raw_, chunkBuf_.get(), psdBuf_.get(), filtersBuf_.get(), ambiguityOut_},
      sizeof(OlaPush));
    designK_ = std::make_unique<Kernel>(
      context, dSrc.c_str(),
      std::vector<Buffer*>{psdBuf_.get(), medPsdBuf_.get(), auxF32Buf_.get(), fft1Buf_.get(),
                           filtersBuf_.get(), inBandBuf_.get(), scalarsBuf_.get()},
      sizeof(DesignPush));

    if (cfg.equalizeReferenceForEca) {
      energyEcaK_ = std::make_unique<Kernel>(
        context, eSrc.c_str(),
        std::vector<Buffer*>{raw_, clutterOut_, energyPartials_.get(), scalarsBuf_.get()},
        sizeof(EnergyPush));
      olaEcaK_ = std::make_unique<Kernel>(
        context, oSrc.c_str(),
        std::vector<Buffer*>{raw_, chunkBuf_.get(), psdBuf_.get(), filtersBuf_.get(), clutterOut_},
        sizeof(OlaPush));
    }

    // Upload immutable passband mask once at construction.
    CommandOwner init(context);
    init.allocate();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(init.command, &bi), "OFDM reference mask upload");
    vkCmdUpdateBuffer(init.command, inBandBuf_->handle, 0, uint64_t(L) * 4ull, inBandHost.data());
    barrier(init.command);
    check(vkEndCommandBuffer(init.command), "OFDM reference mask upload");
    submitAndWait(context, init.command, "OFDM reference mask upload");
  }

  Buffer& clutterOutputBuffer() { return *clutterOut_; }
  Buffer& ambiguityOutputBuffer() { return *ambiguityOut_; }

  void append(VkCommandBuffer cb) {
    vkCmdFillBuffer(cb, psdBuf_->handle, 0, psdBuf_->bytes, 0);
    vkCmdFillBuffer(cb, scalarsBuf_->handle, 0, scalarsBuf_->bytes, 0);
    barrier(cb);

    // 1. Input energy & finiteness check.
    const EnergyPush eInPart{energyGroups_ * 128u, 0u, samples_, srcOffset_, energyGroups_, 0u, 0u, 0u};
    energyCafK_->appendWide(cb, eInPart, energyGroups_ * 128u);
    computeBarrier(cb);
    const EnergyPush eInRed{128u, 1u, samples_, srcOffset_, energyGroups_, 0u, 0u, 0u};
    energyCafK_->appendWide(cb, eInRed, 128u);
    computeBarrier(cb);

    // 2. Pass 1: 50%-overlapping unwindowed block Welch PSD.
    const uint32_t invPsdBlocksBits = f32Bits(1.0f / float(psdBlocks_));
    for (uint32_t b0 = 0u; b0 < psdBlocks_; b0 += chunkBlocks_) {
      const uint32_t cnt = std::min(chunkBlocks_, psdBlocks_ - b0);
      const uint32_t packCount = chunkBlocks_ * fftSize_;
      const OlaPush packP{packCount, 0u, samples_, fftSize_, hop_, margin_, b0, cnt, srcOffset_, 0u, 0u, 0u};
      olaCafK_->appendWide(cb, packP, packCount);
      computeBarrier(cb);

      chunkPlan_->append(cb, -1);
      computeBarrier(cb);

      const OlaPush accP{fftSize_, 1u, samples_, fftSize_, hop_, margin_, b0, cnt, srcOffset_, 0u, invPsdBlocksBits, 0u};
      olaCafK_->appendWide(cb, accP, fftSize_);
      computeBarrier(cb);
    }

    // 3. Pass 2: Filter design (local median peak attenuator + GP cepstral multipath equalizer).
    const uint32_t lamCafBits = f32Bits(float(std::max(1e-6, config_.reciprocalRegularization)));
    const uint32_t ecaAlphaBits = f32Bits(float(1.0 / (1.0 + std::max(0.0, config_.ecaDeconvRegularization))));
    const uint32_t maxBoostBits = f32Bits(float(std::pow(10.0, config_.maxSpectralBoostDb / 20.0)));
    auto makeDesign = [&](uint32_t count, uint32_t mode) {
      return DesignPush{count, mode, fftSize_, inBandCount_, medWin_, halfWin_,
                        minQ_, maxQ_, hasDiscreteMpBand_ ? 1u : 0u,
                        lamCafBits, ecaAlphaBits, maxBoostBits};
    };

    designK_->appendWide(cb, makeDesign(128u, 0u), 128u);
    computeBarrier(cb);
    designK_->appendWide(cb, makeDesign(fftSize_, 1u), fftSize_);
    computeBarrier(cb);

    if (hasDiscreteMpBand_) {
      designK_->appendWide(cb, makeDesign(128u, 2u), 128u);
      computeBarrier(cb);
      designK_->appendWide(cb, makeDesign(fftSize_, 3u), fftSize_);
      computeBarrier(cb);

      constexpr uint32_t kGpIterations = 6u;
      for (uint32_t iter = 0u; iter < kGpIterations; ++iter) {
        singlePlan_->append(cb, 1);
        computeBarrier(cb);
        if (iter + 1u < kGpIterations) {
          designK_->appendWide(cb, makeDesign(fftSize_, 4u), fftSize_);
          computeBarrier(cb);
          singlePlan_->append(cb, -1);
          computeBarrier(cb);
          designK_->appendWide(cb, makeDesign(fftSize_, 5u), fftSize_);
          computeBarrier(cb);
        } else {
          designK_->appendWide(cb, makeDesign(fftSize_, 6u), fftSize_);
          computeBarrier(cb);
        }
      }

      singlePlan_->append(cb, -1);
      computeBarrier(cb);
      designK_->appendWide(cb, makeDesign(fftSize_, 7u), fftSize_);
      computeBarrier(cb);
      designK_->appendWide(cb, makeDesign(128u, 8u), 128u);
      computeBarrier(cb);
    }
    designK_->appendWide(cb, makeDesign(fftSize_, 9u), fftSize_);
    computeBarrier(cb);

    // 4. Pass 3: Centered 50% overlap-save filtering + RMS normalization for cafRefOut.
    appendOverlapSaveStream(cb, *olaCafK_, *energyCafK_, 0u);

    // 5. Optional Pass 3b for ecaRefOut when equalizeReferenceForEca is enabled.
    if (config_.equalizeReferenceForEca) {
      appendOverlapSaveStream(cb, *olaEcaK_, *energyEcaK_, 1u);
    }
  }

private:
  static uint32_t f32Bits(float v) {
    uint32_t u = 0u;
    std::memcpy(&u, &v, sizeof(u));
    return u;
  }

  void appendOverlapSaveStream(VkCommandBuffer cb, Kernel& olaK, Kernel& energyK, uint32_t filterSelect) {
    const uint32_t invLBits = f32Bits(1.0f / float(fftSize_));
    for (uint32_t t0 = 0u; t0 < olaTiles_; t0 += chunkBlocks_) {
      const uint32_t cnt = std::min(chunkBlocks_, olaTiles_ - t0);
      const uint32_t packCount = chunkBlocks_ * fftSize_;
      const OlaPush packP{packCount, 2u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, filterSelect, 0u, 0u};
      olaK.appendWide(cb, packP, packCount);
      computeBarrier(cb);

      chunkPlan_->append(cb, -1);
      computeBarrier(cb);

      const uint32_t mulCount = cnt * fftSize_;
      const OlaPush mulP{mulCount, 3u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, filterSelect, invLBits, 0u};
      olaK.appendWide(cb, mulP, mulCount);
      computeBarrier(cb);

      chunkPlan_->append(cb, 1);
      computeBarrier(cb);

      const uint32_t extCount = cnt * hop_;
      const OlaPush extP{extCount, 4u, samples_, fftSize_, hop_, margin_, t0, cnt, srcOffset_, filterSelect, 0u, 0u};
      olaK.appendWide(cb, extP, extCount);
      computeBarrier(cb);
    }

    const EnergyPush eOutPart{energyGroups_ * 128u, 2u, samples_, srcOffset_, energyGroups_, 0u, 0u, 0u};
    energyK.appendWide(cb, eOutPart, energyGroups_ * 128u);
    computeBarrier(cb);
    const EnergyPush eOutRed{128u, 3u, samples_, srcOffset_, energyGroups_, 0u, 0u, 0u};
    energyK.appendWide(cb, eOutRed, 128u);
    computeBarrier(cb);
    const EnergyPush eScale{samples_, 4u, samples_, srcOffset_, energyGroups_, 0u, 0u, 0u};
    energyK.appendWide(cb, eScale, samples_);
    computeBarrier(cb);
  }

  OfdmReferenceConfig config_{};
  Buffer* raw_ = nullptr;
  uint32_t samples_ = 0u;
  uint32_t srcOffset_ = 0u;
  uint32_t fftSize_ = 0u;
  uint32_t hop_ = 0u;
  uint32_t margin_ = 0u;
  uint32_t psdBlocks_ = 0u;
  uint32_t olaTiles_ = 0u;
  uint32_t chunkBlocks_ = 0u;
  uint32_t energyGroups_ = 0u;
  uint32_t inBandCount_ = 0u;
  uint32_t medWin_ = 0u;
  uint32_t halfWin_ = 0u;
  uint32_t minQ_ = 0u;
  uint32_t maxQ_ = 0u;
  bool hasDiscreteMpBand_ = false;

  std::shared_ptr<Buffer> ambigOwned_;
  std::unique_ptr<Buffer> clutterOwned_;
  Buffer* ambiguityOut_ = nullptr;
  Buffer* clutterOut_ = nullptr;

  std::unique_ptr<Buffer> chunkBuf_, fft1Buf_, psdBuf_, medPsdBuf_, auxF32Buf_, filtersBuf_, inBandBuf_, scalarsBuf_, energyPartials_;
  std::unique_ptr<Plan> chunkPlan_, singlePlan_;
  std::unique_ptr<Kernel> energyCafK_, olaCafK_, designK_, energyEcaK_, olaEcaK_;
};
